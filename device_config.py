"""Server network settings: names, checks, build defaults and the bundled-firmware
build (docs/firmware-config.md).

The six settings are the firmware's (firmware/docs/mt-control.md, "Run-time
config"): `wifi_ssid`, `wifi_password`, `ip`, `netmask`, `gateway`, `dns`. The
checks here are the firmware's own (firmware/main/mt_config.c), so a value the
plugin accepts is one the board accepts. The password is write-only: nothing in
this module ever hands it back (`password_set` only).

Standard library only.
"""

from __future__ import annotations

import json
import os
import re
import shlex
import shutil
import tempfile
import threading

SETTINGS = ("wifi_ssid", "wifi_password", "ip", "netmask", "gateway", "dns")
# The settings a reply may show (the password never).
READABLE = tuple(k for k in SETTINGS if k != "wifi_password")
VARIANTS = ("release-test", "release")
DEFAULT_VARIANT = "release-test"
DHCP = "dhcp"
SSID_MAX = 32
PASSWORD_MIN, PASSWORD_MAX = 8, 64

# flake env per setting (firmware/flake.nix)
BUILD_ENV = {"wifi_ssid": "SERVER_WIFI_SSID", "wifi_password": "SERVER_WIFI_PASSWORD",
             "ip": "SERVER_STATIC_IP", "netmask": "SERVER_STATIC_NETMASK",
             "gateway": "SERVER_STATIC_GATEWAY", "dns": "SERVER_STATIC_DNS"}
# Kconfig symbol per setting (firmware/main/Kconfig.projbuild)
KCONFIG = {"wifi_ssid": "WIFI_SSID", "wifi_password": "WIFI_PASSWORD",
           "ip": "WIFI_STATIC_IP", "netmask": "WIFI_STATIC_NETMASK",
           "gateway": "WIFI_STATIC_GATEWAY", "dns": "WIFI_STATIC_DNS"}
# Used only when Kconfig.projbuild can't be read (the values it has today).
KCONFIG_FALLBACK = {"wifi_ssid": "", "wifi_password": "", "ip": "192.168.125.20",
                    "netmask": "255.255.255.0", "gateway": "192.168.125.1",
                    "dns": "192.168.125.9"}
# esptool's chip name -> the firmware flake's target name
CHIP_TARGETS = {"ESP32-C3": "c3", "ESP32": "esp32"}
BUILD_TAIL_LINES = 40

_IP4 = re.compile(r"^(0|[1-9][0-9]{0,2})\.(0|[1-9][0-9]{0,2})\.(0|[1-9][0-9]{0,2})"
                  r"\.(0|[1-9][0-9]{0,2})$")
_CTRL = re.compile(r"[\x00-\x1f\x7f]")


def parse_ip4(s) -> list | None:
    """Strict dotted quad (mt_cfg_parse_ip4): 4 decimal parts 0-255, no leading
    zeros, nothing else. The bytes, or None."""
    if not isinstance(s, str):
        return None
    m = _IP4.match(s)
    if not m:
        return None
    parts = [int(g) for g in m.groups()]
    return parts if all(p <= 255 for p in parts) else None


def _netmask_ok(s) -> bool:
    b = parse_ip4(s)
    if b is None:
        return False
    m = (b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]
    if m == 0:
        return False
    inv = ~m & 0xFFFFFFFF
    return inv & (inv + 1) == 0


def check(key: str, value) -> str | None:
    """Why `value` is not a valid `key` (the text after "<key>: "), or None."""
    if key not in SETTINGS:
        return "unknown key"
    if not isinstance(value, str):
        return "expected a string"
    if _CTRL.search(value):
        return "control characters are not allowed"
    n = len(value.encode("utf-8"))
    if key == "wifi_ssid":
        return f"ssid too long (at most {SSID_MAX} bytes)" if n > SSID_MAX else None
    if key == "wifi_password":
        if n > PASSWORD_MAX:
            return f"password too long (empty, or {PASSWORD_MIN}-{PASSWORD_MAX} bytes)"
        if 0 < n < PASSWORD_MIN:
            return f"password too short (empty, or {PASSWORD_MIN}-{PASSWORD_MAX} bytes)"
        return None
    if key == "ip":
        return None if value == DHCP or parse_ip4(value) else \
            "bad ip (a dotted quad such as 192.168.125.20, or dhcp)"
    if key == "netmask":
        return None if _netmask_ok(value) else \
            "bad netmask (a dotted quad with contiguous one bits, such as 255.255.255.0)"
    if key == "gateway":
        return None if parse_ip4(value) else "bad gateway (a dotted quad)"
    # dns
    return None if value == "" or parse_ip4(value) else \
        "bad dns (a dotted quad, or empty for the gateway)"


def checked_settings(values: dict) -> dict:
    """The settings among `values` (None/absent left out), each checked.
    Raises ValueError("<key>: <why>")."""
    out = {}
    for key in SETTINGS:
        v = values.get(key)
        if v is None:
            continue
        why = check(key, v)
        if why:
            raise ValueError(f"{key}: {why}")
        out[key] = v
    return out


def kconfig_defaults(path: str) -> dict:
    """The six settings' Kconfig defaults from Kconfig.projbuild (`ip` "" ->
    "dhcp"); the fallback values when the file can't be read."""
    out = dict(KCONFIG_FALLBACK)
    try:
        with open(path, encoding="utf-8") as f:
            text = f.read()
    except OSError:
        return out
    for key, sym in KCONFIG.items():
        m = re.search(r"^\s*config\s+" + re.escape(sym) + r"\s*$(.*?)^\s*default\s+\"((?:[^\"\\]|\\.)*)\"",
                      text, re.M | re.S)
        if m and not re.search(r"^\s*config\s+", m.group(1), re.M):
            out[key] = re.sub(r"\\(.)", r"\1", m.group(2))
    if out["ip"] == "":
        out["ip"] = DHCP
    return out


def public(values: dict) -> dict:
    """The readable keys plus `password_set` (never the password)."""
    out = {k: values.get(k, "") for k in READABLE}
    out["password_set"] = bool(values.get("wifi_password"))
    return out


class BuildDefaults:
    """`build_defaults.json` in the plugin's state dir (mode 0600): the values the
    plugin bakes into a firmware it builds when a `flash` step leaves a key out.
    An unset key falls back to the firmware's Kconfig default."""

    FILE = "build_defaults.json"

    def __init__(self, state_dir: str, kconfig_path: str):
        self.state_dir = state_dir
        self.kconfig_path = kconfig_path
        self._lock = threading.Lock()

    @property
    def path(self) -> str:
        return os.path.join(self.state_dir, self.FILE)

    def saved(self) -> dict:
        try:
            with open(self.path, encoding="utf-8") as f:
                data = json.load(f)
        except (OSError, ValueError):
            return {}
        if not isinstance(data, dict):
            return {}
        out = {}
        for k in SETTINGS:  # ignore anything stale or broken in the file
            if k in data and check(k, data[k]) is None:
                out[k] = data[k]
        return out

    def effective(self) -> dict:
        """Kconfig defaults overlaid with the saved values (password included:
        for the build only)."""
        out = kconfig_defaults(self.kconfig_path)
        out.update(self.saved())
        return out

    def merge(self, changes: dict) -> None:
        """Apply `{key: value|None}`; None unsets a key. Raises ValueError
        ("<key>: <why>") before writing anything."""
        if not isinstance(changes, dict):
            raise ValueError("build_defaults must be an object")
        unknown = sorted(set(changes) - set(SETTINGS))
        if unknown:
            raise ValueError(f"{unknown[0]}: unknown key")
        for k, v in changes.items():
            if v is not None:
                why = check(k, v)
                if why:
                    raise ValueError(f"{k}: {why}")
        with self._lock:
            data = self.saved()
            for k, v in changes.items():
                if v is None:
                    data.pop(k, None)
                else:
                    data[k] = v
            os.makedirs(self.state_dir, mode=0o700, exist_ok=True)
            fd, tmp = tempfile.mkstemp(prefix=self.FILE + ".", dir=self.state_dir)
            try:
                os.fchmod(fd, 0o600)
                with os.fdopen(fd, "w", encoding="utf-8") as f:
                    json.dump(data, f, indent=1, sort_keys=True)
                os.replace(tmp, self.path)
            except BaseException:
                try:
                    os.unlink(tmp)
                except OSError:
                    pass
                raise


def build_env(settings: dict) -> dict:
    """SERVER_* env for `nix build` from the full settings. The flake reads an
    empty variable as "keep the Kconfig default", so an empty `dns` (= use the
    gateway) is passed as the gateway's address, which is what the firmware
    does with an empty one."""
    env = {}
    for key, var in BUILD_ENV.items():
        v = settings.get(key, "")
        if key == "dns" and v == "":
            v = settings.get("gateway", "")
        env[var] = v
    return env


def chip_from_esptool(output: str) -> str | None:
    """`ESP32-C3`, `ESP32`, ... from esptool's output (v4 "Chip is …", v5
    "Chip type: …" / "Connected to … on …", "Detecting chip type... …")."""
    for pat in (r"Chip type:\s+(ESP32[-A-Z0-9]*)", r"Chip is\s+(ESP32[-A-Z0-9]*)",
                r"Connected to\s+(ESP32[-A-Z0-9]*)\s+on",
                r"Detecting chip type\.\.\.\s+(ESP32[-A-Z0-9]*)"):
        m = re.search(pat, output, re.I)
        if m:
            return m.group(1).upper()
    return None


def target_for_chip(chip: str | None) -> str | None:
    """The flake target (`c3`/`esp32`) for an esptool chip name; classic ESP32
    package names (ESP32-D0WD-V3, ESP32-PICO-…) are `esp32`."""
    if not chip:
        return None
    chip = chip.upper()
    if chip in CHIP_TARGETS:
        return CHIP_TARGETS[chip]
    if chip.startswith(("ESP32-D0", "ESP32-D2", "ESP32-S0", "ESP32-U4", "ESP32-PICO")):
        return "esp32"
    return None


NIX_FALLBACKS = ("/nix/var/nix/profiles/default/bin/nix",
                 os.path.expanduser("~/.nix-profile/bin/nix"),
                 "/run/current-system/sw/bin/nix")


def nix_command() -> list | None:
    """ESP32_NIX (a command line), else `nix` on PATH, else a standard Nix
    install location (a systemd user manager's PATH often lacks
    ~/.nix-profile/bin). None when there is no nix."""
    cmd = os.environ.get("ESP32_NIX")
    if cmd:
        argv = shlex.split(cmd)
        return argv if argv and (shutil.which(argv[0]) or os.path.isfile(argv[0])) else None
    found = shutil.which("nix")
    if found:
        return [found]
    for p in NIX_FALLBACKS:
        if os.path.isfile(p) and os.access(p, os.X_OK):
            return [p]
    return None


def nix_build_argv(nix: list, src: str, target: str, variant: str, out_link: str) -> list:
    attr = f"firmware-{target}-{variant}"
    return nix + ["--extra-experimental-features", "nix-command flakes", "build",
                  "--impure", "-L", "--out-link", out_link,
                  f"path:{os.path.abspath(src)}#{attr}"]
