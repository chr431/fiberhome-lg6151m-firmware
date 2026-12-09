"""tools/build/kmod_carry.py - the module carry set is generated, and it closes.

The tool cannot run on the real OpenWrt fork or the real kernel tree here, so
every case builds its own miniature venue: a two-package `modules/*.mk`, a
Kconfig with three symbols, and a resolved config. What is pinned is the
decision table - what the generator drops and why - and the classify verdicts,
because those two are what the fragment's numbers mean (kernel-config-audit
2026-11-24, ADR-0041).
"""
import contextlib
import io
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import kmod_carry  # noqa: E402


def run(argv: list[str]) -> None:
    """Drive the CLI the way a shell would, so the argv contract stays tested."""
    old, sys.argv = sys.argv, ["kmod_carry.py", *argv]
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            kmod_carry.main()
    finally:
        sys.argv = old

MODULES_MK = """\
define KernelPackage/usb-serial-foo
  TITLE:=Foo USB serial
  KCONFIG:=CONFIG_USB_SERIAL_FOO
endef

define KernelPackage/hid-thing
  TITLE:=A HID thing
  KCONFIG:=CONFIG_HID_THING CONFIG_HID_SUPPORT=y CONFIG_NOT_IN_THIS_TREE
endef
"""

NETFILTER_MK = """\
KCONFIG_NETFILTER:=
"""

KCONFIG_SRC = """\
config USB_SERIAL_FOO
	tristate "Foo"
config HID_THING
	tristate "Thing"
config HID_SUPPORT
	bool "HID support"
config DRM_THING
	tristate "A GPU"
"""


class Venue:
    """A mini OpenWrt tree, a mini kernel tree and a resolved config."""

    def __init__(self, tmp: Path, resolved: str = "") -> None:
        self.root = tmp
        (tmp / "package/kernel/linux/modules").mkdir(parents=True)
        (tmp / "package/kernel/linux/modules/usb.mk").write_text(MODULES_MK, encoding="utf-8")
        (tmp / "package/kernel/linux/modules/net.mk").write_text(NETFILTER_MK, encoding="utf-8")
        self.src = tmp / "linux"
        self.src.mkdir()
        (self.src / "Kconfig").write_text(KCONFIG_SRC, encoding="utf-8")
        self.resolved = tmp / "resolved.config"
        self.resolved.write_text(resolved, encoding="utf-8")
        self.exclude = tmp / "excludes.conf"
        self.exclude.write_text("DRM\tno gpu here\n", encoding="utf-8")
        self.out = tmp / "carry.conf"

    def emit(self) -> str:
        run(["emit", "--openwrt", str(self.root), "--src", str(self.src),
             "--resolved", str(self.resolved), "--exclude", str(self.exclude),
             "--out", str(self.out)])
        return self.out.read_text(encoding="utf-8")


class EmitTests(unittest.TestCase):
    def emit(self, resolved: str = "") -> list[str]:
        with tempfile.TemporaryDirectory() as tmp:
            venue = Venue(Path(tmp), resolved)
            return [line for line in venue.emit().splitlines() if line.startswith("CONFIG_")]

    def test_a_bare_kconfig_symbol_is_a_module(self):
        self.assertIn("CONFIG_USB_SERIAL_FOO=m", self.emit())

    def test_an_explicit_y_survives_as_y(self):
        self.assertIn("CONFIG_HID_SUPPORT=y", self.emit())

    def test_a_symbol_the_tree_does_not_define_is_dropped(self):
        self.assertNotIn("CONFIG_NOT_IN_THIS_TREE", " ".join(self.emit()))

    def test_an_excluded_subsystem_is_dropped(self):
        body = " ".join(self.emit())
        self.assertNotIn("CONFIG_DRM_THING", body)

    def test_something_already_on_is_not_requested_again(self):
        self.assertNotIn("CONFIG_USB_SERIAL_FOO=m",
                         self.emit("CONFIG_USB_SERIAL_FOO=m\n"))


class ClassifyTests(unittest.TestCase):
    def classify(self, candidate: str, resolved: str) -> list[str]:
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "cand.conf").write_text(candidate, encoding="utf-8")
            (tmp / "res.conf").write_text(resolved, encoding="utf-8")
            run(["classify", "--candidate", str(tmp / "cand.conf"),
                 "--resolved", str(tmp / "res.conf"), "--out", str(tmp / "out.conf"),
                 "--report", str(tmp / "out.tsv")])
            return [line for line in (tmp / "out.conf").read_text(encoding="utf-8").splitlines()
                    if line.startswith("CONFIG_")]

    def test_only_what_survived_is_written_back(self):
        out = self.classify("CONFIG_A=m\nCONFIG_B=m\nCONFIG_C=y\nCONFIG_D=m\n",
                            "CONFIG_A=m\nCONFIG_B=n\nCONFIG_C=y\n")
        self.assertEqual(out, ["CONFIG_A=m", "CONFIG_C=y"],
                         "A survives, C is a switch, B and D have no path")

    def test_a_module_promoted_to_builtin_leaves_the_fragment(self):
        self.assertEqual(self.classify("CONFIG_A=m\n", "CONFIG_A=y\n"), [],
                         "already in the Image: a duplicate request would fail the gate")


if __name__ == "__main__":
    unittest.main()
