# MonkeyTester-Plugin-Server — Agent Guide

## Purpose
The `ESP32-SERVER` device plugin for MonkeyTester: owns the `role: hub`
("server") ESP32 boards on its host, builds and flashes their firmware, drives
them over the MT control serial protocol, and runs the fake software server
(HTTP :8092, MQTT broker :1883, mDNS `tshub-fake`) while no hub board is attached. The server FIRMWARE lives in this repo too, in
`firmware/` (ESP-IDF, C, its own Nix subflake, docs and host tests; see
`firmware/README.md`). The sibling ESP32-SENSOR plugin owns the sensor boards.
See README.md.

## Setup (do this first)
Install the dependencies with the steps in README.md → **Install** before running or testing
anything; that section is the single source for them. In short:
- **Nix available** (`command -v nix`): nothing to install. `nix run .#tests` runs the tests,
  `nix run` starts the plugin on :8093, `nix develop` gives a shell with Python, pyserial, zeroconf
  and esptool.
- **No Nix:** Python 3.10+, then a `.venv` with `pip install pyserial esptool zeroconf`
  (README.md → Install → Without Nix).
- On Linux, opening real boards needs the `dialout` group; the tests don't (they use
  `tests/fake_board.py`, `tests/fake_esptool.py` and `tests/fake_nix.py`).
- Firmware work needs Nix (Linux): `bash firmware/test/host/run.sh` for the pure-C
  host tests, `nix build ./firmware#<variant>` for the images. The plugin itself
  needs the host's `nix` only at run time, for `flash` without `firmware_dir`.
- Don't start the plugin on this host to try a change while the live
  `monkeytester-esp32-server` service runs: it holds the boards' serial ports. The tests need no hardware.
- A new dependency goes into README.md → Install and `flake.nix` in the same PR. If a step in
  README.md → Install doesn't work as written, fix it in the same PR.

## Critical Rules
- **The plugin API is a contract.** `plugin_server.py` (with `plugin_jobs.py` for
  jobs/events and `plugin_actions.py` for the action schema) implements
  `PLUGIN_API.md` from the MonkeyTester repo. Don't add or change endpoints,
  job states or fields here without changing that document first (and bumping
  `contract_version` for breaking changes).
- **The device protocol is owned by the firmware.** Board commands, the rule
  language and the run-time config follow `firmware/docs/server-protocol.md` and
  `firmware/docs/mt-control.md`. Change the doc first, then the firmware, then the
  plugin and `tests/fake_board.py` (the fake firmware must stay in step with the
  real one; bump the MT `proto` for new or removed commands). For boards, `expect` relays
  rule lines without interpreting them; don't add parsing or validation of board
  rules in the plugin. The one exception is the network settings: the plugin
  checks them with `device_config.py`, which must match `firmware/main/mt_config.c`.
- **Firmware changes:** keep pure logic (parsers, validators, JSON) in ESP-IDF-free
  C files with host tests in `firmware/test/host` (`run.sh`). Build EVERY variant
  and judge each by nix's exit status, not a grep:
  `for v in firmware-c3-release-test firmware-c3-release firmware-esp32-release-test firmware-esp32-release; do if out=$(nix build ./firmware#$v --no-link --print-out-paths 2>&1); then echo ok $v; else echo FAIL $v; echo "$out"|tail -20; fi; done`.
  Release builds (no `CONFIG_MT_CONTROL`) must not contain test commands, and
  must build without warnings (`nix log <out> | tr '\r' '\n' | grep warning:`).
  nix only sees git-tracked files: `git add` new files before building. The
  subflake's source root is `firmware/` itself (`cleanSource ./.`).
- **Network settings are build-time only; Build & Flash is the only save**
  (docs/firmware-config.md). The firmware has no run-time override (no `config
  set`/`reset`, no NVS `mtcfg`; `config get` is read-only, MT proto 4), the plugin
  has no `config`/`reboot` actions and `/config` is GET-only (POST -> 405). A
  passed `flash` of the bundled build stores its six values as the plugin's
  stored values; a `firmware_dir` flash never touches them. Don't add a run-time
  config path back without a new spec.
- **The Wi-Fi password is write-only.** Never return it over HTTP or serial, in a
  job's `params` (actions list it in `Action.secret`, shown as `***`), in job logs
  (`Board.request(..., log_as=...)`) or in test output. `build_defaults.json` in
  the state dir (the stored values of the last passed bundled flash) is the only
  place the plugin keeps it (mode 0600).
- **Sensor boards are never ours.** A node that answers `status` with `role: sensor`
  (or never answers MT control — that counts as a sensor) is probed, dropped and
  its console lock released so ESP32-SENSOR adopts it. Hub actions (`forget`)
  and provisioning stay split: `ble-advertise`/`broadcast-ssid` belong to the
  sensor plugin — don't move them back. The lock dir and role cache defaults
  (`/tmp/mt-esp32-locks`, `/tmp/mt-esp32-roles.json`) must match ESP32-SENSOR's
  exactly: they are the cross-process protocol.
- **The fake server (`fake_hub.py`, `fake_hub_rules.py`, `fake_hub_http.py`,
  `fake_mqtt.py`) is the one protocol exception:** it
  implements server-protocol.md sections 1-4 and 4a (MQTT) and the server rule
  language (including the `mqtt` directives) itself, plus the fake-only `clock`
  directive.
  Change it only together with that spec, and keep it behaving like the hub
  firmware (tests must not change between the fake and a real hub).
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
- **Hardware checks** need the live `monkeytester-esp32-server` service stopped
  (it holds the ports) and no MonkeyTester run active; run the worktree plugin on
  a scratch port (`PLUGIN_PORT=18093 ESP32_FAKE_HUB=off ESP32_STATE_DIR=<scratch>`),
  leave the hub board on a `release-test` build at its usual address with
  working Wi-Fi, delete the scratch state dir (it holds the password) and start
  the service again (`curl :8093/health`).
- Keep ACTIONS.md in step with `_build_actions()` (`esp32_actions.py`).
- **Module split, re-exports kept.** `esp32_plugin.py` re-exports the names of
  `esp32_actions.py`, `esp32_flash.py` and `esp32_ownership.py`; `plugin_server.py`
  those of `plugin_jobs.py` and `plugin_actions.py`; `fake_hub.py` those of
  `fake_hub_rules.py` and `fake_hub_http.py`. Tests patch some names on the
  re-exporting module (`esp32_plugin.usb_mac`, `esp32_plugin.Board`,
  `esp32_plugin.USJ_REAPPEAR_S`, `plugin_server.MAX_UPLOAD_ENTRIES`/`MAX_UNZIPPED_BYTES`):
  keep the code that uses them in that module, or move the patch with it.
- **`GET /docs` renders README.md** through `docs_page.py`, a renderer copied
  verbatim into every MonkeyTester plugin: don't edit the copy here (report a
  renderer bug instead). `/health` reports `"docs": "/docs"` only while README.md
  is readable; keep README.md accurate, it is the page users read from /plugins.
- **Keep the user informed of user-relevant changes.** A change is user-relevant
  when it changes what a person running the plugin by hand does or sees: how to
  install, start, stop or restart it (systemd unit, LaunchAgent, `nix run`),
  ports (8093 here, fake server 8092 + MQTT 1883, mDNS `tshub-fake`), environment variables, board discovery and serial-port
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
installed), and `bash firmware/test/host/run.sh` for the firmware's host tests.
They use `tests/fake_board.py` (fake firmware: MT control proto 4 on the hub,
read-only `config get` of its build values), `tests/fake_esptool.py` and
`tests/fake_nix.py` (`ESP32_NIX`: stands in for `nix build` of the bundled
firmware); harnesses pass a temp `state_dir`, so `~/.local/state` is never
touched. The fakes cover both transports (`FakeSerial` carries a port kind, a CDC-ACM one
raises on DTR/RTS like pyserial; `UsjNodes` moves the fake `/dev/ttyACM*` index
after every fake-esptool run). Test harnesses pin `lock_dir=""`/`role_cache=""`
by default so the shared /tmp files are never touched; the ownership tests use
a temp cache file with the real helpers. The fake-server tests bind 127.0.0.1
on random ports and never touch real mDNS.

## Keeping documentation up to date

Documentation is part of every change, not a follow-up.

- Any change to behavior, endpoints, request/response shapes, config keys, environment variables, ports, CLI flags, step syntax, setup or test commands must update the affected docs (README.md, ACTIONS.md, SECURITY.md, docs/firmware-config.md, firmware/README.md, firmware/docs/) in the same PR. A PR that changes such behavior without updating the docs is incomplete.
- Before opening a PR, re-read the docs that cover the code you touched and fix anything that is now stale, including examples and tables.
- Update this AGENTS.md yourself whenever the setup, test commands, workflow or project facts it states change. Do it as part of the change; never ask the user whether to update it.
- In the PR description, list the doc files you updated, or say why no doc change was needed.
- If the change affects anything the MonkeyTester website documentation describes (setup, ports, step syntax, plugins, security), add a "Website docs" line to the PR description naming what must change there; otherwise write "Website docs: no change".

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
