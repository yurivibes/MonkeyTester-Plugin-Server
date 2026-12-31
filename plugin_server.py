"""Generic MonkeyTester Device Plugin API server (contract_version 1).

Implements the HTTP side of PLUGIN_API.md (in the MonkeyTester repo): health,
devices, actions, jobs (start / long-poll wait / cancel), server-sent events and
zip uploads. It knows nothing about ESP32 boards: a plugin hands it a `Plugin`
object (see esp32_plugin.py) and gets the whole contract for free.

Standard library only.
"""

from __future__ import annotations

import hmac
import io
import json
import os
import platform
import shutil
import socket
import stat
import tempfile
import threading
import time
import traceback
import uuid
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

import security
from docs_page import docs_html
# Re-exported: the action schema/outcomes and the jobs/events machinery live in
# their own modules; `plugin_server.<name>` keeps working for every caller.
from plugin_actions import (Action, ActionError, ActionFailed, HttpError,  # noqa: F401
                            JobCancelled, JobTimeout, Param, _coerce, validate_params)
from plugin_jobs import (JOB_LOG_LINES, JOB_RETENTION_S, MAX_TIMEOUT_MS,  # noqa: F401
                         MAX_WAIT_S, TERMINAL_STATES, EventBus, Job, JobContext,
                         JobManager, now_ms)

CONTRACT = "monkeytester-plugin"
CONTRACT_VERSION = 1

UPLOAD_TTL_S = 60 * 60
MAX_UPLOAD_BYTES = 64 * 1024 * 1024       # POST /uploads body (a zip)
MAX_JSON_BYTES = 1024 * 1024              # every other request body
MAX_UNZIPPED_BYTES = 256 * 1024 * 1024    # all files of one upload, unpacked
MAX_UPLOAD_ENTRIES = 2000
# Only what `flash` needs lands on disk: flasher_args.json and the images.
UPLOAD_EXTENSIONS = (".bin", ".json")
HANDLER_SOCKET_TIMEOUT_S = 30

# GET /docs renders this file at request time (resolved next to this module, not
# the CWD). /health advertises "docs" only while it is readable.
README_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "README.md")
DOCS_PATH = "/docs"
DOCS_CSP = ("default-src 'none'; style-src 'unsafe-inline'; base-uri 'none'; "
            "form-action 'none'; frame-ancestors 'none'")


def readme_available() -> bool:
    return os.path.isfile(README_PATH) and os.access(README_PATH, os.R_OK)


# ───────────────────────────── uploads ─────────────────────────────


class Uploads:
    """POST /uploads: a zip of a firmware build dir, unpacked under `root`.

    Hardening: the body is capped (MAX_UPLOAD_BYTES, else 413), the unpacked
    size and entry count are capped (zip bombs), entries with absolute paths,
    `..`, NUL or symlink type are refused, every target is checked with
    realpath + commonpath to stay under the upload's own dir, and only
    UPLOAD_EXTENSIONS files are written (anything else in the zip is skipped).
    The root is created 0700 and must be a real directory owned by this user."""

    def __init__(self, root: str | None = None):
        self.root = root or os.path.join(tempfile.gettempdir(), "mt-plugin-uploads")
        os.makedirs(self.root, mode=0o700, exist_ok=True)
        st = os.lstat(self.root)
        if stat.S_ISLNK(st.st_mode) or not stat.S_ISDIR(st.st_mode):
            raise RuntimeError(f"upload dir {self.root} is not a real directory")
        if hasattr(os, "getuid") and st.st_uid != os.getuid():
            raise RuntimeError(f"upload dir {self.root} belongs to another user; "
                               "set PLUGIN_UPLOAD_DIR to a directory of your own")
        self._lock = threading.Lock()

    def _prune(self) -> None:
        cutoff = time.time() - UPLOAD_TTL_S
        for name in os.listdir(self.root):
            if not security.is_upload_id(name):
                continue  # not ours: PLUGIN_UPLOAD_DIR may be a directory with other content
            p = os.path.join(self.root, name)
            try:
                if os.path.getmtime(p) < cutoff:
                    shutil.rmtree(p, ignore_errors=True)
            except OSError:
                pass

    @staticmethod
    def _entry_name(info: zipfile.ZipInfo) -> str:
        name = info.filename
        if "\0" in name or name.startswith(("/", "\\")) or (len(name) > 1 and name[1] == ":"):
            raise HttpError(400, "bad_request", f"zip entry has an absolute path: {name!r}")
        if ".." in name.replace("\\", "/").split("/"):
            raise HttpError(400, "bad_request", f"zip entry escapes the upload dir: {name!r}")
        if stat.S_ISLNK(info.external_attr >> 16):
            raise HttpError(400, "bad_request", f"zip entry is a symlink: {name!r}")
        return name

    def store_zip(self, data: bytes) -> tuple[str, str]:
        with self._lock:
            self._prune()
        uid = uuid.uuid4().hex[:12]
        dest = os.path.join(self.root, uid)
        os.makedirs(dest, mode=0o700)
        try:
            with zipfile.ZipFile(io.BytesIO(data)) as zf:
                infos = zf.infolist()
                if len(infos) > MAX_UPLOAD_ENTRIES:
                    raise HttpError(413, "too_large",
                                    f"zip has more than {MAX_UPLOAD_ENTRIES} entries")
                base = os.path.realpath(dest)
                total = 0
                for info in infos:
                    name = self._entry_name(info)
                    target = os.path.realpath(os.path.join(dest, name))
                    if os.path.commonpath([target, base]) != base:
                        raise HttpError(400, "bad_request",
                                        f"zip entry escapes the upload dir: {name!r}")
                    if info.is_dir() or not name.lower().endswith(UPLOAD_EXTENSIONS):
                        continue  # directories come from the files; others are skipped
                    try:
                        os.makedirs(os.path.dirname(target), mode=0o700, exist_ok=True)
                        out = open(target, "xb")
                    except (FileExistsError, NotADirectoryError, IsADirectoryError):
                        # A duplicate name (or one differing only in case on a
                        # case-insensitive disk), or a file used as a directory.
                        raise HttpError(400, "bad_request",
                                        f"zip entry {name!r} clashes with another "
                                        "entry") from None
                    # Count the bytes actually inflated: the sizes in the zip
                    # headers are attacker-controlled.
                    with out, zf.open(info) as src:
                        while True:
                            chunk = src.read(1 << 16)
                            if not chunk:
                                break
                            total += len(chunk)
                            if total > MAX_UNZIPPED_BYTES:
                                raise HttpError(413, "too_large",
                                                f"zip unpacks to more than "
                                                f"{MAX_UNZIPPED_BYTES} bytes")
                            out.write(chunk)
        except (zipfile.BadZipFile, zipfile.LargeZipFile, EOFError, NotImplementedError):
            shutil.rmtree(dest, ignore_errors=True)
            raise HttpError(400, "bad_request", "body is not a usable zip archive") from None
        except (HttpError, OSError, RuntimeError):
            shutil.rmtree(dest, ignore_errors=True)
            raise
        return "upload:" + uid, dest

    def resolve(self, ref: str) -> str:
        uid = ref[len("upload:"):]
        if not security.is_upload_id(uid):
            raise HttpError(400, "bad_request", "bad upload reference (upload:<12 hex>)")
        p = os.path.join(self.root, uid)
        if not os.path.isdir(p):
            raise HttpError(400, "bad_request", f"upload {ref!r} doesn't exist (expired?)")
        try:
            # The TTL counts from the last use: a job may run up to MAX_TIMEOUT_MS (1 h),
            # and the prune of a later POST /uploads must not delete its files mid-job.
            os.utime(p)
        except OSError:
            pass
        return p


# ───────────────────────────── plugin interface ─────────────────────────────


class Plugin:
    """What a concrete plugin implements. See esp32_plugin.Esp32Plugin."""

    name = "plugin"
    version = "0.0.0"
    capabilities: list = []

    def __init__(self):
        self.events = EventBus()
        # PLUGIN_UPLOAD_DIR here, not after the fact: the default dir is never
        # touched when it is set (a default owned by another user, or a
        # symlink, makes Uploads() refuse and the plugin could not start).
        self.uploads = Uploads(os.environ.get("PLUGIN_UPLOAD_DIR") or None)

    def actions(self) -> dict:  # name -> Action
        raise NotImplementedError

    def devices(self) -> list:  # list of device JSON dicts
        raise NotImplementedError

    def device_error(self):
        return None

    def resolve_device(self, ref) -> tuple:  # -> (device_id, device_obj)
        raise NotImplementedError

    def resolve_path(self, value: str) -> str:
        if value.startswith("upload:"):
            return self.uploads.resolve(value)
        try:
            return security.contained_path(value, os.getcwd(), [os.getcwd()])
        except ValueError as e:
            raise HttpError(400, "bad_request", str(e)) from None

    # Optional GET /config (a plugin-specific, read-only settings document). A
    # plugin without one answers 404 like any unknown route.
    def config_get(self) -> dict:
        raise HttpError(404, "not_found", "no route for /config")

    def has_config(self) -> bool:
        return type(self).config_get is not Plugin.config_get


# ───────────────────────────── HTTP ─────────────────────────────


def token_matches(expected: str | None, given: str | None) -> bool:
    """Constant-time X-Plugin-Token check. No expected token: everything matches."""
    if not expected:
        return True
    return hmac.compare_digest((given or "").encode("utf-8"), expected.encode("utf-8"))


def make_handler(plugin: Plugin, jobs: JobManager, token: str | None):
    class Handler(BaseHTTPRequestHandler):
        server_version = f"mt-plugin-{plugin.name}/{plugin.version}"
        protocol_version = "HTTP/1.1"
        # Socket timeout per connection: a client that stops sending mid-request
        # frees its thread. Long-poll waits and SSE don't read the socket.
        timeout = HANDLER_SOCKET_TIMEOUT_S

        def log_message(self, fmt, *args):  # quieter default logging
            if os.environ.get("PLUGIN_ACCESS_LOG"):
                super().log_message(fmt, *args)

        # -- helpers --
        def _discard_body(self) -> None:
            """Consume a request body the route didn't read (e.g. `{}` on POST
            /jobs/<id>/cancel, or a body on a GET). Left unread, it would be
            parsed as the next request on this keep-alive connection. A body that
            can't be taken (too big, chunked, bad length) closes the connection."""
            if self._body_done or self.close_connection:
                return
            try:
                self._body(MAX_JSON_BYTES)
            except HttpError:
                self.close_connection = True

        def _end_headers(self) -> None:
            if self.close_connection:
                self.send_header("Connection", "close")
            self.end_headers()

        def _send(self, status: int, payload) -> None:
            self._discard_body()
            body = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self._end_headers()
            self.wfile.write(body)

        def _error(self, e: HttpError) -> None:
            if not self._body_done:
                # An unread request body would be parsed as the next request on
                # this keep-alive connection: answer, then close it.
                self.close_connection = True
            self._send(e.status, {"error": str(e), "code": e.code})

        def _authorized(self) -> bool:
            return token_matches(token, self.headers.get("X-Plugin-Token"))

        def _auth(self) -> None:
            if not self._authorized():
                raise HttpError(401, "unauthorized", "missing or wrong X-Plugin-Token")

        def _body(self, limit: int = MAX_JSON_BYTES) -> bytes:
            """The request body: Content-Length required for a body (no chunked
            encoding), capped at `limit` (413 above it), bad lengths are 400."""
            if self.headers.get("Transfer-Encoding"):
                raise HttpError(411, "length_required",
                                "send a Content-Length (chunked bodies are not accepted)")
            raw_len = self.headers.get("Content-Length")
            if raw_len is None or raw_len.strip() == "":
                self._body_done = True
                return b""
            try:
                n = int(raw_len.strip())
            except ValueError:
                raise HttpError(400, "bad_request", "bad Content-Length") from None
            if n < 0:
                raise HttpError(400, "bad_request", "bad Content-Length")
            if n > limit:
                raise HttpError(413, "too_large", f"body too large (max {limit} bytes)")
            data = self.rfile.read(n) if n else b""
            self._body_done = True
            if len(data) != n:
                raise HttpError(400, "bad_request", "body shorter than its Content-Length")
            return data

        def _json_body(self):
            raw = self._body(MAX_JSON_BYTES)
            try:
                return json.loads(raw or b"{}")
            except (ValueError, RecursionError):  # JSONDecodeError, bad UTF-8, deep nesting
                raise HttpError(400, "bad_request", "body is not valid JSON") from None

        def _dispatch(self, method: str) -> None:
            raw_len = (self.headers.get("Content-Length") or "").strip()
            self._body_done = raw_len in ("", "0") and not self.headers.get("Transfer-Encoding")
            try:
                url = urlparse(self.path)
                parts = [p for p in url.path.split("/") if p]
                # /health is open (the viewer's liveness check); everything else
                # needs the token when one is configured.
                if not (method == "GET" and parts == ["health"]):
                    self._auth()
                query = {k: v[-1] for k, v in parse_qs(url.query).items()}
                self._route(method, parts, query)
            except HttpError as e:
                self._error(e)
            except (BrokenPipeError, ConnectionResetError, socket.timeout):
                self.close_connection = True
            except Exception:  # noqa: BLE001 - details to the log, not the client
                traceback.print_exc()
                try:
                    self._error(HttpError(500, "internal",
                                          "internal plugin error; see the plugin's log"))
                except OSError:
                    pass

        def do_GET(self):
            self._dispatch("GET")

        def do_POST(self):
            self._dispatch("POST")

        # -- routes --
        def _route(self, method, parts, query):
            if method == "GET" and parts == ["health"]:
                # Unauthenticated: contract, plugin name/version, device count and
                # the device error. Never the token, env or file paths; the host
                # name only to authenticated callers.
                devs = plugin.devices()
                body = {
                    "ok": plugin.device_error() is None,
                    "contract": CONTRACT,
                    "contract_version": CONTRACT_VERSION,
                    "plugin": {"name": plugin.name, "version": plugin.version},
                    "devices": len(devs),
                    "capabilities": list(plugin.capabilities),
                    "error": plugin.device_error(),
                }
                if readme_available():
                    body["docs"] = DOCS_PATH
                if self._authorized():
                    body["host"] = {"os": platform.system().lower(),
                                    "hostname": socket.gethostname()}
                return self._send(200, body)
            if method == "GET" and parts == ["docs"]:
                return self._docs()
            if method == "GET" and parts == ["devices"]:
                return self._send(200, {"devices": plugin.devices(),
                                        "error": plugin.device_error()})
            if method == "GET" and parts == ["actions"]:
                return self._send(200, {"actions": [a.to_json()
                                                    for a in plugin.actions().values()]})
            if parts == ["config"] and (method == "GET" or plugin.has_config()):
                return self._config(method)
            if method == "POST" and parts == ["jobs"]:
                body = self._json_body()
                job = jobs.start(body)
                return self._send(202, {"job": job.to_json()})
            if method == "GET" and len(parts) == 2 and parts[0] == "jobs":
                try:
                    wait = float(query.get("wait", "0"))
                except ValueError:
                    raise HttpError(400, "bad_request", "wait must be a number") from None
                if not 0 <= wait <= MAX_WAIT_S:
                    raise HttpError(400, "bad_request", f"wait must be 0-{MAX_WAIT_S}")
                job = jobs.get(parts[1], wait)
                return self._send(200, job.to_json())
            if method == "POST" and len(parts) == 3 and parts[0] == "jobs" and parts[2] == "cancel":
                return self._send(200, {"job": jobs.cancel(parts[1]).to_json()})
            if method == "GET" and parts == ["events"] and "events" in plugin.capabilities:
                return self._events(query)
            if method == "POST" and parts == ["uploads"] and "uploads" in plugin.capabilities:
                if self.headers.get("Content-Length") is None:
                    raise HttpError(411, "length_required", "POST /uploads needs a Content-Length")
                ref, path = plugin.uploads.store_zip(self._body(MAX_UPLOAD_BYTES))
                return self._send(201, {"upload": ref, "path": path})
            raise HttpError(404, "not_found", f"no route for {method} {self.path}")

        def _config(self, method):
            # /config errors say {"error": <code>, "message": <why>} (plus the
            # usual "code"): docs/firmware-config.md. /config is read-only: the
            # values change only by building and flashing (the `flash` action).
            try:
                if method != "GET":
                    raise HttpError(405, "method_not_allowed",
                                    f"{method} /config is not supported: /config is "
                                    "read-only (change the settings with the flash action)")
                body = plugin.config_get()
            except HttpError as e:
                if not self._body_done:
                    self.close_connection = True
                return self._send(e.status, {"error": e.code, "code": e.code,
                                             "message": str(e)})
            return self._send(200, body)

        def _docs(self):
            # Authenticated like every route but /health (see _dispatch).
            try:
                with open(README_PATH, encoding="utf-8") as f:
                    text = f.read()
            except (OSError, UnicodeDecodeError):
                raise HttpError(404, "not_found", "no documentation (README.md missing)") from None
            body = docs_html(plugin.name, text, plugin.version)
            self._discard_body()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Security-Policy", DOCS_CSP)
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(body)))
            self._end_headers()
            self.wfile.write(body)

        def _events(self, query):
            device = query.get("device")
            try:
                seq = int(query.get("since", plugin.events.last_seq))
            except ValueError:
                raise HttpError(400, "bad_request", "since must be an integer") from None
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "close")
            self.end_headers()
            self.close_connection = True
            last_ping = time.monotonic()
            while True:
                for e in plugin.events.since(seq, device, timeout=1.0):
                    seq = e["seq"]
                    self.wfile.write(f"id: {seq}\ndata: {json.dumps(e)}\n\n".encode())
                if time.monotonic() - last_ping > 15:
                    self.wfile.write(b": ping\n\n")
                    last_ping = time.monotonic()
                self.wfile.flush()

    return Handler


class PluginServer:
    """The HTTP server. Refuses (ValueError) a non-loopback `host` without a
    token, the same rule main() enforces at startup (security.bind_policy_error)."""

    def __init__(self, plugin: Plugin, host: str = security.DEFAULT_BIND, port: int = 0,
                 token: str | None = None):
        err = security.bind_policy_error(host, token)
        if err:
            raise ValueError(err)
        self.plugin = plugin
        self.jobs = JobManager(plugin, plugin.events)
        server_cls = ThreadingHTTPServer
        if ":" in host:  # an IPv6 literal such as ::1
            server_cls = type("ThreadingHTTPServer6", (ThreadingHTTPServer,),
                              {"address_family": socket.AF_INET6})
        self.httpd = server_cls((host.strip("[]"), port), make_handler(plugin, self.jobs, token))
        self.httpd.daemon_threads = True

    @property
    def port(self) -> int:
        return self.httpd.server_address[1]

    def serve_forever(self) -> None:
        self.httpd.serve_forever()

    def start_background(self) -> threading.Thread:
        t = threading.Thread(target=self.serve_forever, daemon=True)
        t.start()
        return t

    def shutdown(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()
