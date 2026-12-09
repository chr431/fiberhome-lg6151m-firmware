"""Host unit tests for the uplink runner's broker (ADR-0054, section 9).

A plugin never opens a socket: it asks, and the broker sends. The first suite
runs tests/unit/c/run_pluginbroker_tests.sh and requires zero failures: a URL
is taken apart or refused by name; every address the destination rule refuses
is refused with its reason, read from the network model and never copied into
the runner; a resolver's answer is parsed - CNAMEs, an IPv4 address in its
IPv6-mapped form, IPv6 only, malformed; a request is rendered as the broker
writes it, with the headers that are its own refused when the plugin wrote
them; a response is parsed by the byte - chunked, cut, malformed, a redirect -
and an answer becomes one record, cut where the record ends. An EAPOL frame
is the runner's to build and to judge (section 9.3): its header is never the
plugin's, a short frame is padded, a frame to another address or with a body
over 1500 bytes is not passed, and the padding of the wire is not the body.

The second suite runs tests/unit/c/run_pluginbroker_net_tests.sh: the half
that speaks, against a network of the suite's own making - the real runner,
the shipped Lua host in its sandbox, and a namespace with a resolver, an HTTP
server, an HTTPS server and a state bus on its loopback. A request goes over
the link's device to the address that was checked, with the name as Host and
as SNI; the clock rule; a certificate verified against the trust store, or
named by its digest when the manifest asks for an unverified request; the
request budget; and no form of the secret in a word the runner writes, though
the wire carried it. On a wire the network makes too, with an authenticator of
the suite's on the far end, an EAPOL exchange goes each way: the first frame to
the group address and a reply to where the frame came from; the runner's own
frames and the frames a supplicant must not be given are waited past; a wait
that ends with nothing spends no frame; and the capability's refusals by name.
"""
import unittest

from _c_suite import CSuite, need


class PluginBrokerTest(CSuite):
    def test_the_broker_judges(self):
        # The broker links OpenSSL for its TLS: the suite names the need, and
        # skips on a venue without it - here, and in itself.
        if not need("openssl"):
            self.skipTest("the venue has no OpenSSL for the broker (need: openssl)")
        self.assert_suite_or_skip("tests/unit/c/run_pluginbroker_tests.sh", "test_pluginbroker: ")

    def test_the_broker_speaks(self):
        # A link of the suite's own is a network namespace, and the plugin runs
        # in the sandbox: what the confinement suite needs, this needs, with
        # the broker's OpenSSL.
        if not need("sandbox"):
            self.skipTest("the venue cannot build the plugin sandbox (need: sandbox)")
        if not need("lua"):
            self.skipTest("the venue has no Lua 5.4 for the shipped host (need: lua)")
        if not need("openssl"):
            self.skipTest("the venue has no OpenSSL for the broker (need: openssl)")
        self.assert_suite_or_skip("tests/unit/c/run_pluginbroker_net_tests.sh",
                                  "test_pluginbroker_net: ")


if __name__ == "__main__":
    unittest.main()
