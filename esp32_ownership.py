"""Cross-process board ownership shared with the ESP32-SENSOR plugin.

Two plugins split the ESP32 boards on one host by role: a per-node flock in
ESP32_LOCK_DIR says which plugin has a console open, and the JSON role cache
(ESP32_ROLE_CACHE) lets a plugin skip a node whose role belongs to the other
one without touching it. `usb_mac` reads a native USB-Serial-JTAG board's MAC
from its USB serial number. Split out of esp32_plugin.py, which re-exports
every name here.

Standard library only.
"""

from __future__ import annotations

import errno
import fcntl
import glob
import json
import os
import re
import tempfile

from fake_hub import MAC_RE

# Fixed /tmp paths on purpose: they are the cross-process protocol with the
# sibling plugin and must be identical in both repos. Files are opened without
# following symlinks (locks) or replaced atomically from a private temp file
# (role cache); see SECURITY.md for the shared-/tmp caveat.
LOCK_DIR_DEFAULT = "/tmp/mt-esp32-locks"  # nosec B108 - shared protocol path, see above
ROLE_CACHE_DEFAULT = "/tmp/mt-esp32-roles.json"  # nosec B108 - shared protocol path
_MAC_IN_NAME = re.compile(r"[0-9a-fA-F]{2}(?::[0-9a-fA-F]{2}){5}")


def _lock_name(port: str) -> str:
    """Lock file for a serial node, named after its real device path."""
    return re.sub(r"[^A-Za-z0-9_.+-]", "-", os.path.realpath(port))


def try_lock_port(lock_dir: str, port: str):
    """Try to take the shared lock for `port`.

    fd (locked by this process; the OS drops it if the process exits),
    None (the other plugin holds it, skip this node until the next rescan)
    or False (locking unavailable — e.g. a fake port: assume this host
    is the only plugin and keep the pre-split behaviour).
    """
    try:
        os.makedirs(lock_dir, mode=0o700, exist_ok=True)
        fd = os.open(os.path.join(lock_dir, _lock_name(port)),
                     os.O_RDWR | os.O_CREAT | getattr(os, "O_NOFOLLOW", 0), 0o600)
    except OSError:
        return False
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)  # exclusive, non-blocking
        return fd
    except OSError as e:
        os.close(fd)
        if e.errno in (errno.EWOULDBLOCK, errno.EAGAIN):
            return None  # the other plugin owns this console
        return False


def lock_cache_read(path: str) -> dict:
    try:
        with open(path) as f:
            data = json.load(f)
        return data if isinstance(data, dict) else {}
    except (OSError, json.JSONDecodeError):
        return {}


def lock_cache_write(path: str, key: str, value: str) -> None:
    try:
        data = lock_cache_read(path)
        data[key] = value
        # A private, uniquely named temp file (O_EXCL, never a pre-planted
        # symlink), then an atomic rename over the cache.
        fd, tmp = tempfile.mkstemp(prefix=os.path.basename(path) + ".",
                                   dir=os.path.dirname(path) or ".")
        try:
            with os.fdopen(fd, "w") as f:
                json.dump(data, f, indent=1)
            os.replace(tmp, path)
        except BaseException:
            try:
                os.unlink(tmp)
            except OSError:
                pass
            raise
    except OSError:
        pass


def usb_mac(port: str) -> str | None:
    """The MAC a serial node's USB metadata reports, if it reports one.

    An ESP32's native USB-Serial-JTAG interface puts the board's MAC in its USB
    serial number (uppercase colon form, e.g. `AC:27:6E:FA:BB:5C`), and udev puts
    that serial number in the `/dev/serial/by-id/usb-…` name of the node — so the
    board is identified at discovery, before it answers MT control. Other
    interfaces (the CP2102N bridge: its own serial, `68a5…`) don't, and those
    boards keep being identified by the firmware's `status` as before."""
    real = os.path.realpath(port)
    names = [os.path.basename(port), os.path.basename(real)]
    if not names[1].startswith("usb-"):  # a plain node: look for its by-id link
        for link in glob.glob("/dev/serial/by-id/*"):
            if os.path.realpath(link) == real:
                names.append(os.path.basename(link))
                break
    for name in names:
        m = _MAC_IN_NAME.search(name)
        if m and MAC_RE.match(m.group(0).lower()):
            return m.group(0).lower()
    return None
