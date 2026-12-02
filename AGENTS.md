# MonkeyTester-Plugin-Server — Agent Guide

## Purpose
The `ESP32-SERVER` device plugin for MonkeyTester: owns the `role: hub`
("server") ESP32 boards on its host, flashes prebuilt firmware, drives them
over the MT control serial protocol, and runs the fake software server (:8092,
mDNS `tshub-fake`) while no hub board is attached. The server FIRMWARE is
product code in its own repo, not here. The sibling ESP32-SENSOR plugin
owns the sensor boards. See README.md.

## Setup (do this first)
Install the dependencies with the steps in README.md → **Install** before running or testing
anything; that section is the single source for them. In short:
- **Nix available** (`command -v nix`): nothing to install. `nix run .#tests` runs the tests,
  `nix run` starts the plugin on :8093, `nix develop` gives a shell with Python, pyserial, zeroconf
  and esptool.
- **No Nix:** Python 3.10+, then a `.venv` with `pip install pyserial esptool zeroconf`
  (README.md → Install → Without Nix).
- On Linux, opening real boards needs the `dialout` group; the tests don't (they use
  `tests/fake_board.py` and `tests/fake_esptool.py`).
- Don't start the plugin on this host to try a change while the live
  `monkeytester-esp32-server` service runs: it holds the boards' serial ports. The tests need no hardware.
- A new dependency goes into README.md → Install and `flake.nix` in the same PR. If a step in
  README.md → Install doesn't work as written, fix it in the same PR.

## Critical Rules
- **The plugin API is a contract.** `plugin_server.py` implements
  `PLUGIN_API.md` from the MonkeyTester repo. Don't add or change endpoints,
  job states or fields here without changing that document first (and bumping
  `contract_version` for breaking changes).
- **The device protocol is owned by the firmware.** Board commands and the rule
  language follow `docs/server-protocol.md` and `docs/mt-control.md` in the server firmware.
  For boards, `expect` relays rule lines without interpreting them; don't add
  parsing or validation of board rules in the plugin.
- **Sensor boards are never ours.** A node that answers `status` with `role: sensor`
  (or never answers MT control — that counts as a sensor) is probed, dropped and
  its console lock released so ESP32-SENSOR adopts it. Hub actions (`forget`)
  and provisioning stay split: `ble-advertise`/`broadcast-ssid` belong to the
  sensor plugin — don't move them back. The lock dir and role cache defaults
  (`/tmp/mt-esp32-locks`, `/tmp/mt-esp32-roles.json`) must match ESP32-SENSOR's
  exactly: they are the cross-process protocol.
- **The fake server (`fake_hub.py`) is the one protocol exception:** it
  implements server-protocol.md sections 1-4 and the server rule language itself.
  Change it only together with that spec, and keep it behaving like the hub
  firmware (tests must not change between the fake and a real hub).
- **The fake's MQTT live feed** (`fake_mqtt.py`, a stdlib MQTT 3.1.1 broker,
  no paho/mosquitto) follows server-protocol.md section 4a:
  - Topics are app-neutral and carry no server name (one server per network):
    `mt/system/time`, `mt/system/info`, `mt/device/<mac>`. The root and
    suffixes live only in `TOPIC_ROOT` / `TIME_TOPIC` / `INFO_TOPIC` /
    `DEVICE_TOPIC` in `fake_hub.py`; don't spell topics elsewhere.
  - `mqtt payload <topic> <body>` takes the **whole** topic (`mt/...`), on
    purpose for readable demo tests; `_relative_topic()` maps it back.
  - Port from `ESP32_FAKE_HUB_MQTT_PORT` (default 1883, `0` = any free port,
    `off` = no broker), advertised in mDNS TXT `mqtt=` and `/info.json` `mqtt`.
    Apps pick the server by that TXT record, so a server without it (today's
    board firmware) is skipped. A port already taken (e.g. `nix run .#broker`
    mosquitto on 1883) must not crash the plugin: report it in `mqtt_state`.
- **The fake never serves the host's time.** `mt/system/time` comes only from
  the mock clock (`MockClock`, default `MOCK_CLOCK_DEFAULT_MS` =
  2026-01-01T00:00:00Z) so screenshots are deterministic; a real board uses
  SNTP. Time is **off by default**: nothing is published on `mt/system/time`
  until a test sends `clock ...` (or `mqtt payload mt/system/time ...`), and
  `clear` / `factory-reset` turn it off again and clear the retained message.
  Never read `time.time()` for anything a client sees
  (`test_fake_server_never_reads_the_host_wall_clock` guards this). `clock`
  and `mqtt` are fake-only directives; a real board rejects them until its
  firmware implements the spec.
- **Two transports, one protocol.** A board is either on a CP2102N UART bridge
  (`uart-bridge`, `/dev/ttyUSB*`) or on its own USB-Serial-JTAG interface
  (`usb-serial-jtag`, `/dev/ttyACM*`): native means no baud rate, no DTR/RTS
  (pyserial raises), esptool resets it, and the USB serial number is the MAC.
  `board.py:port_kind` decides; ACTIONS.md documents it.
- **Must run on Linux and macOS** (the firmware builds are Linux-only; the plugin
  is both). Port globs are per-OS in `DEFAULT_GLOBS`. Python stdlib + pyserial +
  esptool, plus zeroconf for the fake server's mDNS (imported lazily; tests mock it).
- **No test logic.** The plugin doesn't know about apps or vision models; it only
  makes boards do things and reports whether they did.
- Keep ACTIONS.md in step with `_build_actions()`.
- **`GET /docs` renders README.md** through `docs_page.py`, a renderer copied
  verbatim into every MonkeyTester plugin: don't edit the copy here (report a
  renderer bug instead). `/health` reports `"docs": "/docs"` only while README.md
  is readable; keep README.md accurate, it is the page users read from /plugins.
- **Keep the user informed of user-relevant changes.** A change is user-relevant
  when it changes what a person running the plugin by hand does or sees: how to
  install, start, stop or restart it (systemd unit, LaunchAgent, `nix run`),
  ports (8093 here, fake server 8092, fake MQTT broker 1883, mDNS `tshub-fake`), environment variables, board discovery and serial-port
  handling, the curl/HTTP commands in README.md, test step syntax (`ESP32-SERVER:
  …`), or required packages/groups (`dialout`). For every such
  change:
  - update README.md (and ACTIONS.md for actions) **in the same PR**; the README
    commands must work as written;
  - add a **"For the user"** section to the PR description saying in plain
    words what changed for them and what, if anything, they must do;
  - call it out in the report to the user, not only in the PR.
  If a change is not user-relevant, say "For the user: no change" in the PR.
- Work in a git worktree on a feature branch and open a PR; never commit to master.

## Tests
`nix run .#tests` (or `python3 -m unittest discover -s tests` with pyserial
installed). They use `tests/fake_board.py` and `tests/fake_esptool.py`; the
fakes cover both transports (`FakeSerial` carries a port kind, a CDC-ACM one
raises on DTR/RTS like pyserial; `UsjNodes` moves the fake `/dev/ttyACM*` index
after every fake-esptool run). Test harnesses pin `lock_dir=""`/`role_cache=""`
by default so the shared /tmp files are never touched; the ownership tests use
a temp cache file with the real helpers. The fake-server tests bind 127.0.0.1
on random ports and never touch real mDNS; they pass `mqtt_port=0`
(`fake_mqtt_port=0` for the plugin) so they never take the real 1883, and
`time_ticks=False` where a test drives the mock clock itself. MQTT tests use the
minimal client in `tests/mqtt_client.py`. For a by-hand live check, read with a
timeout and send PINGREQ: the broker drops an idle client after 1.5x its
keep-alive, as MQTT requires (that is not a broker bug).

## Hosting and review workflow
This repo isn't tied to one code host: it can live on GitHub, Gitea/Forgejo, GitLab, Bitbucket or a
mirror. Find the host from the remote you were asked to work against (`git remote -v`, usually
`origin`) and use that host's tools; the docs never assume one.

| Remote host | Review is called | CLI |
|---|---|---|
| github.com or GitHub Enterprise | pull request | `gh pr create` |
| Gitea / Forgejo | pull request | `tea pr create` |
| GitLab | merge request | `glab mr create` |
| Bitbucket | pull request | web UI or REST API |

- `master` changes only through a reviewed PR/MR that a maintainer merges. Never push to `master`
  and never merge your own PR/MR.
- Work on a feature branch in its own git worktree, based on the remote's `master`.
- There is no hosted CI. Run `nix run .#tests` (or the `python3 -m unittest` line in Tests) before opening the PR/MR.
- In docs, name sibling repos (e.g. MonkeyTester-Plugin-AI) instead of linking a host URL, link
  files in this repo with relative paths, and stick to CommonMark plus GFM tables and code
  fences (no host-only syntax such as `> [!NOTE]` callouts or `#123` autolinks).
