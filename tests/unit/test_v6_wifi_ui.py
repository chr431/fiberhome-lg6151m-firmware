"""Unit and static-invariant tests for V6 SSID-centric Wi-Fi & MLO UI."""
from __future__ import annotations

import json
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LUCI_FEED = ROOT / "openwrt" / "feed" / "luci-app-lg6151m"
WIFI_MODEL = LUCI_FEED / "htdocs" / "luci-static" / "resources" / "lg6151m" / "wifi_model.js"
WIFI_VIEW = LUCI_FEED / "htdocs" / "luci-static" / "resources" / "view" / "lg6151m" / "wifi.js"
MAKEFILE = LUCI_FEED / "Makefile"
NAV_MENU = LUCI_FEED / "root" / "usr" / "share" / "luci" / "menu.d" / "zz-lg6151m-nav.json"
APP_MENU = LUCI_FEED / "root" / "usr" / "share" / "luci" / "menu.d" / "luci-app-lg6151m.json"
ACL_FILE = LUCI_FEED / "root" / "usr" / "share" / "rpcd" / "acl.d" / "luci-app-lg6151m.json"
PO_FILE = LUCI_FEED / "po" / "zh_Hans" / "lg6151m.po"
OVERLAY_TSV = ROOT / "openwrt" / "target" / "overlay.tsv"
NETWORK_PATCH = ROOT / "openwrt" / "target" / "luci" / "network-js-multi-radio.patch"

SECURE_CONTEXT_RE = re.compile(
    r"\b(?:navigator\.clipboard|crypto\.subtle|navigator\.serviceWorker|showOpenFilePicker)\b"
)
HUNK_RE = re.compile(r"^@@ -\d+(?:,\d+)? \+\d+(?:,\d+)? @@")


def _strip_js_comments_and_strings(text: str) -> str:
    """Strip JS comments and string/template literals for basic delimiter checks."""
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                i += 1
            i += 2
            continue
        if ch in ("'", '"', "`"):
            quote = ch
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == quote:
                    i += 1
                    break
                i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _check_balanced(text: str) -> list[str]:
    pairs = {"(": ")", "[": "]", "{": "}"}
    closing = {v: k for k, v in pairs.items()}
    stack: list[str] = []
    for ch in _strip_js_comments_and_strings(text):
        if ch in pairs:
            stack.append(ch)
        elif ch in closing:
            if not stack or stack[-1] != closing[ch]:
                return [f"unmatched closing '{ch}'"]
            stack.pop()
    if stack:
        return [f"unclosed delimiter(s): {''.join(stack)}"]
    return []


def _parse_unified_patch(path: Path) -> tuple[list[str], list[str], int, bool]:
    raw = path.read_bytes()
    has_crlf = b"\r\n" in raw
    lines = raw.decode("utf-8").splitlines()
    from_headers = [ln[6:] for ln in lines if ln.startswith("--- a/")]
    to_headers = [ln[6:] for ln in lines if ln.startswith("+++ b/")]
    hunk_count = sum(1 for ln in lines if HUNK_RE.match(ln))
    return from_headers, to_headers, hunk_count, has_crlf


def _parse_makefile_install_targets(path: Path) -> set[str]:
    targets: set[str] = set()
    for line in path.read_text(encoding="utf-8").splitlines():
        m = re.search(r"\$\(INSTALL_DATA\)\s+\./(\S+)", line)
        if m:
            targets.add(m.group(1))
    return targets


class V6WifiUiTests(unittest.TestCase):
    def test_network_js_patch_registered_after_feeds_install(self) -> None:
        self.assertTrue(NETWORK_PATCH.is_file(), "missing network-js-multi-radio.patch")
        from_h, to_h, hunks, has_crlf = _parse_unified_patch(NETWORK_PATCH)
        expected_target = "feeds/luci/modules/luci-base/htdocs/luci-static/resources/network.js"
        self.assertFalse(has_crlf, "patch file must use LF line endings")
        self.assertEqual(from_h, [expected_target])  # lgt: text-ok patch header names the exact upstream file it patches
        self.assertEqual(to_h, [expected_target])  # lgt: text-ok patch header names the exact upstream file it patches
        self.assertGreaterEqual(hunks, 7, "expected multi-radio hunks across lookup/device/network helpers")
        patch_text = NETWORK_PATCH.read_text(encoding="utf-8")
        self.assertIn("getWifiNetidBySid(wf_if['.name'], dev)", patch_text)  # lgt: text-ok asserts the getDevices() hunk passes the radio argument

        rows = [
            line.split("\t")
            for line in OVERLAY_TSV.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.startswith("#")
        ]
        paths = [r[0] for r in rows]
        self.assertIn("feeds/", paths)
        self.assertIn(expected_target, paths)
        self.assertGreater(paths.index(expected_target), paths.index("feeds/"))

    def test_makefile_installs_wifi_assets(self) -> None:
        installed = _parse_makefile_install_targets(MAKEFILE)
        self.assertIn("htdocs/luci-static/resources/lg6151m/wifi_model.js", installed)
        self.assertIn("htdocs/luci-static/resources/view/lg6151m/wifi.js", installed)

    def test_menu_routing_and_acl_unchanged(self) -> None:
        app_menu = json.loads(APP_MENU.read_text(encoding="utf-8"))
        nav_menu = json.loads(NAV_MENU.read_text(encoding="utf-8"))
        acl = json.loads(ACL_FILE.read_text(encoding="utf-8"))

        self.assertIn("admin/lg6151m/wifi", app_menu)
        self.assertEqual(app_menu["admin/lg6151m/wifi"]["action"]["path"], "lg6151m/wifi")
        self.assertIn("luci-mod-network-config", app_menu["admin/lg6151m/wifi"]["depends"]["acl"])

        self.assertEqual(nav_menu["admin/network/wireless"]["action"]["type"], "alias")
        self.assertEqual(nav_menu["admin/network/wireless"]["action"]["path"], "admin/lg6151m/wifi")
        self.assertEqual(nav_menu["admin/network/wireless-advanced"]["action"]["type"], "view")
        self.assertEqual(nav_menu["admin/network/wireless-advanced"]["action"]["path"], "network/wireless")

        self.assertNotIn("unauthenticated", acl)
        read_methods = acl["luci-app-lg6151m"]["read"]["ubus"]["luci.lg6151m"]
        write_methods = acl["luci-app-lg6151m"]["write"]["ubus"]["luci.lg6151m"]
        self.assertEqual(len(read_methods), 10)
        self.assertEqual(len(write_methods), 11)

    def test_js_syntax_security_and_key_exports(self) -> None:
        for path in (WIFI_MODEL, WIFI_VIEW):
            raw = path.read_bytes()
            self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), f"{path.name} has UTF-8 BOM")
            self.assertFalse(b"\r\n" in raw, f"{path.name} has CRLF")
            text = raw.decode("utf-8")
            self.assertIsNone(SECURE_CONTEXT_RE.search(text), f"{path.name} uses secure-context API")
            self.assertEqual(_check_balanced(text), [], f"{path.name} delimiter imbalance")

        model_funcs = set(re.findall(r"\bfunction\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(", WIFI_MODEL.read_text(encoding="utf-8")))
        required_funcs = {
            "findRadios",
            "detectBandMode",
            "parseFreqList",
            "htmodesForBand",
            "normalizeHtmodeForMode",
            "isDfsWarning",
            "validateChannelWidth",
            "allowedEncryptions",
            "validateDraft",
            "findPeerRedundantIfaces",
            "applyDraft",
            "hasApOnRadio",
            "hasMloOnRadio",
            "filterScanByRadio",
            "detectScanEncryption",
            "validateRelayDraft",
            "applyRelayDraft",
        }
        self.assertEqual(sorted(required_funcs - model_funcs), [])

        view_methods = set(re.findall(r"^\t([A-Za-z_][A-Za-z0-9_]*):\s*function\s*\(", WIFI_VIEW.read_text(encoding="utf-8"), re.M))
        self.assertTrue({"load", "render", "openSsidModal", "openHardwareModal", "buildRelayCard", "openRelayModal", "refreshState"}.issubset(view_methods))
        rpc_pairs = set(re.findall(r"object:\s*'([^']+)',\s*method:\s*'([^']+)'", WIFI_VIEW.read_text(encoding="utf-8")))
        self.assertIn(("luci-rpc", "getWirelessDevices"), rpc_pairs)
        self.assertNotIn(("network.wireless", "status"), rpc_pairs)

    def test_egress_and_uplink_js_clean_and_balanced(self) -> None:
        for rel in (
            "htdocs/luci-static/resources/lg6151m/egress.js",
            "htdocs/luci-static/resources/lg6151m/rpc.js",
            "htdocs/luci-static/resources/view/lg6151m/uplink.js",
            "htdocs/luci-static/resources/view/lg6151m/overview.js",
        ):
            path = LUCI_FEED / rel
            raw = path.read_bytes()
            self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), f"{path.name} has UTF-8 BOM")
            self.assertFalse(b"\r\n" in raw, f"{path.name} has CRLF")
            text = raw.decode("utf-8")
            self.assertIsNone(SECURE_CONTEXT_RE.search(text), f"{path.name} uses secure-context API")
            self.assertEqual(_check_balanced(text), [], f"{path.name} delimiter imbalance")

        egress_exports = set(
            re.findall(
                r"^\t([A-Za-z_][A-Za-z0-9_]*):\s*(?:[A-Za-z_]|function\s*\()",
                (LUCI_FEED / "htdocs" / "luci-static" / "resources" / "lg6151m" / "egress.js").read_text(encoding="utf-8"),
                re.M,
            )
        )
        self.assertEqual(sorted({"getPolicyConfig", "summarizePolicy", "applyPolicy"} - egress_exports), [])
        self.assertEqual(sorted({"buildModeSelect", "applyMode", "detectMode"} & egress_exports), [])
        egress_calls = set(re.findall(r"\begress\.([A-Za-z_][A-Za-z0-9_]*)\s*\(", (LUCI_FEED / "htdocs" / "luci-static" / "resources" / "view" / "lg6151m" / "uplink.js").read_text(encoding="utf-8")))
        self.assertEqual(sorted({"getPolicyConfig", "applyPolicy"} - egress_calls), [])
        self.assertEqual(sorted({"buildModeSelect", "applyMode", "detectMode"} & egress_calls), [])
        overview_calls = set(re.findall(r"\begress\.([A-Za-z_][A-Za-z0-9_]*)\s*\(", (LUCI_FEED / "htdocs" / "luci-static" / "resources" / "view" / "lg6151m" / "overview.js").read_text(encoding="utf-8")))
        self.assertEqual(sorted({"getPolicyConfig", "summarizePolicy"} - overview_calls), [])
        self.assertEqual(sorted({"buildModeSelect", "applyMode", "detectMode"} & overview_calls), [])

        for rel in (
            "htdocs/luci-static/resources/lg6151m/rpc.js",
            "htdocs/luci-static/resources/lg6151m/egress.js",
            "htdocs/luci-static/resources/lg6151m/wifi_model.js",
            "htdocs/luci-static/resources/lg6151m/modem_ui.js",
        ):
            mod_keys = set(re.findall(r"^\t([A-Za-z_][A-Za-z0-9_]*):\s*(?:'__LG_ASSET_REV__'|function\s*\()", (LUCI_FEED / rel).read_text(encoding="utf-8"), re.M))
            self.assertTrue({"ASSET_REV"}.issubset(mod_keys), rel)
        rpc_keys = set(re.findall(r"^\t([A-Za-z_][A-Za-z0-9_]*):\s*function\s*\(", (LUCI_FEED / "htdocs/luci-static/resources/lg6151m/rpc.js").read_text(encoding="utf-8"), re.M))
        self.assertTrue({"assertFresh"}.issubset(rpc_keys))
        mk_targets = set(re.findall(r"^define Package/luci-app-lg6151m(?:/([a-z]+))?$", (LUCI_FEED / "Makefile").read_text(encoding="utf-8"), re.M))
        self.assertIn("postinst", mk_targets)
        self.assertTrue(re.search(r"asset\.rev", (LUCI_FEED / "Makefile").read_text(encoding="utf-8")))

    def test_po_file_clean_and_has_wifi_translations(self) -> None:
        raw = PO_FILE.read_bytes()
        self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), "po file has BOM")
        self.assertFalse(b"\r\n" in raw, "po file has CRLF")
        text = raw.decode("utf-8")

        msgids = re.findall(r'^msgid "((?:\\.|[^"\\])*)"$', text, re.M)
        non_empty = [m for m in msgids if m]
        self.assertEqual(len(non_empty), len(set(non_empty)), "duplicate msgid in lg6151m.po")

        required = {
            "Wireless (Advanced)",
            "Wi-Fi & Radio Settings",
            "2.4G & 5G Dual-Band",
            "2.4G & 5G MLO",
            "2.4 GHz Radio Settings",
            "5 GHz Radio Settings",
            "Enable 802.11k/v Roaming Assist (Recommended)",
            "Advanced LuCI Wireless",
            "Active / Aggregate",
            "Standby (Failover)",
            "Uplink Role & Weight",
            "Configure Uplink & Egress",
            "Failover Active (%s)",
            "Radio Sharing",
            "MLO Shared (auto-follow channel)",
        }
        missing = sorted(required - set(non_empty))
        self.assertEqual(missing, [], f"missing zh_Hans translations: {missing}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
