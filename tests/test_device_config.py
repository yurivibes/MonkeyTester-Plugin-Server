"""Network settings: building and flashing the bundled firmware (the only way to
change them), the stored values, and GET /config (docs/firmware-config.md),
against the fake hub firmware (tests/fake_board.py, MT control proto 4), the
fake esptool and the fake nix.

Run: python3 -m unittest discover -s tests
"""

import json
import os
import stat
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, HERE)

os.environ.setdefault("ESP32_READY_TIMEOUT_S", "3")
import device_config as dc  # noqa: E402
from fake_board import HUB_BUILD, HUB_DHCP_LEASE, FakeFirmware  # noqa: E402
from test_plugin import Harness, make_result_build  # noqa: E402

REPO = os.path.dirname(HERE)
KCONFIG = os.path.join(REPO, "firmware", "main", "Kconfig.projbuild")
PASSWORD = "hunter2-very-secret"


def job_text(job) -> str:
    return json.dumps(job)


class ChecksTests(unittest.TestCase):
    """device_config.check is the firmware's mt_cfg_validate."""

    def test_valid_values(self):
        for key, value in [("wifi_ssid", "HoneyPot"), ("wifi_ssid", ""), ("wifi_ssid", "x" * 32),
                           ("wifi_ssid", "My Net"), ("wifi_password", ""),
                           ("wifi_password", "12345678"), ("wifi_password", "p" * 64),
                           ("ip", "192.168.125.30"), ("ip", "dhcp"), ("ip", "0.0.0.0"),
                           ("netmask", "255.255.255.0"), ("netmask", "255.255.255.255"),
                           ("netmask", "128.0.0.0"), ("gateway", "192.168.125.1"),
                           ("dns", ""), ("dns", "1.1.1.1")]:
            self.assertIsNone(dc.check(key, value), (key, value))

    def test_invalid_values(self):
        for key, value, why in [
                ("wifi_ssid", "x" * 33, "ssid too long"),
                ("wifi_ssid", "two\nlines", "control characters"),
                ("wifi_password", "1234567", "password too short"),
                ("wifi_password", "p" * 65, "password too long"),
                ("ip", "DHCP", "bad ip"), ("ip", "", "bad ip"), ("ip", "1.2.3", "bad ip"),
                ("ip", "256.1.1.1", "bad ip"), ("ip", "01.2.3.4", "bad ip"),
                ("ip", " 1.2.3.4", "bad ip"),
                ("netmask", "0.0.0.0", "bad netmask"), ("netmask", "255.0.255.0", "bad netmask"),
                ("netmask", "", "bad netmask"),
                ("gateway", "", "bad gateway"), ("gateway", "dhcp", "bad gateway"),
                ("dns", "dns.local", "bad dns"),
                ("mqtt_port", "1883", "unknown key")]:
            got = dc.check(key, value) or ""
            self.assertTrue(got.startswith(why), (key, value, got))
        self.assertEqual(dc.check("ip", 5), "expected a string")

    def test_checked_settings_names_the_key(self):
        with self.assertRaisesRegex(ValueError, r"^netmask: bad netmask"):
            dc.checked_settings({"ip": "10.0.0.2", "netmask": "255.0.255.0"})
        self.assertEqual(dc.checked_settings({"ip": "dhcp", "dns": None, "other": 1}),
                         {"ip": "dhcp"})

    def test_kconfig_defaults_come_from_the_firmware(self):
        self.assertEqual(dc.kconfig_defaults(KCONFIG), {
            "wifi_ssid": "", "wifi_password": "", "ip": "192.168.125.20",
            "netmask": "255.255.255.0", "gateway": "192.168.125.1", "dns": "192.168.125.9"})
        self.assertEqual(dc.kconfig_defaults("/nonexistent"), dc.KCONFIG_FALLBACK)

    def test_kconfig_empty_ip_is_dhcp(self):
        path = os.path.join(tempfile.mkdtemp(), "Kconfig.projbuild")
        with open(path, "w") as f:
            f.write('config WIFI_SSID\n    string "x"\n    default "Net \\"A\\""\n'
                    'config WIFI_STATIC_IP\n    string "ip"\n    default ""\n')
        d = dc.kconfig_defaults(path)
        self.assertEqual((d["wifi_ssid"], d["ip"]), ('Net "A"', "dhcp"))

    def test_build_env(self):
        s = dict(HUB_BUILD, ip="dhcp", dns="")
        env = dc.build_env(s)
        self.assertEqual(env["SERVER_STATIC_IP"], "dhcp")
        # an empty dns means "the gateway"; the flake reads empty as "default"
        self.assertEqual(env["SERVER_STATIC_DNS"], "192.168.125.1")
        self.assertEqual(env["SERVER_WIFI_PASSWORD"], "secret123")
        self.assertEqual(sorted(env), sorted(dc.BUILD_ENV.values()))

    def test_chip_from_esptool_output(self):
        self.assertEqual(dc.chip_from_esptool("Chip type:          ESP32-C3 (QFN32) (revision v0.4)"),
                         "ESP32-C3")
        self.assertEqual(dc.chip_from_esptool("Chip is ESP32-D0WD-V3 (revision v3.0)"),
                         "ESP32-D0WD-V3")
        self.assertEqual(dc.chip_from_esptool("Connected to ESP32-C3 on /dev/ttyUSB0:"),
                         "ESP32-C3")
        self.assertIsNone(dc.chip_from_esptool("A fatal error occurred"))
        self.assertEqual(dc.target_for_chip("ESP32-C3"), "c3")
        self.assertEqual(dc.target_for_chip("ESP32-D0WD-V3"), "esp32")
        self.assertEqual(dc.target_for_chip("ESP32"), "esp32")
        self.assertIsNone(dc.target_for_chip("ESP32-S3"))

    def test_nix_build_argv(self):
        argv = dc.nix_build_argv(["nix"], "/src/firmware", "c3", "release-test", "/st/b")
        self.assertEqual(argv[-1], "path:/src/firmware#firmware-c3-release-test")
        self.assertIn("--impure", argv)
        self.assertEqual(argv[argv.index("--out-link") + 1], "/st/b")


class FakeFirmwareConfigTests(unittest.TestCase):
    """The fake hub firmware follows mt_control.c's read-only `config get`."""

    def setUp(self):
        self.fw = FakeFirmware(role="hub")

    def test_get_is_the_build_values(self):
        self.assertEqual(self.fw.handle_config(["get"]), {
            "config": {"wifi_ssid": "Home", "ip": "192.168.125.20",
                       "netmask": "255.255.255.0", "gateway": "192.168.125.1",
                       "dns": "192.168.125.9"},
            "password_set": True})
        st = self.fw.status()
        self.assertEqual((st["proto"], st["ip_mode"]), (4, "static"))
        self.assertNotIn("pending_reboot", st)

    def test_set_and_reset_are_gone(self):
        for args, err in [(["set", "ip", "192.168.125.30"], "expected config get"),
                          (["reset"], "expected config get"), ([], "expected config get"),
                          (["get", "x"], "unexpected arguments")]:
            with self.assertRaisesRegex(ValueError, err):
                self.fw.handle_config(args)

    def test_dhcp_build(self):
        self.fw.build["ip"] = "dhcp"
        self.fw.boot()
        self.assertEqual((self.fw.status()["ip"], self.fw.status()["ip_mode"]),
                         (HUB_DHCP_LEASE, "dhcp"))


class RemovedActionsTests(unittest.TestCase):
    def setUp(self):
        self.h = Harness()
        self.fw = self.h.fws["/dev/fake0"]

    def tearDown(self):
        self.h.close()

    def test_config_and_reboot_actions_are_gone(self):
        names = set(self.h.plugin.actions())
        self.assertFalse({"config", "reboot"} & names, names)
        for action in ("config", "reboot"):
            code, body = self.h.call("POST", "/jobs", {"device": self.fw.mac,
                                                       "action": action, "params": {}})
            self.assertEqual((code, body["code"]), (404, "unknown_action"), (action, body))
        self.assertFalse(any(" config " in ln or ln.endswith(" reboot")
                             for ln in self.fw.received), self.fw.received)

    def test_factory_reset_keeps_the_build_values(self):
        job = self.h.run("factory-reset")
        self.assertEqual(job["state"], "passed", job)
        self.assertEqual(job["result"]["status"]["ip"], "192.168.125.20")


class FakeHubTests(unittest.TestCase):
    def test_hardware_only_actions_are_unsupported(self):
        h = Harness(fake_hub="on", ports=())
        try:
            for action, params in [("flash", {"ip": "192.168.125.30"})]:
                job = h.run(action, params, device="tshub-fake")
                self.assertEqual(job["state"], "error", (action, job))
                self.assertEqual(job["error"]["code"], "unsupported", (action, job))
            code, body = h.call("GET", "/config")
            self.assertEqual((code, body["boards"]), (200, []))
        finally:
            h.close()


class BuildFlashTests(unittest.TestCase):
    """`flash` without firmware_dir: chip-id, nix build of firmware/, flash."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.state = os.path.join(self.tmp, "state")
        self.esptool_log = os.path.join(self.tmp, "esptool.log")
        self.nix_log = os.path.join(self.tmp, "nix.log")
        self.env = {
            "ESPTOOL": f"{sys.executable} {os.path.join(HERE, 'fake_esptool.py')}",
            "FAKE_ESPTOOL_LOG": self.esptool_log,
            "ESP32_NIX": f"{sys.executable} {os.path.join(HERE, 'fake_nix.py')}",
            "FAKE_NIX_LOG": self.nix_log,
        }
        os.environ.update(self.env)
        for k in ("FAKE_ESPTOOL_RC", "FAKE_ESPTOOL_CHIP", "FAKE_NIX_RC"):
            os.environ.pop(k, None)
        self.h = Harness(state_dir=self.state)
        self.fw = self.h.fws["/dev/fake0"]

    def tearDown(self):
        self.h.close()
        for k in list(self.env) + ["FAKE_ESPTOOL_RC", "FAKE_ESPTOOL_CHIP", "FAKE_NIX_RC"]:
            os.environ.pop(k, None)

    def nix_runs(self):
        if not os.path.isfile(self.nix_log):
            return []
        with open(self.nix_log) as f:
            return [json.loads(line) for line in f if line.strip()]

    def esptool_runs(self):
        with open(self.esptool_log) as f:
            return [json.loads(line) for line in f if line.strip()]

    def stored_file(self):
        with open(os.path.join(self.state, "build_defaults.json")) as f:
            return json.load(f)

    def test_builds_with_params_over_stored_over_kconfig(self):
        self.h.plugin.stored.store(dict(dc.kconfig_defaults(KCONFIG), wifi_ssid="HoneyPot",
                                        wifi_password=PASSWORD, dns=""))
        job = self.h.run("flash", {"ip": "192.168.125.30"}, timeout_ms=60000)
        self.assertEqual(job["state"], "passed", job)
        (run,) = self.nix_runs()
        self.assertEqual((run["target"], run["variant"]), ("c3", "release-test"))
        self.assertEqual(run["env"], {
            "SERVER_WIFI_SSID": "HoneyPot", "SERVER_WIFI_PASSWORD": PASSWORD,
            "SERVER_STATIC_IP": "192.168.125.30", "SERVER_STATIC_NETMASK": "255.255.255.0",
            "SERVER_STATIC_GATEWAY": "192.168.125.1", "SERVER_STATIC_DNS": "192.168.125.1"})
        out_link = os.path.join(self.state, "builds", "firmware-c3-release-test")
        self.assertEqual(run["argv"][run["argv"].index("--out-link") + 1], out_link)
        self.assertEqual(run["argv"][-1], "path:" + os.path.join(REPO, "firmware")
                         + "#firmware-c3-release-test")
        chip_id, write = self.esptool_runs()
        self.assertIn("chip-id", chip_id)
        self.assertIn("write_flash", write)
        self.assertIn(os.path.join(out_link, "build", "esp32_server.bin"), write)
        r = job["result"]
        self.assertEqual(r["firmware_dir"], os.path.join(out_link, "build"))
        self.assertEqual(r["build"]["settings"], {
            "wifi_ssid": "HoneyPot", "ip": "192.168.125.30", "netmask": "255.255.255.0",
            "gateway": "192.168.125.1", "dns": "", "password_set": True})
        self.assertEqual(r["build"]["chip"], "ESP32-C3")
        self.assertIn("status", r)  # waited for the ready line (release-test)
        self.assertNotIn(PASSWORD, job_text(job))
        self.assertEqual(self.h.plugin.boards()[0].model, "ESP32-C3")
        # passed: the flashed values are the stored values now
        self.assertIs(r["stored"], True)
        self.assertEqual(self.stored_file(), {
            "wifi_ssid": "HoneyPot", "wifi_password": PASSWORD, "ip": "192.168.125.30",
            "netmask": "255.255.255.0", "gateway": "192.168.125.1", "dns": ""})
        path = os.path.join(self.state, "build_defaults.json")
        self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)

    def test_first_flash_stores_all_six_from_kconfig_and_params(self):
        self.assertFalse(os.path.exists(os.path.join(self.state, "build_defaults.json")))
        job = self.h.run("flash", {"wifi_ssid": "HoneyPot", "wifi_password": PASSWORD},
                         timeout_ms=60000)
        self.assertEqual(job["state"], "passed", job)
        self.assertEqual(self.stored_file(), dict(dc.kconfig_defaults(KCONFIG),
                                                  wifi_ssid="HoneyPot",
                                                  wifi_password=PASSWORD))

    def test_left_out_password_is_the_stored_one(self):
        job = self.h.run("flash", {"wifi_ssid": "HoneyPot", "wifi_password": PASSWORD},
                         timeout_ms=60000)
        self.assertEqual(job["state"], "passed", job)
        # next flash: other ip, no password -> the password last flashed
        job = self.h.run("flash", {"ip": "192.168.125.31"}, timeout_ms=60000)
        self.assertEqual(job["state"], "passed", job)
        second = self.nix_runs()[1]["env"]
        self.assertEqual((second["SERVER_WIFI_PASSWORD"], second["SERVER_WIFI_SSID"],
                          second["SERVER_STATIC_IP"]), (PASSWORD, "HoneyPot", "192.168.125.31"))
        self.assertEqual(self.stored_file()["ip"], "192.168.125.31")
        self.assertEqual(self.stored_file()["wifi_password"], PASSWORD)
        # a null password is "left out" too
        job = self.h.run("flash", {"wifi_password": None}, timeout_ms=60000)
        self.assertEqual(job["state"], "passed", job)
        self.assertEqual(self.nix_runs()[2]["env"]["SERVER_WIFI_PASSWORD"], PASSWORD)

    def test_empty_password_is_an_open_network(self):
        self.h.plugin.stored.store(dict(dc.kconfig_defaults(KCONFIG), wifi_ssid="HoneyPot",
                                        wifi_password=PASSWORD))
        job = self.h.run("flash", {"wifi_password": ""}, timeout_ms=60000)
        self.assertEqual(job["state"], "passed", job)
        self.assertEqual(self.nix_runs()[0]["env"]["SERVER_WIFI_PASSWORD"], "")
        self.assertEqual(self.stored_file()["wifi_password"], "")
        self.assertEqual(self.stored_file()["wifi_ssid"], "HoneyPot")

    def test_failed_flash_stores_nothing(self):
        self.h.plugin.stored.store(dict(dc.kconfig_defaults(KCONFIG), wifi_ssid="Old"))
        os.environ["FAKE_NIX_RC"] = "1"
        job = self.h.run("flash", {"wifi_ssid": "New"}, timeout_ms=60000)
        self.assertEqual(job["state"], "error")
        self.assertEqual(self.stored_file()["wifi_ssid"], "Old")
        os.environ.pop("FAKE_NIX_RC")
        os.environ["FAKE_ESPTOOL_RC"] = "2"
        job = self.h.run("flash", {"wifi_ssid": "New"}, timeout_ms=60000)
        self.assertNotEqual(job["state"], "passed", job)
        self.assertEqual(self.stored_file()["wifi_ssid"], "Old")

    def test_password_param_is_redacted(self):
        job = self.h.run("flash", {"wifi_password": PASSWORD}, timeout_ms=60000)
        self.assertEqual(job["state"], "passed", job)
        self.assertEqual(job["params"]["wifi_password"], "***")
        self.assertNotIn(PASSWORD, job_text(job))
        self.assertEqual(self.nix_runs()[0]["env"]["SERVER_WIFI_PASSWORD"], PASSWORD)

    def test_classic_esp32_and_release_variant(self):
        os.environ["FAKE_ESPTOOL_CHIP"] = "ESP32-D0WD-V3 (revision v3.0)"
        job = self.h.run("flash", {"variant": "release", "ip": "dhcp"}, timeout_ms=60000)
        self.assertEqual(job["state"], "passed", job)
        run = self.nix_runs()[0]
        self.assertEqual((run["target"], run["variant"]), ("esp32", "release"))
        self.assertEqual(run["env"]["SERVER_STATIC_IP"], "dhcp")
        self.assertNotIn("status", job["result"])  # release: no MT control, no ready wait

    def test_unsupported_chip(self):
        os.environ["FAKE_ESPTOOL_CHIP"] = "ESP32-S3 (QFN56) (revision v0.2)"
        job = self.h.run("flash", {}, timeout_ms=60000)
        self.assertEqual(job["state"], "error")
        self.assertEqual(job["error"]["code"], "unsupported_chip")
        self.assertEqual(self.nix_runs(), [])

    def test_build_failure_reports_the_last_40_lines(self):
        os.environ["FAKE_NIX_RC"] = "1"
        job = self.h.run("flash", {}, timeout_ms=60000)
        self.assertEqual(job["state"], "error")
        self.assertEqual(job["error"]["code"], "build_failed")
        msg = job["error"]["message"]
        self.assertIn("builder for", msg)
        self.assertIn("build line 59", msg)
        self.assertNotIn("build line 20\n", msg)
        self.assertEqual(len(msg.splitlines()), 1 + 40)
        self.assertEqual(len(self.esptool_runs()), 1)  # chip-id only, nothing flashed

    def test_no_nix_is_build_unavailable(self):
        os.environ["ESP32_NIX"] = "/nonexistent/bin/nix"
        job = self.h.run("flash", {}, timeout_ms=60000)
        self.assertEqual(job["state"], "error")
        self.assertEqual(job["error"]["code"], "build_unavailable")

    def test_bad_setting_is_bad_request(self):
        job = self.h.run("flash", {"netmask": "255.0.255.0"}, timeout_ms=60000)
        self.assertEqual(job["state"], "error")
        self.assertEqual(job["error"]["code"], "bad_request")
        self.assertTrue(job["error"]["message"].startswith("netmask: "))
        self.assertEqual(self.nix_runs(), [])

    def test_settings_need_the_bundled_build(self):
        build = make_result_build(self.tmp)
        job = self.h.run("flash", {"firmware_dir": build, "ip": "192.168.125.30"})
        self.assertEqual(job["state"], "error")
        self.assertEqual(job["error"]["code"], "bad_request")
        job = self.h.run("flash", {"firmware_dir": build})
        self.assertEqual(job["state"], "passed", job)
        self.assertNotIn("build", job["result"])
        # a firmware_dir flash (test steps) never touches the stored values
        self.assertNotIn("stored", job["result"])
        self.assertFalse(os.path.exists(os.path.join(self.state, "build_defaults.json")))


class ConfigHttpTests(unittest.TestCase):
    def setUp(self):
        self.state = tempfile.mkdtemp()
        self.h = Harness(state_dir=self.state, ports=("/dev/fake0", "/dev/fake1"),
                         protos=(4, 2))

    def tearDown(self):
        self.h.close()

    def test_get_config(self):
        self.h.fws["/dev/fake0"].build["ip"] = "192.168.125.30"
        code, body = self.h.call("GET", "/config")
        self.assertEqual(code, 200, body)
        self.assertEqual(sorted(body), ["boards", "device_config", "settings", "variants"])
        self.assertIs(body["device_config"], True)
        self.assertEqual(body["settings"], list(dc.SETTINGS))
        self.assertEqual(body["variants"], ["release-test", "release"])
        boards = {b["mac"]: b for b in body["boards"]}
        self.assertEqual(len(boards), 2)
        b0 = boards["7c:df:a1:a4:8f:00"]
        self.assertEqual(sorted(b0), sorted(["mac", "device", "chip", "port", "fake",
                                             "config", "password_set", "error"]))
        self.assertEqual(b0["config"], {"wifi_ssid": "Home", "ip": "192.168.125.30",
                                        "netmask": "255.255.255.0",
                                        "gateway": "192.168.125.1", "dns": "192.168.125.9"})
        self.assertEqual((b0["password_set"], b0["error"]), (True, None))
        self.assertEqual((b0["port"], b0["fake"], b0["chip"], b0["device"]),
                         ("/dev/fake0", False, None, "tshub-a48f00"))
        b1 = boards["7c:df:a1:a4:8f:01"]
        self.assertEqual(sorted(b1), sorted(b0))
        self.assertEqual((b1["config"], b1["password_set"], b1["error"]),
                         (None, None, "proto_too_old"))
        self.assertNotIn("secret123", json.dumps(body))

    def test_proto3_board_still_reads(self):
        """A board on the proto 3 firmware answers `config get` with extra keys;
        only the contract's keys come through."""
        fw = self.h.fws["/dev/fake0"]
        orig = fw.config_get
        fw.config_get = lambda: dict(orig(), build={"ip": "x"}, board=["ip"],
                                     pending_reboot=True)
        code, body = self.h.call("GET", "/config")
        self.assertEqual(code, 200)
        b0 = [b for b in body["boards"] if b["mac"] == "7c:df:a1:a4:8f:00"][0]
        self.assertEqual(sorted(b0["config"]), sorted(dc.READABLE))
        for k in ("build", "board", "pending_reboot"):
            self.assertNotIn(k, b0)

    def test_stored_values_are_not_in_get_config(self):
        self.h.plugin.stored.store(dict(dc.kconfig_defaults(KCONFIG), wifi_ssid="Stored",
                                        wifi_password=PASSWORD))
        code, body = self.h.call("GET", "/config")
        self.assertEqual(code, 200)
        self.assertNotIn("build_defaults", body)
        self.assertNotIn(PASSWORD, json.dumps(body))
        self.assertNotIn("Stored", json.dumps(body))

    def test_a_board_with_a_running_job_is_busy_and_not_queried(self):
        b0 = [b for b in self.h.plugin.boards() if b.mac == "7c:df:a1:a4:8f:00"][0]
        with self.h.server.jobs._cond:
            self.h.server.jobs._busy[b0.id] = "job-x"
        try:
            code, body = self.h.call("GET", "/config")
        finally:
            with self.h.server.jobs._cond:
                del self.h.server.jobs._busy[b0.id]
        self.assertEqual(code, 200)
        e0 = [b for b in body["boards"] if b["mac"] == "7c:df:a1:a4:8f:00"][0]
        self.assertEqual((e0["config"], e0["error"]), (None, "busy"))

    def test_a_silent_board_is_no_answer(self):
        self.h.fws["/dev/fake0"].silent = True
        code, body = self.h.call("GET", "/config")
        self.assertEqual(code, 200)
        b0 = [b for b in body["boards"] if b["mac"] == "7c:df:a1:a4:8f:00"][0]
        self.assertEqual((b0["config"], b0["password_set"], b0["error"]),
                         (None, None, "no_answer"))

    def test_post_is_method_not_allowed(self):
        for body in ({"build_defaults": {"ip": "dhcp"}}, {}, None):
            code, r = self.h.call("POST", "/config", body)
            self.assertEqual(code, 405, (body, r))
            self.assertEqual((r["error"], r["code"]), ("method_not_allowed",
                                                       "method_not_allowed"))
        self.assertFalse(os.path.exists(os.path.join(self.state, "build_defaults.json")))
        # the connection still works afterwards
        code, r = self.h.call("GET", "/config")
        self.assertEqual(code, 200)

    def test_config_needs_the_token(self):
        self.h.close()
        self.h = Harness(token="t" * 20, state_dir=self.state)
        code, r = self.h.call("GET", "/config", headers={"X-Plugin-Token": "wrong"})
        self.assertEqual(code, 401)
        code, r = self.h.call("POST", "/config", {}, headers={"X-Plugin-Token": "wrong"})
        self.assertEqual(code, 401)
        code, r = self.h.call("GET", "/config")
        self.assertEqual(code, 200)


class StoredSettingsTests(unittest.TestCase):
    def setUp(self):
        self.state = os.path.join(tempfile.mkdtemp(), "state")
        self.st = dc.StoredSettings(self.state, KCONFIG)

    def test_empty_is_kconfig(self):
        self.assertEqual(self.st.saved(), {})
        self.assertEqual(self.st.effective(), dc.kconfig_defaults(KCONFIG))

    def test_store_needs_all_six_valid(self):
        full = dict(dc.kconfig_defaults(KCONFIG), wifi_password=PASSWORD)
        with self.assertRaisesRegex(ValueError, "^dns: missing"):
            self.st.store({k: v for k, v in full.items() if k != "dns"})
        with self.assertRaisesRegex(ValueError, "^ip: bad ip"):
            self.st.store(dict(full, ip="1.2.3"))
        self.assertFalse(os.path.exists(self.st.path))
        self.st.store(full)
        self.assertEqual(self.st.saved(), full)
        self.assertEqual(stat.S_IMODE(os.stat(self.st.path).st_mode), 0o600)

    def test_old_partial_build_defaults_file_still_reads(self):
        """A build_defaults.json saved by the old POST /config (some keys only)."""
        os.makedirs(self.state)
        with open(self.st.path, "w") as f:
            json.dump({"wifi_ssid": "HoneyPot", "ip": "bad"}, f)
        eff = self.st.effective()
        self.assertEqual((eff["wifi_ssid"], eff["ip"]), ("HoneyPot", "192.168.125.20"))


class ActionsDocTests(unittest.TestCase):
    """ACTIONS.md lists every action and param _build_actions() has."""

    def test_actions_md_in_step(self):
        h = Harness()
        try:
            with open(os.path.join(REPO, "ACTIONS.md")) as f:
                doc = f.read()
            for name, action in h.plugin.actions().items():
                self.assertTrue(f"| `{name}` |" in doc, name)
                for param in action.params:
                    self.assertTrue(f"`{param}`" in doc, (name, param))
        finally:
            h.close()


if __name__ == "__main__":
    unittest.main()
