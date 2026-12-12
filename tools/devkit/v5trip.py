#!/usr/bin/env python3
"""v5trip.py -- unified bidirectional installer and round-trip tool (Stock RP0103 <-> V5).

Replaces the separate legacy `to_v5.py` and `to_stock.py` tools under ADR-0051:
- `to-v5`            Stock RP0103 -> V5 in two hops: LK raw shell writes the
                     active slot in place, then Hop 2 captures the peer stock
                     slot and writes it over key-only SSH. Supports first-time
                     fresh install (auto-pulling RP0103 archive via HTTP depot,
                     staging operator SSH pubkey for keyless prod images, and
                     deriving `vendor-md.sq` from the stock squashfs) as well
                     as fast round-trip return via `/data/v5/roundtrip/ticket.tsv`.
- `to-stock`         V5 -> Stock RP0103 over SSH (`--stage prepare|trigger|all`,
                     no serial required), with optional `--clean-v5-data` for a
                     clean factory restore and `--via serial` disaster fallback.
- `backup`           Forced verified backup of V5 slots/settings (SSH) or stock
                     RP0103 archive/config extraction (`--from-stock`).
- `restore-settings` Restore V5 or stock settings archive with box identity check.
- `verify`           Offline verification of a trip backup, RP0103 stock archive,
                     or V5 boot+rootfs pair / `.v5u` bundle (four-fold gate).
- `status`           Read-only probe of current OS (V5 SSH vs Stock HTTP),
                     slot state, and `/data/v5/roundtrip` return ticket.

Exit codes: 0 success; 1 an unexpected step failure (report.json says which);
2 usage or gate refusal before any write; 3 lock held or device/console
unreachable; 4 verification / backup / web login mismatch; 5 safety/identity
refusal; 6 write or post-boot transition failed; 7 raw-shell session ended
stranded and needs physical power-cycle.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import depot  # noqa: E402
import device_lock  # noqa: E402
import lk_flash  # noqa: E402
import lk_write  # noqa: E402
import rawshell  # noqa: E402
import stock_web  # noqa: E402
import tripbackup  # noqa: E402
from lk_console import Console  # noqa: E402
from sshopts import HOST as DEFAULT_HOST, KEY as DEFAULT_KEY  # noqa: E402

REPO = rawshell.REPO
STOCK_DIR = REPO / "_local" / "backup" / "stock-slot-b"
TRIPS = REPO / "_local" / "backup" / "trips"
ROUNDTRIP = "/data/v5/roundtrip"
STOCK_BOOT = ROUNDTRIP + "/stock-boot.img"
STOCK_ROOTFS = ROUNDTRIP + "/stock-rootfs.img"
TICKET = {"boot": "/data/v5/update/bundle/boot.img",
          "rootfs": "/data/v5/update/bundle/rootfs.squashfs"}
TICKET_TSV = ROUNDTRIP + "/ticket.tsv"
HANG_FILE = "/data/v5/run/boot-hang"
VENDOR_MD = "/data/v5/firmware/vendor-md.sq"
RP0103_BUILDNUM = "92249"
OWNER = "v5trip"
MIB = 1 << 20

STAGE_BYTES = rawshell.PART_BYTES["p26"] + rawshell.PART_BYTES["p25"]
TICKET_BYTES = rawshell.PART_BYTES["p25"] + 24 * MIB
MARGIN_BYTES = 32 * MIB
SETTLE_TRIES = 3
CURL = "LD_LIBRARY_PATH=/fhrom/lib:/fhrom/usr/lib /fhrom/bin/curl -s --connect-timeout 8 --max-time %d"
FREE_CMD = "stat -f -c '%a %S' /data"
V5_DATA_CLEAN_TARGETS = (
    "/data/v5/update",
    "/data/v5/roundtrip",
    "/data/v5/etc",
    "/data/v5/secrets",
    "/data/v5/plugins",
    "/data/v5/cfg",
    "/data/v5/dropbear",
    "/data/v5/firmware",
    "/data/v5/state",
    "/data/v5/boot",
    "/data/v5/storage.pin",
)

TWIN_PAIRS = (
    ("preloader", "/dev/mmcblk0boot0", "/dev/mmcblk0boot1"),
    ("mcf1", "/dev/mmcblk0p7", "/dev/mmcblk0p9"), ("mcf2", "/dev/mmcblk0p8", "/dev/mmcblk0p10"),
    ("md1img", "/dev/mmcblk0p15", "/dev/mmcblk0p28"), ("md1dsp", "/dev/mmcblk0p16", "/dev/mmcblk0p29"),
    ("spmfw", "/dev/mmcblk0p17", "/dev/mmcblk0p30"), ("pi_img", "/dev/mmcblk0p18", "/dev/mmcblk0p31"),
    ("dpm", "/dev/mmcblk0p19", "/dev/mmcblk0p32"), ("medmcu", "/dev/mmcblk0p20", "/dev/mmcblk0p33"),
    ("sspm", "/dev/mmcblk0p21", "/dev/mmcblk0p34"), ("mcupm", "/dev/mmcblk0p22", "/dev/mmcblk0p35"),
    ("lk", "/dev/mmcblk0p23", "/dev/mmcblk0p36"), ("tee", "/dev/mmcblk0p24", "/dev/mmcblk0p37"),
    ("boot", "/dev/mmcblk0p25", "/dev/mmcblk0p38"), ("rootfs", "/dev/mmcblk0p26", "/dev/mmcblk0p39"),
    ("connsys_gnss", "/dev/mmcblk0p14", "/dev/mmcblk0p27"),
)

REBOOT_TEXT = {
    "ssh": "rebooting the box over SSH once the Ctrl-C trap is armed",
    "manual": "open the stock gateway web UI and click Reboot, or power-cycle the box NOW; waiting for LK",
}

STAGE_RC = {
    "trap": 4,
    "backup": 5,
    "ticket": 4,
    "stage": 4,
    "write": 6,
    "hop2": 6,
    "wait": 6,
}

PUBKEY_RE = re.compile(r"^(?:ssh-(?:ed25519|rsa|dss)|ecdsa-sha2-nistp(?:256|384|521)|sk-[^\s]+)\s+[A-Za-z0-9+/=]+(?:\s+.*)?$")


class Refused(Exception):
    """A gate said no; nothing (more) was written."""

    def __init__(self, message: str, exit_code: int | None = None) -> None:
        super().__init__(message)
        self.exit_code = exit_code


# ---------------------------------------------------------------- pure helpers
def parse_kv(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in text.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            out[key.strip()] = value.strip()
    return out


def idle(update_status: str, slot_status: str) -> bool:
    """No pending job and no trial: the only state a slot may be written in."""
    return (parse_kv(update_status).get("pending") == "none"
            and parse_kv(slot_status).get("trial") in (None, "none"))


def try_byte(slot_status: dict, slot: str) -> int:
    """The TRY byte of one slot out of `pri:0x0e try:0x04 succ:0x01`."""
    for word in slot_status.get("slot_" + slot, "").split():
        if word.startswith("try:"):
            return int(word.split(":")[1], 16)
    return -1


def need_bytes(ticket_in_place: bool) -> int:
    return STAGE_BYTES + (0 if ticket_in_place else TICKET_BYTES) + MARGIN_BYTES


def pad_image(extent: Path, out: Path, size: int) -> str:
    """Write the squashfs extent followed by zeros to exactly `size`; return sha256."""
    left = size
    digest = hashlib.sha256()
    with open(extent, "rb") as src, open(out, "wb") as dst:
        for buf in iter(lambda: src.read(1 << 20), b""):
            if len(buf) > left:
                raise Refused("%s is larger than %d bytes" % (extent, size))
            dst.write(buf)
            digest.update(buf)
            left -= len(buf)
        zeros = bytes(1 << 20)
        while left > 0:
            buf = zeros[:min(left, len(zeros))]
            dst.write(buf)
            digest.update(buf)
            left -= len(buf)
    return digest.hexdigest()


def pad_blocks(extent_bytes: int, size: int = rawshell.PART_BYTES["p26"]) -> int:
    """How many 4 KiB zero blocks pad a squashfs extent to the full partition."""
    if extent_bytes % 4096 or not 0 < extent_bytes <= size:
        raise Refused("a squashfs extent of %d bytes cannot be padded to %d" % (extent_bytes, size))
    return (size - extent_bytes) // 4096


def truncate_file(path: Path, length: int) -> None:
    with open(path, "r+b") as fh:
        fh.truncate(length)


def verify_stock_archive(stock_dir: Path, rows: dict) -> tuple[Path, Path]:
    """The RP0103 pair in `stock_dir`, checked against `firmware.lock` rows."""
    boot = stock_dir / "stock-p38-boot_b.img"
    rootfs = stock_dir / "stock-p39-rootfs_b.squashfs"
    for path in (boot, rootfs):
        if not path.is_file():
            raise Refused("stock archive incomplete: %s is missing" % path)
    want_boot = rows["boot_a"]["sha256"]
    want_extent = rows["rootfs_stock_extent"]["sha256"]
    want_part = rows["rootfs_stock"]["sha256"]
    got_boot = rawshell.file_digest(boot)
    got_extent = rawshell.file_digest(rootfs)
    got_part = rawshell.padded_digest(rootfs, rawshell.PART_BYTES["p26"])
    if got_boot != want_boot or got_extent != want_extent or got_part != want_part:
        raise Refused("%s is not the RP0103 pair firmware.lock records (boot %s, rootfs extent %s, "
                      "zero-padded rootfs %s); nothing written"
                      % (stock_dir, "same" if got_boot == want_boot else "DIFFERENT",
                         "same" if got_extent == want_extent else "DIFFERENT",
                         "same" if got_part == want_part else "DIFFERENT"))
    return boot, rootfs


def extract_bundle(bundle: Path, out_dir: Path) -> tuple[Path, Path]:
    """Safely extract `boot.img` and `rootfs.squashfs` from a `.v5u`/`.tar` bundle."""
    if not bundle.is_file():
        raise Refused("bundle not found: %s" % bundle)
    out_dir.mkdir(parents=True, exist_ok=True)
    extracted: dict[str, Path] = {}
    manifest_text = ""
    try:
        with tarfile.open(bundle, "r:*") as tf:
            members = {Path(m.name).name: m for m in tf.getmembers() if m.isfile() and "/" not in m.name.strip("./")}
            for want_name in ("boot.img", "rootfs.squashfs"):
                m = members.get(want_name)
                if m is None:
                    raise Refused("bundle %s is missing %s" % (bundle, want_name))
                src = tf.extractfile(m)
                if src is None:
                    raise Refused("cannot read %s inside %s" % (want_name, bundle))
                dst = out_dir / want_name
                with src, open(dst, "wb") as fh:
                    shutil.copyfileobj(src, fh)
                extracted[want_name] = dst
            if "manifest" in members:
                mf = tf.extractfile(members["manifest"])
                if mf is not None:
                    manifest_text = mf.read().decode("utf-8", "replace")
    except tarfile.TarError as exc:
        raise Refused("bad bundle tar %s: %s" % (bundle, exc)) from exc
    if manifest_text:
        kv = parse_kv(manifest_text)
        for key, fname in (("boot_sha256", "boot.img"), ("rootfs_sha256", "rootfs.squashfs")):
            if key in kv and rawshell.file_digest(extracted[fname]) != kv[key]:
                raise Refused("bundle %s digest mismatch for %s against manifest" % (bundle, fname))
    return extracted["boot.img"], extracted["rootfs.squashfs"]


def load_ledger(repo: Path = REPO) -> str:
    ledger = (repo / "VERSIONS.tsv").read_text(encoding="utf-8")
    for fs_name in ("_local/flash-state.tsv", "flash-state.tsv"):
        if (repo / fs_name).is_file():
            ledger += (repo / fs_name).read_text(encoding="utf-8")
    return ledger


def verify_v5_pair(boot: Path, rootfs: Path, rootfs_sha256s: set[str], ledger: str,
                   allow_custom: bool = False, gate=None) -> dict:
    """Verify a V5 boot+rootfs pair: boot image marker, squashfs extent, ledger, and 4-fold gate."""
    if not rawshell.boot_image_ok(boot):
        raise Refused("%s is not a 32 MiB boot image with ANDROID! and the MTK cert1 marker" % boot)
    extent = rawshell.squashfs_extent_bytes(rootfs)
    if extent is None:
        raise Refused("%s does not start with a squashfs of at most 128 MiB" % rootfs)
    digests = {"boot": rawshell.file_digest(boot), "rootfs": rawshell.file_digest(rootfs),
               "rootfs_bytes": extent}
    if not allow_custom:
        if digests["rootfs"] not in rootfs_sha256s:
            raise Refused("the rootfs sha256 %s is not a deployable row of VERSIONS.tsv "
                          "(pass --allow-custom for a local build)" % digests["rootfs"])
        if digests["boot"] not in ledger:
            raise Refused("the boot sha256 %s is recorded in neither VERSIONS.tsv nor _local/flash-state.tsv "
                          "(pass --allow-custom for a local build)" % digests["boot"])
    if gate is None:
        gate = rawshell.four_fold_gate
    result = gate(rootfs)
    if result is None:
        raise Refused("the four-fold gate could not run (no unsquashfs on this host); nothing written")
    if not result["pass"]:
        raise Refused("the rootfs fails the four-fold gate: %s" % result["checks"])
    return digests


def backup_slot(backup: Path) -> str:
    """The slot the box ran from when the capture was taken."""
    state = backup / "state.txt"
    text = state.read_text(encoding="utf-8", errors="replace") if state.is_file() else ""
    return rawshell.slot_of(rawshell.parse_cmdline(text)) or "a"


def pair_from_backup(backup: Path, out_dir: Path) -> tuple[Path, Path]:
    """Extract the active V5 boot+rootfs pair from a tripbackup capture."""
    out_dir.mkdir(parents=True, exist_ok=True)
    rootfs_part, boot_part = rawshell.SLOT[backup_slot(backup)]
    boot = backup / (boot_part + ".img")
    whole = backup / (rootfs_part + ".img")
    if not boot.is_file() or not whole.is_file():
        raise Refused("%s is not a whole backup (%s.img or %s.img missing)" % (backup, boot_part, rootfs_part))
    rootfs = out_dir / "rootfs-from-backup.squashfs"
    extent = rawshell.squashfs_extent_bytes(whole)
    if extent is None:
        raise Refused("%s does not start with a squashfs" % whole)
    with open(whole, "rb") as src, open(rootfs, "wb") as dst:
        left = extent
        while left > 0:
            buf = src.read(min(left, MIB))
            if not buf:
                raise Refused("%s is shorter than its squashfs extent" % whole)
            dst.write(buf)
            left -= len(buf)
    return boot, rootfs


def read_ssh_pubkey(pubkey_path: Path | None, key_path: Path | None) -> str | None:
    """Load and validate an OpenSSH public key line for Hop 1 staging, or None."""
    cand = pubkey_path
    if cand is None and key_path is not None:
        sib = Path(str(key_path) + ".pub")
        if sib.is_file():
            cand = sib
    if cand is None:
        return None
    if not cand.is_file():
        raise Refused("SSH public key file not found: %s" % cand)
    lines = [ln.strip() for ln in cand.read_text(encoding="utf-8").splitlines()
             if ln.strip() and not ln.strip().startswith("#")]
    if not lines:
        raise Refused("SSH public key file is empty: %s" % cand)
    for ln in lines:
        if not PUBKEY_RE.fullmatch(ln):
            raise Refused("invalid SSH public key line in %s" % cand)
    return "\n".join(lines) + "\n"


def clear_known_host(host: str, known_hosts: Path | None = None) -> None:
    """Remove a stale host-key entry when /data/v5/etc/dropbear was freshly provisioned or wiped.

    `known_hosts` is the repository's `_local/known_hosts` unless a caller
    names another file; the drill passes the path explicitly so a host test
    can judge the re-pin against a fixture instead of the workstation's pin.
    """
    kh = Path(known_hosts) if known_hosts is not None else (
        Path(__file__).resolve().parents[2] / "_local" / "known_hosts")
    if not kh.is_file():
        return
    subprocess.run(
        ["ssh-keygen", "-R", host, "-f", str(kh)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def detect_pc_ip(host: str) -> str | None:
    """The PC's own address on the wire to the box."""
    try:
        local = socket.gethostbyname_ex(socket.gethostname())[2]
    except OSError:
        local = []
    parts = host.split(".")
    prefixes = []
    if len(parts) == 4 and parts[:2] != ["169", "254"]:
        prefixes.append(tuple(parts[:3]))
    for pfx in (("192", "168", "8"), ("192", "168", "9"), ("192", "168", "1"), ("169", "254")):
        if pfx not in prefixes:
            prefixes.append(pfx)
    for pfx in prefixes:
        same = [ip for ip in local if tuple(ip.split(".")[:len(pfx)]) == pfx and len(ip.split(".")) == 4]
        if same:
            return sorted(same)[0]
    for probe in (host, "169.254.9.1"):
        try:
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            sock.settimeout(0.5)
            sock.connect((probe, 9))
            ip = sock.getsockname()[0]
            sock.close()
        except OSError:
            continue
        if ip and not ip.startswith("127."):
            return ip
    return None


def inactive_is_stock(status: dict, peer: str, rows: dict) -> bool:
    return (status.get("slot_%s_boot_sha256" % peer) == rows["boot_a"]["sha256"]
            and status.get("slot_%s_rootfs_sha256" % peer) == rows["rootfs_stock_extent"]["sha256"])


def backup_matches_status(backup: Path, status: dict) -> bool:
    """The capture holds exactly what `v5slot` hashes on the box, slot by slot."""
    for slot, (rootfs_part, boot_part) in rawshell.SLOT.items():
        boot = backup / (boot_part + ".img")
        whole = backup / (rootfs_part + ".img")
        extent_text = status.get("slot_%s_rootfs_bytes" % slot, "")
        if not boot.is_file() or not whole.is_file() or not extent_text.isdigit():
            return False
        try:
            same = (rawshell.file_digest(boot) == status.get("slot_%s_boot_sha256" % slot)
                    and rawshell.prefix_digest(whole, int(extent_text))
                    == status.get("slot_%s_rootfs_sha256" % slot))
        except ValueError:
            return False
        if not same:
            return False
    return True


def twin_report(text: str) -> dict[str, str]:
    out = {}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 4 and parts[3] in ("IDENTICAL", "DIFFERENT"):
            out[parts[0]] = parts[3]
    return out


def hang_request() -> str:
    return "mkdir -p /data/v5/run; echo 3 > %s; sync; cat %s" % (HANG_FILE, HANG_FILE)


def ticket_paths(text: str) -> dict[str, tuple[str, str]]:
    out = {}
    for line in text.replace("\r", "").splitlines():
        cells = line.split("\t")
        if len(cells) == 3 and cells[0] in ("boot", "rootfs"):
            out[cells[0]] = (cells[1], cells[2])
    return out


def ticket_matches(ticket: dict, status: dict, slot: str) -> bool:
    return set(ticket) == {"boot", "rootfs"} and all(
        ticket[name][0] == status.get("slot_%s_%s_sha256" % (slot, name))
        for name in ("boot", "rootfs"))


def ticket_tsv(ticket: dict, digests: dict) -> str:
    return "".join("%s\t%s\t%s\n" % (name, digests[name], ticket[name]) for name in ("boot", "rootfs"))


def box_digests(paths) -> str:
    return "for f in %s; do v5sha256 $f 2>/dev/null || sha256sum $f; done | cut -c1-64" % " ".join(paths)


def whole_reads_cmd(parts: dict) -> str:
    reads = []
    for part, size in parts.items():
        dev = "/dev/mmcblk0%s" % part
        reads.append("B_%s=$(v5sha256 %s %d 2>&1)" % (part, dev, size))
        reads.append("D_%s=$(dd if=%s bs=1M iflag=direct,count_bytes count=%d 2>/dev/null "
                     "| v5sha256 /proc/self/fd/0 %d 2>&1)" % (part, dev, size, size))
    lines = "".join("B %s %%s\\nD %s %%s\\n" % (part, part) for part in parts)
    values = " ".join('"$B_%s" "$D_%s"' % (part, part) for part in parts)
    return "; ".join(reads) + "; printf '" + lines + "' " + values


def parse_whole(text: str) -> dict:
    out: dict = {}
    for line in text.splitlines():
        cells = line.strip().split(" ", 2)
        if len(cells) == 3 and cells[0] in ("B", "D"):
            out.setdefault(cells[1], {})["buffered" if cells[0] == "B" else "direct"] = cells[2].strip()
    return out


def off_reads(reads: dict, want: dict) -> list[str]:
    return ["%s %s" % (part, kind) for part in want for kind in ("buffered", "direct")
            if reads.get(part, {}).get(kind) != want[part]]


def show_reads(reads: dict) -> str:
    return "; ".join("%s buffered=%s direct=%s"
                     % (part, r.get("buffered", "-")[:24], r.get("direct", "-")[:24])
                     for part, r in sorted(reads.items()))


def twins_cmd(pairs=TWIN_PAIRS) -> str:
    return ("H=sha256sum; v5sha256 /proc/uptime >/dev/null 2>&1 && H=v5sha256; "
            "for pair in %s; do set -- $pair; ha=$($H $2 | cut -c1-64); hb=$($H $3 | cut -c1-64); "
            '[ "$ha" = "$hb" ] && v=IDENTICAL || v=DIFFERENT; echo "$1 a=$ha b=$hb $v"; done'
            % " ".join('"%s %s %s"' % pair for pair in pairs))


def plan_for(slot: str, src: dict, sums: dict, stamp: str) -> str:
    rootfs_part, boot_part = rawshell.SLOT[slot]
    return lk_flash.build_plan({rootfs_part: src["rootfs"], boot_part: src["boot"]},
                               {rootfs_part: sums["rootfs"], boot_part: sums["boot"]},
                               slot, True, stamp)


def serial_plan(boot_digest: str, rootfs_digest: str, algo: str, stamp: str) -> str:
    parts = {"p26": STOCK_ROOTFS, "p39": STOCK_ROOTFS, "p25": STOCK_BOOT, "p38": STOCK_BOOT}
    return lk_flash.build_plan(
        parts, {"p26": {algo: rootfs_digest}, "p39": {algo: rootfs_digest},
                "p25": {algo: boot_digest}, "p38": {algo: boot_digest}},
        "a", True, stamp)


def build_vendor_md_from_stock(stock_rootfs: Path, out_path: Path, want_sha256: str | None = None) -> bool:
    """Extract `vendor/etc/md` from RP0103 squashfs and repack with xz deterministic flags."""
    if not stock_rootfs.is_file():
        return False

    def _run_native() -> bool:
        if shutil.which("unsquashfs") is None or shutil.which("mksquashfs") is None:
            return False
        with tempfile.TemporaryDirectory() as td:
            ex = Path(td) / "ex"
            p1 = subprocess.run(["unsquashfs", "-q", "-d", str(ex), str(stock_rootfs), "vendor/etc/md"],
                                capture_output=True, text=True, timeout=180)
            src_md = ex / "vendor" / "etc" / "md"
            if p1.returncode != 0 or not src_md.is_dir():
                return False
            out_path.parent.mkdir(parents=True, exist_ok=True)
            tmp_out = Path(td) / "vendor-md.sq"
            env = dict(os.environ, SOURCE_DATE_EPOCH="0")
            p2 = subprocess.run(
                ["mksquashfs", str(src_md), str(tmp_out), "-noappend", "-comp", "xz", "-b", "131072", "-all-root"],
                env=env, capture_output=True, text=True, timeout=180,
            )
            if p2.returncode != 0 or not tmp_out.is_file():
                return False
            shutil.copyfile(tmp_out, out_path)
            return True

    def _run_wsl() -> bool:
        if os.name != "nt" or shutil.which("wsl") is None:
            return False
        out_path.parent.mkdir(parents=True, exist_ok=True)
        sq_wsl = rawshell._wsl_path(stock_rootfs)
        out_wsl = rawshell._wsl_path(out_path)
        script = (
            "set -e; d=$(mktemp -d); trap 'rm -rf \"$d\"' EXIT; "
            "unsquashfs -q -d \"$d/ex\" \"$1\" vendor/etc/md; "
            "SOURCE_DATE_EPOCH=0 mksquashfs \"$d/ex/vendor/etc/md\" \"$d/md.sq\" "
            "-noappend -comp xz -b 131072 -all-root >/dev/null; "
            "cp \"$d/md.sq\" \"$2\""
        )
        proc = subprocess.run(
            ["wsl", "-d", rawshell.WSL_DISTRO, "--", "sh", "-c", script, "sh", sq_wsl, out_wsl],
            capture_output=True, text=True, timeout=240,
        )
        return proc.returncode == 0 and out_path.is_file()

    ok = _run_native() or _run_wsl()
    if not ok or not out_path.is_file():
        return False
    if want_sha256 and rawshell.file_digest(out_path) != want_sha256:
        return False
    return True


# ---------------------------------------------------------------- raw shell & kicker
def start_kicker(a, log_dir: Path):
    """Trigger the device reboot into LK while the serial Ctrl-C trap is arming."""
    stop = threading.Event()
    if a.reboot != "ssh":
        return stop

    def run() -> None:
        if stop.wait(3.0):
            return
        try:
            proc = subprocess.run(
                tripbackup.ssh_argv(a.host, a.key, "sync; (sleep 4; reboot) >/dev/null 2>&1 &"),
                capture_output=True, text=True, timeout=60,
            )
            print("soft reboot requested over SSH: rc=%d" % proc.returncode, flush=True)
        except Exception as exc:
            print("automatic reboot failed (%s) -- physically power-cycle the box now; trap stays armed"
                  % exc, flush=True)

    threading.Thread(target=run, daemon=True).start()
    return stop


def pull_stock_archive_via_depot(a, raw: rawshell.Raw, slot: str, rows: dict,
                                 stock_dir: Path, report: dict, log_dir: Path) -> tuple[Path, Path]:
    """Pull RP0103 boot + rootfs extent off the box via depot PUT when local archive is absent."""
    pc_ip = getattr(a, "pc_ip", None) or detect_pc_ip(a.host)
    if not pc_ip:
        raise Refused("local stock archive missing at %s and PC Ethernet IP could not be detected "
                      "(pass --pc-ip or provide --stock-dir)" % stock_dir, exit_code=5)
    net = rawshell.network_up(raw, pc_ip)
    if not net:
        raise Refused("local stock archive missing at %s and raw shell has no network carrier "
                      "(connect Ethernet or provide --stock-dir)" % stock_dir, exit_code=5)
    rootfs_part, boot_part = rawshell.SLOT[slot]
    stock_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="stock-pull-", dir=log_dir) as td:
        serve = Path(td) / "serve"
        up = Path(td) / "up"
        serve.mkdir()
        up.mkdir()
        server = depot.Depot(serve, upload_dir=up, host=pc_ip, port=getattr(a, "depot_port", 0) or 0)
        port = server.start()
        try:
            base = "http://%s:%d" % (pc_ip, port)
            rawshell.ensure_block_node(raw, boot_part)
            rawshell.ensure_block_node(raw, rootfs_part)
            want_boot_sha = rows["boot_a"]["sha256"]
            want_part_sha = rows["rootfs_stock"]["sha256"]
            print("pulling RP0103 archive (%s, %s) over HTTP depot to %s ..."
                  % (boot_part, rootfs_part, stock_dir), flush=True)
            out_b, code_b = raw.sh(
                (CURL % 300) + " -T /mnt/d%s %s/up/boot.img?sha256=%s" % (boot_part, base, want_boot_sha),
                wait=360,
            )
            out_r, code_r = raw.sh(
                (CURL % 600) + " -T /mnt/d%s %s/up/rootfs.img?sha256=%s" % (rootfs_part, base, want_part_sha),
                wait=660,
            )
            if code_b != 0 or code_r != 0:
                raise Refused("pulling RP0103 archive over depot failed (boot rc=%d, rootfs rc=%d): %s %s"
                              % (code_b, code_r, out_b[-120:], out_r[-120:]), exit_code=5)
            up_boot = up / "boot.img"
            up_rootfs = up / "rootfs.img"
            if not up_boot.is_file() or not up_rootfs.is_file():
                raise Refused("depot upload did not produce RP0103 boot/rootfs files", exit_code=5)
            extent = rawshell.squashfs_extent_bytes(up_rootfs)
            if extent is None:
                raise Refused("pulled stock rootfs does not carry a valid squashfs header", exit_code=5)
            truncate_file(up_rootfs, extent)
            dst_boot = stock_dir / "stock-p38-boot_b.img"
            dst_rootfs = stock_dir / "stock-p39-rootfs_b.squashfs"
            shutil.copyfile(up_boot, dst_boot)
            shutil.copyfile(up_rootfs, dst_rootfs)
        finally:
            server.stop()
    report["stock_archive_pulled"] = str(stock_dir)
    return verify_stock_archive(stock_dir, rows)


def forced_backup_stock(a, raw: rawshell.Raw, images: dict, slot: str, buildnum: str | None,
                        rows: dict, report: dict, log_dir: Path) -> None:
    """Active slot must match firmware.lock RP0103 rows + BUILDNUM 92249; pull archive & /data/config."""
    rootfs_part, boot_part = rawshell.SLOT[slot]
    hasher = raw.hasher
    # On pure-stock fresh install with an empty/missing --stock-dir, validate active partitions directly
    # against firmware.lock first so we can auto-extract the archive before writing anything.
    got_boot = rawshell.partition_digest(raw, boot_part)
    got_rootfs = rawshell.partition_digest(raw, rootfs_part)
    if images.get("stock_boot") and images.get("stock_rootfs"):
        want_boot = rawshell.file_digest(images["stock_boot"], hasher)
        want_rootfs = rawshell.padded_digest(images["stock_rootfs"], rawshell.PART_BYTES[rootfs_part], hasher)
    elif hasher == "sha256sum":
        want_boot = rows["boot_a"]["sha256"]
        want_rootfs = rows["rootfs_stock"]["sha256"]
    else:
        raise Refused("local stock archive missing and raw shell has no sha256sum to verify against firmware.lock",
                      exit_code=5)
    report["stock_pair"] = {boot_part: [got_boot, want_boot], rootfs_part: [got_rootfs, want_rootfs]}
    if got_boot != want_boot or got_rootfs != want_rootfs:
        raise Refused("forced backup: active pair does not match RP0103 (%s %s, %s %s); nothing written"
                      % (boot_part, "same" if got_boot == want_boot else "DIFFERENT",
                         rootfs_part, "same" if got_rootfs == want_rootfs else "DIFFERENT"),
                      exit_code=5)
    if buildnum != RP0103_BUILDNUM:
        raise Refused("forced backup: /etc/release BUILDNUM %r != RP0103 %s; nothing written"
                      % (buildnum, RP0103_BUILDNUM), exit_code=5)
    if not (images.get("stock_boot") and images.get("stock_rootfs")):
        stock_boot, stock_rootfs = pull_stock_archive_via_depot(a, raw, slot, rows, a.stock_dir, report, log_dir)
        images["stock_boot"], images["stock_rootfs"] = stock_boot, stock_rootfs
    if raw.val("[ -d /mnt/data/config ] && echo yes") == "yes":
        raw.sh("mkdir -p /mnt/data/v5/roundtrip")
        tmp = "/mnt/data/v5/roundtrip/.config.tar"
        _out, code = raw.sh("tar cf %s -C /mnt/data config" % tmp, wait=120)
        notes: dict = {}
        data = rawshell.pull_small(raw, tmp, max_bytes=16 << 20, notes=notes) if code == 0 else None
        raw.sh("rm -f %s" % tmp)
        if data is None:
            report["settings_stock_error"] = notes.get("pull", "tar exited %d" % code)
            raise Refused("forced backup: /data/config could not be pulled (%s); nothing written"
                          % report["settings_stock_error"], exit_code=5)
        (log_dir / "settings-stock.tar").write_bytes(data)
        report["settings_stock_sha256"] = hashlib.sha256(data).hexdigest()
        print("/data/config pulled off the box: %d bytes" % len(data), flush=True)
    else:
        report["settings_stock_sha256"] = None
        print("no /data/config on this box", flush=True)


def stage_ssh_pubkey_raw(con, raw: rawshell.Raw, pubkey_text: str, log_dir: Path, report: dict) -> None:
    """Stage operator SSH pubkey into `/mnt/data/v5/etc/authorized_keys` so keyless prod boots SSH-ready."""
    local_pub = log_dir / "staged_authorized_keys"
    local_pub.write_text(pubkey_text, encoding="utf-8", newline="\n")
    raw.sh("mkdir -p /mnt/data/v5/etc && chmod 755 /mnt/data/v5 /mnt/data/v5/etc")
    if not lk_write.send_file(con, local_pub, "v5/etc/authorized_keys", 1.0):
        raise Refused("failed staging SSH public key to /data/v5/etc/authorized_keys")
    _out, code = raw.sh("chmod 600 /mnt/data/v5/etc/authorized_keys && sync")
    if code != 0:
        raise Refused("failed chmod on staged /mnt/data/v5/etc/authorized_keys")
    want = rawshell.file_digest(local_pub, raw.hasher)
    got = raw.hash_of("/mnt/data/v5/etc/authorized_keys")
    if got != want:
        raise Refused("staged authorized_keys digest mismatch (%s != %s)" % (got, want))
    report["ssh_pubkey_staged"] = want
    print("staged operator SSH public key into /data/v5/etc/authorized_keys", flush=True)


def depot_stage(a, raw: rawshell.Raw, images: dict, want: dict, log_dir: Path, report: dict,
                remote: dict | None = None) -> bool:
    """Pull files from a PC HTTP depot into /mnt/data on the box."""
    remote = remote or {"boot": ROUNDTRIP + "/boot.img", "rootfs": ROUNDTRIP + "/rootfs.squashfs"}
    pc_ip = getattr(a, "pc_ip", None) or detect_pc_ip(a.host)
    if not pc_ip:
        print("depot: the PC has no address on the way to the box; pass --pc-ip", flush=True)
        return False
    staging = Path(tempfile.mkdtemp(prefix="depot-", dir=log_dir))
    shutil.copyfile(images["boot"], staging / "boot.img")
    shutil.copyfile(images["rootfs"], staging / "rootfs.squashfs")
    server = depot.Depot(staging, host=pc_ip, port=getattr(a, "depot_port", 0) or 0)
    try:
        port = server.start()
    except (RuntimeError, OSError):
        fallback_ip = detect_pc_ip(a.host)
        if not fallback_ip or fallback_ip == pc_ip:
            shutil.rmtree(staging, ignore_errors=True)
            raise
        pc_ip = fallback_ip
        server = depot.Depot(staging, host=pc_ip, port=getattr(a, "depot_port", 0) or 0)
        port = server.start()
    try:
        net = rawshell.network_up(raw, pc_ip)
        report["depot_network"] = {"pc_ip": pc_ip, "port": port, "interface": list(net) if net else None}
        if not net:
            print("depot: no interface with a carrier in the raw shell", flush=True)
            return False
        base = "http://%s:%d" % (pc_ip, port)
        ok = True
        for name, served in (("boot", "boot.img"), ("rootfs", "rootfs.squashfs")):
            ok = rawshell.depot_fetch(raw, base + "/" + served, "/mnt" + remote[name], want[name]) and ok
        report["depot_records"] = [dict(r) for r in server.records]
        return ok
    finally:
        server.stop()
        shutil.rmtree(staging, ignore_errors=True)


def obtain_images(a, raw: rawshell.Raw, con, images: dict, log_dir: Path, report: dict) -> dict:
    """Where the box reads the V5 pair from: return ticket, HTTP depot, or serial upload."""
    want = {name: rawshell.file_digest(images[name], raw.hasher) for name in ("boot", "rootfs")}
    report["image_digests"] = want
    src: dict = {}
    if a.transfer == "auto":
        out, code = raw.sh("cat /mnt%s" % TICKET_TSV)
        recorded = ticket_paths(out) if code == 0 else {}
        for name in ("boot", "rootfs"):
            for path in filter(None, (recorded.get(name, (None, None))[1], TICKET[name])):
                if raw.hash_of("/mnt" + path, wait=300) == want[name]:
                    src[name] = path
                    break
        if len(src) != 2:
            src = {}
        if src:
            print("return ticket verified (%s); nothing to transfer" % ", ".join(src.values()), flush=True)
            report["images_from"] = "ticket"
    if not src and a.transfer in ("auto", "depot"):
        raw.sh("mkdir -p /mnt/data/v5/roundtrip")
        if depot_stage(a, raw, images, want, log_dir, report):
            src = {"boot": ROUNDTRIP + "/boot.img", "rootfs": ROUNDTRIP + "/rootfs.squashfs"}
            report["images_from"] = "depot"
    if not src and a.transfer in ("auto", "serial"):
        raw.sh("mkdir -p /mnt/data/v5/roundtrip")
        ok = rawshell.blast_upload(con, images["boot"], "/mnt/data/v5/roundtrip/boot.img", raw.hasher, log=print)
        ok = ok and rawshell.blast_upload(con, images["rootfs"], "/mnt/data/v5/roundtrip/rootfs.squashfs",
                                         raw.hasher, log=print)
        if ok:
            src = {"boot": ROUNDTRIP + "/boot.img", "rootfs": ROUNDTRIP + "/rootfs.squashfs"}
            report["images_from"] = "serial"
    if not src:
        raise Refused("the V5 pair could not be staged on the box; nothing written")
    return src


def phase_serial(a, images: dict, rows: dict, report: dict) -> dict:
    """Hop 1 in one port session: trap LK, raw shell, forced backup, optional SSH key stage, flash."""
    log_dir = Path(a.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    con = Console(a.port, log_dir / ("lk-to-v5-%s.raw" % time.strftime("%Y%m%d-%H%M%S")))
    report["stage"] = "trap"
    caught_lk = False
    try:
        stop = start_kicker(a, log_dir)
        print("arm Ctrl-C trap on %s -- %s" % (a.port, REBOOT_TEXT[a.reboot]), flush=True)
        if not con.trap(a.trap_timeout):
            stop.set()
            raise Refused("TRAP FAILED: LK was not caught on %s within %.0f s" % (a.port, a.trap_timeout))
        stop.set()
        caught_lk = True
        print("LK caught", flush=True)
        if not con.enter_raw_shell():
            raise Refused("RAW SHELL NOT READY")
        print("raw shell up", flush=True)
        lk_write.prepare(con)
        report["stage"] = "backup"
        raw = rawshell.Raw(con)
        if rawshell.pick_hasher(raw) is None:
            raise Refused("the raw shell has neither sha256sum nor md5sum: nothing could be verified")
        cmdline = raw.val("cat /proc/cmdline") or ""
        slot = rawshell.slot_of(rawshell.parse_cmdline(cmdline))
        if slot is None:
            raise Refused("cannot tell the active slot from /proc/cmdline: %r" % cmdline)
        rootfs_part, boot_part = rawshell.SLOT[slot]
        buildnum = rawshell.stock_buildnum(raw)
        bc = rawshell.read_bootctrl(raw)
        report.update(kernel=raw.val("uname -r"), cmdline=cmdline, bootslot=slot, hasher=raw.hasher,
                      stock_buildnum=buildnum, bootctrl_before=bc.hex() if bc else None)
        print("active slot %s (%s + %s); kernel %s; %s; BUILDNUM %s; bootctrl %s"
              % (slot, rootfs_part, boot_part, report["kernel"], raw.hasher, buildnum, report["bootctrl_before"]),
              flush=True)
        raw.sh("mkdir -p /mnt/data/v5/roundtrip")
        peer_rootfs, peer_boot = rawshell.SLOT[rawshell.PEER[slot]]
        report["peer_pair"] = {part: rawshell.partition_digest(raw, part) for part in (peer_boot, peer_rootfs)}
        if a.rehearse:
            if not rawshell.capture_matches_box(raw, Path(a.backup), ("p25", "p26", "p38", "p39"), report):
                raise Refused("forced backup: slot partitions on the box do not match %s; nothing written"
                              % a.backup, exit_code=5)
            print("forced backup: all four slot partitions match %s" % a.backup, flush=True)
        else:
            forced_backup_stock(a, raw, images, slot, buildnum, rows, report, log_dir)
            print("forced backup: active pair verified as RP0103", flush=True)
        if images.get("ssh_pubkey"):
            stage_ssh_pubkey_raw(con, raw, images["ssh_pubkey"], log_dir, report)
        src = obtain_images(a, raw, con, images, log_dir, report)
        warmed = rawshell.warm_rootfs(raw)
        if warmed is None:
            raise Refused("running rootfs could not be warmed into page cache; nothing written")
        print("page cache warmed over %d files" % warmed, flush=True)
        algo = rawshell.ALGO[raw.hasher]
        plan = plan_for(slot, src, {"boot": {algo: report["image_digests"]["boot"]},
                                    "rootfs": {algo: report["image_digests"]["rootfs"]}},
                        time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()))
        (log_dir / "plan.sh").write_text(plan, encoding="utf-8", newline="\n")
        report["stage"] = "write"
        rawshell.push_plan(con, plan, log_dir, a.timeout)
        report["written"] = [rootfs_part, boot_part]
        report["bootctrl_written"] = rawshell.HEALTHY[slot]
        report["stage"] = "hop2"
        return src
    finally:
        try:
            end = rawshell.reboot_session(con, report, caught_lk, hold=a.hold)
        finally:
            con.close()
        report["hop1"] = "rebooting" if end in ("rebooting", "reboot -f", "sysrq") else end
        if end in ("stranded", "held"):
            report["box_needs_hand"] = True


# ---------------------------------------------------------------- SSH transport & V5 ops
def ssh(a, cmd: str) -> str:
    try:
        return tripbackup.run_text(tripbackup.ssh_argv(a.host, a.key, cmd))
    except tripbackup.CommandError as exc:
        raise Refused("the box refused or failed: %s\n%s" % (cmd, exc)) from None


def ssh_ok(a, cmd: str, host: str | None = None) -> bool:
    try:
        tripbackup.run_text(tripbackup.ssh_argv(host or a.host, a.key, cmd))
        return True
    except (tripbackup.CommandError, OSError):
        return False


def wait_ssh(a, timeout: float) -> dict[str, str]:
    end = time.time() + timeout
    last = ""
    while time.time() < end:
        try:
            return rawshell.parse_cmdline(tripbackup.run_text(tripbackup.ssh_argv(a.host, a.key, "cat /proc/cmdline")))
        except (tripbackup.CommandError, OSError) as exc:
            last = str(exc)[:200]
            time.sleep(5)
    raise Refused("the box did not answer SSH on %s within %.0f s (%s)" % (a.host, timeout, last))


def soft_reboot(a) -> None:
    subprocess.run(tripbackup.ssh_argv(a.host, a.key, "sync; (sleep 3; reboot) >/dev/null 2>&1 &"),
                   capture_output=True, text=True, timeout=60)


def free_bytes(a) -> int:
    fields = ssh(a, FREE_CMD).split()
    if len(fields) != 2:
        raise Refused("cannot read free space on /data")
    return int(fields[0]) * int(fields[1])


def push(a, local: Path, remote: str) -> None:
    cmd = [sys.executable, str(REPO / "tools" / "devkit" / "push.py"), "--yes",
           "--host", a.host, "--key", str(a.key),
           "--local", str(local), "--remote", remote, "--skip-if-match"]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=1800)
    print((proc.stdout or "").strip()[-300:], flush=True)
    if proc.returncode != 0:
        raise Refused("push.py could not stage %s (rc %d): %s" % (remote, proc.returncode, proc.stderr[-200:]))


def ensure_vendor_md(a, rows: dict, report: dict, stock_rootfs: Path | None = None,
                     log_dir: Path | None = None) -> None:
    """Ensure `/data/v5/firmware/vendor-md.sq` matches `firmware.lock` and is pinned."""
    want = rows["vendor_md_sq"]["sha256"]
    got = ssh(a, "sha256sum %s 2>&1 | cut -c1-64" % VENDOR_MD).strip()
    if got != want:
        local = Path(a.vendor_md) if a.vendor_md else (a.stock_dir / "vendor-md.sq")
        if (not local.is_file() or rawshell.file_digest(local) != want) and stock_rootfs is not None:
            cand = (log_dir / "vendor-md.sq") if log_dir else local
            if build_vendor_md_from_stock(stock_rootfs, cand, want_sha256=want):
                local = cand
                print("generated vendor-md.sq (%s..) from %s" % (want[:12], stock_rootfs.name), flush=True)
        if not local.is_file() or rawshell.file_digest(local) != want:
            raise Refused("%s is missing on the box and %s is not the vendor-md.sq firmware.lock records"
                          % (VENDOR_MD, local))
        ssh(a, "mkdir -p /data/v5/firmware")
        tripbackup.stream_upload(tripbackup.ssh_argv(a.host, a.key, "cat > %s.part" % VENDOR_MD), local)
        if ssh(a, "sha256sum %s.part | cut -c1-64" % VENDOR_MD).strip() != want:
            raise Refused("vendor-md.sq did not arrive whole")
        ssh(a, "mv -f %s.part %s" % (VENDOR_MD, VENDOR_MD))
    report["vendor_md"] = want
    out = ssh(a, "v5disk pin %s 2>&1 || true" % VENDOR_MD)
    print("vendor-md.sq in place; pin: %s" % out.strip()[-120:], flush=True)


def settings_on_box(a) -> str:
    present = [line.strip() for line in
               ssh(a, tripbackup._probe_cmd(tripbackup.SETTINGS_V5_PATHS)).splitlines() if line.strip()]
    if not present:
        return ""
    return ssh(a, tripbackup._tar_cmd(present, " | sha256sum") + " | cut -c1-64").strip()


def restore_settings_if_needed(a, report: dict) -> None:
    backup = Path(a.settings)
    want = backup / "settings-v5.tgz"
    if not want.is_file():
        raise Refused("%s has no settings-v5.tgz" % backup)
    have = settings_on_box(a)
    report["settings_v5"] = {"box": have, "backup": rawshell.file_digest(want)}
    if have == report["settings_v5"]["backup"]:
        print("V5 settings on the box match the backup; nothing restored", flush=True)
        return
    rc = tripbackup.restore_settings(backup, "v5", a.host, a.key, True)
    if rc != 0:
        raise Refused("restoring V5 settings failed (rc %d)" % rc)
    print("V5 settings restored from %s; rebooting so services read them" % backup, flush=True)
    soft_reboot(a)
    time.sleep(20)
    wait_ssh(a, a.ssh_wait)
    report["settings_v5"]["restored"] = True


def phase_ssh(a, images: dict, src: dict, rows: dict, report: dict) -> None:
    """Hop 2: V5 is up on the active slot; capture the peer stock slot, then write V5 into it."""
    cmd = wait_ssh(a, a.ssh_wait)
    slot = rawshell.slot_of(cmd)
    if slot != report["bootslot"]:
        raise Refused("box came back on slot %r, not written slot (%r)" % (slot, report["bootslot"]))
    report["state_hop1"] = ssh(a, "v5update status; v5slot status --hashes")
    print(report["state_hop1"], flush=True)
    peer_rootfs, peer_boot = rawshell.SLOT[rawshell.PEER[slot]]
    TRIPS.mkdir(parents=True, exist_ok=True)
    out_dir = TRIPS / (time.strftime("%Y%m%d-%H%M%S") + "-to-v5-peer")
    rc = tripbackup.capture(a.host, a.key, [peer_boot, peer_rootfs], out_dir)
    if rc != 0:
        raise Refused("forced backup of peer slot failed (rc %d); it was not written" % rc, exit_code=5)
    report["peer_backup"] = str(out_dir)
    print("peer slot captured whole into %s" % out_dir, flush=True)
    ensure_vendor_md(a, rows, report, stock_rootfs=images.get("stock_rootfs"), log_dir=Path(a.log_dir))
    boot_sha = rawshell.file_digest(images["boot"])
    rootfs_sha = rawshell.file_digest(images["rootfs"])
    out = ssh(a, "v5slot write-inactive --boot %s --rootfs %s --boot-sha256 %s --rootfs-sha256 %s --yes"
              % (src["boot"], src["rootfs"], boot_sha, rootfs_sha))
    print(out.strip(), flush=True)
    status = parse_kv(ssh(a, "v5slot status --hashes"))
    peer = rawshell.PEER[slot]
    if status.get("slot_%s_boot_sha256" % peer) != boot_sha or status.get("slot_%s_rootfs_sha256" % peer) != rootfs_sha:
        raise Refused("peer slot does not read back as V5 pair: %s" % status)
    if slot == "b":
        print(ssh(a, "v5slot switch a --yes").strip(), flush=True)
        soft_reboot(a)
        time.sleep(20)
        if rawshell.slot_of(wait_ssh(a, a.ssh_wait)) != "a":
            raise Refused("the box did not come back on slot a")
    if a.settings:
        restore_settings_if_needed(a, report)
    report["state_final"] = ssh(a, "v5update status; v5slot status --hashes")
    print(report["state_final"], flush=True)


def verify_whole(a, parts: dict, want: dict, report: dict, what: str) -> dict:
    """Verify every partition whole via both page-cache (`v5sha256`) and `O_DIRECT` medium read."""
    seen, raws = [], []
    reads: dict = {}
    off: list[str] = []
    for attempt in range(SETTLE_TRIES):
        raw_text = ssh(a, whole_reads_cmd(parts))
        raws.append(raw_text)
        reads = parse_whole(raw_text)
        seen.append(reads)
        report["readback"] = {"what": what, "tries": attempt + 1, "reads": seen, "raw": raws}
        off = off_reads(reads, want)
        if not off:
            return reads
        medium_right = all(reads.get(part, {}).get("direct") == want[part] for part in parts)
        if medium_right and attempt + 1 < SETTLE_TRIES:
            print("read-back %s off (%s), medium matches: reading again" % (what, ", ".join(off)), flush=True)
            time.sleep(2)
            continue
        break
    raise Refused("%s does not read whole as firmware.lock says (%s): %s"
                  % (what, ", ".join(off), show_reads(reads)))


def stock_pair(a, peer: str, rows: dict, report: dict, what: str) -> dict:
    boot_part, rootfs_part = rawshell.SLOT[peer][1], rawshell.SLOT[peer][0]
    return verify_whole(a, {boot_part: rawshell.PART_BYTES[boot_part], rootfs_part: rawshell.PART_BYTES[rootfs_part]},
                        {boot_part: rows["boot_a"]["sha256"], rootfs_part: rows["rootfs_stock"]["sha256"]},
                        report, what)


def preflight(a, report: dict) -> str:
    update = ssh(a, "v5update status")
    status_text = ssh(a, "v5slot status --hashes")
    print(update.strip(), flush=True)
    print(status_text.strip(), flush=True)
    report["update_before"], report["slot_before"] = update, status_text
    if not idle(update, status_text):
        raise Refused("the box has a pending job or uncommitted trial; finish it first")
    slot = parse_kv(status_text).get("active_slot")
    if slot not in rawshell.SLOT:
        raise Refused("cannot tell active slot from v5slot status")
    return slot


def wait_for_stock(a, report: dict) -> str:
    """Wait for SSH to stop and stock HTTP UI to answer (using DHCP lease gateway)."""
    end = time.time() + a.wait
    went_down = False
    iface = stock_web.interface_to(a.host, stock_web.routes())
    report["pc_interface"] = iface
    while time.time() < end:
        if not went_down:
            if ssh_ok(a, "cat /proc/cmdline"):
                time.sleep(5)
                continue
            went_down = True
            report["down_at"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
            print("the box is down (no SSH) at %s" % report["down_at"], flush=True)
        time.sleep(10)
        cmd = None
        try:
            cmd = tripbackup.run_text(tripbackup.ssh_argv(a.host, a.key, "cat /proc/cmdline"))
        except (tripbackup.CommandError, OSError):
            pass
        if cmd:
            slot = rawshell.slot_of(rawshell.parse_cmdline(cmd))
            print("SSH is back on slot %r: V5 answered, stock slot did not take over" % slot, flush=True)
            report["outcome"] = "v5 on slot %s" % slot
            return "v5"
        table = stock_web.routes()
        candidates = stock_web.discover_hosts(preferred_host=a.host, stock_host=a.stock_host, table=table)
        for host in candidates:
            page = stock_web.http_answers("http://%s/" % host)
            if not page:
                continue
            print("HTTP answers with %d on %s after the reboot" % (page[0], host), flush=True)
            if stock_web.page_names_v5(page[1]) is True:
                report["outcome"] = "v5"
                return "v5"
            time.sleep(a.settle)
            if ssh_ok(a, "cat /proc/cmdline") or ssh_ok(a, "cat /proc/cmdline", host):
                print("SSH answers too: that is V5 again", flush=True)
                report["outcome"] = "v5"
                return "v5"
            report["outcome"] = {"address": host, "http_status": page[0],
                                 "page_is_v5": stock_web.page_names_v5(page[1]),
                                 "ssh": "silent", "at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
            print("HTTP answers and SSH is silent: vendor RP0103 is up on %s" % host, flush=True)
            return "stock"
    report["outcome"] = "timeout"
    raise Refused("nothing answered for %.0f s after the reboot" % a.wait)


# ---------------------------------------------------------------- subcommands
def cmd_to_v5(a, report: dict) -> int:
    rows = rawshell.lock_rows()
    log_dir = Path(a.log_dir)
    if a.rehearse:
        if not a.backup:
            raise Refused("--rehearse writes the active pair: pass --backup <tripbackup-dir>", exit_code=2)
        stock_boot, stock_rootfs = None, None
    else:
        try:
            stock_boot, stock_rootfs = verify_stock_archive(a.stock_dir, rows)
        except Refused:
            stock_boot, stock_rootfs = None, None
            print("note: %s has no complete RP0103 archive yet; Hop 1 will pull & verify it from the box"
                  % a.stock_dir, flush=True)
    if a.bundle:
        b_path, r_path = extract_bundle(a.bundle, log_dir / "bundle")
        images = {"boot": b_path, "rootfs": r_path}
    elif a.boot and a.rootfs:
        images = {"boot": a.boot, "rootfs": a.rootfs}
    elif a.backup:
        images = dict(zip(("boot", "rootfs"), pair_from_backup(a.backup, log_dir)))
    else:
        raise Refused("give --bundle, --boot + --rootfs, or --backup", exit_code=2)

    if a.restore_settings and not a.settings:
        if a.backup and (a.backup / "settings-v5.tgz").is_file():
            a.settings = a.backup
        else:
            raise Refused("--restore-settings requires --settings <dir> or a --backup containing settings-v5.tgz",
                          exit_code=2)

    digests = verify_v5_pair(images["boot"], images["rootfs"], rawshell.versions_rootfs_sha256s(),
                             load_ledger(), allow_custom=a.allow_custom)
    ssh_pubkey = read_ssh_pubkey(a.ssh_pubkey, a.key)
    images["stock_boot"], images["stock_rootfs"] = stock_boot, stock_rootfs
    images["ssh_pubkey"] = ssh_pubkey
    report["v5_pair"] = digests
    print("V5 pair verified (%s, 4-fold gate passed): boot %s.. rootfs %s.."
          % ("custom" if a.allow_custom else "ledger", digests["boot"][:12], digests["rootfs"][:12]),
          flush=True)

    src = phase_serial(a, images, rows, report)
    if report.get("box_needs_hand"):
        raise Refused("raw-shell session ended with the box stranded (%s)" % report["hop1"], exit_code=7)
    if report.get("ssh_pubkey_staged"):
        clear_known_host(a.host)
    if a.rehearse:
        print("rehearsal written to active slot; waiting for V5 over SSH", flush=True)
        report["state_final"] = wait_ssh(a, a.ssh_wait)
    else:
        phase_ssh(a, images, src, rows, report)
        print("both slots hold V5; A is active; no trial", flush=True)
    return 0


def _to_stock_prepare(a, rows: dict, report: dict) -> int:
    stock_boot, stock_rootfs = verify_stock_archive(a.stock_dir, rows)
    slot = preflight(a, report)
    peer = rawshell.PEER[slot]

    report["stage"] = "backup"
    if a.backup:
        backup = a.backup
        if tripbackup.verify(backup) != 0:
            raise Refused("%s is not a whole tripbackup capture" % backup)
    else:
        TRIPS.mkdir(parents=True, exist_ok=True)
        backup = TRIPS / (time.strftime("%Y%m%d-%H%M%S") + "-to-stock")
        if tripbackup.capture(a.host, a.key, list(tripbackup.PARTITIONS), backup) != 0:
            raise Refused("forced backup failed; nothing written (see %s)" % backup)
    report["backup"] = str(backup)
    status = parse_kv(ssh(a, "v5slot status --hashes"))
    if not backup_matches_status(backup, status):
        raise Refused("capture in %s does not match current slots; take a fresh backup" % backup)

    report["stage"] = "ticket"
    want = {"boot": status["slot_%s_boot_sha256" % slot], "rootfs": status["slot_%s_rootfs_sha256" % slot]}
    extent = int(status["slot_%s_rootfs_bytes" % slot])
    boot_part, rootfs_part = rawshell.SLOT[slot][1], rawshell.SLOT[slot][0]
    ticket = dict(TICKET)
    on_box = ssh(a, box_digests((ticket["boot"], ticket["rootfs"]))).split()
    if on_box != [want["boot"], want["rootfs"]]:
        free = free_bytes(a)
        if free < need_bytes(False):
            raise Refused("/data has %d bytes free; need %d bytes" % (free, need_bytes(False)))
        ssh(a, "mkdir -p %s && dd if=/dev/mmcblk0%s of=%s/boot.img bs=65536 && "
               "dd if=/dev/mmcblk0%s of=%s/rootfs.squashfs bs=4096 count=%d && sync"
               % (ROUNDTRIP, boot_part, ROUNDTRIP, rootfs_part, ROUNDTRIP, extent // 4096))
        ticket = {"boot": ROUNDTRIP + "/boot.img", "rootfs": ROUNDTRIP + "/rootfs.squashfs"}
        on_box = ssh(a, box_digests((ticket["boot"], ticket["rootfs"]))).split()
        if on_box != [want["boot"], want["rootfs"]]:
            raise Refused("return ticket copy does not hash as running pair")
    local = Path(a.log_dir) / "ticket.tsv"
    local.write_text(ticket_tsv(ticket, want), encoding="utf-8", newline="\n")
    ssh(a, "mkdir -p %s" % ROUNDTRIP)
    tripbackup.stream_upload(tripbackup.ssh_argv(a.host, a.key, "cat > %s/ticket.tsv" % ROUNDTRIP), local)
    if ticket_paths(ssh(a, "cat %s/ticket.tsv" % ROUNDTRIP)) != {name: (want[name], ticket[name]) for name in want}:
        raise Refused("return ticket was not written cleanly under %s" % ROUNDTRIP)
    report["ticket"] = ticket

    report["stage"] = "stage"
    staged = ssh(a, box_digests((STOCK_BOOT, STOCK_ROOTFS))).split()
    need = MARGIN_BYTES
    need += 0 if len(staged) == 2 and staged[0] == rows["boot_a"]["sha256"] else rawshell.PART_BYTES["p25"]
    need += 0 if len(staged) == 2 and staged[1] == rows["rootfs_stock"]["sha256"] else rawshell.PART_BYTES["p26"]
    free = free_bytes(a)
    if free < need:
        raise Refused("/data has %d bytes free; staging stock pair needs %d" % (free, need))
    work = Path(a.log_dir)
    padded = work / "stock-rootfs-128m.img"
    if pad_image(stock_rootfs, padded, rawshell.PART_BYTES["p26"]) != rows["rootfs_stock"]["sha256"]:
        raise Refused("zero-padded archive does not match firmware.lock rootfs_stock")
    push(a, stock_boot, STOCK_BOOT)
    push(a, padded, STOCK_ROOTFS)
    on_box = ssh(a, box_digests((STOCK_BOOT, STOCK_ROOTFS))).split()
    if on_box != [rows["boot_a"]["sha256"], rows["rootfs_stock"]["sha256"]]:
        raise Refused("staged stock pair digest mismatch on device")

    report["twins"] = twin_report(ssh(a, twins_cmd()))
    print("twins: %s" % report["twins"], flush=True)
    if a.dry_run:
        print("dry run: backup, ticket and staged stock pair verified; nothing written to a slot", flush=True)
        report["dry_run"] = True
        return 0

    report["stage"] = "write"
    print(ssh(a, "v5slot write-inactive --boot %s --rootfs %s --boot-sha256 %s --rootfs-sha256 %s "
                 "--allow-vendor-forensics --yes" % (STOCK_BOOT, STOCK_ROOTFS, rows["boot_a"]["sha256"],
                                                     rows["rootfs_stock"]["sha256"])).strip(), flush=True)
    report["slot_after"] = ssh(a, "v5slot status --hashes")
    after = parse_kv(report["slot_after"])
    if not inactive_is_stock(after, peer, rows):
        raise Refused("inactive slot does not read back as RP0103:\n%s" % report["slot_after"].strip())
    stock_pair(a, peer, rows, report, "slot %s" % peer)
    report["stage"] = "done"
    ssh(a, "rm -f %s %s; sync" % (STOCK_BOOT, STOCK_ROOTFS))
    print(report["slot_after"].strip(), flush=True)
    print("prepared: slot %s holds RP0103; box still runs V5 on slot %s" % (peer, slot), flush=True)
    report["prepared"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    return 0


def _to_stock_trigger(a, rows: dict, report: dict) -> int:
    slot = preflight(a, report)
    peer = rawshell.PEER[slot]
    status = parse_kv(report["slot_before"])
    if not inactive_is_stock(status, peer, rows):
        raise Refused("inactive slot is not RP0103: run prepare first")
    if not a.clean_v5_data:
        ticket = ticket_paths(ssh(a, "cat %s/ticket.tsv" % ROUNDTRIP))
        if not ticket:
            raise Refused("no return ticket under %s: run prepare first" % ROUNDTRIP)
        if not ticket_matches(ticket, status, slot):
            raise Refused("return ticket does not match running pair; run prepare again")
        on_box = ssh(a, box_digests((ticket["boot"][1], ticket["rootfs"][1]))).split()
        if on_box != [ticket["boot"][0], ticket["rootfs"][0]]:
            raise Refused("return ticket on /data does not hash as running pair")
        report["ticket"] = {name: ticket[name][1] for name in ticket}
    stock_pair(a, peer, rows, report, "the stock slot")
    v5slot_cmd = getattr(a, "v5slot", "v5slot") or "v5slot"
    trigger_mode = getattr(a, "trigger_mode", "auto") or "auto"
    help_txt = ssh(a, "%s --help 2>&1 || true" % v5slot_cmd)
    has_uncommitted = "--uncommitted" in help_txt
    if trigger_mode == "switch" and not has_uncommitted:
        raise Refused("%s on the box does not support --uncommitted" % v5slot_cmd, exit_code=2)
    use_switch = trigger_mode == "switch" or (trigger_mode == "auto" and has_uncommitted)
    if not use_switch and not 0 <= try_byte(status, peer) < 4:
        raise Refused("stock slot TRY byte >= 4; hang request would be dropped")
    if a.dry_run:
        mode_label = "v5slot switch --uncommitted" if use_switch else "boot-hang=3"
        print("dry run: stock slot, TRY byte and return ticket ok (%s); nothing rebooted" % mode_label, flush=True)
        report["dry_run"] = True
        report["trigger_mode"] = "switch-uncommitted" if use_switch else "boot-hang"
        return 0
    if a.clean_v5_data:
        if not report.get("backup") and not a.backup:
            raise Refused("--clean-v5-data in standalone trigger needs --backup verified first", exit_code=2)
        if a.backup and tripbackup.verify(a.backup) != 0:
            raise Refused("--backup failed verification; refusing --clean-v5-data", exit_code=5)
    if use_switch:
        report["trigger_mode"] = "switch-uncommitted"
        out = ssh(a, "%s switch %s --uncommitted --allow-vendor-forensics --yes" % (v5slot_cmd, peer))
        if out.strip():
            print(out.strip(), flush=True)
        print("switch requested: slot %s uncommitted (single reboot); waiting up to %.0f s" % (peer, a.wait),
              flush=True)
    else:
        report["trigger_mode"] = "boot-hang"
        print(ssh(a, hang_request()).strip(), flush=True)
        print("hang requested: 3 hung boots (~12 min), then stock slot; waiting up to %.0f s" % a.wait, flush=True)
    if a.clean_v5_data:
        extra = (" " + HANG_FILE) if use_switch else ""
        ssh(a, "rm -rf %s%s && sync; (sleep 3; reboot) >/dev/null 2>&1 &" % (" ".join(V5_DATA_CLEAN_TARGETS), extra))
        clear_known_host(a.host)
        report["cleaned_v5_data"] = True
        print("cleaned /data/v5 user state (--clean-v5-data)%s"
              % ("" if use_switch else ", keeping %s for boot hang" % HANG_FILE), flush=True)
    else:
        ssh(a, "sync; (sleep 3; reboot) >/dev/null 2>&1 &")
    report["trigger"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    report["stage"] = "wait"
    return 0 if wait_for_stock(a, report) == "stock" else 6


def _to_stock_serial(a, rows: dict, report: dict) -> int:
    stock_boot, stock_rootfs = verify_stock_archive(a.stock_dir, rows)
    backup = Path(a.backup) if a.backup else None
    if backup is None or tripbackup.verify(backup) != 0:
        raise Refused("--backup must name a whole tripbackup capture of this box; nothing written")
    log_dir = Path(a.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    con = Console(a.port, log_dir / ("lk-to-stock-%s.raw" % time.strftime("%Y%m%d-%H%M%S")))
    report["stage"] = "trap"
    caught_lk = False
    try:
        stop = start_kicker(a, log_dir)
        print("arm Ctrl-C trap on %s -- %s" % (a.port, REBOOT_TEXT[a.reboot]), flush=True)
        if not con.trap(a.trap_timeout):
            stop.set()
            raise Refused("TRAP FAILED: LK was not caught on %s" % a.port)
        stop.set()
        caught_lk = True
        if not con.enter_raw_shell():
            raise Refused("RAW SHELL NOT READY")
        lk_write.prepare(con)
        report["stage"] = "backup"
        raw = rawshell.Raw(con)
        hasher = rawshell.pick_hasher(raw)
        if hasher is None:
            raise Refused("the raw shell has neither sha256sum nor md5sum")
        report["cmdline"] = raw.val("cat /proc/cmdline")
        bc = rawshell.read_bootctrl(raw)
        report["bootctrl_before"] = bc.hex() if bc else None
        if not rawshell.capture_matches_box(raw, backup, ("p25", "p26", "p38", "p39"), report):
            raise Refused("forced backup: box slots do not match %s; nothing written" % backup, exit_code=5)
        raw.sh("mkdir -p /mnt/data/v5/roundtrip")
        paths = list(tripbackup.SETTINGS_V5_PATHS)
        out, _code = raw.sh('cd /mnt/data; for p in %s; do [ -e "$p" ] && echo "P:$p"; done' % " ".join(paths))
        present = [line.split("P:", 1)[1] for line in out.replace("\r", "").split("\n")
                   if line.strip().startswith("P:") and line.strip()[2:] in paths]
        if present:
            tmp = "/mnt/data/v5/roundtrip/.v5settings.tar"
            _t, code = raw.sh("cd /mnt/data && tar cf %s %s" % (tmp, " ".join(present)), wait=120)
            data = rawshell.pull_small(raw, tmp, max_bytes=16 << 20) if code == 0 else None
            raw.sh("rm -f %s" % tmp)
            if data is None:
                raise Refused("forced backup: V5 settings could not be pulled off the box", exit_code=5)
            (backup / "settings-v5.serial.tar").write_bytes(data)
            report["settings_v5_serial_sha256"] = hashlib.sha256(data).hexdigest()

        report["stage"] = "stage"
        extent_bytes = rawshell.squashfs_extent_bytes(stock_rootfs)
        want_boot = rawshell.file_digest(stock_boot, hasher)
        want_extent = rawshell.file_digest(stock_rootfs, hasher)
        want_whole = rows["rootfs_stock"]["sha256"]
        have_boot = raw.hash_of("/mnt" + STOCK_BOOT, wait=300) == want_boot
        have_rootfs = raw.hash_of("/mnt" + STOCK_ROOTFS, wait=300) == want_whole
        if not (have_boot and have_rootfs):
            raw.sh("rm -f /mnt%s /mnt%s" % (STOCK_BOOT, STOCK_ROOTFS))
            staged = False
            if a.transfer != "serial":
                staged = depot_stage(a, raw, {"boot": stock_boot, "rootfs": stock_rootfs},
                                     {"boot": want_boot, "rootfs": want_extent}, log_dir, report,
                                     remote={"boot": STOCK_BOOT, "rootfs": STOCK_ROOTFS + ".extent"})
            if not staged:
                rawshell.blast_upload(con, stock_boot, "/mnt" + STOCK_BOOT, hasher, log=print)
                rawshell.blast_upload(con, stock_rootfs, "/mnt" + STOCK_ROOTFS + ".extent", hasher, log=print)
            raw.sh("cat /mnt%s.extent >> /mnt%s && rm -f /mnt%s.extent" % (STOCK_ROOTFS, STOCK_ROOTFS, STOCK_ROOTFS),
                   wait=300)
            raw.sh("dd if=/dev/zero bs=4096 count=%d >> /mnt%s && sync" % (pad_blocks(extent_bytes), STOCK_ROOTFS),
                   wait=300)
        if (raw.hash_of("/mnt" + STOCK_BOOT, wait=300) != want_boot
                or raw.hash_of("/mnt" + STOCK_ROOTFS, wait=300) != want_whole):
            raise Refused("stock pair could not be staged on box; nothing written")
        if rawshell.warm_rootfs(raw) is None:
            raise Refused("running rootfs could not be warmed into page cache; nothing written")
        report["stage"] = "write"
        plan = serial_plan(want_boot, want_whole, rawshell.ALGO[hasher],
                           time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()))
        (log_dir / "plan.sh").write_text(plan, encoding="utf-8", newline="\n")
        rawshell.push_plan(con, plan, log_dir, a.timeout)
        report["written"] = ["p26", "p39", "p25", "p38"]
        report["bootctrl_written"] = rawshell.HEALTHY["a"]
        if a.clean_v5_data:
            raw.sh("rm -rf /mnt/data/v5 && sync")
            report["cleaned_v5_data"] = True
        report["stage"] = "wait"
    finally:
        try:
            end = rawshell.reboot_session(con, report, caught_lk, hold=a.hold)
        finally:
            con.close()
        if end in ("stranded", "held"):
            report["box_needs_hand"] = True
    if report.get("box_needs_hand"):
        return 7
    return 0 if wait_for_stock(a, report) == "stock" else 6


def cmd_to_stock(a, report: dict) -> int:
    rows = rawshell.lock_rows()
    if a.via == "serial":
        return _to_stock_serial(a, rows, report)
    if a.stage in ("prepare", "all"):
        rc = _to_stock_prepare(a, rows, report)
        if rc != 0 or a.stage == "prepare" or a.dry_run:
            return rc
    if a.stage in ("trigger", "all"):
        return _to_stock_trigger(a, rows, report)
    return 0


def cmd_backup(a, report: dict) -> int:
    rows = rawshell.lock_rows()
    if a.from_stock:
        log_dir = Path(a.log_dir)
        con = Console(a.port, log_dir / ("lk-backup-%s.raw" % time.strftime("%Y%m%d-%H%M%S")))
        caught_lk = False
        try:
            stop = start_kicker(a, log_dir)
            print("arm Ctrl-C trap on %s -- %s" % (a.port, REBOOT_TEXT[a.reboot]), flush=True)
            if not con.trap(a.trap_timeout):
                stop.set()
                raise Refused("TRAP FAILED: LK not caught on %s" % a.port)
            stop.set()
            caught_lk = True
            if not con.enter_raw_shell():
                raise Refused("RAW SHELL NOT READY")
            lk_write.prepare(con)
            raw = rawshell.Raw(con)
            if rawshell.pick_hasher(raw) != "sha256sum":
                raise Refused("raw shell needs sha256sum to verify RP0103 archive against firmware.lock")
            slot = rawshell.slot_of(rawshell.parse_cmdline(raw.val("cat /proc/cmdline") or ""))
            if slot is None:
                raise Refused("cannot read active slot from /proc/cmdline")
            images = {}
            forced_backup_stock(a, raw, images, slot, rawshell.stock_buildnum(raw), rows, report, log_dir)
            print("RP0103 archive saved and verified under %s" % a.stock_dir, flush=True)
            return 0
        finally:
            rawshell.reboot_session(con, report, caught_lk)
            con.close()

    TRIPS.mkdir(parents=True, exist_ok=True)
    out = a.out or (TRIPS / (time.strftime("%Y%m%d-%H%M%S") + "-backup"))
    rc = tripbackup.capture(a.host, a.key, list(tripbackup.PARTITIONS), out)
    report["backup"] = str(out)
    return rc


def cmd_restore_settings(a, report: dict) -> int:
    rc = tripbackup.restore_settings(a.dir, a.target, a.host, a.key, True)
    report["restore_target"] = a.target
    return rc


def cmd_verify(a, _report: dict) -> int:
    ok = True
    if a.backup:
        rc = tripbackup.verify(a.backup)
        print("verify backup %s: %s" % (a.backup, "OK" if rc == 0 else "FAIL"))
        ok = ok and rc == 0
    if a.stock_dir:
        rows = rawshell.lock_rows()
        try:
            verify_stock_archive(a.stock_dir, rows)
            print("verify stock-dir %s: OK" % a.stock_dir)
        except Refused as exc:
            print("verify stock-dir %s: FAIL (%s)" % (a.stock_dir, exc), file=sys.stderr)
            ok = False
    if a.bundle or (a.boot and a.rootfs):
        with tempfile.TemporaryDirectory() as td:
            if a.bundle:
                boot, rootfs = extract_bundle(a.bundle, Path(td))
            else:
                boot, rootfs = a.boot, a.rootfs
            try:
                digests = verify_v5_pair(boot, rootfs, rawshell.versions_rootfs_sha256s(),
                                         load_ledger(), allow_custom=a.allow_custom)
                print("verify v5 pair: OK (boot %s.. rootfs %s..)" % (digests["boot"][:12], digests["rootfs"][:12]))
            except Refused as exc:
                print("verify v5 pair: FAIL (%s)" % exc, file=sys.stderr)
                return 4
    if not (a.backup or a.stock_dir or a.bundle or (a.boot and a.rootfs)):
        raise Refused("specify at least one of --backup, --stock-dir, --bundle, or --boot + --rootfs", exit_code=2)
    return 0 if ok else 4


def cmd_status(a, report: dict) -> int:
    info: dict = {"host": a.host, "candidates": []}
    if ssh_ok(a, "cat /proc/cmdline"):
        info["os"] = "v5-ssh"
        info["v5update"] = parse_kv(ssh(a, "v5update status"))
        info["v5slot"] = parse_kv(ssh(a, "v5slot status --hashes"))
        ticket_raw = ssh(a, "cat %s 2>/dev/null || true" % TICKET_TSV)
        info["return_ticket"] = ticket_paths(ticket_raw)
        report["status"] = info
        print(json.dumps(info, indent=2, sort_keys=True))
        return 0
    for host in stock_web.discover_hosts(preferred_host=a.host, stock_host=a.stock_host):
        kind, http_code = stock_web.probe_host(host, timeout=3.0)
        if kind is not None:
            info["candidates"].append({"host": host, "kind": kind, "http_status": http_code})
    info["os"] = info["candidates"][0]["kind"] if info["candidates"] else "unreachable"
    report["status"] = info
    print(json.dumps(info, indent=2, sort_keys=True))
    return 0 if info["os"] != "unreachable" else 3


# ---------------------------------------------------------------- CLI parser
def _add_common_net(p: argparse.ArgumentParser) -> None:
    p.add_argument("--host", default=DEFAULT_HOST)
    p.add_argument("--key", type=Path, default=DEFAULT_KEY)
    p.add_argument("--stock-host", default="", help="override or additional IP for vendor HTTP UI")
    p.add_argument("--stock-dir", type=Path, default=STOCK_DIR, help="local RP0103 archive directory")
    p.add_argument("--log-dir", default="")


def _add_serial_args(p: argparse.ArgumentParser, default_reboot: str) -> None:
    p.add_argument("--port", default="COM6")
    p.add_argument("--pc-ip", help="PC address on the link to the box (default: autodetect)")
    p.add_argument("--depot-port", type=int, default=0)
    p.add_argument("--reboot", choices=sorted(REBOOT_TEXT), default=default_reboot)
    p.add_argument("--trap-timeout", type=float, default=600.0)
    p.add_argument("--timeout", type=float, default=900.0)
    p.add_argument("--hold", action="store_true", help="leave box in raw shell if session ends without write")


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_v5 = sub.add_parser("to-v5", help="install or return to V5 from RP0103 stock")
    _add_common_net(p_v5)
    _add_serial_args(p_v5, default_reboot="manual")
    p_v5.add_argument("--bundle", type=Path, help="official .v5u/.tar bundle carrying boot.img + rootfs.squashfs")
    p_v5.add_argument("--boot", type=Path, help="32 MiB MTK-signed boot image")
    p_v5.add_argument("--rootfs", type=Path, help="V5 squashfs rootfs image")
    p_v5.add_argument("--backup", type=Path, help="tripbackup dir providing boot+rootfs when --bundle/--boot omitted")
    p_v5.add_argument("--allow-custom", action="store_true",
                      help="allow self-built images not in VERSIONS.tsv (4-fold gate + cert1 still enforced)")
    p_v5.add_argument("--ssh-pubkey", type=Path, default=None,
                      help="SSH public key staged to /data/v5/etc/authorized_keys in Hop 1 (default: <--key>.pub)")
    p_v5.add_argument("--vendor-md", type=Path, default=None,
                      help="vendor-md.sq path (default: <--stock-dir>/vendor-md.sq or auto-extracted)")
    p_v5.add_argument("--settings", type=Path, default=None, help="tripbackup dir for settings-v5.tgz restore")
    p_v5.add_argument("--restore-settings", action="store_true", help="restore V5 settings after Hop 2")
    p_v5.add_argument("--rehearse", action="store_true", help="rehearse Hop 1 on a V5 box using --backup")
    p_v5.add_argument("--transfer", choices=("auto", "depot", "serial"), default="auto")
    p_v5.add_argument("--ssh-wait", type=float, default=300.0)
    p_v5.add_argument("--yes", action="store_true", help="required: writes partitions")

    p_st = sub.add_parser("to-stock", help="move a V5 box back to RP0103 stock")
    _add_common_net(p_st)
    _add_serial_args(p_st, default_reboot="manual")
    p_st.add_argument("--via", choices=("ssh", "serial"), default="ssh")
    p_st.add_argument("--stage", choices=("prepare", "trigger", "all"), default="all")
    p_st.add_argument("--backup", type=Path, help="existing verified capture (required with --via serial)")
    p_st.add_argument("--clean-v5-data", action="store_true",
                      help="remove /data/v5 user state after forced backup succeeds")
    p_st.add_argument("--v5slot", default="v5slot", help="v5slot executable path on the device")
    p_st.add_argument("--trigger-mode", choices=("auto", "switch", "hang"), default="auto",
                      help="auto uses v5slot --uncommitted when present, else boot-hang=3")
    p_st.add_argument("--dry-run", action="store_true", help="verify and stage without modifying slots/rebooting")
    p_st.add_argument("--transfer", choices=("auto", "serial"), default="auto")
    p_st.add_argument("--wait", type=float, default=1500.0)
    p_st.add_argument("--settle", type=float, default=60.0)
    p_st.add_argument("--yes", action="store_true", help="required: writes partitions or reboots")

    p_bk = sub.add_parser("backup", help="take a forced verified backup (V5 SSH or stock LK raw shell)")
    _add_common_net(p_bk)
    _add_serial_args(p_bk, default_reboot="manual")
    p_bk.add_argument("--out", type=Path, default=None, help="output dir for V5 SSH capture")
    p_bk.add_argument("--from-stock", action="store_true", help="extract RP0103 archive + /data/config from stock LK")

    p_rs = sub.add_parser("restore-settings", help="restore settings-v5.tgz or settings-stock.tgz")
    p_rs.add_argument("--dir", type=Path, required=True)
    p_rs.add_argument("--target", choices=("v5", "stock"), required=True)
    p_rs.add_argument("--host", default=DEFAULT_HOST)
    p_rs.add_argument("--key", type=Path, default=DEFAULT_KEY)
    p_rs.add_argument("--log-dir", default="")
    p_rs.add_argument("--yes", action="store_true", help="required: writes /data settings")

    p_vf = sub.add_parser("verify", help="offline verification of backup, stock archive, or V5 pair")
    p_vf.add_argument("--backup", type=Path, default=None)
    p_vf.add_argument("--stock-dir", type=Path, default=None)
    p_vf.add_argument("--bundle", type=Path, default=None)
    p_vf.add_argument("--boot", type=Path, default=None)
    p_vf.add_argument("--rootfs", type=Path, default=None)
    p_vf.add_argument("--allow-custom", action="store_true")

    p_st_ro = sub.add_parser("status", help="read-only device OS and round-trip status probe")
    _add_common_net(p_st_ro)
    return ap


def main(argv=None) -> int:
    try:
        sys.stdout.reconfigure(errors="replace")
    except Exception:
        pass
    ap = build_parser()
    a = ap.parse_args(argv)
    if a.cmd == "verify":
        try:
            return cmd_verify(a, {})
        except Refused as exc:
            print("REFUSED: %s" % exc, file=sys.stderr)
            return exc.exit_code or 2

    if a.cmd == "status":
        return cmd_status(a, {})

    if a.cmd in ("to-v5", "to-stock", "restore-settings") and not a.yes:
        ap.error("refusing to write or reboot without --yes")

    if not a.stock_host:
        a.stock_host = ""
    if not a.log_dir:
        a.log_dir = str(REPO / "_local" / "evidence" / (time.strftime("%Y%m%d-%H%M%S") + "-" + a.cmd))
    log_dir = Path(a.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    report: dict = {"tool": "v5trip", "cmd": a.cmd, "started": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}

    if a.cmd == "to-v5" and a.rehearse:
        a.reboot = "ssh"

    if device_lock.acquire(OWNER, "v5trip " + a.cmd) != 0:
        print("the device lock is held by another session", file=sys.stderr)
        return 3
    heartbeat = device_lock.Heartbeat(OWNER)
    heartbeat.__enter__()
    rc = 0
    try:
        dispatch = {
            "to-v5": cmd_to_v5,
            "to-stock": cmd_to_stock,
            "backup": cmd_backup,
            "restore-settings": cmd_restore_settings,
        }
        rc = dispatch[a.cmd](a, report)
    except Refused as exc:
        print("REFUSED: %s" % exc, file=sys.stderr, flush=True)
        rc = 7 if report.get("box_needs_hand") else (exc.exit_code or STAGE_RC.get(report.get("stage"), 2))
        report["error"] = str(exc)
    except SystemExit as exc:
        print("STOPPED: %s" % exc, file=sys.stderr, flush=True)
        rc = 7 if report.get("box_needs_hand") else STAGE_RC.get(report.get("stage"), 4)
        report["error"] = "stopped: %s" % exc
    except tripbackup.CommandError as exc:
        # The capture raises this when a remote command fails; it used to escape
        # after the finally wrote report.json, leaving "rc": 0 for a process
        # that exited 1.
        print("FAILED at stage %s: %s: %s" % (report.get("stage", "?"), type(exc).__name__, exc),
              file=sys.stderr, flush=True)
        rc = 7 if report.get("box_needs_hand") else 1
        report["error"] = "%s: %s" % (type(exc).__name__, exc)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        print("FAILED at stage %s: %s: %s" % (report.get("stage", "?"), type(exc).__name__, exc),
              file=sys.stderr, flush=True)
        rc = 7 if report.get("box_needs_hand") else STAGE_RC.get(report.get("stage"), 2)
        report["error"] = "%s: %s" % (type(exc).__name__, exc)
    except Exception as exc:
        print("FAILED at stage %s: %s: %s" % (report.get("stage", "?"), type(exc).__name__, exc),
              file=sys.stderr, flush=True)
        rc = 7 if report.get("box_needs_hand") else 1
        report["error"] = "%s: %s" % (type(exc).__name__, exc)
    finally:
        heartbeat.__exit__(None, None, None)
        device_lock.release(OWNER)
        report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        report["rc"] = rc
        (log_dir / "report.json").write_text(json.dumps(report, indent=2, sort_keys=True, default=str),
                                             encoding="utf-8", newline="\n")
        print("evidence: %s" % log_dir, flush=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
