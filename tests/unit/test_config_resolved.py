"""The resolved-config gate: requested vs the config olddefconfig produced.

kernel_build.sh runs this between olddefconfig and the build. Its whole point is
the case the text-level gates cannot see: a fragment line whose dependency is
missing, or whose symbol no longer exists, disappears from the resolved config
while config_merge --verify and p1check stay green (kernel-config-audit
2026-11-24, section 6.1).
"""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import config_resolved  # noqa: E402

FRAGMENTS = ROOT / "configs" / "kernel" / "fragments"
PROFILE = ROOT / "configs" / "kernel" / "profiles" / "field.conf"
DEBUG = FRAGMENTS / "70-debug.conf"
TRIM = FRAGMENTS / "81-nodebug.conf"
CARRIED = FRAGMENTS / "45-carried-modules.conf"


class CompareTests(unittest.TestCase):
    def test_everything_survives(self):
        requested = {"CONFIG_A": "y", "CONFIG_B": "m", "CONFIG_C": '"v5"', "CONFIG_D": "12"}
        resolved = dict(requested)
        self.assertEqual(config_resolved.compare(requested, resolved), ([], []))

    def test_a_dropped_request_is_a_violation(self):
        violations, warnings = config_resolved.compare(
            {"CONFIG_NFT_FIB": "y"}, {"CONFIG_NFT_FIB_IPV4": "y"})
        self.assertEqual(len(violations), 1)
        self.assertIn("CONFIG_NFT_FIB", violations[0])
        self.assertIn("absent", violations[0])
        self.assertEqual(warnings, [])

    def test_a_promoted_module_is_a_violation(self):
        violations, _ = config_resolved.compare({"CONFIG_X": "m"}, {"CONFIG_X": "y"})
        self.assertEqual(len(violations), 1, "m asked, y produced is a different artifact")

    def test_a_changed_literal_is_a_violation(self):
        violations, _ = config_resolved.compare({"CONFIG_LOCALVERSION": '"-v5"'},
                                                {"CONFIG_LOCALVERSION": '"-v6"'})
        self.assertEqual(len(violations), 1)

    def test_an_off_request_selected_on_is_only_a_warning(self):
        violations, warnings = config_resolved.compare({"CONFIG_X": "n"}, {"CONFIG_X": "y"})
        self.assertEqual(violations, [], "a select is allowed to pull a symbol in")
        self.assertEqual(len(warnings), 1)

    def test_an_off_request_that_stays_off_is_quiet(self):
        self.assertEqual(config_resolved.compare({"CONFIG_X": "n"}, {}), ([], []))


class TheDeviceProfileTests(unittest.TestCase):
    """The tracked profile must not ask for something the tree cannot give.

    This is the class-level assertion: if a fragment line stops surviving, the
    host test fails without a kernel tree. It reads the repository's own files,
    which is the venue.

    Two kinds of fragment are judged differently. The hand-written ones
    (10-base .. 80-hardening, 81-nodebug) carry a small, calibrated request set -
    the audit's eleven dead lines came from there, so a name that the audit
    retired must not come back. `45-carried-modules.conf` is generated from the
    OpenWrt module definitions and by construction names symbols no base config
    mentions; the resolved-config gate is what validates it, and
    CarriedModulesTests only pins its shape.
    """

    # 45 is generated (CarriedModulesTests pins its shape); 81 is the trim layer
    # of a different artifact and deliberately flips 70-debug's answers.
    NOT_HAND_WRITTEN = {"45-carried-modules.conf", "81-nodebug.conf"}

    def hand_written(self) -> dict:
        import config_merge
        overlay: dict = {}
        for path in sorted((ROOT / "configs/kernel/fragments").glob("*.conf")):
            if path.name in self.NOT_HAND_WRITTEN:
                continue
            overlay |= config_merge.read_fragment(path).values
        return overlay

    def test_no_hand_written_fragment_asks_for_a_retired_symbol(self):
        overlay = self.hand_written()
        self.assertGreater(len(overlay), 100)
        self.assertEqual(overlay.get("CONFIG_DEBUG_INFO"), "y")
        self.assertEqual(overlay.get("CONFIG_STACKPROTECTOR_STRONG"), "y")
        self.assertEqual(overlay.get("CONFIG_PSTORE_RAM"), "y")
        self.assertEqual(overlay.get("CONFIG_NFT_FIB_IPV4"), "y")
        self.assertNotIn("CONFIG_NFT_FIB", overlay,
                         "the hidden symbol must not be requested")
        for stale in ("CONFIG_NFT_COUNTER", "CONFIG_NFT_SET_HASH",
                      "CONFIG_NFT_SET_RBTREE", "CONFIG_NFT_DUP",
                      "CONFIG_MT76_PCI", "CONFIG_USB_NET_CDCETHER"):
            self.assertNotIn(stale, overlay)


class CarriedModulesTests(unittest.TestCase):
    """The generated carry layer (ADR-0041): what the module fragment may say.

    It is not hand-edited, so the only host-checkable claims are its shape and
    that the profile actually includes it. Whether each symbol survives is the
    resolved-config gate's job, and that needs the kernel tree.
    """

    PATH = ROOT / "configs/kernel/fragments/45-carried-modules.conf"

    def layer(self) -> dict:
        import config_merge
        return config_merge.read_fragment(self.PATH).values

    def test_it_is_modules_and_switches_only(self):
        values = set(self.layer().values())
        self.assertLessEqual(values, {"y", "m"},
                             "the carry layer asks for a build mode, never for off")
        self.assertGreater(len(self.layer()), 900)

    def test_every_symbol_appears_once_and_each_block_is_sorted(self):
        lines = [line for line in self.PATH.read_text(encoding="utf-8").splitlines()
                 if line.startswith("CONFIG_")]
        names = [line.split("=", 1)[0] for line in lines]
        self.assertEqual(len(names), len(set(names)), "config_merge would fail closed anyway")
        modules = [n for n, line in zip(names, lines) if line.endswith("=m")]
        switches = [n for n, line in zip(names, lines) if line.endswith("=y")]
        self.assertEqual(len(modules) + len(switches), len(lines))
        self.assertEqual(modules, sorted(modules), "generated: keep it sortable")
        self.assertEqual(switches, sorted(switches))

    def test_the_trim_layer_stays_out_of_the_profile(self):
        # 81 flips 70-debug's answers on purpose; a profile that included both
        # would fail closed in config_merge, so the resolved profile carries the
        # debug layer's answers and no symbol only the trim layer defines.
        import config_merge
        debug = config_merge.read_fragment(DEBUG).values
        trim = config_merge.read_fragment(TRIM).values
        field = config_merge.read_fragment(PROFILE).values
        flipped = set(debug) & set(trim)
        self.assertGreater(len(flipped), 0, "81 must still disagree with 70")
        for key in sorted(flipped):
            self.assertEqual(field.get(key), debug.get(key), key)
        trim_only = set(trim) - set(debug)
        self.assertFalse(set(field) & trim_only,
                         "the profile resolved %s from the trim layer"
                         % sorted(set(field) & trim_only))

    def test_the_trim_layer_cannot_be_included_beside_the_debug_layer(self):
        # The absence above is an invariant because the merge refuses the pair,
        # not because nobody has tried: a contradictory profile fails closed
        # instead of building a kernel that is both.
        import config_merge
        with tempfile.TemporaryDirectory() as tmp:
            both = Path(tmp) / "both.conf"
            both.write_text("@include %s\n@include %s\n" % (DEBUG, TRIM),
                            encoding="utf-8")
            with self.assertRaises(ValueError):
                config_merge.read_fragment(both)

    def test_the_field_profile_resolves_the_carry_layer(self):
        import config_merge
        field = config_merge.read_fragment(PROFILE).values
        carried = config_merge.read_fragment(CARRIED).values
        self.assertTrue(carried, "the carry layer names symbols")
        self.assertLessEqual(set(carried), set(field),
                             "every carried symbol has to arrive through the "
                             "profile's include: %s"
                             % sorted(set(carried) - set(field))[:8])


class IntendedDeltaTests(unittest.TestCase):
    """`--expect` declares the one delta a build means to make.

    The update kernel's whole difference from the running kernel is
    `CONFIG_INITRAMFS_SOURCE`, and the profile asks for it empty. The gate has to
    keep judging every other symbol, so the delta is declared rather than the
    gate dropped (2026-11-25: the first update-kernel build failed the gate on
    exactly this line).
    """

    REQUESTED = 'CONFIG_A=y\nCONFIG_INITRAMFS_SOURCE=""\n'

    def run_gate(self, resolved: str, *extra: str) -> subprocess.CompletedProcess:
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            req = Path(tmp) / "profile.conf"
            res = Path(tmp) / "config"
            req.write_text(self.REQUESTED, encoding="utf-8")
            res.write_text(resolved, encoding="utf-8")
            return subprocess.run(
                [sys.executable, str(ROOT / "tools/build/config_resolved.py"),
                 "--requested", str(req), "--resolved", str(res), *extra],
                capture_output=True, text=True)

    def test_the_undeclared_delta_is_a_violation(self):
        done = self.run_gate('CONFIG_A=y\nCONFIG_INITRAMFS_SOURCE="/t/x.cpio.gz"\n')
        self.assertEqual(done.returncode, 1, done.stdout)
        self.assertIn("CONFIG_INITRAMFS_SOURCE", done.stdout)

    def test_the_declared_delta_passes(self):
        done = self.run_gate('CONFIG_A=y\nCONFIG_INITRAMFS_SOURCE="/t/x.cpio.gz"\n',
                             "--expect", 'CONFIG_INITRAMFS_SOURCE="/t/x.cpio.gz"')
        self.assertEqual(done.returncode, 0, done.stdout)

    def test_a_declared_delta_that_did_not_happen_still_fails(self):
        done = self.run_gate('CONFIG_A=y\nCONFIG_INITRAMFS_SOURCE=""\n',
                             "--expect", 'CONFIG_INITRAMFS_SOURCE="/t/x.cpio.gz"')
        self.assertEqual(done.returncode, 1, "the expectation is judged, not trusted")

    def test_expecting_a_symbol_the_profile_never_asks_for_is_refused(self):
        done = self.run_gate("CONFIG_A=y\n", "--expect", "CONFIG_B=m")
        self.assertEqual(done.returncode, 1)
        self.assertIn("does not request", done.stderr + done.stdout)


if __name__ == "__main__":
    unittest.main()
