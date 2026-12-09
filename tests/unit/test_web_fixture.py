#!/usr/bin/env python3
"""Unit tests for tests/unit/web_fixture.py (the SPA's host venue).

The venue is not a test of the product; it is a *venue*, and the thing worth
testing is that it still serves the bundle and the routes the pages ask for. A
venue that has drifted is worse than no venue: it renders a page against data
the daemon would never send, and the screenshot looks fine. So the routes are
checked, and so is the one domain whose writes the venue answers in sequence -
the wired link's (ADR-0055): a page walked against the venue is walked against
the engine's contract, or it is walked against nothing.
"""
from __future__ import annotations

import json
import sys
import unittest
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from tests.unit.web_fixture import WEB, Fixture, Handler  # noqa: E402

# An address half that moves the link off DHCP (RFC 5737 documentation space).
STATIC = {"mode": "static", "address": "203.0.113.28", "prefix": 25,
          "gateway": "203.0.113.126", "metric": 100}
DHCP = {"mode": "dhcp", "metric": 100}


class VenueTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.box = Fixture().__enter__()

    @classmethod
    def tearDownClass(cls) -> None:
        cls.box.__exit__(None, None, None)

    def get(self, path: str) -> tuple[int, str, bytes]:
        with urllib.request.urlopen(self.box.url.rstrip("/") + path) as res:
            return res.status, res.headers.get("Content-Type", ""), res.read()

    def json_of(self, path: str) -> dict:
        return json.loads(self.get(path)[2])

    def setUp(self) -> None:
        Handler.reset()         # the link's writes move the venue; each test starts from DHCP

    def write(self, path: str, body, method: str = "POST") -> tuple[int, dict]:
        req = urllib.request.Request(
            self.box.url.rstrip("/") + path,
            data=None if body is None else json.dumps(body).encode("utf-8"),
            headers={"Content-Type": "application/json"}, method=method)
        try:
            with urllib.request.urlopen(req) as res:
                return res.status, json.loads(res.read() or b"{}")
        except urllib.error.HTTPError as caught:
            return caught.code, json.loads(caught.read() or b"{}")

    def save_link(self, address: dict, login: dict) -> tuple[int, dict]:
        body = {"schema": "v5.control.v1", "version": 1,
                "data": {"links": {"wan": {"enable": True, "address": address, "login": login}}}}
        return self.write("/api/v1/control/uplink", body)

    def test_the_document_and_the_locale_layer_are_served(self) -> None:
        status, ctype, body = self.get("/")
        self.assertEqual(status, 200)
        self.assertIn("text/html", ctype)
        self.assertIn(b"data-i18n", body)
        for name in ("en", "zh-Hans"):
            status, ctype, _ = self.get("/i18n/" + name + ".js")
            self.assertEqual(status, 200)
            self.assertIn("javascript", ctype)

    def test_the_csp_is_the_daemons(self) -> None:
        with urllib.request.urlopen(self.box.url) as res:
            self.assertIn("script-src 'self'", res.headers.get("Content-Security-Policy", ""))

    def test_every_page_module_is_served(self) -> None:
        for page in sorted((WEB / "pages").glob("*.js")):
            self.assertEqual(self.get("/pages/" + page.name)[0], 200, page.name)

    def test_the_snapshot_has_the_fields_the_shell_reads(self) -> None:
        body = self.json_of("/api/v1/snapshot")
        for key in ("csrf", "now_ms", "freshness", "state", "health", "services", "web", "release"):
            self.assertIn(key, body)
        self.assertIn("facts", body["state"]["doc"])
        self.assertIn("checks", body["health"]["doc"])
        self.assertIn("version", body["release"])

    def test_the_envelopes_are_the_bodys(self) -> None:
        # api.call() hands a page {status, data}: a body nested inside "data"
        # would render an empty table and look like a device with no data.
        self.assertIn("model", self.json_of("/api/v1/dhcp"))
        self.assertIn("doc", self.json_of("/api/v1/forwards"))
        self.assertIn("status", self.json_of("/api/v1/net"))
        self.assertIn("rows", self.json_of("/api/v1/incidents"))
        self.assertIn("files", self.json_of("/api/v1/logs"))
        self.assertIn("keys", self.json_of("/api/v1/config"))
        qos = self.json_of("/api/v1/control/qos")
        self.assertEqual(qos["data"]["schema"], "v5.qos.v1")
        self.assertEqual(qos["live"]["state"]["devices"][0]["state"], "shaped")
        wifi = self.json_of("/api/v1/control/wifi")
        self.assertIs(wifi["live"]["psk_set"], True)
        self.assertIs(wifi["live"]["guest_psk_set"], True)
        self.assertNotIn("psk_set", wifi["data"])

    def test_the_link_view_holds_what_the_card_reads_and_no_password(self) -> None:
        # Members as src/v5webd/v5webd.c (uplink_view) sends them: a member the
        # venue invented would render a page the box cannot fill.
        view = self.json_of("/api/v1/control/uplink")
        self.assertEqual(view["name"], "uplink")
        self.assertEqual(sorted(view["data"]["links"]["wan"]), ["address", "enable", "login"])
        self.assertEqual(view["defaults"]["links"]["wan"]["address"], {"mode": "none"})
        self.assertEqual(view["live"]["state"], "ok")
        packages = view["plugins"]["plugins"]
        types = {f["type"] for f in packages[0]["fields"]}
        self.assertTrue({"string", "password", "integer", "boolean", "enum"} <= types, types)
        self.assertEqual(len(types), 6)        # ... and one the page does not know
        self.assertEqual((packages[1]["ok"], "reason" in packages[1]), (False, True))
        self.assertEqual(view["secrets"], {"portal-demo": {"password": True}})
        self.assertNotIn("password", view["data"]["links"]["wan"]["login"]["settings"])
        self.assertNotIn("trial", view)

    def test_a_moved_address_is_a_trial_and_a_standing_one_refuses_writes(self) -> None:
        status, body = self.save_link(STATIC, {"mode": "none"})
        self.assertEqual((status, body["tentative"], body["changed"]), (200, True, ["address"]))
        view = self.json_of("/api/v1/control/uplink")
        self.assertEqual(view["trial"]["on_trial"]["mode"], "static")
        self.assertEqual(view["trial"]["previous"], DHCP)
        self.assertGreater(view["trial"]["confirm_by_s"], 0)
        for method, body in (("POST", {"data": {"links": {"wan": {"address": STATIC}}}}), ("DELETE", None)):
            with self.subTest(method=method):
                status, answer = self.write("/api/v1/control/uplink", body, method)
                self.assertEqual((status, answer["error"]["code"]), (409, "pending"))
        status, answer = self.write("/api/v1/control/uplink/confirm", {"keep": True})
        self.assertEqual((status, answer["kept"]), (200, True))
        view = self.json_of("/api/v1/control/uplink")
        self.assertNotIn("trial", view)
        self.assertEqual(view["data"]["links"]["wan"]["address"], STATIC)

    def test_an_undo_is_a_job_and_the_previous_document_comes_back(self) -> None:
        self.save_link(STATIC, {"mode": "none"})
        status, answer = self.write("/api/v1/control/uplink/confirm", {"keep": False})
        self.assertEqual((status, answer["undoing"]), (202, True))
        # On its way: the record stands, with nothing left to confirm.
        self.assertEqual(self.json_of("/api/v1/control/uplink")["trial"]["confirm_by_s"], 0)
        view = self.json_of("/api/v1/control/uplink")
        self.assertNotIn("trial", view)
        self.assertEqual(view["data"]["links"]["wan"]["address"], DHCP)
        self.assertTrue(view["last"]["reverted"])

    def test_a_write_that_moves_no_address_is_applied_and_needs_no_confirm(self) -> None:
        login = {"mode": "plugin", "plugin": "portal-demo", "interval_s": 600, "settings": {"username": "bob"}}
        status, body = self.save_link(DHCP, login)
        self.assertEqual((status, body["applied"], body.get("tentative")), (200, True, None))
        self.assertNotIn("trial", self.json_of("/api/v1/control/uplink"))
        status, answer = self.write("/api/v1/control/uplink/confirm", {"keep": True})
        self.assertEqual((status, answer["error"]["code"]), (409, "no_trial"))

    def test_the_document_is_kept_in_its_owner_form_and_the_same_one_is_unchanged(self) -> None:
        # The box stores what v5uplink writes back, never what the page typed: a
        # metric appears with an address, a cadence with a login - and a second
        # save of the same document changes nothing.
        login = {"mode": "plugin", "plugin": "portal-demo", "settings": {"username": "bob"}}
        status, body = self.save_link({"mode": "dhcp"}, login)
        self.assertEqual((status, body["applied"]), (200, True))
        wan = self.json_of("/api/v1/control/uplink")["data"]["links"]["wan"]
        self.assertEqual(wan["address"], DHCP)
        self.assertEqual(wan["login"], {"mode": "plugin", "plugin": "portal-demo", "interval_s": 300,
                                        "settings": {"username": "bob"}})
        status, body = self.save_link({"mode": "dhcp"}, login)
        self.assertEqual((status, body["unchanged"], body["applied"]), (200, True, False))

    def test_the_traffic_route_answers_the_chart_shape(self) -> None:
        week = self.json_of("/api/v1/traffic?range=week&by=egress")
        self.assertEqual(week["schema"], "v5.stats.traffic.v1")
        self.assertEqual((week["range"], week["by"]), ("week", "egress"))
        self.assertGreater(len(week["buckets"]), 0)
        self.assertEqual(len(week["series"][0]["up"]), len(week["buckets"]))
        month = self.json_of("/api/v1/traffic?range=month&by=device")
        self.assertEqual((month["range"], month["by"]), ("month", "device"))
        self.assertEqual(month["series"][0]["id"], "192.168.9.100")

    def test_the_ssh_key_route_lists_and_replaces(self) -> None:
        key = ("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIBX0VB2m2snmjOCc7A7A9gOfLj7LXOZDLD+2PVMxxcrz"
               " test@venue")
        status, data = self.write("/api/v1/ssh", {"schema": "v5.ssh.v1", "keys": [key]})
        self.assertEqual(status, 200)
        self.assertEqual(data["keys"], [key])
        self.assertEqual(self.json_of("/api/v1/ssh")["keys"], [key])

    def test_an_unknown_route_is_a_404_with_a_code(self) -> None:
        with self.assertRaises(urllib.error.HTTPError) as caught:
            self.get("/api/v1/nothing")
        self.assertEqual(caught.exception.code, 404)


if __name__ == "__main__":
    unittest.main()
