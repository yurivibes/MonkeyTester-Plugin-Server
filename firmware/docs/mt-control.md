# MT control protocol (proto 4) — server

Test builds of the server (`CONFIG_MT_CONTROL=y`, on in every `…-test` flake
package) let a test harness — the `ESP32-SERVER` plugin in this repo's root
(MonkeyTester-Plugin-Server) — tell the server **how to answer the app** (and the sensors) — over HTTP and
over its MQTT broker. Before an
app test checks a screen, it loads a few response rules ("answer
`GET /devices` with 500"), and the server's HTTP server answers by those rules
until they are cleared. Release firmware built without `MT_CONTROL` has none
of this code.

This is the same protocol as the Esp32-Sensor firmware's
`docs/mt-control.md` (framing, `ping`, `status`, `rule`, `clear`, `reboot`,
`factory-reset`), with the server's role, API paths and commands
([server-protocol.md](server-protocol.md) section 6). Proto 3 added the server's
network settings (`config`, below); proto 4 makes them read-only: `config get`
stays, `config set` and `config reset` are gone, and the settings are always
the values the firmware was built with.

## Framing

- The console UART at 115 200 baud 8N1 (the same port as the boot log and
  `nix run .#monitor`). Lines end with `\n`; a trailing `\r` is ignored.
- Protocol lines start with `@mt ` so they can be picked out of the normal
  ESP-IDF log. Anything else on the line stream is log output.
- Request: `@mt <id> <command> [args…]`. `<id>` is 1–16 chars of `[0-9A-Za-z_-]`
  chosen by the sender and echoed back.
- Reply, exactly one per request, as one line:
  - `@mt <id> ok <json-object>`
  - `@mt <id> err {"error":"<message>"}`
- Unsolicited: `@mt - ready <status-json>` once at boot, after the HTTP
  server and Wi-Fi have been started. Its `"role":"server"` is how the plugin
  tells the server from a sensor (`device=server` / `device=hub`; the plugin
  reports it as role `hub`).
- Request lines are at most 320 bytes; longer ones get `err` (room for a
  `rule mqtt payload` with a 63-byte topic and a 200-byte body).

## Commands

| Command | Effect | `ok` payload |
|---|---|---|
| `ping` | — | `{"proto":4}` |
| `status` | — | status object |
| `rule <rule-line>` | Apply one change (grammar below). Changes accumulate: a rule for the same method and path replaces the earlier one, `-> normal` removes it, everything else stays as it was | `{"rules":<count>}` |
| `clear` | Drop every rule and directive (HTTP and MQTT): the server behaves normally again, and every MQTT topic an override touched is republished with its real payload | `{"rules":0}` |
| `reboot` | Reply, then reboot (rules are lost; the registry survives, history does not) | `{"rebooting":true}` |
| `factory-reset` | Erase the sensor registry (NVS) and all history, reply, then reboot | `{"rebooting":true}` |
| `config get` | Read the network settings (below) | `{"config":{…},"password_set":true}` |
| `forget <mac>` | Like `DELETE /devices/<mac>`: drop the sensor's registry entry (NVS) and history. A sensor that is still running re-registers on its next report. `err {"error":"unknown device"}` if not known, `bad mac` if malformed | `{"ok":true,"sensors":<count>}` |

Rules live in RAM: a reboot clears them. Unknown commands (including the
sensor's `prov-start` / `ap-start`) and bad rule lines get `err` with a
message saying what is wrong.

## Status object

```json
{"proto":4,"role":"server","device":"tsserver-1a2b3c","mac":"aa:bb:cc:1a:2b:3c",
 "ip":"192.168.1.20","ssid":"MyNet","rules":0,"sensors":2,
 "time_synced":true,"wifi":"on","ip_mode":"static","mqtt":"on","mqtt_publish":"on",
 "mqtt_port":1883,"mqtt_clients":1,"mqtt_state":"listening"}
```

One line. `ip` is `""` without a lease. `ssid` is the network the station
uses. `sensors` is the number of sensors in the registry, `time_synced`
whether SNTP has set the clock, `wifi` the `wifi on|off` directive, `ip_mode`
how the station got its address (`static`, or `dhcp`: `ip` is `dhcp`, or the
static settings did not parse). Proto 3's `pending_reboot` is gone.
`mqtt` / `mqtt_publish` are the MQTT directives below, `mqtt_port` the
broker's port (0 if it could not listen), `mqtt_clients` the number of
clients connected to the broker now (lets a test wait until the app has
subscribed), `mqtt_state` `listening` (or `error: broker not running` if
the broker could not listen; like the fake server's). `rules` counts HTTP
rules and MQTT `payload` / `sequence` overrides together.

## Network settings

The server's network settings are **build-time** values (Kconfig, filled by the
flake from the `SERVER_*` variables). Nothing changes them at run time: to use
other values, build and flash a new firmware (the MonkeyTester-Plugin-Server
plugin's `flash` does both). `config get` reads them.

| Key | Value | Build-time (flake env) |
|---|---|---|
| `wifi_ssid` | 0-32 bytes (empty: join no network) | `SERVER_WIFI_SSID` |
| `wifi_password` | empty (open network) or 8-64 bytes; **never read back** | `SERVER_WIFI_PASSWORD` |
| `ip` | dotted quad, or `dhcp` (then `netmask`/`gateway`/`dns` are unused) | `SERVER_STATIC_IP` |
| `netmask` | dotted quad with contiguous one bits, not `0.0.0.0` | `SERVER_STATIC_NETMASK` |
| `gateway` | dotted quad | `SERVER_STATIC_GATEWAY` |
| `dns` | dotted quad, or empty (= the gateway) | `SERVER_STATIC_DNS` |

A dotted quad is four decimal numbers 0-255 without leading zeros
(`192.168.1.20`). Build-time defaults (`main/Kconfig.projbuild`): no Wi-Fi and
a fixed static address with netmask `255.255.255.0`, gateway and DNS, set for
the maintainer's network. The plugin checks
every value with these rules before it builds (`device_config.py`, the same
checks as `mt_cfg_validate` in `main/mt_config.c`).

- `config get`:

  ```json
  {"config":{"wifi_ssid":"MyNet","ip":"192.168.1.20","netmask":"255.255.255.0",
             "gateway":"192.168.1.1","dns":"192.168.1.1"},
   "password_set":true}
  ```

  (Example addresses.) `config` is the values the board runs with, `password_set` whether the
  password is not empty. The password is never sent back. `ip` reads `dhcp`
  for DHCP, also when the build-time static address is empty.
- Errors (`err {"error":"…"}`): `expected config get` (any other subcommand,
  including proto 3's `set` and `reset`), `unexpected arguments`.
- Firmware with proto 3 could save overrides on the board (NVS namespace
  `mtcfg`). Proto 4 never reads that namespace, so a board flashed with it
  runs on its build-time values even if old overrides are left in NVS.
- Release builds (no `MT_CONTROL`) have no `config` command.

## Rule language

One rule per line. The plugin drops blank lines and lines starting with `#`
before sending.

### HTTP responses

```
<METHOD> <path> -> <status> [<body>]
<METHOD> <path> -> hang
<METHOD> <path> -> delay <ms> <status> [<body>]
<METHOD> <path> -> sequence <t1> [<t2> …]
<METHOD> <path> -> normal
```

- `<METHOD>` is `GET`, `POST`, `DELETE` or `ANY` (`DELETE` is a server
  addition, for `DELETE /devices/<mac>`). `<path>` is matched exactly against
  the request path without the query string. A rule for the exact method wins
  over an `ANY` rule. Rules apply to the server's paths —
  `/info.json`, `/devices`, `/devices/<mac>`, `/devices/<mac>/history`,
  `POST /report`, `DELETE /devices/<mac>` — and to any other path (`<mac>`
  in a path is lower case with colons: `GET /devices/7c:df:a1:a4:8f:44`).
- `<status>` is 100–599. `<body>` is the rest of the line, sent as-is with
  `Content-Type: application/json` when it starts with `{` or `[`, otherwise
  `text/plain`. Without a body the response is empty.
- In the body, `{device}`, `{mac}`, `{ip}` and `{ts_ms}` are replaced with the
  **server's** values (`tsserver-…`, its MAC and IP; `{ts_ms}` is the server's Unix
  epoch time in ms, `0` until SNTP has synced). Example:
  `GET /info.json -> 200 {"proto":1,"role":"server","device":"{device}","mac":"{mac}","fw":"9.9.9","ip":"{ip}","time_synced":false,"sensors":0}`
- `hang` accepts the request and never answers (until the rule is removed or
  cleared — then the request is served by the current rules — or 120 s pass,
  then the connection is closed). Other requests keep being served.
- `delay <ms>` (0–60000) waits, then answers.
- `sequence <t1> [<t2> …]` answers with the server's **normal** response for that
  request, with **every** `temperature_c` in it replaced by the next value:
  the first request gets `<t1>`, the next `<t2>`, and after the last value it
  starts again at `<t1>`. Only requests this rule answers move it on (exactly
  once per request). Setting the rule again starts over at `<t1>`. 1–8
  values, each a plain decimal number (`17`, `-5.5`, `21.25`) from -55 to
  125 °C.
  - `GET /devices`: every entry's `temperature_c` is the value (all entries
    the same value for that request), with `"ok":true,"err":0`. `online`,
    `age_s` etc. stay real.
  - `GET /devices/<mac>`: that entry, likewise. Unknown mac: the normal 404.
  - `GET /devices/<mac>/history`: every reading's `temperature_c`.
  - `POST /report`: the report is stored as if it carried
    `"temperature_c":<t>,"ok":true,"err":0` (registry and history), and the
    sensor gets the normal answer. A malformed body still gets 400.
  - Paths without a `temperature_c` (`/info.json`, `DELETE …`) answer
    normally; paths the server does not serve answer the normal 404.

  Example, the dashboard shows 17 → 18 → 19 → 17 → … for every sensor:
  `GET /devices -> sequence 17 18 19`
- `normal` removes the rule for exactly that method and path, so the request is
  served normally again (or by an `ANY` rule for the path, if there is one).
  Removing a rule that doesn't exist is fine.
- A rule for `POST /report` replaces the real handler: nothing is stored
  (except with `sequence`, above). `POST /report -> 500` makes the server refuse
  every sensor, so they go offline in `/devices` after `max(3 × interval_s,
  15 s)`. `POST /report -> 507 {"error":"registry full"}` imitates a full server.
- Requests no rule matches are served normally.

### Directives

```
wifi off      # leave the network and stop re-associating
wifi on
```

The sensor's `report` and `temp` directives are rejected, and so is the fake
server's `clock` directive (a board keeps its SNTP clock). The fake server has
no `wifi` directive and no `DELETE` rules.

### MQTT (the live feed: time + temperatures, server-protocol.md 4a)

The embedded MQTT broker (TCP port `CONFIG_SERVER_MQTT_PORT`, default 1883,
TXT `mqtt=`) is part of the test builds only, like the rest of MT control;
release firmware has no broker. Grammar, topic checks, error messages and
semantics are the fake server's (`fake_hub.py` in this repo's root,
`_mqtt_directive` / `_republish`), so the same test lines work on both.

```
mqtt off                          # broker drops every client and refuses new ones
mqtt on                           # broker accepts clients again (they get the retained state)
mqtt publish off                  # broker stays up, the server stops publishing:
                                  #   the app stays connected but sees no changes
mqtt publish on                   # publish again, and republish every topic now
mqtt payload <topic> <body>       # <topic>'s retained payload is <body> instead
mqtt payload <topic> empty        # <topic>'s retained payload is zero bytes
mqtt payload <topic> normal       # remove the override, republish the real one
mqtt sequence <t1> [<t2> …]       # readings published in turn: see below
mqtt sequence normal
```

- `<topic>` is the **whole topic**, as a client sees it:
  `mt/system/time`, `mt/system/info` or `mt/device/<mac>`
  (`<mac>` lower case with colons), e.g. `mqtt payload mt/system/time …`.
  The same line works on a board and on the fake. A topic without the `mt/`
  root or any other topic gets `err`.
- A `time` override is published every second in place of the real time,
  so `mqtt payload mt/system/time {"time":"10:22PM"}` makes the client show
  `10:22PM`, and `mqtt payload mt/system/time empty` clears it (the client
  shows `--:--`). The override goes out whether or not SNTP has synced the
  board's clock (`time_synced` false): without an override nothing is
  published on `mt/system/time` until the clock is synced.
- `payload` publishes the override at once (retained, QoS 0; after
  `mqtt publish on` if publishing is off) and keeps it: every
  time the server would publish that topic it publishes the override instead,
  until `normal` or `clear`. `<body>` is the rest of the line, sent as-is,
  with the same `{device}`, `{mac}`, `{ip}`, `{ts_ms}` placeholders and the
  same 200-byte limit as an HTTP rule body. It need not be JSON (a malformed
  payload is a valid test). The override works for a `<mac>` the server has
  never seen: the app sees a sensor that only exists on MQTT.
  `empty` simulates a forgotten sensor without touching the registry.
- `sequence` replaces `temperature_c` in every `devices/<mac>` message the
  server publishes with the next value (`ok` true, `err` 0), in turn, wrapping
  like the HTTP `sequence`; the registry and history keep the real readings.
  Every publish moves it on once, so with two sensors reporting they take
  alternate values. Setting it again starts at `<t1>`. Same value rules as
  HTTP (1–8 values, -55..125). A `payload` override for a topic wins over
  `sequence`.
- `mqtt publish off` stops the `time` ticks too (a client's clock stops).
- `mqtt off` closes every client connection without a DISCONNECT (the app
  sees the server vanish while HTTP keeps working); `mqtt on` lets clients
  reconnect, and they get the retained state as normal.
- `wifi off` takes MQTT down with the network; the directives keep their
  state.
- Errors (`err {"error":"…"}`), as the fake server's:
  `expected mqtt on|off, publish, payload or sequence` (`mqtt` alone),
  `unknown mqtt directive '<word>' (on, off, publish, payload or sequence)`
  (also `mqtt on <more>`), `expected mqtt publish on|off`,
  `expected mqtt payload <topic> <body>|empty|normal`,
  `topic too long (max 63)`, `bad topic '<topic>': write the whole topic,
  mt/system/time, mt/system/info or mt/device/<mac> (mac lower case with
  colons)`, `payload too long (max 200 bytes)`, `too many rules (max 16)`,
  and the HTTP `sequence` value errors.

### Limits

Up to 16 rules (HTTP rules plus MQTT `payload` overrides plus an MQTT
`sequence`); a body or MQTT payload is at most 200 bytes; a path or MQTT topic
at most 63; a `sequence` has at most 8 values. Going over gets `err`.
