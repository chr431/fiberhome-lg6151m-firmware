"""Host unit tests for tools/check/toollint.py.

Three methods, one per shape of the gate's judgement, each carrying its
cases as subTest cases so a failure names what broke:

  * the shell classifier - a .sh suffix or a shell shebang is a script, a
    python shebang or no shebang is not, which is what lets the coverage
    below reach every shell script and not only tools/**/*.sh;
  * the tracked shell set over the real tree - not collapsed, and holding
    the scripts the audit named as outside the old coverage (W3: the gate
    once scanned a root that did not exist and stayed green over nothing);
  * the set -eu exemption - an entry names a real script and an owned
    reason, and it is the only way out for a tools/ script.

The classifier builds its own files under mkdtemp; the other two judge the
tree as committed, which is the join they guard.
"""
import datetime as dt
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import toollint  # noqa: E402


class ShellInventoryTest(unittest.TestCase):
    def test_the_shell_classifier_tells_shell_from_not(self):
        with tempfile.TemporaryDirectory() as td:
            with self.subTest(case="a .sh suffix is shell without a shebang"):
                suffixed = Path(td) / "x.sh"
                suffixed.write_text("echo hi\n", encoding="utf-8")
                self.assertTrue(toollint.is_shell_script(suffixed))
            plain = Path(td) / "x"
            for shebang in ("#!/bin/sh", "#!/bin/ash", "#!/usr/bin/env bash"):
                with self.subTest(case="the %s shebang is shell" % shebang):
                    plain.write_text(shebang + "\necho hi\n", encoding="utf-8")
                    self.assertTrue(toollint.is_shell_script(plain), shebang)
            with self.subTest(case="a python shebang is not shell"):
                plain.write_text("#!/usr/bin/env python3\nprint(1)\n", encoding="utf-8")
                self.assertFalse(toollint.is_shell_script(plain))
            with self.subTest(case="no shebang is not shell"):
                plain.write_text("plain text\n", encoding="utf-8")
                self.assertFalse(toollint.is_shell_script(plain))


class RepositoryCoverageTest(unittest.TestCase):
    def test_the_tracked_shell_set_covers_the_tree(self):
        """The gate once scanned a root that did not exist: green over nothing."""
        files = toollint.tracked_shell_files()
        names = {p.relative_to(ROOT).as_posix() for p in files}
        with self.subTest(case="the shell set is not collapsed"):
            self.assertGreater(len(files), 40, "the tracked shell set collapsed")
        # The scripts the audit named as outside the old coverage.
        for expected in ("configs/update/update-init.sh",
                         "rootfs/usr/sbin/v5wan-apply.sh",
                         "rootfs/usr/sbin/v5wifi-apply.sh",
                         "src/v5modem/v5modem-up.sh"):
            with self.subTest(case="%s is covered" % expected):
                self.assertIn(expected, names)

    def test_the_set_eu_exemption_is_the_only_way_out(self):
        """A host tools/ or tests/ script without set -eu is a violation, not a
        warning; SET_EU_EXEMPT and SOURCED_SHELL_FILES are the only ways out."""
        for label, table in (("SET_EU_EXEMPT", toollint.SET_EU_EXEMPT),
                             ("SOURCED_SHELL_FILES", toollint.SOURCED_SHELL_FILES)):
            for rel, reason in table.items():
                with self.subTest(case=f"{label} {rel} is honest"):
                    self.assertTrue((ROOT / rel).exists(), rel)
                    self.assertGreater(len(reason), 20, f"{rel} has no owned reason")
        for lib_rel in toollint.LIB_MODULES:
            with self.subTest(case=f"LIB_MODULES {lib_rel} exists"):
                self.assertTrue((ROOT / lib_rel).exists(), lib_rel)

    def test_has_set_eu_and_experimental_expiry(self):
        with self.subTest(case="has_set_eu skips >15 header comment lines"):
            header = "\n".join(f"# comment {i}" for i in range(20))
            self.assertTrue(toollint.has_set_eu(header + "\nset -eu\necho ok\n"))
            self.assertFalse(toollint.has_set_eu(header + "\necho ok\n"))
        today = dt.date(2026, 12, 9)
        with self.subTest(case="experimental notes accept valid <=60d expiry"):
            self.assertEqual(
                toollint.validate_experimental_notes("issue=T1; expiry=2027-01-08", today=today),
                [],
            )
        with self.subTest(case="experimental notes reject missing/expired/>60d"):
            self.assertTrue(toollint.validate_experimental_notes("issue=T1", today=today))
            self.assertTrue(toollint.validate_experimental_notes("issue=T1; expiry=2026-12-01", today=today))
            self.assertTrue(toollint.validate_experimental_notes("issue=T1; expiry=2027-03-01", today=today))


if __name__ == "__main__":
    unittest.main()
