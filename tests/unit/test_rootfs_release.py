"""Host unit test for the release image's vendor-userspace rule.

The image is the deliverable, not the tracked overlay: legal-review.md section 3
says a release artifact excludes vendor userspace, and the base image *is* the
vendor rootfs - so a vendor binary inside it survives any overlay change. That is
how `iw` and `libnl-tiny.so.1` were still in alpha.23 after the overlay stopped
staging them (measured with `unsquashfs -ll` on the release image).

These tests cover the strip and the check without building an image and without
squashfs-tools: the listing is injected.
"""
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import rootfs_release as rr  # noqa: E402


class StripVendorTest(unittest.TestCase):
    def test_removes_what_the_base_carries_and_keeps_the_rest(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "usr/sbin").mkdir(parents=True)
            (root / "usr/lib").mkdir(parents=True)
            (root / "usr/sbin/iw").write_bytes(b"vendor")
            (root / "usr/lib/libnl-tiny.so.1").write_bytes(b"vendor")
            (root / "usr/sbin/v5wifid").write_bytes(b"ours")
            (root / "usr/sbin/nft").write_bytes(b"ours")
            self.assertEqual(rr.strip_vendor(root),
                             ["usr/sbin/iw", "usr/lib/libnl-tiny.so.1"])
            self.assertEqual(sorted(p.name for p in (root / "usr/sbin").iterdir()),
                             ["nft", "v5wifid"])
            self.assertEqual(sorted(p.name for p in (root / "usr/lib").iterdir()), [])

    def test_a_second_strip_is_a_no_op(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "usr/sbin").mkdir(parents=True)
            (root / "usr/sbin/iw").write_bytes(b"vendor")
            self.assertEqual(rr.strip_vendor(root), ["usr/sbin/iw"])
            self.assertEqual(rr.strip_vendor(root), [])

    def test_a_symlink_is_removed_not_followed(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "usr/sbin").mkdir(parents=True)
            target = root / "usr/sbin/busybox"
            target.write_bytes(b"ours")
            try:
                (root / "usr/sbin/iw").symlink_to("busybox")
            except (OSError, NotImplementedError):
                self.skipTest("this host cannot create a symlink")
            self.assertEqual(rr.strip_vendor(root), ["usr/sbin/iw"])
            self.assertTrue(target.exists(), "the strip followed the link")
            self.assertFalse(os.path.lexists(root / "usr/sbin/iw"))

    def test_the_deny_list_is_the_two_measured_paths(self):
        self.assertEqual(rr.VENDOR_BINARIES,
                         ("usr/sbin/iw", "usr/lib/libnl-tiny.so.1"))


class ImageEntriesTest(unittest.TestCase):
    def test_both_listing_shapes_are_recognised(self):
        # unsquashfs -l prints paths under 'squashfs-root/'; a listing taken
        # from an extracted tree has no prefix. Neither may slip through.
        self.assertEqual(rr.image_entries([
            "squashfs-root/usr/sbin/iw",
            "usr/lib/libnl-tiny.so.1",
            "squashfs-root/usr/sbin/v5wifid",
            "squashfs-root/usr/lib/libnl-tiny.so.2",
            "squashfs-root/usr/sbin/busybox",
            "",
            "  squashfs-root/usr/sbin/iw  ",
        ]), ["usr/sbin/iw", "usr/lib/libnl-tiny.so.1", "usr/sbin/iw"])

    def test_a_name_that_merely_contains_the_path_is_not_a_match(self):
        self.assertEqual(rr.image_entries([
            "squashfs-root/usr/share/doc/usr/sbin/iw",
            "squashfs-root/usr/lib/libnl-tiny.so.1.bak",
        ]), [])


class VerifyImageTest(unittest.TestCase):
    def test_a_clean_image_passes(self):
        rr.verify_image(Path("x.img"),
                        lister=lambda p: ["squashfs-root/usr/sbin/v5wifid"])

    def test_an_image_with_a_vendor_binary_fails_and_says_why(self):
        with self.assertRaises(rr.VendorBinaryError) as ctx:
            rr.verify_image(Path("x.img"),
                            lister=lambda p: ["squashfs-root/usr/sbin/iw"])
        self.assertIn("usr/sbin/iw", str(ctx.exception))
        self.assertIn("legal-review", str(ctx.exception))

    def test_the_lister_is_given_the_image(self):
        seen = []
        rr.verify_image(Path("img.squashfs"),
                        lister=lambda p: seen.append(p) or [])
        self.assertEqual(seen, [Path("img.squashfs")])

    @unittest.skipUnless(shutil.which("unsquashfs"), "needs squashfs-tools")
    def test_the_real_lister_reads_a_real_image(self):
        # A real listing, when the host can make one: an empty directory is a
        # valid squashfs with no vendor binary in it.
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "tree"
            (src / "usr/sbin").mkdir(parents=True)
            (src / "usr/sbin/v5wifid").write_bytes(b"ours")
            image = Path(td) / "t.squashfs"
            import subprocess
            proc = subprocess.run(["mksquashfs", str(src), str(image),
                                   "-noappend", "-no-progress"],
                                  capture_output=True, text=True)
            if proc.returncode != 0:
                self.skipTest("mksquashfs refused: " + proc.stderr.strip()[:200])
            rr.verify_image(image)

            (src / "usr/sbin/iw").write_bytes(b"vendor")
            image2 = Path(td) / "u.squashfs"
            subprocess.run(["mksquashfs", str(src), str(image2),
                            "-noappend", "-no-progress"],
                           capture_output=True, text=True, check=True)
            with self.assertRaises(rr.VendorBinaryError):
                rr.verify_image(image2)


class WiringTest(unittest.TestCase):
    """The strip and the check must be in the build path, in that order."""

    def test_the_build_strips_the_tree_before_packing_and_checks_the_artifact(self):
        text = (ROOT / "tools/build/rootfs_release.py").read_text(encoding="utf-8")
        pack = text.index('run(["mksquashfs"')
        self.assertLess(text.index("strip_vendor(out, ban)"), pack)
        self.assertGreater(text.index("verify_image(image, ban=ban)"), pack)
        self.assertIn('"vendor_binaries_removed": stripped', text)

    def test_the_pack_pins_every_inode_time_not_just_the_superblock(self):
        # -fstime alone left file mtimes at staging time, so two builds of
        # the same tree differed (measured 2026-11-19). -all-time is the pin.
        text = (ROOT / "tools/build/rootfs_release.py").read_text(encoding="utf-8")
        pack = text[text.index('run(["mksquashfs"'):text.index("], squash_env)")]
        self.assertIn('"-all-time"', pack)
        self.assertIn('"-fstime"', pack)
        self.assertIn('"-comp", "zstd"', pack)
        self.assertIn('"-Xcompression-level", "19"', pack)

    @unittest.skipUnless(shutil.which("mksquashfs"), "needs squashfs-tools")
    def test_two_packs_of_the_same_tree_are_identical(self):
        # The tool's own flags, run twice on the same tree: same bytes.
        import hashlib
        import subprocess
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "tree"
            (src / "etc/v5").mkdir(parents=True)
            (src / "etc/v5-release").write_text("v5\n", encoding="utf-8", newline="\n")
            (src / "usr/sbin").mkdir(parents=True)
            (src / "usr/sbin/v5fw").write_bytes(b"binary")
            shas = []
            for i in (1, 2):
                image = Path(td) / ("t%d.squashfs" % i)
                proc = subprocess.run(
                    ["mksquashfs", str(src), str(image), "-noappend", "-comp", "zstd",
                     "-Xcompression-level", "19", "-b", "131072", "-all-root",
                     "-no-exports", "-no-progress", "-processors", "1",
                     "-all-time", "0", "-fstime", "0"],
                    capture_output=True, text=True)
                if proc.returncode != 0:
                    self.skipTest("mksquashfs refused: " + proc.stderr.strip()[:200])
                shas.append(hashlib.sha256(image.read_bytes()).hexdigest())
            self.assertEqual(shas[0], shas[1])


class OverlayTreeLinksTest(unittest.TestCase):
    """Image-internal symlinks are allowed; host-resolving ones are not."""

    def test_relative_links_resolve_inside_the_staged_tree(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "overlay"
            (src / "lib").mkdir(parents=True)
            (src / "lib/libc.so").write_bytes(b"libc")
            os.symlink("libc.so", src / "lib/ld-musl-aarch64.so.1")
            out = root / "out"
            out.mkdir()
            rows = rr.overlay_tree(out, src)
            self.assertTrue((out / "lib/ld-musl-aarch64.so.1").is_symlink())
            self.assertEqual(os.readlink(out / "lib/ld-musl-aarch64.so.1"), "libc.so")
            self.assertTrue(any(r.get("link") == "libc.so" for r in rows))

    def test_absolute_links_may_name_a_file_the_image_provides(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "overlay"
            (src / "etc/ssl/certs").mkdir(parents=True)
            (src / "etc/ssl/certs/ca-certificates.crt").write_bytes(b"pem")
            os.symlink("/etc/ssl/certs/ca-certificates.crt", src / "etc/ssl/cert.pem")
            out = root / "out"
            out.mkdir()
            rr.overlay_tree(out, src)
            self.assertTrue((out / "etc/ssl/cert.pem").is_symlink())

    def test_a_relative_link_that_escapes_the_tree_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "overlay"
            src.mkdir()
            (root / "outside").write_bytes(b"x")
            os.symlink("../../outside", src / "escape")
            out = root / "out"
            out.mkdir()
            with self.assertRaisesRegex(RuntimeError, "does not resolve in the image"):
                rr.overlay_tree(out, src)

    def test_a_base_symlink_is_replaced_not_written_through(self):
        # The base ships libc.so -> ld-musl-aarch64.so.1; the plane overlay
        # provides libc.so as a file and ld-musl as a link. Writing through
        # the base link would put the payload on ld-musl's old target and
        # then the link pass would replace it - a link cycle with no libc.
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "overlay"
            (src / "lib").mkdir(parents=True)
            (src / "lib/libc.so").write_bytes(b"new libc")
            os.symlink("libc.so", src / "lib/ld-musl-aarch64.so.1")
            out = root / "out"
            (out / "lib").mkdir(parents=True)
            (out / "lib/ld-musl-aarch64.so.1").write_bytes(b"old libc")
            os.symlink("ld-musl-aarch64.so.1", out / "lib/libc.so")
            rr.overlay_tree(out, src)
            self.assertFalse((out / "lib/libc.so").is_symlink())
            self.assertEqual((out / "lib/libc.so").read_bytes(), b"new libc")
            self.assertEqual(os.readlink(out / "lib/ld-musl-aarch64.so.1"), "libc.so")

    def test_an_absolute_link_to_a_missing_path_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "overlay"
            (src / "etc").mkdir(parents=True)
            os.symlink("/etc/ssl/certs/missing.crt", src / "etc/cert.pem")
            out = root / "out"
            out.mkdir()
            with self.assertRaisesRegex(RuntimeError, "does not resolve in the image"):
                rr.overlay_tree(out, src)


class HealthExtraTest(unittest.TestCase):
    ROW = ("service.plane\tprocess\tL2\tpresent\tproc:plane\t-\t5000\t-\t-\t-\t-\t"
           "SEV2\trestart:plane\t-\t-")

    def _registry(self, root: Path) -> Path:
        table = root / "etc/v5/health/checks.tsv"
        table.parent.mkdir(parents=True)
        # The real registry opens with a comment block; the header is the
        # first line that is neither blank nor a comment.
        table.write_text("# v5.health.checks.v1 - test fixture\n#\n# Columns:\n"
                         "id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\t"
                         "max_detect_ms\tstaleness_ms\tdwell_ms\tcoalesce_ms\tsev\t"
                         "verb\tverb_budget\texcludes\n", encoding="utf-8")
        return table

    def test_rows_are_appended_to_the_image_table_only(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out = root / "out"
            table = self._registry(out)
            extra = root / "extra.tsv"
            extra.write_text(self.ROW + "\n", encoding="utf-8")
            tracked = ROOT / "configs/health/checks.tsv"
            before = tracked.read_bytes()
            added = rr.apply_health_extra(out, [extra])
            self.assertEqual(added, [{"path": str(extra), "id": "service.plane"}])
            self.assertIn("service.plane", table.read_text(encoding="utf-8"))
            # The tracked registry is an input to the image, never an output:
            # the stage appends to the image's copy, and a build that edited
            # the repository's table would leave every later image with a row
            # nobody reviewed - and a dirty tree after `git status`.
            self.assertEqual(tracked.read_bytes(), before,
                             "the stage wrote the tracked registry, not the image's copy")

    def test_a_duplicate_id_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out = root / "out"
            table = self._registry(out)
            table.write_text(table.read_text(encoding="utf-8") + self.ROW + "\n",
                             encoding="utf-8")
            extra = root / "extra.tsv"
            extra.write_text(self.ROW + "\n", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "duplicate id"):
                rr.apply_health_extra(out, [extra])

    def test_a_short_row_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out = root / "out"
            self._registry(out)
            extra = root / "extra.tsv"
            extra.write_text("service.plane\tprocess\tL2\n", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "expected 15 columns"):
                rr.apply_health_extra(out, [extra])


class ImageRegistryGateTest(unittest.TestCase):
    """The image's manifests and registry are judged before packing."""

    DATA_FREE = ("data.free\tresource\tL1\tlt:2471952384\tstatvfs:/data\t-\t5000\t-\t"
                 "0\t-\t-\tSEV2\tnone\t-\t-")
    PLANE_ROW = ("service.plane\tprocess\tL2\tpresent\tproc:plane\t-\t5000\t-\t-\t-\t-\t"
                 "SEV2\trestart:plane\t-\t-")

    def _tree(self, root: Path, manifests=("plane",), rows=()) -> Path:
        out = root / "out"
        services = out / "etc/v5/services"
        services.mkdir(parents=True)
        for name in manifests:
            (services / (name + ".svc")).write_text(
                "name = %s\nexec = /usr/sbin/%s\nrequired = 0\n" % (name, name),
                encoding="utf-8")
        health = out / "etc/v5/health"
        health.mkdir(parents=True)
        header = ("id\tkind\tlevel\texpect\tobserve\tproducer\tcadence\tmax_detect_ms\t"
                  "staleness_ms\tdwell_ms\tcoalesce_ms\tsev\tverb\tverb_budget\texcludes")
        (health / "checks.tsv").write_text(
            "\n".join([header, self.DATA_FREE, *rows]) + "\n", encoding="utf-8")
        storage = out / "etc/v5/storage"
        storage.mkdir(parents=True)
        (storage / "classes.tsv").write_text(
            "#reserve_bytes\t83886080\n#partition_bytes\t2555838464\n", encoding="utf-8")
        return out

    def test_a_manifest_with_its_row_passes(self):
        with tempfile.TemporaryDirectory() as td:
            out = self._tree(Path(td), rows=[self.PLANE_ROW])
            self.assertEqual(rr.image_registry_gate(out), 2)

    def test_a_manifest_without_its_row_fails(self):
        with tempfile.TemporaryDirectory() as td:
            out = self._tree(Path(td))
            with self.assertRaisesRegex(RuntimeError, "has no proc:plane row"):
                rr.image_registry_gate(out)

    def test_a_row_without_its_manifest_fails(self):
        with tempfile.TemporaryDirectory() as td:
            ghost = self.PLANE_ROW.replace("plane", "ghost")
            out = self._tree(Path(td), manifests=(), rows=[self.PLANE_ROW, ghost])
            with self.assertRaisesRegex(RuntimeError, "names no manifest"):
                rr.image_registry_gate(out)

class PruneStaleAppletTest(unittest.TestCase):
    """A replaced BusyBox must not leave links to applets it no longer answers.

    The base image is the previous release and an overlay is a layer on top, so
    replacing `bin/busybox` used to leave `/bin/ip -> busybox` behind: a
    dangling path that shadows iproute2's real `/sbin/ip`. Measured, 2026-11-18.
    """

    def _img(self, root: Path) -> Path:
        img = root / "img"
        (img / "bin").mkdir(parents=True)
        (img / "bin" / "busybox").write_bytes(b"bb")
        for name in ("ls", "ip", "sh"):
            (img / "bin" / name).symlink_to("busybox")
        (img / "sbin").mkdir()
        (img / "sbin" / "ip").write_bytes(b"iproute2")  # a real file, not a link
        return img

    def test_a_link_the_new_binary_does_not_answer_is_removed(self):
        with tempfile.TemporaryDirectory() as td:
            img = self._img(Path(td))
            removed = rr.prune_stale_applets(img, {"busybox", "ls", "sh"})
            self.assertEqual(removed, ["bin/ip"])
            self.assertFalse((img / "bin" / "ip").is_symlink() and not (img / "bin" / "ip").exists())
            self.assertFalse((img / "bin" / "ip").exists())
            self.assertTrue((img / "bin" / "ls").is_symlink())

    def test_a_real_file_with_an_applet_name_is_not_touched(self):
        with tempfile.TemporaryDirectory() as td:
            img = self._img(Path(td))
            rr.prune_stale_applets(img, {"busybox"})
            self.assertEqual((img / "sbin" / "ip").read_bytes(), b"iproute2")

    def test_a_link_pointing_somewhere_else_is_not_touched(self):
        with tempfile.TemporaryDirectory() as td:
            img = self._img(Path(td))
            (img / "bin" / "awk").symlink_to("/usr/bin/gawk")
            removed = rr.prune_stale_applets(img, {"busybox"})
            self.assertEqual(removed, ["bin/ip", "bin/ls", "bin/sh"])
            self.assertTrue((img / "bin" / "awk").is_symlink())

    def test_a_second_prune_is_a_no_op(self):
        with tempfile.TemporaryDirectory() as td:
            img = self._img(Path(td))
            rr.prune_stale_applets(img, {"busybox", "ls", "sh"})
            self.assertEqual(rr.prune_stale_applets(img, {"busybox", "ls", "sh"}), [])

    def test_an_absent_directory_is_not_an_error(self):
        with tempfile.TemporaryDirectory() as td:
            self.assertEqual(rr.prune_stale_applets(Path(td), set()), [])


class BusyboxWiringTest(unittest.TestCase):
    """The install and the prune are in the build path, in that order."""

    def test_the_build_installs_then_prunes_and_reports_both(self):
        text = (ROOT / "tools/build/rootfs_release.py").read_text(encoding="utf-8")
        self.assertLess(text.index("install_busybox(out"), text.index("prune_stale_applets(out"))
        self.assertIn("--busybox and --applet-list go together", text)
        self.assertIn('"stale_applets_removed": applets_removed', text)
        self.assertIn('"applets_installed": applets_installed', text)

    def test_the_applet_list_is_the_one_the_build_wrote(self):
        # busybox_build.sh writes "$OUT.links" (one applet per line) next to the
        # binary it produced; the release builder reads exactly that format.
        text = (ROOT / "tools/build/busybox_build.sh").read_text(encoding="utf-8")
        self.assertIn('"$OUT.links"', text)
        self.assertIn("applets: %s", text)
class GuiBundleOverlayTest(unittest.TestCase):
    """The bundle must land where v5webd --www /usr/share/v5web looks for it.

    Measured 2026-11-19: the overlay copied rootfs/usr/share/v5web/... to
    <out>/rootfs/usr/share/v5web/..., so an image built from it had no
    /usr/share/v5web at all and would have served 404 for every page - while
    the dev loop, whose --www pointed into /data, looked fine.
    """

    def test_the_bundle_lands_at_usr_share_v5web_not_under_rootfs(self):
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td) / "repo"
            out = Path(td) / "out"
            (repo / "rootfs/usr/share/v5web/pages").mkdir(parents=True)
            (repo / "rootfs/usr/share/v5web/index.html").write_text("<x>\n", encoding="utf-8")
            (repo / "rootfs/usr/share/v5web/pages/overview.js").write_text(
                "export const x = 1;\n", encoding="utf-8")
            out.mkdir()
            rr.overlay_files(out, repo)
            self.assertTrue((out / "usr/share/v5web/index.html").is_file(),
                            "index.html lands where the daemon serves it")
            self.assertTrue((out / "usr/share/v5web/pages/overview.js").is_file(),
                            "nested page modules keep their shape")
            self.assertFalse((out / "rootfs").exists(),
                             "the repository sleeve never reaches the image")


class OperatorDataMountPointTest(unittest.TestCase):
    """The modem's operator data (the file service's R: drive) is the vendor
    rootfs's vendor/etc/md, bound read-only from p39 at boot (ADR-0049). The
    rootfs is a read-only squashfs, so the image carries the mount point and
    nothing else: no file of the vendor's is packed with it.
    """

    def test_the_image_carries_the_mount_point_and_nothing_under_it(self):
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td) / "repo"
            out = Path(td) / "out"
            out.mkdir()
            copied = rr.overlay_files(out, repo)
            self.assertTrue((out / "vendor/etc/md").is_dir(),
                            "the mount point of the modem's operator data is not in the image")
            self.assertEqual(sorted((out / "vendor").rglob("*")),
                             [out / "vendor/etc", out / "vendor/etc/md"])
            self.assertIn("dir:vendor/etc/md", copied)


class OperatorKeysTest(unittest.TestCase):
    """ADR-0058: a dev image keeps the baked login keys; a prod image carries none."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name) / "repo"
        self.out = Path(self.tmp.name) / "out"
        for rel, text in (("etc/dropbear/authorized_keys", "baked\n"),
                          ("root/.ssh/authorized_keys", "baked-root\n")):
            src = self.repo / "rootfs" / rel
            src.parent.mkdir(parents=True, exist_ok=True)
            src.write_text(text, encoding="utf-8")
            dst = self.out / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text("stale\n", encoding="utf-8")

    def test_dev_copies_the_tracked_keys(self):
        self.assertEqual(rr.install_operator_keys(self.out, self.repo, "dev"),
                         ["+root/.ssh/authorized_keys", "+etc/dropbear/authorized_keys"])
        self.assertEqual((self.out / "root/.ssh/authorized_keys").read_text(encoding="utf-8"),
                         "baked-root\n")
        self.assertEqual((self.out / "etc/dropbear/authorized_keys").read_text(encoding="utf-8"),
                         "baked\n")

    def test_prod_removes_whatever_the_base_carries(self):
        self.assertEqual(rr.install_operator_keys(self.out, self.repo, "prod"),
                         ["-root/.ssh/authorized_keys", "-etc/dropbear/authorized_keys"])
        self.assertFalse((self.out / "root/.ssh/authorized_keys").exists())
        self.assertFalse((self.out / "etc/dropbear/authorized_keys").exists())

    def test_prod_with_no_keys_is_a_no_op(self):
        (self.out / "root/.ssh/authorized_keys").unlink()
        (self.out / "etc/dropbear/authorized_keys").unlink()
        self.assertEqual(rr.install_operator_keys(self.out, self.repo, "prod"), [])


class CopyBinsTest(unittest.TestCase):
    def test_a_symlink_destination_is_replaced_not_written_through(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out = root / "root"
            (out / "usr/sbin").mkdir(parents=True)
            (out / "usr/sbin/dropbear").write_bytes(b"old server")
            try:
                (out / "usr/sbin/dropbearkey").symlink_to("dropbear")
            except (OSError, NotImplementedError):
                self.skipTest("this host cannot create a symlink")
            bin_dir = root / "bin"
            bin_dir.mkdir()
            (bin_dir / "dropbear").write_bytes(b"new server")
            (bin_dir / "dropbearkey").write_bytes(b"key tool")
            rows = rr.copy_bins(out, [bin_dir])
            self.assertEqual((out / "usr/sbin/dropbear").read_bytes(), b"new server")
            self.assertFalse((out / "usr/sbin/dropbearkey").is_symlink())
            self.assertEqual((out / "usr/sbin/dropbearkey").read_bytes(), b"key tool")
            self.assertEqual(len(rows), 2)


if __name__ == "__main__":
    unittest.main()

