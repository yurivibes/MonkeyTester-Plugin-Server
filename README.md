# MonkeyTester-Plugin-Server

The `ESP32-SERVER` device plugin for
MonkeyTester. It owns
the **`role: hub`** ESP32 boards plugged into its host — the project's "server"
boards — drives them over the MT control serial protocol, and runs the **fake
software server**: a software hub (HTTP API on :8092, the live **MQTT feed** —
temperatures, plus a mock server clock every second once a test sets it, for
TimeAppDemo — on :1883, registry, history, rule language, mDNS `tshub-fake`)
while no hub board is attached, so app tests don't need a second board.

The **server firmware** lives in this repo, in [`firmware/`](firmware/README.md)
(an ESP-IDF project with its own Nix flake: `nix build ./firmware#firmware-c3-release-test`);
its `-test` builds include MT control. `flash` builds it for you with the network
settings you give it (see [Build and flash a board](#build-and-flash-a-board)),
or flashes a prebuilt `result/`.

The `role: sensor` boards belong to the sibling
MonkeyTester-Plugin-Esp32
plugin (`ESP32-SENSOR`, :8091), never to this one: a node that answers
`status` with the sensor role is probed, dropped and its console lock
released, so the other plugin adopts it; the shared role cache keeps this
plugin from touching such a node again. Both plugins split the boards through
per-node console locks and a role cache, so two plugin processes never open
the same serial console.

MonkeyTester reaches it only through the shared **Device Plugin API**
(`PLUGIN_API.md` in the MonkeyTester repo). Boards are driven over their serial
console with the **MT control protocol**
([firmware/docs/mt-control.md](firmware/docs/mt-control.md)), which the
firmware's `…-test` builds include; the server protocol is
[firmware/docs/server-protocol.md](firmware/docs/server-protocol.md).

```
MonkeyTester ──HTTP (plugin API)──► esp32_plugin.py :8093 (Linux or macOS)
                                     ├── nix build ./firmware ► firmware image
                                     ├── esptool ───────────► flash
                                     ├── serial (MT control) ► ESP32 server boards
                                     └── fake server :8092 HTTP + :1883 MQTT broker
                                         + mDNS tshub-fake (no server board attached)
```

## Install

| Dependency | Why | Required |
|---|---|---|
| Python 3.10 or newer | the plugin | yes |
| pyserial | the boards' serial consoles | yes |
| esptool | `flash`, and resetting native USB-Serial-JTAG boards | yes |
| zeroconf | the fake server's mDNS advertisement | yes |
| Nix with flakes, at run time | `flash` without `firmware_dir`: building the bundled `firmware/` (ESP-IDF comes from its flake). Linux only (the firmware flake builds on x86_64/aarch64 Linux) | only for that |
| Membership of the `dialout` group | opening `/dev/ttyUSB*` / `/dev/ttyACM*` | on Linux |

```bash
git clone <repo-url> ~/Workspace/MonkeyTester-Esp32-Server
cd ~/Workspace/MonkeyTester-Esp32-Server
```

`~/Workspace/MonkeyTester-Esp32-Server` is the path the systemd unit in `packaging/` expects.

### With Nix (Linux or macOS)

Needs Nix with flakes enabled (`experimental-features = nix-command flakes` in
`~/.config/nix/nix.conf`). The flake brings Python, the Python packages and esptool, so
there is nothing else to install. The plugin's package does **not** bundle `nix`
itself: building the firmware (`flash` without `firmware_dir`) runs the host's
`nix`, found on `PATH`, else at `/nix/var/nix/profiles/default/bin/nix` or
`~/.nix-profile/bin/nix` (a systemd user manager's `PATH` usually lacks
`~/.nix-profile/bin`), or wherever `ESP32_NIX` points:

```bash
nix run .#tests            # unit tests against fake boards
nix run                    # the plugin on 127.0.0.1:8093 (loopback only)
nix develop                # a shell with python3 + the packages + esptool
```

### Without Nix

**Debian / Ubuntu:**

```bash
sudo apt-get install -y python3 python3-venv git
python3 -m venv .venv
.venv/bin/pip install pyserial esptool zeroconf
```

**macOS (Homebrew):**

```bash
brew install python git
python3 -m venv .venv
.venv/bin/pip install pyserial esptool zeroconf
```

The plugin finds esptool on `PATH`, else runs `<its python> -m esptool`, so the venv's copy
is enough. Without Nix, `flash` needs a prebuilt `firmware_dir` (building the bundled
firmware fails with `build_unavailable`).

### Serial-port access (Linux)

```bash
sudo usermod -aG dialout "$USER"   # then log out and back in
id -nG | grep -w dialout           # prints dialout when it worked
```

### Verify

```bash
# With Nix
nix run .#tests
nix develop -c esptool version

# Without Nix
.venv/bin/python -c "import serial, esptool, zeroconf"
.venv/bin/python -m unittest discover -s tests
```

The tests use a fake board and a fake esptool, so they need no hardware. Then start the
plugin (below) and check `curl -s localhost:8093/health`.

## Run it

Install the dependencies first (see [Install](#install)), then:

```bash
nix run                          # plugin on 127.0.0.1:8093 (fake server on 0.0.0.0:8092)
.venv/bin/python esp32_plugin.py # the same, without Nix
```

Check it with `curl localhost:8093/health`, `curl localhost:8093/devices` and
`curl localhost:8092/info.json`; watch the MQTT feed with
`mosquitto_sub -h localhost -p 1883 -t 'mt/#' -v`. The fake server's ports must
be reachable from the LAN (phones and real sensors connect to it): open TCP 8092,
TCP 1883 and mDNS (UDP 5353) in the host firewall. If something else on the host
already listens on 1883 (a mosquitto started with the sensor firmware's
`nix run .#broker`), the fake's broker can't start: HTTP keeps working,
`details.mqtt_state` says why and mDNS carries no `mqtt=` — set
`ESP32_FAKE_HUB_MQTT_PORT` to another port (the app reads it from mDNS). Its
settings:

| Variable | Default | |
|---|---|---|
| `ESP32_FAKE_HUB` | `auto` | `auto`: run while no `role: hub` board is attached; `on`: always (and `device=hub` is always the fake); `off`: never |
| `ESP32_FAKE_HUB_PORT` | `8092` | HTTP port |
| `ESP32_FAKE_HUB_BIND` | `0.0.0.0` | listen address (LAN on purpose: the sensor board connects over Wi-Fi) |
| `ESP32_FAKE_HUB_ADDR` | `FAKE_HUB_DEFAULT_ADDR` in `fake_hub.py` | the IPv4 address advertised over mDNS and reported as the server's `ip`. Hard-coded (no DHCP auto-detect) and set for the maintainer's network: **set this variable to your host's IP** (e.g. `192.168.1.10` — an example address; use your own), or edit the constant |
| `ESP32_FAKE_HUB_MQTT_PORT` | `1883` | MQTT broker port (listens on `ESP32_FAKE_HUB_BIND`); `0` = any free port, `off` = no broker |

Building and flashing boards (see below):

| Variable | Default | |
|---|---|---|
| `ESP32_STATE_DIR` | `$XDG_STATE_HOME/monkeytester-esp32-server` (else `~/.local/state/monkeytester-esp32-server`) | the plugin's state: `build_defaults.json`, the settings of the last bundled-firmware `flash` that passed (mode 0600; holds the Wi-Fi password in clear) and `builds/firmware-<target>-<variant>`, the out-links (GC roots) of the firmware it built |
| `ESP32_FIRMWARE_SRC` | `firmware/` next to `esp32_plugin.py` | the firmware flake `flash` builds (a read-only Nix store copy works: it is used as a `path:` flake) |
| `ESP32_NIX` | `nix` on `PATH`, then the standard install locations | the nix command line for those builds |

The plugin API, serial ports and flashing:

| Variable | Default | |
|---|---|---|
| `PLUGIN_BIND` | `127.0.0.1` | plugin API listen address; anything but loopback needs `PLUGIN_TOKEN` (see below) |
| `PLUGIN_PORT` | `8093` | plugin API port |
| `PLUGIN_TOKEN` | (none) | required as `X-Plugin-Token` on every request but `GET /health`; mandatory (at least 16 characters) off loopback |
| `PLUGIN_UPLOAD_DIR` | `<tmp>/mt-plugin-uploads` | where `POST /uploads` unpacks zips |
| `PLUGIN_ACCESS_LOG` | (off) | any value: log every HTTP request |
| `ESP32_PORTS` | the OS's USB serial globs (`DEFAULT_GLOBS` in `esp32_plugin.py`) | comma-separated serial ports or globs to use |
| `ESP32_BAUD` | `115200` | console baud rate (ignored on a native USB-Serial-JTAG port) |
| `ESP32_FLASH_BAUD` | `460800` | esptool baud rate (ignored on a native port) |
| `ESPTOOL` | `esptool` on `PATH`, else `<this python> -m esptool` | the esptool command |
| `ESP32_READY_TIMEOUT_S` | `20` | how long to wait for `@mt - ready` after a reset or flash |
| `ESP32_USJ_REAPPEAR_S` | `10` | how long a native USB-Serial-JTAG node may take to come back after a chip reset |
| `ESP32_FIRMWARE_ROOT` | the working directory | relative `firmware_dir` values resolve against it |
| `ESP32_FIRMWARE_ROOTS` | (none) | extra `:`-separated directories a `firmware_dir` may point into |
| `ESP32_LOCK_DIR` | `/tmp/mt-esp32-locks` | per-node console-lock files, **shared** with the ESP32-SENSOR plugin |
| `ESP32_ROLE_CACHE` | `/tmp/mt-esp32-roles.json` | board-role cache, **shared** with the ESP32-SENSOR plugin |

Keep both plugins' `ESP32_LOCK_DIR` and `ESP32_ROLE_CACHE` in sync: they are the
board-ownership protocol between the two processes.

### Network access and the token

The plugin API listens on **127.0.0.1 only** by default (`PLUGIN_BIND`), which is
all the viewer needs when it runs on the same host (it reaches the plugin at
`http://127.0.0.1:8093`). The sibling ESP32-SENSOR plugin has the same defaults.

To reach the plugin from another machine, bind it to a LAN address **and** set a
token, or it refuses to start (exit code 2, with the reason on stderr):

```bash
export PLUGIN_TOKEN=$(openssl rand -hex 32)    # at least 16 characters
PLUGIN_BIND=0.0.0.0 PLUGIN_TOKEN=$PLUGIN_TOKEN nix run
curl -s -H "X-Plugin-Token: $PLUGIN_TOKEN" http://<plugin-host>:8093/devices
```

With a token set, every request except `GET /health` needs the
`X-Plugin-Token` header (401 otherwise); on loopback the token is optional and,
when set, enforced the same way. The viewer keeps each plugin's token as the
plugin's **pairing token** on its **/plugins** page (see
[Pointing MonkeyTester at it](#pointing-monkeytester-at-it)). There is no
TLS: use a VPN or Tailscale to reach the plugin across untrusted networks.

### HTTP routes

The plugin API (`PLUGIN_API.md` in MonkeyTester, contract
`monkeytester-plugin` version 1) on :8093:

| Route | What |
|---|---|
| `GET /health` | contract, plugin name (`ESP32-SERVER`) and version, device count, capabilities (`events`, `uploads`), `docs`; no token needed |
| `GET /devices` | the hub boards and the fake server |
| `GET /actions` | the actions with their parameter schemas ([ACTIONS.md](ACTIONS.md)) |
| `POST /jobs`, `GET /jobs/<id>?wait=<0-60 s>`, `POST /jobs/<id>/cancel` | run an action as a job |
| `GET /events` | server-sent device events |
| `POST /uploads` | upload a zipped firmware build; answers `upload:<id>` for `firmware_dir` |
| `GET /config` | the hub boards' running network settings (read-only; [Build and flash a board](#build-and-flash-a-board)) |
| `GET /docs` | this README as HTML |

### Documentation page

`GET /docs` serves this README rendered as a self-contained HTML page
(`text/html`, a strict `Content-Security-Policy`, `Cache-Control: no-store`). It
needs the token like every route except `/health`. `GET /health` reports
`"docs": "/docs"` while README.md is readable next to `plugin_server.py`, and
leaves the field out otherwise (`/docs` then answers 404). The viewer's
**/plugins** page shows a **Documentation** link for a plugin that reports
`docs` and fetches the page itself, through its `/plugins/docs/ESP32-SERVER`
route with the saved token, so the browser never talks to the plugin. Try it
with `curl -s localhost:8093/docs`. `nix run` and the systemd/launchd units
run from the repo source, so README.md always ships with them.

The fake server (:8092 HTTP, :1883 MQTT) is the exception: it keeps listening on
every interface (`ESP32_FAKE_HUB_BIND`, default `0.0.0.0`) because the real
sensor board and the phone reach it over Wi-Fi, just like a real server board. It
speaks only the hub protocol (no token, like the firmware), keeps its state in
memory and can't touch files, serial ports or esptool; request bodies and MQTT
packets are capped at 4 KiB, MQTT clients at 4, and what clients publish is
dropped. See
[SECURITY.md](SECURITY.md).

`flash` only reads firmware from `ESP32_FIRMWARE_ROOT` (default: the working
directory), any extra directory listed in `ESP32_FIRMWARE_ROOTS`
(`:`-separated), the upload directory and `/nix/store`; other paths, `..` and
symlinks out of those roots are refused. Details and limits: [SECURITY.md](SECURITY.md).

To keep it running: `packaging/systemd/monkeytester-esp32-server.service`
(Linux, user unit) or `packaging/launchd/com.blackjackfruit.monkeytester-esp32-server.plist`
(macOS LaunchAgent). Run the ESP32-SENSOR plugin's unit alongside; the split
happens by itself through the lock files and role cache.

### Start and stop

While it runs, the plugin keeps its boards' serial ports open. **Stop it before
you flash a board or open a serial monitor yourself** (esptool, screen, …), and
start it again when you are done, or CI runs cannot reach the boards.

**Linux (systemd user service):**

```bash
cp packaging/systemd/monkeytester-esp32-server.service ~/.config/systemd/user/
#   (edit WorkingDirectory if the checkout is not ~/Workspace/MonkeyTester-Esp32-Server)
systemctl --user daemon-reload
systemctl --user enable --now monkeytester-esp32-server

systemctl --user stop monkeytester-esp32-server      # frees the ports
systemctl --user start monkeytester-esp32-server
systemctl --user restart monkeytester-esp32-server
systemctl --user status monkeytester-esp32-server
journalctl --user -u monkeytester-esp32-server -f
```

**macOS (LaunchAgent):** replace `PYTHON` and `CHECKOUT_DIR` in the plist
(a python with pyserial, esptool and zeroconf), copy it to
`~/Library/LaunchAgents/`, and `launchctl load`/`unload` it.

### Pointing MonkeyTester at it

On the viewer's **/plugins** page, under **Test Plugins**, use the **Add** row:
the plugin's address (`http://<plugin-host>:8093`) and, if the plugin has one,
its token as the pairing token. The row takes its name, `ESP32-SERVER`, from
the plugin's `GET /health`. Add the ESP32-SENSOR plugin (`:8091`) the same way.
The viewer's older `MT_PLUGINS` environment variable is still read, but only
imported once at viewer start:

```bash
MT_PLUGINS=ESP32-SENSOR=http://<plugin-host>:8091,ESP32-SERVER=http://<plugin-host>:8093
```

(`<plugin-host>` is `127.0.0.1` when the viewer runs on the same host, which is
the default setup; anything else needs `PLUGIN_BIND` + `PLUGIN_TOKEN` as above.)

Plugin names are always uppercase: this plugin reports `ESP32-SERVER` in `/health`
`plugin.name`, and the viewer rejects lowercase names. A test step's command
is the plugin name, like a built-in verb: `ESP32-SERVER: <action> [key=value …]`
(the old `PLUGIN: <name> <action>` form is a parse error).

and, in a test (server steps hit this plugin; sensor steps hit the other one):

```
ESP32-SERVER: factory-reset
ESP32-SENSOR: factory-reset
ESP32-SENSOR: ble-advertise seconds=0
# … the app provisions the sensor over BLE (BJF-<mac>); it reports to the server …
ESP32-SERVER: expect
  GET /devices -> sequence 17 18 19
END
AI: VERIFY The dashboard shows 17 °C
ESP32-SERVER: forget mac=7c:df:a1:a4:8f:44
AI: VERIFY The dashboard shows no sensors
```

## Build and flash a board

The server's network settings — `wifi_ssid`, `wifi_password`, `ip` (or `dhcp`),
`netmask`, `gateway`, `dns` — are baked into the firmware at build time. The
firmware has no run-time override, so **building and flashing is the only way to
change them**:

- `flash` without `firmware_dir` builds the bundled firmware with the settings
  the step gives. Keys a step leaves out come from the plugin's **stored
  values**: the six values of the last bundled-firmware `flash` that passed
  (before the first one: the firmware's Kconfig defaults in
  `firmware/main/Kconfig.projbuild`: no Wi-Fi and a fixed static address,
  netmask `255.255.255.0`, gateway and DNS set for the maintainer's network —
  pass your own `ip`, `gateway` and `dns`, or `ip=dhcp`, on the first flash).
- A `wifi_password` left out keeps the stored password; `wifi_password=""` is an
  open network.
- When the flash passes, the six values it baked in become the stored values.
  A `flash` with `firmware_dir` (a prebuilt firmware) leaves them alone.
- `factory-reset` doesn't touch the network settings.

Addresses in these examples (`192.168.1.x`) are examples only; use your own
network's.

```
ESP32-SERVER: flash ip=192.168.1.30 gateway=192.168.1.1 dns=192.168.1.1   # build firmware/ for the board's chip, flash it
ESP32-SERVER: flash ip=dhcp wifi_ssid=MyNet           # the stored password, DHCP
ESP32-SERVER: flash variant=release wifi_ssid=MyNet   # a release build (no MT control)
```

`flash` without `firmware_dir` reads the chip with `esptool chip-id`
(ESP32-C3 → `c3`, ESP32 → `esp32`), runs `nix build --impure
path:<firmware>#firmware-<target>-<variant>` with the `SERVER_*` variables, one
build at a time, and flashes the result. A cold build takes several minutes (the
default timeout is 15 min). The settings end up in the build's `sdkconfig` in the
Nix store, which local users can read.

The password is write-only everywhere: replies show `password_set` only, and a
job's `params` show it as `***`.

**HTTP** (token like every route but `/health`):

```bash
curl -s localhost:8093/config          # every hub board's running settings, read live
curl -s -X POST localhost:8093/jobs -H 'Content-Type: application/json' \
  -d '{"device":"<mac>","action":"flash","params":{"ip":"192.168.1.30"},"timeout_ms":900000}'
```

`GET /config` answers `{"device_config":true,"settings":[…],"variants":["release-test","release"],
"boards":[…]}`; each board entry carries `mac`, `device`, `chip`, `port`, `fake`
(false), `config` (the values the board runs with, from the firmware's
`config get`: `wifi_ssid`, `ip`, `netmask`, `gateway`, `dns`), `password_set` and
`error` (`null`, `no_answer`, `proto_too_old` or `busy`; with an error `config`
and `password_set` are `null`). Boards are read in parallel, 2 s each; the fake
server isn't listed. `/config` is read-only: `POST /config` answers
`405 {"error":"method_not_allowed",…}`. A board's settings change only through a
`flash` job, like the test step above.

## What it does

See [ACTIONS.md](ACTIONS.md) for the actions (`flash`, `reset`,
`factory-reset`, `expect`, `clear`, `forget`), the fake server and the roles.
In short:

- **Devices** are the `role: hub` boards (identified by MAC, learned from the
  firmware's `status` or read off a native USB-Serial-JTAG port's USB serial
  number) and, while it runs, the **fake server** (`tshub-fake`). `device=hub`
  or `server` (the default) resolves to the one hub board, or the fake when none
  is attached; `device=sensor` is answered with `wrong_plugin`.
- **flash** builds the bundled firmware with your network settings and flashes
  it, or takes a prebuilt ESP-IDF build directory — e.g. the `result/` of
  `nix build ./firmware#firmware-c3-release-test`.
- **expect** is a relay on a board (the rule language belongs to the firmware,
  its `firmware/docs/server-protocol.md` + `firmware/docs/mt-control.md`); on the fake
  server the plugin applies the hub rule language itself, including the
  `mqtt …` directives that drive the app's live feed (broker down, publishing
  frozen, a topic's payload replaced, a `sequence` of readings).
- **forget** makes the server (real or fake) drop one sensor from its registry
  and history, like `DELETE /devices/<mac>`.
- **factory-reset** erases the registry, history and rules, and reboots (the
  network settings are the flashed ones and stay).

Job outcomes follow the contract: `passed`; `failed` when the board rejected a
rule, didn't answer over MT control, isn't on the network (`expect`) or didn't
come back ready; `timeout`; `error` when the plugin itself couldn't do it (bad
firmware dir, build failure, esptool failure, port gone). Codes:
[ACTIONS.md → Failure codes](ACTIONS.md#failure-codes).

## Layout

| File | What |
|---|---|
| `plugin_server.py` | The generic plugin API server: HTTP routes, token check, uploads, the `Plugin` interface. No ESP32 code. Re-exports the names of the two modules below |
| `plugin_actions.py` | The action schema (`Action`, `Param`, param validation) and the outcome exceptions (`ActionFailed`, `ActionError`, `HttpError`, ...) |
| `plugin_jobs.py` | Jobs (states, watchdog, cancel, long-poll waits, retention) and the `EventBus` behind `GET /events` |
| `docs_page.py` | Renders README.md into the `GET /docs` HTML page. Shared verbatim by every MonkeyTester plugin; don't edit the copy here. |
| `security.py` | Bind/token policy and request-input validators (MAC, serial port, job/upload ids, contained paths); identical in both ESP32 plugin repos. See [SECURITY.md](SECURITY.md). |
| `esp32_plugin.py` | Board discovery and role ownership, device resolution, the fake server's lifecycle, `main()` and the environment |
| `esp32_actions.py` | The six actions, building the bundled firmware, `GET /config` (a mixin of the plugin class) |
| `esp32_flash.py` | `flasher_args.json`, the esptool command lines (checked values), running a tool inside a job |
| `esp32_ownership.py` | The lock files and role cache shared with ESP32-SENSOR, and the MAC in a native port's USB name |
| `device_config.py` | The six network settings: their checks (the firmware's own), Kconfig defaults, the stored values (`build_defaults.json`), the `nix build` command |
| `firmware/` | The server firmware (ESP-IDF, C) with its own flake, docs (`firmware/docs/mt-control.md`, `server-protocol.md`) and host tests (`bash firmware/test/host/run.sh`) |
| `fake_hub.py` | The fake server: registry/history, hub API answers, MQTT topics and `mqtt`/`clock` directives, mDNS |
| `fake_hub_rules.py` | The fake server's rule language parser and its mock clock |
| `fake_hub_http.py` | The fake server's HTTP request handler (request limits, applying the rules) |
| `fake_mqtt.py` | The fake server's MQTT 3.1.1 broker (standard library; the hub is its only publisher) |
| `board.py` | One board on one serial port: its transport (`port_kind`: UART bridge or native USB-Serial-JTAG), reader thread, MT control, reset |
| `tests/` | Contract and action tests with fake boards (`fake_board.py`) and the fake server; `test_hub.py` covers the server roles, the fake server and the split ownership; `test_mqtt.py` the MQTT feed and directives through a real client (`mqtt_client.py`); `test_device_config.py` building and flashing with `fake_nix.py`, the stored values, and `GET /config`; `test_fake_hub_addr.py` the fake server's advertised address; `test_security.py` the bind/token policy and validators; `test_docs_page.py` the `/docs` renderer |
| `docs/firmware-config.md` | The network-settings spec: Build & Flash is the only save, `GET /config` |
| `packaging/` | The systemd user unit and the macOS LaunchAgent |
