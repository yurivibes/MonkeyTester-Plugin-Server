"""The ESP32-SERVER plugin's actions and its GET /config document.

`Esp32Actions` is a mixin of `esp32_plugin.Esp32Plugin`: the six actions
(`flash`, `reset`, `factory-reset`, `expect`, `clear`, `forget`; ACTIONS.md),
the bundled-firmware build behind `flash` and `config_get`. It uses the
plugin's state (`boards()`, `jobs`, `stored`, `firmware_src`, `state_dir`,
`flash_baud`, `_build_lock`, `_owns`, `_reopen_after_tool`). Split out of
esp32_plugin.py, which re-exports the constants here.
"""

from __future__ import annotations

import os
import threading
import time

import device_config as dc
from board import PORT_UART_BRIDGE, Board, chip_model
from esp32_flash import build_flash_argv, esptool_chip_argv, find_flasher_args, run_tool
from fake_hub import MAC_RE, FakeHub
from plugin_server import Action, ActionError, ActionFailed, JobContext, Param


def _env_float(name, default):
    """Like esp32_plugin._env_int: an unset, empty or non-numeric value gives
    the default (a float() at import time crashed the plugin's start)."""
    try:
        return float(os.environ.get(name) or default)
    except ValueError:
        return float(default)


READY_TIMEOUT_S = _env_float("ESP32_READY_TIMEOUT_S", 20)
# GET /config: how long each board gets to answer `config get`.
CONFIG_GET_TIMEOUT_S = 2.0
# Oldest MT control proto that answers `config get` (proto 3; read-only since
# proto 4, the firmware in firmware/).
CONFIG_PROTO = 3


class Esp32Actions:
    """The actions of `Esp32Plugin` (mixed in before `plugin_server.Plugin`)."""

    def _build_actions(self) -> dict:
        acts = [
            Action("flash",
                   "Write firmware to the board, then wait for the firmware's `@mt - ready` "
                   "line. With `firmware_dir`: a prebuilt ESP-IDF build directory (containing "
                   "flasher_args.json, e.g. a Nix `result/` or `result/build`). Without it: "
                   "the plugin builds its bundled server firmware (`nix build` of firmware/, "
                   "target from the board's chip) with the network settings given here, "
                   "the rest from the plugin's stored values (those of the last bundled-"
                   "firmware flash that passed; a left-out wifi_password keeps the stored "
                   "one, an empty one is an open network), and flashes that. After it "
                   "passes, the flashed values become the stored values. This is the only "
                   "way to change a board's network settings.",
                   self.act_flash,
                   {"firmware_dir": Param("path", "prebuilt build directory on the plugin host, "
                                          "or upload:<id>; leave out to build the bundled "
                                          "firmware"),
                    "variant": Param("enum", "bundled build: release-test (MT control) "
                                     "or release (no MT control)",
                                     default=dc.DEFAULT_VARIANT, values=list(dc.VARIANTS)),
                    **self._settings_params("bundled build: "),
                    "erase": Param("bool", "erase the whole flash first (also clears NVS)",
                                   default=False),
                    "wait_ready": Param("bool", "require the MT ready line after boot "
                                        "(default true; false for variant=release, which "
                                        "has no MT control)"),
                    "baud": Param("int", "esptool baud rate", default=None)},
                   default_timeout_ms=900_000, secret=("wifi_password",)),
            Action("reset", "Hard-reset the board through EN and wait until it is ready. "
                   "Clears every expectation.",
                   self.act_reset,
                   {"wait_ready": Param("bool", "require the MT ready line", default=True)},
                   default_timeout_ms=30_000),
            Action("factory-reset",
                   "Put the board back to factory settings: forget the provisioned Wi-Fi "
                   "network, drop every rule, reboot, and wait until it is ready. Use it as a "
                   "test's first device step.",
                   self.act_factory_reset, default_timeout_ms=30_000),
            Action("expect",
                   "Apply changes to how the device answers the app: each line of `script` is "
                   "sent as a rule, on top of the rules already loaded (state only what "
                   "changes; `<METHOD> <path> -> normal` undoes one rule, `clear` undoes all). "
                   "The rule language is the firmware's (sensor firmware "
                   "docs/mt-control.md, hub-protocol.md section 6): HTTP rules go to "
                   "device=hub (the fake hub applies them itself), `report`/`temp`/`wifi` "
                   "directives to the sensor. Blank and # lines are skipped. Stops at the "
                   "first line the device rejects. On a hub board it first asks for a fresh "
                   "`status` and fails at once (not_on_network) when the board has no IP.",
                   self.act_expect,
                   {"script": Param("string", "rule lines, one per line (the test's inline "
                                    "block)", required=True)},
                   default_timeout_ms=30_000),
            Action("clear", "Drop every expectation: the board behaves normally again.",
                   self.act_clear, default_timeout_ms=10_000),
            Action("forget",
                   "Hub only (device=hub): forget a sensor, like DELETE /devices/<mac> "
                   "(registry entry and history). A sensor that still reports registers "
                   "again on its next report.",
                   self.act_forget,
                   {"mac": Param("string", "the sensor's MAC (aa:bb:cc:dd:ee:ff)",
                                 required=True)},
                   default_timeout_ms=10_000),
        ]
        return {a.name: a for a in acts}

    @staticmethod
    def _settings_params(prefix: str) -> dict:
        return {
            "wifi_ssid": Param("string", prefix + "Wi-Fi network (at most 32 bytes)"),
            "wifi_password": Param("string", prefix + "WPA2 password: empty (open network) "
                                   "or 8-64 bytes; leave out to keep the stored one; "
                                   "never shown back"),
            "ip": Param("string", prefix + "static IPv4 address, or dhcp"),
            "netmask": Param("string", prefix + "static netmask (e.g. 255.255.255.0)"),
            "gateway": Param("string", prefix + "default route"),
            "dns": Param("string", prefix + "resolver (empty = the gateway)"),
        }

    # helpers

    @staticmethod
    def _fake(ctx: JobContext) -> FakeHub | None:
        return ctx.device if isinstance(ctx.device, FakeHub) else None

    def _not_on_fake_hub(self, ctx: JobContext, action: str) -> None:
        if self._fake(ctx):
            raise ActionError(f"{action} is not supported on the fake hub (it is software on "
                              "the plugin host: no firmware, reset line or radio)",
                              code="unsupported")

    @staticmethod
    def _rule_rejected(n: int, rule: str, msg) -> ActionFailed:
        return ActionFailed(
            f"rule {n} rejected by the board: {msg}: {rule} "
            f"(lines 1-{n - 1} of this block were applied)" if n > 1 else
            f"rule {n} rejected by the board: {msg}: {rule}",
            code="rule_rejected",
            result={"line": n, "rule": rule, "error": msg, "applied": n - 1})

    def _wait_ready_line(self, ctx: JobContext, b: Board, since_seq: int,
                         probe_after: float | None = None) -> dict:
        """Wait for `@mt - ready` after `since_seq`. With `probe_after`, a board that
        answers `status` after that many seconds also counts: the ready line can
        be printed before the port is reopened after esptool's reset."""
        start = time.monotonic()
        end = start + min(READY_TIMEOUT_S, max(ctx.remaining(), 0))
        while b.last_ready_seq <= since_seq:
            ctx.check()
            if probe_after is not None and time.monotonic() - start > probe_after:
                probe_after = None  # once
                reply = None
                try:
                    reply = b.request(ctx, "status", timeout=1.5)
                except ActionFailed:
                    pass
                if reply is not None and reply.ok:
                    ctx.log("ready line not seen (printed before the port reopened); "
                            "board answers status")
                    if b.mac and b.id != b.mac:
                        b.id = b.mac
                    return dict(reply.payload)
            if time.monotonic() > end:
                raise ActionFailed("the board didn't print `@mt - ready` after boot "
                                   "(crashed, or firmware built without MT_CONTROL)",
                                   code="not_ready")
            time.sleep(0.05)
        ctx.log("board is ready")
        if b.mac and b.id != b.mac:
            b.id = b.mac
        return dict(b.status or {})

    # ── building the bundled firmware ─────────────────────────

    def _detect_chip(self, ctx: JobContext, b: Board) -> str:
        """The board's chip from `esptool chip-id` (ESP32-C3, ESP32, ...)."""
        argv = esptool_chip_argv(b.port)
        b.pause()
        try:
            rc, out = run_tool(ctx, argv)
        finally:
            try:
                self._reopen_after_tool(ctx, b)
            except Exception as e:  # noqa: BLE001
                raise ActionError(f"couldn't reopen {b.port} after esptool: {e}",
                                  code="port_error") from None
        if rc != 0:
            tail = "\n".join(out.splitlines()[-5:])
            raise ActionError(f"esptool chip-id exited {rc}: {tail}", code="chip_unknown")
        chip = dc.chip_from_esptool(out)
        if not chip:
            raise ActionError("esptool chip-id didn't say which chip this is",
                              code="chip_unknown")
        b.model = chip_model(chip)
        return chip

    def _build_bundled(self, ctx: JobContext, b: Board, p: dict) -> tuple[str, dict, dict]:
        """nix build of the bundled firmware for this board's chip with the
        settings (params over the stored values over Kconfig defaults). Returns
        the out-link, what was built (no password) and the full settings."""
        variant = p.get("variant") or dc.DEFAULT_VARIANT
        try:
            given = dc.checked_settings(p)
        except ValueError as e:
            raise ActionError(str(e), code="bad_request") from None
        nix = dc.nix_command()
        if nix is None:
            raise ActionError("can't build the firmware: nix is not on the plugin's PATH "
                              "(install Nix, or set ESP32_NIX); pass a prebuilt "
                              "firmware_dir instead", code="build_unavailable")
        if not os.path.isfile(os.path.join(self.firmware_src, "flake.nix")):
            raise ActionError(f"can't build the firmware: no flake.nix in {self.firmware_src} "
                              "(ESP32_FIRMWARE_SRC)", code="build_unavailable")
        settings = self.stored.effective()
        settings.update(given)
        chip = self._detect_chip(ctx, b)
        target = dc.target_for_chip(chip)
        if target is None:
            raise ActionError(f"the bundled firmware has no build for {chip} "
                              "(ESP32-C3 and ESP32 only)", code="unsupported_chip")
        builds = os.path.join(self.state_dir, "builds")
        os.makedirs(builds, mode=0o700, exist_ok=True)
        out_link = os.path.join(builds, f"firmware-{target}-{variant}")
        argv = dc.nix_build_argv(nix, self.firmware_src, target, variant, out_link)
        env = dict(os.environ)
        env.update(dc.build_env(settings))
        shown = dc.public(settings)
        ctx.log(f"building {variant} for {chip}: " + ", ".join(
            f"{k}={v}" for k, v in shown.items()))
        while not self._build_lock.acquire(timeout=0.2):  # one build at a time
            ctx.check()
        try:
            rc, out = run_tool(ctx, argv, env=env)
        finally:
            self._build_lock.release()
        if rc != 0:
            tail = "\n".join(out.splitlines()[-dc.BUILD_TAIL_LINES:])
            raise ActionError(f"nix build exited {rc}:\n{tail}", code="build_failed")
        return out_link, {"variant": variant, "target": target, "chip": chip,
                          "settings": shown, "store_path": os.path.realpath(out_link)}, settings

    def act_flash(self, ctx: JobContext, p: dict):
        self._not_on_fake_hub(ctx, "flash")
        b: Board = ctx.device
        built = settings = None
        if p["firmware_dir"]:
            extra = [k for k in dc.SETTINGS if p.get(k) is not None]
            if p.get("variant") not in (None, dc.DEFAULT_VARIANT):
                extra.append("variant")
            if extra:
                raise ActionError(f"{', '.join(extra)}: only for a firmware the plugin "
                                  "builds (leave out firmware_dir)", code="bad_request")
            firmware_dir = p["firmware_dir"]
        else:
            firmware_dir, built, settings = self._build_bundled(ctx, b, p)
        build_dir, args = find_flasher_args(firmware_dir)
        argv = build_flash_argv(b.port, build_dir, args,
                                p["baud"] or self.flash_baud, p["erase"], b.kind)
        ctx.log(f"flashing {build_dir} -> {b.port}")
        b.pause()
        try:
            rc, out = run_tool(ctx, argv)
        finally:
            seq = b.line_seq
            try:
                self._reopen_after_tool(ctx, b)
            except Exception as e:  # noqa: BLE001
                raise ActionError(f"couldn't reopen {b.port} after flashing: {e}",
                                  code="port_error") from None
        if rc != 0:
            tail = "\n".join(out.splitlines()[-5:])
            raise ActionError(f"esptool exited {rc}: {tail}", code="flash_failed")
        chip = (args.get("extra_esptool_args") or {}).get("chip")
        if chip:
            b.model = chip.upper().replace("ESP32C", "ESP32-C").replace("ESP32S", "ESP32-S")
        result = {"firmware_dir": build_dir, "chip": chip}
        wait_ready = p["wait_ready"]
        if built is not None:
            result["build"] = built
            if wait_ready is None:
                wait_ready = built["variant"] != "release"  # no MT control in release
        if wait_ready is None:
            wait_ready = True
        if wait_ready:
            # esptool resets the board at the end; the port reopened right after.
            result["status"] = self._wait_ready_line(ctx, b, seq, probe_after=3.0)
        if settings is not None:
            # Passed: the flashed values are the stored values from now on (a
            # firmware_dir flash never touches them).
            self.stored.store(settings)
            result["stored"] = True
            ctx.log("stored the flashed settings")
        return result

    # ── GET /config ───────────────────────────────────────────

    def _board_config(self, b: Board) -> dict:
        st = b.status or {}
        entry = {"mac": b.mac, "device": st.get("device"), "chip": b.model,
                 "port": b.port, "fake": False, "config": None, "password_set": None,
                 "error": None}
        if b._paused.is_set() or (self.jobs and self.jobs.is_busy(b.id)):
            # esptool has the port, or a job (a test step) is driving the board:
            # don't put a `config get` on its console in the middle of it.
            entry["error"] = "busy"
            return entry
        try:
            reply = b.request(None, "config get", timeout=CONFIG_GET_TIMEOUT_S)
        except (ActionFailed, ActionError):
            entry["error"] = "no_answer"
            return entry
        payload = reply.payload if isinstance(reply.payload, dict) else {}
        if not reply.ok or not isinstance(payload.get("config"), dict):
            entry["error"] = ("proto_too_old" if payload.get("error") == "unknown command"
                              else "no_answer")
            return entry
        cfg = payload["config"]
        entry["config"] = {k: cfg[k] if isinstance(cfg.get(k), str) else ""
                           for k in dc.READABLE}
        entry["password_set"] = bool(payload.get("password_set"))
        return entry

    def config_get(self) -> dict:
        boards = [b for b in self.boards()
                  if b.online and b.mt and self._owns(b.role)]
        entries: list = [None] * len(boards)

        def read(i, b):
            entries[i] = self._board_config(b)

        threads = [threading.Thread(target=read, args=(i, b), daemon=True)
                   for i, b in enumerate(boards)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(CONFIG_GET_TIMEOUT_S + 2)
        for i, b in enumerate(boards):
            if entries[i] is None:  # stuck past its timeout
                entries[i] = {"mac": b.mac, "device": (b.status or {}).get("device"),
                              "chip": b.model, "port": b.port, "fake": False,
                              "config": None, "password_set": None,
                              "error": "no_answer"}
        return {"device_config": True,
                "settings": list(dc.SETTINGS),
                "variants": list(dc.VARIANTS),
                "boards": entries}

    def act_reset(self, ctx: JobContext, p: dict):
        self._not_on_fake_hub(ctx, "reset")
        b: Board = ctx.device
        seq = b.line_seq
        if b.kind == PORT_UART_BRIDGE:
            ctx.log("pulsing EN (RTS)")
        else:
            ctx.log(f"no RTS pin on a native port: resetting with esptool on {b.port}")
        b.hard_reset(ctx)
        if p["wait_ready"]:
            return {"status": self._wait_ready_line(ctx, b, seq)}
        return {}

    def act_factory_reset(self, ctx: JobContext, p: dict):
        hub = self._fake(ctx)
        if hub:
            hub.factory_reset()
            ctx.log("fake hub: registry, history and rules erased")
            return {"status": hub.status()}
        b: Board = ctx.device
        seq = b.line_seq
        reply = b.command(ctx, "factory-reset")
        if not (isinstance(reply, dict) and reply.get("rebooting")):
            raise ActionFailed(f"unexpected reply to factory-reset: {reply}",
                               result={"reply": reply})
        status = self._wait_ready_line(ctx, b, seq)
        if status.get("rules"):
            raise ActionFailed(f"board still has {status['rules']} rule(s) after reboot",
                               result={"status": status})
        if status.get("role") == "hub":
            ctx.log(f"factory settings: {status.get('sensors')} sensor(s) known")
        else:
            ctx.log(f"factory settings: station ssid {status.get('ssid')!r}, "
                    f"provisioning ssid {status.get('ap_ssid')!r}")
        return {"status": status}

    @staticmethod
    def _require_network(ctx: JobContext, b: Board) -> dict:
        """Fail the step now when the hub board has no IP: its rules only matter
        to an app that reaches it over Wi-Fi, and an accepted rule on an
        unreachable board passes here and fails later somewhere unrelated.

        Asks the board for a FRESH `status` over MT control. The cached status
        can't be used: the firmware prints `@mt - ready` (ip "") right after
        boot, seconds before Wi-Fi gets its lease, and nothing updates that
        cache afterwards. The reply also refreshes the cache (Board._learn), so
        `GET /devices` shows the current ip from then on. Firmware whose status
        has no `ip` field at all can't be checked: logged, not failed."""
        status = b.command(ctx, "status")
        if not isinstance(status, dict) or "ip" not in status:
            ctx.log("the board's status has no `ip` field: can't check that it is "
                    "on the network")
            return status if isinstance(status, dict) else {}
        if status.get("ip"):
            return status
        ssid = status.get("ssid") or ""
        where = f"Wi-Fi ssid {ssid}, no IP" if ssid else "no Wi-Fi network provisioned, no IP"
        name = b.mac or b.id
        raise ActionFailed(f"hub {name} is not on the network ({where}); the app can't "
                           "reach it", code="not_on_network",
                           result={"ip": "", "ssid": ssid, "applied": 0, "status": status})

    def act_expect(self, ctx: JobContext, p: dict):
        """Apply a block of changes. Nothing is cleared first: rules accumulate on
        the board until a later block overrides them, `-> normal` removes one, or
        `clear` drops them all. On a hub board the board must be on the network
        (a fresh `status` with an ip) before any rule goes out."""
        rules = [ln.strip() for ln in p["script"].splitlines()]
        rules = [ln for ln in rules if ln and not ln.startswith("#")]
        if not rules:
            raise ActionError("script has no rules", code="bad_request")
        hub = self._fake(ctx)
        if not hub:
            board: Board = ctx.device
            self._require_network(ctx, board)
        count = None
        for n, rule in enumerate(rules, 1):
            if hub:
                ctx.log(f"fake hub <- rule {rule}")
                try:
                    count = hub.add_rule(rule)
                except ValueError as e:
                    raise self._rule_rejected(n, rule, str(e)) from None
                continue
            reply = ctx.device.request(ctx, "rule " + rule)
            if not reply.ok:
                msg = (reply.payload.get("error") if isinstance(reply.payload, dict)
                       else reply.payload)
                raise self._rule_rejected(n, rule, msg)
            if isinstance(reply.payload, dict):
                count = reply.payload.get("rules", count)
        return {"rules": count, "applied": len(rules)}

    def act_clear(self, ctx: JobContext, p: dict):
        hub = self._fake(ctx)
        if hub:
            hub.clear()
            return {"rules": 0}
        return ctx.device.command(ctx, "clear")

    def act_forget(self, ctx: JobContext, p: dict):
        mac = p["mac"].strip().lower()
        if not MAC_RE.match(mac):
            raise ActionError(f"bad mac {p['mac']!r} (expected aa:bb:cc:dd:ee:ff)",
                              code="bad_request")
        hub = self._fake(ctx)
        if hub:
            if not hub.forget(mac):
                raise ActionFailed(f"the hub doesn't know {mac}", code="device_error",
                                   result={"mac": mac})
            return {"forgotten": mac, "sensors": hub.status()["sensors"]}
        b: Board = ctx.device
        if b.role != "hub":
            raise ActionError("forget is a hub action; use device=hub", code="wrong_role")
        reply = b.command(ctx, f"forget {mac}")
        return {"forgotten": mac, "reply": reply}
