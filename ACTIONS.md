# ESP32-SERVER plugin actions

Every action runs as a job (`POST /jobs`, then `GET /jobs/<id>?wait=…`; see
`PLUGIN_API.md` in MonkeyTester). `GET /actions` returns the same list with full
parameter schemas.

## Devices and roles

This plugin owns the **`role: hub`** boards — the project calls them "server"
boards (`docs/server-protocol.md` in the server firmware; the firmware's status field
says `hub`, which stays the wire value and `server` is only a `device=` alias).
Sensor boards belong to the ESP32-SENSOR plugin: a node that answers `status`
with `role: sensor` (or one that never answers MT control at all, which counts
as a sensor) is probed, dropped and its console lock released so ESP32-SENSOR
adopts it; the shared role cache keeps the next scan from touching it.

`device=` in a test step (the job's `device`) is one of:

| Value | Resolves to |
|---|---|
| omitted, or `hub`/`server` | The one attached hub board; when none is attached, the plugin's **fake server** (see below), depending on `ESP32_FAKE_HUB`. Fails (`bad_request`, 400) when there are several: then pass the MAC |
| `sensor` | `wrong_plugin` (404): sensor boards belong to the ESP32-SENSOR plugin |
| a MAC, or a serial port | That board; `tshub-fake` (or the fake server's MAC `02:00:00:fa:4e:01`) is the fake server |

`GET /devices` lists every owned board with `details.role`, `details.port` (the
serial node it is on) and `details.port_kind` (how it is reached: `uart-bridge`
through a CP2102N UART adapter, or `usb-serial-jtag` over the chip's own
USB-Serial-JTAG interface), plus the fake server entry (`details.fake: true`,
`details.url`, `details.mdns`) while it runs. Hub entries carry the firmware's
`sensors` and `time_synced` status fields.

## The two transports

A board is reached over one of two serial transports (`board.py:port_kind`,
reported as `details.port_kind`):

| Port kind | Node | What it gives the plugin |
|---|---|---|
| `uart-bridge` | `/dev/ttyUSB*` (macOS `cu.usbserial*`): the CP2102N adapter | a baud rate (`ESP32_BAUD`, `ESP32_FLASH_BAUD`) and an EN/RTS pin to pulse |
| `usb-serial-jtag` | `/dev/ttyACM*` (macOS `cu.usbmodem*`): the chip's own interface | nothing to set (CDC-ACM ignores the baud rate and has no DTR/RTS, so the plugin touches neither), no pin to reset through, and a USB serial number that **is the board's MAC** |

A native board is identified at discovery, before it answers MT control. It has
no reset button on the wire: `reset` runs esptool on that port, which ends with
its own hard reset. esptool may make the kernel re-create the interface with
another index, so the plugin re-enumerates the nodes after every esptool run
and the board follows its MAC to the new node — `details.port` changes, its id
and events don't. The `baud` parameter and `ESP32_BAUD`/`ESP32_FLASH_BAUD` mean
nothing there.

## The fake server

When no hub board is attached, the plugin runs the server in software so app
tests don't need a board. It implements the server firmware's `docs/server-protocol.md`
sections 1-4 and 4a (MQTT) and the server rule language from
`docs/mt-control.md` (including its `mqtt` directives), on the plugin's host:

- **HTTP** on `0.0.0.0:8092` (`ESP32_FAKE_HUB_PORT`, `ESP32_FAKE_HUB_BIND`; LAN on purpose, the sensor board connects over Wi-Fi; bodies over 4 KiB are a 413, see SECURITY.md):
  `POST /report`, `GET /info.json`, `GET /devices`, `GET /devices/<mac>`,
  `GET /devices/<mac>/history`, `DELETE /devices/<mac>`. Phones and real sensors
  on the LAN must be able to reach this port.
- **MQTT** broker on `:1883` (`ESP32_FAKE_HUB_MQTT_PORT`, same bind as HTTP;
  `0` = any free port, `off` = none) — the app's live feed. MQTT 3.1.1, no auth,
  at most 4 clients, QoS 0, everything retained; the fake hub is the only
  publisher (clients' publishes are dropped):
  - `mt/system/info` — the `/info.json` object (its `mqtt` field is the
    broker port), republished when it changes;
  - `mt/system/time` — **off by default** (nothing published, no retained
    message). Once a test sets the clock (`clock …`, below):
    `{"time":"10:22PM"}` (12 h, no leading zero, UTC) from the **mock clock**
    every second; the app shows the string exactly as sent
    (TimeAppDemo's clock). A `mqtt payload mt/system/time …` override is sent
    every second even while time is off;
  - `mt/device/<mac>` — the `/devices/<mac>` entry, on every report,
    when the sensor goes offline, and at broker start; an **empty** retained
    payload when it is forgotten, evicted or factory-reset.

  If the port is taken, HTTP and mDNS keep working, `details.mqtt_state` in
  `/devices` says why and TXT has no `mqtt=`. `details.mqtt_clients` shows how
  many clients (the app) are connected.
- **mDNS:** `_tsserver._tcp`, instance and hostname `tshub-fake`, TXT `proto=1`,
  `mac=02:00:00:fa:4e:01`, `fw=<plugin version>`, `mqtt=<broker port>`, on one IPv4 address: the
  hard-coded `192.168.125.20` (`FAKE_HUB_DEFAULT_ADDR` in `fake_hub.py`, update it
  for your network), or `ESP32_FAKE_HUB_ADDR`. Needs python `zeroconf`
  (in the flake; `pip install zeroconf` otherwise). If advertising fails, HTTP
  keeps working and `details.mdns` in `/devices` says why.
- **Mock clock — the fake never serves the host's real time.** Every wall-clock
  value it serves (the `time` topic, `last_seen_ms`, history `ts_ms`, `{ts_ms}`
  in rule bodies) comes from a clock that starts **frozen at
  2026-01-01T00:00:00Z** and changes only when a test sets it (`clock`, below).
  `online` / `age_s` still use real elapsed time, so sensors go offline as on
  a board. `time_synced` is always true. A real server board keeps its SNTP
  clock and rejects `clock`.
- Registry of 16 sensors keyed by MAC (evicts the one offline longest; 507 when
  all 16 are online), per-minute history (180 points, last good reading of each
  minute), `online` while the last report is younger than
  `max(3 × interval_s, 15 s)`, epoch-ms times from the mock clock
  (`time_synced` is always true). Everything lives in memory: restarting the
  plugin empties it.

`ESP32_FAKE_HUB` chooses when `device=hub` uses it:

| Value | Fake server |
|---|---|
| `auto` (default) | Runs while no `role: hub` board is attached. When a hub board appears it stops serving and stops advertising, so sensors and the app move to the real server; it starts again when the board goes away |
| `on` | Always runs, and `device=hub` is always the fake (a hub board is still reachable by its MAC) |
| `off` | Never runs; `device=hub` needs a hub board |

Tests don't change between the fake server and a real hub board.

## Actions

| Action | Params | Passes when | Default timeout |
|---|---|---|---|
| `flash` | `firmware_dir` (path, optional — a prebuilt build, e.g. `result/` of `nix build ./firmware#firmware-c3-release-test`; must be under `ESP32_FIRMWARE_ROOT`/`ESP32_FIRMWARE_ROOTS`/`/nix/store`, or `upload:<id>`, anything else is a 400, see SECURITY.md). **Without it** the plugin builds the bundled firmware (below): `variant` (`release-test` default, or `release`), and any of `wifi_ssid`, `wifi_password`, `ip`, `netmask`, `gateway`, `dns` (strings; left out = the build defaults). `erase` (bool, false), `wait_ready` (bool; default true, false for `variant=release`), `baud` (int; ignored on a native port) | (the build succeeds and) esptool succeeds and, with `wait_ready`, the board prints `@mt - ready` (or answers `status`) after reboot | 900 s |
| `config` | none: read. Any of `wifi_ssid`, `wifi_password`, `ip`, `netmask`, `gateway`, `dns` (strings), `reset` (bool, false), `reboot` (bool, true) | No keys and no `reset`: the board answered `config get` (`result.config`). Otherwise: `config reset` (with `reset=true`), then `config set` for each key, accepted; then (with `reboot`) MT `reboot` and the ready line; `result.config` is the `config get` after it | 60 s |
| `reboot` | `wait_ready` (bool, true) | MT `reboot` answered and the board printed `@mt - ready` again: a soft reboot, the firmware restarts itself (rules are lost). `reset` is the hard EN-pin reset | 30 s |
| `reset` | `wait_ready` (bool, true) | The board reboots — EN is pulsed through the adapter's RTS pin on a `uart-bridge` port, esptool's own hard reset on a native `usb-serial-jtag` one — and prints `@mt - ready`. A reboot drops every rule | 30 s |
| `factory-reset` | — | The board erases its sensor registry and the network settings saved with `config` (back to the values it was flashed with), reboots, and comes back ready with no rules (the fake server: registry, history and rules erased) | 30 s |
| `expect` | `script` (string, required; the test's inline block) | A hub board is on the network (a fresh `status` reports an `ip`) and the device accepted every rule line | 30 s |
| `clear` | — | The device dropped every rule | 10 s |
| `forget` | `mac` (string, required) | The server forgot that sensor (registry and history), like `DELETE /devices/<mac>` | 10 s |

What each action does per device:

| Action | hub board | fake server |
|---|---|---|
| `flash`, `reset`, `reboot`, `config` | yes | `unsupported` (error) — software, no firmware/reset line/NVS |
| `factory-reset` | erases state, reboots | clears registry, history and rules |
| `expect` | checks the board has an IP (fresh `status`), then relays `rule` lines | applies the server rule language itself (always reachable: no network check) |
| `clear` | relays `clear` | drops every rule |
| `forget` | relays `forget <mac>` | forgets the sensor; `device_error` if unknown |

The provisioning actions (`ble-advertise`, `broadcast-ssid`) live in the
ESP32-SENSOR plugin; asking for one here fails with `unknown_action`.

## Network settings: `flash` builds, `config` changes

The server's six network settings (`firmware/docs/mt-control.md`, "Run-time
config"):

| Key | Value | Build env |
|---|---|---|
| `wifi_ssid` | 0-32 bytes (empty: the server joins no network) | `SERVER_WIFI_SSID` |
| `wifi_password` | empty (open network) or 8-64 bytes; **write-only** | `SERVER_WIFI_PASSWORD` |
| `ip` | dotted quad, or `dhcp` (then netmask/gateway/dns are unused) | `SERVER_STATIC_IP` |
| `netmask` | dotted quad, contiguous one bits | `SERVER_STATIC_NETMASK` |
| `gateway` | dotted quad | `SERVER_STATIC_GATEWAY` |
| `dns` | dotted quad, or empty (= the gateway) | `SERVER_STATIC_DNS` |

The plugin checks every value the way the firmware does before anything runs; a
bad one fails the job at once with `bad_request` and `<key>: <why>`.

**`flash` without `firmware_dir`:**

1. `esptool chip-id` on the board's port says the chip: ESP32-C3 → target `c3`,
   ESP32 → `esp32` (anything else: `unsupported_chip`). The board model in
   `GET /config` comes from here (or the ROM boot banner).
2. Settings: the step's keys, else the plugin's build defaults (`POST /config`),
   else the firmware's Kconfig defaults (no Wi-Fi, `192.168.125.20`,
   `255.255.255.0`, gateway `.1`, DNS `.9`). An empty `dns` is passed to the
   build as the gateway's address (the flake reads an empty variable as "keep
   the default"); the board treats both the same.
3. `nix build --impure -L --out-link <ESP32_STATE_DIR>/builds/firmware-<target>-<variant>
   path:<ESP32_FIRMWARE_SRC>#firmware-<target>-<variant>` with the `SERVER_*`
   variables (one build at a time; the next waits). The build log goes to the
   job log. No `nix`: `build_unavailable`; a failed build: `build_failed` with the
   last 40 lines of nix's output in the message.
4. The out-link's `build/` is flashed as with `firmware_dir`, and reported as
   `result.firmware_dir`; `result.build` has `variant`, `target`, `chip`,
   `store_path` and the `settings` used (`password_set`, never the password).

`variant=release` has no MT control: it bakes the settings in, but the board
can't be configured at run time, and `flash` doesn't wait for a ready line
unless `wait_ready=true`.

**`config`** speaks MT control proto 3 (`config get|set|reset`) to a board on a
`-test` build. Values saved on the board override the flashed ones from the next
boot on, so with keys (or `reset=true`) the plugin reboots the board and waits
for its ready line (`reboot=false` skips that: the values wait for the next
reboot, and `config` shows `pending_reboot: true`). Firmware older than proto 3
answers `unknown command`: the job fails with `proto_too_old`.

```
ESP32-SERVER: config ip=192.168.125.30 gateway=192.168.125.1
ESP32-SERVER: config ip=dhcp
ESP32-SERVER: config reset=true
ESP32-SERVER: flash ip=192.168.125.30
```

`result.config` (and `GET /config`'s board entries) look like the firmware's
`config get`: `{"config":{"wifi_ssid":…,"ip":…,"netmask":…,"gateway":…,"dns":…},
"build":{…the same keys, the flashed values…},"board":["ip"],"password_set":true,
"pending_reboot":false}`.

`wifi_password` never comes back: job `params` show it as `***` and the job log
shows `config set wifi_password ***`.

## Starting a test

Start every app test from factory settings — server side here, sensor side at
the other plugin — then let the app find the sensor:

```
ESP32-SERVER: factory-reset
ESP32-SENSOR: factory-reset
ESP32-SENSOR: ble-advertise seconds=0
# …the app finds BLE device BJF-<mac> and provisions the sensor; the sensor
# reports to the server (the fake one when no hub board is attached)…
ESP32-SERVER: expect
  GET /devices -> sequence 17 18 19
END
```

## `expect`

The test's inline block states **only what changes** in how the device answers
the app. Everything not mentioned stays as it was. On a hub board the plugin
doesn't interpret the rules: blank and `#` lines are dropped and each line goes
out as `rule <line>` over the MT control protocol; the rule language belongs to
the firmware (its `docs/server-protocol.md`, `docs/mt-control.md`: HTTP
responses with a status and body, `hang`, `delay`, `sequence`, `normal` to undo
one rule). On the fake server the plugin applies the same rule language itself
(`<METHOD> <path> -> <status> [<body>]`, `hang`, `delay <ms> <status> [<body>]`,
`sequence <t1> …`, `normal`; `{device}` `{mac}` `{ip}` `{ts_ms}` substituted;
`sequence` replaces every `temperature_c` with the next value; `hang` holds the
request up to 120 s; a rule for `POST /report` replaces the real handler).

### MQTT directives (the app's live feed)

Same lines on a hub board and on the fake server (firmware `docs/mt-control.md`,
"MQTT"). `<topic>` is the **whole topic**: `mt/system/time`, `mt/system/info`
or `mt/device/<mac>` — the same on the fake and on a board.

| Line | Effect |
|---|---|
| `mqtt off` / `mqtt on` | Broker drops every client and refuses new ones (the app sees the server vanish; HTTP keeps working) / accepts again |
| `mqtt publish off` / `on` | Broker stays up, nothing new is published, `time` ticks included (the app stays connected, its clock and readings freeze) / publish again and catch up |
| `mqtt payload <topic> <body>` | Publish `<body>` (retained, placeholders as in HTTP bodies, ≤ 200 bytes, need not be JSON) now and every time the server would publish that topic; works for a MAC the server has never seen |
| `mqtt payload mt/system/time {"time":"10:22PM"}` | A `time` override is re-sent every second, even while time is off: the app shows `10:22PM` |
| `mqtt payload <topic> empty` | Zero-byte retained payload: the app sees the sensor removed (the registry is untouched) |
| `mqtt payload <topic> normal` | Drop the override and republish the real payload |
| `mqtt sequence <t1> …` / `normal` | Every published `devices/<mac>` message gets the next value as `temperature_c` (`ok` true), wrapping; registry and history stay real |

Overrides count toward the 16-rule limit; `clear` drops them all, turns the
broker and publishing back on and republishes the real payloads.

### Mock clock (fake server only)

| Line | Effect |
|---|---|
| `clock 2026-06-01T12:00:00Z` | Set the clock (UTC, optional `.mmm`; or epoch ms), **frozen** there |
| `clock 2026-06-01T12:00:00Z tick` | Set it and let it run: +1 s per real second (`time` carries whole seconds) |
| `clock frozen` / `clock tick` | Stop / start it at the current mock time |
| `clock off` | Stop publishing `mt/system/time` (the retained message is cleared); the clock keeps its value and still drives the other timestamps |
| `clock normal` | Back to the default: off, clock at 2026-01-01T00:00:00Z frozen |

**`mt/system/time` is off by default.** Every `clock` line except `off` and
`normal` turns it on, and the new time goes out at once. `clear` (and
`factory-reset`) turn it off and restore the default clock. `/devices` shows
`details.time` (`on`/`off`), `details.clock` and `clock_mode`.

```
ESP32-SERVER: expect
  clock 2026-06-01T23:59:58Z tick
END
# …the app shows 23:59:58, 23:59:59, 00:00:00 (June 2)…
```

```
ESP32-SERVER: expect
  mqtt payload mt/device/7c:df:a1:a4:8f:44 {"mac":"7c:df:a1:a4:8f:44","online":true,"temperature_c":-3,"ok":true,"err":0}
  mqtt payload mt/system/time {"time":"10:22PM"}
END
ESP32-SERVER: expect
  mqtt sequence 17 18 19
END
ESP32-SERVER: expect
  mqtt off
END
```

### The hub must be on the network

The rules only matter to an app that reaches the hub over Wi-Fi. A board that
accepts a rule over USB serial but has no IP would pass the step, and the test
would fail later somewhere unrelated (the app shows `--:--` and a screenshot
doesn't match). So on a hub board, before any rule goes out, the plugin sends
`status` over MT control and reads `ip` from **that** reply. When `ip` is empty
the job fails at once — state `failed`, code `not_on_network`, no rule sent, no
waiting for a lease:

```
hub 7c:df:a1:a4:8f:44 is not on the network (Wi-Fi ssid HoneyPot, no IP); the app can't reach it
```

(`no Wi-Fi network provisioned, no IP` when the board has no ssid either;
`result` carries `ip`, `ssid`, `applied: 0` and the fresh `status`.)

It is a fresh request on purpose: the firmware prints `@mt - ready` (with
`ip: ""`) right after boot, seconds before Wi-Fi gets its lease, so the cached
status the plugin keeps from that line is stale. A fresh `status` reply also
updates that cache, so `GET /devices` shows the board's current `ip` after
every `expect`. Firmware whose `status` has no `ip` field can't be checked:
the plugin logs that and goes on.

Only `expect` checks. `clear` and `forget` change board state over USB serial
and are true whether or not the board is on Wi-Fi (and `clear` is a cleanup
step that must not fail for an unrelated reason). `reset`, `factory-reset` and
`flash` with `wait_ready` stop at the ready line: a rebooted board takes a few
seconds to get its DHCP lease, and the check doesn't wait. The fake server is
software on the plugin host and always reachable.

Sensor directives (`report on|off`, `temp …`, `wifi`/`mqtt`) belong to sensor
boards at the ESP32-SENSOR plugin; a hub board rejects them.

Rules stay on the board until `clear`, a `reset`, or a reflash. If the device
rejects a line, the job fails with `rule_rejected`; `result.line` says which
line and `result.applied` how many lines before it took effect. Lines after it
aren't sent.

## Failure codes

`error.code` on a job that didn't pass:

| Code | State | Meaning |
|---|---|---|
| `rule_rejected` | failed | The firmware rejected a rule line (`result.line`, `result.error`) |
| `not_on_network` | failed | `expect` on a hub board whose fresh `status` has no `ip`: the app can't reach it; no rule was sent (`result.ssid`, `result.status`) |
| `no_reply` | failed | No MT reply in time: hung firmware or a build without MT control |
| `device_error` | failed | The firmware answered `err` to `clear`/`forget`/`config`/`reboot`, or the fake server doesn't know the MAC given to `forget` |
| `unknown_device` | (HTTP 404 on `POST /jobs`) | `device=` matched nothing: no hub board and `ESP32_FAKE_HUB=off`, or an unknown MAC/port |
| `unknown_action` | (HTTP 404 on `POST /jobs`) | Sensor-side actions (`ble-advertise`, `broadcast-ssid`) live in the ESP32-SENSOR plugin |
| `wrong_plugin` | (HTTP 404 on `POST /jobs`) | `device=sensor`: belongs to the ESP32-SENSOR plugin |
| `bad_request` | error | `script` has no rule lines; `forget` got a malformed `mac`; a network setting is invalid (`<key>: <why>`); settings or `variant` given together with `firmware_dir` |
| `proto_too_old` | failed | `config` on firmware without run-time config (MT control proto < 3) |
| `build_unavailable` | error | `flash` without `firmware_dir`, and no `nix` (or no `flake.nix` in `ESP32_FIRMWARE_SRC`) |
| `build_failed` | error | `nix build` of the bundled firmware failed (last 40 lines in the message) |
| `chip_unknown`, `unsupported_chip` | error | `esptool chip-id` failed / named a chip the bundled firmware has no build for |
| `unsupported` | error | `flash`, `reset`, `reboot` or `config` on the fake server |
| `bad_firmware` | error | `firmware_dir` has no usable `flasher_args.json` or images |
| `flash_failed`, `reset_failed`, `tool_missing` | error | esptool failed or isn't installed |
| `port_closed`, `port_error` | error | The serial port went away |
| `timeout` | timeout | The job's `timeout_ms` ran out |
