#!/usr/bin/env python3
"""Host unit tests for rootfs/usr/sbin/v5irq."""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "rootfs" / "usr" / "sbin" / "v5irq"
SH = shutil.which("sh")

SAMPLE_INTERRUPTS = """\
           CPU0       CPU1       CPU2       CPU3
183:        822          0          0          0    GICv3 241 Level     DPMAIF_AP
189:     107286          0          0          0    GICv3 440 Level     15100000.ethernet
190:     100314          0          0          0    GICv3 432 Level     15100000.ethernet
204:      13393          0          0          0    GICv3 292 Level     11230000.mmc
213:    4198736          0          0          0 MTK3-PCI-MSI-0001:01:00.0   0 Edge      mt7996e
"""


@unittest.skipIf(SH is None, "no POSIX sh on this host")
class V5IrqScriptTest(unittest.TestCase):
    def make_proc(self, interrupts_text: str, irqs: tuple[str, ...]) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        proc = Path(tmp.name)
        (proc / "interrupts").write_text(interrupts_text, encoding="utf-8")
        for irq in irqs:
            d = proc / "irq" / irq
            d.mkdir(parents=True)
            (d / "smp_affinity").write_text("f\n", encoding="utf-8")
        return proc

    def run_v5irq(self, proc: Path) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ, V5IRQ_PROC=str(proc))
        return subprocess.run(
            [SH, str(SCRIPT)], capture_output=True, text=True, env=env, timeout=10,
        )

    def test_pins_gicv3_irqs_and_leaves_mt7996e_untouched(self) -> None:
        proc = self.make_proc(SAMPLE_INTERRUPTS, ("183", "189", "190", "204", "213"))
        res = self.run_v5irq(proc)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("applied irqs=4", res.stdout)
        self.assertEqual((proc / "irq/189/smp_affinity").read_text(encoding="utf-8").strip(), "2")
        self.assertEqual((proc / "irq/190/smp_affinity").read_text(encoding="utf-8").strip(), "4")
        self.assertEqual((proc / "irq/183/smp_affinity").read_text(encoding="utf-8").strip(), "4")
        self.assertEqual((proc / "irq/204/smp_affinity").read_text(encoding="utf-8").strip(), "8")
        self.assertEqual((proc / "irq/213/smp_affinity").read_text(encoding="utf-8").strip(), "f")

    def test_idempotent_on_repeat_runs(self) -> None:
        proc = self.make_proc(SAMPLE_INTERRUPTS, ("183", "189", "190", "204"))
        first = self.run_v5irq(proc)
        second = self.run_v5irq(proc)
        self.assertEqual(first.returncode, 0)
        self.assertEqual(second.returncode, 0)
        self.assertEqual((proc / "irq/189/smp_affinity").read_text(encoding="utf-8").strip(), "2")
        self.assertEqual((proc / "irq/190/smp_affinity").read_text(encoding="utf-8").strip(), "4")

    def test_missing_irqs_or_proc_exits_zero(self) -> None:
        proc = self.make_proc("           CPU0\n", ())
        (proc / "irq").mkdir()
        res = self.run_v5irq(proc)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("applied irqs=0", res.stdout)
        # Missing /proc/irq directory also exits 0 cleanly.
        proc2 = self.make_proc("           CPU0\n", ())
        res2 = self.run_v5irq(proc2)
        self.assertEqual(res2.returncode, 0, res2.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
