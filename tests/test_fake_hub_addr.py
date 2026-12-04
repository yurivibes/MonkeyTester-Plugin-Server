"""The fake server's address is hard-coded (FAKE_HUB_DEFAULT_ADDR), not DHCP-detected."""

import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

import fake_hub  # noqa: E402


class FakeHubAddressTests(unittest.TestCase):
    def test_default_is_the_hard_coded_address(self):
        self.assertEqual(fake_hub.FAKE_HUB_DEFAULT_ADDR, "192.168.125.20")
        self.assertEqual(fake_hub.FakeHub().address, "192.168.125.20")

    def test_explicit_address_wins(self):
        self.assertEqual(fake_hub.FakeHub(address="10.0.0.5").address, "10.0.0.5")


if __name__ == "__main__":
    unittest.main()
