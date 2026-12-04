# MT control protocol (proto 3) — server

Test builds of the server (`CONFIG_MT_CONTROL=y`, on in every `…-test` flake
package) let a test harness — the
[MonkeyTester-Esp32](http://192.168.125.70:3000/blackjackfruit/MonkeyTester-Esp32)
plugin — tell the server **how to answer the app** (and the sensors). Before an
app test checks a screen, it loads a few response rules ("answer
`GET /devices` with 500"), and the server's HTTP server answers by those rules
until they are cleared. Release firmware built without `MT_CONTROL` has none
of this code.

This is the same protocol as the Esp32-Sensor firmware's
`docs/mt-control.md` (framing, `ping`, `status`, `rule`, `clear`, `reboot`,
`factory-reset`), with the server's role, API paths and commands
([server-protocol.md](server-protocol.md) section 6). Proto 3 adds the server's
run-time network settings (`config`, below).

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
  tells the server from a sensor (`device=server`).
- Request lines are at most 256 bytes; longer ones get `err`.

## Commands

| Command | Effect | `ok` payload |
|---|---|---|
| `ping` | — | `{"proto":3}` |
| `status` | — | status object |
| `rule <rule-line>` | Apply one change (grammar below). Changes accumulate: a rule for the same method and path replaces the earlier one, `-> normal` removes it, everything else stays as it was | `{"rules":<count>}` |
| `clear` | Drop every rule and directive: the server behaves normally again | `{"rules":0}` |
| `reboot` | Reply, then reboot (rules are lost; the registry survives, history does not) | `{"rebooting":true}` |
| `factory-reset` | Erase the sensor registry (NVS), all history and the network settings saved with `config set` (NVS namespace `mtcfg`), reply, then reboot: the server comes back with the values it was flashed with | `{"rebooting":true}` |
| `config get` | Read the network settings (below) | `{"config":{…},"build":{…},"board":[…],"password_set":true,"pending_reboot":false}` |
| `config set <key> <value…>` | Check the value and save it on the board (NVS); it takes effect at the next reboot | `{"saved":"<key>","pending_reboot":true}` |
| `config reset [<key>]` | Drop one saved key, or every saved key (back to the flashed values); takes effect at the next reboot | `{"board":[…keys still saved…],"pending_reboot":true}` |
| `forget <mac>` | Like `DELETE /devices/<mac>`: drop the sensor's registry entry (NVS) and history. A sensor that is still running re-registers on its next report. `err {"error":"unknown device"}` if not known, `bad mac` if malformed | `{"ok":true,"sensors":<count>}` |

Rules live in RAM: a reboot clears them. Unknown commands (including the
sensor's `prov-start` / `ap-start`) and bad rule lines get `err` with a
message saying what is wrong.

## Status object

```json
{"proto":3,"role":"server","device":"tsserver-1a2b3c","mac":"aa:bb:cc:1a:2b:3c",
 "ip":"192.168.125.20","ssid":"MyNet","rules":0,"sensors":2,
 "time_synced":true,"wifi":"on","ip_mode":"static","pending_reboot":false}
```

One line. `ip` is `""` without a lease. `ssid` is the network the station uses
since boot. `sensors` is the number of sensors in the registry, `time_synced`
whether SNTP has set the clock, `wifi` the `wifi on|off` directive, `ip_mode`
how the station got its address since boot (`static`, or `dhcp`: `ip` is `dhcp`,
or the static settings did not parse), `pending_reboot` whether the saved
settings differ from the ones in use (a `config set`/`config reset` since boot
that a reboot will apply).

## Run-time config

The server's network settings. Each has a **build-time** value (Kconfig, filled
by the flake from the `SERVER_*` variables: the board's defaults) and may have a
value **saved on the board** (NVS namespace `mtcfg`, one string per key, named
like the key). The effective value is the saved one if set, else the build-time
one. The station reads the effective values **once, at boot**: `config set` and
`config reset` take effect at the next reboot (`reboot`), there is no hot
reconfiguration.

| Key | Value | Build-time (flake env) |
|---|---|---|
| `wifi_ssid` | 0-32 bytes (empty: join no network) | `SERVER_WIFI_SSID` |
| `wifi_password` | empty (open network) or 8-64 bytes; **write-only** | `SERVER_WIFI_PASSWORD` |
| `ip` | dotted quad, or `dhcp` (then `netmask`/`gateway`/`dns` are unused) | `SERVER_STATIC_IP` |
| `netmask` | dotted quad with contiguous one bits, not `0.0.0.0` | `SERVER_STATIC_NETMASK` |
| `gateway` | dotted quad | `SERVER_STATIC_GATEWAY` |
| `dns` | dotted quad, or empty (= the gateway) | `SERVER_STATIC_DNS` |

A dotted quad is four decimal numbers 0-255 without leading zeros
(`192.168.125.20`). Build-time defaults: no Wi-Fi, `192.168.125.20`,
`255.255.255.0`, gateway `192.168.125.1`, DNS `192.168.125.9`.

- `config set <key> <value…>`: one key per request. The value is everything
  after the single space that follows the key, verbatim, so it may contain (and
  start with) spaces; `config set dns` (nothing after the key) sets an empty
  value. The request line is still capped at 256 bytes.
- `config get`:

  ```json
  {"config":{"wifi_ssid":"MyNet","ip":"192.168.125.30","netmask":"255.255.255.0",
             "gateway":"192.168.125.1","dns":"192.168.125.9"},
   "build":{"wifi_ssid":"MyNet","ip":"192.168.125.20","netmask":"255.255.255.0",
            "gateway":"192.168.125.1","dns":"192.168.125.9"},
   "board":["ip"],"password_set":true,"pending_reboot":true}
  ```

  `config` is the effective values (what the next boot uses), `build` the
  flashed ones, `board` the keys saved on the board (in key order),
  `password_set` whether the effective password is not empty. The password is
  never sent back. `ip` reads `dhcp` for DHCP, also when the build-time static
  address is empty.
- `pending_reboot` (in every reply and in `status`) is true while any effective
  value differs from the one in use since boot; setting a key to the value it
  already has leaves it false.
- Errors (`err {"error":"…"}`): `unknown key`, `missing key`, `bad ip`,
  `bad netmask`, `bad gateway`, `bad dns`, `ssid too long` (over 32 bytes),
  `password too short` (1-7 bytes), `password too long` (over 64 bytes),
  `expected config get, set or reset`, `unexpected arguments`,
  `nvs write failed` / `nvs erase failed`.
- `factory-reset` erases every saved key.
- Release builds (no `MT_CONTROL`) have no `config` command and use the
  build-time values only (a value a test build saved in NVS is ignored).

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

The server has no MQTT client, so `mqtt on|off` is rejected, as are the
sensor's `report` and `temp` directives.

### Limits

Up to 16 response rules; a body is at most 200 bytes; a path at most 63; a
`sequence` has at most 8 values. Going over gets `err`.
