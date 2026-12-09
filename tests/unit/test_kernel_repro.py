"""tools/build/kernel_repro.py - one command, one verdict on "does this kernel reproduce that one".

The images here are small stand-ins with the three stamps a real arm64
Image carries: the GNU build-id note, the built-in initramfs cpio and the
UTS_VERSION strings. What is proved is the classification: a difference
inside a stamp is reported as one, a byte anywhere else is a refusal, and a
stamp that changed length makes two Images incomparable byte for byte.
"""
from __future__ import annotations

import json
import subprocess
import struct
import sys
import unittest
from pathlib import Path

import _kernel_venue as v
import kernel_repro

UTS = b"#1 SMP Fri Nov 27 11:55:48 CST 2026"
BODY = b"kernel text and data"


def cpio(mtime: int) -> bytes:
    """A newc archive as usr/gen_init_cpio writes the default one: two entries,
    each padded to a 4-byte boundary of the archive."""
    out = bytearray()
    for name in ("dev", "TRAILER!!!"):
        fields = [0, 0o040755, 0, 0, 1, mtime, 0, 0, 0, 0, 0, len(name) + 1, 0]
        out += b"070701" + b"".join(b"%08X" % field for field in fields) + name.encode() + b"\0"
        while len(out) % 4:
            out += b"\0"
    return bytes(out)


def elf(text: bytes, debug: bytes) -> bytes:
    """A little-endian ELF64 file of one loaded section and one debug section."""
    names = b"\0.text\0.debug_info\0.shstrtab\0"
    text_at, debug_at, names_at = 64, 64 + len(text), 64 + len(text) + len(debug)
    table_at = names_at + len(names)

    def section(name, kind, offset, size):
        return struct.pack("<IIQQQQIIQQ", name, kind, 0, 0, offset, size, 0, 0, 1, 0)

    table = [bytes(64), section(1, 1, text_at, len(text)), section(7, 1, debug_at, len(debug)),
             section(20, 3, names_at, len(names))]
    ident = b"\x7fELF" + bytes([2, 1, 1, 0]) + bytes(8)
    # type, machine, version, entry, phoff, shoff, flags, ehsize, phentsize, phnum, shentsize, shnum, shstrndx
    head = struct.pack("<HHIQQQIHHHHHH", 1, 0xB7, 1, 0, 0, table_at, 0, 64, 0, 0, 64, 4, 3)
    return ident + head + text + debug + names + b"".join(table)


def image(uts: bytes = UTS, build_id: bytes = b"\x01" * 20, mtime: int = 0x6B08FE5C,
          body: bytes = BODY) -> bytes:
    return (b"Linux version 6.18.44-v5 (root@venue) (gcc) " + uts + b"\n\0"
            + kernel_repro.NOTE + build_id + b"\0\0" + cpio(mtime) + body)


class ReproTest(unittest.TestCase):
    def setUp(self):
        self.tmp = v.temporary()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.count = 0

    def compare(self, a: bytes, b: bytes, *names: str):
        self.count += 1
        first, second = (self.root / f"a{self.count}", self.root / f"b{self.count}")
        first.write_bytes(a)
        second.write_bytes(b)
        result = self.venue_run("compare", "--a", first, "--b", second, *names)
        return result.returncode, result.stdout + result.stderr

    def venue_run(self, *argv: str):
        return subprocess.run([sys.executable, str(v.BUILD / "kernel_repro.py"), *argv],
                              capture_output=True, text=True)

    def test_identical_images_are_reproduced(self):
        code, text = self.compare(image(), image())
        self.assertEqual(code, 0, text)
        self.assertIn("byte-identical", text)

    def test_a_difference_inside_a_build_stamp_is_one(self):
        code, text = self.compare(image(), image(uts=b"#1 SMP Fri Nov 27 11:55:49 CST 2026",
                                                 build_id=b"\x02" * 20, mtime=0x6B08FE5D))
        self.assertEqual(code, 0, text)
        self.assertIn("build stamp(s) differ, nothing else", text)
        self.assertIn("Fri Nov 27 11:55:48 CST 2026", text)

    def test_a_byte_outside_the_stamps_is_not_reproduced(self):
        # one byte at the end of the image, and one at the start of its body
        for other in (BODY[:-1] + b"D", b"K" + BODY[1:]):
            code, text = self.compare(image(), image(body=other))
            self.assertEqual(code, 1, text)
            self.assertIn("1 bytes outside the stamp regions", text)

    def test_images_of_different_sizes_are_not_reproduced(self):
        code, text = self.compare(image(), image(body=BODY + b"more"))
        self.assertEqual(code, 1, text)
        self.assertIn("the sizes differ", text)

    def test_a_stamp_of_another_length_is_incomparable(self):
        # a legacy clock against a commit clock: `# SMP ` grows, the link moves what follows
        code, text = self.compare(image(uts=b"# SMP "), image())
        self.assertEqual(code, 1, text)
        self.assertIn("incomparable", text)
        self.assertIn("--build-a", text)

    def build_dir(self, name: str, foo: bytes, carrier: bytes = b"", mtime: int = 0x6B08FE5C) -> Path:
        """A build directory's judged part: three stamp carriers, one plain object, two derived files."""
        root = self.root / name
        for rel, content in (("init/version.o", carrier), ("init/version-timestamp.o", carrier),
                             ("usr/initramfs_data.o", cpio(mtime)), ("kernel/foo.o", foo)):
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            # a real ELF is written as it is; a stand-in gets the magic and its name
            path.write_bytes(content if content.startswith(b"\x7fELF\x02\x01")
                             else b"\x7fELF" + rel.encode() + b"\0" + content)
        (root / "vmlinux").write_bytes(b"link output " + foo)
        (root / "kernel/.foo.o.cmd").write_bytes(b"a command line with a path")
        return root

    def test_build_directories_are_judged_object_by_object(self):
        legacy = b"# SMP \0Linux version x # SMP \0"
        commit = b"#1 SMP 2026-11-28T16:00:00Z\0Linux version x #1 SMP 2026-11-28T16:00:00Z\0"
        a = self.build_dir("a", foo=b"int foo = 1;\0", carrier=legacy)
        b = self.build_dir("b", foo=b"int foo = 1;\0", carrier=commit, mtime=0x6C08FE5C)
        result = self.venue_run("compare", "--build-a", a, "--build-b", b)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("3 stamp carrier(s) differ, 1 object(s) the same but for their build stamps",
                      result.stdout)

    def test_an_object_outside_the_stamp_carriers_is_not_reproduced(self):
        a = self.build_dir("a", foo=b"int foo = 1;\0")
        b = self.build_dir("b", foo=b"int foo = 2;\0")
        result = self.venue_run("compare", "--build-a", a, "--build-b", b)
        self.assertEqual(result.returncode, 1)
        self.assertIn("kernel/foo.o", result.stdout)
        self.assertIn("not reproduced", result.stdout)

    def test_an_object_that_differs_in_debug_information_alone_is_the_same(self):
        # DW_AT_comp_dir names the build directory and the build-id hashes it:
        # the same object from another directory, measured 2026-11-29 on g19
        a = self.build_dir("a", foo=elf(b"int foo = 1;\0", debug=b"/root/v5-kbuild/g19"))
        b = self.build_dir("b", foo=elf(b"int foo = 1;\0", debug=b"/root/v5/kbuild/g19"))
        result = self.venue_run("compare", "--build-a", a, "--build-b", b)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("differ in their debug information or build-id alone", result.stdout)
        self.assertNotIn("not reproduced", result.stdout)

    def test_an_object_that_differs_in_a_path_alone_is_the_same(self):
        # the host tools name their sources by absolute path (seven scripts/
        # objects of two builds of one tree, two bytes apart each)
        a = self.build_dir("a", foo=elf(b"/root/v5/kernel/g20/scripts/dtc/util.c\0", debug=b""))
        b = self.build_dir("b", foo=elf(b"/root/v5/kernel/g19/scripts/dtc/util.c\0", debug=b""))
        for directory, gen in ((a, "g20"), (b, "g19")):
            (directory / ".v5-kbuild.json").write_text(
                json.dumps({"gen": gen, "tree": "/root/v5/kernel/" + gen}), encoding="utf-8")
        result = self.venue_run("compare", "--build-a", a, "--build-b", b)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("differ in a path alone", result.stdout)

    def test_an_object_that_differs_in_an_embedded_build_id_alone_is_the_same(self):
        # the vDSO carries its own build-id into vdso-wrap.o
        a = self.build_dir("a", foo=elf(b"vdso" + kernel_repro.NOTE + b"\x01" * 20, debug=b""))
        b = self.build_dir("b", foo=elf(b"vdso" + kernel_repro.NOTE + b"\x02" * 20, debug=b""))
        result = self.venue_run("compare", "--build-a", a, "--build-b", b)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("in an embedded build-id alone", result.stdout)

    def test_an_elf_that_differs_in_a_loaded_section_is_not_reproduced(self):
        a = self.build_dir("a", foo=elf(b"int foo = 1;\0", debug=b"/one"))
        b = self.build_dir("b", foo=elf(b"int foo = 2;\0", debug=b"/one"))
        result = self.venue_run("compare", "--build-a", a, "--build-b", b)
        self.assertEqual(result.returncode, 1)
        self.assertIn("kernel/foo.o", result.stdout)

    def test_a_carrier_that_differs_beyond_its_stamp_is_not_reproduced(self):
        a = self.build_dir("a", foo=b"int foo = 1;\0", carrier=b"# SMP \0")
        b = self.build_dir("b", foo=b"int foo = 1;\0", carrier=b"# SMP \0plus a real change\0")
        result = self.venue_run("compare", "--build-a", a, "--build-b", b)
        self.assertEqual(result.returncode, 1)
        self.assertIn("beyond its stamp", result.stdout)


if __name__ == "__main__":
    unittest.main()
