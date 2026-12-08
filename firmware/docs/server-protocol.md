# Server protocol (proto 1)

The **server** is an ESP32 on the home network that collects every
Esp32-Sensor board's readings. The app talks **only to the server**: it never
connects to a sensor over Wi-Fi. Sensors have no HTTP server any more; they push
their readings to the server.

```
 sensor ──POST /report──▶  server ◀──HTTP GET /devices (poll), history, DELETE── TemperatureSensor-App
   ▲                         ║
   │                         ╚══MQTT live: time + temperatures══▶ TimeAppDemo
   │                             (found via mDNS _tsserver._tcp, TXT mqtt=1883)
   └──────────── BLE provisioning (docs/ble-provisioning.md) ── TemperatureSensor-App
```

Sensors report over HTTP. The server serves two kinds of client:

- **HTTP API** (section 4): TemperatureSensor-App — unchanged, it keeps polling
  `GET /devices`.
- **MQTT live feed** (section 4a) from a broker that runs **on the server
  itself**: the server's **clock** (`mt/system/time`, every second) and the
  sensors' **temperatures** (`mt/device/<mac>`). First client:
  TimeAppDemo, which finds the server over mDNS.

Repos: server firmware = `firmware/` in MonkeyTester-Plugin-Server; sensor
firmware = `Esp32-Sensor` (BLE provisioning, `POST /report` client); apps =
`TemperatureSensor-App` (HTTP) and `TimeAppDemo` (MQTT); test plugins =
`MonkeyTester-Plugin-Server` (`ESP32-SERVER`: builds, flashes and drives the
server board, and runs a fake server when no server board is attached) and
`MonkeyTester-Plugin-Esp32` (`ESP32-SENSOR`: the sensor boards).

Addresses in this document (`192.168.1.x`) are examples only.

## 1. Discovery (mDNS / DNS-SD)

- The server advertises service type **`_tsserver._tcp`**, port **80** (its
  HTTP port).
- Instance name and hostname: **`tsserver-<last 6 hex digits of the STA MAC>`**,
  lower case (e.g. `tsserver-1a2b3c`, `tsserver-1a2b3c.local`).
- TXT records: `proto=1`, `mac=<aa:bb:cc:dd:ee:ff>`, `fw=<version>`,
  **`mqtt=<port>`** — the TCP port of the server's MQTT broker (section 4a),
  `1883` on a board. A client must take the port from TXT (or `/info.json`),
  never assume 1883: the MonkeyTester fake server may use another one.
- **Sensors** browse `_tsserver._tcp` after they get an IP and use the first
  answer. They re-browse after 3 consecutive failed reports and every 5 min
  while no server is known. A build-time override (`SERVER_HOST`, empty = use mDNS)
  skips discovery.
- **The server has a fixed address** by default (`WIFI_STATIC_IP` in
  `main/Kconfig.projbuild`, set at build time with `SERVER_STATIC_IP`; DHCP
  when built with `SERVER_STATIC_IP=dhcp`).
- **MQTT clients (TimeAppDemo) browse `_tsserver._tcp`** (Android
  `NsdManager`, iOS `NWBrowser`; iOS needs `NSLocalNetworkUsageDescription` and
  `NSBonjourServices = ["_tsserver._tcp"]` in Info.plist — no restricted
  entitlement). From the answer they take the host address and the MQTT port
  (TXT `mqtt`).
- **TemperatureSensor-App does not browse** (unchanged): it uses a fixed default
  server address (it should be the server's static address), and Settings has
  a manual "Server address" (host or IP, optional `:port`) that wins when set.
  iOS still needs `NSLocalNetworkUsageDescription` to reach the server; the app
  raises the Local Network prompt on the setup intro sheet.
- One server per network is assumed. If several answer, clients use the
  first.

## 2. Sensor → server: `POST /report`

Sent by every sensor once per sampling interval (`TEMP_INTERVAL_S`, default
3 s) and right after it gets an IP. It is the registration, the heartbeat and
the reading in one message.

```http
POST /report HTTP/1.1
Content-Type: application/json

{"proto":1,"mac":"7c:df:a1:a4:8f:44","device":"ts-a1a48f44","ip":"192.168.1.6",
 "fw":"0.2.0","interval_s":3,"temperature_c":21.5,"ok":true,"err":0}
```

| Field | Type | Meaning |
|---|---|---|
| `proto` | int | 1 |
| `mac` | string | STA MAC, lower case, colon separated. **The device key everywhere.** |
| `device` | string | `ts-<mac4>`, the board's name (as in the old `/info.json`) |
| `ip` | string | The sensor's current IP (informational; nobody connects to it) |
| `fw` | string | Firmware version |
| `interval_s` | int | The sensor's sampling interval; the server uses it for `online` |
| `temperature_c` | number \| null | The reading; `null` when `ok` is false |
| `ok` | bool | The sensor read the probe successfully |
| `err` | int | 0, or the sensor's read error code |

Server replies `200 {"ok":true}`; `400 {"error":"…"}` for a malformed body
(nothing stored); `507 {"error":"registry full"}` when 16 sensors are known and
none can be evicted (see 3). The sensor does not retry a failed report; the
next interval's report replaces it. Body ≤ 512 bytes.

## 3. Registry and history (server side)

- Up to **16 sensors**, keyed by `mac`. An unknown `mac` registers itself on its
  first report. When full, the sensor offline for the longest time is evicted;
  if all 16 are online the report gets 507.
- The registry (mac, device, fw, ip, last reading) is kept in **NVS** so the
  device list survives a server reboot (written at most once per minute per
  sensor, and immediately on first registration). History is **RAM only**.
- **History: the last 3 hours, one point per minute** — 180 points per sensor.
  Each minute bucket keeps the last good reading reported in that minute;
  minutes with no good reading have no point (gaps are allowed).
- **Online:** a sensor is online while its last report is younger than
  `max(3 × interval_s, 15 s)`.
- **Time:** the server syncs time over SNTP (`pool.ntp.org`, Kconfig
  `SERVER_SNTP_SERVER`). All `*_ms` fields are Unix epoch milliseconds from the
  server's clock. Until the first sync they are 0 and `time_synced` is false;
  `age_s` fields are always valid (uptime based).

## 4. App → server API

All responses are `application/json`. CORS is not needed (native app).

### `GET /info.json`

```json
{"proto":1,"role":"server","device":"tsserver-1a2b3c","mac":"aa:bb:cc:1a:2b:3c",
 "fw":"0.1.0","ip":"192.168.1.20","time_synced":true,"sensors":2,"mqtt":1883}
```

The app uses it to check a configured server address ("is this a server?").
`mqtt` is the broker port, the same value as the mDNS TXT record (0 when the
broker is not running). Firmware without the broker (release builds, see 4a)
leaves the field out.

### `GET /devices`

Every known sensor, sorted by `mac`:

```json
[{"mac":"7c:df:a1:a4:8f:44","device":"ts-a1a48f44","ip":"192.168.1.6",
  "fw":"0.2.0","online":true,"age_s":2,"last_seen_ms":1793920000000,
  "temperature_c":21.5,"ok":true,"err":0}]
```

`temperature_c`/`ok`/`err` are from the last report. `[]` when no sensor has
reported. TemperatureSensor-App polls this every 5 s for the dashboard.

### `GET /devices/<mac>`

One entry of `/devices`; `404 {"error":"unknown device"}` if not known. `<mac>`
in the path is lower case with colons (`/devices/7c:df:a1:a4:8f:44`).

### `GET /devices/<mac>/history`

```json
{"mac":"7c:df:a1:a4:8f:44","interval_s":60,
 "readings":[{"ts_ms":1793919900000,"age_s":120,"temperature_c":21.4}, …]}
```

Oldest first, at most 180 entries. `404` for an unknown mac. Each entry is the
reading kept for that minute: `ts_ms` is when it was reported (0 until the server's
clock is synced), `age_s` how long ago.

### `DELETE /devices/<mac>`

Forget a sensor (registry + history). `200 {"ok":true}`, `404` if unknown. A
sensor that is still running re-registers on its next report; the app removes
it from its own list as well and simply ignores macs it does not track.

## 4a. Live feed over MQTT (time + temperatures)

> **Firmware status:** the broker and live feed are built into the **test
> firmware only** (`…-test` flake packages, `CONFIG_MT_CONTROL=y`), together
> with the MT `mqtt …` directives that steer it (mt-control.md). Release
> firmware has no broker: no TXT `mqtt=`, no `/info.json` `mqtt` field.

The server runs an **MQTT broker** (a small built-in MQTT 3.1.1 broker in the
firmware, `main/mqtt_broker.c`: QoS 0, retained messages, packets from a
client capped at 4 KiB — the same behaviour and limits as the MonkeyTester fake
server's broker) and is the only publisher on it. Clients (TimeAppDemo) connect as plain
clients and subscribe; they never publish.

- **Broker:** TCP port `CONFIG_SERVER_MQTT_PORT` (default **1883**, advertised
  as TXT `mqtt=` and `/info.json` `mqtt`). MQTT **3.1.1**, no TLS, no
  authentication (like the HTTP API: home network only). At most
  `CONFIG_SERVER_MQTT_MAX_CLIENTS` (default 4) clients; more are refused.
- **Publisher:** the server publishes as client id `<device>`
  (`tsserver-1a2b3c`). Everything is **QoS 0, retained**, so a client that
  subscribes gets the full current state at once and then every change.
- **Topics** (`<mac>` lower case with colons, like the HTTP paths). The root
  `mt` (MonkeyTester) is app-neutral on purpose: the feed is not tied to one
  app, any app project can subscribe to it. There is one server per network
  and it owns its own broker, so topics carry **no server name**: server-wide
  data lives under `mt/system/`, per-sensor data under `mt/device/`.

| Topic | Payload | Published |
|---|---|---|
| `mt/system/info` | the `GET /info.json` object | at broker start, and whenever a field changes (`sensors`, `ip`, `time_synced`) |
| `mt/system/time` | `{"time":"10:22PM"}` — the display string | **every second** once SNTP has synced (on the second boundary), and at broker start; **nothing** before the first sync |
| `mt/device/<mac>` | one `GET /devices/<mac>` entry | on every stored report of that sensor; when its `online` turns false; at broker start for every registry entry |
| `mt/device/<mac>` | **empty** (zero bytes, retained) | when the sensor is forgotten (`DELETE /devices/<mac>`, `forget`, `factory-reset`) or evicted — clears the retained message |

  ```
  mt/system/time
  {"time":"10:22PM"}

  mt/device/7c:df:a1:a4:8f:44
  {"mac":"7c:df:a1:a4:8f:44","device":"ts-a1a48f44","ip":"192.168.1.6",
   "fw":"0.2.0","online":true,"age_s":0,"last_seen_ms":1793920000000,
   "temperature_c":21.5,"ok":true,"err":0}
  ```

- `time`: the server formats its clock for display and the client shows the
  string **exactly as sent** — no parsing, no time zone or 12/24 h handling in
  the app. Format: 12-hour, no leading zero, no space: `9:07AM`, `10:22PM`,
  `12:05AM`, in the server's time zone (`CONFIG_SERVER_TZ`, a POSIX TZ string,
  default `UTC0`). Until SNTP has synced the server publishes **no** time
  message. A client with no time message shows `--:--`.
- `age_s` is the value **at publish time**. Clients use `online` (republished
  when it turns false) rather than ageing `age_s` themselves.
- **Clients** subscribe to what they need — `mt/system/time`,
  `mt/system/info`, `mt/device/+`, or `mt/#` — keep-alive
  ≤ 30 s, clean session. An empty payload on `devices/<mac>` means the sensor
  is gone. Losing the connection means the server is unreachable: reconnect
  with back-off (1 s doubling to 30 s) and re-browse mDNS after 3 failures.
- Anything a client publishes is not part of the API; the server ignores it.
- History (`GET /devices/<mac>/history`) and `DELETE /devices/<mac>` stay
  HTTP-only.

## 5. How the apps use it

TemperatureSensor-App (HTTP only):

- **Provisioning:** BLE as before (docs/ble-provisioning.md in
  `Esp32-Sensor`). Setup does not contact the server: after the board
  reports `Connected` over BLE, the app disconnects, the user names the sensor
  and it is added (name kept app-side, keyed by mac). The dashboard picks the
  sensor up from the server once it has reported. No sensor IP is stored.
- **Dashboard:** `GET /devices` every 5 s; each tracked mac shows its
  `temperature_c` (or offline / error state). Names stay app-side (keyed by mac).
- **Removing a device:** `DELETE /devices/<mac>` (best effort) and remove it
  locally.
- **History:** `GET /devices/<mac>/history` is available; the app may add a
  chart later (not part of this change).

TimeAppDemo (MQTT only):

- **Finding the server:** mDNS `_tsserver._tcp` (section 1): host and
  TXT `mqtt` port.
- **Live view:** subscribes to `mt/system/time` and shows its `time` string
  exactly as sent; `--:--` until a time message arrives (no server found, not
  connected, or no time published) and when the retained message is cleared.
  Reconnects as in 4a.

## 6. Test control (MT control)

Both firmwares speak the MT control protocol over the console UART
(Esp32-Sensor `docs/mt-control.md`; framing, `ping`, `status`, `rule`,
`clear`, `reboot`, `factory-reset` unchanged) in `-test` builds.

**Roles.** The `status` object (and the `@mt - ready` line) gains
`"role":"sensor"` or `"role":"server"`. The plugin uses it to resolve
`device=sensor` / `device=server` in test steps.

### Server (`role: server`)

The server's HTTP server answers by the **same rule language the sensor used to
have** (`<METHOD> <path> -> <status> [<body>]`, `hang`, `delay`, `sequence`,
`normal`, 16 rules, 200-byte bodies, `{device}{mac}{ip}{ts_ms}` placeholders
filled with the server's values). Rules apply to `/devices`, `/devices/<mac>`,
`/devices/<mac>/history`, `/info.json` and also `POST /report` (e.g.
`POST /report -> 500` to make the server refuse sensors). On the server `<METHOD>`
may also be `DELETE` (for `DELETE /devices/<mac>`); `{ts_ms}` is the server's
epoch time in ms (0 until SNTP sync). Directives: `wifi on|off` and the
**`mqtt …` directives for the broker** (mt-control.md, "MQTT"): take the broker
down, freeze publishing, replace a topic's payload, or run a `sequence` over the
published readings.

- `sequence <t1> …` on the server answers with the server's normal JSON for that path
  with **every** `temperature_c` replaced by the next value (for `/devices` that
  is each entry's reading — all entries get the same value for that request).
  Replaced device entries also read `"ok":true,"err":0`. On `POST /report` the
  report is stored as if it carried that `temperature_c` (and `ok` true), and the
  sensor gets the normal answer. Paths without `temperature_c` answer normally.
- Extra server commands:
  - `factory-reset`: erase the registry (NVS) and history, then reboot (the
    server's network settings are set at build time, so they are not erased).
  - `config get` (proto 3+; read-only since proto 4): the server's network
    settings (Wi-Fi, static address or DHCP), the values the firmware was
    built with. See [mt-control.md](mt-control.md), "Network settings".
  - `forget <mac>`: like `DELETE /devices/<mac>`; `ok {"ok":true,"sensors":<n>}`,
    `err {"error":"unknown device"}`.
- Status object: `{"proto":4,"role":"server","device":"tsserver-…","mac":"…","ip":"…",
  "ssid":"…","rules":0,"sensors":2,"time_synced":true,"wifi":"on","ip_mode":"static",
  "mqtt":"on","mqtt_publish":"on","mqtt_port":1883,"mqtt_clients":0,"mqtt_state":"listening"}`
  (mt-control.md, "Status object").

### Sensor (`role: sensor`)

The sensor has no HTTP server, so HTTP rules are rejected
(`err {"error":"no HTTP server; set rules on the server"}`). New directives:

```
report off            # stop sending POST /report (the server sees it go offline)
report on
temp <t1> [<t2> …]    # report these values in turn instead of the probe (1–8, -55..125)
temp normal           # report the probe again
```

`wifi on|off`, `mqtt on|off`, `prov-start`, `factory-reset` stay as they are.
Status gains `"role":"sensor"`, `"server":"<host:port or empty>"`,
`"report":"on|off"`, `"last_report":"ok|fail|none"`.

## 7. Test plugins (`ESP32-SERVER`, `ESP32-SENSOR`)

- Two plugins split the boards by role: `ESP32-SERVER`
  (MonkeyTester-Plugin-Server, :8093) owns the server boards, `ESP32-SENSOR`
  (MonkeyTester-Plugin-Esp32, :8091) the sensor boards. A test step names the
  plugin: `ESP32-SERVER: <action> [key=value …]`.
- On `ESP32-SERVER`, `device=` is a MAC or serial port, or `hub`/`server`
  (the default when omitted): the one attached board whose status says
  `role: server` (or `hub`). When none is attached, it resolves to the plugin's
  **fake server** (a software implementation of sections 1–4 and the server's
  rule language from section 6, run by the plugin on the host it runs on,
  advertised over mDNS as `tshub-fake`, HTTP on port 8092).
  `ESP32_FAKE_HUB=auto` (default) / `on` (always the fake) / `off` (never).
  `device=sensor` is answered with `wrong_plugin`. The fake server also runs an MQTT broker with the topics of
  section 4a (including `time`) and the `mqtt` directives, and advertises its
  own port in TXT `mqtt=` (it may not be 1883 on the plugin host). The fake
  **never serves real time**: all its wall-clock values (`time`,
  `last_seen_ms`, history `ts_ms`, `{ts_ms}`) come from a mock clock, frozen at
  2026-01-01T00:00:00Z until a test sets it, and it publishes **no
  `mt/system/time` until a test sets the clock** (`clock off` stops it again) (`clock …`, fake only; a board
  keeps SNTP and rejects `clock`). Tests do not
  change between the fake and a real server; TimeAppDemo finds either one over
  mDNS. (TemperatureSensor-App only reaches the fake if its Settings address
  points at the plugin host.)
- Example (provision the sensor, then mock the server's answer):

```
ESP32-SERVER: factory-reset
ESP32-SENSOR: factory-reset
ESP32-SENSOR: ble-advertise seconds=0
…provision in the app…
ESP32-SERVER: expect
  GET /devices -> sequence 17 18 19
END
```

## 8. Wi-Fi during BLE provisioning (sensor)

So BLE gets the radio and nothing races the new credentials, the sensor
**pauses its station** during provisioning: it disconnects and its reconnect
watchdog stops; the Wi-Fi driver stays started so `prov-scan` works.

- **Button (release) builds:** paused when advertising starts.
- **Always (debug) builds:** paused when an app connects over BLE (advertising
  alone does not pause it, or Wi-Fi would never come up).
- **Resumed** when the app applies new credentials (the station joins the new
  network and the IP goes back over BLE), when the window times out, or when
  the app disconnects without applying (the station rejoins the saved
  network).
