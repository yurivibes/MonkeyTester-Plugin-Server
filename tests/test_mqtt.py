"""The fake server's MQTT feed (server-protocol.md 4a) and the `mqtt …`
directives (mt-control.md, "MQTT"), through a real TCP MQTT client.

Run: python3 -m unittest discover -s tests
"""

import json
import os
import socket
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, HERE)

import fake_mqtt  # noqa: E402
from fake_hub import FAKE_HUB_MAC, FakeHub  # noqa: E402
from mqtt_client import MqttClient  # noqa: E402
from test_hub import Clock, HubClient, start_hub  # noqa: E402
from test_plugin import FakeAdvertiser  # noqa: E402

A = "7c:df:a1:a4:8f:44"
B = "7c:df:a1:a4:8f:45"
ROOT = "ts/tshub-fake/"


class MqttTestCase(unittest.TestCase):
    def setUp(self):
        self.hub = start_hub(self)
        self.clock = Clock(self.hub)
        self.http = HubClient(self.hub)
        self.port = self.hub.status()["mqtt_port"]

    def client(self, *filters, cid="app"):
        c = MqttClient(self.port, client_id=cid)
        self.addCleanup(c.close)
        if filters:
            self.assertEqual(c.subscribe(*filters), [0] * len(filters))
        return c

    def wait_clients(self, n, timeout=2.0):
        end = time.time() + timeout
        while self.hub.status()["mqtt_clients"] != n and time.time() < end:
            time.sleep(0.01)
        self.assertEqual(self.hub.status()["mqtt_clients"], n)


class FeedTests(MqttTestCase):
    def test_info_is_retained_and_matches_http(self):
        c = self.client(ROOT + "info")
        topic, payload, retain = c.message()
        self.assertEqual(topic, ROOT + "info")
        self.assertTrue(retain)
        self.assertEqual(json.loads(payload), self.http.get("/info.json")[1])
        self.assertEqual(json.loads(payload)["mqtt"], self.port)

    def test_report_publishes_the_device_entry_live(self):
        c = self.client(ROOT + "devices/+")
        self.assertEqual(c.messages(), [])  # nothing retained yet
        self.http.post_report(mac=A, temp=21.5)
        topic, payload, retain = c.message()
        self.assertEqual(topic, ROOT + "devices/" + A)
        self.assertFalse(retain)  # live delivery, not a retained replay
        self.assertEqual(json.loads(payload), self.http.get("/devices/" + A)[1])
        self.http.post_report(mac=A, temp=22.0)
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 22.0)

    def test_new_subscriber_gets_full_state_retained(self):
        self.http.post_report(mac=A, temp=21.5)
        self.http.post_report(mac=B, temp=18.0)
        c = self.client(ROOT + "#")
        got = {t: (json.loads(p), r) for t, p, r in c.messages()}
        self.assertEqual(set(got), {ROOT + "info", ROOT + "time",
                                    ROOT + "devices/" + A, ROOT + "devices/" + B})
        self.assertTrue(all(r for _, r in got.values()))
        self.assertEqual(got[ROOT + "devices/" + B][0]["temperature_c"], 18.0)
        self.assertEqual(got[ROOT + "info"][0]["sensors"], 2)

    def test_info_republished_when_sensor_count_changes(self):
        c = self.client(ROOT + "info")
        self.assertEqual(json.loads(c.message()[1])["sensors"], 0)
        self.http.post_report(mac=A)
        self.assertEqual(json.loads(c.message()[1])["sensors"], 1)
        self.http.post_report(mac=A)  # same count: no new info message
        self.assertEqual(c.messages(), [])

    def test_forget_clears_the_retained_topic(self):
        self.http.post_report(mac=A)
        c = self.client(ROOT + "devices/+")
        c.messages()
        self.assertEqual(self.http.call("DELETE", "/devices/" + A)[0], 200)
        self.assertEqual(c.message()[:2], (ROOT + "devices/" + A, b""))
        c2 = self.client(ROOT + "devices/+", cid="late")
        self.assertEqual(c2.messages(), [])

    def test_factory_reset_clears_every_device(self):
        self.http.post_report(mac=A)
        self.http.post_report(mac=B)
        self.hub.factory_reset()
        c = self.client(ROOT + "#")
        msgs = c.messages()
        got = {t: json.loads(pl) for t, pl, _ in msgs}
        self.assertEqual(set(got), {ROOT + "info", ROOT + "time"})
        self.assertEqual(got[ROOT + "info"]["sensors"], 0)

    def test_offline_flip_is_published(self):
        self.http.post_report(mac=A, interval_s=3)
        c = self.client(ROOT + "devices/+")
        self.assertTrue(json.loads(c.message()[1])["online"])
        self.clock.advance(14)
        self.hub.tick()
        self.assertEqual(c.messages(), [])  # still online (15 s window)
        self.clock.advance(2)
        self.hub.tick()
        entry = json.loads(c.message()[1])
        self.assertFalse(entry["online"])
        self.hub.tick()
        self.assertEqual(c.messages(), [])  # only once

    def test_client_publishes_are_dropped(self):
        self.http.post_report(mac=A, temp=21.5)
        c = self.client(ROOT + "#")
        c.messages()
        c.publish(ROOT + "devices/" + A, b'{"temperature_c":99}', qos=1)
        ptype, _, body = c.read()
        self.assertEqual((ptype, body), (fake_mqtt.PUBACK, b"\x00\x07"))
        self.assertEqual(c.messages(), [])
        self.assertEqual(json.loads(self.hub.broker.retained()[ROOT + "devices/" + A])
                         ["temperature_c"], 21.5)

    def test_ping_and_max_clients(self):
        clients = [self.client(cid=f"c{i}") for i in range(4)]
        clients[0].ping()
        self.assertEqual(clients[0].read()[0], fake_mqtt.PINGRESP)
        self.wait_clients(4)
        extra = MqttClient(self.port, client_id="c5")
        self.addCleanup(extra.close)
        self.assertEqual(extra.connack_rc, fake_mqtt.SERVER_UNAVAILABLE)
        self.assertTrue(extra.closed())

    def test_status_counts_clients(self):
        self.assertEqual(self.hub.status()["mqtt_clients"], 0)
        c = self.client()
        self.wait_clients(1)
        c.close()
        self.wait_clients(0)


class TimeTests(MqttTestCase):
    def test_time_is_retained_and_follows_the_clock(self):
        self.hub.publish_time()
        c = self.client(ROOT + "time")
        topic, payload, retain = c.message()
        self.assertEqual((topic, retain), (ROOT + "time", True))
        self.assertEqual(json.loads(payload), {"ts_ms": 1_793_919_600_000, "time_synced": True})
        self.clock.advance(1)
        self.hub.publish_time()
        self.assertEqual(json.loads(c.message()[1])["ts_ms"], 1_793_919_601_000)

    def test_override_freezes_or_unsyncs_the_clock(self):
        c = self.client(ROOT + "time")
        c.messages()
        self.hub.add_rule('mqtt payload ts/tshub-fake/time {"ts_ms":0,"time_synced":false}')
        self.assertEqual(json.loads(c.message()[1]), {"ts_ms": 0, "time_synced": False})
        self.clock.advance(5)
        self.hub.publish_time()  # each tick sends the override again
        self.assertEqual(json.loads(c.message()[1]), {"ts_ms": 0, "time_synced": False})
        self.hub.add_rule('mqtt payload ts/tshub-fake/time {"ts_ms":{ts_ms},"time_synced":true,"x":1}')
        self.assertEqual(json.loads(c.message()[1])["ts_ms"], 1_793_919_605_000)
        self.hub.add_rule("mqtt payload ts/tshub-fake/time normal")
        self.assertEqual(json.loads(c.message()[1]), {"ts_ms": 1_793_919_605_000,
                                                      "time_synced": True})

    def test_publish_off_stops_the_ticks(self):
        c = self.client(ROOT + "time")
        c.messages()
        self.hub.add_rule("mqtt publish off")
        self.hub.publish_time()
        self.assertEqual(c.messages(), [])
        self.hub.add_rule("mqtt publish on")
        self.assertEqual(c.message()[0], ROOT + "time")


class MockClockTests(unittest.TestCase):
    """The fake server never serves the host's real time (user rule): a mock
    clock, frozen at 2026-01-01T00:00:00Z until a test sets it."""

    DEFAULT = 1_767_225_600_000

    def setUp(self):
        self.mono = [500.0]
        self.hub = FakeHub(port=0, bind="127.0.0.1", address="127.0.0.1",
                           advertiser_factory=FakeAdvertiser, mqtt_port=0, time_ticks=False)
        self.hub.now_mono = lambda: self.mono[0]
        self.hub.clock.set(self.DEFAULT, "frozen")  # re-anchor on the test's mono
        self.hub.start()
        self.addCleanup(self.hub.stop)
        self.http = HubClient(self.hub)
        self.c = MqttClient(self.hub.status()["mqtt_port"])
        self.addCleanup(self.c.close)
        self.c.subscribe(ROOT + "time")

    def ts(self):
        return json.loads(self.c.message()[1])["ts_ms"]

    def test_default_is_fixed_and_frozen(self):
        self.assertEqual(self.ts(), self.DEFAULT)
        self.mono[0] += 3600
        self.hub.publish_time()
        self.assertEqual(self.ts(), self.DEFAULT)
        self.http.post_report(mac=A)
        self.assertEqual(self.http.get("/devices/" + A)[1]["last_seen_ms"], self.DEFAULT)
        self.assertEqual(self.hub.fill("{ts_ms}"), str(self.DEFAULT))
        self.assertEqual(self.hub.status()["clock"], "2026-01-01T00:00:00Z")

    def test_no_value_ever_comes_from_the_host_clock(self):
        real = int(__import__("time").time() * 1000)
        self.http.post_report(mac=A)
        hist = self.http.get(f"/devices/{A}/history")[1]["readings"]
        values = [self.ts(), self.http.get("/devices/" + A)[1]["last_seen_ms"],
                  int(self.hub.fill("{ts_ms}"))] + [r["ts_ms"] for r in hist]
        self.assertTrue(all(abs(v - real) > 86_400_000 for v in values), values)

    def test_set_frozen(self):
        self.ts()
        self.assertEqual(self.hub.add_rule("clock 2026-06-01T12:00:00Z"), 0)
        self.assertEqual(self.ts(), 1_780_315_200_000)  # published at once
        self.mono[0] += 10
        self.hub.publish_time()
        self.assertEqual(self.ts(), 1_780_315_200_000)
        self.assertEqual(self.hub.rules()["clock"], "2026-06-01T12:00:00Z frozen")

    def test_tick_advances_whole_seconds_and_drives_every_timestamp(self):
        self.ts()
        self.hub.add_rule("clock 1780315200000 tick")
        self.assertEqual(self.ts(), 1_780_315_200_000)
        self.mono[0] += 2.6
        self.hub.publish_time()
        self.assertEqual(self.ts(), 1_780_315_202_000)  # whole seconds on the topic
        self.http.post_report(mac=A)
        self.assertEqual(self.http.get("/devices/" + A)[1]["last_seen_ms"], 1_780_315_202_600)
        self.assertEqual(self.hub.fill("{ts_ms}"), "1780315202600")
        self.mono[0] += 60
        self.http.post_report(mac=A, temp=22.0)
        hist = self.http.get(f"/devices/{A}/history")[1]["readings"]
        self.assertEqual([r["ts_ms"] for r in hist], [1_780_315_200_000, 1_780_315_260_000])

    def test_mode_switch_keeps_the_time_and_normal_or_clear_resets(self):
        self.ts()
        self.hub.add_rule("clock 2026-06-01T12:00:00Z tick")
        self.ts()
        self.mono[0] += 5
        self.hub.add_rule("clock frozen")
        self.assertEqual(self.ts(), 1_780_315_205_000)
        self.mono[0] += 5
        self.hub.publish_time()
        self.assertEqual(self.ts(), 1_780_315_205_000)
        self.hub.add_rule("clock normal")
        self.assertEqual(self.ts(), self.DEFAULT)
        self.hub.add_rule("clock 2030-01-01T00:00:00.250Z")
        self.assertEqual(self.ts(), 1_893_456_000_250)
        self.hub.clear()
        self.assertEqual(self.ts(), self.DEFAULT)
        self.assertNotIn("clock", self.hub.rules())

    def test_bad_clock_lines(self):
        for line in ("clock", "clock tomorrow", "clock 2026-06-01 12:00:00",
                     "clock 2026-06-01T12:00:00", "clock 2026-13-01T00:00:00Z",
                     "clock 2026-06-01T12:00:00Z sometimes", "clock 99999999999999999",
                     "clock normal now"):
            with self.assertRaises(ValueError, msg=line):
                self.hub.add_rule(line)
        self.assertEqual(self.hub.status()["clock"], "2026-01-01T00:00:00Z")


class TimeTickerTests(unittest.TestCase):
    def test_ticks_every_second(self):
        hub = FakeHub(port=0, bind="127.0.0.1", address="127.0.0.1",
                      advertiser_factory=FakeAdvertiser, mqtt_port=0)
        hub.start()
        self.addCleanup(hub.stop)
        c = MqttClient(hub.status()["mqtt_port"])
        self.addCleanup(c.close)
        c.subscribe(ROOT + "time")
        self.assertEqual(json.loads(c.message()[1])["ts_ms"], MockClockTests.DEFAULT)
        hub.add_rule("clock 2026-06-01T12:00:00Z tick")
        start = time.monotonic()
        stamps = [json.loads(c.message(2.0)[1])["ts_ms"] for _ in range(4)]
        self.assertEqual([s - 1_780_315_200_000 for s in stamps], [0, 1000, 2000, 3000])
        self.assertAlmostEqual(time.monotonic() - start, 3.0, delta=0.4)
        hub.add_rule("clock frozen")
        frozen = [json.loads(c.message(2.0)[1])["ts_ms"] for _ in range(3)]
        self.assertEqual(len(set(frozen)), 1)  # still sent every second, same value


class DirectiveTests(MqttTestCase):
    def test_mqtt_off_drops_clients_and_refuses_until_on(self):
        self.http.post_report(mac=A)
        c = self.client(ROOT + "#")
        c.messages()
        self.hub.add_rule("mqtt off")
        self.assertTrue(c.closed())
        refused = MqttClient(self.port, client_id="again")
        self.addCleanup(refused.close)
        self.assertEqual(refused.connack_rc, fake_mqtt.SERVER_UNAVAILABLE)
        self.assertEqual(self.hub.status()["mqtt"], "off")
        self.assertEqual(self.http.get("/devices")[0], 200)  # HTTP unaffected
        self.hub.add_rule("mqtt on")
        c2 = self.client(ROOT + "#", cid="back")
        self.assertEqual(len(c2.messages()), 3)  # info + time + A, retained

    def test_publish_off_freezes_then_on_catches_up(self):
        self.http.post_report(mac=A, temp=20.0)
        c = self.client(ROOT + "devices/+")
        c.messages()
        self.hub.add_rule("mqtt publish off")
        self.http.post_report(mac=A, temp=25.0)
        self.http.post_report(mac=B, temp=26.0)
        self.assertEqual(c.messages(), [])
        self.assertEqual(self.hub.status()["mqtt_clients"], 1)  # still connected
        self.hub.add_rule("mqtt publish on")
        got = {t: json.loads(p)["temperature_c"] for t, p, _ in c.messages()}
        self.assertEqual(got, {ROOT + "devices/" + A: 25.0, ROOT + "devices/" + B: 26.0})

    def test_payload_override_wins_until_normal(self):
        self.http.post_report(mac=A, temp=20.0)
        c = self.client(ROOT + "devices/+")
        c.messages()
        self.assertEqual(self.hub.add_rule(
            f'mqtt payload ts/tshub-fake/devices/{A} {{"mac":"{A}","online":true,"temperature_c":5,"ok":true}}'), 1)
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 5)
        self.http.post_report(mac=A, temp=21.0)  # server publishes: override goes out again
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 5)
        self.assertEqual(self.hub.add_rule(f"mqtt payload ts/tshub-fake/devices/{A} normal"), 0)
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 21.0)

    def test_payload_for_unknown_sensor_and_empty(self):
        c = self.client(ROOT + "devices/+")
        self.hub.add_rule(f"mqtt payload ts/tshub-fake/devices/{B} not json at all")
        self.assertEqual(c.message()[:2], (ROOT + "devices/" + B, b"not json at all"))
        self.hub.add_rule(f"mqtt payload ts/tshub-fake/devices/{B} normal")
        self.assertEqual(c.message()[:2], (ROOT + "devices/" + B, b""))  # nothing real: cleared
        self.http.post_report(mac=A)
        c.messages()
        self.hub.add_rule(f"mqtt payload ts/tshub-fake/devices/{A} empty")
        self.assertEqual(c.message()[:2], (ROOT + "devices/" + A, b""))
        self.assertIn(A, [d["mac"] for d in self.http.get("/devices")[1]])  # registry untouched

    def test_device_placeholder_in_the_topic(self):
        c = self.client(ROOT + "time")
        c.messages()
        self.hub.add_rule('mqtt payload ts/{device}/time {"ts_ms":5,"time_synced":true}')
        self.assertEqual(c.message()[:2], (ROOT + "time", b'{"ts_ms":5,"time_synced":true}'))
        self.assertIn("mqtt payload ts/tshub-fake/time", self.hub.rules())
        self.hub.add_rule("mqtt payload ts/tshub-fake/time normal")  # same topic either way
        self.assertEqual(self.hub.status()["rules"], 0)

    def test_payload_placeholders_and_info(self):
        c = self.client(ROOT + "info")
        c.messages()
        self.hub.add_rule('mqtt payload ts/tshub-fake/info {"device":"{device}","mac":"{mac}","fw":"9.9.9"}')
        self.assertEqual(json.loads(c.message()[1]),
                         {"device": "tshub-fake", "mac": FAKE_HUB_MAC, "fw": "9.9.9"})

    def test_sequence_cycles_per_publish(self):
        self.http.post_report(mac=A, temp=20.0)
        c = self.client(ROOT + "devices/+")
        c.messages()
        self.hub.add_rule("mqtt sequence 17 18")
        seen = []
        for _ in range(3):
            self.http.post_report(mac=A, temp=20.0, ok=False)
            e = json.loads(c.message()[1])
            seen.append((e["temperature_c"], e["ok"], e["err"]))
        self.assertEqual(seen, [(17, True, 0), (18, True, 0), (17, True, 0)])
        self.assertIsNone(self.http.get("/devices/" + A)[1]["temperature_c"])  # registry real
        self.hub.add_rule("mqtt sequence normal")
        self.assertIsNone(json.loads(c.message()[1])["temperature_c"])

    def test_clear_restores_everything(self):
        self.http.post_report(mac=A, temp=20.0)
        self.hub.add_rule(f"mqtt payload ts/tshub-fake/devices/{A} 1")
        self.hub.add_rule("mqtt sequence 5")
        self.hub.add_rule("mqtt publish off")
        self.hub.add_rule("mqtt off")
        self.assertEqual(self.hub.status()["rules"], 2)
        self.assertEqual(set(self.hub.rules()), {f"mqtt payload ts/tshub-fake/devices/{A}", "mqtt sequence",
                                                 "mqtt", "mqtt publish"})
        self.hub.clear()
        st = self.hub.status()
        self.assertEqual((st["rules"], st["mqtt"], st["mqtt_publish"]), (0, "on", "on"))
        c = self.client(ROOT + "devices/+")
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 20.0)

    def test_overrides_share_the_rule_limit(self):
        for i in range(15):
            self.hub.add_rule(f"GET /x{i} -> 500")
        self.hub.add_rule("mqtt payload ts/tshub-fake/info x")
        with self.assertRaisesRegex(ValueError, "too many rules"):
            self.hub.add_rule("mqtt sequence 1")
        with self.assertRaisesRegex(ValueError, "too many rules"):
            self.hub.add_rule("GET /y -> 500")

    def test_bad_directives(self):
        for line, msg in (("mqtt", "expected"), ("mqtt maybe", "unknown mqtt directive"),
                          ("mqtt publish", "publish on|off"),
                          ("mqtt payload ts/tshub-fake/info", "expected mqtt payload"),
                          ("mqtt payload status x", "bad topic"),
                          ("mqtt payload time x", "write the whole topic"),
                          (f"mqtt payload devices/{A} x", "write the whole topic"),
                          ("mqtt payload ts/tsserver-1a2b3c/time x", "write the whole topic"),
                          ("mqtt payload ts/tshub-fake/status x", "bad topic"),
                          ("mqtt payload ts/tshub-fake/time/x x", "bad topic"),
                          (f"mqtt payload ts/tshub-fake/devices/{A.upper()} x", "bad topic"),
                          ("mqtt payload ts/tshub-fake/info " + "x" * 201, "too long"),
                          ("mqtt sequence", "bad sequence"),
                          ("mqtt sequence 200", "bad sequence value")):
            with self.assertRaisesRegex(ValueError, msg, msg=line):
                self.hub.add_rule(line)
        self.assertEqual(self.hub.status()["rules"], 0)


class LifecycleTests(unittest.TestCase):
    def test_port_in_use_keeps_http_and_mdns(self):
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        s.listen()
        self.addCleanup(s.close)
        hub = FakeHub(port=0, bind="127.0.0.1", address="127.0.0.1",
                      advertiser_factory=FakeAdvertiser, mqtt_port=s.getsockname()[1])
        hub.start()
        self.addCleanup(hub.stop)
        self.assertTrue(hub.active)
        self.assertTrue(hub.status()["mqtt_state"].startswith("error: can't listen"))
        self.assertNotIn("mqtt", FakeAdvertiser.instances[-1].kw["txt"])
        self.assertEqual(HubClient(hub).get("/info.json")[1]["mqtt"], 0)
        hub.add_rule("mqtt off")  # directives still accepted

    def test_mqtt_disabled(self):
        hub = FakeHub(port=0, bind="127.0.0.1", address="127.0.0.1",
                      advertiser_factory=FakeAdvertiser, mqtt_port=None)
        hub.start()
        self.addCleanup(hub.stop)
        self.assertEqual(hub.status()["mqtt_state"], "off")
        self.assertEqual(HubClient(hub).post_report(mac=A), (200, {"ok": True}))

    def test_restart_republishes_the_registry(self):
        hub = FakeHub(port=0, bind="127.0.0.1", address="127.0.0.1",
                      advertiser_factory=FakeAdvertiser, mqtt_port=0)
        hub.start()
        self.addCleanup(hub.stop)
        HubClient(hub).post_report(mac=A, temp=19.0)
        hub.stop()
        hub.start()
        c = MqttClient(hub.status()["mqtt_port"])
        self.addCleanup(c.close)
        c.subscribe(ROOT + "devices/+")
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 19.0)

    def test_garbage_and_oversized_packets_close_the_connection(self):
        hub = start_hub(self)
        port = hub.status()["mqtt_port"]
        for junk in (b"\x30\x00", b"\x10\xff\xff\xff\x7f",  # PUBLISH first; 256 MiB length
                     b"\x10" + fake_mqtt.encode_length(fake_mqtt.MAX_PACKET_BYTES + 1)):
            s = socket.create_connection(("127.0.0.1", port), timeout=3)
            s.sendall(junk)
            s.settimeout(3)
            self.assertEqual(s.recv(10), b"", junk)
            s.close()
        self.assertEqual(hub.status()["mqtt_clients"], 0)


class TopicMatchTests(unittest.TestCase):
    def test_wildcards(self):
        m = fake_mqtt.topic_matches
        self.assertTrue(m("ts/+/devices/+", "ts/x/devices/aa"))
        self.assertFalse(m("ts/+/devices/+", "ts/x/devices"))
        self.assertTrue(m("ts/#", "ts/x/info"))
        self.assertTrue(m("#", "ts"))
        self.assertFalse(m("ts/x/info", "ts/x/info/y"))
        self.assertFalse(fake_mqtt.valid_filter("ts/#/x"))
        self.assertFalse(fake_mqtt.valid_filter("ts/a+"))


if __name__ == "__main__":
    unittest.main()
