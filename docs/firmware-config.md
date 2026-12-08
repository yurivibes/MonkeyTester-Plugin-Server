# Server firmware network settings: Build & Flash is the only save

Status: **agreed** (2026-12-04). Replaces the earlier two-layer model (plugin
build defaults edited with `POST /config`, plus values saved on the board in NVS
with MT `config set`).

## Model

- The server's network settings are **build-time values**, baked into the
  firmware the plugin builds from `firmware/` and flashes. The firmware has no
  run-time override: a board always runs with the values it was flashed with.
- The only way to change a board's settings is the `flash` action **without**
  `firmware_dir` (the viewer's **Build & Flash** button posts exactly that job).
- The plugin keeps the values of the last bundled-firmware flash that passed (its
  **stored values**). They fill in whatever a `flash` leaves out, so a blank
  password field means "the password last flashed". They can't be edited on
  their own: there is no `POST /config`.
- `GET /config` reports, per board, the values it **runs with now** (the
  firmware's `config get`), so the viewer can start its fields from them.

## Settings

| Key | Meaning | Build-time source (flake env) |
|---|---|---|
| `wifi_ssid` | network the server joins (0-32 bytes; empty = none) | `SERVER_WIFI_SSID` |
| `wifi_password` | WPA2 password (empty = open network, else 8-64 bytes); write-only | `SERVER_WIFI_PASSWORD` |
| `ip` | static IPv4, or `dhcp` | `SERVER_STATIC_IP` |
| `netmask` | static netmask (contiguous one bits) | `SERVER_STATIC_NETMASK` |
| `gateway` | default route | `SERVER_STATIC_GATEWAY` |
| `dns` | resolver (empty = gateway) | `SERVER_STATIC_DNS` |

Kconfig defaults (used for a key never stored; `firmware/main/Kconfig.projbuild`):
no Wi-Fi and a fixed static address with netmask `255.255.255.0`, gateway and
DNS, set for the maintainer's network. The password is never sent back over serial or HTTP:
reads return only `password_set: true|false`. The plugin checks every value
with the firmware's own rules (`device_config.py` = `mt_cfg_validate` in
`firmware/main/mt_config.c`) before it builds.

## Firmware (`firmware/`, MT control proto 4)

- `config get` (read-only, `-test` builds):
  `{"config":{"wifi_ssid":…,"ip":…,"netmask":…,"gateway":…,"dns":…},"password_set":true}`.
  `config` holds the build-time values; `ip` reads `dhcp` for DHCP.
- No `config set` / `config reset` (proto 3 had them) and no NVS `mtcfg`
  override layer. A board that still has an `mtcfg` namespace from proto 3
  firmware ignores it once it runs proto 4 firmware, so flashing a new build
  always makes the flashed values take effect.
- `factory-reset` erases the sensor registry and history; the network settings
  are untouched (they are in the firmware).
- The status object has `ip_mode` and no `pending_reboot`; `ping` returns
  `{"proto":4}`. The MT `reboot` command stays (it is older than this feature).
- Release builds (no `MT_CONTROL`) have no `config` command.
- Details: `firmware/docs/mt-control.md`, "Network settings".

## Plugin

### `flash` (bundled build)

- Params: `variant` (`release-test` default, or `release`), `erase`,
  `wait_ready`, `baud`, and any of the six settings.
- Each setting: the given value, else the stored value, else the Kconfig
  default. `wifi_password` left out (or `null`) = the stored password;
  `wifi_password: ""` = an open network.
- Target (`c3` / `esp32`) from the board's chip (`esptool chip-id`); `nix build
  --impure path:<ESP32_FIRMWARE_SRC>#firmware-<target>-<variant>` with the
  `SERVER_*` env; out-link under the plugin's state dir. `build_unavailable` when
  there is no nix, `build_failed` (last 40 lines) when the build fails, one build
  at a time.
- When the job **passes** (build, flash and, with `wait_ready`, the ready line),
  all six values it baked in, password included, become the stored values
  (`build_defaults.json` in `ESP32_STATE_DIR`, mode 0600 — the same file the
  old build defaults used, so values saved then carry over) and
  `result.stored` is `true`. A job that fails stores nothing.
- `flash` **with** `firmware_dir` (prebuilt firmware, test steps) takes no
  settings and never touches the stored values.
- The password shows as `***` in job `params`; `result.build.settings` has
  `password_set` only.
- On the fake server `flash` fails with `unsupported`.

### Removed

- Actions `config` and `reboot` (use `flash` to change settings, `reset` to
  restart a board).
- `POST /config`: answers `405 {"error":"method_not_allowed","code":"method_not_allowed","message":…}`.
- `build_defaults` in `GET /config`, and `build`, `board`, `pending_reboot` in
  its board entries.

### `GET /config`

Same auth as every route but `/health`. Addresses below are examples only.

```json
{"device_config": true,
 "settings": ["wifi_ssid","wifi_password","ip","netmask","gateway","dns"],
 "variants": ["release-test","release"],
 "boards": [{"mac":"7c:df:a1:a4:8f:44","device":"tsserver-a48f44","chip":"ESP32-C3",
             "port":"/dev/serial/by-id/…","fake":false,
             "config":{"wifi_ssid":"HoneyPot","ip":"192.168.1.20","netmask":"255.255.255.0",
                       "gateway":"192.168.1.1","dns":"192.168.1.1"},
             "password_set":true,"error":null}]}
```

- `boards`: every hub board the plugin owns, each read live with `config get`
  (2 s per board, boards in parallel). `config` has all five readable keys as
  strings (`""` when unset).
- A board that can't be read has `config` and `password_set` `null` and a short
  `error`: `no_answer`, `proto_too_old` (firmware before proto 3), or `busy` (a
  job or esptool is using the board right now).
- The fake server is not listed. The password is never returned.

## Viewer (MonkeyTester repo)

One device-config section in the `ESP32-SERVER` row's **Configure** panel: a
board picker, the six fields (starting from the picked board's `config`), a
variant picker and **Build & Flash**, which posts a `flash` device-job with the
field values and no `firmware_dir`. Everything is disabled while the job runs.
The viewer relays only `flash` jobs; there is no build-defaults form.
