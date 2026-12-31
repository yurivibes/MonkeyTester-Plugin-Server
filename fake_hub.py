"""The fake hub: a software version of the server firmware, run by the plugin.

When no hub board (`role: hub`) is attached, `device=hub` resolves to this
object. It implements the hub protocol (the server firmware's
firmware/docs/server-protocol.md) sections 1-4 -- mDNS advertisement, `POST /report`, the
registry/history and the app API -- plus the hub's rule language from
section 6, so a test runs unchanged against the fake and a real hub. Section
4a, the live MQTT feed (server time every second + temperatures), is served by an in-process broker (fake_mqtt.py)
with the `mqtt …` directives of the firmware's docs/mt-control.md.

Standard library only, except `zeroconf` for the mDNS advertisement, which is
imported when advertising starts.

Security: unlike the plugin API, the fake hub listens on the LAN by default
(FAKE_HUB_DEFAULT_BIND): the real sensor board reaches it over Wi-Fi, exactly as
it would reach a real hub board, and the hub protocol has no authentication
(neither does the firmware). It is a device-protocol endpoint only: it keeps an
in-memory registry and rule table and can reach no file, flash, serial port or
subprocess. Requests are capped (MAX_REQUEST_BYTES -> 413, MAX_PATH_LEN -> 414),
need a valid Content-Length for a body (no chunked bodies), and every
connection has a socket timeout. See SECURITY.md.
"""

from __future__ import annotations

import json
import math
import re
import socket
import threading
import time
from collections import OrderedDict
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit

from fake_mqtt import DEFAULT_MAX_CLIENTS, Broker

FAKE_HUB_ID = "tshub-fake"          # device id in the plugin, mDNS instance and hostname
FAKE_HUB_MAC = "02:00:00:fa:4e:01"  # locally administered: not a real board's MAC
SERVICE_TYPE = "_tsserver._tcp.local."
PROTO = 1

MAX_SENSORS = 16
HISTORY_POINTS = 180          # one per minute, 3 hours
MAX_REPORT_BYTES = 512
MAX_RULES = 16
MAX_BODY_BYTES = 200
MAX_SEQUENCE = 8
HANG_S = 120.0
MAX_DELAY_MS = 60_000
MAX_REQUEST_BYTES = 4096      # any request body (a report is <= MAX_REPORT_BYTES)
MAX_PATH_LEN = 256
SOCKET_TIMEOUT_S = 10
# Every interface on purpose: the sensor board connects over Wi-Fi.
FAKE_HUB_DEFAULT_BIND = "0.0.0.0"  # nosec B104 - LAN device endpoint by design, see above

# The fake server never exposes the host's real time: every wall-clock value it
# serves (time topic, last_seen_ms, history ts_ms, {ts_ms}) comes from a mock
# clock, frozen at this instant until a test sets it with `clock …`.
MOCK_CLOCK_DEFAULT_MS = 1_767_225_600_000   # 2026-01-01T00:00:00Z
MOCK_CLOCK_MAX_MS = 253_402_300_799_000     # 9999-12-31T23:59:59Z

FAKE_MQTT_DEFAULT_PORT = 1883      # the board's CONFIG_SERVER_MQTT_PORT default
TOPIC_ROOT = "mt"                  # app-neutral MonkeyTester root (one server per network:
                                   # no server name in the topics)
TIME_TOPIC = "system/time"         # mt/system/time
INFO_TOPIC = "system/info"         # mt/system/info
DEVICE_TOPIC = "device/"           # mt/device/<mac>
MAX_TOPIC_LEN = 63
OFFLINE_CHECK_S = 1.0              # how often `online` flips are looked for

MAC_RE = re.compile(r"^[0-9a-f]{2}(:[0-9a-f]{2}){5}$")
NUMBER_RE = re.compile(r"^-?\d+(\.\d+)?$")


# The fake server's IPv4 address: advertised over mDNS and reported as its `ip`.
# Hard-coded rather than taken from whatever address the host got from DHCP.
# UPDATE THIS FOR YOUR NETWORK: set it to the static IP of the machine running
# this plugin (you should know it -- your router's DHCP reservation or the
# host's static config). It must be an address this host actually owns, or the
# sensor boards will be sent to the wrong place. ESP32_FAKE_HUB_ADDR overrides it.
FAKE_HUB_DEFAULT_ADDR = "192.168.125.20"


# ───────────────────────────── rules ─────────────────────────────


class Rule:
    """One parsed `<METHOD> <path> -> <response>` line."""

    def __init__(self, kind: str, status: int | None = None, body: str | None = None,
                 delay_ms: int = 0, values: list | None = None, text: str = ""):
        self.kind = kind            # status | hang | delay | sequence
        self.status = status
        self.body = body
        self.delay_ms = delay_ms
        self.values = values or []
        self.text = text
        self.index = 0
        self.released = threading.Event()  # set when the rule is removed: frees hangs

    def next_value(self) -> float:
        v = self.values[self.index % len(self.values)]
        self.index += 1
        return v


def _parse_status(words: list, line_rest: str) -> tuple[int, str | None]:
    if not words or not words[0].isdigit() or not 100 <= int(words[0]) <= 599:
        raise ValueError("bad status (100-599)")
    parts = line_rest.split(None, 1)
    body = parts[1] if len(parts) > 1 else None
    if body is not None and len(body.encode()) > MAX_BODY_BYTES:
        raise ValueError(f"body too long (max {MAX_BODY_BYTES} bytes)")
    return int(words[0]), body


def _response_text(line: str) -> str:
    """What follows the `->` token: the 4th whitespace-separated field on, as
    the firmware tokenizes it (a path may itself contain `->`)."""
    return line.split(None, 3)[3].strip()


def parse_rule(line: str):
    """-> ((method, path), Rule) or ((method, path), None) for `-> normal`.
    Raises ValueError with the reason, like the firmware's `err` reply."""
    words = line.split()
    if words and words[0] in ("wifi", "report", "temp"):
        raise ValueError(f"'{words[0]}' is not a hub directive on the fake hub (it has "
                         "HTTP rules and `mqtt …` directives)")
    if len(words) < 4 or words[2] != "->":
        raise ValueError("expected <METHOD> <path> -> <response>")
    method, path = words[0], words[1]
    if method not in ("GET", "POST", "ANY"):
        raise ValueError("bad method (GET, POST or ANY)")
    if not path.startswith("/"):
        raise ValueError("bad path (must start with /)")
    resp = _response_text(line)
    rwords = resp.split()
    head = rwords[0]
    key = (method, path)
    if head == "normal":
        if len(rwords) != 1:
            raise ValueError("'normal' takes no arguments")
        return key, None
    if head == "hang":
        if len(rwords) != 1:
            raise ValueError("'hang' takes no arguments")
        return key, Rule("hang", text=line)
    if head == "delay":
        if len(rwords) < 3 or not rwords[1].isdigit() or int(rwords[1]) > MAX_DELAY_MS:
            raise ValueError(f"expected delay <ms 0-{MAX_DELAY_MS}> <status> [<body>]")
        rest = resp.split(None, 2)[2]
        status, body = _parse_status(rwords[2:], rest)
        return key, Rule("delay", status, body, delay_ms=int(rwords[1]), text=line)
    if head == "sequence":
        return key, Rule("sequence", values=parse_values(rwords[1:]), text=line)
    status, body = _parse_status(rwords, resp)
    return key, Rule("status", status, body, text=line)


def parse_clock_value(text: str) -> int:
    """`2026-06-01T12:00:00Z` (optionally `.123`) or epoch milliseconds -> epoch ms."""
    if text.isdigit():
        ms = int(text)
    else:
        if not re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(\.\d{1,3})?Z", text):
            raise ValueError(f"bad clock time {text!r} (YYYY-MM-DDTHH:MM:SS[.mmm]Z "
                             "in UTC, or epoch ms)")
        try:
            dt = datetime.strptime(text[:19], "%Y-%m-%dT%H:%M:%S").replace(tzinfo=timezone.utc)
        except ValueError:
            raise ValueError(f"bad clock time {text!r}") from None
        frac = text[20:-1] if "." in text else ""
        ms = int(dt.timestamp()) * 1000 + (int(frac.ljust(3, "0")) if frac else 0)
    if not 0 <= ms <= MOCK_CLOCK_MAX_MS:
        raise ValueError(f"clock time out of range: {text}")
    return ms


def format_time(ms: int) -> str:
    """The `mt/system/time` display string: `10:22PM` (12 h, no leading zero,
    no space, UTC — the mock clock has no time zone)."""
    dt = datetime.fromtimestamp(ms / 1000, tz=timezone.utc)
    return f"{dt.hour % 12 or 12}:{dt.minute:02d}{'AM' if dt.hour < 12 else 'PM'}"


def format_clock(ms: int) -> str:
    dt = datetime.fromtimestamp(ms / 1000, tz=timezone.utc)
    return dt.strftime("%Y-%m-%dT%H:%M:%S") + (f".{ms % 1000:03d}" if ms % 1000 else "") + "Z"


class MockClock:
    """The fake server's wall clock. `frozen`: always `start_ms`. `tick`:
    `start_ms` plus the (monotonic) time since it was set."""

    def __init__(self, mono, start_ms: int = MOCK_CLOCK_DEFAULT_MS, mode: str = "frozen"):
        self._mono = mono          # callable, late-bound so tests can drive it
        self.set(start_ms, mode)

    def set(self, start_ms: int, mode: str) -> None:
        self.start_ms, self.mode, self.anchor = start_ms, mode, self._mono()

    def elapsed_s(self) -> float:
        return self._mono() - self.anchor if self.mode == "tick" else 0.0

    def now_ms(self) -> int:
        return self.start_ms + int(self.elapsed_s() * 1000)

    def now_s(self) -> float:
        return self.now_ms() / 1000

    def second_ms(self) -> int:
        """now, on the last whole second since the clock was set (the time topic)."""
        return self.start_ms + int(self.elapsed_s()) * 1000

    def is_default(self) -> bool:
        return self.start_ms == MOCK_CLOCK_DEFAULT_MS and self.mode == "frozen"

    def describe(self) -> str:
        return f"{format_clock(self.start_ms)} {self.mode}"


def parse_values(vals: list) -> list:
    if not 1 <= len(vals) <= MAX_SEQUENCE:
        raise ValueError(f"bad sequence (1-{MAX_SEQUENCE} values)")
    out = []
    for v in vals:
        if not NUMBER_RE.match(v) or not -55 <= float(v) <= 125:
            raise ValueError(f"bad sequence value {v!r} (a number from -55 to 125)")
        out.append(float(v))
    return out


def _replace_temperatures(obj, value):
    """Every dict with a temperature_c gets `value` (and ok/err of a good reading)."""
    if isinstance(obj, list):
        for x in obj:
            _replace_temperatures(x, value)
    elif isinstance(obj, dict):
        if "temperature_c" in obj:
            obj["temperature_c"] = value
            if "ok" in obj:
                obj["ok"] = True
            if "err" in obj:
                obj["err"] = 0
        for v in obj.values():
            if isinstance(v, (list, dict)):
                _replace_temperatures(v, value)


# ───────────────────────────── mDNS ─────────────────────────────


class MdnsAdvertiser:
    """Advertises `<instance>._tsserver._tcp` on one IPv4 address with python-zeroconf."""

    def __init__(self, instance: str, port: int, txt: dict, address: str):
        self.instance = instance
        self.port = port
        self.txt = txt
        self.address = address
        self._zc = None
        self._info = None

    def start(self) -> None:
        from zeroconf import IPVersion, ServiceInfo, Zeroconf  # optional dependency
        self._info = ServiceInfo(
            SERVICE_TYPE, f"{self.instance}.{SERVICE_TYPE}",
            addresses=[socket.inet_aton(self.address)], port=self.port,
            properties=dict(self.txt), server=f"{self.instance}.local.")
        self._zc = Zeroconf(interfaces=[self.address], ip_version=IPVersion.V4Only)
        try:
            self._zc.register_service(self._info)
        except Exception:
            self._zc.close()
            self._zc = None
            raise

    def stop(self) -> None:
        if self._zc is not None:
            try:
                self._zc.unregister_service(self._info)
            finally:
                self._zc.close()
                self._zc = None


# ───────────────────────────── the hub ─────────────────────────────


class FakeHub:
    """Hub protocol sections 1-4 and 4a (MQTT) + the hub rule language, in one process."""

    id = FAKE_HUB_ID
    mac = FAKE_HUB_MAC

    def __init__(self, port: int = 8092, bind: str = FAKE_HUB_DEFAULT_BIND,
                 address: str | None = None,
                 fw: str = "0.0.0", advertiser_factory=None, log=None,
                 mqtt_port: int | None = FAKE_MQTT_DEFAULT_PORT, mqtt_bind: str | None = None,
                 mqtt_max_clients: int = DEFAULT_MAX_CLIENTS,
                 offline_check_s: float = OFFLINE_CHECK_S, time_ticks: bool = True):
        self.port = port
        self.bind = bind
        self.address = address or FAKE_HUB_DEFAULT_ADDR
        self.fw = fw
        self.advertiser_factory = advertiser_factory or MdnsAdvertiser
        self.log = log or (lambda msg: None)
        self.now_mono = time.monotonic   # online / age_s (relative, never shown as a time)
        self.clock = MockClock(lambda: self.now_mono())
        self._clock_reset = threading.Event()  # wakes the time ticker when the clock is set
        self._time_on = False            # mt/system/time is OFF until a test sets the clock
        self.now_wall = self.clock.now_s  # epoch s: *_ms fields, history minutes, {ts_ms}
        self._lock = threading.RLock()
        self._sensors: dict = {}         # mac -> registry entry
        self._history: dict = {}         # mac -> OrderedDict(minute -> temperature_c)
        self._rules: dict = {}           # (method, path) -> Rule
        self._httpd = None
        self._advertiser = None
        self._mdns_thread = None
        self.mdns_state = "off"          # off | starting | advertising | error: …
        self.error: str | None = None
        self.active = False
        # MQTT (section 4a). mqtt_port None = no broker at all.
        self.mqtt_port = mqtt_port
        self.mqtt_bind = mqtt_bind or bind
        self.mqtt_max_clients = mqtt_max_clients
        self.offline_check_s = offline_check_s
        self.time_ticks = time_ticks     # publish mt/system/time every second
        self.broker: Broker | None = None
        self.mqtt_state = "off"          # off | listening | error: …
        self._mqtt_on = True             # `mqtt on|off`
        self._mqtt_publish = True        # `mqtt publish on|off`
        self._mqtt_payloads: dict = {}   # relative topic -> override body (str, "" = empty)
        self._mqtt_sequence: Rule | None = None
        self._mqtt_real: dict = {}       # relative topic -> the real payload (bytes)
        self._published_online: dict = {}  # mac -> `online` last published
        self._published_info: bytes | None = None
        self._ticker_stop = threading.Event()

    # ── lifecycle ──────────────────────────────────────────────

    @property
    def url(self) -> str:
        return f"http://{self.address}:{self.port}"

    def start(self) -> None:
        with self._lock:
            if self.active:
                return
            try:
                self._httpd = ThreadingHTTPServer((self.bind, self.port), _make_handler(self))
            except OSError as e:
                self.error = f"can't listen on {self.bind}:{self.port}: {e}"
                self.log(f"fake hub: {self.error}")
                raise
            self._httpd.daemon_threads = True
            self.port = self._httpd.server_address[1]
            self.error = None
            self.active = True
            # stop() set every rule's `released` to free the requests it held;
            # the rules themselves stay. Re-arm them, or a `hang`/`delay` rule
            # would answer at once after a restart.
            for r in self._rules.values():
                if r.released.is_set():
                    r.released = threading.Event()
            threading.Thread(target=self._httpd.serve_forever, daemon=True,
                             name="fake-hub-http").start()
            self._start_mqtt()
            txt = {"proto": str(PROTO), "mac": self.mac, "fw": self.fw}
            if self.broker is not None:
                txt["mqtt"] = str(self.broker.port)
            self._advertiser = self.advertiser_factory(
                instance=FAKE_HUB_ID, port=self.port, txt=txt, address=self.address)
            self.mdns_state = "starting"
            self._mdns_thread = threading.Thread(target=self._advertise, args=(self._advertiser,),
                                                 daemon=True, name="fake-hub-mdns")
            self._mdns_thread.start()
        self.log(f"fake hub on {self.url} ({self.bind}:{self.port})")

    def _start_mqtt(self) -> None:
        """Start the broker (lock held). A broker that can't listen leaves HTTP
        and mDNS working; `mqtt_state` says why and TXT has no `mqtt=`."""
        if self.mqtt_port is None:
            return
        broker = Broker(port=self.mqtt_port, bind=self.mqtt_bind,
                        max_clients=self.mqtt_max_clients, log=self.log)
        try:
            broker.start()
        except OSError as e:
            self.mqtt_state = f"error: can't listen on {self.mqtt_bind}:{self.mqtt_port}: {e}"
            self.log(f"fake hub: {self.mqtt_state}")
            return
        broker.set_accepting(self._mqtt_on)
        self.broker = broker
        self.mqtt_state = "listening"
        self.log(f"fake hub: MQTT broker on {self.address}:{broker.port}")
        self._published_online.clear()
        self._published_info = None
        self._publish_all()
        self._ticker_stop = threading.Event()
        threading.Thread(target=self._ticker, args=(self._ticker_stop,), daemon=True,
                         name="fake-hub-online").start()
        if self.time_ticks:
            threading.Thread(target=self._time_ticker, args=(self._ticker_stop,), daemon=True,
                             name="fake-hub-time").start()

    def _ticker(self, stop: threading.Event) -> None:
        while not stop.wait(self.offline_check_s):
            self.tick()

    def _time_ticker(self, stop: threading.Event) -> None:
        """`time` every second, on the mock clock's whole seconds (frozen: the
        same value every second)."""
        while not stop.is_set():
            woken = self._clock_reset.wait(1.0 - ((self.now_mono() - self.clock.anchor) % 1.0))
            if stop.is_set():
                return
            if woken:  # the clock was set (and published): restart the second
                self._clock_reset.clear()
                continue
            self.publish_time()

    def _advertise(self, adv) -> None:
        try:
            adv.start()
        except Exception as e:  # noqa: BLE001 - no zeroconf, name taken, no multicast
            with self._lock:
                if self._advertiser is adv:
                    self.mdns_state = f"error: {e!r}"
            self.log(f"fake hub: mDNS advertisement failed: {e!r}")
            return
        with self._lock:
            if self._advertiser is adv:
                self.mdns_state = "advertising"
        self.log(f"fake hub: advertising {FAKE_HUB_ID}.{SERVICE_TYPE} on {self.address}:{self.port}")

    def stop(self) -> None:
        with self._lock:
            if not self.active:
                return
            self.active = False
            httpd, self._httpd = self._httpd, None
            adv, self._advertiser = self._advertiser, None
            thread, self._mdns_thread = self._mdns_thread, None
            for r in self._rules.values():
                r.released.set()  # free held requests
            self.mdns_state = "off"
            broker, self.broker = self.broker, None
            self._ticker_stop.set()
            self._clock_reset.set()  # wake the time ticker so it sees the stop
            self.mqtt_state = "off"
        if broker is not None:
            broker.stop()
        if thread is not None:
            thread.join(10)
        if adv is not None:
            try:
                adv.stop()
            except Exception as e:  # noqa: BLE001
                self.log(f"fake hub: mDNS stop failed: {e!r}")
        if httpd is not None:
            httpd.shutdown()
            httpd.server_close()
        self.log("fake hub stopped")

    # ── test control (the plugin's actions) ────────────────────

    def status(self) -> dict:
        with self._lock:
            b = self.broker
            return {"proto": 2, "role": "hub", "fake": True, "device": FAKE_HUB_ID,
                    "mac": self.mac, "ip": self.address, "port": self.port, "ssid": "",
                    "rules": self._rule_count(), "sensors": len(self._sensors),
                    "time_synced": True, "wifi": "on", "mdns": self.mdns_state,
                    "mqtt": "on" if self._mqtt_on else "off",
                    "mqtt_publish": "on" if self._mqtt_publish else "off",
                    "mqtt_port": b.port if b is not None else 0,
                    "mqtt_clients": b.client_count() if b is not None else 0,
                    "mqtt_state": self.mqtt_state,
                    "clock": format_clock(int(self.now_wall() * 1000)),
                    "clock_mode": self.clock.mode,
                    "time": "on" if self._time_on else "off"}

    def _rule_count(self) -> int:
        return (len(self._rules) + len(self._mqtt_payloads)
                + (1 if self._mqtt_sequence is not None else 0))

    def add_rule(self, line: str) -> int:
        words = line.split()
        if words and words[0] == "mqtt":
            with self._lock:
                self._mqtt_directive(line)
                return self._rule_count()
        if words and words[0] == "clock":
            with self._lock:
                self._clock_directive(words[1:])
                return self._rule_count()
        key, rule = parse_rule(line)
        with self._lock:
            old = self._rules.get(key)
            if rule is None:
                if old is not None:
                    del self._rules[key]
                    old.released.set()
                return self._rule_count()
            if old is None and self._rule_count() >= MAX_RULES:
                raise ValueError(f"too many rules (max {MAX_RULES})")
            self._rules[key] = rule
            if old is not None:
                old.released.set()
            return self._rule_count()

    def clear(self) -> None:
        with self._lock:
            for r in self._rules.values():
                r.released.set()
            self._rules.clear()
            touched = set(self._mqtt_payloads)
            had_sequence = self._mqtt_sequence is not None
            was_paused = not self._mqtt_publish
            self._mqtt_payloads.clear()
            self._mqtt_sequence = None
            self._mqtt_publish = True
            self._set_mqtt_on(True)
            if self._time_on or not self.clock.is_default():
                self.clock.set(MOCK_CLOCK_DEFAULT_MS, "frozen")
                self._time_on = False
                self._clock_reset.set()
                self._publish_time()  # clears the retained time topic
            if was_paused:
                self._publish_all()
                return
            if had_sequence:
                touched |= {t for t in self._mqtt_real if t.startswith(DEVICE_TOPIC)}
            for t in sorted(touched):
                self._republish(t)

    def factory_reset(self) -> None:
        with self._lock:
            self.clear()
            for mac in list(self._sensors):
                self._drop_sensor(mac)
            self._publish_info()

    def forget(self, mac: str) -> bool:
        mac = mac.lower()
        with self._lock:
            if mac not in self._sensors:
                return False
            self._drop_sensor(mac)
            self._publish_info()
            return True

    def _drop_sensor(self, mac: str) -> None:
        """Registry + history out, and the retained topic cleared (lock held)."""
        self._sensors.pop(mac, None)
        self._history.pop(mac, None)
        self._published_online.pop(mac, None)
        self._mqtt_publish_topic(DEVICE_TOPIC + mac, b"")

    def rules(self) -> dict:
        with self._lock:
            out = {f"{m} {p}": _response_text(r.text)
                   for (m, p), r in self._rules.items()}
            for t, body in self._mqtt_payloads.items():
                out[f"mqtt payload {self.topic(t)}"] = body if body else "empty"
            if self._mqtt_sequence is not None:
                out["mqtt sequence"] = " ".join(f"{v:g}" for v in self._mqtt_sequence.values)
            if not self._mqtt_on:
                out["mqtt"] = "off"
            if not self._mqtt_publish:
                out["mqtt publish"] = "off"
            if self._time_on:
                out["clock"] = self.clock.describe()
            elif not self.clock.is_default():
                out["clock"] = self.clock.describe() + " (off: not published)"
            return out

    def _clock_directive(self, args: list) -> None:
        """`clock <time> [frozen|tick]`, `clock frozen|tick`, `clock off`,
        `clock normal` (lock held). Fake-server only: a board keeps its SNTP
        clock. Every form but `off`/`normal` turns mt/system/time on."""
        if args in (["off"], ["normal"]):
            if args == ["normal"]:
                self.clock.set(MOCK_CLOCK_DEFAULT_MS, "frozen")
            self._time_on = False
            self._clock_reset.set()
            self._publish_time()  # clears the retained time topic
            return
        if len(args) == 1 and args[0] in ("frozen", "tick"):
            start, mode = self.clock.now_ms(), args[0]  # keep the current time
        elif len(args) in (1, 2) and (len(args) == 1 or args[1] in ("frozen", "tick")):
            start, mode = parse_clock_value(args[0]), args[1] if len(args) == 2 else "frozen"
        else:
            raise ValueError("expected clock <YYYY-MM-DDTHH:MM:SSZ|epoch-ms> [frozen|tick], "
                             "clock frozen|tick, clock off or clock normal")
        self.clock.set(start, mode)
        self._time_on = True
        self._clock_reset.set()
        self._publish_time()

    # ── MQTT (section 4a) and the `mqtt` directives ────────────

    def topic(self, rel: str) -> str:
        return f"{TOPIC_ROOT}/{rel}"

    def _set_mqtt_on(self, on: bool) -> None:
        self._mqtt_on = on
        if self.broker is not None:
            self.broker.set_accepting(on)

    def _mqtt_directive(self, line: str) -> None:
        """`mqtt on|off`, `mqtt publish on|off`, `mqtt payload <topic> <body>|empty|normal`,
        `mqtt sequence <t…>|normal` (lock held). Raises ValueError like the
        firmware's `err`."""
        words = line.split()
        if len(words) < 2:
            raise ValueError("expected mqtt on|off, publish, payload or sequence")
        sub = words[1]
        if sub in ("on", "off") and len(words) == 2:
            self._set_mqtt_on(sub == "on")
            return
        if sub == "publish":
            if len(words) != 3 or words[2] not in ("on", "off"):
                raise ValueError("expected mqtt publish on|off")
            was = self._mqtt_publish
            self._mqtt_publish = words[2] == "on"
            if self._mqtt_publish and not was:
                self._publish_all()
            return
        if sub == "sequence":
            if words[2:] == ["normal"]:
                if self._mqtt_sequence is not None:
                    self._mqtt_sequence = None
                    for t in sorted(t for t in self._mqtt_real if t.startswith(DEVICE_TOPIC)):
                        self._republish(t)
                return
            values = parse_values(words[2:])
            if self._mqtt_sequence is None and self._rule_count() >= MAX_RULES:
                raise ValueError(f"too many rules (max {MAX_RULES})")
            self._mqtt_sequence = Rule("sequence", values=values, text=line)
            return
        if sub == "payload":
            if len(words) < 4:
                raise ValueError("expected mqtt payload <topic> <body>|empty|normal")
            rel = self._relative_topic(words[2])
            body = line.split(None, 3)[3].strip()
            if body == "normal":
                if self._mqtt_payloads.pop(rel, None) is not None:
                    self._republish(rel)
                return
            if body == "empty":
                body = ""
            elif len(body.encode()) > MAX_BODY_BYTES:
                raise ValueError(f"payload too long (max {MAX_BODY_BYTES} bytes)")
            if rel not in self._mqtt_payloads and self._rule_count() >= MAX_RULES:
                raise ValueError(f"too many rules (max {MAX_RULES})")
            self._mqtt_payloads[rel] = body
            self._republish(rel)
            return
        raise ValueError(f"unknown mqtt directive {sub!r} "
                         "(on, off, publish, payload or sequence)")

    def _relative_topic(self, topic: str) -> str:
        """A directive names the WHOLE topic (`mt/system/time`,
        `mt/system/info`, `mt/device/<mac>`) -> the part after `mt/`."""
        if len(topic) > MAX_TOPIC_LEN:
            raise ValueError(f"topic too long (max {MAX_TOPIC_LEN})")
        rel = topic[len(TOPIC_ROOT) + 1:] if topic.startswith(TOPIC_ROOT + "/") else None
        if rel in (TIME_TOPIC, INFO_TOPIC):
            return rel
        if rel and rel.startswith(DEVICE_TOPIC) and MAC_RE.match(rel[len(DEVICE_TOPIC):]):
            return rel
        raise ValueError(f"bad topic {topic!r}: write the whole topic, mt/system/time, "
                         "mt/system/info or mt/device/<mac> (mac lower case with colons)")

    def _mqtt_publish_topic(self, rel: str, real: bytes) -> None:
        """The server publishing `rel` with its real payload (lock held): the
        directives decide what actually goes out."""
        if real:
            self._mqtt_real[rel] = real
        else:
            self._mqtt_real.pop(rel, None)
        self._republish(rel)

    def _republish(self, rel: str) -> None:
        """Publish what `rel` should read now (lock held)."""
        if self.broker is None or not self._mqtt_publish:
            return
        if rel in self._mqtt_payloads:
            payload = self.fill(self._mqtt_payloads[rel]).encode()
        else:
            payload = self._mqtt_real.get(rel, b"")
            if payload and rel.startswith(DEVICE_TOPIC) and self._mqtt_sequence is not None:
                try:
                    obj = json.loads(payload)
                except ValueError:
                    obj = None
                if isinstance(obj, dict):
                    _replace_temperatures(obj, self._mqtt_sequence.next_value())
                    payload = json.dumps(obj, separators=(",", ":")).encode()
        self.broker.publish(self.topic(rel), payload, retain=True)

    def _publish_all(self) -> None:
        """Every topic with its current payload (lock held): broker start,
        `mqtt publish on`, `clear` after a pause."""
        now = self.now_mono()
        self._published_info = None
        self._publish_info()
        self._publish_time()
        for mac in sorted(self._sensors):
            self._publish_device(mac, now)
        for rel in sorted(set(self._mqtt_payloads) - set(self._mqtt_real)):
            self._republish(rel)  # overrides for topics the server has no data for
        if self.broker is not None:
            # retained topics that went away while publishing was paused
            prefix = self.topic("")
            for t in self.broker.retained():
                rel = t[len(prefix):]
                if t.startswith(prefix) and rel not in self._mqtt_real \
                        and rel not in self._mqtt_payloads:
                    self.broker.publish(t, b"", retain=True)

    def publish_time(self) -> None:
        """One `time` message (the time ticker calls this every second)."""
        with self._lock:
            self._publish_time()

    def _publish_time(self) -> None:
        # OFF by default: nothing on mt/system/time until a test sets the clock
        # (a `mqtt payload mt/system/time …` override still goes out every tick)
        if not self._time_on:
            if TIME_TOPIC in self._mqtt_real:
                self._mqtt_publish_topic(TIME_TOPIC, b"")  # clear the retained one
            elif TIME_TOPIC in self._mqtt_payloads:
                self._republish(TIME_TOPIC)
            return
        # the mock clock, never the host's: time_synced is always true, like
        # /info.json; `mqtt payload time …` imitates an unsynced server.
        # now_wall is replaceable (tests); with the mock clock in place the
        # topic carries whole seconds since the clock was set
        ts = (self.clock.second_ms() if self.now_wall == self.clock.now_s
              else int(self.now_wall() * 1000))
        # shown by the app exactly as sent: {"time":"10:22PM"}
        payload = json.dumps({"time": format_time(ts)}, separators=(",", ":")).encode()
        self._mqtt_publish_topic(TIME_TOPIC, payload)

    def _publish_info(self) -> None:
        payload = json.dumps(self.info_json(), separators=(",", ":")).encode()
        if payload != self._published_info or self.broker is None:
            self._published_info = payload
            self._mqtt_publish_topic(INFO_TOPIC, payload)

    def _publish_device(self, mac: str, now_mono: float) -> None:
        e = self._sensors[mac]
        entry = self._entry_json(e, now_mono)
        self._published_online[mac] = entry["online"]
        self._mqtt_publish_topic(DEVICE_TOPIC + mac,
                                 json.dumps(entry, separators=(",", ":")).encode())

    def tick(self) -> None:
        """Republish every sensor whose `online` turned false since its last
        publish (the ticker thread calls this every OFFLINE_CHECK_S)."""
        with self._lock:
            now = self.now_mono()
            for mac, e in list(self._sensors.items()):
                if self._published_online.get(mac) and not self._online(e, now):
                    self._publish_device(mac, now)

    # ── registry ───────────────────────────────────────────────

    def _online(self, e: dict, now_mono: float) -> bool:
        return now_mono - e["last_mono"] < max(3 * e["interval_s"], 15)

    def _entry_json(self, e: dict, now_mono: float) -> dict:
        return {"mac": e["mac"], "device": e["device"], "ip": e["ip"], "fw": e["fw"],
                "online": self._online(e, now_mono),
                "age_s": int(max(0.0, now_mono - e["last_mono"])),
                "last_seen_ms": e["last_ms"], "temperature_c": e["temperature_c"],
                "ok": e["ok"], "err": e["err"]}

    def report(self, raw: bytes) -> tuple[int, dict]:
        if len(raw) > MAX_REPORT_BYTES:
            return 400, {"error": f"body too large (max {MAX_REPORT_BYTES} bytes)"}
        try:
            # NaN/Infinity are not JSON (the firmware's parser refuses them too):
            # stored, they would make every later /devices answer invalid JSON.
            r = json.loads(raw, parse_constant=_no_json_constant)
        except ValueError:  # JSONDecodeError, UnicodeDecodeError, NaN/Infinity
            return 400, {"error": "body is not JSON"}
        err = _validate_report(r)
        if err:
            return 400, {"error": err}
        mac = r["mac"].lower()
        now_mono, now_wall = self.now_mono(), self.now_wall()
        temp = r["temperature_c"] if r["ok"] else None
        with self._lock:
            if mac not in self._sensors and len(self._sensors) >= MAX_SENSORS:
                offline = [e for e in self._sensors.values() if not self._online(e, now_mono)]
                if not offline:
                    return 507, {"error": "registry full"}
                victim = min(offline, key=lambda e: e["last_mono"])
                self.log(f"fake hub: registry full, evicting {victim['mac']}")
                self._drop_sensor(victim["mac"])
            self._sensors[mac] = {
                "mac": mac, "device": r.get("device", ""), "ip": r.get("ip", ""),
                "fw": r.get("fw", ""), "interval_s": r["interval_s"],
                "temperature_c": temp, "ok": r["ok"], "err": r.get("err", 0),
                "last_mono": now_mono, "last_ms": int(now_wall * 1000)}
            if temp is not None:
                hist = self._history.setdefault(mac, OrderedDict())
                minute = int(now_wall // 60)
                hist[minute] = temp
                hist.move_to_end(minute)
                for m in [m for m in hist if m <= minute - HISTORY_POINTS]:
                    del hist[m]
            self._publish_device(mac, now_mono)
            self._publish_info()
        return 200, {"ok": True}

    def devices_json(self) -> list:
        now = self.now_mono()
        with self._lock:
            return [self._entry_json(self._sensors[m], now) for m in sorted(self._sensors)]

    def device_json(self, mac: str) -> dict | None:
        with self._lock:
            e = self._sensors.get(mac.lower())
            return None if e is None else self._entry_json(e, self.now_mono())

    def history_json(self, mac: str) -> dict | None:
        mac = mac.lower()
        now_wall = self.now_wall()
        now_minute = int(now_wall // 60)
        with self._lock:
            if mac not in self._sensors:
                return None
            hist = self._history.get(mac, {})
            points = sorted((m, t) for m, t in hist.items()
                            if now_minute - HISTORY_POINTS < m <= now_minute)
        return {"mac": mac, "interval_s": 60, "readings": [
            {"ts_ms": m * 60_000, "age_s": int(max(0, now_wall - m * 60)), "temperature_c": t}
            for m, t in points[-HISTORY_POINTS:]]}

    def info_json(self) -> dict:
        with self._lock:
            n = len(self._sensors)
            mqtt = self.broker.port if self.broker is not None else 0
        return {"proto": PROTO, "role": "hub", "device": FAKE_HUB_ID, "mac": self.mac,
                "fw": self.fw, "ip": self.address, "time_synced": True, "sensors": n,
                "mqtt": mqtt}

    # ── HTTP ───────────────────────────────────────────────────

    def normal_response(self, method: str, path: str, body: bytes) -> tuple[int, object]:
        """The hub's own answer (sections 2 and 4), without rules."""
        parts = [p for p in path.split("/") if p]
        if parts == ["report"]:
            if method != "POST":
                return 405, {"error": "method not allowed"}
            return self.report(body)
        if parts == ["info.json"]:
            return (200, self.info_json()) if method == "GET" else (405, {"error": "method not allowed"})
        if parts == ["devices"]:
            return (200, self.devices_json()) if method == "GET" else (405, {"error": "method not allowed"})
        if len(parts) == 2 and parts[0] == "devices":
            if method == "GET":
                e = self.device_json(parts[1])
                return (200, e) if e is not None else (404, {"error": "unknown device"})
            if method == "DELETE":
                return (200, {"ok": True}) if self.forget(parts[1]) else \
                    (404, {"error": "unknown device"})
            return 405, {"error": "method not allowed"}
        if len(parts) == 3 and parts[0] == "devices" and parts[2] == "history":
            if method != "GET":
                return 405, {"error": "method not allowed"}
            h = self.history_json(parts[1])
            return (200, h) if h is not None else (404, {"error": "unknown device"})
        return 404, {"error": "not found"}

    def match_rule(self, method: str, path: str) -> Rule | None:
        with self._lock:
            return self._rules.get((method, path)) or self._rules.get(("ANY", path))

    def fill(self, body: str) -> str:
        return (body.replace("{device}", FAKE_HUB_ID).replace("{mac}", self.mac)
                .replace("{ip}", self.address)
                .replace("{ts_ms}", str(int(self.now_wall() * 1000))))


def _no_json_constant(name: str):
    raise ValueError(f"{name} is not JSON")


def _validate_report(r) -> str | None:
    if not isinstance(r, dict):
        return "body must be a JSON object"
    if "proto" in r and r["proto"] != PROTO:
        return f"unsupported proto {r['proto']!r}"
    mac = r.get("mac")
    if not isinstance(mac, str) or not MAC_RE.match(mac.lower()):
        return "bad or missing mac"
    for k in ("device", "ip", "fw"):
        if k in r and not isinstance(r[k], str):
            return f"{k} must be a string"
    iv = r.get("interval_s")
    if isinstance(iv, bool) or not isinstance(iv, int) or iv <= 0:
        return "bad or missing interval_s"
    if not isinstance(r.get("ok"), bool):
        return "bad or missing ok"
    if "temperature_c" not in r:
        return "missing temperature_c"
    t = r["temperature_c"]
    if t is not None and (isinstance(t, bool) or not isinstance(t, (int, float))
                          or (isinstance(t, float) and not math.isfinite(t))):
        return "temperature_c must be a number or null"
    if r["ok"] and t is None:
        return "temperature_c is null but ok is true"
    if "err" in r and (isinstance(r["err"], bool) or not isinstance(r["err"], int)):
        return "err must be an integer"
    return None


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
