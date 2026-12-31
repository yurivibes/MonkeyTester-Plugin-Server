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
from fake_hub import FAKE_HUB_MAC, FakeHub, format_time  # noqa: E402
from mqtt_client import MqttClient  # noqa: E402
from test_hub import Clock, HubClient, start_hub  # noqa: E402
from test_plugin import FakeAdvertiser  # noqa: E402

A = "7c:df:a1:a4:8f:44"
B = "7c:df:a1:a4:8f:45"
ROOT = "mt/"
TIME = "mt/system/time"
INFO = "mt/system/info"
DEV = "mt/device/"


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
        c = self.client(INFO)
        topic, payload, retain = c.message()
        self.assertEqual(topic, INFO)
        self.assertTrue(retain)
        self.assertEqual(json.loads(payload), self.http.get("/info.json")[1])
        self.assertEqual(json.loads(payload)["mqtt"], self.port)

    def test_report_publishes_the_device_entry_live(self):
        c = self.client(DEV + "+")
        self.assertEqual(c.messages(), [])  # nothing retained yet
        self.http.post_report(mac=A, temp=21.5)
        topic, payload, retain = c.message()
        self.assertEqual(topic, DEV + A)
        self.assertFalse(retain)  # live delivery, not a retained replay
        self.assertEqual(json.loads(payload), self.http.get("/devices/" + A)[1])
        self.http.post_report(mac=A, temp=22.0)
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 22.0)

    def test_new_subscriber_gets_full_state_retained(self):
        self.http.post_report(mac=A, temp=21.5)
        self.http.post_report(mac=B, temp=18.0)
        c = self.client(ROOT + "#")
        got = {t: (json.loads(p), r) for t, p, r in c.messages()}
        self.assertEqual(set(got), {INFO,  # time is off by default
                                    DEV + A, DEV + B})
        self.assertTrue(all(r for _, r in got.values()))
        self.assertEqual(got[DEV + B][0]["temperature_c"], 18.0)
        self.assertEqual(got[INFO][0]["sensors"], 2)

    def test_info_republished_when_sensor_count_changes(self):
        c = self.client(INFO)
        self.assertEqual(json.loads(c.message()[1])["sensors"], 0)
        self.http.post_report(mac=A)
        self.assertEqual(json.loads(c.message()[1])["sensors"], 1)
        self.http.post_report(mac=A)  # same count: no new info message
        self.assertEqual(c.messages(), [])

    def test_forget_clears_the_retained_topic(self):
        self.http.post_report(mac=A)
        c = self.client(DEV + "+")
        c.messages()
        self.assertEqual(self.http.call("DELETE", "/devices/" + A)[0], 200)
        self.assertEqual(c.message()[:2], (DEV + A, b""))
        c2 = self.client(DEV + "+", cid="late")
        self.assertEqual(c2.messages(), [])

    def test_factory_reset_clears_every_device(self):
        self.http.post_report(mac=A)
        self.http.post_report(mac=B)
        self.hub.factory_reset()
        c = self.client(ROOT + "#")
        msgs = c.messages()
        got = {t: json.loads(pl) for t, pl, _ in msgs}
        self.assertEqual(set(got), {INFO})
        self.assertEqual(got[INFO]["sensors"], 0)

    def test_offline_flip_is_published(self):
        self.http.post_report(mac=A, interval_s=3)
        c = self.client(DEV + "+")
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
        c.publish(DEV + A, b'{"temperature_c":99}', qos=1)
        ptype, _, body = c.read()
        self.assertEqual((ptype, body), (fake_mqtt.PUBACK, b"\x00\x07"))
        self.assertEqual(c.messages(), [])
        self.assertEqual(json.loads(self.hub.broker.retained()[DEV + A])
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
    def test_time_is_off_by_default(self):
        self.http.post_report(mac=A)
        c = self.client("#")
        self.assertEqual(sorted(t for t, _, _ in c.messages()), [DEV + A, INFO])
        self.hub.publish_time()  # a tick while off sends nothing
        self.assertEqual(c.messages(), [])
        self.assertEqual(self.hub.status()["time"], "off")

    def test_time_is_retained_and_follows_the_clock(self):
        self.hub.add_rule("clock frozen")  # turns mt/system/time on
        self.assertEqual(self.hub.status()["time"], "on")
        c = self.client(TIME)
        topic, payload, retain = c.message()
        self.assertEqual((topic, retain), (TIME, True))
        self.assertEqual(payload, b'{"time":"11:00PM"}')  # 2026-11-05T23:00:00Z, exactly
        self.clock.advance(60)
        self.hub.publish_time()
        self.assertEqual(json.loads(c.message()[1]), {"time": "11:01PM"})

    def test_override_goes_out_even_while_time_is_off(self):
        c = self.client(TIME)
        self.hub.add_rule('mqtt payload mt/system/time { "time":"10:22PM" }')
        self.assertEqual(c.message()[1], b'{ "time":"10:22PM" }')
        self.clock.advance(5)
        self.hub.publish_time()  # each tick sends the override again
        self.assertEqual(c.message()[1], b'{ "time":"10:22PM" }')
        self.hub.add_rule("mqtt payload mt/system/time normal")
        self.assertEqual(c.message()[1], b"")  # time is off: the topic is cleared

    def test_override_then_normal_with_time_on(self):
        self.hub.add_rule("clock frozen")
        c = self.client(TIME)
        c.messages()
        self.hub.add_rule('mqtt payload mt/system/time {"time":"ts {ts_ms}"}')
        self.assertEqual(json.loads(c.message()[1]), {"time": "ts 1793919600000"})
        self.hub.add_rule("mqtt payload mt/system/time normal")
        self.assertEqual(json.loads(c.message()[1]), {"time": "11:00PM"})

    def test_publish_off_stops_the_ticks(self):
        self.hub.add_rule("clock frozen")
        c = self.client(TIME)
        c.messages()
        self.hub.add_rule("mqtt publish off")
        self.hub.publish_time()
        self.assertEqual(c.messages(), [])
        self.hub.add_rule("mqtt publish on")
        self.assertEqual(c.message()[0], TIME)


class MockClockTests(unittest.TestCase):
    """The fake server never serves the host's real time (user rule): a mock
    clock, frozen at 2026-01-01T00:00:00Z until a test sets it, and
    mt/system/time is OFF until a test sets the clock."""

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
        self.c.subscribe(TIME)

    def ts(self):
        """The next mt/system/time message -> its `time` string."""
        return json.loads(self.c.message()[1])["time"]

    def test_default_is_off_with_a_fixed_frozen_clock(self):
        self.assertEqual(self.c.messages(), [])  # nothing published
        self.http.post_report(mac=A)
        self.assertEqual(self.http.get("/devices/" + A)[1]["last_seen_ms"], self.DEFAULT)
        self.assertEqual(self.hub.fill("{ts_ms}"), str(self.DEFAULT))
        st = self.hub.status()
        self.assertEqual((st["clock"], st["time"]), ("2026-01-01T00:00:00Z", "off"))
        self.assertNotIn("clock", self.hub.rules())
        self.hub.add_rule("clock frozen")  # on, at the default time
        self.assertEqual(self.ts(), format_time(self.DEFAULT))
        self.mono[0] += 3600
        self.hub.publish_time()
        self.assertEqual(self.ts(), format_time(self.DEFAULT))

    def test_no_value_ever_comes_from_the_host_clock(self):
        real = int(__import__("time").time() * 1000)
        self.hub.add_rule("clock tick")
        self.http.post_report(mac=A)
        hist = self.http.get(f"/devices/{A}/history")[1]["readings"]
        self.ts()
        values = [self.http.get("/devices/" + A)[1]["last_seen_ms"],
                  int(self.hub.fill("{ts_ms}"))] + [r["ts_ms"] for r in hist]
        self.assertTrue(all(abs(v - real) > 86_400_000 for v in values), values)

    def test_set_frozen(self):
        self.assertEqual(self.hub.add_rule("clock 2026-06-01T12:00:00Z"), 0)
        self.assertEqual(self.ts(), format_time(1_780_315_200_000))  # on, published at once
        self.mono[0] += 10
        self.hub.publish_time()
        self.assertEqual(self.ts(), format_time(1_780_315_200_000))
        self.assertEqual(self.hub.rules()["clock"], "2026-06-01T12:00:00Z frozen")

    def test_tick_advances_whole_seconds_and_drives_every_timestamp(self):
        self.hub.add_rule("clock 1780315200000 tick")
        self.assertEqual(self.ts(), format_time(1_780_315_200_000))
        self.mono[0] += 2.6
        self.hub.publish_time()
        self.assertEqual(self.ts(), format_time(1_780_315_202_000))  # whole seconds on the topic
        self.http.post_report(mac=A)
        self.assertEqual(self.http.get("/devices/" + A)[1]["last_seen_ms"], 1_780_315_202_600)
        self.assertEqual(self.hub.fill("{ts_ms}"), "1780315202600")
        self.mono[0] += 60
        self.http.post_report(mac=A, temp=22.0)
        hist = self.http.get(f"/devices/{A}/history")[1]["readings"]
        self.assertEqual([r["ts_ms"] for r in hist], [1_780_315_200_000, 1_780_315_260_000])

    def test_off_keeps_the_clock_and_clears_the_topic(self):
        self.hub.add_rule("clock 2026-06-01T12:00:00Z tick")
        self.ts()
        self.hub.add_rule("clock off")
        self.assertEqual(self.c.message()[1], b"")
        self.mono[0] += 5
        self.hub.publish_time()
        self.assertEqual(self.c.messages(), [])
        self.assertEqual(self.hub.status()["time"], "off")
        self.assertEqual(self.hub.rules()["clock"],
                         "2026-06-01T12:00:00Z tick (off: not published)")
        self.http.post_report(mac=A)  # the clock still drives the other timestamps
        self.assertEqual(self.http.get("/devices/" + A)[1]["last_seen_ms"], 1_780_315_205_000)
        self.hub.add_rule("clock tick")  # back on, where the clock is now
        self.assertEqual(self.ts(), format_time(1_780_315_205_000))

    def test_mode_switch_keeps_the_time_and_normal_or_clear_resets(self):
        self.hub.add_rule("clock 2026-06-01T12:00:00Z tick")
        self.ts()
        self.mono[0] += 5
        self.hub.add_rule("clock frozen")
        self.assertEqual(self.ts(), format_time(1_780_315_205_000))
        self.mono[0] += 5
        self.hub.publish_time()
        self.assertEqual(self.ts(), format_time(1_780_315_205_000))
        self.hub.add_rule("clock normal")  # default clock, and off
        self.assertEqual(self.c.message()[1], b"")
        self.assertEqual(self.hub.status()["clock"], "2026-01-01T00:00:00Z")
        self.hub.add_rule("clock 2030-01-01T00:00:00.250Z")
        self.assertEqual(self.ts(), format_time(1_893_456_000_250))
        self.hub.clear()
        self.assertEqual(self.c.message()[1], b"")
        self.assertEqual(self.hub.status()["time"], "off")
        self.assertNotIn("clock", self.hub.rules())

    def test_bad_clock_lines(self):
        for line in ("clock", "clock tomorrow", "clock 2026-06-01 12:00:00",
                     "clock 2026-06-01T12:00:00", "clock 2026-13-01T00:00:00Z",
                     "clock 2026-06-01T12:00:00Z sometimes", "clock 99999999999999999",
                     "clock normal now", "clock off now"):
            with self.assertRaises(ValueError, msg=line):
                self.hub.add_rule(line)
        st = self.hub.status()
        self.assertEqual((st["clock"], st["time"]), ("2026-01-01T00:00:00Z", "off"))


class FormatTimeTests(unittest.TestCase):
    def test_twelve_hour_no_leading_zero_no_space(self):
        def at(iso):
            from fake_hub import parse_clock_value
            return format_time(parse_clock_value(iso))
        self.assertEqual(at("2026-06-01T22:22:59Z"), "10:22PM")
        self.assertEqual(at("2026-06-01T00:05:00Z"), "12:05AM")
        self.assertEqual(at("2026-06-01T12:00:00Z"), "12:00PM")
        self.assertEqual(at("2026-06-01T09:07:00Z"), "9:07AM")


class TimeTickerTests(unittest.TestCase):
    def test_ticks_every_second_once_turned_on(self):
        hub = FakeHub(port=0, bind="127.0.0.1", address="127.0.0.1",
                      advertiser_factory=FakeAdvertiser, mqtt_port=0)
        hub.start()
        self.addCleanup(hub.stop)
        c = MqttClient(hub.status()["mqtt_port"])
        self.addCleanup(c.close)
        c.subscribe(TIME)
        self.assertEqual(c.messages(quiet=1.5), [])  # off by default: no ticks
        hub.add_rule("clock 2026-06-01T23:59:58Z tick")
        start = time.monotonic()
        stamps = [json.loads(c.message(2.0)[1])["time"] for _ in range(4)]
        self.assertEqual(stamps, ["11:59PM", "11:59PM", "12:00AM", "12:00AM"])
        self.assertAlmostEqual(time.monotonic() - start, 3.0, delta=0.4)
        hub.add_rule("clock frozen")
        frozen = [json.loads(c.message(2.0)[1])["time"] for _ in range(3)]
        self.assertEqual(len(set(frozen)), 1)  # still sent every second, same value
        hub.add_rule("clock off")
        self.assertEqual(c.message(2.0)[1], b"")
        self.assertEqual(c.messages(quiet=1.5), [])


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
        self.assertEqual(len(c2.messages()), 2)  # info + A, retained

    def test_publish_off_freezes_then_on_catches_up(self):
        self.http.post_report(mac=A, temp=20.0)
        c = self.client(DEV + "+")
        c.messages()
        self.hub.add_rule("mqtt publish off")
        self.http.post_report(mac=A, temp=25.0)
        self.http.post_report(mac=B, temp=26.0)
        self.assertEqual(c.messages(), [])
        self.assertEqual(self.hub.status()["mqtt_clients"], 1)  # still connected
        self.hub.add_rule("mqtt publish on")
        got = {t: json.loads(p)["temperature_c"] for t, p, _ in c.messages()}
        self.assertEqual(got, {DEV + A: 25.0, DEV + B: 26.0})

    def test_payload_override_wins_until_normal(self):
        self.http.post_report(mac=A, temp=20.0)
        c = self.client(DEV + "+")
        c.messages()
        self.assertEqual(self.hub.add_rule(
            f'mqtt payload mt/device/{A} {{"mac":"{A}","online":true,"temperature_c":5,"ok":true}}'), 1)
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 5)
        self.http.post_report(mac=A, temp=21.0)  # server publishes: override goes out again
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 5)
        self.assertEqual(self.hub.add_rule(f"mqtt payload mt/device/{A} normal"), 0)
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 21.0)

    def test_payload_for_unknown_sensor_and_empty(self):
        c = self.client(DEV + "+")
        self.hub.add_rule(f"mqtt payload mt/device/{B} not json at all")
        self.assertEqual(c.message()[:2], (DEV + B, b"not json at all"))
        self.hub.add_rule(f"mqtt payload mt/device/{B} normal")
        self.assertEqual(c.message()[:2], (DEV + B, b""))  # nothing real: cleared
        self.http.post_report(mac=A)
        c.messages()
        self.hub.add_rule(f"mqtt payload mt/device/{A} empty")
        self.assertEqual(c.message()[:2], (DEV + A, b""))
        self.assertIn(A, [d["mac"] for d in self.http.get("/devices")[1]])  # registry untouched

    def test_topics_carry_no_server_name(self):
        self.http.post_report(mac=A)
        c = self.client("#")
        self.hub.add_rule("clock frozen")
        self.assertEqual(sorted(t for t, _, _ in c.messages()), [DEV + A, INFO, TIME])

    def test_payload_placeholders_and_info(self):
        c = self.client(INFO)
        c.messages()
        self.hub.add_rule('mqtt payload mt/system/info {"device":"{device}","mac":"{mac}","fw":"9.9.9"}')
        self.assertEqual(json.loads(c.message()[1]),
                         {"device": "tshub-fake", "mac": FAKE_HUB_MAC, "fw": "9.9.9"})

    def test_sequence_cycles_per_publish(self):
        self.http.post_report(mac=A, temp=20.0)
        c = self.client(DEV + "+")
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
        self.hub.add_rule(f"mqtt payload mt/device/{A} 1")
        self.hub.add_rule("mqtt sequence 5")
        self.hub.add_rule("mqtt publish off")
        self.hub.add_rule("mqtt off")
        self.assertEqual(self.hub.status()["rules"], 2)
        self.assertEqual(set(self.hub.rules()), {f"mqtt payload mt/device/{A}", "mqtt sequence",
                                                 "mqtt", "mqtt publish"})
        self.hub.clear()
        st = self.hub.status()
        self.assertEqual((st["rules"], st["mqtt"], st["mqtt_publish"]), (0, "on", "on"))
        c = self.client(DEV + "+")
        self.assertEqual(json.loads(c.message()[1])["temperature_c"], 20.0)

    def test_overrides_share_the_rule_limit(self):
        for i in range(15):
            self.hub.add_rule(f"GET /x{i} -> 500")
        self.hub.add_rule("mqtt payload mt/system/info x")
        with self.assertRaisesRegex(ValueError, "too many rules"):
            self.hub.add_rule("mqtt sequence 1")
        with self.assertRaisesRegex(ValueError, "too many rules"):
            self.hub.add_rule("GET /y -> 500")

    def test_bad_directives(self):
        for line, msg in (("mqtt", "expected"), ("mqtt maybe", "unknown mqtt directive"),
                          ("mqtt publish", "publish on|off"),
                          ("mqtt payload mt/system/info", "expected mqtt payload"),
                          ("mqtt payload status x", "write the whole topic"),
                          ("mqtt payload time x", "write the whole topic"),
                          ("mqtt payload system/time x", "write the whole topic"),
                          (f"mqtt payload device/{A} x", "write the whole topic"),
                          ("mqtt payload mt/tsserver-1a2b3c/time x", "write the whole topic"),
                          ("mqtt payload mt/system/status x", "write the whole topic"),
                          ("mqtt payload mt/system/time/x x", "write the whole topic"),
                          (f"mqtt payload mt/devices/{A} x", "write the whole topic"),
                          (f"mqtt payload mt/device/{A}/x x", "write the whole topic"),
                          (f"mqtt payload mt/device/{A.upper()} x", "write the whole topic"),
                          ("mqtt payload mt/system/info " + "x" * 201, "too long"),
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
        c.subscribe(DEV + "+")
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
        self.assertTrue(m("mt/device/+", "mt/device/aa"))
        self.assertFalse(m("mt/device/+", "mt/device"))
        self.assertTrue(m("mt/#", "mt/x/info"))
        self.assertTrue(m("#", "ts"))
        self.assertFalse(m("mt/x/info", "mt/x/info/y"))
        self.assertFalse(fake_mqtt.valid_filter("mt/#/x"))
        self.assertFalse(fake_mqtt.valid_filter("mt/a+"))


class UnsubscribeRaceTests(unittest.TestCase):
    """UNSUBSCRIBE (client rx thread) must not change a client's filter set
    while publish() (the hub's thread: a report, the time ticker) iterates it:
    `Set changed size during iteration` escaped from publish() into the
    caller, killing e.g. the time ticker thread for good."""

    def test_unsubscribe_during_publish(self):
        import struct
        broker = fake_mqtt.Broker(port=0, bind="127.0.0.1")
        broker.start()
        self.addCleanup(broker.stop)
        c = MqttClient(broker.port)
        self.addCleanup(c.close)
        self.assertEqual(c.subscribe("a/1", "a/2", "a/3"), [0, 0, 0])
        server_side = broker._clients[0]
        orig = fake_mqtt.topic_matches
        fired = []

        def matches_while_unsubscribing(flt, topic):
            if not fired:
                fired.append(True)
                body = struct.pack("!H", 9) + struct.pack("!H", 3) + b"a/1"
                c.sock.sendall(bytes([0xA2, len(body)]) + body)  # UNSUBSCRIBE a/1
                end = time.time() + 0.5  # give the broker's rx thread its chance
                while time.time() < end and len(server_side.filters) == 3:
                    time.sleep(0.01)
            return orig(flt, topic)

        fake_mqtt.topic_matches = matches_while_unsubscribing
        try:
            broker.publish("b/0", b"x")  # matches no filter: every one is looked at
        finally:
            fake_mqtt.topic_matches = orig
        self.assertEqual(fired, [True])
        end = time.time() + 2
        while time.time() < end and "a/1" in server_side.filters:
            time.sleep(0.01)
        self.assertEqual(server_side.filters, {"a/2", "a/3"})  # the unsubscribe landed
        broker.publish("a/3", b"y")
        self.assertEqual(c.message()[:2], ("a/3", b"y"))


if __name__ == "__main__":
    unittest.main()
