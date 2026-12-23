"""Host tests for tools/devkit/soak_poll.py.

The poller's job is the *comparison*, so every test here feeds it fixture text
that a booted box would have printed and reads back the row and the alerts. No
device, no ssh, no waiting.
"""
from __future__ import annotations

import contextlib
import io
import tempfile
import unittest
from pathlib import Path

from tools.devkit import soak_poll

HEALTHY = """\
up_s=1234.56
boot=aaaa1111
health=ok
down=0
degraded=0
unknown=0
converged=true
residual=0
probe=up
psent=100
pans=100
bmetric=
bonlink=1
wmetric=100
loss=0
rtt=61.2
guest=1
memkb=250000
"""

UNWELL = """\
up_s=4321.00
boot=aaaa1111
health=down
down=1
degraded=0
unknown=0
converged=false
residual=3
probe=down
psent=120
pans=100
bmetric=
bonlink=0
wmetric=100
loss=100
rtt=
guest=0
memkb=20000
"""


class PollTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.base = Path(self.tmp.name)
        self.out = self.base / "run"

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def run_once(self, text: str) -> str:
        fixture = self.base / "sample.txt"
        fixture.write_text(text, encoding="utf-8")
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            code = soak_poll.main(["--out", str(self.out), "--once",
                                   "--fixture", str(fixture)])
        self.assertEqual(code, 0)
        return buf.getvalue()

    def rows(self) -> list[dict[str, str]]:
        lines = (self.out / "samples.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        self.assertEqual(header, list(soak_poll.COLUMNS))
        return [dict(zip(header, line.split("\t"), strict=False)) for line in lines[1:]]

    def alerts(self) -> list[str]:
        path = self.out / "alerts.log"
        if not path.exists():
            return []
        return path.read_text(encoding="utf-8").splitlines()

    def test_a_healthy_sample_writes_one_row_and_no_alert(self) -> None:
        self.run_once(HEALTHY)
        rows = self.rows()
        self.assertEqual(len(rows), 1)
        row = rows[0]
        self.assertEqual(row["health"], "ok")
        self.assertEqual(row["converged"], "true")
        self.assertEqual(row["probe"], "up")
        self.assertEqual(row["guest"], "1")
        self.assertEqual(row["bonlink"], "1")
        self.assertEqual(row["wmetric"], "100")
        self.assertEqual(row["bmetric"], "", "metric 0 prints no metric field")
        self.assertEqual(self.alerts(), [])

    def test_the_second_sample_reports_what_fell_over(self) -> None:
        self.run_once(HEALTHY)
        self.run_once(UNWELL)
        rows = self.rows()
        self.assertEqual(len(rows), 2)
        text = "\n".join(self.alerts())
        self.assertIn("HEALTH ok -> down", text)
        self.assertIn("NETD converged true -> false", text)
        self.assertIn("PROBE up -> down", text)
        self.assertIn("PATH bearer onlink 1 -> 0", text)
        self.assertIn("GUEST ap-guest on br-guest 1 -> 0", text)
        self.assertIn("WAN loss 100%", text)
        self.assertIn("MEM available 20000 kB", text)

    def test_a_new_boot_id_is_a_reboot_even_when_everything_else_is_fine(self) -> None:
        self.run_once(HEALTHY)
        self.run_once(HEALTHY.replace("boot=aaaa1111", "boot=bbbb2222"))
        self.assertIn("REBOOT aaaa1111 -> bbbb2222", "\n".join(self.alerts()))

    def test_a_sample_without_uptime_is_an_alert_not_a_zero_row(self) -> None:
        self.run_once(HEALTHY)
        self.run_once("")
        rows = self.rows()
        self.assertEqual(rows[-1]["up_s"], "")
        self.assertIn("NO-DATA", "\n".join(self.alerts()))

    def test_a_restart_of_poller_remembers_the_previous_boot_id(self) -> None:
        self.run_once(HEALTHY)
        # a new process, same --out: the reboot must still be caught
        fixture = self.base / "next.txt"
        fixture.write_text(HEALTHY.replace("boot=aaaa1111", "boot=cccc3333"),
                           encoding="utf-8")
        with contextlib.redirect_stdout(io.StringIO()):
            soak_poll.main(["--out", str(self.out), "--once",
                            "--fixture", str(fixture)])
        self.assertIn("REBOOT aaaa1111 -> cccc3333", "\n".join(self.alerts()))

    def test_parse_block_drops_a_line_that_is_not_a_pair(self) -> None:
        raw = soak_poll.parse_block("up=1\nnoise here\nboot=dead\n\n")
        self.assertEqual(raw, {"up": "1", "boot": "dead"})

    def test_the_block_is_a_shell_script_with_no_argv_quoting(self) -> None:
        self.assertTrue(soak_poll.BLOCK.startswith("echo "),
                        "the block travels on stdin and must not need argv quoting")
        self.assertNotIn("\t", soak_poll.BLOCK)


HEALTHY_V6 = """\
up_s=1234.56
boot=aaaa1111
health=ok
down=0
degraded=0
active_uplink=wan
primary_state=healthy
primary_up=1
backup_up=1
last_switch_ms=0
wmetric=10
bmetric=20
wwan_ip_cnt=1
wwan_v6=1
loss=0
rtt=9.2
temp_max_mc=52500
memkb=1460000
dmesg_err=0
"""

UNWELL_V6 = """\
up_s=4321.00
boot=aaaa1111
health=down
down=1
degraded=0
active_uplink=wwan
primary_state=down
primary_up=1
backup_up=1
last_switch_ms=32
wmetric=250
bmetric=20
wwan_ip_cnt=2
wwan_v6=1
loss=75
rtt=120.5
temp_max_mc=90000
memkb=30000
dmesg_err=2
"""


class PollV6Test(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.base = Path(self.tmp.name)
        self.out = self.base / "run-v6"

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def run_once(self, text: str) -> str:
        fixture = self.base / "sample-v6.txt"
        fixture.write_text(text, encoding="utf-8")
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            code = soak_poll.main(["--v6", "--out", str(self.out), "--once",
                                   "--fixture", str(fixture)])
        self.assertEqual(code, 0)
        return buf.getvalue()

    def rows(self) -> list[dict[str, str]]:
        lines = (self.out / "samples.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        self.assertEqual(header, list(soak_poll.COLUMNS_V6))
        return [dict(zip(header, line.split("\t"), strict=False)) for line in lines[1:]]

    def alerts(self) -> list[str]:
        path = self.out / "alerts.log"
        if not path.exists():
            return []
        return path.read_text(encoding="utf-8").splitlines()

    def test_v6_healthy_sample_writes_row_and_no_alert(self) -> None:
        self.run_once(HEALTHY_V6)
        rows = self.rows()
        self.assertEqual(len(rows), 1)
        row = rows[0]
        self.assertEqual(row["health"], "ok")
        self.assertEqual(row["active_uplink"], "wan")
        self.assertEqual(row["wwan_ip_cnt"], "1")
        self.assertEqual(row["wwan_v6"], "1")
        self.assertEqual(self.alerts(), [])

    def test_v6_unwell_sample_alerts_all_conditions(self) -> None:
        self.run_once(HEALTHY_V6)
        self.run_once(UNWELL_V6)
        text = "\n".join(self.alerts())
        self.assertIn("HEALTH ok -> down", text)
        self.assertIn("UPLINK wan -> wwan", text)
        self.assertIn("WANPROBE healthy -> down", text)
        self.assertIn("WWAN-IP count=2 (zombie multi-address)", text)
        self.assertIn("TEMP 90000 mC >= 85000 mC ceiling", text)
        self.assertIn("WAN loss 75%", text)
        self.assertIn("MEM available 30000 kB", text)
        self.assertIn("DMESG errors 0 -> 2", text)

    def test_v6_wwan_drop_and_reboot_across_restart(self) -> None:
        self.run_once(HEALTHY_V6)
        dropped = HEALTHY_V6.replace("boot=aaaa1111", "boot=bbbb2222").replace(
            "wwan_ip_cnt=1", "wwan_ip_cnt=0"
        )
        self.run_once(dropped)
        text = "\n".join(self.alerts())
        self.assertIn("REBOOT aaaa1111 -> bbbb2222", text)
        self.assertIn("WWAN-IP count=0 (drop)", text)

    def test_v6_block_format_and_ping_target_validation(self) -> None:
        rendered = soak_poll.render_block_v6("192.0.2.1")
        self.assertTrue(rendered.startswith("echo "))
        self.assertNotIn("\t", rendered)
        self.assertIn("192.0.2.1", rendered)
        with self.assertRaises(ValueError):
            soak_poll.render_block_v6("1.1.1.1; id")


if __name__ == "__main__":
    unittest.main()
