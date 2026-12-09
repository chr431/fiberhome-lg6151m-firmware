#!/usr/bin/env python3
"""Unit tests for tools/check/netwriter_check.py (the kernel-writer gate).

Three methods, one per shape of the gate's judgement, each carrying its
cases as subTest cases so a failure names what broke:

  * a benign shape passes - the sanctioned writer's own writes, a read
    (`ip addr show`, `ip route show`, `brctl show`), a comment that mentions
    a write, and a file that is not a shell script at all;
  * a write outside the allowlist is refused, one case per write family -
    an ip route write, an ip address write, a redirect into /proc/sys/net, a
    direct nft mutation, a direct tc mutation - and the finding names the
    script rather than failing silently;
  * the allowlist is the only way out: drop S36wan's row (ADR-0035 phase 1)
    and the same sanctioned writer is refused again.

The venue is built here: a rootfs fragment with one sanctioned writer and
several would-be new ones. Nothing reads this repository, so the test keeps
meaning as the real allowlist shrinks with ADR-0035's phases.
"""
from __future__ import annotations

import contextlib
import importlib.util
import io
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))


def load_module():
    spec = importlib.util.spec_from_file_location(
        "v5_netwriter", ROOT / "tools" / "check" / "netwriter_check.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class NetwriterTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_module()

    def venue(self, scripts: dict) -> Path:
        """A rootfs fragment under mkdtemp; a text script gets a #! unless it has one."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        for rel, body in scripts.items():
            path = root / "rootfs" / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(body, bytes):
                path.write_bytes(body)
            else:
                path.write_text(body if body.startswith("#!") else "#!/bin/sh\n" + body,
                                encoding="utf-8")
        return root

    def check(self, root: Path) -> tuple[str, int]:
        """The gate's verdict: what it printed, and its exit status."""
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed):
            rc = self.mod.check(root)
        return printed.getvalue(), rc

    def test_a_benign_shape_passes(self) -> None:
        cases = (
            ("the sanctioned writer's own writes",
             "etc/rc.d/S36wan", 'ip addr flush dev "$WAN_DEV"\nip route show\n'),
            ("reads only",
             "usr/sbin/v5tool", "ip -4 addr show dev eth1\nip route show\nbrctl show\n"),
            ("a comment that mentions a write",
             "etc/rc.d/S50doc", "# the old path did: ip link set eth1 up\n"),
            ("a file that is not a shell script",
             "usr/sbin/v5netd", b"\x7fELF....ip route replace...."),
        )
        for case, rel, body in cases:
            with self.subTest(case=case):
                printed, rc = self.check(self.venue({rel: body}))
                self.assertEqual(rc, 0, "%s was refused: %s" % (case, printed))

    def test_a_write_outside_the_allowlist_is_refused(self) -> None:
        cases = (
            ("an ip route write",
             "etc/rc.d/S99evil", "ip route replace default via 10.0.0.1 dev eth9\n"),
            ("an ip address write",
             "etc/rc.d/S99addr", 'ip addr add 10.0.0.2/24 dev eth9\n'),
            ("a redirect into /proc/sys/net",
             "usr/sbin/sysctl-net", "echo 1 > /proc/sys/net/ipv4/ip_forward\n"),
            ("a direct nft mutation",
             "usr/sbin/rules", "nft add rule filter input accept\n"),
            ("a direct tc mutation",
             "usr/sbin/shaper", "tc qdisc add dev eth0 root fq\n"),
        )
        for case, rel, body in cases:
            with self.subTest(case=case):
                printed, rc = self.check(self.venue({rel: body}))
                self.assertNotEqual(rc, 0, "%s passed the gate" % case)
                self.assertIn(rel, printed, "the refusal does not name %s" % rel)

    def test_the_allowlist_is_the_only_way_out(self) -> None:
        """Phase 1 deletes S36wan's row; the gate must then flag its writes."""
        root = self.venue({"etc/rc.d/S36wan": 'ip addr flush dev "$WAN_DEV"\n'})
        with self.subTest(case="the sanctioned writer passes while its row exists"):
            _printed, rc = self.check(root)
            self.assertEqual(rc, 0, "the sanctioned writer was refused")
        keep = dict(self.mod.ALLOWED)
        try:
            self.mod.ALLOWED.pop("etc/rc.d/S36wan")
            printed, rc = self.check(root)
        finally:
            self.mod.ALLOWED.clear()
            self.mod.ALLOWED.update(keep)
        with self.subTest(case="the same writer is refused once its row is gone"):
            self.assertNotEqual(rc, 0, "a writer whose row is gone passed")
            self.assertIn("S36wan", printed, "the refusal does not name the script")


if __name__ == "__main__":
    unittest.main(verbosity=2)
