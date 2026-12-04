# Server protocol (proto 1)

The **server** is an ESP32 on the home network that collects every
Esp32-Sensor board's readings. The app talks **only to the server**: it never
connects to a sensor over Wi-Fi. Sensors have no HTTP server any more; they push
their readings to the server.

```
 sensor ──POST /report──▶  server  ◀──GET /devices, /devices/<mac>/history── app
   ▲                                                                     │
   └──────────────── BLE provisioning (docs/ble-provisioning.md) ────────┘
```

Repos: server firmware = `Esp32-Server`; sensor firmware =
`Esp32-Sensor` (BLE provisioning, `POST /report` client); app =
`TemperatureSensor-App`; test plugin = `MonkeyTester-Esp32` (drives both
boards, and a fake server when no server board is attached).

## 1. Discovery (mDNS / DNS-SD)

- The server advertises service type **`_tsserver._tcp`**, port **80**.
- Instance name and hostname: **`tsserver-<last 6 hex digits of the STA MAC>`**,
  lower case (e.g. `tsserver-1a2b3c`, `tsserver-1a2b3c.local`).
- TXT records: `proto=1`, `mac=<aa:bb:cc:dd:ee:ff>`, `fw=<version>`.
- **Sensors** browse `_tsserver._tcp` after they get an IP and use the first
  answer. They re-browse after 3 consecutive failed reports and every 5 min
  while no server is known. A build-time override (`SERVER_HOST`, empty = use mDNS)
  skips discovery.
- **The server has a fixed address** by default: `192.168.125.20`
  (`WIFI_STATIC_IP`, DHCP when built with that option empty).
- **The app does not browse** (for now). It uses a fixed default server address
  (it should be the server's `192.168.125.20`), and Settings has a manual
  "Server address" (host or IP, optional `:port`) that wins when set. iOS still
  needs `NSLocalNetworkUsageDescription` to reach the server; the app raises the
  Local Network prompt on the setup intro sheet.
- One server per network is assumed. If several answer, sensors use the first.

## 2. Sensor → server: `POST /report`

Sent by every sensor once per sampling interval (`TEMP_INTERVAL_S`, default
3 s) and right after it gets an IP. It is the registration, the heartbeat and
the reading in one message.

```http
POST /report HTTP/1.1
Content-Type: application/json

{"proto":1,"mac":"7c:df:a1:a4:8f:44","device":"ts-a1a48f44","ip":"192.168.125.6",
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
 "fw":"0.1.0","ip":"192.168.125.20","time_synced":true,"sensors":2}
```

The app uses it to check a configured server address ("is this a server?").

### `GET /devices`

Every known sensor, sorted by `mac`:

```json
[{"mac":"7c:df:a1:a4:8f:44","device":"ts-a1a48f44","ip":"192.168.125.6",
  "fw":"0.2.0","online":true,"age_s":2,"last_seen_ms":1793920000000,
  "temperature_c":21.5,"ok":true,"err":0}]
```

`temperature_c`/`ok`/`err` are from the last report. `[]` when no sensor has
reported. The app polls this every 5 s for the dashboard.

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

## 5. How the app uses it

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
epoch time in ms (0 until SNTP sync). Directives: only `wifi on|off` (no
`mqtt`).

- `sequence <t1> …` on the server answers with the server's normal JSON for that path
  with **every** `temperature_c` replaced by the next value (for `/devices` that
  is each entry's reading — all entries get the same value for that request).
  Replaced device entries also read `"ok":true,"err":0`. On `POST /report` the
  report is stored as if it carried that `temperature_c` (and `ok` true), and the
  sensor gets the normal answer. Paths without `temperature_c` answer normally.
- Extra server commands:
  - `factory-reset`: erase the registry (NVS), history and the network
    settings saved with `config set`, then reboot (back to the flashed values).
  - `config get|set|reset` (proto 3): the server's run-time network settings
    (Wi-Fi, static address or DHCP), saved on the board and applied at the next
    reboot. See [mt-control.md](mt-control.md), "Run-time config".
  - `forget <mac>`: like `DELETE /devices/<mac>`; `ok {"ok":true,"sensors":<n>}`,
    `err {"error":"unknown device"}`.
- Status object: `{"proto":3,"role":"server","device":"tsserver-…","mac":"…","ip":"…",
  "ssid":"…","rules":0,"sensors":2,"time_synced":true,"wifi":"on","ip_mode":"static",
  "pending_reboot":false}`.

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

## 7. Test plugin (`esp32`)

- One plugin drives every board: `device=` takes a MAC, **`sensor`** or
  **`server`**. Omitted = `sensor` (exactly one sensor must be attached).
- `device=server` resolves to an attached board whose status says `role: server`.
  When none is attached, it resolves to the plugin's **fake server** (a software
  implementation of sections 1–4 and the server's rule language from section 6,
  run by the plugin on the host it runs on, advertised over mDNS as
  `tsserver-fake`). `ESP32_FAKE_SERVER=auto` (default) / `on` (always the fake) /
  `off` (never). Tests do not change between the fake and a real server — but
  while the app uses a fixed server address (section 1), the fake server is only
  reached if the app's Settings address points at the plugin host.
- Example (provision the sensor, then mock the server's answer):

```
PLUGIN: esp32 factory-reset device=server
PLUGIN: esp32 factory-reset device=sensor
PLUGIN: esp32 ble-advertise device=sensor seconds=0
…provision in the app…
PLUGIN: esp32 expect device=server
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
