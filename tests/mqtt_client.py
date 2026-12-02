"""A minimal MQTT 3.1.1 subscriber for the tests (standard library only).

It speaks the wire protocol independently of fake_mqtt.py's encoder, so the
tests check the broker against the spec rather than against itself.
"""

import socket
import struct
import time


def _len(n):
    out = bytearray()
    while True:
        b, n = n % 128, n // 128
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def _s(x):
    b = x.encode() if isinstance(x, str) else x
    return struct.pack("!H", len(b)) + b


class MqttClient:
    def __init__(self, port, client_id="test", keepalive=30, host="127.0.0.1"):
        self.sock = socket.create_connection((host, port), timeout=3)
        body = _s("MQTT") + bytes([4, 0x02]) + struct.pack("!H", keepalive) + _s(client_id)
        self.sock.sendall(bytes([0x10]) + _len(len(body)) + body)
        ptype, _, b = self.read()
        assert ptype == 2, f"expected CONNACK, got {ptype}"
        self.connack_rc = b[1]
        self._pid = 0

    def read(self, timeout=3.0):
        self.sock.settimeout(timeout)
        head = self._exact(1)[0]
        mult, n = 1, 0
        while True:
            b = self._exact(1)[0]
            n += (b & 0x7F) * mult
            mult *= 128
            if not b & 0x80:
                break
        return head >> 4, head & 0x0F, self._exact(n) if n else b""

    def _exact(self, n):
        buf = b""
        while len(buf) < n:
            c = self.sock.recv(n - len(buf))
            if not c:
                raise ConnectionError("closed")
            buf += c
        return buf

    def subscribe(self, *filters):
        self._pid += 1
        body = struct.pack("!H", self._pid) + b"".join(_s(f) + b"\x00" for f in filters)
        self.sock.sendall(bytes([0x82]) + _len(len(body)) + body)
        ptype, _, b = self.read()
        assert ptype == 9, f"expected SUBACK, got {ptype}"
        return list(b[2:])

    def publish(self, topic, payload, qos=0):
        body = _s(topic) + (struct.pack("!H", 7) if qos else b"") + payload
        self.sock.sendall(bytes([0x30 | (qos << 1)]) + _len(len(body)) + body)

    def ping(self):
        self.sock.sendall(b"\xc0\x00")

    def message(self, timeout=3.0):
        """-> (topic, payload, retain) of the next PUBLISH (other packets skipped)."""
        end = time.time() + timeout
        while True:
            ptype, flags, b = self.read(max(0.05, end - time.time()))
            if ptype == 3:
                n = struct.unpack_from("!H", b)[0]
                return b[2:2 + n].decode(), b[2 + n:], bool(flags & 1)

    def messages(self, quiet=0.3):
        """Every PUBLISH until `quiet` seconds pass without one: {topic: payload}
        in arrival order as a list of (topic, payload, retain)."""
        out = []
        while True:
            try:
                out.append(self.message(quiet))
            except (socket.timeout, TimeoutError):
                return out

    def closed(self, timeout=2.0):
        """True once the broker has closed the connection."""
        end = time.time() + timeout
        while time.time() < end:
            try:
                self.read(max(0.05, end - time.time()))
            except (socket.timeout, TimeoutError):
                continue
            except (ConnectionError, OSError):
                return True
        return False

    def close(self):
        try:
            self.sock.sendall(b"\xe0\x00")
        except OSError:
            pass
        self.sock.close()
