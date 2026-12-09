"""Shared venue for the update-chain script tests.

/usr/sbin/v5update and configs/update/update-init.sh are busybox sh scripts,
so their host tests execute them for real under the workstation's POSIX sh
(Git Bash on Windows, bash anywhere else) with:

- file-backed "partitions" and /data under a mkdtemp venue,
- a fake usign whose signature is sha256(seed + message) - plumbing only;
  the real ed25519 is exercised by usign_build.sh's selftest and on the box,
- stubs for reboot/fsck/mount/sleep that record instead of acting.

The scripts take V5_* env overrides for exactly this venue (their device
defaults are the real paths); a test that needed to patch the script to run
would be testing a copy, not the artifact.
"""
from __future__ import annotations

import hashlib
import re
import shutil
import struct
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
V5UPDATE = ROOT / "rootfs/usr/sbin/v5update"
UPDATE_INIT = ROOT / "configs/update/update-init.sh"


def msys_path(path: Path | str) -> str:
    """Windows path -> the POSIX form Git Bash mounts it at."""
    text = str(path)
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", text)
    if not m:
        return text.replace("\\", "/")
    return "/%s/%s" % (m.group(1).lower(), m.group(2).replace("\\", "/"))


def find_sh() -> str | None:
    return shutil.which("sh")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def fake_rootfs(path: Path, payload: bytes) -> None:
    """A squashfs-shaped file: hsqs magic, bytes_used at 40, padded to 4096.

    Mirrors what mksquashfs actually writes (pinned 2026-11-19: bytes_used
    is the u64 at offset 40, and the file is the superblock value rounded up
    to a 4096 pad) so rootfs_extent() in the scripts reads a real shape.
    """
    used = 4096 + len(payload)
    blob = bytearray((used + 4095) // 4096 * 4096)
    blob[0:4] = b"hsqs"
    struct.pack_into("<Q", blob, 40, used)
    blob[4096:4096 + len(payload)] = payload
    path.write_bytes(bytes(blob))


def make_stub_dir(base: Path, seed: str) -> Path:
    """The PATH-prepend dir: fake usign plus recording stubs."""
    stubs = base / "stubs"
    stubs.mkdir(parents=True, exist_ok=True)
    (stubs / "seed").write_text(seed, encoding="utf-8", newline="\n")

    usign = stubs / "usign"
    usign.write_text(
        "#!/bin/sh\n"
        "# fake usign: sign = sha256(seed + message); verify recomputes it.\n"
        "seed=$(cat \"$(dirname \"$0\")/seed\")\n"
        "mode=$1; s=''; p=''; m=''; x=''\n"
        "shift\n"
        "while [ $# -gt 0 ]; do\n"
        "  case \"$1\" in\n"
        "    -s) s=$2; shift 2 ;;\n"
        "    -p) p=$2; shift 2 ;;\n"
        "    -q) shift ;;\n"
        "    -m) m=$2; shift 2 ;;\n"
        "    -x) x=$2; shift 2 ;;\n"
        "    *) shift ;;\n"
        "  esac\n"
        "done\n"
        "case \"$mode\" in\n"
        "  -G) printf 'untrusted comment: fake\\n%s\\n' \"$seed\" > \"$p\"; printf x > \"$s\"; exit 0 ;;\n"
        "  -S) printf 'untrusted comment: fake\\n%s\\n' \"$(cat \"$s\" \"$m\" | sha256sum | awk '{print $1}')\" > \"$x\"; exit 0 ;;\n"
        "  -V) want=$(sed -n 2p \"$x\"); [ -n \"$want\" ] || exit 1; "
        "got=$(cat \"$(dirname \"$0\")/seed\" \"$m\" | sha256sum | awk '{print $1}'); "
        "[ \"$got\" = \"$want\" ] && exit 0; exit 1 ;;\n"
        "esac\n"
        "exit 9\n",
        encoding="utf-8", newline="\n")
    usign.chmod(0o755)

    for name, body in (
        ("reboot", "printf 'reboot %s\\n' \"$*\" >> \"$(dirname \"$0\")/events\"\n"),
        ("sleep", "exit 0\n"),
        # /init syncs six times around each partition write, and the host
        # sync flushes the whole Windows volume: ~5 s each, measured
        # 2026-11-20, which made this module 163 s of the suite 177 s.
        ("sync", "exit 0\n"),
        ("fsck", "printf 'fsck %s\\n' \"$*\" >> \"$(dirname \"$0\")/events\"\nexit 0\n"),
        ("mount", "printf 'mount %s\\n' \"$*\" >> \"$(dirname \"$0\")/events\"\nexit 0\n"),
    ):
        stub = stubs / name
        stub.write_text("#!/bin/sh\n" + body, encoding="utf-8", newline="\n")
        stub.chmod(0o755)

    # dd passes through and is recorded: which file a script wrote, with which
    # seek and count, and in what order, is the script's behaviour - the update
    # chain's whole safety argument - and this is how a host sees it. When the
    # write is the bootctrl one, the job file is copied into the record first:
    # whether the job was already marked done at that moment is ADR-0014's
    # handshake, and no partition holds it afterwards.
    dd = stubs / "dd"
    dd.write_text(
        "#!/bin/sh\n"
        "printf 'dd %s\\n' \"$*\" >> \"$(dirname \"$0\")/events\"\n"
        "target=''\n"
        "for arg in \"$@\"; do\n"
        "  case \"$arg\" in of=*) target=${arg#of=} ;; esac\n"
        "done\n"
        "if [ -n \"$target\" ] && [ \"$target\" = \"$V5_P1\" ]; then\n"
        "  printf 'bootctrl-write: job was %s\\n' \"$(tr '\\n' ' ' < \"$V5_UPDATE_DIR/pending\" 2>/dev/null)\""
        " >> \"$(dirname \"$0\")/events\"\n"
        "fi\n"
        "for real in /bin/dd /usr/bin/dd; do\n"
        "  [ -x \"$real\" ] && exec \"$real\" \"$@\"\n"
        "done\n"
        "echo 'dd stub: no real dd behind it' >&2\n"
        "exit 127\n",
        encoding="utf-8", newline="\n")
    dd.chmod(0o755)
    return stubs


def sign_with_fake(stubs: Path, manifest: Path) -> None:
    # through sh: the stub has a shebang and POSIX paths, Windows CreateProcess
    # cannot run either directly
    if find_sh() is None:
        raise unittest.SkipTest("no POSIX sh available")
    subprocess.run(
        ["sh", msys_path(stubs / "usign"), "-S", "-s", msys_path(stubs / "seed"),
         "-m", msys_path(manifest), "-x", msys_path(manifest.parent / "manifest.sig")],
        check=True, capture_output=True)


def tar_bundle(out_tar: Path, staging: Path) -> None:
    """Deterministic tar in the member order update_bundle.py writes."""
    members = ["manifest", "manifest.sig", "boot.img", "boot-update.img", "rootfs.squashfs"]
    with tarfile.open(out_tar, "w", format=tarfile.GNU_FORMAT) as tar:
        for name in members:
            path = staging / name
            info = tarfile.TarInfo(name)
            info.size = path.stat().st_size
            info.mtime = 0
            info.mode = 0o644
            info.uid = info.gid = 0
            info.uname = info.gname = ""
            with open(path, "rb") as fh:
                tar.addfile(info, fh)


def run_sh(script: Path, argv: list[str], env_extra: dict[str, str], path_prepend: Path,
           timeout: int = 120) -> subprocess.CompletedProcess:
    """Run a device script under the host sh with the venue's env and PATH."""
    import os
    env = dict(os.environ)
    env.update(env_extra)
    command = 'PATH="%s:$PATH"; exec "$@"' % msys_path(path_prepend)
    return subprocess.run(["sh", "-c", command, "sh", msys_path(script), *argv],
                          capture_output=True, text=True, env=env, timeout=timeout)


class UpdateScriptTests(unittest.TestCase):
    """Base: the whole module skips when no POSIX sh exists (a stripped CI
    image); the text-contract tests that always run live in the concrete
    test modules next to this file."""

    def setUp(self) -> None:
        if find_sh() is None:
            self.skipTest("no POSIX sh available")
        self.venue = Path(tempfile.mkdtemp(prefix="v5update-venue-"))
        self.addCleanup(shutil.rmtree, self.venue, True)
        self.seed = "unit-test-seed"
        self.stubs = make_stub_dir(self.venue, self.seed)
        self.dev = self.venue / "dev"
        self.dev.mkdir()
        self.data = self.venue / "data"
        (self.data / "v5/update").mkdir(parents=True)
        (self.data / "v5/rollback").mkdir(parents=True)
        self.run_dir = self.venue / "run"
        self.run_dir.mkdir()
        self.release = self.venue / "v5-release"
        self.release.write_text('{\n  "version": "5.0.0-alpha.31"\n}\n',
                                encoding="utf-8", newline="\n")
        # the scripts require the pubkey to exist; the fake verify reads the
        # seed from its own dir, so the content only has to be well-formed
        self.pubkey = self.venue / "update.pub"
        self.pubkey.write_text("untrusted comment: fake\n%s\n" % self.seed,
                               encoding="utf-8", newline="\n")

    def mk_part(self, name: str, size: int, fill: bytes = b"\0") -> Path:
        part = self.dev / name
        part.write_bytes(bytes(fill * (size // len(fill) + 1))[:size])
        return part

    def env_for(self, **extra: str) -> dict[str, str]:
        base = {
            "V5_USIGN": self.stubs / "usign",
            "V5_PUBKEY": self.pubkey,
            "V5_RELEASE": self.release,
            "V5_P25": self.dev / "mmcblk0p25",
            "V5_P26": self.dev / "mmcblk0p26",
            "V5_P1": self.dev / "mmcblk0p1",
            "V5_P46": self.dev / "mmcblk0p46",
            "V5_DATA": self.data,
            "V5_RUN": self.run_dir,
            "V5_UPDATE_DIR": self.data / "v5/update",
            "V5_ROLLBACK_DIR": self.data / "v5/rollback",
        }
        out = {k: msys_path(v) for k, v in base.items()}
        # /init resets PATH to /bin (its initramfs world); the venue hands it
        # the stubs plus the host's own tools through V5_PATH.
        out["V5_PATH"] = "%s:%s" % (msys_path(self.stubs), "/usr/bin:/bin")
        out.update(extra)
        return out

    def make_bundle(self, version: str, *, boot: bytes | None = None,
                    boot_update: bytes | None = None,
                    rootfs_payload: bytes | None = None,
                    tamper_rootfs: bool = False) -> Path:
        staging = self.venue / "bundle-src"
        shutil.rmtree(staging, ignore_errors=True)
        staging.mkdir(parents=True)
        (staging / "boot.img").write_bytes(
            boot if boot is not None else b"BOOT-IMG-" + version.encode() + b"\0" * 40)
        (staging / "boot-update.img").write_bytes(
            boot_update if boot_update is not None else b"UPDATE-KERNEL-" + version.encode() + b"\0" * 40)
        rootfs = staging / "rootfs.squashfs"
        fake_rootfs(rootfs, rootfs_payload if rootfs_payload is not None
                    else ("rootfs-of-" + version).encode())
        # NB: a tamper must land AFTER the manifest hashes the artifact, or
        # the bundle would be self-consistent and tamper-proof against
        # nothing - exactly the attack these tests exist to catch.
        tamper_later = tamper_rootfs
        lines = [
            "format=v5.update.v1",
            "version=%s" % version,
            "boot_img=boot.img",
            "boot_size=%d" % (staging / "boot.img").stat().st_size,
            "boot_sha256=%s" % sha256_file(staging / "boot.img"),
            "boot-update_img=boot-update.img",
            "boot-update_size=%d" % (staging / "boot-update.img").stat().st_size,
            "boot-update_sha256=%s" % sha256_file(staging / "boot-update.img"),
            "rootfs_img=rootfs.squashfs",
            "rootfs_size=%d" % rootfs.stat().st_size,
            "rootfs_sha256=%s" % sha256_file(rootfs),
            "created_utc=2026-11-19T00:00:00Z",
        ]
        (staging / "manifest").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
        if tamper_later:
            blob = bytearray(rootfs.read_bytes())
            blob[-1] ^= 0xFF
            rootfs.write_bytes(bytes(blob))
        sign_with_fake(self.stubs, staging / "manifest")
        tar = self.venue / ("update-%s.v5u" % version)
        tar_bundle(tar, staging)
        return tar

    def events(self) -> str:
        path = self.stubs / "events"
        return path.read_text(encoding="utf-8") if path.exists() else ""

    def dd_writes(self) -> list[str]:
        """Every dd that wrote, in order, each as
        'of=<partition name> seek=<n> count=<n>' (seek and count when given).
        A dd that only reads is not a write and is not listed."""
        writes = []
        for line in self.events().splitlines():
            if not line.startswith("dd "):
                continue
            words = [word for word in line.split()[1:] if word.startswith(("seek=", "count="))]
            for word in line.split()[1:]:
                if word.startswith("of="):
                    writes.append(" ".join(["of=" + word[3:].rsplit("/", 1)[-1]] + words))
        return writes

    def bootctrl_write_job(self) -> str:
        """What the job file held at the moment of the bootctrl write (''
        when the script made none)."""
        for line in self.events().splitlines():
            if line.startswith("bootctrl-write: job was "):
                return line[len("bootctrl-write: job was "):]
        return ""
