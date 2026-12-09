"""The reset table is an inventory, so the set it judges must equal the set
that exists (ADR-0043).

configs/reset/paths.tsv is an allowlist of removal: a reset takes what the
`remove` rows name and nothing else. That is safe for anything it does not
name, and it is exactly how a new persisted path could be forgotten: an
operator document added next month under a path no row names would survive
every reset, and nobody would know until a box came back from a customer with
the customer's documents still on it.

So the table is held equal to the tree here, in three ways:

1. every top-level `/data/v5/<name>` the image's own code names (src/, rootfs/,
   configs/) has a row - `remove` or `keep`;
2. every user document and secret the control plane names as stored on the
   box lies under a `remove` row;
3. the rows themselves are well-formed, and the image build installs the
   table and the tool that reads it.
"""
from __future__ import annotations

import re
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import rootfs_release as rr  # noqa: E402

TABLE = ROOT / "configs" / "reset" / "paths.tsv"
CONTROL_PLANE = ROOT / "docs" / "reference" / "control-plane.md"
# Where the image's own code lives. Tests and tools may name any path (a
# venue, an example); these three directories are what the box runs.
CODED_IN = ("src", "rootfs", "configs")
SKIP_SUFFIXES = (".ko", ".img", ".bin", ".pub", ".squashfs", ".pem", ".crt", ".key")
TOP_LEVEL = re.compile(rb"/data/v5/([A-Za-z0-9_.-]+)")
DOCUMENT = re.compile(r"`(?:/data/)?v5/(etc|secrets|plugins|dropbear|stats)/([A-Za-z0-9_.-]+)`")


def rows() -> list[list[str]]:
    out = []
    for line in TABLE.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#") or line.startswith("action\t"):
            continue
        out.append(line.split("\t"))
    return out


def named_in_the_tree() -> dict[str, str]:
    """Top-level /data/v5/<name> -> the first tracked file that names it."""
    found: dict[str, str] = {}
    for base in CODED_IN:
        for p in sorted((ROOT / base).rglob("*")):
            if not p.is_file() or "v5web" in p.parts or p.suffix in SKIP_SUFFIXES:
                continue
            for m in TOP_LEVEL.finditer(p.read_bytes()):
                # a sentence may end right after a path ("... reads
                # /data/v5/etc."), and no persisted name ends in a dot
                found.setdefault(m.group(1).decode().rstrip("."), p.relative_to(ROOT).as_posix())
    return found


class ResetPathsTableTest(unittest.TestCase):
    def test_the_rows_are_well_formed(self):
        table = rows()
        self.assertGreater(len(table), 6)
        seen = set()
        for row in table:
            self.assertEqual(len(row), 5, row)
            action, path, mode, owner, holds = row
            self.assertIn(action, ("remove", "keep"), row)
            self.assertTrue(path.startswith("v5/") and len(path) > 3, "not under v5/: %s" % path)
            self.assertNotIn("..", path)
            self.assertRegex(path, r"^v5/[A-Za-z0-9_./-]+$", path)
            self.assertNotIn(path, seen, "named twice: %s" % path)
            seen.add(path)
            if action == "keep" or mode == "-":
                self.assertEqual(mode, "-", "a keep row or a file carries no mode: %s" % row)
            else:
                self.assertRegex(mode, r"^0[0-7]{3}$", row)
            self.assertTrue(owner and holds, "every row says who owns it and what is in it: %s" % row)
        removed = [r[1] for r in table if r[0] == "remove"]
        # The four the ADR names as the reset's substance.
        for must in ("v5/etc", "v5/secrets", "v5/plugins"):
            self.assertIn(must, removed)
        # And the four it promises are never touched.
        for never in ("v5/update", "v5/rollback", "v5/run", "v5/logs"):
            self.assertNotIn(never, removed, "%s is a remove row" % never)
            self.assertIn(never, [r[1] for r in table], "%s has no keep row" % never)

    def test_every_persisted_path_the_image_names_has_a_row(self):
        tabled = {r[1] for r in rows()}
        missing = {name: where for name, where in named_in_the_tree().items()
                   if "v5/" + name not in tabled}
        self.assertEqual(
            missing, {},
            "a persisted path under /data/v5 has no row in configs/reset/paths.tsv - "
            "add a remove row or a keep row (first file naming each): %s" % missing)

    def test_every_row_names_a_path_the_image_knows(self):
        known = named_in_the_tree()
        for row in rows():
            top = row[1].split("/")[1]
            self.assertIn(top, known, "%s is in the table and nowhere in the image's code" % row[1])

    def test_the_control_planes_documents_all_lie_under_a_remove_row(self):
        removed = [r[1] for r in rows() if r[0] == "remove"]
        text = CONTROL_PLANE.read_text(encoding="utf-8")
        documents = sorted({"v5/%s/%s" % m for m in DOCUMENT.findall(text)})
        self.assertGreaterEqual(len(documents), 7, "the control plane's document paths moved")
        for doc in documents:
            self.assertTrue(any(doc.startswith(rel + "/") for rel in removed),
                            "%s is a user document and no remove row covers it" % doc)

    def test_the_image_build_installs_the_table_and_the_tool(self):
        with tempfile.TemporaryDirectory() as td:
            out = Path(td)
            copied = rr.overlay_files(out, ROOT)
            table = out / "etc/v5/reset/paths.tsv"
            tool = out / "usr/sbin/v5reset"
            self.assertTrue(table.is_file(), "the reset table is not installed")
            self.assertTrue(tool.is_file(), "v5reset is not installed")
            self.assertEqual(table.read_bytes(), TABLE.read_bytes())
            self.assertEqual(tool.read_bytes(), (ROOT / "rootfs/usr/sbin/v5reset").read_bytes())
            self.assertIn(str(TABLE.relative_to(ROOT)), copied)
            self.assertIn("rootfs/usr/sbin/v5reset", copied)
            self.assertIn(str((ROOT / "rootfs/etc/rc.d/S08v5reset").relative_to(ROOT)), copied)


if __name__ == "__main__":
    unittest.main()
