"""HTTP front of the fake server: the hub API handler (server-protocol.md 2, 4).

`_make_handler(hub)` builds the request handler `FakeHub.start()` serves: it
caps requests (MAX_REQUEST_BYTES -> 413, MAX_PATH_LEN -> 414, no chunked
bodies), applies the hub's rules (`hang`, `delay`, `sequence`, a fixed
status/body) and otherwise answers with `FakeHub.normal_response`. Split out
of fake_hub.py, which re-exports every name here.

Standard library only.
"""

from __future__ import annotations

import json
import socket
from http.server import BaseHTTPRequestHandler
from typing import TYPE_CHECKING
from urllib.parse import urlsplit

from fake_hub_rules import _replace_temperatures

if TYPE_CHECKING:
    from fake_hub import FakeHub

HANG_S = 120.0
MAX_REQUEST_BYTES = 4096      # any request body (a report is <= MAX_REPORT_BYTES)
MAX_PATH_LEN = 256
SOCKET_TIMEOUT_S = 10


def _make_handler(hub: FakeHub):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        server_version = "tshub-fake"
        timeout = SOCKET_TIMEOUT_S  # a stalled client frees its thread

        def log_message(self, fmt, *args):  # quiet
            pass

        def _read_body(self):
            """(body, None) or (None, (status, error)) for a body that can't be
            taken: chunked (411), a bad Content-Length (400), too big (413). The
            caller answers and closes the connection then, since the unread body
            would otherwise be parsed as the next request."""
            if self.headers.get("Transfer-Encoding"):
                return None, (411, "send a Content-Length (no chunked bodies)")
            raw = (self.headers.get("Content-Length") or "").strip()
            if not raw:
                return b"", None
            try:
                n = int(raw)
            except ValueError:
                return None, (400, "bad Content-Length")
            if n < 0:
                return None, (400, "bad Content-Length")
            if n > MAX_REQUEST_BYTES:
                return None, (413, f"body too large (max {MAX_REQUEST_BYTES} bytes)")
            return (self.rfile.read(n) if n else b""), None

        def _send(self, status: int, payload, raw: str | None = None) -> None:
            if raw is not None:
                body = raw.encode()
                ctype = ("application/json" if raw.lstrip()[:1] in ("{", "[")
                         else "text/plain")
            elif payload is None:
                body, ctype = b"", None
            else:
                body, ctype = json.dumps(payload).encode(), "application/json"
            self.send_response(status)
            if ctype:
                self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            if body:
                self.wfile.write(body)

        def _handle(self, method: str) -> None:
            path = urlsplit(self.path).path
            if len(path) > MAX_PATH_LEN:
                self.close_connection = True
                return self._send(414, {"error": f"path too long (max {MAX_PATH_LEN})"})
            body, problem = self._read_body()
            if problem is not None:
                self.close_connection = True
                return self._send(problem[0], {"error": problem[1]})
            try:
                rule = hub.match_rule(method, path)
                if rule is None:
                    status, obj = hub.normal_response(method, path, body)
                    return self._send(status, obj)
                if rule.kind == "hang":
                    rule.released.wait(HANG_S)
                    self.close_connection = True  # never answered
                    return
                if rule.kind == "delay":
                    rule.released.wait(rule.delay_ms / 1000.0)
                    if not hub.active:  # stopped meanwhile
                        self.close_connection = True
                        return
                if rule.kind in ("status", "delay"):
                    if rule.body is None:
                        return self._send(rule.status, None)
                    return self._send(rule.status, None, raw=hub.fill(rule.body))
                if rule.kind == "sequence":
                    value = rule.next_value()
                    status, obj = hub.normal_response(method, path, body)
                    _replace_temperatures(obj, value)
                    return self._send(status, obj)
            except (BrokenPipeError, ConnectionResetError, socket.timeout):
                self.close_connection = True

        def do_GET(self):
            self._handle("GET")

        def do_POST(self):
            self._handle("POST")

        def do_DELETE(self):
            self._handle("DELETE")

        def do_PUT(self):
            self._handle("PUT")

    return Handler
