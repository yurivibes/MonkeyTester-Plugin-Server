# Architecture

MonkeyTester-Esp32-Server is the `ESP32-SERVER` device plugin for MonkeyTester. It owns the
`role: hub` ESP32 boards ("server" boards) plugged into its host. It builds and flashes their
firmware, drives them over the MT control serial protocol, and runs a **fake software server**
(HTTP :8092, MQTT :1883, mDNS `tshub-fake`) while no hub board is attached. The server firmware
itself (ESP-IDF, C) lives in `firmware/` of the same repo. For setup and usage, see
[README.md](README.md). For the actions, see [ACTIONS.md](ACTIONS.md). For the threat model, see
[SECURITY.md](SECURITY.md).

## Where it fits

```
                 plugin API (HTTP, :8093, X-Plugin-Token)
MonkeyTester ───────────────────────────────────────────────► esp32_plugin.py  (this repo)
 (viewer / CI)    PLUGIN_API.md, contract "monkeytester-plugin" v1   │
                                                                     │
   ┌────────────────────┬────────────────────┬───────────────────────┤
   ▼                    ▼                    ▼                       ▼
 serial (MT control)  esptool            host `nix build`        fake server
 /dev/ttyUSB*|ACM*    flash + reset      ./firmware#firmware-…   :8092 HTTP, :1883 MQTT
   │                                                             mDNS _tsserver._tcp
   ▼                                                                 ▲
 ESP32 hub board  ◄── firmware/ built from this repo                 │ Wi-Fi / LAN
 (real server)                                    sensor board, phone app ┘

 ESP32-SENSOR plugin (:8091, sibling repo) ── shares ──► ESP32_LOCK_DIR + ESP32_ROLE_CACHE
```

- MonkeyTester calls this plugin only through the plugin API. It never talks to the boards.
- The plugin calls serial ports, `esptool`, the host's `nix`, and (for the fake) listens on the LAN.
- The sensor boards and the phone app reach the **fake server** directly, as they would a real
  hub board. They never call the plugin API.
- The sibling ESP32-SENSOR plugin (MonkeyTester-Esp32-Sensor) owns the `role: sensor` boards. The
  two processes coordinate only through lock files and a role cache in `/tmp` (defaults).

## Components

```
┌─ esp32_plugin.py ─────────────────────────────────────────────────────┐
│  Esp32Plugin(Esp32Actions, Plugin)                                    │
│   rescan thread (5 s) ─► Board × N ─► board.py (serial, MT control)   │
│   locks + role cache ─► esp32_ownership.py                            │
│   esp32_actions.py: flash reset factory-reset expect clear forget,    │
│     GET /config ─► device_config.py (settings, nix build argv)        │
│     esptool / run_tool ─► esp32_flash.py                              │
│   FakeHub ─► fake_hub.py ─► fake_hub_rules.py, fake_hub_http.py,      │
│                             fake_mqtt.py (Broker)                     │
└───────────────▲───────────────────────────────────────────────────────┘
                │ subclass: actions(), devices(), resolve_device() …
┌─ plugin_server.py ────────────────────────────────────────────────────┐
│  HTTP handler · Uploads · Plugin interface · token check              │
│  plugin_jobs.py (JobManager, EventBus) · plugin_actions.py (schema)   │
│  uses security.py (bind/token policy, validators) and docs_page.py    │
└───────────────────────────────────────────────────────────────────────┘
```

| Path | Responsibility |
|---|---|
| `plugin_server.py` | Generic plugin API server: routes, `Uploads` (zip → `upload:<id>`), the `Plugin` interface, token check. No ESP32 code. Re-exports every name of `plugin_actions.py` and `plugin_jobs.py`. |
| `plugin_actions.py` | `Action`/`Param` schemas, param validation, the outcome exceptions (`ActionFailed`, `ActionError`, `JobTimeout`, `JobCancelled`, `HttpError`). |
| `plugin_jobs.py` | Jobs (states, watchdog, cancel, long-poll, retention after finishing), `EventBus` for `/events`. |
| `esp32_plugin.py` | The ESP32 plugin: board discovery, role ownership decisions, device resolution, fake-server lifecycle, `main()` and env parsing. Re-exports the names of the three `esp32_*` modules below. |
| `esp32_actions.py` | `Esp32Actions` mixin: the six actions, the bundled-firmware build, `GET /config`. |
| `esp32_flash.py` | `flasher_args.json` reading and checks, esptool argv (flash, reset, chip-id), `run_tool`. |
| `esp32_ownership.py` | Lock files (`try_lock_port`), role cache (`lock_cache_*`), `usb_mac`: the cross-process protocol with ESP32-SENSOR. |
| `board.py` | One board on one serial port: transport kind (`port_kind`: `uart-bridge` or `usb-serial-jtag`), reader thread, `@mt` request/reply, reset, probe. |
| `device_config.py` | The six network settings: validation (mirrors `firmware/main/mt_config.c`), Kconfig defaults, stored values (`build_defaults.json`), `SERVER_*` build env, `nix build` command. |
| `fake_hub.py` | Software hub: HTTP API answers (server-protocol sections 1-4), registry, history, `mqtt` and `clock` directives, MQTT topics, mDNS advertiser. |
| `fake_hub_rules.py` | The hub rule language (`parse_rule`, `hang`/`delay`/`sequence`) and the mock clock. |
| `fake_hub_http.py` | The fake hub's HTTP request handler: request limits, rule application. |
| `fake_mqtt.py` | MQTT 3.1.1 broker for the fake server (standard library only). |
| `security.py` | Bind/token policy and validators (MAC, serial port, job/upload ids, contained paths). Shared with the sibling plugin repo. |
| `docs_page.py` | Renders README.md for `GET /docs`. Copied verbatim into every MonkeyTester plugin. |
| `firmware/` | Server firmware: ESP-IDF C project, own `flake.nix`, protocol docs (`docs/server-protocol.md`, `docs/mt-control.md`), host tests (`test/host/run.sh`). Variants: `firmware-{c3,esp32}-{release,release-test}`. |
| `tests/` | `unittest` suite with fakes: `fake_board.py`, `fake_esptool.py`, `fake_nix.py`, `mqtt_client.py`. |
| `packaging/` | systemd user unit and macOS LaunchAgent plist. |
| `docs/firmware-config.md` | Spec for the network settings model. |
| `flake.nix` | `nix run` (plugin), `nix run .#tests`, dev shell. Targets x86_64/aarch64 Linux and Darwin. |

## Data and control flow

### 1. A test step runs an action (e.g. `expect`)

1. MonkeyTester posts `POST /jobs` with `device`, `action`, `params`, `timeout_ms`.
2. `plugin_server.py` checks the token, validates the device ref (`security.check_device_ref`)
   and the params against the `Action` schema, then starts a job thread. A watchdog enforces the
   timeout. Only one job per device runs at a time (`JobManager.is_busy`).
3. `Esp32Plugin.resolve_device` maps `hub`/`server` (the default) to the one hub board, or to the
   fake server when none is attached. `device=sensor` answers `wrong_plugin`.
4. The action runs. On a board it writes `@mt` command lines over serial (`Board.request`) and
   waits for the reply. On the fake it calls `FakeHub` directly.
5. The client polls `GET /jobs/<id>?wait=<0-60>`. Final states: `passed`, `failed`, `timeout`,
   `error`. Device events go out on `GET /events`.

`expect` relays rule lines to a real board without interpreting them. The fake server parses the
rules itself (`fake_hub.parse_rule`).

### 2. Board discovery and ownership

1. A rescan thread runs every `RESCAN_S` (5 s). It lists ports from `ESP32_PORTS` or the OS globs.
2. For each new port it takes a per-node lock file in `ESP32_LOCK_DIR`, opens a `Board`, and asks
   MT control for `status`.
3. `role: hub` → the plugin keeps the board (MAC learned from `status`, or from the USB serial
   number on a native port). `role: sensor`, or no answer → the board is probed, dropped, the
   lock is released, and the role is written to `ESP32_ROLE_CACHE` so the plugin skips it later.
   The sibling plugin then adopts it.
4. `update_fake_hub` starts the fake server while no hub board is present (`ESP32_FAKE_HUB=auto`)
   and stops it when one appears. `on` and `off` force either state.

### 3. Build and flash (`flash` without `firmware_dir`)

1. Params are merged: the step's keys, else the stored values from `build_defaults.json`, else
   the Kconfig defaults (`device_config.StoredSettings`). Every value is checked by
   `device_config.check`.
2. `esptool chip-id` picks the target (ESP32-C3 → `c3`, ESP32 → `esp32`).
3. The plugin runs `nix build --impure path:<firmware>#firmware-<target>-<variant>` with the
   `SERVER_*` env, one build at a time, with an out-link under the state dir.
4. The build dir goes through `build_flash_argv` (paths must stay inside the allowed roots) and
   `esptool write_flash`. The plugin then waits for `@mt - ready`.
5. On success the six values become the stored values. A flash with `firmware_dir` (a prebuilt
   directory or `upload:<id>`) never touches them.

### 4. The fake server

1. `FakeHub` serves the hub HTTP API on `ESP32_FAKE_HUB_PORT` (8092) and advertises
   `tshub-fake` as `_tsserver._tcp` through `zeroconf`, at `ESP32_FAKE_HUB_ADDR`.
2. A sensor `POST /report`s into an in-memory registry (max 16 sensors) and history.
3. The `Broker` on `ESP32_FAKE_HUB_MQTT_PORT` (1883) publishes `mt/system/time`, `mt/device/<mac>`
   and the info topic. What clients publish is dropped.
4. `expect` rules change responses, MQTT behaviour or the mock clock. `clear` drops them.

### Storage and auth

- State dir (`ESP32_STATE_DIR`): `build_defaults.json` (mode 0600, holds the Wi-Fi password in
  clear) and `builds/` out-links. Locks and role cache live in `/tmp` by default. Uploads live
  in `<tmp>/mt-plugin-uploads`. The fake server keeps everything in memory.
- Plugin API auth: `X-Plugin-Token` on every route except `GET /health`. Loopback bind
  (default) makes the token optional. A non-loopback bind without a token of 16+ characters
  exits with code 2. No TLS.
- The fake server has no auth, like the firmware.

## Key decisions

- **Generic server plus ESP32 subclass.** `plugin_server.py` knows nothing about boards. Why:
  the same contract is implemented by every MonkeyTester plugin. Tradeoff: ESP32 behaviour must
  fit the `Plugin` hooks.
- **Network settings are build-time only; Build & Flash is the only save** (`docs/firmware-config.md`,
  commit "Device config: Build & Flash is the only save"). Why: a board always runs what was
  flashed, so there is no hidden second layer (earlier: NVS `config set` and `POST /config`).
  Tradeoff: any change costs a rebuild and reflash (cold build: several minutes).
- **`expect` is a relay on boards.** The rule language belongs to the firmware, so the plugin
  does not parse it. Tradeoff: the fake server must re-implement it and stay in step.
- **Fake server instead of a second board.** App tests need a hub; the fake provides one with
  the same HTTP/MQTT/mDNS surface. It listens on the LAN on purpose, because real sensors and
  phones connect over Wi-Fi.
- **Firmware folded into this repo** (commit "Bring the server firmware into firmware/"). Why:
  plugin, fake and firmware protocol change together. Tradeoff: the firmware flake builds on
  Linux only.
- **Host `nix` is not bundled.** It must match the host's daemon and store. Tradeoff: `flash`
  without `firmware_dir` fails with `build_unavailable` where there is no nix.
- **Two plugins split boards by role** through lock files and a role cache, not a broker or
  IPC. Tradeoff: both repos must keep the `/tmp` defaults identical.
- **Standard library plus pyserial/esptool/zeroconf.** zeroconf is imported lazily so tests can
  mock it.

## Failure modes and operations

| Situation | What happens |
|---|---|
| No nix on the host | `flash` without `firmware_dir` fails (`build_unavailable`); prebuilt `firmware_dir` still works. |
| Board does not answer MT control | Treated as a sensor: dropped, lock released. A hub job on it reports `failed`. |
| Serial port vanishes or moves (native USB re-enumerates) | The rescan thread and `_rebind`/`_moved_board` re-find the board by MAC; otherwise the job ends `error`. |
| Port 1883 already taken | The fake's broker does not start. HTTP keeps working, `details.mqtt_state` says why, mDNS has no `mqtt=`. Set `ESP32_FAKE_HUB_MQTT_PORT`. |
| Hub board not on the network (`expect`) | The job fails at once (commit "expect: fail at once when the hub board isn't on the network"). |
| Non-loopback bind without a token | Process exits with code 2, reason on stderr. |
| Another process holds the serial port | The plugin cannot open it. Stop the plugin before flashing or monitoring by hand, and vice versa. |

- Logs: stderr/stdout of the process (`journalctl --user -u monkeytester-esp32-server -f` under
  systemd). `PLUGIN_ACCESS_LOG=1` logs every request. Job logs are in the job JSON.
- State: see "Storage and auth". To reset the plugin's stored network values, delete
  `build_defaults.json` in the state dir (it holds the password). To drop stale locks or
  roles, stop the plugin and delete `ESP32_LOCK_DIR` and `ESP32_ROLE_CACHE`. Not verified.
- `factory-reset` clears the board's (or fake's) registry, history and rules; network settings
  stay.

## Constraints and extension points

- **Add an action:** add an `Action(...)` in `Esp32Actions._build_actions()` (`esp32_actions.py`)
  and an `act_<name>` method, add it to `tests/`, and update [ACTIONS.md](ACTIONS.md) in the same change. If
  the board needs a new command, change `firmware/docs/mt-control.md` first, then the firmware,
  then `tests/fake_board.py`, and bump the MT `proto`.
- **Add a fake-server behaviour:** change the spec (`firmware/docs/server-protocol.md`) first,
  then `fake_hub.py` / `fake_hub_rules.py` / `fake_mqtt.py`. The fake must behave like the hub
  firmware.
- **Add a network setting:** `device_config.py`, `firmware/main/mt_config.c`,
  `firmware/main/Kconfig.projbuild`, `firmware/flake.nix` env, and `docs/firmware-config.md`
  together.
- **Do not touch:** the plugin API shape in `plugin_server.py` / `plugin_jobs.py` without changing `PLUGIN_API.md`
  in the MonkeyTester repo; `docs_page.py` (shared verbatim); `security.py` (identical in both
  ESP32 plugin repos); the `/tmp` lock and role-cache defaults (a cross-process protocol).
- **Never** return the Wi-Fi password over HTTP, serial, job params or logs.
- Must run on Linux and macOS; the firmware builds are Linux-only.
- Unknown: whether the plugin API contract text in the MonkeyTester repo matches `plugin_server.py`
  today (that repo was not read).
