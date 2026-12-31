"""The fake server's rule language and mock clock.

Parsing of the hub's HTTP rules (`<METHOD> <path> -> <response>`, `hang`,
`delay`, `sequence`, `normal`; firmware/docs/mt-control.md and
server-protocol.md section 6), the `sequence` temperature values, and the
fake-only mock clock behind the `clock` directive. Split out of fake_hub.py,
which re-exports every name here.

Standard library only.
"""

from __future__ import annotations

import re
import threading
from datetime import datetime, timezone

MAX_BODY_BYTES = 200
MAX_SEQUENCE = 8
MAX_DELAY_MS = 60_000

# The fake server never exposes the host's real time: every wall-clock value it
# serves (time topic, last_seen_ms, history ts_ms, {ts_ms}) comes from a mock
# clock, frozen at this instant until a test sets it with `clock …`.
MOCK_CLOCK_DEFAULT_MS = 1_767_225_600_000   # 2026-01-01T00:00:00Z
MOCK_CLOCK_MAX_MS = 253_402_300_799_000     # 9999-12-31T23:59:59Z

NUMBER_RE = re.compile(r"^-?\d+(\.\d+)?$")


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
