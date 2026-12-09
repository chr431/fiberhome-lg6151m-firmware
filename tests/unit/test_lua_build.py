"""The Lua build tool: it builds what sources.lock pins, and nothing else.

The build itself is a workstation job (tools/build/lua_build.sh inside WSL,
run by hand or by the image build). What this suite judges is the part that
keeps the image honest - the pin - and it judges it by running the script:
a tarball that is not the pinned one, a tree with no pin, and a target that
does not exist each stop the build before a compiler is ever called.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "build" / "lua_build.sh"
LOCK = ROOT / "sources.lock"


def refusing_path(tmp: Path) -> str:
    """A PATH with what the script needs to refuse, and no curl to fetch with."""
    bin_dir = tmp / "bin"
    bin_dir.mkdir()
    for tool in ("sh", "awk", "cut", "sha256sum"):
        real = shutil.which(tool)
        assert real, "the venue has no " + tool
        (bin_dir / tool).symlink_to(real)
    return str(bin_dir)


def run(path: str, script: Path, root: Path, what: str) -> subprocess.CompletedProcess:
    """The script, with its tree at `root` and only `path` to call on."""
    env = {"ROOT": str(root), "PATH": path}
    return subprocess.run(["sh", str(script), what], env=env, capture_output=True,
                          text=True, encoding="utf-8", errors="replace", timeout=120)


class LuaBuildTool(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = SCRIPT.read_text(encoding="utf-8")

    def test_the_lock_pins_lua_once_and_names_the_tool(self) -> None:
        rows = [line for line in LOCK.read_text(encoding="utf-8").splitlines()
                if line.startswith("lua-")]
        self.assertEqual(len(rows), 1, "exactly one Lua row")
        cols = rows[0].split("\t")
        self.assertRegex(cols[0], r"^lua-5\.4\.\d+$", "the row is named by its release")
        self.assertEqual(cols[2], cols[0][len("lua-"):], "the ref is the release")
        self.assertRegex(cols[3], r"^[0-9a-f]{64}$", "a full SHA-256")
        self.assertEqual(cols[4], "MIT", "the licence is Lua's")
        self.assertIn("lua_build.sh", rows[0], "the row names the script that builds it")
        self.assertIn("ftp/lua-", cols[1], "the URL is upstream's own")

    def test_the_script_pins_nothing_of_its_own(self) -> None:
        """One fact, one place: the row owns the version and the hash. A copy
        in the script would be a second pin, and the two would drift."""
        self.assertNotRegex(self.text, r"[0-9a-f]{64}", "no hash in the script")
        self.assertNotRegex(self.text, r"5\.4\.\d", "no version in the script")
        self.assertIn("sources.lock", self.text, "it reads the lock")

    def test_it_is_a_shell_script_with_errexit(self) -> None:
        self.assertTrue(self.text.startswith("#!/bin/sh\n"), "it is a POSIX shell script")
        self.assertIn("set -eu", self.text, "a failed step stops the build")
        self.assertIn("sha256sum -c", self.text, "the tarball is verified against the lock")

    def test_a_tarball_that_is_not_the_pinned_one_stops_the_build(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = refusing_path(root)
            shutil.copy(LOCK, root / "sources.lock")
            pins = root / "_local" / "work" / "source-built" / "source-pins"
            pins.mkdir(parents=True)
            version = next(line.split("\t")[0] for line in
                           LOCK.read_text(encoding="utf-8").splitlines() if line.startswith("lua-"))
            (pins / (version + ".tar.gz")).write_bytes(b"not lua at all")
            done = run(path, SCRIPT, root, "host")
            self.assertEqual(done.returncode, 1, done.stderr)
            self.assertIn("not the one sources.lock pins", done.stderr)
            self.assertFalse((root / "_local" / "build").exists(),
                             "nothing was unpacked or built")

    def test_a_missing_tarball_with_no_way_to_fetch_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = refusing_path(root)
            shutil.copy(LOCK, root / "sources.lock")
            done = run(path, SCRIPT, root, "host")
            self.assertEqual(done.returncode, 1, done.stderr)
            self.assertIn("missing tarball", done.stderr)

    def test_a_lock_without_a_lua_row_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = refusing_path(root)
            (root / "sources.lock").write_text(
                "name\turl\tref\tsha256\tlicense\tnotes\n", encoding="utf-8")
            done = run(path, SCRIPT, root, "host")
            self.assertEqual(done.returncode, 2, done.stderr)
            self.assertIn("no lua- row", done.stderr)

    def test_a_target_that_does_not_exist_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = refusing_path(root)
            done = run(path, SCRIPT, root, "mips")
            self.assertEqual(done.returncode, 2, done.stderr)
            self.assertIn("usage", done.stderr)

    def test_the_image_build_builds_lua_before_the_services(self) -> None:
        """The host is shipped by build_net.sh, which needs the box's archive:
        the image build makes it first, and build_net.sh looks for it."""
        image = (ROOT / "tools" / "build" / "image_build.py").read_text(encoding="utf-8")
        self.assertIn("lua_build.sh", image, "the image build builds Lua")
        net = (ROOT / "tools" / "build" / "build_net.sh").read_text(encoding="utf-8")
        self.assertIn("_local/build/lua/aarch64", net, "build_net.sh links the pinned archive")


if __name__ == "__main__":
    unittest.main()
