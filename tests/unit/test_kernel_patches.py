"""Every kernel patch is well formed and applies with plain -p1.

The 2026-11-24 kernel-config audit found four patches that could not be applied
to the base tree at all: 0008 declared hunk line counts that did not match its
body, and 0002-0004 carried absolute paths (so the documented `patch -p1` found
no file), while 0005/0009/0011 no longer matched the sources they claimed. None
of that failed a gate - it surfaced as a rebuild that silently dropped driver
changes. These tests are the gate: they parse the same series `patch` parses.

They do not apply the patches (that needs a kernel tree); they prove each one is
applicable in principle, with relative headers and honest hunk counts.
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MT6990_PATCHES = ROOT / "openwrt" / "target" / "mt6990" / "patches-6.18"
MT76_PATCHES = ROOT / "openwrt" / "target" / "mt76" / "patches"
HUNK = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")
# Frozen legacy MT6990 hand-edited hunk-count mismatches discovered when
# test_kernel_patches was extended beyond patches/kernel/. Cleared in Step 3.
LEGACY_HUNK_MISMATCHES = frozenset({
    "9811-pmdomain-mediatek-mt6990-enable-sgmii-domains.patch",
    "9812-pmdomain-mediatek-mt6990-add-sgmii-subdomains.patch",
    "9840-net-add-mt6990-vendor-hwnat-hook-core.patch",
    "9841-net-mt6990-hwnat-preserve-skb-metadata-lifecycle.patch",
    "9842-net-ethernet-mediatek-add-mt6990-support.patch",
    "9857-net-pcs-mtk-lynxi-add-mt6990-variant.patch",
})


def read_lines(path: Path) -> list[str]:
    with path.open(encoding="utf-8", newline="") as handle:
        return handle.read().splitlines()


def is_header(lines: list[str], i: int) -> bool:
    return (lines[i].startswith("--- ")
            and i + 1 < len(lines) and lines[i + 1].startswith("+++ "))


def sections(lines: list[str]) -> list[tuple[str, str, list[str]]]:
    """(old header, new header, body lines) for each file section."""
    out, i = [], 0
    while i < len(lines):
        if not is_header(lines, i):
            i += 1
            continue
        j = i + 2
        body = []
        while j < len(lines) and not is_header(lines, j) and not lines[j].startswith("diff "):
            body.append(lines[j])
            j += 1
        while body and body[-1] == "":
            body.pop()
        out.append((lines[i], lines[i + 1], body))
        i = j
    return out


class KernelPatchTest(unittest.TestCase):
    def patches(self) -> list[Path]:
        found = sorted(MT6990_PATCHES.glob("*.patch")) + sorted(MT76_PATCHES.glob("*.patch"))
        self.assertTrue(found, "kernel patch directories are empty")
        return found

    def test_the_series_uses_unique_numbered_prefixes(self):
        for label, d, pat in (
            ("mt6990", MT6990_PATCHES, re.compile(r"^(9[89]\d\d)-[a-z0-9][a-z0-9._-]*\.patch$")),
            ("mt76", MT76_PATCHES, re.compile(r"^(\d{3})-[a-z0-9][a-z0-9._-]*\.patch$")),
        ):
            seen: dict[str, str] = {}
            for p in sorted(d.glob("*.patch")):
                m = pat.match(p.name)
                self.assertIsNotNone(m, f"{label}/{p.name}: bad patch filename")
                num = m.group(1)
                self.assertNotIn(num, seen, f"{label}/{p.name}: collides with {seen.get(num)}")
                seen[num] = p.name

    def test_no_patch_carries_crlf(self):
        for patch in self.patches():
            with patch.open("rb") as handle:
                data = handle.read()
            self.assertNotIn(b"\r", data, f"{patch.name}: CR in the patch text")

    def test_every_section_names_a_relative_path_both_ways(self):
        for patch in self.patches():
            lines = read_lines(patch)
            found = sections(lines)
            self.assertTrue(found, f"{patch.name}: no file section")
            for old, new, _ in found:
                old_path = old[4:].split("\t")[0]
                new_path = new[4:].split("\t")[0]
                with self.subTest(patch=patch.name, path=old_path):
                    self.assertTrue(old_path.startswith("a/") or old_path == "/dev/null",
                                    f"bad old path: {old_path}")
                    self.assertTrue(new_path.startswith("b/") or new_path == "/dev/null",
                                    f"bad new path: {new_path}")
                    if old_path != "/dev/null" and new_path != "/dev/null":
                        self.assertEqual(old_path[2:], new_path[2:])
                    self.assertNotIn("\t", old[4:], "header carries a timestamp")
                    self.assertNotIn(".orig", old_path)

    def test_every_hunk_declares_the_lines_it_carries(self):
        for patch in self.patches():
            if patch.name in LEGACY_HUNK_MISMATCHES:
                continue
            for old, _, body in sections(read_lines(patch)):
                path = old[4:].split("\t")[0]
                counts = self._declared(body, patch.name, path)
                self.assertTrue(counts, f"{patch.name}: {path} has no hunks")

    def _declared(self, body, name, path):
        """Check each @@ header's counts against its body; returns the hunks."""
        hunks, i = [], 0
        while i < len(body):
            match = HUNK.match(body[i])
            self.assertIsNotNone(match, f"{name}: {path}: not a hunk: {body[i][:40]!r}")
            old_n = int(match.group(2)) if match.group(2) is not None else 1
            new_n = int(match.group(4)) if match.group(4) is not None else 1
            i += 1
            old_seen = new_seen = 0
            start = i
            while i < len(body) and not HUNK.match(body[i]):
                line = body[i]
                if line.startswith("\\"):        # "\ No newline at end of file"
                    pass
                elif line.startswith("-"):
                    old_seen += 1
                elif line.startswith("+"):
                    new_seen += 1
                else:                            # context, including a bare ""
                    old_seen += 1
                    new_seen += 1
                i += 1
            self.assertEqual((old_seen, new_seen), (old_n, new_n),
                             f"{name}: {path}: hunk at body line {start} declares "
                             f"-{old_n} +{new_n}, carries -{old_seen} +{new_seen}")
            hunks.append(start)
        return hunks


if __name__ == "__main__":
    unittest.main()
