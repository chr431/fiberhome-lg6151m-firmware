"""Host tests for tools/devkit/dhcpv6_probe.py: the packet, not the network."""
from __future__ import annotations

import struct
import unittest

from tools.devkit import dhcpv6_probe as probe


class BuildTest(unittest.TestCase):
    def test_information_request_carries_a_client_id_and_a_dns_request(self):
        duid = probe.build_duid_ll(bytes.fromhex("0200000000aa"))
        msg = probe.build_information_request(0x010203, duid)
        self.assertEqual(msg[0], probe.MSG_INFORMATION_REQUEST)
        self.assertEqual(int.from_bytes(msg[1:4], "big"), 0x010203)
        opts = probe.parse_options(msg[4:])
        self.assertEqual(opts[probe.OPT_CLIENT_ID][0], b"\x00\x03\x00\x01\x02\x00\x00\x00\x00\xaa")
        self.assertEqual(opts[probe.OPT_REQUEST_OPTIONS][0], struct.pack("!H", probe.OPT_DNS_SERVERS))

    def test_a_duid_ll_is_type_hardware_address(self):
        self.assertEqual(probe.build_duid_ll(b"\x02\x00\x00\x00\x00\xaa")[:4], b"\x00\x03\x00\x01")

    def test_the_transaction_id_is_three_octets(self):
        with self.assertRaises(ValueError):
            probe.build_information_request(0x1000000, probe.build_duid_ll(b"\x02" * 6))

    def test_a_bad_duid_mac_is_refused(self):
        with self.assertRaises(ValueError):
            probe.mac_bytes("02:00:00")


class ParseTest(unittest.TestCase):
    def _reply(self, msg_type=probe.MSG_REPLY, dns=("fd00:9::1",), extra=b""):
        body = probe.enc_option(probe.OPT_SERVER_ID, b"\x00\x03\x00\x01\x02\x00\x00\x00\x00\xbb")
        body += b"".join(probe.enc_option(probe.OPT_DNS_SERVERS, bytes(__import__("ipaddress").IPv6Address(a).packed)) for a in dns)
        body += extra
        return bytes([msg_type]) + (0x0A0B0C).to_bytes(3, "big") + body

    def test_a_reply_yields_its_dns_servers(self):
        got = probe.parse_reply(self._reply(dns=("fd00:9::1", "2001:db8::53")))
        self.assertTrue(got["is_reply"])
        self.assertEqual(got["xid"], "0x0a0b0c")
        self.assertEqual(got["dns_servers"], ["fd00:9::1", "2001:db8::53"])
        self.assertIsNone(got["status"])

    def test_a_solicit_is_not_a_reply(self):
        got = probe.parse_reply(self._reply(msg_type=1))
        self.assertFalse(got["is_reply"])

    def test_a_status_code_is_decoded(self):
        extra = probe.enc_option(probe.OPT_STATUS_CODE, struct.pack("!H", 2) + b"no addresses")
        got = probe.parse_reply(self._reply(extra=extra))
        self.assertEqual(got["status"]["code"], 2)
        self.assertEqual(got["status"]["message"], "no addresses")

    def test_a_truncated_option_is_an_error_not_an_empty_answer(self):
        with self.assertRaises(ValueError):
            probe.parse_reply(b"\x07\x00\x00\x01\x00\x17\x00\x10\xfd")
        with self.assertRaises(ValueError):
            probe.parse_reply(b"\x07\x00")

    def test_a_domain_list_is_decoded(self):
        self.assertEqual(probe.decode_names(b"\x03lan\x00"), ["lan"])
        self.assertEqual(probe.decode_names(b"\x03lan\x00\x07example\x00"), ["lan", "example"])


if __name__ == "__main__":
    unittest.main()
