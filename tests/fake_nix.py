#!/usr/bin/env python3
"""Stands in for `nix build` of the bundled firmware in tests (ESP32_NIX).

Checks the argv shape the plugin uses (`build --impure --out-link <dir>
path:<src>#firmware-<target>-<variant>`), records argv and the SERVER_* env as
one JSON line in FAKE_NIX_LOG, then writes a minimal ESP-IDF build dir at the
out-link (build/flasher_args.json + images) so the plugin can flash it.
FAKE_NIX_RC != 0 fails the "build" after printing FAKE_NIX_LINES lines of
noise (default 60), the way a failing ESP-IDF build ends in a long log.
"""

import json
import os
import re
import shutil
import sys

argv = sys.argv[1:]
assert "build" in argv, argv
assert "--impure" in argv, argv
assert "--out-link" in argv, argv
out_link = argv[argv.index("--out-link") + 1]
ref = argv[-1]
m = re.match(r"^path:(/.+)#firmware-(c3|esp32)-(release-test|release)$", ref)
assert m, ref
src, target, variant = m.groups()
assert os.path.isfile(os.path.join(src, "flake.nix")), src

env = {k: v for k, v in os.environ.items() if k.startswith("SERVER_")}
log = os.environ.get("FAKE_NIX_LOG")
if log:
    with open(log, "a") as f:
        f.write(json.dumps({"argv": argv, "env": env, "target": target,
                            "variant": variant}) + "\n")

rc = int(os.environ.get("FAKE_NIX_RC", "0"))
if rc:
    for i in range(int(os.environ.get("FAKE_NIX_LINES", "60"))):
        print(f"esp32-server> build line {i}")
    print("error: builder for '/nix/store/xxx-esp32-server.drv' failed with exit code 1")
    sys.exit(rc)

print(f"esp32-server> building firmware-{target}-{variant}")
if os.path.islink(out_link) or os.path.isfile(out_link):
    os.unlink(out_link)
elif os.path.isdir(out_link):
    shutil.rmtree(out_link)
build = os.path.join(out_link, "build")
for sub in ("bootloader", "partition_table"):
    os.makedirs(os.path.join(build, sub), exist_ok=True)
chip = "esp32c3" if target == "c3" else "esp32"
with open(os.path.join(build, "flasher_args.json"), "w") as f:
    json.dump({
        "write_flash_args": ["--flash_mode", "dio", "--flash_size", "4MB",
                             "--flash_freq", "80m"],
        "flash_files": {"0x0": "bootloader/bootloader.bin",
                        "0x8000": "partition_table/partition-table.bin",
                        "0x10000": "esp32_server.bin"},
        "extra_esptool_args": {"after": "hard_reset", "before": "default_reset",
                               "stub": True, "chip": chip},
    }, f)
for rel in ("bootloader/bootloader.bin", "partition_table/partition-table.bin",
            "esp32_server.bin"):
    with open(os.path.join(build, rel), "wb") as f:
        f.write(b"\xe9" + b"\0" * 31)
# What the flake would bake in (the fake board can boot with it).
with open(os.path.join(out_link, "fake-settings.json"), "w") as f:
    json.dump(env, f)
