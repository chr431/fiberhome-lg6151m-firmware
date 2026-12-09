"""tools/build/update_bundle.py - the bundle format and its gates.

The signing itself is usign's business (self-tested in usign_build.sh and
exercised on the box); these tests pin what this repo owns: the version
grammar and its order (the mirror of /usr/sbin/v5update's awk), the flat
manifest contract, the 32 MiB boot rule, the MTK-cert assertion, and the
create-then-verify round trip with a stubbed signer - including that a
tampered artifact and a forged signature are both refused.
"""
from __future__ import annotations

import shutil
import struct
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import bootimg  # noqa: E402
import update_bundle as ub  # noqa: E402

PAGE = 2048
PARTITION = 32 * 1024 * 1024
BOOT_CFG = {
    "name": "v5-test", "cmdline": "console=ttyS0", "kernel_addr": 0x40080000,
    "ramdisk_addr": 0, "second_addr": 0, "tags_addr": 0, "page_size": PAGE,
    "os_version": 0, "dtb_addr": 0x1F000000, "partition_size": PARTITION,
    "header_version": 2,
}


def fake_kernel(pad: int = 0) -> bytes:
    """A minimal arm64 Image bootimg.py will pack (magic + image_size)."""
    size = 4096 + pad
    raw = bytearray(size)
    raw[0x38:0x3C] = b"ARM\x64"
    struct.pack_into("<QQQ", raw, 8, 0, size, 0)
    return bytes(raw)


def fake_dtb(tag: bytes = b"g18") -> bytes:
    """A minimal FDT the packer accepts; {tag} makes two DTBs distinguishable."""
    size = 512
    return b"\xd0\x0d\xfe\xed" + struct.pack(">I", size) + tag + b"\0" * (size - 8 - len(tag))


def packed_boot(dtb: bytes, kernel: bytes, partition: bool = True) -> bytes:
    image = bootimg.build_image(kernel, dtb, BOOT_CFG)
    return bootimg.pad_to_partition(image, BOOT_CFG) if partition else image


def with_cert(image: bytes) -> bytes:
    blob = bytearray(image)
    blob[65536:65536 + 9] = b"CERTBYTES"
    return bytes(blob)


class VersionOrderTest(unittest.TestCase):
    def test_grammar(self):
        # The charter's ladder (5.1): a pre-release is alpha, beta or rc, each
        # with an optional .dev.M, and the release itself carries none.
        for good in ("5.0.0-alpha.31", "5.0.0-alpha.32.dev.4", "6.1.3-alpha.900.dev.12",
                     "5.0.0-beta.1", "5.0.0-beta.1.dev.2", "5.0.0-rc.1", "5.0.0-rc.1.dev.3",
                     "5.0.0"):
            ub.parse_version(good)
        for bad in ("5.0.0-beta", "5.0.0-gamma.1", "5.0.0.dev.1", "5.0.0-rc.1.dev",
                    "5.0.0-alpha", "5.0.0-alpha.32.dev",
                    "5.0.0-alpha.32.dev.x", "alpha.31", "5.0.0-alpha.32.dev.1.2"):
            with self.assertRaises(ValueError, msg=bad):
                ub.parse_version(bad)

    def test_dev_sorts_below_its_release(self):
        # AGENTS naming rule: dev images are pre-releases of their number.
        self.assertEqual(ub.version_cmp("5.0.0-alpha.32.dev.1", "5.0.0-alpha.32.dev.2"), -1)
        self.assertEqual(ub.version_cmp("5.0.0-alpha.32.dev.9", "5.0.0-alpha.32"), -1)
        self.assertEqual(ub.version_cmp("5.0.0-alpha.31", "5.0.0-alpha.32.dev.1"), -1)
        self.assertEqual(ub.version_cmp("5.0.0-alpha.32", "5.0.0-alpha.33"), -1)
        self.assertEqual(ub.version_cmp("5.0.0-alpha.32", "5.0.0-alpha.32"), 0)

    def test_the_ladder_is_alpha_beta_rc_then_the_release(self):
        # alpha.N < beta.N < rc.N < x.y.z whatever the numbers, and the
        # release number is compared before any of it.
        ladder = ["5.0.0-alpha.99.dev.9", "5.0.0-alpha.99", "5.0.0-beta.1.dev.1", "5.0.0-beta.1",
                  "5.0.0-beta.9.dev.3", "5.0.0-beta.9", "5.0.0-rc.1.dev.2", "5.0.0-rc.1", "5.0.0"]
        for lower, higher in zip(ladder, ladder[1:]):
            self.assertEqual(ub.version_cmp(lower, higher), -1, (lower, higher))
            self.assertEqual(ub.version_cmp(higher, lower), 1, (lower, higher))
        self.assertEqual(ub.version_cmp("5.0.0-rc.9", "5.0.1-alpha.0"), -1)
    # That the awk in v5update and deploy.py's parser are this grammar too is
    # held by test_version_ladder.py: one table of names, all three executed.


class ManifestTest(unittest.TestCase):
    def test_round_trip_and_duplicates(self):
        text = ub.build_manifest(
            "5.0.0-alpha.32.dev.1",
            {"boot": ("a" * 64, 33554432), "boot-update": ("b" * 64, 9152512),
             "rootfs": ("c" * 64, 16162816)},
            "2026-11-19T00:00:00Z")
        manifest = ub.parse_manifest(text)
        self.assertEqual(manifest["format"], "v5.update.v1")
        self.assertEqual(manifest["boot-update_img"], "boot-update.img")
        version, hashes = ub.check_manifest(manifest)
        self.assertEqual(version, "5.0.0-alpha.32.dev.1")
        self.assertEqual(hashes["rootfs"], ("c" * 64, 16162816))
        with self.assertRaises(ValueError):
            ub.parse_manifest(text + "boot_img=again.img\n")
        with self.assertRaises(ValueError):
            ub.parse_manifest("no equals sign\n")

    def test_check_manifest_refuses_incomplete_or_wrong_shapes(self):
        good = ub.parse_manifest(ub.build_manifest(
            "5.0.0-alpha.32", {"boot": ("a" * 64, 33554432),
                               "boot-update": ("b" * 64, 9152512),
                               "rootfs": ("c" * 64, 16162816)}, "t"))
        for key in list(good):
            broken = dict(good)
            del broken[key]
            with self.assertRaises(ValueError, msg=key):
                ub.check_manifest(broken)
        wrong_boot = dict(good, boot_size="4096")
        with self.assertRaises(ValueError):
            ub.check_manifest(wrong_boot)
        bad_hash = dict(good, rootfs_sha256="z" * 64)
        with self.assertRaises(ValueError):
            ub.check_manifest(bad_hash)
        bad_version = dict(good, version="9.9")
        with self.assertRaises(ValueError):
            ub.check_manifest(bad_version)


class FakeUsign:
    """Stands in for the host usign binary: 'signs' sha256(seed+manifest)."""

    def __init__(self, seed: str = "bundle-test-seed"):
        self.seed = seed

    def __call__(self, args, binary):
        mode = args[0]
        m = Path(args[args.index("-m") + 1])
        x = Path(args[args.index("-x") + 1])
        import hashlib
        if mode == "-S":
            digest = hashlib.sha256((self.seed + m.read_text(encoding="utf-8")).encode()).hexdigest()
            x.write_text("untrusted comment: fake\n%s\n" % digest, encoding="utf-8")
        elif mode == "-V":
            digest = hashlib.sha256((self.seed + m.read_text(encoding="utf-8")).encode()).hexdigest()
            if x.read_text(encoding="utf-8").splitlines()[1] != digest:
                raise RuntimeError("usign -V failed: signature mismatch")


class CreateVerifyTest(unittest.TestCase):
    def setUp(self):
        self.venue = Path(tempfile.mkdtemp(prefix="v5bundle-"))
        self.addCleanup(shutil.rmtree, self.venue, True)
        self.key = self.venue / "update.key"
        self.key.write_text("fake-secret", encoding="utf-8")
        self.pub = self.venue / "update.pub"
        self.pub.write_text("untrusted comment: fake\nbundle-test-seed\n", encoding="utf-8")
        # Real boot v2 containers: creation now reads the DTB out of both
        # (one generation per bundle), so a zero-filled file is not an image.
        self.dtb = fake_dtb()
        self.boot = self.venue / "boot.img"
        self.boot.write_bytes(with_cert(packed_boot(self.dtb, fake_kernel())))
        self.update = self.venue / "boot-update.img"
        self.update.write_bytes(with_cert(packed_boot(self.dtb, fake_kernel(4096), partition=False)))
        self.rootfs = self.venue / "rootfs.squashfs"
        self.rootfs.write_bytes(b"R" * 16162816)
        self.cert = self.venue / "cert1.der"
        self.cert.write_bytes(b"CERTBYTES")
        self._usign = ub.usign
        ub.usign = FakeUsign()
        self.addCleanup(setattr, ub, "usign", self._usign)

    def create(self, *extra):
        out = self.venue / "bundle.v5u"
        rc = ub.main(["create", "--version", "5.0.0-alpha.32.dev.1",
                      "--boot", str(self.boot), "--boot-update", str(self.update),
                      "--rootfs", str(self.rootfs), "--key", str(self.key),
                      "--pubkey", str(self.pub), "--mtk-cert", str(self.cert),
                      "--out", str(out), *extra])
        return rc, out

    def test_create_then_verify_round_trip(self):
        import os
        old_epoch = os.environ.get("SOURCE_DATE_EPOCH")
        os.environ["SOURCE_DATE_EPOCH"] = "1766438400"  # pinned: creation time is a build input
        try:
            rc, out = self.create()
            self.assertEqual(rc, 0)
            self.assertEqual(ub.main(["verify", str(out), "--pubkey", str(self.pub)]), 0)
            # deterministic: same inputs (incl. the epoch), byte-identical bundle
            rc2, out2 = self.create()
            self.assertEqual(rc2, 0)
            self.assertEqual(out.read_bytes(), out2.read_bytes())
        finally:
            if old_epoch is None:
                os.environ.pop("SOURCE_DATE_EPOCH", None)
            else:
                os.environ["SOURCE_DATE_EPOCH"] = old_epoch

    def test_create_refuses_a_boot_image_without_the_mtk_cert(self):
        clean = self.venue / "clean.img"
        clean.write_bytes(b"B" * (32 * 1024 * 1024))
        rc = ub.main(["create", "--version", "5.0.0-alpha.32.dev.1",
                      "--boot", str(clean), "--boot-update", str(self.update),
                      "--rootfs", str(self.rootfs), "--key", str(self.key),
                      "--pubkey", str(self.pub), "--mtk-cert", str(self.cert),
                      "--out", str(self.venue / "x.v5u")])
        self.assertEqual(rc, 2)
        # and refusing to decide at all is also an exit
        rc = ub.main(["create", "--version", "5.0.0-alpha.32.dev.1",
                      "--boot", str(self.boot), "--boot-update", str(self.update),
                      "--rootfs", str(self.rootfs), "--key", str(self.key),
                      "--out", str(self.venue / "y.v5u")])
        self.assertEqual(rc, 2)

    def test_create_refuses_a_non_32mib_boot(self):
        small = self.venue / "small.img"
        small.write_bytes(with_cert(packed_boot(self.dtb, fake_kernel(), partition=False)))
        rc = ub.main(["create", "--version", "5.0.0-alpha.32.dev.1",
                      "--boot", str(small), "--boot-update", str(self.update),
                      "--rootfs", str(self.rootfs), "--key", str(self.key),
                      "--mtk-cert", str(self.cert),
                      "--out", str(self.venue / "z.v5u")])
        self.assertEqual(rc, 2)

    def test_create_refuses_two_generations_in_one_bundle(self):
        # 2026-11-25: a 2026-11-20 update kernel with the g16 DTB rode in every
        # bundle through alpha.38.dev.5, next to a g18 p25. One generation per
        # bundle - phase 2 boots the same board phase 1 leaves behind.
        older = self.venue / "boot-update-g16.img"
        older.write_bytes(with_cert(packed_boot(fake_dtb(b"g16"), fake_kernel(4096),
                                                partition=False)))
        rc = ub.main(["create", "--version", "5.0.0-alpha.32.dev.1",
                      "--boot", str(self.boot), "--boot-update", str(older),
                      "--rootfs", str(self.rootfs), "--key", str(self.key),
                      "--pubkey", str(self.pub), "--mtk-cert", str(self.cert),
                      "--out", str(self.venue / "mixed.v5u")])
        self.assertEqual(rc, 2)

    def test_boot_dtb_reads_through_the_signature_layout(self):
        # a signed image is header + gzip(kernel) + dtb, with the signature
        # appended after the DTB: the DTB is found from the header, not the end
        image = self.venue / "signed-ish.img"
        image.write_bytes(packed_boot(self.dtb, fake_kernel(), partition=False) + b"SIGNATURE")
        size, digest = ub.boot_dtb(image)
        self.assertEqual(size, len(self.dtb))
        self.assertEqual(digest, ub.hashlib.sha256(self.dtb).hexdigest())

    def test_verify_refuses_a_tampered_member(self):
        _, out = self.create()
        # rewrite the rootfs member inside the tar
        swapped = self.venue / "tampered.v5u"
        with tarfile.open(out) as src, tarfile.open(swapped, "w", format=tarfile.GNU_FORMAT) as dst:
            for member in src.getmembers():
                data = src.extractfile(member).read() if member.isfile() else None
                if member.name == "rootfs.squashfs":
                    data = data[:-1] + b"X"
                info = member
                info.uid = info.gid = 0
                info.uname = info.gname = ""
                import io
                dst.addfile(info, io.BytesIO(data) if data is not None else None)
        self.assertEqual(ub.main(["verify", str(swapped), "--pubkey", str(self.pub)]), 1)

    def test_verify_refuses_a_forged_signature(self):
        _, out = self.create()
        other = FakeUsign("attacker-seed")
        ub.usign = other
        rc = ub.main(["verify", str(out), "--pubkey", str(self.pub)])
        self.assertEqual(rc, 1)

    def test_verify_refuses_unexpected_members(self):
        _, out = self.create()
        smuggled = self.venue / "smuggled.v5u"
        with tarfile.open(out) as src, tarfile.open(smuggled, "w", format=tarfile.GNU_FORMAT) as dst:
            import io
            for member in src.getmembers():
                data = src.extractfile(member).read() if member.isfile() else None
                member.uid = member.gid = 0
                member.uname = member.gname = ""
                dst.addfile(member, io.BytesIO(data) if data is not None else None)
            info = tarfile.TarInfo("surprise.sh")
            info.size = 4
            info.mtime = 0
            dst.addfile(info, io.BytesIO(b"boom"))
        self.assertEqual(ub.main(["verify", str(smuggled), "--pubkey", str(self.pub)]), 1)

    def test_v2_symmetric_ab_bundle_create_and_verify(self):
        out = self.venue / "ab-v2.v5u"
        rc = ub.main(["create", "--format", "v2", "--version", "5.0.0-alpha.42.dev.4",
                      "--boot", str(self.boot), "--rootfs", str(self.rootfs),
                      "--key", str(self.key), "--pubkey", str(self.pub),
                      "--mtk-cert", str(self.cert), "--out", str(out)])
        self.assertEqual(rc, 0)
        with tarfile.open(out) as tar:
            names = [m.name for m in tar.getmembers()]
        self.assertEqual(names, ["manifest", "manifest.sig", "boot.img", "rootfs.squashfs"])
        self.assertEqual(ub.main(["verify", str(out), "--pubkey", str(self.pub),
                                  "--mtk-cert", str(self.cert)]), 0)


if __name__ == "__main__":
    unittest.main()
