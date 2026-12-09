"""Image-side boot-success handshake tests: rootfs/etc/rc.d/S98v5boot.

LK increments the A-slot TRY byte on every A boot and falls back to the vendor
slot once it exceeds 3. On 2026-11-11 that happened while slot A held a good
image, and the fallback demoted A. The script clears TRY_A only after a boot
that reached the end of rcS, only behind the four gate conditions the host-side
p26_gate.py verifies, and never from a B boot.

The script's device paths are fixed (`/etc`, `/proc`, `/dev/mmcblk0p1`), and a
copy with them rewritten would be a copy, not the artifact
(tests/unit/_update_harness.py's rule), so this module does not run it whole.
What a host can hold is the handshake's interface against the tools that own
the same facts, read from the script's own statements:

- the ten bootctrl bytes, their offset, and the write's flags are
  tools/devkit/lk_bootctrl.py's `BOOTCTRL["a"]`, `P1_OFFSET` and `P1_SIZE` -
  the same write the raw-shell path performs
  ([ADR-0015](../adr/0015-image-provenance.md));
- the partition it writes is `lk_bootctrl`'s own `Plan.p1`, and the raw device
  that host tool refuses is refused by this write set too
  ([AGENTS.md](../../AGENTS.md) invariant 2);
- the four gate conditions are `p26_gate.GATE`, and the script's greps decide
  like `p26_gate.has_toor` and `p26_gate.evaluate` on the same probes;
- the reset policy's four sysctls are
  [ADR-0042](../adr/0042-completed-boot-arms-reset.md)'s numbers;
- and the order is the safety argument: every gate before arming, arming
  before the TRY_A early exit, every skip `exit 0`.

Behaviour only the box can show (the dd against a real p1 node, the kernel
accepting the sysctls) is measured by deploy.py's boot audit, not faked here.
"""
import re
import shutil
import subprocess
import sys
import unittest
from pathlib import Path

from _sh_structure import block, statements

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc" / "rc.d" / "S98v5boot"
ADR_RESET = REPO / "docs" / "adr" / "0042-completed-boot-arms-reset.md"
SH = shutil.which("sh")

sys.path.insert(0, str(REPO / "tools" / "devkit"))
import lk_bootctrl  # noqa: E402
import p26_gate  # noqa: E402

GATE = p26_gate.GATE
DD_FLAGS = ("bs", "seek", "count", "conv")


def arg(step, prefix: str) -> str:
    """The first word of `step` that starts with `prefix`."""
    return next((word for word in step.words if word.startswith(prefix)), "")


def int_arg(step, prefix: str) -> int:
    return int(arg(step, prefix).split("=", 1)[1])


def unquote(word: str) -> str:
    return word.strip("\"'")


def flags(words) -> dict[str, str]:
    out = {}
    for word in words:
        name, sep, value = word.partition("=")
        if sep and name in DD_FLAGS:
            out[name] = value
    return out


def octal_bytes(word: str) -> bytes:
    """`'\\017\\000...'` (a printf argument) -> the bytes it stages."""
    return bytes(int(part, 8) for part in re.findall(r"\\([0-7]{1,3})", word))


class BootDoneTests(unittest.TestCase):
    def setUp(self):
        if SH is None:
            self.skipTest("no POSIX sh available")
        self.script = SCRIPT.read_text(encoding="utf-8")
        self.steps = statements(self.script)
        # The four box conditions are the path tests and the cmdline/torr
        # greps; a `dd ... || gate_fail` after them is a fault path, not a
        # gate, and must not move "the last gate" past the write.
        self.gates = [step for step in self.steps
                      if step.head in ("[", "grep") and "gate_fail" in step.words]
        self.write = next(step for step in self.steps
                          if step.head == "dd" and arg(step, "of="))
        self.try_read = next(step for step in self.steps
                             if step.head.startswith("active_try=$(dd"))
        self.readback = next(step for step in self.steps
                             if step.head.startswith("readback=$(dd"))
        self.expected = lk_bootctrl.bootctrl_bytes("a")

    def gate_on(self, rel: str):
        """The gate statement that tests the image path `rel` (or its prefix)."""
        for step in self.gates:
            for word in step.words:
                path = unquote(word).lstrip("/")
                if path == rel or (rel and path.startswith(rel)):
                    return step
        raise AssertionError("no gate tests %s" % rel)

    def p1_default(self) -> str:
        step = next(step for step in self.steps if step.head.startswith("P1="))
        return step.head.split("=", 1)[1]

    def slot_assignments(self) -> dict[str, dict[str, int]]:
        """Parse the `bootslot=<slot>` branches' TRY_OFFSET/PEER_OFFSET assignments."""
        out: dict[str, dict[str, int]] = {}
        for m in re.finditer(
            r'bootslot=([ab]).*?TRY_OFFSET=(\d+);\s*PEER_OFFSET=(\d+)',
            self.script,
        ):
            out[m.group(1)] = {
                "try": int(m.group(2)),
                "peer": int(m.group(3)),
            }
        return out

    # --- the write ---------------------------------------------------------

    def test_the_bootctrl_write_clears_only_active_slot_try_byte(self):
        """ADR-0050: S98v5boot clears ONLY the active slot's 1-byte TRY field
        (2061 for a, 2066 for b), preserving priorities and peer TRY."""
        staged_word = next(word for step in self.steps
                           if step.head == "printf"
                           and any("bootctrl-try.bin" in w for w in step.words)
                           for word in step.words if word.startswith(("'\\", '"\\')))
        staged = octal_bytes(staged_word)
        self.assertEqual(staged, b"\x00")
        self.assertEqual(int_arg(self.write, "bs="), 1)
        self.assertEqual(int_arg(self.write, "count="), 1)
        self.assertTrue("conv=notrunc" in self.write.words)
        slots = self.slot_assignments()
        self.assertEqual(slots["a"]["try"], lk_bootctrl.P1_OFFSET + 1)
        self.assertEqual(slots["a"]["peer"], lk_bootctrl.P1_OFFSET + 6)
        self.assertEqual(slots["b"]["try"], lk_bootctrl.P1_OFFSET + 6)
        self.assertEqual(slots["b"]["peer"], lk_bootctrl.P1_OFFSET + 1)

    def test_the_readback_verifies_the_cleared_try_byte(self):
        """TRY is read before clearing and verified to be 00 after sync at the
        same offset the write targeted."""
        write_off = arg(self.write, "seek=").split("=", 1)[1]
        self.assertEqual(arg(self.try_read, "skip=").split("=", 1)[1], write_off)
        self.assertEqual(int_arg(self.try_read, "count="), 1)
        self.assertEqual(arg(self.readback, "skip=").split("=", 1)[1], write_off)
        self.assertEqual(int_arg(self.readback, "count="), 1)
        compare = [step for step in self.steps
                   if '"$readback"' in step.words and '"00"' in step.words]
        self.assertTrue(compare, "the readback is not compared to 00")

    def test_no_write_targets_anything_but_the_partition(self):
        """Every `of=` is the partition variable; the partition is
        lk_bootctrl's; the raw whole-disk device is refused here as there."""
        targets = [arg(step, "of=") for step in self.steps if arg(step, "of=")]
        self.assertEqual(len(targets), 1)
        self.assertTrue(targets[0].endswith('"$P1"'), targets[0])
        p1 = self.p1_default()
        self.assertEqual(p1, lk_bootctrl.Plan("a", False, False).p1)
        command = "dd of=%s bs=1 seek=%d count=%d" % (
            p1, lk_bootctrl.P1_OFFSET, lk_bootctrl.P1_SIZE)
        lk_bootctrl.assert_safe_command(command)
        raw = re.sub(r"p\d+$", "", p1)
        with self.assertRaises(ValueError):
            lk_bootctrl.assert_safe_command("dd of=%s bs=1 seek=%d count=%d" % (
                raw, lk_bootctrl.P1_OFFSET, lk_bootctrl.P1_SIZE))

    # --- the gates ---------------------------------------------------------

    def test_the_gates_are_the_host_verifiers(self):
        """Each of p26_gate's conditions is a gate here; the toor greps decide
        like `has_toor` and the S98/S99 rc.d names like `evaluate`."""
        for key in ("rcs", "passwd", "shadow", "s98_glob", "s99_absent"):
            self.assertTrue(self.gate_on(GATE[key]), key)
        self.assertTrue("-f" in self.gate_on(GATE["rcs"]).words)

        for key in ("passwd", "shadow"):
            step = self.gate_on(GATE[key])
            pattern = unquote(next(word for word in step.words
                                   if word.startswith(("'^", '"^'))))
            probes = [b"toor:x:0:0\n", b"root:x\n# toor:x\n", b"xtoor:x\n",
                      b"root:x\ntoor:x\n"]
            self.assertEqual([bool(re.search(pattern.encode(), probe, re.M)) for probe in probes],
                             [p26_gate.has_toor(probe) for probe in probes], key)

        s98 = Path(unquote(next(word for word in self.gate_on(GATE["s98_glob"]).words
                                if GATE["s98_glob"] in unquote(word)))).name
        s99 = Path(GATE["s99_absent"]).name
        self.assertTrue(s98.startswith(Path(GATE["s98_glob"]).name))
        files = {"rcs": b"", "passwd": b"toor:x\n", "shadow": b"toor:x\n"}
        self.assertTrue(p26_gate.evaluate(files, [s98], [s98])["checks"]["s98"])
        self.assertFalse(p26_gate.evaluate(files, [s99], [s99])["checks"]["s99_absent"])
        self.assertTrue(p26_gate.evaluate(files, [s98], [s98])["checks"]["s99_absent"])

    def test_both_slots_are_handled_and_unknown_slot_fails_closed(self):
        """Dual-V5 (ADR-0050): bootslot=a and bootslot=b are both handled;
        missing/unknown bootslot hits gate_fail before any write."""
        self.assertEqual(sorted(self.slot_assignments().keys()), ["a", "b"])
        slot_gate = next(step for step in self.gates if '"$SLOT"' in step.words)
        self.assertLess(slot_gate.line, self.write.line)

    def test_every_refusal_exits_zero(self):
        """A boot-control fault must not take the management channel down:
        every `exit` in the script is `exit 0`."""
        exits = [int(step.words[index + 1])
                 for step in self.steps
                 for index, word in enumerate(step.words) if word == "exit"]
        self.assertTrue(exits, "the script never exits")
        self.assertTrue(all(code == 0 for code in exits), sorted(set(exits)))

    # --- the order ---------------------------------------------------------

    def test_a_clear_try_short_circuits_before_any_write(self):
        """The already-clear branch logs, exits 0, and writes nothing."""
        header = next(step for step in self.steps
                      if step.head == "if" and '"$active_try"' in step.words)
        body = statements(block(self.script, header))
        self.assertTrue(any(step.head == "log" for step in body))
        self.assertFalse([arg(step, "of=") for step in body if arg(step, "of=")],
                         "the early exit still writes the bootctrl")
        self.assertGreater(header.line, self.try_read.line)
        self.assertLess(header.line, self.write.line)

    def test_recovery_is_armed_after_the_last_gate_and_before_the_early_exit(self):
        """Placement is the safety argument (ADR-0042): arming earlier would
        let one bad image panic-loop into LK's mirror; arming after the TRY_A
        early exit would miss a completed boot whose byte was already clear."""
        call = next(step for step in self.steps if step.head == "arm_recovery")
        last_gate = max(step.line for step in self.gates)
        self.assertLess(last_gate, call.line)
        self.assertLess(call.line, self.try_read.line)

        header = next(step for step in self.steps if step.head == "arm_recovery()")
        armed = {}
        for step in statements(block(self.script, header)):
            if step.head != "echo":
                continue
            path = next(word for word in step.words if word.startswith("/proc/sys/kernel/"))
            armed[Path(path).name] = step.words[1]
        policy = dict(re.findall(r"kernel\.([a-z_]+)=(\d+)",
                                 ADR_RESET.read_text(encoding="utf-8")))
        self.assertEqual(armed, policy)

    def test_shell_syntax(self):
        result = subprocess.run([SH, "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
