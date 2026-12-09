"""The boot order is a contract: pin the script set, the order and the one start path.

Audit A11 found the couplings were correct only because the filenames happened
to sort that way, with no document or gate saying so. The owner page is
docs/reference/boot-order.md; this test joins it to the tree.
"""
from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RCD = ROOT / "rootfs" / "etc" / "rc.d"
INITTAB = ROOT / "rootfs" / "etc" / "inittab"
CONTRACT = ROOT / "docs" / "reference" / "boot-order.md"

SCRIPTS = [
    "S05v5logd",
    "S06v5pmic",
    "S08v5reset",
    "S15netid",
    "S16netd",
    "S18usb",
    "S20wifi",
    "S30modem",
    "S35lan",
    "S36wan",
    "S40ssh",
    "S45v5irq",
    "S98v5boot",
]


class BootOrderTests(unittest.TestCase):
    def test_the_script_set_and_order_are_the_contract(self):
        found = sorted(p.name for p in RCD.iterdir() if p.is_file() and p.name.startswith("S"))
        self.assertEqual(found, SCRIPTS)

    def test_every_script_has_a_row_in_the_owner_page(self):
        text = CONTRACT.read_text(encoding="utf-8")
        listed = set(re.findall(r"`(S\d+[A-Za-z0-9]+)`", text))
        self.assertEqual(listed, set(SCRIPTS))

    def test_a_staged_reset_is_performed_before_the_first_reader(self):
        # S15netid reads the first operator document of the boot (macs.conf
        # under /data/v5/etc), so the step that removes those documents has
        # to sort before it (ADR-0043): the filename is the order.
        self.assertLess(SCRIPTS.index("S08v5reset"), SCRIPTS.index("S15netid"))

    def test_no_rc_d_script_starts_a_second_supervisor(self):
        for script in SCRIPTS:
            for number, line in enumerate((RCD / script).read_text(encoding="utf-8").splitlines(), 1):
                if line.lstrip().startswith("#"):
                    continue
                self.assertNotIn(
                    "/usr/sbin/v5super",
                    line,
                    "%s:%d starts a second supervisor; inittab is the one path" % (script, number),
                )

    def test_inittab_is_the_one_supervisor_start_path(self):
        live = [
            line
            for line in INITTAB.read_text(encoding="utf-8").splitlines()
            if "v5super" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(live), 1, live)
        self.assertTrue(live[0].startswith("::respawn:/usr/sbin/v5super"), live[0])


if __name__ == "__main__":
    unittest.main()
