"""A small MQTT 3.1.1 broker for the fake server (server-protocol.md 4a).

The real server board runs a broker (espressif/mosquitto) and is the only
publisher on it; the app connects and subscribes. This module is the fake
server's equivalent: an in-process broker whose only publisher is the fake hub
(`Broker.publish`). Standard library only.

What it does: CONNECT/CONNACK, SUBSCRIBE/SUBACK (`+` and `#` wildcards, every
grant QoS 0), UNSUBSCRIBE/UNSUBACK, PINGREQ/PINGRESP, DISCONNECT, retained
messages (an empty retained publish clears the topic), keep-alive enforcement.
What it does not: QoS 1/2 delivery to subscribers (everything goes out QoS 0),
persistent sessions, will messages, MQTT 5, authentication (the firmware has
none either). Anything a client publishes is acknowledged as the protocol
requires and dropped: clients are read-only, like on the board.

Security: it listens on the LAN, like the fake hub's HTTP port, because the
phone running the app connects over Wi-Fi. It keeps only the retained table in
memory; packets are capped (MAX_PACKET_BYTES), clients are capped
(max_clients), every connection has a timeout until CONNECT and keep-alive
after it, and a slow client can't block the publisher (bounded per-client send
queue; a client that falls behind is dropped). See SECURITY.md.
"""

from __future__ import annotations

import queue
import socket
import struct
import threading

MAX_PACKET_BYTES = 4096      # any packet a client sends
CONNECT_TIMEOUT_S = 10       # time to send CONNECT after the TCP connect
SEND_QUEUE = 256             # messages queued per client before it is dropped
DEFAULT_MAX_CLIENTS = 4      # CONFIG_SERVER_MQTT_MAX_CLIENTS on the board

# packet types
CONNECT, CONNACK, PUBLISH, PUBACK, PUBREC, PUBREL, PUBCOMP = 1, 2, 3, 4, 5, 6, 7
SUBSCRIBE, SUBACK, UNSUBSCRIBE, UNSUBACK, PINGREQ, PINGRESP, DISCONNECT = 8, 9, 10, 11, 12, 13, 14

# CONNACK return codes
ACCEPTED, BAD_PROTOCOL, ID_REJECTED, SERVER_UNAVAILABLE = 0, 1, 2, 3


class ProtocolError(Exception):
    pass


def encode_length(n: int) -> bytes:
    out = bytearray()
    while True:
        b, n = n % 128, n // 128
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def encode_str(s: str | bytes) -> bytes:
    b = s.encode() if isinstance(s, str) else s
    return struct.pack("!H", len(b)) + b


def packet(ptype: int, flags: int, body: bytes) -> bytes:
    return bytes([(ptype << 4) | flags]) + encode_length(len(body)) + body


def publish_packet(topic: str, payload: bytes, retain: bool) -> bytes:
    return packet(PUBLISH, 1 if retain else 0, encode_str(topic) + payload)


def topic_matches(flt: str, topic: str) -> bool:
    """MQTT 3.1.1 topic filter matching (`+` one level, `#` the rest)."""
    f, t = flt.split("/"), topic.split("/")
    for i, part in enumerate(f):
        if part == "#":
            return True
        if i >= len(t):
            return False
        if part != "+" and part != t[i]:
            return False
    return len(f) == len(t)


def valid_filter(flt: str) -> bool:
    if not flt or "\0" in flt:
        return False
    parts = flt.split("/")
    for i, p in enumerate(parts):
        if "#" in p and (p != "#" or i != len(parts) - 1):
            return False
        if "+" in p and p != "+":
            return False
    return True


def read_packet(sock: socket.socket) -> tuple[int, int, bytes]:
    """-> (type, flags, body). Raises ConnectionError on EOF, ProtocolError on junk."""
    head = _read_exact(sock, 1)[0]
    mult, length = 1, 0
    for _ in range(4):
        b = _read_exact(sock, 1)[0]
        length += (b & 0x7F) * mult
        if not b & 0x80:
            break
        mult *= 128
    else:
        raise ProtocolError("bad remaining length")
    if length > MAX_PACKET_BYTES:
        raise ProtocolError(f"packet too large ({length} > {MAX_PACKET_BYTES})")
    return head >> 4, head & 0x0F, _read_exact(sock, length) if length else b""


def _read_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("closed")
        buf += chunk
    return bytes(buf)


def _take_str(body: bytes, i: int) -> tuple[str, int]:
    if i + 2 > len(body):
        raise ProtocolError("truncated string")
    n = struct.unpack_from("!H", body, i)[0]
    if i + 2 + n > len(body):
        raise ProtocolError("truncated string")
    try:
        return body[i + 2:i + 2 + n].decode("utf-8"), i + 2 + n
    except UnicodeDecodeError:
        raise ProtocolError("string is not UTF-8") from None


class _Client:
    def __init__(self, broker: "Broker", sock: socket.socket, addr):
        self.broker = broker
        self.sock = sock
        self.addr = addr
        self.client_id = ""
        self.filters: set[str] = set()
        self.out: queue.Queue = queue.Queue(SEND_QUEUE)
        self.closed = threading.Event()

    def send(self, data: bytes) -> None:
        if self.closed.is_set():
            return
        try:
            self.out.put_nowait(data)
        except queue.Full:
            self.broker.log(f"fake mqtt: {self.addr[0]} is not reading, dropping it")
            self.close()

    def close(self) -> None:
        if self.closed.is_set():
            return
        self.closed.set()
        try:
            self.out.put_nowait(None)
        except queue.Full:
            pass
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass

    def writer(self) -> None:
        while not self.closed.is_set():
            data = self.out.get()
            if data is None:
                return
            try:
                self.sock.sendall(data)
            except OSError:
                self.close()
                return

    def run(self) -> None:
        self._writer = threading.Thread(target=self.writer, daemon=True, name="fake-mqtt-tx")
        self._writer.start()
        try:
            self.sock.settimeout(CONNECT_TIMEOUT_S)
            ptype, _, body = read_packet(self.sock)
            if ptype != CONNECT:
                raise ProtocolError("first packet is not CONNECT")
            keepalive = self._connect(body)
            if keepalive is None:
                return
            # 1.5 x keep-alive (MQTT 3.1.1 3.1.2.10); 0 = no keep-alive
            self.sock.settimeout(keepalive * 1.5 if keepalive else None)
            while not self.closed.is_set():
                ptype, flags, body = read_packet(self.sock)
                if ptype == DISCONNECT:
                    return
                self._handle(ptype, flags, body)
        except (ConnectionError, OSError, ProtocolError) as e:
            if isinstance(e, ProtocolError):
                self.broker.log(f"fake mqtt: {self.addr[0]}: {e}")
        finally:
            self.broker._remove(self)
            # the writer sends what is queued (e.g. a refusing CONNACK), stops
            # at the sentinel, then the socket is closed
            try:
                self.out.put_nowait(None)
            except queue.Full:
                pass
            self._writer.join(1.0)
            self.close()

    def _connect(self, body: bytes) -> int | None:
        name, i = _take_str(body, 0)
        if i + 4 > len(body):
            raise ProtocolError("truncated CONNECT")
        level, cflags = body[i], body[i + 1]
        keepalive = struct.unpack_from("!H", body, i + 2)[0]
        i += 4
        if name != "MQTT" or level != 4:
            self.send(packet(CONNACK, 0, bytes([0, BAD_PROTOCOL])))
            return None
        self.client_id, i = _take_str(body, i)
        if not self.broker._admit(self):
            self.send(packet(CONNACK, 0, bytes([0, SERVER_UNAVAILABLE])))
            return None
        self.send(packet(CONNACK, 0, bytes([0, ACCEPTED])))
        return keepalive

    def _handle(self, ptype: int, flags: int, body: bytes) -> None:
        if ptype == PINGREQ:
            self.send(packet(PINGRESP, 0, b""))
        elif ptype == SUBSCRIBE:
            if len(body) < 2:
                raise ProtocolError("truncated SUBSCRIBE")
            pid, i, grants, filters = body[:2], 2, bytearray(), []
            while i < len(body):
                flt, i = _take_str(body, i)
                i += 1  # requested QoS: everything is QoS 0 here
                if valid_filter(flt):
                    grants.append(0)
                    filters.append(flt)
                else:
                    grants.append(0x80)
            if not grants:
                raise ProtocolError("SUBSCRIBE without topics")
            self.send(packet(SUBACK, 0, pid + bytes(grants)))
            self.broker._subscribe(self, filters)
        elif ptype == UNSUBSCRIBE:
            if len(body) < 2:
                raise ProtocolError("truncated UNSUBSCRIBE")
            pid, i, filters = body[:2], 2, []
            while i < len(body):
                flt, i = _take_str(body, i)
                filters.append(flt)
            self.broker._unsubscribe(self, filters)
            self.send(packet(UNSUBACK, 0, pid))
        elif ptype == PUBLISH:
            # read-only API: acknowledge as required, then drop
            qos = (flags >> 1) & 3
            _, i = _take_str(body, 0)
            if qos and i + 2 <= len(body):
                pid = body[i:i + 2]
                self.send(packet(PUBACK if qos == 1 else PUBREC, 0, pid))
        elif ptype == PUBREL:
            self.send(packet(PUBCOMP, 0, body[:2]))
        elif ptype in (PUBACK, PUBREC, PUBCOMP):
            pass  # we never send QoS > 0
        else:
            raise ProtocolError(f"unexpected packet type {ptype}")


class Broker:
    """The fake server's broker. `publish()` is the only way in for messages."""

    def __init__(self, port: int = 1883, bind: str = "0.0.0.0",  # nosec B104 - LAN by design
                 max_clients: int = DEFAULT_MAX_CLIENTS, log=None):
        self.port = port
        self.bind = bind
        self.max_clients = max_clients
        self.log = log or (lambda msg: None)
        self._lock = threading.RLock()
        self._clients: list[_Client] = []
        self._retained: dict[str, bytes] = {}
        self._sock: socket.socket | None = None
        self.accepting = True    # `mqtt on|off`
        self.active = False

    # ── lifecycle ──────────────────────────────────────────────

    def start(self) -> None:
        with self._lock:
            if self.active:
                return
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                s.bind((self.bind, self.port))
                s.listen(16)
            except OSError:
                s.close()
                raise
            self._sock = s
            self.port = s.getsockname()[1]
            self.active = True
            threading.Thread(target=self._accept_loop, args=(s,), daemon=True,
                             name="fake-mqtt-accept").start()

    def stop(self) -> None:
        with self._lock:
            if not self.active:
                return
            self.active = False
            s, self._sock = self._sock, None
            clients, self._clients = self._clients, []
        if s is not None:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            s.close()
        for c in clients:
            c.close()

    def _accept_loop(self, s: socket.socket) -> None:
        while True:
            try:
                conn, addr = s.accept()
            except OSError:
                return
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            c = _Client(self, conn, addr)
            threading.Thread(target=c.run, daemon=True, name="fake-mqtt-rx").start()

    # ── control (the `mqtt` directives) ────────────────────────

    def set_accepting(self, on: bool) -> None:
        """`mqtt off`: drop every client (no DISCONNECT: they see the server
        vanish) and refuse new ones until `mqtt on`."""
        with self._lock:
            self.accepting = on
            dropped = [] if on else list(self._clients)
            if not on:
                self._clients = []
        for c in dropped:
            c.close()

    def client_count(self) -> int:
        with self._lock:
            return len(self._clients)

    def clients(self) -> list:
        with self._lock:
            return [{"id": c.client_id, "addr": c.addr[0], "filters": sorted(c.filters)}
                    for c in self._clients]

    # ── messages ───────────────────────────────────────────────

    def publish(self, topic: str, payload: bytes, retain: bool = True) -> None:
        """Deliver to every matching subscriber (QoS 0). Retained: stored for
        future subscribers; an empty retained payload clears the topic (and is
        still delivered to current subscribers, as mosquitto does)."""
        with self._lock:
            if retain:
                if payload:
                    self._retained[topic] = payload
                else:
                    self._retained.pop(topic, None)
            targets = [c for c in self._clients
                       if any(topic_matches(f, topic) for f in c.filters)]
        data = publish_packet(topic, payload, retain=False)
        for c in targets:
            c.send(data)

    def retained(self) -> dict:
        with self._lock:
            return dict(self._retained)

    def clear_retained(self) -> None:
        with self._lock:
            self._retained.clear()

    # ── client bookkeeping ─────────────────────────────────────

    def _admit(self, c: _Client) -> bool:
        with self._lock:
            if not self.active or not self.accepting:
                return False
            if len(self._clients) >= self.max_clients:
                self.log(f"fake mqtt: refusing {c.addr[0]}: {self.max_clients} clients connected")
                return False
            self._clients.append(c)
        self.log(f"fake mqtt: client {c.client_id or '?'} connected from {c.addr[0]}")
        return True

    def _remove(self, c: _Client) -> None:
        with self._lock:
            if c in self._clients:
                self._clients.remove(c)
                self.log(f"fake mqtt: client {c.client_id or '?'} left")

    def _unsubscribe(self, c: _Client, filters: list) -> None:
        # Under the lock: publish() iterates c.filters in another thread, and
        # a set changing size mid-iteration raises there (RuntimeError).
        with self._lock:
            c.filters.difference_update(filters)

    def _subscribe(self, c: _Client, filters: list) -> None:
        with self._lock:
            c.filters.update(filters)
            msgs = [(t, p) for t, p in sorted(self._retained.items())
                    if any(topic_matches(f, t) for f in filters)]
        for t, p in msgs:
            c.send(publish_packet(t, p, retain=True))
