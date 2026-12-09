"""tools/build/kernel_build.sh - what the script proves before the first make (ADR-0046).

On 2026-11-28 a kernel was built from the base tree, in the running
generation's build directory, and labelled `g19`: the script's only look at
its input was that a Makefile existed. In the venue
(tests/unit/_kernel_venue.py) `make` is a stand-in that shouts if it is ever
reached. Each refusal is proved with it silent, and the two clocks are proved
with it answering as kbuild would.
"""
from __future__ import annotations

import hashlib
import json
import unittest
from pathlib import Path

import _kernel_venue as v

LEGACY_DATE = "Fri Nov 27 11:55:48 CST 2026"
LEGACY_UTS = "#1 SMP " + LEGACY_DATE
LEGACY_MTIME = "1795751516"


class KernelBuildTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.shared = v.temporary()
        cls.addClassCleanup(cls.shared.cleanup)
        cls.shared_venue = v.make(Path(cls.shared.name))
        v.registered(cls.shared_venue)

    def setUp(self):
        self.tmp = v.temporary()
        self.addCleanup(self.tmp.cleanup)
        self.venue = v.clone(self.shared_venue, Path(self.tmp.name))
        self.tree = v.tree_of(self.venue)
        self.kbuild = Path(self.tmp.name) / "kbuild"
        self.out = Path(self.tmp.name) / "release"
        self.profile = self.venue.repo / v.ki.PROFILE
        self.config = Path(self.tmp.name) / "merged.config"
        merged = self.venue.run("python3", self.venue.repo / "tools" / "build" / "config_merge.py",
                                "--base", self.venue.repo / v.ki.BASE_CONFIG, "--profile", self.profile,
                                "--out", self.config)
        self.assertEqual(merged.returncode, 0, merged.stderr)

    def stamp(self, recipe: str) -> None:
        v.write(self.kbuild / v.ki.KBUILD_STAMP,
                json.dumps({"gen": v.GEN, "recipe": recipe, "tree": str(self.tree)}))

    def test_the_base_tree_is_refused_before_make(self):
        base = Path(self.tmp.name) / "base"
        extracted = self.venue.tool("kernel_base.py", "extract", "--to", base)
        self.assertEqual(extracted.returncode, 0, extracted.stderr)
        self.assertEqual(self.script(src=base).returncode, 1)

    def script(self, shim: str = "fail", *more: str, env: dict | None = None, src: Path | None = None):
        v.make_shims(self.venue.bin, shim)
        result = self.venue.run("sh", v.BUILD / "kernel_build.sh", "--src", src or self.tree,
                                "--out", self.out, "--config", self.config, "--profile", self.profile,
                                "--build", self.kbuild, "--gen", v.GEN, *more,
                                env={"V5_REPO": str(self.venue.repo), **(env or {})})
        self.assertNotIn("MAKE_REACHED", result.stderr, "make ran before the checks were done")
        return result

    def test_a_stamped_directory_of_another_recipe_is_refused(self):
        self.assertEqual(v.prepare(self.venue).returncode, 0)
        self.stamp("f" * 64)
        result = self.script()
        self.assertEqual(result.returncode, 1)
        self.assertIn("stamped for", result.stderr)
        self.assertEqual(json.loads((self.kbuild / v.ki.KBUILD_STAMP).read_text())["recipe"], "f" * 64,
                         "a directory of another recipe is refused, not taken over")

    def test_an_unstamped_directory_is_never_wiped(self):
        self.assertEqual(v.prepare(self.venue).returncode, 0)
        v.write(self.kbuild / "made-by-hand.o", "someone's build")
        refused = self.script()
        self.assertEqual(refused.returncode, 3)
        self.assertIn("carries no .v5-kbuild.json", refused.stderr)
        with_fresh = self.script("--fresh")
        self.assertEqual(with_fresh.returncode, 3)
        self.assertTrue((self.kbuild / "made-by-hand.o").is_file())

    def test_the_clock_is_not_the_callers_to_set(self):
        self.assertEqual(v.prepare(self.venue).returncode, 0)
        refused = self.script(env={"KBUILD_BUILD_TIMESTAMP": "2026-11-28T00:00:00Z"})
        self.assertEqual(refused.returncode, 3)
        self.assertIn("KBUILD_BUILD_TIMESTAMP is set", refused.stderr)

    def test_a_commit_clock_build_records_what_made_it(self):
        self.assertEqual(v.prepare(self.venue).returncode, 0)
        manifest = json.loads((self.tree / v.ki.TREE_MANIFEST).read_text(encoding="utf-8"))
        built = self.script("fake")
        self.assertEqual(built.returncode, 0, built.stderr)
        record = json.loads((self.out / "kernel-build.json").read_text(encoding="utf-8"))
        self.assertEqual(record["recipe"], manifest["recipe"])
        self.assertEqual(record["clock"], "commit")
        self.assertEqual(record["build_timestamp"], manifest["commit_time"])
        self.assertEqual(record["uts_version"], "#1 SMP " + manifest["commit_time"])
        image = f"image of {manifest['commit_time']}\n".encode()
        self.assertEqual((self.out / "Image").read_bytes(), image)
        self.assertEqual(record["image"]["sha256"], hashlib.sha256(image).hexdigest())
        self.assertEqual((record["build_user"], record["build_host"]), ("root", "venue"))
        self.assertTrue((self.out / "modules" / "stamped").is_dir(), "modules install under --out")
        # the same directory serves the same tree again: stamped, not rebuilt from scratch
        again = self.script("fake")
        self.assertEqual(again.returncode, 0, again.stderr)
        # and the record registers as it stands: a build's parts are the
        # recipe's (the first g20 record could not be registered: its config
        # part was shadowed by the two config files)
        registered = self.venue.tool("kernel_generation.py", "register", "--gen", v.GEN,
                                     "--build", self.out / "kernel-build.json")
        self.assertEqual(registered.returncode, 0, registered.stderr)
        row = v.ki.row_for(self.venue.repo, v.GEN)
        self.assertEqual([row[name] for name in v.ki.PARTS], [manifest[name] for name in v.ki.PARTS])
        self.assertEqual(row["image_sha256"], record["image"]["sha256"])

    def test_a_legacy_row_is_reproduced_by_its_two_pins(self):
        self.assertEqual(v.prepare(self.venue).returncode, 0)
        declared = self.venue.tool("kernel_generation.py", "declare", "--gen", v.GEN, "--current",
                                   "--clock", "legacy", "--uts-version", LEGACY_UTS,
                                   "--cpio-mtime", LEGACY_MTIME, "--notes", "a venue row")
        self.assertEqual(declared.returncode, 0, declared.stderr)
        built = self.script("fake")
        self.assertEqual(built.returncode, 0, built.stderr)
        record = json.loads((self.out / "kernel-build.json").read_text(encoding="utf-8"))
        self.assertEqual((record["clock"], record["build_timestamp"]), ("legacy", None))
        self.assertEqual(record["uts_version"], LEGACY_UTS)
        self.assertEqual((self.out / "Image").read_bytes(), f"image of {LEGACY_DATE}\n".encode())
        self.assertIn("-t " + LEGACY_MTIME, (self.kbuild / "usr" / "initramfs_data.cpio").read_text())


if __name__ == "__main__":
    unittest.main()
