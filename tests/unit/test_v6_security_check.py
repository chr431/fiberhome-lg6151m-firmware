"""Unit and refusal tests for tools/check/v6_security_check.py (ADR-0064 & ADR-0068)."""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GATE = ROOT / "tools" / "check" / "v6_security_check.py"
BASE_FILES = ROOT / "openwrt" / "feed" / "lg6151m-base-files" / "files"


class V6SecurityCheckTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.feed = self.root / "openwrt" / "feed"
        (self.feed / "lg6151m-base-files" / "files").mkdir(parents=True)
        shutil.copytree(BASE_FILES, self.feed / "lg6151m-base-files" / "files", dirs_exist_ok=True)

    def run_gate(self) -> subprocess.CompletedProcess[str]:
        return subprocess.run([sys.executable, str(GATE), "--root", str(self.root)], capture_output=True, text=True, timeout=15)

    def test_clean_repo_and_venue_pass(self) -> None:
        self.assertEqual(self.run_gate().returncode, 0)
        real_res = subprocess.run([sys.executable, str(GATE)], capture_output=True, text=True, timeout=15)
        self.assertEqual(real_res.returncode, 0, real_res.stderr)

    def test_refuses_public_dns_literal_in_feed(self) -> None:
        mod = self.feed / "lg6151m-modem" / "files"
        mod.mkdir(parents=True)
        (mod / "lg6151m_5g.sh").write_text('proto_add_dns_server "223.5.5.5"\n', encoding="utf-8", newline="\n")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("forbidden public resolver literal '223.5.5.5'", res.stderr)

    def test_refuses_acl_unauthenticated_and_extra_method(self) -> None:
        acl = self.feed / "luci-app-lg6151m" / "root" / "usr" / "share" / "rpcd" / "acl.d" / "luci-app-lg6151m.json"
        acl.parent.mkdir(parents=True)
        acl.write_text('{"unauthenticated": {"read": {"ubus": {"luci.lg6151m": ["slot_status"]}}}}\n', encoding="utf-8")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("unauthenticated", res.stderr)

        acl.write_text('{"luci-app-lg6151m": {"write": {"ubus": {"luci.lg6151m": ["shell_exec"]}}}}\n', encoding="utf-8")
        res2 = self.run_gate()
        self.assertNotEqual(res2.returncode, 0)
        self.assertIn("disallowed luci.lg6151m methods: shell_exec", res2.stderr)

    def test_refuses_baked_root_hash_and_default_tls_and_missing_cert(self) -> None:
        etc = self.feed / "lg6151m-base-files" / "files" / "etc"
        (etc / "shadow").write_text("root:$6$saltsalt$hashvalue:19000:0:99999:7:::\n", encoding="utf-8")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("non-empty password hash", res.stderr)
        (etc / "shadow").unlink()

        (etc / "config" / "lg6151m").write_text("config security 'security'\n\toption force_https '1'\n\toption hsts_max_age '600'\n", encoding="utf-8")
        res2 = self.run_gate()
        self.assertNotEqual(res2.returncode, 0)
        self.assertIn("forced-HTTPS enabled without certificate and key", res2.stderr)

        # The same gate also refuses a shared fixed Wi-Fi key and late init order.
        defaults = self.feed / "lg6151m-base-files" / "files" / "etc" / "uci-defaults" / "10-lg6151m-defaults"
        original = defaults.read_text(encoding="utf-8")
        defaults.write_text(
            original + "\nset wireless.default_radio0.key='" + ("Shared" + "Key1234") + "'\n",
            encoding="utf-8", newline="\n",
        )
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("hard-coded Wi-Fi passphrase", res.stderr)
        defaults.write_text(original, encoding="utf-8", newline="\n")

        firstboot_init = self.feed / "lg6151m-base-files" / "files" / "etc" / "init.d" / "lg6151m_firstboot"
        original_init = firstboot_init.read_text(encoding="utf-8")
        firstboot_init.write_text(
            original_init.replace("START=10", "START=49", 1), encoding="utf-8", newline="\n"
        )
        late = self.run_gate()
        self.assertNotEqual(late.returncode, 0)
        self.assertIn("must start before S20network", late.stderr)

        firstboot_init.write_text(original_init, encoding="utf-8", newline="\n")
        firstboot_init.unlink()
        res2 = self.run_gate()
        self.assertNotEqual(res2.returncode, 0)
        self.assertIn("missing early lg6151m_firstboot init", res2.stderr)

    def test_refuses_constant_secure_cookie_and_missing_cleartext_notice(self) -> None:
        js = self.feed / "luci-app-lg6151m" / "ucode" / "bad.uc"
        js.parent.mkdir(parents=True)
        js.write_text('http.header("Set-Cookie", "sid=1; HttpOnly; Secure");\n', encoding="utf-8")
        res = self.run_gate()
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("constant Secure session cookie", res.stderr)
        js.unlink()

        cgi = self.feed / "lg6151m-base-files" / "files" / "www" / "cgi-bin" / "lg6151m-firstboot"
        cgi.write_text("#!/bin/sh\necho hi\n", encoding="utf-8")
        res2 = self.run_gate()
        self.assertNotEqual(res2.returncode, 0)
        self.assertIn("missing cleartext HTTP notice", res2.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
