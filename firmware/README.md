# Esp32-Server

ESP32 server: registry and 3-hour history for Esp32-Sensor boards; the app
reads all sensor data from it.

The server is an ESP32 / ESP32-C3 on the home network that collects every
Esp32-Sensor board's readings (the sensor firmware, a sibling repo). Sensors
push a `POST /report` every sampling interval; the app (TemperatureSensor-App)
talks **only to the server** and never to a sensor over Wi-Fi.

```
 sensor ──POST /report──▶  server  ◀──GET /devices, /devices/<mac>/history── app
                             ║
                             ╚══ MQTT live feed (port 1883): time + temperatures ══▶ TimeAppDemo
```

The wire protocol (proto 1) is specified in
**[docs/server-protocol.md](docs/server-protocol.md)**; this firmware implements its
server side:

- **Discovery**: mDNS/DNS-SD service `_tsserver._tcp` on port 80, instance name
  and hostname `tsserver-<last 6 hex of the STA MAC>` (`tsserver-1a2b3c.local`), TXT
  `proto=1`, `mac=<aa:bb:…>`, `fw=<version>`, `mqtt=<broker port>`.
- **Registry**: up to 16 sensors keyed by MAC, registered by their first
  report. When full, the sensor offline the longest is evicted; if all 16 are
  online the report gets `507`. Kept in NVS (written on registration and at
  most once a minute per sensor), so the list survives a reboot.
- **History**: the last 3 hours, one point per minute (the last good reading
  in that minute), RAM only.
- **Online**: a sensor is online while its last report is younger than
  `max(3 × interval_s, 15 s)`.
- **Time**: SNTP (`pool.ntp.org` by default); `*_ms` fields are Unix epoch
  ms, `0` until the first sync (`time_synced`).
- **API**: `POST /report`, `GET /info.json` (with `"mqtt":<port>`), `GET /devices`,
  `GET /devices/<mac>`, `GET /devices/<mac>/history`, `DELETE /devices/<mac>`.
- **MQTT live feed** (section 4a; **`-test` builds only**, compiled with
  `CONFIG_MT_CONTROL` — release firmware has no broker, no TXT `mqtt=` and no
  `/info.json` `mqtt`): a small built-in MQTT 3.1.1 broker on
  TCP 1883 — no TLS, no auth, QoS 0, everything retained, at most 4 clients,
  client packets capped at 4 KiB, keep-alive enforced, `+`/`#` filters,
  clients' own publishes acknowledged and dropped. The server publishes
  `mt/system/info` (the `/info.json` object, on change),
  `mt/system/time` (`{"time":"10:22PM"}` every second once SNTP has synced,
  nothing before; time zone `SERVER_TZ`) and `mt/device/<mac>` (one
  `/devices/<mac>` entry on every report and when it goes offline; empty when
  forgotten or evicted).
- **Test control** (`-test` builds): the `@mt` serial protocol with
  `"role":"server"`: HTTP response rules for every API path including
  `POST /report`, `sequence` replacing every `temperature_c`, `forget <mac>`,
  `factory-reset` (registry + history), and the `mqtt` directives for the
  feed (`mqtt off|on`, `mqtt publish off|on`, `mqtt payload <topic>
  <body>|empty|normal`, `mqtt sequence <t…>|normal`). See
  **[docs/mt-control.md](docs/mt-control.md)**.

Quick check against a running server (the addresses are examples; use your
own):

```sh
avahi-browse -rt _tsserver._tcp
curl http://tsserver-1a2b3c.local/info.json
curl http://tsserver-1a2b3c.local/devices
curl -X POST http://tsserver-1a2b3c.local/report -d \
  '{"proto":1,"mac":"7c:df:a1:a4:8f:44","device":"ts-a1a48f44","ip":"192.168.1.6","fw":"0.2.0","interval_s":3,"temperature_c":21.5,"ok":true,"err":0}'
mosquitto_sub -h tsserver-1a2b3c.local -p 1883 -t 'mt/#' -v     # the live feed
```

## Build

Everything builds hermetically with Nix (ESP-IDF 5.5 from
[nixpkgs-esp-dev](https://github.com/mirrexagon/nixpkgs-esp-dev)). mDNS is the
`espressif/mdns` component from esp-protocols (`mdns-v1.9.1`), a managed
component in IDF 5.x; the build runs offline, so the flake vendors it with
`fetchFromGitHub` and points `MDNS_COMPONENT_DIR` at it.

| Package | Chip | MT control |
|---|---|---|
| `firmware-c3-release` | ESP32-C3 | – |
| `firmware-c3-release-test` | ESP32-C3 | ✓ |
| `firmware-esp32-release` | classic ESP32 | – |
| `firmware-esp32-release-test` | classic ESP32 | ✓ |

The server has no provisioning: **its Wi-Fi network and addressing are set at
build time**, and nothing changes them at run time. To change a setting, build
and flash a new firmware. `-test` builds can report the values they were built
with over MT control (`config get`; see [docs/mt-control.md](docs/mt-control.md),
"Network settings"). The MonkeyTester-Plugin-Server plugin (this repo's root)
builds and flashes this firmware with settings (`ESP32-SERVER: flash ip=…`).
Flake evaluation is pure, so pass it through the environment with `--impure`:

```sh
SERVER_WIFI_SSID='MyNet' SERVER_WIFI_PASSWORD='secret' \
  nix build --impure .#firmware-c3-release-test -o result-server
```

Without `--impure` (or with the variables unset) `CONFIG_WIFI_SSID` is empty and
the server stays offline (it logs an error). The password ends up in the Nix
store, readable by local users.

The server has a **fixed address** by default: the `WIFI_STATIC_*` Kconfig
defaults in `main/Kconfig.projbuild` (netmask `255.255.255.0`; address, gateway
and DNS set for the maintainer's network). Override them for yours at build
time, or build a DHCP server with `SERVER_STATIC_IP=dhcp` (the addresses below
are examples):

```sh
SERVER_WIFI_SSID='MyNet' SERVER_WIFI_PASSWORD='secret' \
SERVER_STATIC_IP=192.168.1.20 SERVER_STATIC_GATEWAY=192.168.1.1 SERVER_STATIC_DNS=192.168.1.1 \
  nix build --impure .#firmware-c3-release-test -o result-server
```

Keep the address out of the router's DHCP pool (or reserve it there). One server
per network: two boards built with the same address conflict.

Nix only sees files tracked by git: `git add` new files before `nix build`.

Host unit tests (registry, eviction, history buckets, online rule, NVS record,
`/report` parsing, every JSON document, the MT rule language incl. the `mqtt`
directives, the network settings checks and `config get` JSON, the MQTT codec
and topic filters, and the real broker driven over loopback TCP with POSIX
shims for FreeRTOS/lwIP; no ESP-IDF):

```sh
test/host/run.sh          # or: nix build .#host-tests
nix flake check           # host tests + a firmware-c3-release-test build
```

Development shell with both toolchains (`MDNS_COMPONENT_DIR` and
`IDF_COMPONENT_MANAGER=0` preset):

```sh
nix develop
idf.py set-target esp32c3 && idf.py menuconfig && idf.py build
```

## Flash and monitor

```sh
ESP_PORT=/dev/ttyUSB0 nix run .#flash-c3-release-test   # also flash-c3-release,
                                                        # flash-esp32-release[-test]
ESP_PORT=/dev/ttyUSB0 nix run .#monitor
```

The flash apps write the package built in pure mode, i.e. **without Wi-Fi**.
To flash a build that has your network, point them at it with `SERVER_FIRMWARE`
(the chip must match the app):

```sh
SERVER_WIFI_SSID='MyNet' SERVER_WIFI_PASSWORD='secret' \
  nix build --impure .#firmware-c3-release-test -o result-server
SERVER_FIRMWARE=$PWD/result-server ESP_PORT=/dev/ttyUSB0 nix run .#flash-c3-release-test
```

## Configuration (Kconfig, `idf.py menuconfig`)

| Option | Default | Meaning |
|---|---|---|
| `WIFI_SSID` / `WIFI_PASSWORD` | `""` | The network the server joins (flake: `SERVER_WIFI_SSID` / `SERVER_WIFI_PASSWORD`) |
| `WIFI_STATIC_IP` | see `main/Kconfig.projbuild` | Fixed station address; empty = DHCP (flake: `SERVER_STATIC_IP`, `dhcp` = DHCP) |
| `WIFI_STATIC_NETMASK` | `255.255.255.0` | Netmask with a static address (flake: `SERVER_STATIC_NETMASK`) |
| `WIFI_STATIC_GATEWAY` | see `main/Kconfig.projbuild` | Gateway with a static address (flake: `SERVER_STATIC_GATEWAY`) |
| `WIFI_STATIC_DNS` | see `main/Kconfig.projbuild` | DNS server with a static address; empty = the gateway (flake: `SERVER_STATIC_DNS`) |
| `HTTP_PORT` | `80` | API port, advertised over mDNS (the protocol fixes 80) |
| `SERVER_SNTP_SERVER` | `pool.ntp.org` | Time source |
| `SERVER_TZ` | `UTC0` | POSIX TZ string for the `mt/system/time` display string (test builds) |
| `SERVER_MQTT_PORT` | `1883` | MQTT broker port (TXT `mqtt=`, `/info.json` `mqtt`; test builds) |
| `SERVER_MQTT_MAX_CLIENTS` | `4` | Clients at once (1–8, ~10 KB heap each); more get CONNACK 3 (test builds) |
| `MT_CONTROL` | `n` | `@mt` serial test control (on in `-test` packages) |

Flash layout: 4 MB, one 1.5 MB factory app partition, NVS at `0x9000`.

## Source layout

| File | |
|---|---|
| `main/server_core.c` | Pure logic: `/report` parsing, registry + eviction, history ring, online rule, NVS record, all JSON (host-tested) |
| `main/server.c` | Registry lock, NVS persistence, identity, SNTP |
| `main/http_server.c` | HTTP API and the MT rule gate |
| `main/server_mdns.c` | `_tsserver._tcp` advertisement |
| `main/mqtt_broker.c` | Embedded MQTT 3.1.1 broker: one task, select(), retained table, client cap (host-tested via `test/host/shim`) |
| `main/mqtt_codec.c` | MQTT wire format, packet cap, topic filters (host-tested) |
| `main/mqtt_feed.c` | What is published when, through the MT `mqtt` directives |
| `main/wifi.c` | Station + re-association watchdog |
| `main/netcfg.c` | The build-time network settings (Kconfig) the station uses |
| `main/mt_config.c` | Network-settings keys, value checks and the `config get` JSON (host-tested) |
| `main/mt_control.c`, `main/mt_rules.c` | MT control (test builds) and its rule language (host-tested) |

## Related

- Esp32-Sensor: the sensor side (`POST /report` client, mDNS browse, MT role
  `sensor`).
- MonkeyTester-Plugin-Server (this repo's root): the `ESP32-SERVER` test
  plugin that builds, flashes and drives this firmware and runs the fake
  server. The sensor boards belong to MonkeyTester-Plugin-Esp32
  (`ESP32-SENSOR`).
- TemperatureSensor-App (HTTP) and TimeAppDemo (MQTT): the apps that talk to
  the server.
