# Spec: bundled server firmware, build-and-flash with settings, board config

Status: **agreed** (2026-12-04).

## Goal

1. The server firmware's source lives in this repo (`firmware/`), so the plugin
   can build it and flash it to a board.
2. The firmware's network settings can be set two ways:
   - **at build time**: baked into the firmware when the plugin builds and flashes it
     (these become the board's defaults), and
   - **at run time**: changed on a running board over the MT control serial line,
     saved on the board (NVS), kept across reboots. `factory-reset` drops them, and the
     board goes back to the values it was flashed with.
3. These controls are available as test steps, through the plugin HTTP API, and in a
   **Configure** panel in the MonkeyTester viewer.

## Settings

| Key | Meaning | Build-time source (flake env) | Run-time |
|---|---|---|---|
| `wifi_ssid` | network the server joins | `SERVER_WIFI_SSID` | yes |
| `wifi_password` | WPA2 password (empty = open network) | `SERVER_WIFI_PASSWORD` | yes, write-only |
| `ip` | static IPv4, or `dhcp` | `SERVER_STATIC_IP` | yes |
| `netmask` | static netmask | `SERVER_STATIC_NETMASK` | yes |
| `gateway` | default route | `SERVER_STATIC_GATEWAY` | yes |
| `dns` | resolver (empty = gateway) | `SERVER_STATIC_DNS` | yes |

The build-time defaults stay as they are today: `192.168.125.20/24`, gw `.1`, DNS `.9`.
The password is never sent back over serial or HTTP: reads return only
`password_set: true|false`.

## 1. Firmware in this repo

- `firmware/` is a **plain copy** (no git history) of Gitea `blackjackfruit/Esp32-Server`
  `main` @ `64f7704`, including its flake (as a subflake: `nix build ./firmware#…`), its
  docs and its host tests. The subflake's `cleanSourceWith` root is `.` (the subdir).
- Its first PR is the copy alone, with no changes, so the next PR's diff shows only the
  new feature.
- The README states that `firmware/` is now where the firmware lives. Nothing is changed
  on the Gitea repo.

## 2. Firmware: run-time config (MT control, proto 2 → 3)

Effective value = the board's saved value (NVS namespace `mtcfg`) if one is set,
otherwise the build-time (Kconfig) value. Wi-Fi/IP changes **take effect at the next
reboot** (no hot reconfig of the station). The plugin reboots for you (see 3).

New commands (one key per `set`, so values may contain spaces; the line is still capped
at 256 bytes):

| Command | Effect | `ok` payload |
|---|---|---|
| `config get` | read the config | `{"config":{…effective…},"build":{…flashed…},"board":["ip",…keys saved on the board],"password_set":true,"pending_reboot":false}` |
| `config set <key> <value…>` | check the value, save it to NVS | `{"saved":"<key>","pending_reboot":true}` |
| `config reset [<key>]` | drop one key or every saved key (back to the flashed values) | `{"board":[…],"pending_reboot":true}` |

- Errors: `err {"error":"unknown key"}`, `bad ip`, `bad netmask`, `ssid too long` (>32),
  `password too long` (>64, or 1–7 chars).
- `ip dhcp` makes netmask/gateway/dns unused.
- `factory-reset` now also erases `mtcfg` (until now the docs said Wi-Fi survives it).
- The status object gains `"ip_mode":"static"|"dhcp"` and `"pending_reboot"`. `ping`
  returns `{"proto":3}`.
- Updated docs: `firmware/docs/mt-control.md`, plus host tests for the validator
  (`test/host`).

## 3. Plugin

### Actions (test steps)

- **`flash`**: `firmware_dir` becomes optional. Without it, the plugin builds the
  bundled `firmware/` itself, then flashes it:
  - params: `variant` (default `release-test`), `erase`, plus any of the settings keys
    above. Keys you leave out use the plugin's **build defaults** (see HTTP).
  - target (`c3` / `esp32`) comes from the board's chip (`esptool chip_id`).
  - runs `nix build --impure ./firmware#firmware-<target>-<variant>` with the `SERVER_*`
    env. The out-link goes under the plugin's state dir, and the result is reported as
    `firmware_dir`.
  - example: `ESP32-SERVER: flash ip=192.168.125.30`
  - firmware source: env `ESP32_FIRMWARE_SRC` (default `<dir of esp32_plugin.py>/firmware`;
    works from a read-only Nix store copy via `path:` flake refs). `nix` must be on the
    service's PATH; when it isn't, `flash` without `firmware_dir` fails with
    `code="build_unavailable"`. A failed build fails with `code="build_failed"` and the
    last 40 lines of nix output in the message. Builds run one at a time (a lock).
  - Validation of the settings values is the same as `POST /config` below
    (`code="bad_request"`).
- **`config`** (new): with no keys it returns `config get`. With keys it runs
  `config set` for each one and then reboots and waits for `@mt - ready` (`reboot=false`
  skips this). `reset=true` runs `config reset` first.
  - example: `ESP32-SERVER: config ip=192.168.125.30 gateway=192.168.125.1`
  - example: `ESP32-SERVER: config ip=dhcp`
  - example: `ESP32-SERVER: config reset=true`
- **`reboot`** (new): MT `reboot` (a soft reboot), then waits for ready. This differs
  from `reset`, which is a hard EN-pin reset.
- On the fake server, `config`, `reboot` and the build part of `flash` fail with
  `unsupported`, like the other hardware-only actions.

### HTTP

Board operations go through the normal job API, so there is one code path for test
steps and the viewer: `POST /jobs {"device":"<mac>","action":"config"|"reboot"|"flash","params":{…}}`
then `GET /jobs/<id>?wait=…`. Job `params` use the same keys as the test steps (strings
`"ip":"192.168.125.30"`, bools `"reset":true`).

- `GET /config` (new for this plugin; same auth as every route):
  ```json
  {"device_config":true,
   "settings":["wifi_ssid","wifi_password","ip","netmask","gateway","dns"],
   "variants":["release-test","release"],
   "build_defaults":{"wifi_ssid":"MyNet","password_set":true,"ip":"192.168.125.20",
                     "netmask":"255.255.255.0","gateway":"192.168.125.1","dns":"192.168.125.9"},
   "boards":[{"mac":"7c:df:a1:a4:8f:44","device":"tsserver-a48f44","chip":"ESP32-C3",
              "port":"/dev/ttyUSB0","fake":false,
              "config":{"wifi_ssid":"…","ip":"…","netmask":"…","gateway":"…","dns":"…"},
              "build":{…same keys, the flashed values…},
              "board":["ip"],"password_set":true,"pending_reboot":false,
              "error":null}]}
  ```
  - `build_defaults` start empty (= the firmware's Kconfig defaults, reported as such:
    the plugin fills unset keys from `firmware/main/Kconfig.projbuild` defaults).
  - `boards`: every hub board the plugin owns, each read live with `config get`
    (2 s timeout per board, boards in parallel). A board that doesn't answer, or runs
    firmware older than proto 3, gets `config`/`build` = `null` and `error` =
    `"no_answer"` / `"proto_too_old"`. The fake server is not listed.
  - The password is never returned (`password_set` only).
- `POST /config {"build_defaults":{key:value,…}}`: merge into the saved defaults
  (state file `build_defaults.json` in the plugin state dir, mode 0600). A value of
  `null` unsets the key (back to the Kconfig default); `wifi_password` absent = unchanged.
  Validation is the same as the firmware's (ip/netmask/gateway/dns dotted quad, `ip` may
  be `dhcp`, `dns` may be empty, ssid ≤32 bytes, password empty or 8–64). Errors:
  `400 {"error":"bad_request","message":"<key>: <why>"}`. Reply: the new `GET /config` body.
- Any other body to `POST /config` → `400 bad_request`.

## 4. Viewer (MonkeyTester repo)

- Path: Settings → Plugins page (`/plugins`) → Device Plugins → the `ESP32-SERVER` row →
  **Configure**. The device-config section appears inside that existing Configure
  panel only when the plugin's `GET /config` has `"device_config": true`.
- **Build defaults** form: the six settings (password field blank = unchanged, with a
  "Clear password" checkbox), Save → `POST /config {"build_defaults":…}`.
- **Boards** list: one card per entry of `boards` showing chip, MAC, port and the
  effective values; keys saved on the board (the `board` list) are tagged "set on board";
  `pending_reboot` shows a "reboot pending" badge; `error` is shown instead of the form.
  Buttons:
  - **Save to board** → job `config` with the changed keys (reboots by default).
  - **Reset to flashed** → job `config` `{"reset":true}`.
  - **Reboot** → job `reboot`.
  - **Build & flash** → job `flash` with the card's values (no `firmware_dir`),
    `timeout_ms` 900 000; shows "building/flashing…" until the job ends, then the
    job's result or error.
  After any job ends the panel reloads `GET /config`.
- Viewer routes (all plugin HTTP in `plugin_client.py`, `app.py` only delegates):
  - `GET /api/config/plugins/<row>/device-config` → plugin `GET /config` (10 s timeout).
  - `POST /api/config/plugins/<row>/device-config` → plugin `POST /config`.
  - `POST /api/config/plugins/<row>/device-job` `{device, action, params, timeout_ms}` →
    plugin `POST /jobs`, then `GET /api/config/plugins/<row>/device-job/<id>` →
    plugin `GET /jobs/<id>?wait=20`. Only actions `config`, `reboot`, `flash` are relayed.
- `PLUGIN_API.md` documents `device_config`, the `GET/POST /config` shapes above, and that
  the viewer drives board operations through `/jobs`.

## PRs

1. Plugin-Server: `firmware/` plain copy (no changes).
2. Plugin-Server: firmware config commands + plugin `flash`-build / `config` / `reboot` +
   `/config` + tests (fake firmware updated to proto 3). Every firmware variant built,
   flashed to the hub board and checked by hand.
3. MonkeyTester: Configure panel + `PLUGIN_API.md`.

## Decided

- **MQTT broker address**: left out. The server firmware has no MQTT client; an
  `mqtt_port` setting comes with the `docs/mqtt-app-api` work.
- **Release builds** (no MT control) take build-time values only; run-time config is in
  `-test` builds only. `flash` with `variant=release` still bakes the settings in.
