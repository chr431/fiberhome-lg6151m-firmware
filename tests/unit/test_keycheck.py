"""tools/check/keycheck.py - the key-custody gate (ADR-0037, audit W12).

The gate's job is to be believeable in two places: CI, where no secret exists,
and the workstation, where the private halves do. These tests pin both tiers'
pure parts against a venue they build themselves, plus one end-to-end run of
the real repository (read-only). One test per shape, and each carries every
refusal that shape has.
"""
from __future__ import annotations

import base64
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))

import keycheck  # noqa: E402


def wire(key: bytes = b"\x01" * 32, kind: bytes = b"ssh-ed25519") -> bytes:
    """An SSH wire key: the type name and the key, each length-prefixed."""
    return (len(kind).to_bytes(4, "big") + kind
            + len(key).to_bytes(4, "big") + key)


def authorized_line(blob: bytes, kind: str = "ssh-ed25519", comment: str = "test") -> str:
    """One authorized_keys line carrying `blob`."""
    return f"{kind} {base64.b64encode(blob).decode()} {comment}\n"


class UsignPublicTests(unittest.TestCase):
    def test_the_public_key_is_a_comment_and_42_base64_bytes(self):
        """parse_usign_public: the well-formed shape returns its 42 bytes; a
        missing comment line, a third line, non-base64 and a wrong length are
        each refused."""
        encoded = base64.b64encode(b"\x02" * keycheck.USIGN_PUB_BYTES).decode()
        text = "untrusted comment: test\n" + encoded + "\n"
        self.assertEqual(keycheck.parse_usign_public(text), b"\x02" * keycheck.USIGN_PUB_BYTES)
        for shape, refused in (("no comment line", "comment: test\n" + encoded + "\n"),
                               ("a third line", "untrusted comment: t\n" + encoded + "\nextra\n"),
                               ("non-base64", "untrusted comment: t\nnot base64!\n")):
            with self.subTest(shape), self.assertRaises(keycheck.CheckError):
                keycheck.parse_usign_public(refused)
        # The length is pinned: the refusal says how many bytes it found.
        short = base64.b64encode(b"\x02" * 41).decode()
        with self.assertRaises(keycheck.CheckError) as ctx:
            keycheck.parse_usign_public("untrusted comment: t\n" + short + "\n")
        self.assertIn("41 bytes", str(ctx.exception))


class AuthorizedKeysTests(unittest.TestCase):
    def test_every_line_is_one_32_byte_ed25519_key(self):
        """parse_authorized_keys: each line yields (type, 32-byte key,
        comment) and a `#` header is skipped; another wire type, a truncated
        blob and a file with no key line are refused."""
        keys = keycheck.parse_authorized_keys(authorized_line(wire())
                                              + authorized_line(wire(b"\x03" * 32)))
        self.assertEqual(keys, [("ssh-ed25519", b"\x01" * 32, "test"),
                                ("ssh-ed25519", b"\x03" * 32, "test")])
        header = keycheck.parse_authorized_keys("# a header\n"
                                                + authorized_line(wire(), comment="agent-1"))
        self.assertEqual(header, [("ssh-ed25519", b"\x01" * 32, "agent-1")])
        # The device trusts nothing else: the refusal names the wire type.
        with self.assertRaises(keycheck.CheckError) as ctx:
            keycheck.parse_authorized_keys(authorized_line(wire(kind=b"ssh-rsa"), kind="ssh-rsa"))
        self.assertIn("not ssh-ed25519", str(ctx.exception))
        for shape, refused in (("a truncated key", authorized_line(wire()[:-1])),
                               ("no key lines", "# nothing here\n")):
            with self.subTest(shape), self.assertRaises(keycheck.CheckError):
                keycheck.parse_authorized_keys(refused)


class PrivateMaterialTests(unittest.TestCase):
    def test_a_key_shape_is_material_and_a_scanners_pattern_is_not(self):
        """private_material: a PEM block with a body and a usign secret's long
        base64 line are material; a scanner's pattern string and a usign
        public key are not. One call over all four: the list is complete."""
        # built by concatenation so this source is not itself a private-key
        # shape for leak_check; the temp files below are the shape under test
        begin = "-----BEGIN " + "OPENSSH PRIVATE KEY-----"
        end = "-----END " + "OPENSSH PRIVATE KEY-----"
        pem = (begin + "\n"
               + "b3BlbnNzaC1rZXktdjEAAAAABG5vbmUAAAAEbm9uZQAAAAAAAAABAAAAMwAAAAtz\n"
               + "c2gtZWQyNTUxOQAAACB4\n"
               + end + "\n")
        pattern = 'PRIVATE_KEY = re.compile(r"-----BEGIN [A-Z ]*PRIVATE KEY-----")\n'
        with tempfile.TemporaryDirectory() as tmp:
            hits = Path(tmp) / "id"
            hits.write_text(pem, encoding="utf-8", newline="\n")
            gate = Path(tmp) / "gate.py"
            gate.write_text(pattern, encoding="utf-8", newline="\n")
            usign = Path(tmp) / "update.key"
            usign.write_text("untrusted comment: k\n" + "A" * 140 + "\n", encoding="utf-8",
                             newline="\n")
            public = Path(tmp) / "update.pub"
            public.write_text("untrusted comment: k\n" + "A" * 56 + "\n", encoding="utf-8",
                              newline="\n")
            self.assertEqual(keycheck.private_material([hits, gate, usign, public]),
                             [str(hits), str(usign)])


class ArchiveTests(unittest.TestCase):
    def test_the_archive_is_7z_with_an_encrypted_header(self):
        """archive_report: a header-encrypted archive reports its size and
        digest; a plaintext marker in it and a file that is not 7z are
        refused."""
        with tempfile.TemporaryDirectory() as tmp:
            sealed = Path(tmp) / "v5_keys.7z"
            sealed.write_bytes(keycheck.ARCHIVE_MAGIC + b"\x00" * 128)
            report = keycheck.archive_report(sealed)
            self.assertEqual(report["size"], 134)
            self.assertEqual(len(report["sha256"]), 64)
            # A filename in the clear means the header is not encrypted.
            loose = Path(tmp) / "v5_keys.7z"
            loose.write_bytes(keycheck.ARCHIVE_MAGIC + b"update.key" + b"\x00" * 64)
            with self.assertRaises(keycheck.CheckError) as ctx:
                keycheck.archive_report(loose)
            self.assertIn("-mhe=on", str(ctx.exception))
            foreign = Path(tmp) / "v5_keys.7z"
            foreign.write_bytes(b"PK\x03\x04")
            with self.assertRaises(keycheck.CheckError):
                keycheck.archive_report(foreign)


class RepositoryTests(unittest.TestCase):
    def test_tier_one_passes_on_this_repository(self):
        """The whole gate over the real tree (read-only): exit 0 and the tier-1
        line. The custody page names every asset (doc_missing), and the gate
        has its row in tools/TOOLS.tsv."""
        result = subprocess.run([sys.executable, str(ROOT / "tools/check/keycheck.py")],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("tier 1 OK", result.stdout)
        complete = "\n".join(keycheck.REQUIRED_DOC_PATHS)
        self.assertEqual(keycheck.doc_missing(complete), [])
        self.assertEqual(keycheck.doc_missing(complete.replace("rootfs/etc/v5/keys/update.pub",
                                                               "somewhere")),
                         ["rootfs/etc/v5/keys/update.pub"])
        rows = (ROOT / "tools" / "TOOLS.tsv").read_text(encoding="utf-8").splitlines()
        self.assertTrue(any(r.split("\t")[:2] == ["keycheck", "tools/check/keycheck.py"]
                            for r in rows))
        keycheck.assert_no_baked_keys("# comment only\n\n")
        with self.assertRaises(keycheck.CheckError):
            keycheck.assert_no_baked_keys(authorized_line(wire()))


if __name__ == "__main__":
    unittest.main()
