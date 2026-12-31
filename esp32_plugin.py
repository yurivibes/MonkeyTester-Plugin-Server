#!/usr/bin/env python3
"""MonkeyTester-Plugin-Server: the `ESP32-SERVER` device plugin for MonkeyTester.

Owns the `role: hub` ESP32 boards attached to this host — the project's "server"
boards — and runs the fake software server: a software hub (HTTP API on :8092,
registry, history, rule language, mDNS `tshub-fake`) while no hub board is
attached. The `role: sensor` boards belong to the sibling ESP32-SENSOR plugin
(MonkeyTester-Plugin-Esp32), never to this one: a node that answers `status`
with the sensor role is probed, dropped and its console lock released, so the
other plugin adopts it; the shared role cache lets this plugin skip such a node
without touching it again. Actions are listed in ACTIONS.md.

Boards are reached over one of two transports (board.py:port_kind): the CP2102N
UART bridge (`uart-bridge`, /dev/ttyUSB*) — a real baud rate and an EN/RTS pin —
or the chip's own USB-Serial-JTAG interface (`usb-serial-jtag`, /dev/ttyACM*):
CDC-ACM with no baud rate, no RTS pin (esptool resets it), and a USB serial
number that is the board's MAC, which identifies it before it answers MT
control. `GET /devices` reports `details.port_kind`.

Environment:
  PLUGIN_BIND        listen address           (default 127.0.0.1, loopback only)
  PLUGIN_PORT        listen port              (default 8093)
  PLUGIN_TOKEN       required as X-Plugin-Token on every request but GET /health;
                     MANDATORY (>= 16 chars) when PLUGIN_BIND is not loopback:
                     the plugin refuses to start otherwise (SECURITY.md)
  ESP32_PORTS        comma-separated serial ports or globs to use
                     (default: USB-UART ports for this OS, see DEFAULT_GLOBS)
  ESP32_BAUD         console baud rate        (default 115200)
  ESP32_FLASH_BAUD   esptool baud rate        (default 460800)
                     (both are meaningless on a board's native USB-Serial-JTAG
                     port — /dev/ttyACM*, CDC-ACM — where nothing is set)
  ESPTOOL            esptool command          (default: `esptool` on PATH, else
                     "<this python> -m esptool")
  ESP32_FIRMWARE_ROOT  relative firmware_dir values resolve against this
                     (default: the current directory)
  ESP32_FIRMWARE_ROOTS extra directories (os.pathsep-separated) a firmware_dir
                     may point into; anything outside ESP32_FIRMWARE_ROOT, these,
                     the upload dir and /nix/store is refused
  ESP32_READY_TIMEOUT_S  how long to wait for `@mt - ready` after a reset (default 20)
  PLUGIN_UPLOAD_DIR  where POST /uploads unpacks zips (default: <tmp>/mt-plugin-uploads)
  ESP32_FAKE_HUB     auto | on | off: when `device=hub` uses the software fake hub
                     (default auto: only while no `role: hub` board is attached)
  ESP32_FAKE_HUB_PORT  fake hub HTTP port   (default 8092)
  ESP32_FAKE_HUB_BIND  fake hub listen address (default 0.0.0.0: the real
                     sensor board reaches it over Wi-Fi; it is a device-protocol
                     endpoint with no file, flash or subprocess access)
  ESP32_FAKE_HUB_ADDR  IPv4 the fake hub advertises over mDNS and reports as its
                     `ip` (default FAKE_HUB_DEFAULT_ADDR in fake_hub.py, set
                     for the maintainer's network: set this for yours)
  ESP32_FAKE_HUB_MQTT_PORT  the fake hub's MQTT broker port, the app's live feed
                     (default 1883, 0 = any free port, `off` = no broker); it
                     listens on ESP32_FAKE_HUB_BIND and is advertised in mDNS
                     TXT `mqtt=` and /info.json `mqtt`
  ESP32_LOCK_DIR     per-node console-lock files shared with the ESP32-SENSOR
                     plugin (default /tmp/mt-esp32-locks)
  ESP32_ROLE_CACHE   JSON {board key -> role} shared with the ESP32-SENSOR
                     plugin (default /tmp/mt-esp32-roles.json)
  ESP32_STATE_DIR    the plugin's own state: build_defaults.json (the settings
                     of the last bundled-firmware flash) and the out-links of the firmware it builds (default
                     $XDG_STATE_HOME/monkeytester-esp32-server, else
                     ~/.local/state/monkeytester-esp32-server)
  ESP32_FIRMWARE_SRC the server firmware flake `flash` builds when it gets no
                     firmware_dir (default: firmware/ next to this file; a
                     read-only Nix store copy works)
  ESP32_NIX          the nix command for those builds (default: `nix` on PATH,
                     else /nix/var/nix/profiles/default/bin/nix or
                     ~/.nix-profile/bin/nix); without one, such a `flash` fails
                     with build_unavailable
"""

from __future__ import annotations

import glob
import os
import platform
import signal
import subprocess  # nosec B404 - argv lists only (esptool), never a shell
import sys
import threading
import time

import device_config as dc
import plugin_server as ps
import security
from board import (PORT_UART_BRIDGE, PORT_USB_SERIAL_JTAG, Board,  # noqa: F401
                   chip_model, port_kind)
# Re-exported: board ownership (locks, role cache, USB MAC) lives in its own
# module. The plugin calls these through this module's globals, so tests can
# still patch esp32_plugin.usb_mac.
from esp32_ownership import (LOCK_DIR_DEFAULT, ROLE_CACHE_DEFAULT, _lock_name,  # noqa: F401
                             lock_cache_read, lock_cache_write, try_lock_port, usb_mac)
# Re-exported: flasher_args.json / esptool argv / run_tool live in esp32_flash.
from esp32_flash import (CHIP_RE, ESPTOOL_RESET_MODES, FLASH_ADDR_RE,  # noqa: F401
                         WRITE_FLASH_OPTIONS, WRITE_FLASH_VALUE_RE, _bad_firmware,
                         _checked_image, _checked_write_flash_args, build_flash_argv,
                         esptool_chip_argv, esptool_command, esptool_reset_argv,
                         find_flasher_args, run_tool)
# The actions and GET /config are a mixin; their constants are re-exported.
from esp32_actions import (CONFIG_GET_TIMEOUT_S, CONFIG_PROTO,  # noqa: F401
                           READY_TIMEOUT_S, Esp32Actions)
from fake_hub import FAKE_HUB_DEFAULT_BIND, FAKE_HUB_ID, MAC_RE, FakeHub  # noqa: F401
from plugin_server import (Action, ActionError, ActionFailed, HttpError,  # noqa: F401
                           JobContext, Param, Plugin, PluginServer, Uploads)

VERSION = "0.1.0"

DEFAULT_GLOBS = {
    "linux": ["/dev/serial/by-id/*", "/dev/ttyUSB*", "/dev/ttyACM*"],
    "darwin": ["/dev/cu.usbserial-*", "/dev/cu.SLAB_USBtoUART*", "/dev/cu.wchusbserial*",
               "/dev/cu.usbmodem*"],
}
RESCAN_S = 5.0
FAKE_HUB_MODES = ("auto", "on", "off")
IDENTIFY_WAIT_S = 3.0
# A native USB-Serial-JTAG node vanishes and comes back after a chip reset.
USJ_REAPPEAR_S = float(os.environ.get("ESP32_USJ_REAPPEAR_S", "10"))
PLUGIN_NAME = "ESP32-SERVER"
PLUGIN_DEFAULT_PORT = 8093
# The board roles this plugin owns. The firmware's status field says `hub`,
# which stays the wire value; `server` is a `device=` alias. Sensor boards
# belong to the sibling ESP32-SENSOR plugin, never to this one.
OWNED_BOARD_ROLES = ("hub", "server")
OTHER_BOARD_ROLES = ("sensor",)
# After a missed discovery probe: how long to wait for the board's
# `@mt - ready` line (a port open resets a CP2102N board; it boots in <1 s).
IDENTIFY_READY_WAIT_S = 3.0
HERE = os.path.dirname(os.path.abspath(__file__))


def _default_state_dir() -> str:
    base = os.environ.get("XDG_STATE_HOME") or os.path.join(os.path.expanduser("~"),
                                                            ".local", "state")
    return os.path.join(base, "monkeytester-esp32-server")


def _env_int(name, default):
    try:
        return int(os.environ.get(name, default))
    except ValueError:
        return default


def _env_mqtt_port():
    """ESP32_FAKE_HUB_MQTT_PORT: a port (default 1883, 0 = any free one) or
    `off` (no broker: the fake serves HTTP only)."""
    raw = (os.environ.get("ESP32_FAKE_HUB_MQTT_PORT") or "").strip().lower()
    if raw == "off":
        return None
    return _env_int("ESP32_FAKE_HUB_MQTT_PORT", 1883) if raw else 1883


# ───────────────────────────── the plugin ─────────────────────────────


class Esp32Plugin(Esp32Actions, Plugin):
    """The `ESP32-SERVER` plugin: owns the `role: hub` boards ("server" boards)
    and the fake software server. Sensor boards belong to the sibling
    ESP32-SENSOR plugin."""
    name = PLUGIN_NAME
    version = VERSION
    capabilities = ["events", "uploads"]

    def __init__(self, ports=None, baud=None, flash_baud=None,
                 open_serial=None, firmware_root=None, rescan=True,
                 fake_hub_mode=None, fake_hub_port=None, fake_hub_bind=None,
                 fake_hub_address=None, mdns_advertiser=None, log=None,
                 lock_dir=None, role_cache=None, fake_mqtt_port=None,
                 state_dir=None, firmware_src=None):
        super().__init__()  # sets self.uploads (PLUGIN_UPLOAD_DIR or the default)
        # The plugin's own state (stored settings, build out-links) and the
        # bundled firmware `flash` builds when it gets no firmware_dir.
        self.state_dir = state_dir or os.environ.get("ESP32_STATE_DIR") or _default_state_dir()
        self.firmware_src = firmware_src or os.environ.get("ESP32_FIRMWARE_SRC") or \
            os.path.join(HERE, "firmware")
        self.stored = dc.StoredSettings(
            self.state_dir, os.path.join(self.firmware_src, "main", "Kconfig.projbuild"))
        self._build_lock = threading.Lock()  # one nix build at a time
        self.port_specs = ports if ports is not None else self._default_port_specs()
        self.baud = baud or _env_int("ESP32_BAUD", 115200)
        self.flash_baud = flash_baud or _env_int("ESP32_FLASH_BAUD", 460800)
        self.firmware_root = firmware_root or os.environ.get("ESP32_FIRMWARE_ROOT") or os.getcwd()
        self._open_serial = open_serial
        self._boards: dict[str, Board] = {}  # port -> Board
        self._lock = threading.Lock()
        self._error = None
        self.jobs = None  # set by main() / tests, to report `busy`
        # Cross-process board ownership (shared with ESP32-SENSOR): that plugin
        # must never open this plugin's boards' consoles (two reader threads on
        # one tty shred each other's bytes). A per-node flock says which plugin
        # has a console; the role cache lets this plugin skip a node whose role
        # already belongs to the other one. A plugin that finds a board of the
        # other role drops it and hands its lock over on the next rescan.
        self.lock_dir = lock_dir if lock_dir is not None else (
            os.environ.get("ESP32_LOCK_DIR") or LOCK_DIR_DEFAULT)
        self.role_cache = role_cache if role_cache is not None else (
            os.environ.get("ESP32_ROLE_CACHE") or ROLE_CACHE_DEFAULT)
        self._port_locks: dict[str, int] = {}  # port -> open lock fd
        self._cache_lock = threading.Lock()
        mode = (fake_hub_mode or os.environ.get("ESP32_FAKE_HUB") or "auto").strip().lower()
        if mode not in FAKE_HUB_MODES:
            raise ValueError(f"ESP32_FAKE_HUB must be auto, on or off (got {mode!r})")
        self.fake_hub_mode = mode
        self._fake_lock = threading.Lock()
        self.fake_hub: FakeHub | None = None
        if mode != "off":
            self.fake_hub = FakeHub(
                port=fake_hub_port if fake_hub_port is not None
                else _env_int("ESP32_FAKE_HUB_PORT", 8092),
                # LAN on purpose: the real sensor board reaches the fake hub
                # over Wi-Fi (SECURITY.md, "The fake hub").
                bind=fake_hub_bind or os.environ.get("ESP32_FAKE_HUB_BIND")
                or FAKE_HUB_DEFAULT_BIND,
                address=fake_hub_address or os.environ.get("ESP32_FAKE_HUB_ADDR") or None,
                # the app's live feed (server-protocol.md 4a); LAN on purpose too:
                # the phone connects over Wi-Fi
                mqtt_port=fake_mqtt_port if fake_mqtt_port is not None
                else _env_mqtt_port(),
                fw=VERSION, advertiser_factory=mdns_advertiser,
                log=log or (lambda m: print(m, flush=True)))
        self._actions = self._build_actions()
        self._scanned = False  # no fake-hub decision before the first scan found every board
        self.rescan()
        self._scanned = True
        self.update_fake_hub()
        if rescan:
            threading.Thread(target=self._rescan_loop, daemon=True).start()

    # ── discovery ──────────────────────────────────────────────

    @staticmethod
    def _default_port_specs() -> list:
        env = os.environ.get("ESP32_PORTS")
        if env:
            return [p.strip() for p in env.split(",") if p.strip()]
        return DEFAULT_GLOBS.get(platform.system().lower(), DEFAULT_GLOBS["linux"])

    def _candidate_ports(self) -> list:
        seen_real, ports = set(), []
        for spec in self.port_specs:
            matches = sorted(glob.glob(spec)) if any(c in spec for c in "*?[") else [spec]
            for p in matches:
                if not os.path.exists(p):
                    continue
                real = os.path.realpath(p)
                if real in seen_real:  # /dev/serial/by-id/x and /dev/ttyUSB0 are one board
                    continue
                seen_real.add(real)
                ports.append(p)
        return ports

    def rescan(self) -> None:
        ports = self._candidate_ports()
        open_errors = []  # ports that exist but can't be opened this scan
        with self._lock:
            known = dict(self._boards)
        for port, b in known.items():
            if not b.online and not b._paused.is_set():
                b.stop()
                self._drop_lock(port)
                with self._lock:
                    self._boards.pop(port, None)
                self.events.publish(b.id, "state", {"state": "removed", "port": port})
        # Keep cached roles current for the boards we own: a board reflashed
        # with the other role's firmware must be handed over, not hoarded.
        for b in list(self.boards()):
            if b.online and not b._paused.is_set():
                self._cache_role(b)
                if b.mt and not self._owns(b.role):
                    # It answers status and says the other role: the firmware
                    # changed under us. Drop it; the other plugin adopts it.
                    b.stop()
                    self._drop_lock(b.port)
                    with self._lock:
                        self._boards.pop(b.port, None)
        for port in ports:
            with self._lock:
                known_board = self._boards.get(port)
            if known_board is not None:
                # Not identified yet (booting, or flashed with non-MT firmware since)?
                # Ask again, unless a job owns the board.
                if (known_board.mac is None and known_board.online
                        and not known_board._paused.is_set()
                        and not (self.jobs and self.jobs.is_busy(known_board.id))):
                    threading.Thread(target=self._identify, args=(known_board,),
                                     daemon=True).start()
                continue
            cached = self._cached_role(port)
            if cached and not self._owns(cached):
                continue  # known sensor node: skip without touching its console
            fd = try_lock_port(self.lock_dir, port) if self.lock_dir else False
            if fd is None:  # the other plugin has this console; retry next scan
                continue
            if fd is not False:
                with self._lock:
                    self._port_locks[port] = fd
            moved = self._moved_board(port, ports)
            if moved is not None:
                # The kernel re-created the interface under a new index: same board,
                # new node. Rebind it instead of registering the board twice.
                self._rebind(moved, port, fd)
                self.events.publish(moved.id, "state",
                                    {"state": "ready", "port": port,
                                     "port_kind": moved.kind})
                continue
            b = Board(port, self.baud, self.events, open_serial=self._open_serial,
                      mac=usb_mac(port), reset_tool=self._tool_hard_reset)
            try:
                b.start()
            except Exception as e:  # noqa: BLE001 - busy/permission: report, retry later
                open_errors.append(f"{port}: {e}")
                self._drop_lock(port)
                continue
            with self._lock:
                self._boards[port] = b
            threading.Thread(target=self._identify, args=(b,), daemon=True).start()
        if open_errors:
            self._error = "; ".join(open_errors)
        elif ports or not self.port_specs:
            self._error = None

    def _identify(self, b: Board) -> None:
        if not b.begin_identify():
            return  # an earlier identify of this board is still waiting
        try:
            self._identify_once(b)
        finally:
            b.end_identify()

    def _identify_once(self, b: Board) -> None:
        owned = False
        # Opening a CP2102N port resets the board, so the first `status` often
        # goes out while it is still booting and gets no reply. The firmware's
        # `@mt - ready` line (which carries the role) follows within a second:
        # take that as the answer instead of dropping the board, which would
        # close the port, reset the board again on the next rescan, and loop.
        if b.probe() or b.wait_ready_status(IDENTIFY_READY_WAIT_S):
            self._cache_role(b)
            owned = self._owns(b.role)
        if not owned:
            # Sensor board — or a board that never answers MT control, which
            # counts as a sensor: give the console back; ESP32-SENSOR adopts
            # it on its next rescan.
            b.stop()
            self._drop_lock(b.port)
            with self._lock:
                self._boards.pop(b.port, None)
            return
        if b.mac:
            b.id = b.mac
        self.events.publish(b.id, "state", {"state": "ready", "port": b.port,
                                            "port_kind": b.kind,
                                            "mt_control": True, "role": b.role})
        self.update_fake_hub()

    # ── the device node can move (native USB-Serial-JTAG) ─────────

    def _rebind(self, b: Board, port: str, fd=None) -> None:
        """Point the Board and the port map at a new node. The MAC is the board's
        identity, so this is the same board: jobs, events and `device=` refs
        follow it; `details.port` says which node it is on now."""
        with self._lock:
            self._boards.pop(b.port, None)
            self._boards[port] = b
        self._drop_lock(b.port)  # release the old node's lock
        if fd is None and self.lock_dir:
            # A node found after esptool's reset (_reopen_after_tool) comes
            # without a lock: take it, or the board's console would be left
            # unlocked for the sibling plugin.
            fd = try_lock_port(self.lock_dir, port)
        if fd is not None and fd is not False:
            self._port_locks[port] = fd
        b.rebind(port)

    def _moved_board(self, port: str, ports: list) -> Board | None:
        """A Board whose MAC matches this node's USB metadata and whose own node
        is gone: the kernel re-created the interface under a new index. Skipped
        while a job owns the board (that job has the port)."""
        mac = usb_mac(port)
        if not mac:
            return None
        for b in self.boards():
            if b.mac != mac or b.kind != port_kind(port):
                continue
            if self.jobs and self.jobs.is_busy(b.id):
                continue
            if any(os.path.realpath(p) == os.path.realpath(b.port) for p in ports):
                continue
            return b
        return None

    # ── cross-process board ownership (shared with ESP32-SENSOR) ─

    def _owns(self, role: str) -> bool:
        return role in OWNED_BOARD_ROLES

    def _drop_lock(self, port: str) -> None:
        """Close this port's lock fd, releasing the flock for the other plugin."""
        fd = self._port_locks.pop(port, None)
        if fd is not None:
            try:
                os.close(fd)
            except OSError:
                pass

    def _cache_role(self, b: Board) -> None:
        if not self.role_cache:
            return
        keys = [os.path.realpath(b.port)]
        if b.mac:
            keys.append(b.mac)
        with self._cache_lock:
            for key in keys:
                lock_cache_write(self.role_cache, key, b.role)

    def _cached_role(self, port: str):
        """The role the cache attributes to this node (by MAC when the node
        carries one, else by its real device path), or None when unknown."""
        if not self.role_cache:
            return None
        key = usb_mac(port) or os.path.realpath(port)
        return lock_cache_read(self.role_cache).get(key)

    def _node_after_reset(self, b: Board) -> str | None:
        """The node that took over `b`'s interface after esptool's hard reset
        moved it (an index change on a native port), or None when the node is
        still there or which node it is can't be told."""
        ports = self._candidate_ports()
        real = os.path.realpath(b.port)
        if any(os.path.realpath(p) == real for p in ports):
            return None
        bound = {os.path.realpath(bb.port) for bb in self.boards() if bb is not b}
        cands = [p for p in ports
                 if os.path.realpath(p) not in bound and port_kind(p) == b.kind]
        if b.mac:
            exact = [p for p in cands if usb_mac(p) == b.mac]
            if exact:
                return exact[0]
            if any(usb_mac(p) for p in cands):  # metadata says: other boards
                return None
        return cands[0] if len(cands) == 1 else None

    def _reopen_after_tool(self, ctx: JobContext | None, b: Board) -> None:
        """Reopen the port after esptool, which ends with its own hard reset.

        On a native USB-Serial-JTAG port that reset makes the chip drop off the
        bus: the node (and its by-id link) vanishes for a moment and comes back,
        possibly under a new index, and udev may not have set its permissions
        yet. Wait for it (USJ_REAPPEAR_S) and retry the open until then instead
        of failing the job on the first try."""
        if b.kind == PORT_UART_BRIDGE:
            b.resume()
            return
        deadline = time.monotonic() + USJ_REAPPEAR_S
        time.sleep(0.3)  # let the old node go away before looking for it
        last = None
        while True:
            new = self._node_after_reset(b)
            if new:
                self._rebind(b, new)
                if ctx:
                    ctx.log(f"the kernel re-created the interface as {new} "
                            f"(still the board {b.id})")
            real = os.path.realpath(b.port)
            if any(os.path.realpath(q) == real for q in self._candidate_ports()):
                try:
                    b.resume()
                    return
                except Exception as e:  # noqa: BLE001 - node not ready yet
                    last = e
            if time.monotonic() >= deadline:
                if last is not None:
                    raise last
                raise ActionError(f"{b.port} did not come back within "
                                  f"{USJ_REAPPEAR_S:g} s after the reset",
                                  code="port_error")
            time.sleep(0.2)

    def _tool_hard_reset(self, b: Board, ctx: JobContext | None) -> None:
        """Reset a board whose port has no RTS pin (native USJ): esptool on that
        same port, which ends with esptool's own hard reset. esptool has no
        `probe`/`info` command in v5.x; an identify command writes nothing, and
        ESP32-C3 has no chip id (esptool falls back to the MAC) — not a failure.
        After it the node may have moved, so the Board rebinds before resuming."""
        argv = esptool_reset_argv(b.port)
        b.pause()
        try:
            if ctx is None:  # outside a job: no transcript to pump into
                proc = subprocess.run(argv, stdout=subprocess.PIPE,  # nosec B603 - argv list
                                      stderr=subprocess.STDOUT, text=True,
                                      errors="replace", check=False)
                rc, out = proc.returncode, proc.stdout
            else:
                rc, out = run_tool(ctx, argv)
        finally:
            self._reopen_after_tool(ctx, b)
        if rc != 0:
            tail = "\n".join(out.splitlines()[-5:])
            raise ActionError(f"esptool reset exited {rc} on {b.port}: {tail}",
                              code="reset_failed")

    # ── the fake hub ──────────────────────────────────────────

    def _identifying(self) -> list:
        return [b for b in self.boards() if b.online and b.mt is None]

    def update_fake_hub(self) -> None:
        """Start/stop the fake hub. `on`: always running. `auto`: running while no
        `role: hub` board is attached (decided once every board has answered or
        failed its status probe), so sensors and the app move to a real hub as soon
        as one appears. `off`: never."""
        hub = self.fake_hub
        if hub is None or not self._scanned:
            return
        with self._fake_lock:
            if self.fake_hub_mode == "on":
                want = True
            else:
                if self._identifying():
                    return
                want = not any(b.role == "hub" for b in self.boards() if b.online)
            if want and not hub.active:
                try:
                    hub.start()
                except OSError:
                    self.events.publish(hub.id, "state", {"state": "error", "error": hub.error})
                    return
                self.events.publish(hub.id, "state", {"state": "ready", "role": "hub",
                                                      "fake": True, "url": hub.url})
            elif not want and hub.active:
                hub.stop()
                self.events.publish(hub.id, "state", {"state": "removed", "role": "hub",
                                                      "fake": True,
                                                      "reason": "a hub board is attached"})

    def _fake_hub_json(self) -> dict:
        hub = self.fake_hub
        busy = bool(self.jobs and self.jobs.is_busy(hub.id))
        st = hub.status()
        return {"id": hub.id, "kind": "esp32", "model": "fake hub",
                "state": "busy" if busy else "ready",
                "details": {"role": "hub", "fake": True, "mac": hub.mac, "url": hub.url,
                            "device": st["device"], "ip": st["ip"], "port": st["port"],
                            "sensors": st["sensors"], "rules": st["rules"],
                            "mdns": st["mdns"], "mqtt_port": st["mqtt_port"],
                            "mqtt_state": st["mqtt_state"],
                            "mqtt_clients": st["mqtt_clients"],
                            "clock": st["clock"], "clock_mode": st["clock_mode"],
                            "time": st["time"]}}

    def close(self) -> None:
        if self.fake_hub is not None:
            self.fake_hub.stop()  # unregister the fake server's mDNS name
        for port in list(self._port_locks):
            self._drop_lock(port)  # give the boards back to ESP32-SENSOR

    def _rescan_loop(self) -> None:
        while True:
            time.sleep(RESCAN_S)
            try:
                self.rescan()
                self.update_fake_hub()
            except Exception as e:  # noqa: BLE001
                self._error = f"rescan failed: {e}"

    def boards(self) -> list:
        with self._lock:
            return list(self._boards.values())

    # ── Plugin interface ──────────────────────────────────────

    def devices(self) -> list:
        out = []
        for b in self.boards():
            busy = bool(self.jobs and self.jobs.is_busy(b.id))
            out.append(b.to_json(busy))
        if self.fake_hub is not None and self.fake_hub.active:
            out.append(self._fake_hub_json())
        return out

    def device_error(self):
        if self._error:
            return self._error
        if self.fake_hub is not None and self.fake_hub.error:
            return f"fake hub: {self.fake_hub.error}"
        return None

    def _wait_identified(self) -> None:
        end = time.monotonic() + IDENTIFY_WAIT_S
        while self._identifying() and time.monotonic() < end:
            time.sleep(0.05)

    def resolve_device(self, ref):
        """`device=` is a MAC (or serial port), `hub`/`server` or omitted: this
        plugin only owns hub/server boards and the fake server; sensor boards
        belong to the ESP32-SENSOR plugin."""
        try:
            ref = security.check_device_ref(
                ref, [b.port for b in self.boards()] + [FAKE_HUB_ID])
        except ValueError as e:
            # Same answer as any other unknown board (PLUGIN_API.md), with the reason.
            raise HttpError(404, "unknown_device", f"no board like that: {e}") from None
        if ref in (None, "", "hub", "server"):
            return self._resolve_hub()
        if ref == "sensor":
            raise HttpError(404, "wrong_plugin",
                            "sensor boards belong to the ESP32-SENSOR plugin; "
                            "this plugin only owns hub/server boards and the fake server")
        hub = self.fake_hub
        if hub is not None and isinstance(ref, str) and ref.lower() in (hub.id, hub.mac):
            if not hub.active:
                raise HttpError(404, "unknown_device",
                                "the fake hub isn't running (a hub board is attached, or "
                                f"it failed to start: {hub.error})")
            return hub.id, hub
        for b in self.boards():
            if ref in (b.id, b.mac, b.port) or os.path.realpath(str(ref)) == os.path.realpath(b.port):
                return b.id, b
        raise HttpError(404, "unknown_device", f"no board {ref!r}")

    def _resolve_hub(self):
        hub = self.fake_hub
        if self.fake_hub_mode == "on":
            self.update_fake_hub()
            if not hub.active:
                raise HttpError(404, "unknown_device", f"the fake hub isn't running: {hub.error}")
            return hub.id, hub
        self._wait_identified()
        hubs = [b for b in self.boards() if b.role == "hub"]
        if len(hubs) == 1:
            return hubs[0].id, hubs[0]
        if len(hubs) > 1:
            raise HttpError(400, "bad_request",
                            f"{len(hubs)} hub boards attached; pass device=<mac> "
                            f"({', '.join(b.id for b in hubs)})")
        if hub is None:
            raise HttpError(404, "unknown_device",
                            "no hub board attached (and ESP32_FAKE_HUB=off)")
        self.update_fake_hub()
        if not hub.active:
            raise HttpError(404, "unknown_device", f"no hub board attached and the fake hub "
                            f"isn't running: {hub.error}")
        return hub.id, hub

    def firmware_roots(self) -> list:
        """Where a firmware_dir may point: ESP32_FIRMWARE_ROOT, the extra
        ESP32_FIRMWARE_ROOTS, the upload dir, and /nix/store (a Nix `result`
        link resolves there; the store is world-readable anyway)."""
        roots = [self.firmware_root, self.uploads.root]
        roots += [r for r in os.environ.get("ESP32_FIRMWARE_ROOTS", "").split(os.pathsep) if r]
        if os.path.isdir("/nix/store"):
            roots.append("/nix/store")
        return roots

    def resolve_path(self, value: str) -> str:
        if value.startswith("upload:"):
            return self.uploads.resolve(value)
        try:
            return security.contained_path(value, self.firmware_root, self.firmware_roots())
        except ValueError as e:
            raise HttpError(400, "bad_request", f"firmware_dir: {e}") from None

    def actions(self) -> dict:
        return self._actions


def main() -> None:
    # Bind/token policy first, before any board is opened: a non-loopback bind
    # without a (long enough) PLUGIN_TOKEN refuses to start (SECURITY.md).
    bind, token = security.bind_and_token_from_env()
    err = security.bind_policy_error(bind, token)
    if err:
        print(f"{PLUGIN_NAME}: {err}", file=sys.stderr, flush=True)
        sys.exit(2)
    plugin = Esp32Plugin()
    server = PluginServer(plugin, bind, _env_int("PLUGIN_PORT", PLUGIN_DEFAULT_PORT), token)
    plugin.jobs = server.jobs
    # systemd/launchd stop with SIGTERM: exit through `finally` so the fake
    # server's mDNS name is dropped and the board locks are released.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    print(f"MonkeyTester {plugin.name} {VERSION} (contract {ps.CONTRACT} "
          f"v{ps.CONTRACT_VERSION}) on {bind}:{server.port} "
          f"(token {'required' if token else 'off'}); ports {plugin.port_specs}; "
          f"fake server {plugin.fake_hub_mode}", flush=True)
    for b in plugin.boards():
        print(f"  board on {b.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        plugin.close()  # mDNS goodbye + release the board console locks


if __name__ == "__main__":
    main()
