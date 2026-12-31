"""esptool and tool-running helpers for the ESP32 plugin.

Reading an ESP-IDF build dir's flasher_args.json, building the esptool argv
for `write_flash` (every value from the firmware dir is checked: it may be an
upload), the reset-only and chip-id calls, and `run_tool`, which runs a tool
inside a job with its output in the job log. Split out of esp32_plugin.py,
which re-exports every name here.
"""

from __future__ import annotations

import json
import os
import re
import shlex
import shutil
import subprocess  # nosec B404 - argv lists only (esptool, nix), never a shell
import sys
import threading
import time

import security
from board import PORT_USB_SERIAL_JTAG
from plugin_server import ActionError, JobContext


def find_flasher_args(firmware_dir: str) -> tuple[str, dict]:
    """Locate flasher_args.json in an ESP-IDF build dir (or a Nix `result/`)."""
    for cand in (firmware_dir, os.path.join(firmware_dir, "build")):
        p = os.path.join(cand, "flasher_args.json")
        if os.path.isfile(p):
            try:
                with open(p) as f:
                    return cand, json.load(f)
            except (OSError, json.JSONDecodeError) as e:
                raise ActionError(f"can't read {p}: {e}", code="bad_firmware") from None
    raise ActionError(f"no flasher_args.json in {firmware_dir} or {firmware_dir}/build "
                      "(pass an ESP-IDF build directory)", code="bad_firmware")


def esptool_command() -> list:
    cmd = os.environ.get("ESPTOOL")
    if cmd:
        return shlex.split(cmd)
    for exe in ("esptool", "esptool.py"):
        found = shutil.which(exe)
        if found:
            return [found]
    return [sys.executable, "-m", "esptool"]


# flasher_args.json comes from the firmware dir (possibly an upload), so every
# value it puts on esptool's command line is checked against these.
CHIP_RE = re.compile(r"^esp32[a-z0-9]*$")
ESPTOOL_RESET_MODES = frozenset({
    "default_reset", "default-reset", "no_reset", "no-reset", "no_reset_no_sync",
    "no-reset-no-sync", "usb_reset", "usb-reset", "hard_reset", "hard-reset",
    "soft_reset", "soft-reset", "watchdog_reset", "watchdog-reset"})
WRITE_FLASH_OPTIONS = frozenset({
    "--flash_mode", "--flash-mode", "--flash_size", "--flash-size", "--flash_freq",
    "--flash-freq", "--compress", "-z", "--no-compress", "-u"})
WRITE_FLASH_VALUE_RE = re.compile(r"^[A-Za-z0-9_.]{1,32}$")
# Decimal without a leading zero: int(addr, 0) (here and in esptool) refuses "0100".
FLASH_ADDR_RE = re.compile(r"^(0x[0-9a-fA-F]{1,8}|0|[1-9][0-9]{0,9})$")


def _bad_firmware(msg: str) -> ActionError:
    return ActionError(f"flasher_args.json: {msg}", code="bad_firmware")


def _checked_write_flash_args(values) -> list:
    if not isinstance(values, list):
        raise _bad_firmware("write_flash_args must be a list")
    out = []
    for v in values:
        if not isinstance(v, str):
            raise _bad_firmware(f"write_flash_args entry {v!r} is not a string")
        if v.startswith("-"):
            if v not in WRITE_FLASH_OPTIONS:
                raise _bad_firmware(f"write_flash option {v!r} is not allowed")
        elif not WRITE_FLASH_VALUE_RE.match(v):
            raise _bad_firmware(f"write_flash value {v!r} is not allowed")
        out.append(v)
    return out


def _checked_image(build_dir: str, addr, rel) -> tuple[str, str]:
    if not isinstance(addr, str) or not FLASH_ADDR_RE.match(addr):
        raise _bad_firmware(f"bad flash address {addr!r}")
    if (not isinstance(rel, str) or not rel or "\0" in rel or os.path.isabs(rel)
            or ".." in re.split(r"[/\\]+", rel) or not rel.lower().endswith(".bin")):
        raise _bad_firmware(f"bad image path {rel!r} (a relative .bin path)")
    path = os.path.join(build_dir, rel)
    if not security.within(path, build_dir):
        raise _bad_firmware(f"image {rel!r} resolves outside the firmware dir")
    if not os.path.isfile(path):
        raise ActionError(f"missing image {path}", code="bad_firmware")
    return addr, path


def build_flash_argv(port: str, build_dir: str, args: dict, baud: int, erase: bool,
                     kind: str | None = None) -> list:
    if not isinstance(args, dict):
        raise _bad_firmware("not a JSON object")
    extra = args.get("extra_esptool_args") or {}
    files = args.get("flash_files") or {}
    if not isinstance(extra, dict) or not isinstance(files, dict):
        raise _bad_firmware("extra_esptool_args / flash_files must be objects")
    if not files:
        raise ActionError("flasher_args.json lists no flash_files", code="bad_firmware")
    try:
        security.check_argv_value(port)
    except ValueError as e:
        raise ActionError(str(e), code="port_error") from None
    argv = esptool_command()
    if extra.get("stub") is False:
        argv.append("--no-stub")
    argv += ["--port", port]
    if kind != PORT_USB_SERIAL_JTAG:
        # A native USB-Serial-JTAG port is CDC-ACM: there is no transfer baud
        # rate there, and esptool takes --port (not --serial) in v5.x.
        argv += ["--baud", str(int(baud))]
    chip = extra.get("chip")
    if chip:
        if not isinstance(chip, str) or not CHIP_RE.match(chip):
            raise _bad_firmware(f"bad chip {chip!r}")
        argv += ["--chip", chip]
    before = extra.get("before", "default_reset")
    after = extra.get("after", "hard_reset")
    for what, mode in (("before", before), ("after", after)):
        if mode not in ESPTOOL_RESET_MODES:
            raise _bad_firmware(f"bad {what} reset mode {mode!r}")
    argv += ["--before", before, "--after", after, "write_flash"]
    if erase:
        argv.append("--erase-all")
    argv += _checked_write_flash_args(args.get("write_flash_args") or [])
    images = [_checked_image(build_dir, addr, rel) for addr, rel in files.items()]
    for addr, path in sorted(images, key=lambda ap: int(ap[0], 0)):
        argv += [addr, path]
    return argv


def esptool_reset_argv(port: str) -> list:
    """A reset-only call for a board with no RTS pin (native USJ).

    esptool has no `probe`/`info` command in v5.x and no reset command; an
    identify command (`flash-id` reads the flash geometry, writes nothing) run
    with the default `--after hard_reset` ends with esptool's own hard reset,
    which is what resets the chip on that port."""
    security.check_argv_value(port)
    return esptool_command() + ["--port", port, "--after", "hard_reset", "flash-id"]


def esptool_chip_argv(port: str) -> list:
    """Read the chip type (`chip-id`; writes nothing, ends with esptool's hard
    reset)."""
    security.check_argv_value(port)
    return esptool_command() + ["--port", port, "chip-id"]


def run_tool(ctx: JobContext, argv: list, env: dict | None = None) -> tuple[int, str]:
    """Run a tool, its output into the job log. `env` (the whole environment)
    never reaches the log: it may carry the Wi-Fi password for a build."""
    ctx.log("$ " + " ".join(shlex.quote(a) for a in argv))
    try:
        # argv list, no shell: values from requests/firmware dirs were validated
        # (build_flash_argv, security.check_argv_value).
        proc = subprocess.Popen(argv, stdout=subprocess.PIPE,  # nosec B603
                                stderr=subprocess.STDOUT, text=True, errors="replace",
                                env=env)
    except FileNotFoundError as e:
        raise ActionError(f"can't run {argv[0]}: {e}", code="tool_missing") from None
    out = []

    def pump():
        for line in proc.stdout:
            line = line.rstrip()
            out.append(line)
            # esptool's progress lines are noisy; keep the transcript readable.
            if not re.match(r"^Writing at 0x[0-9a-f]+", line):
                ctx.log(line)

    t = threading.Thread(target=pump, daemon=True)
    t.start()
    try:
        while proc.poll() is None:
            try:
                ctx.check()
            except BaseException:
                proc.kill()
                raise
            time.sleep(0.1)
    finally:
        t.join(2)
        proc.stdout.close()
    return proc.returncode, "\n".join(out)
