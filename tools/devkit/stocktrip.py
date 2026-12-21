#!/usr/bin/env python3
"""stocktrip.py -- bidirectional V6 OpenWrt <-> Stock RP0103 switcher (ADR-0068, ADR-0051).

Subcommands:
  to-v6            Stock RP0103 -> V6 OpenWrt in two hops: Hop 1 catches LK and
                   writes the active slot in raw shell (after forced RP0103
                   backup + pubkey stage into `/data/v5/etc/authorized_keys`);
                   Hop 2 captures the peer stock slot over key-only SSH and
                   writes V6 into it via `lg6151m-slot write-inactive`.
  to-stock         V6 OpenWrt -> Stock RP0103 over SSH (`--stage prepare|trigger|all`,
                   single-reboot `lg6151m-slot switch --uncommitted`), plus
                   optional `--clean-v6-data` and `--via serial` recovery.
  backup           Forced verified backup of V6 slots (SSH) or stock RP0103
                   archive (`--from-stock`).
  restore-settings Restore a captured settings archive via `tripbackup.py`.
  verify           Offline verification of a trip backup, RP0103 stock archive,
                   or V6 boot+rootfs pair / `sysupgrade.tar` (V6 rootfs gate + cert1).
  status           Read-only probe of current OS (V6 SSH vs Stock HTTP),
                   `lg6151m-slot` state, and `/data/v6/roundtrip` return ticket.

Exit codes: 0 ok; 1 unexpected failure; 2 usage or gate refusal; 3 lock held or
unreachable; 4 verification / web mismatch; 5 safety / identity refusal;
6 write or post-boot transition failed; 7 raw shell left stranded.
"""
from __future__ import annotations

import argparse
import hashlib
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
from sshopts import HOST as DEFAULT_HOST  # noqa: E402
from sshopts import KEY as DEFAULT_KEY

REPO = rawshell.REPO
STOCK_DIR = REPO / "_local" / "backup" / "stock-slot-b"
TRIPS = REPO / "_local" / "backup" / "trips"
ROUNDTRIP = "/data/v6/roundtrip"
STOCK_BOOT = ROUNDTRIP + "/stock-boot.img"
STOCK_ROOTFS = ROUNDTRIP + "/stock-rootfs.img"
TICKET = {"boot": "/data/v6/update/bundle/boot.img",
          "rootfs": "/data/v6/update/bundle/rootfs.squashfs"}


def clear_known_host(host: str, known_hosts: Path | None = None) -> None:
    """Remove a stale host-key entry when dropbear host keys were freshly provisioned or wiped."""
    kh = Path(known_hosts) if known_hosts is not None else (REPO / "_local" / "known_hosts")
    if not kh.is_file():
        return
    subprocess.run(
        ["ssh-keygen", "-R", host, "-f", str(kh)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
TICKET_TSV = ROUNDTRIP + "/ticket.tsv"
INTEROP_AUTH_KEYS_REL = "v5/etc/authorized_keys"
RP0103_BUILDNUM = "92249"
OWNER = "stocktrip"
MIB = 1 << 20
STAGE_BYTES = rawshell.PART_BYTES["p26"] + rawshell.PART_BYTES["p25"]
TICKET_BYTES = rawshell.PART_BYTES["p25"] + 24 * MIB
MARGIN_BYTES = 32 * MIB
SETTLE_TRIES = 3
CURL = "LD_LIBRARY_PATH=/fhrom/lib:/fhrom/usr/lib /fhrom/bin/curl -s --connect-timeout 8 --max-time %d"
FREE_CMD = "df -kP /data | awk 'NR==2 {print $4, 1024}'"
V6_DATA_CLEAN_TARGETS = (
    "/data/v6/update",
    "/data/v6/roundtrip",
    "/data/v6/overlay",
    "/data/v6/logs",
    "/data/v6/restore",
    "/data/v5/etc/authorized_keys",
)
TWIN_PAIRS = (
    ("preloader", "/dev/mmcblk0boot0", "/dev/mmcblk0boot1"),
    ("mcf1", "/dev/mmcblk0p7", "/dev/mmcblk0p9"), ("mcf2", "/dev/mmcblk0p8", "/dev/mmcblk0p10"),
    ("md1img", "/dev/mmcblk0p15", "/dev/mmcblk0p28"), ("md1dsp", "/dev/mmcblk0p16", "/dev/mmcblk0p29"),
    ("boot", "/dev/mmcblk0p25", "/dev/mmcblk0p38"), ("rootfs", "/dev/mmcblk0p26", "/dev/mmcblk0p39"),
)
REBOOT_TEXT = {
    "ssh": "rebooting the box over SSH once the Ctrl-C trap is armed",
    "manual": "open the web UI and click Reboot, or power-cycle the box NOW; waiting for LK",
}
STAGE_RC = {"trap": 4, "backup": 5, "ticket": 4, "stage": 4, "write": 6, "hop2": 6, "wait": 6}
PUBKEY_RE = re.compile(
    r"^(?:ssh-(?:ed25519|rsa|dss)|ecdsa-sha2-nistp(?:256|384|521)|sk-[^\s]+)\s+[A-Za-z0-9+/=]+(?:\s+.*)?$"
)
UNSQUASH_RE = re.compile(r"^([dlbcps-][rwxStTs-]{9})\s+\S+\s+\S+\s+\d{4}-\d{2}-\d{2}\s+\d{2}:\d{2}\s+(.+)$")


class Refused(Exception):
    """Gate refusal before or between mutating writes."""

    def __init__(self, message: str, exit_code: int | None = None) -> None:
        super().__init__(message)
        self.exit_code = exit_code


def parse_kv(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in text.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            out[key.strip()] = value.strip()
    return out


def idle(upgrade_status: str, slot_status: str) -> bool:
    """True only when neither pending upgrade nor active trial exists."""
    return (parse_kv(upgrade_status).get("pending") in (None, "none")
            and parse_kv(slot_status).get("trial") in (None, "none"))


def page_is_stock(body: bytes) -> bool:
    """Identify vendor RP0103 HTML while excluding V6 LuCI and V5 UIs."""
    text = body.decode("utf-8", "replace").lower()
    if any(tok in text for tok in ("luci", "openwrt", "/api/v1", "lg6151m-firstboot")):
        return False
    return any(tok in text for tok in ("fiberhome", "login.html", "checkbrowser", "fhrom"))


def pad_image(extent: Path, out: Path, size: int) -> str:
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


def verify_stock_archive(stock_dir: Path, rows: dict) -> tuple[Path, Path]:
    boot = stock_dir / "stock-p38-boot_b.img"
    rootfs = stock_dir / "stock-p39-rootfs_b.squashfs"
    for path in (boot, rootfs):
        if not path.is_file():
            raise Refused("stock archive incomplete: %s is missing" % path)
    got_boot = rawshell.file_digest(boot)
    got_extent = rawshell.file_digest(rootfs)
    got_part = rawshell.padded_digest(rootfs, rawshell.PART_BYTES["p26"])
    if (got_boot != rows["boot_a"]["sha256"]
            or got_extent != rows["rootfs_stock_extent"]["sha256"]
            or got_part != rows["rootfs_stock"]["sha256"]):
        raise Refused("%s does not match RP0103 firmware.lock rows; nothing written" % stock_dir)
    return boot, rootfs


def extract_bundle(bundle: Path, out_dir: Path) -> tuple[Path, Path]:
    """Extract `boot.img` + `rootfs.squashfs` from a V6 `sysupgrade.tar` or `.tar` bundle."""
    if not bundle.is_file():
        raise Refused("bundle not found: %s" % bundle)
    out_dir.mkdir(parents=True, exist_ok=True)
    extracted: dict[str, Path] = {}
    meta_text = ""
    try:
        with tarfile.open(bundle, "r:*") as tf:
            members = {Path(m.name).name: m for m in tf.getmembers()
                       if m.isfile() and "/" not in m.name.strip("./")}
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
            for meta_name in ("CONTROL", "manifest"):
                if meta_name in members:
                    mf = tf.extractfile(members[meta_name])
                    if mf is not None:
                        meta_text = mf.read().decode("utf-8", "replace")
                        break
    except tarfile.TarError as exc:
        raise Refused("bad bundle tar %s: %s" % (bundle, exc)) from exc
    if meta_text:
        kv = parse_kv(meta_text)
        for key, fname in (("boot_sha256", "boot.img"), ("rootfs_sha256", "rootfs.squashfs")):
            if key in kv and rawshell.file_digest(extracted[fname]) != kv[key]:
                raise Refused("bundle %s digest mismatch for %s against metadata" % (bundle, fname))
    return extracted["boot.img"], extracted["rootfs.squashfs"]


def v6_rootfs_gate(rootfs: Path) -> dict | None:
    """Verify V6 squashfs carries openwrt_release, procd, lg6151m_boot_done, and no vendor boot_done."""
    out = None
    if shutil.which("unsquashfs"):
        proc = subprocess.run(["unsquashfs", "-ll", str(rootfs)],
                              capture_output=True, text=True, errors="replace", timeout=120)
        if proc.returncode == 0:
            out = proc.stdout
    elif os.name == "nt" and shutil.which("wsl"):
        proc = subprocess.run(["wsl", "-d", rawshell.WSL_DISTRO, "--", "unsquashfs", "-ll",
                               rawshell._wsl_path(rootfs)],
                              capture_output=True, text=True, errors="replace", timeout=120)
        if proc.returncode == 0:
            out = proc.stdout
    if out is None:
        return None
    entries: dict[str, str] = {}
    for line in out.splitlines():
        m = UNSQUASH_RE.match(line.strip())
        if not m:
            continue
        mode, name = m.group(1), m.group(2).split(" -> ", 1)[0]
        if name == "squashfs-root":
            name = "/"
        elif name.startswith("squashfs-root/"):
            name = name[len("squashfs-root/"):]
        entries[name.lstrip("/")] = mode
    checks = {
        "openwrt_release": entries.get("etc/openwrt_release", "").startswith("-"),
        "procd_exec": (entries.get("sbin/procd", "").startswith("-")
                       and "x" in entries.get("sbin/procd", "---------")[1:4]),
        "boot_done_exec": (entries.get("etc/init.d/lg6151m_boot_done", "").startswith("-")
                           and "x" in entries.get("etc/init.d/lg6151m_boot_done", "---------")[1:4]),
        "no_vendor_boot_done": "etc/rc.d/S99zmtk_boot_done" not in entries,
    }
    return {"checks": checks, "pass": all(checks.values())}


def load_ledger(repo: Path = REPO) -> str:
    ledger = (repo / "VERSIONS.tsv").read_text(encoding="utf-8")
    for fs_name in ("_local/flash-state.tsv", "flash-state.tsv"):
        if (repo / fs_name).is_file():
            ledger += (repo / fs_name).read_text(encoding="utf-8")
    return ledger


def verify_v6_pair(boot: Path, rootfs: Path, ledger_shas: set[str], ledger: str,
                   allow_custom: bool = False, gate=None) -> dict:
    """Verify V6 boot+rootfs pair: cert1 boot image, squashfs extent, optional ledger, V6 rootfs gate."""
    if not rawshell.boot_image_ok(boot):
        raise Refused("%s is not a 32 MiB boot image with ANDROID! and MTK cert1 marker" % boot)
    extent = rawshell.squashfs_extent_bytes(rootfs)
    if extent is None:
        raise Refused("%s does not start with a squashfs of at most 128 MiB" % rootfs)
    digests = {"boot": rawshell.file_digest(boot), "rootfs": rawshell.file_digest(rootfs),
               "rootfs_bytes": extent}
    if not allow_custom:
        if digests["rootfs"] not in ledger_shas:
            raise Refused("rootfs sha256 %s not in VERSIONS.tsv (pass --allow-custom for local builds)"
                          % digests["rootfs"])
        if digests["boot"] not in ledger:
            raise Refused("boot sha256 %s not in VERSIONS.tsv or _local/flash-state.tsv" % digests["boot"])
    gate = gate or v6_rootfs_gate
    res = gate(rootfs)
    if res is None:
        raise Refused("V6 rootfs gate could not run (no unsquashfs); nothing written")
    if not res["pass"]:
        raise Refused("rootfs fails V6 rootfs gate: %s" % res["checks"])
    return digests


def backup_slot(backup: Path) -> str:
    state = backup / "state.txt"
    text = state.read_text(encoding="utf-8", errors="replace") if state.is_file() else ""
    return rawshell.slot_of(rawshell.parse_cmdline(text)) or "a"


def pair_from_backup(backup: Path, out_dir: Path) -> tuple[Path, Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    rootfs_part, boot_part = rawshell.SLOT[backup_slot(backup)]
    boot = backup / (boot_part + ".img")
    whole = backup / (rootfs_part + ".img")
    if not boot.is_file() or not whole.is_file():
        raise Refused("%s is incomplete (%s.img or %s.img missing)" % (backup, boot_part, rootfs_part))
    rootfs = out_dir / "rootfs-from-backup.squashfs"
    extent = rawshell.squashfs_extent_bytes(whole)
    if extent is None:
        raise Refused("%s does not begin with a valid squashfs" % whole)
    with open(whole, "rb") as src, open(rootfs, "wb") as dst:
        left = extent
        while left > 0:
            buf = src.read(min(left, 1 << 20))
            if not buf:
                raise Refused("%s ended before %d bytes" % (whole, extent))
            dst.write(buf)
            left -= len(buf)
    return boot, rootfs


def read_ssh_pubkey(explicit: Path | None, key_path: Path) -> str | None:
    if explicit is not None:
        if not explicit.is_file():
            raise Refused("SSH public key not found: %s" % explicit, exit_code=2)
        text = explicit.read_text(encoding="utf-8", errors="replace").strip()
        if not PUBKEY_RE.match(text):
            raise Refused("%s is not a valid SSH public key" % explicit, exit_code=2)
        return text + "\n"
    cand = Path(str(key_path) + ".pub")
    if cand.is_file():
        text = cand.read_text(encoding="utf-8", errors="replace").strip()
        if PUBKEY_RE.match(text):
            return text + "\n"
    return None


def detect_pc_ip(host: str) -> str | None:
    try:
        local = socket.gethostbyname_ex(socket.gethostname())[2]
    except OSError:
        local = []
    parts = host.split(".")
    prefixes = [(tuple(parts[:3]))] if len(parts) == 4 and parts[:2] != ["169", "254"] else []
    for pfx in (("192", "168", "9"), ("192", "168", "8"), ("192", "168", "1"), ("169", "254")):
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
            if ip and not ip.startswith("127."):
                return ip
        except OSError:
            continue
    return None


def inactive_is_stock(status: dict, peer: str, rows: dict) -> bool:
    return (status.get("slot_%s_boot_sha256" % peer) == rows["boot_a"]["sha256"]
            and status.get("slot_%s_rootfs_sha256" % peer) == rows["rootfs_stock_extent"]["sha256"])


def backup_matches_status(backup: Path, status: dict) -> bool:
    for slot, (rootfs_part, boot_part) in rawshell.SLOT.items():
        boot = backup / (boot_part + ".img")
        whole = backup / (rootfs_part + ".img")
        extent_text = status.get("slot_%s_rootfs_bytes" % slot, "")
        if not boot.is_file() or not whole.is_file() or not extent_text.isdigit():
            return False
        if (rawshell.file_digest(boot) != status.get("slot_%s_boot_sha256" % slot)
                or rawshell.prefix_digest(whole, int(extent_text)) != status.get("slot_%s_rootfs_sha256" % slot)):
            return False
    return True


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


def box_digests(paths) -> str:
    return ("for f in %s; do (lg6151m-sha256 \"$f\" 2>/dev/null || sha256sum \"$f\") | cut -c1-64; done"
            % " ".join(paths))


def twin_report(text: str) -> dict[str, str]:
    out = {}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 4 and parts[3] in ("IDENTICAL", "DIFFERENT"):
            out[parts[0]] = parts[3]
    return out


def twins_cmd(pairs=TWIN_PAIRS) -> str:
    return ("for pair in %s; do set -- $pair; ha=$(sha256sum $2 | cut -c1-64); hb=$(sha256sum $3 | cut -c1-64); "
            '[ "$ha" = "$hb" ] && v=IDENTICAL || v=DIFFERENT; echo "$1 a=$ha b=$hb $v"; done'
            % " ".join('"%s %s %s"' % pair for pair in pairs))


def ssh(a, cmd: str) -> str:
    try:
        return tripbackup.run_text(tripbackup.ssh_argv(a.host, a.key, cmd))
    except tripbackup.CommandError as exc:
        raise Refused("device command failed: %s\n%s" % (cmd, exc)) from None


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
    raise Refused("SSH did not answer on %s within %.0f s (%s)" % (a.host, timeout, last))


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
           "--user", "root", "--host", a.host, "--key", str(a.key),
           "--local", str(local), "--remote", remote, "--skip-if-match"]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=1800)
    if proc.returncode != 0:
        raise Refused("push.py failed for %s (rc %d): %s" % (remote, proc.returncode, proc.stderr[-200:]))


def start_kicker(a):
    stop = threading.Event()
    if a.reboot != "ssh":
        return stop

    def run() -> None:
        if stop.wait(3.0):
            return
        try:
            subprocess.run(tripbackup.ssh_argv(a.host, a.key, "sync; (sleep 4; reboot) >/dev/null 2>&1 &"),
                           capture_output=True, text=True, timeout=60)
        except OSError:
            pass

    threading.Thread(target=run, daemon=True).start()
    return stop


def pull_stock_archive_via_depot(a, raw: rawshell.Raw, slot: str, rows: dict,
                                 stock_dir: Path, report: dict, log_dir: Path) -> tuple[Path, Path]:
    pc_ip = getattr(a, "pc_ip", None) or detect_pc_ip(a.host)
    if not pc_ip:
        raise Refused("stock archive missing at %s and PC IP unavailable (pass --pc-ip)" % stock_dir, exit_code=5)
    if not rawshell.network_up(raw, pc_ip):
        raise Refused("raw shell has no Ethernet carrier to pull RP0103 archive", exit_code=5)
    rootfs_part, boot_part = rawshell.SLOT[slot]
    stock_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="stock-pull-", dir=log_dir) as td:
        serve, up = Path(td) / "serve", Path(td) / "up"
        serve.mkdir()
        up.mkdir()
        server = depot.Depot(serve, upload_dir=up, host=pc_ip, port=getattr(a, "depot_port", 0) or 0)
        port = server.start()
        try:
            base = "http://%s:%d" % (pc_ip, port)
            rawshell.ensure_block_node(raw, boot_part)
            rawshell.ensure_block_node(raw, rootfs_part)
            _, cb = raw.sh((CURL % 300) + " -T /mnt/d%s %s/up/boot.img?sha256=%s"
                           % (boot_part, base, rows["boot_a"]["sha256"]), wait=360)
            _, cr = raw.sh((CURL % 600) + " -T /mnt/d%s %s/up/rootfs.img?sha256=%s"
                           % (rootfs_part, base, rows["rootfs_stock"]["sha256"]), wait=660)
            if cb != 0 or cr != 0:
                raise Refused("depot upload of RP0103 failed (rc=%d,%d)" % (cb, cr), exit_code=5)
            up_boot, up_rootfs = up / "boot.img", up / "rootfs.img"
            extent = rawshell.squashfs_extent_bytes(up_rootfs)
            if extent is None:
                raise Refused("pulled stock rootfs has invalid squashfs header", exit_code=5)
            with open(up_rootfs, "r+b") as fh:
                fh.truncate(extent)
            shutil.copyfile(up_boot, stock_dir / "stock-p38-boot_b.img")
            shutil.copyfile(up_rootfs, stock_dir / "stock-p39-rootfs_b.squashfs")
        finally:
            server.stop()
    report["stock_archive_pulled"] = str(stock_dir)
    return verify_stock_archive(stock_dir, rows)


def forced_backup_stock(a, raw: rawshell.Raw, images: dict, slot: str, buildnum: str | None,
                        rows: dict, report: dict, log_dir: Path) -> None:
    rootfs_part, boot_part = rawshell.SLOT[slot]
    hasher = raw.hasher
    got_boot = rawshell.partition_digest(raw, boot_part)
    got_rootfs = rawshell.partition_digest(raw, rootfs_part)
    if images.get("stock_boot") and images.get("stock_rootfs"):
        want_boot = rawshell.file_digest(images["stock_boot"], hasher)
        want_rootfs = rawshell.padded_digest(images["stock_rootfs"], rawshell.PART_BYTES[rootfs_part], hasher)
    elif hasher == "sha256sum":
        want_boot, want_rootfs = rows["boot_a"]["sha256"], rows["rootfs_stock"]["sha256"]
    else:
        raise Refused("stock archive missing and raw shell lacks sha256sum", exit_code=5)
    if got_boot != want_boot or got_rootfs != want_rootfs or buildnum != RP0103_BUILDNUM:
        raise Refused("forced backup: active partitions or BUILDNUM do not match RP0103", exit_code=5)
    if not (images.get("stock_boot") and images.get("stock_rootfs")):
        images["stock_boot"], images["stock_rootfs"] = pull_stock_archive_via_depot(
            a, raw, slot, rows, a.stock_dir, report, log_dir)


def stage_ssh_pubkey_raw(con, raw: rawshell.Raw, pubkey_text: str, log_dir: Path, report: dict) -> None:
    """Stage operator SSH pubkey into registered V5->V6 interop path `/mnt/data/v5/etc/authorized_keys`."""
    local_pub = log_dir / "staged_authorized_keys"
    local_pub.write_text(pubkey_text, encoding="utf-8", newline="\n")
    raw.sh("mkdir -p /mnt/data/v5/etc && chmod 755 /mnt/data/v5 /mnt/data/v5/etc")
    if not lk_write.send_file(con, local_pub, INTEROP_AUTH_KEYS_REL, 1.0):
        raise Refused("failed staging SSH public key")
    _out, code = raw.sh("chmod 600 /mnt/data/%s && sync" % INTEROP_AUTH_KEYS_REL)
    if code != 0 or raw.hash_of("/mnt/data/" + INTEROP_AUTH_KEYS_REL) != rawshell.file_digest(local_pub, raw.hasher):
        raise Refused("staged authorized_keys verification mismatch")
    report["ssh_pubkey_staged"] = True


def depot_stage(a, raw: rawshell.Raw, images: dict, want: dict, log_dir: Path,
                remote: dict | None = None) -> bool:
    remote = remote or {"boot": ROUNDTRIP + "/boot.img", "rootfs": ROUNDTRIP + "/rootfs.squashfs"}
    pc_ip = getattr(a, "pc_ip", None) or detect_pc_ip(a.host)
    if not pc_ip:
        return False
    staging = Path(tempfile.mkdtemp(prefix="depot-", dir=log_dir))
    shutil.copyfile(images["boot"], staging / "boot.img")
    shutil.copyfile(images["rootfs"], staging / "rootfs.squashfs")
    server = depot.Depot(staging, host=pc_ip, port=getattr(a, "depot_port", 0) or 0)
    try:
        port = server.start()
        if not rawshell.network_up(raw, pc_ip):
            return False
        base = "http://%s:%d" % (pc_ip, port)
        return (rawshell.depot_fetch(raw, base + "/boot.img", "/mnt" + remote["boot"], want["boot"])
                and rawshell.depot_fetch(raw, base + "/rootfs.squashfs", "/mnt" + remote["rootfs"], want["rootfs"]))
    finally:
        server.stop()
        shutil.rmtree(staging, ignore_errors=True)


def obtain_images(a, raw: rawshell.Raw, con, images: dict, log_dir: Path, report: dict) -> dict:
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
            report["images_from"] = "ticket"
    if not src and a.transfer in ("auto", "depot"):
        raw.sh("mkdir -p /mnt%s" % ROUNDTRIP)
        if depot_stage(a, raw, images, want, log_dir):
            src = {"boot": ROUNDTRIP + "/boot.img", "rootfs": ROUNDTRIP + "/rootfs.squashfs"}
            report["images_from"] = "depot"
    if not src and a.transfer in ("auto", "serial"):
        raw.sh("mkdir -p /mnt%s" % ROUNDTRIP)
        if (rawshell.blast_upload(con, images["boot"], "/mnt%s/boot.img" % ROUNDTRIP, raw.hasher, log=print)
                and rawshell.blast_upload(con, images["rootfs"], "/mnt%s/rootfs.squashfs" % ROUNDTRIP,
                                          raw.hasher, log=print)):
            src = {"boot": ROUNDTRIP + "/boot.img", "rootfs": ROUNDTRIP + "/rootfs.squashfs"}
            report["images_from"] = "serial"
    if not src:
        raise Refused("V6 pair could not be staged on box; nothing written")
    return src


def phase_serial_to_v6(a, images: dict, rows: dict, report: dict) -> dict:
    log_dir = Path(a.log_dir)
    con = Console(a.port, log_dir / ("lk-to-v6-%s.raw" % time.strftime("%Y%m%d-%H%M%S")))
    report["stage"] = "trap"
    caught_lk = False
    try:
        stop = start_kicker(a)
        if not con.trap(a.trap_timeout):
            stop.set()
            raise Refused("TRAP FAILED: LK not caught on %s" % a.port)
        stop.set()
        caught_lk = True
        if not con.enter_raw_shell():
            raise Refused("RAW SHELL NOT READY")
        lk_write.prepare(con)
        report["stage"] = "backup"
        raw = rawshell.Raw(con)
        if rawshell.pick_hasher(raw) is None:
            raise Refused("raw shell lacks sha256sum and md5sum")
        slot = rawshell.slot_of(rawshell.parse_cmdline(raw.val("cat /proc/cmdline") or ""))
        if slot is None:
            raise Refused("cannot read active slot from /proc/cmdline")
        report["bootslot"] = slot
        raw.sh("mkdir -p /mnt%s" % ROUNDTRIP)
        if a.rehearse:
            if not rawshell.capture_matches_box(raw, Path(a.backup), ("p25", "p26", "p38", "p39"), report):
                raise Refused("forced backup does not match %s; nothing written" % a.backup, exit_code=5)
        else:
            forced_backup_stock(a, raw, images, slot, rawshell.stock_buildnum(raw), rows, report, log_dir)
        if images.get("ssh_pubkey"):
            stage_ssh_pubkey_raw(con, raw, images["ssh_pubkey"], log_dir, report)
        src = obtain_images(a, raw, con, images, log_dir, report)
        if rawshell.warm_rootfs(raw) is None:
            raise Refused("could not warm running rootfs into page cache")
        algo = rawshell.ALGO[raw.hasher]
        rootfs_part, boot_part = rawshell.SLOT[slot]
        plan = lk_flash.build_plan(
            {rootfs_part: src["rootfs"], boot_part: src["boot"]},
            {rootfs_part: {algo: report["image_digests"]["rootfs"]},
             boot_part: {algo: report["image_digests"]["boot"]}},
            slot, True, time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        )
        (log_dir / "plan.sh").write_text(plan, encoding="utf-8", newline="\n")
        report["stage"] = "write"
        rawshell.push_plan(con, plan, log_dir, a.timeout)
        report["stage"] = "hop2"
        return src
    finally:
        try:
            end = rawshell.reboot_session(con, report, caught_lk, hold=a.hold)
        finally:
            con.close()
        if end in ("stranded", "held"):
            report["box_needs_hand"] = True


def phase_ssh_to_v6(a, images: dict, src: dict, report: dict) -> None:
    cmd = wait_ssh(a, a.ssh_wait)
    slot = rawshell.slot_of(cmd)
    if slot != report["bootslot"]:
        raise Refused("box came back on slot %r instead of written slot %r" % (slot, report["bootslot"]))
    report["state_hop1"] = ssh(a, "lg6151m-upgrade status; lg6151m-slot status --hashes")
    peer_rootfs, peer_boot = rawshell.SLOT[rawshell.PEER[slot]]
    TRIPS.mkdir(parents=True, exist_ok=True)
    out_dir = TRIPS / (time.strftime("%Y%m%d-%H%M%S") + "-to-v6-peer")
    if tripbackup.capture(a.host, a.key, [peer_boot, peer_rootfs], out_dir) != 0:
        raise Refused("forced backup of peer slot failed", exit_code=5)
    boot_sha = rawshell.file_digest(images["boot"])
    rootfs_sha = rawshell.file_digest(images["rootfs"])
    ssh(a, "lg6151m-slot write-inactive --boot %s --rootfs %s --boot-sha256 %s --rootfs-sha256 %s --yes"
        % (src["boot"], src["rootfs"], boot_sha, rootfs_sha))
    status = parse_kv(ssh(a, "lg6151m-slot status --hashes"))
    peer = rawshell.PEER[slot]
    if status.get("slot_%s_boot_sha256" % peer) != boot_sha or status.get("slot_%s_rootfs_sha256" % peer) != rootfs_sha:
        raise Refused("peer slot read-back mismatch after write-inactive")
    if slot == "b":
        ssh(a, "lg6151m-slot switch a --yes")
        soft_reboot(a)
        time.sleep(20)
        if rawshell.slot_of(wait_ssh(a, a.ssh_wait)) != "a":
            raise Refused("box did not return on slot a")
    report["state_final"] = ssh(a, "lg6151m-upgrade status; lg6151m-slot status --hashes")


def preflight_v6(a, report: dict) -> str:
    upgrade = ssh(a, "lg6151m-upgrade status")
    status_text = ssh(a, "lg6151m-slot status --hashes")
    report["upgrade_before"], report["slot_before"] = upgrade, status_text
    if not idle(upgrade, status_text):
        raise Refused("box has a pending upgrade or uncommitted trial; finish it first")
    slot = parse_kv(status_text).get("active_slot")
    if slot not in rawshell.SLOT:
        raise Refused("cannot determine active_slot from lg6151m-slot status")
    return slot


def wait_for_stock(a, report: dict) -> str:
    end = time.time() + a.wait
    went_down = False
    while time.time() < end:
        if not went_down:
            if ssh_ok(a, "cat /proc/cmdline"):
                time.sleep(5)
                continue
            went_down = True
            report["down_at"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        time.sleep(10)
        if ssh_ok(a, "cat /proc/cmdline"):
            report["outcome"] = "v6-ssh"
            return "v6"
        for host in stock_web.discover_hosts(preferred_host=a.host, stock_host=a.stock_host):
            page = stock_web.http_answers("http://%s/" % host)
            if not page or not page_is_stock(page[1]):
                continue
            time.sleep(a.settle)
            if ssh_ok(a, "cat /proc/cmdline") or ssh_ok(a, "cat /proc/cmdline", host):
                report["outcome"] = "v6-ssh"
                return "v6"
            report["outcome"] = {"address": host, "http_status": page[0], "ssh": "silent"}
            return "stock"
    raise Refused("nothing answered for %.0f s after reboot" % a.wait)


def _to_stock_prepare(a, rows: dict, report: dict) -> int:
    stock_boot, stock_rootfs = verify_stock_archive(a.stock_dir, rows)
    slot = preflight_v6(a, report)
    peer = rawshell.PEER[slot]

    report["stage"] = "backup"
    if a.backup:
        backup = a.backup
        if tripbackup.verify(backup) != 0:
            raise Refused("%s is not a valid tripbackup capture" % backup)
    else:
        TRIPS.mkdir(parents=True, exist_ok=True)
        backup = TRIPS / (time.strftime("%Y%m%d-%H%M%S") + "-to-stock")
        if tripbackup.capture(a.host, a.key, list(tripbackup.PARTITIONS), backup) != 0:
            raise Refused("forced backup failed; nothing written", exit_code=5)
    report["backup"] = str(backup)
    status = parse_kv(ssh(a, "lg6151m-slot status --hashes"))
    if not backup_matches_status(backup, status):
        raise Refused("capture %s does not match current box slots" % backup)

    report["stage"] = "ticket"
    want = {"boot": status["slot_%s_boot_sha256" % slot], "rootfs": status["slot_%s_rootfs_sha256" % slot]}
    extent = int(status["slot_%s_rootfs_bytes" % slot])
    rootfs_part, boot_part = rawshell.SLOT[slot]
    ticket = dict(TICKET)
    on_box = ssh(a, box_digests((ticket["boot"], ticket["rootfs"]))).split()
    if on_box != [want["boot"], want["rootfs"]]:
        if free_bytes(a) < STAGE_BYTES + TICKET_BYTES + MARGIN_BYTES:
            raise Refused("insufficient space on /data for V6 return ticket")
        ssh(a, "mkdir -p %s && dd if=/dev/mmcblk0%s of=%s/boot.img bs=65536 && "
               "dd if=/dev/mmcblk0%s of=%s/rootfs.squashfs bs=4096 count=%d && sync"
               % (ROUNDTRIP, boot_part, ROUNDTRIP, rootfs_part, ROUNDTRIP, extent // 4096))
        ticket = {"boot": ROUNDTRIP + "/boot.img", "rootfs": ROUNDTRIP + "/rootfs.squashfs"}
    local = Path(a.log_dir) / "ticket.tsv"
    local.write_text("".join("%s\t%s\t%s\n" % (n, want[n], ticket[n]) for n in ("boot", "rootfs")),
                     encoding="utf-8", newline="\n")
    ssh(a, "mkdir -p %s" % ROUNDTRIP)
    tripbackup.stream_upload(tripbackup.ssh_argv(a.host, a.key, "cat > %s" % TICKET_TSV), local)
    if ticket_paths(ssh(a, "cat %s" % TICKET_TSV)) != {n: (want[n], ticket[n]) for n in want}:
        raise Refused("return ticket write verification failed")

    report["stage"] = "stage"
    padded = Path(a.log_dir) / "stock-rootfs-128m.img"
    if pad_image(stock_rootfs, padded, rawshell.PART_BYTES["p26"]) != rows["rootfs_stock"]["sha256"]:
        raise Refused("zero-padded stock archive mismatch")
    push(a, stock_boot, STOCK_BOOT)
    push(a, padded, STOCK_ROOTFS)
    if ssh(a, box_digests((STOCK_BOOT, STOCK_ROOTFS))).split() != [rows["boot_a"]["sha256"], rows["rootfs_stock"]["sha256"]]:
        raise Refused("staged stock pair digest mismatch on device")
    report["twins"] = twin_report(ssh(a, twins_cmd()))
    if a.dry_run:
        report["dry_run"] = True
        return 0

    report["stage"] = "write"
    ssh(a, "lg6151m-slot write-inactive --boot %s --rootfs %s --boot-sha256 %s --rootfs-sha256 %s "
           "--allow-vendor-forensics --yes" % (STOCK_BOOT, STOCK_ROOTFS, rows["boot_a"]["sha256"],
                                               rows["rootfs_stock"]["sha256"]))
    report["slot_after"] = ssh(a, "lg6151m-slot status --hashes")
    if not inactive_is_stock(parse_kv(report["slot_after"]), peer, rows):
        raise Refused("inactive slot does not read back as RP0103")
    ssh(a, "rm -f %s %s; sync" % (STOCK_BOOT, STOCK_ROOTFS))
    return 0


def _to_stock_trigger(a, rows: dict, report: dict) -> int:
    slot = preflight_v6(a, report)
    peer = rawshell.PEER[slot]
    status = parse_kv(report["slot_before"])
    if not inactive_is_stock(status, peer, rows):
        raise Refused("inactive slot is not RP0103: run prepare first")
    if not a.clean_v6_data:
        ticket = ticket_paths(ssh(a, "cat %s" % TICKET_TSV))
        if not ticket_matches(ticket, status, slot):
            raise Refused("return ticket missing or does not match active V6 pair")
        if ssh(a, box_digests((ticket["boot"][1], ticket["rootfs"][1]))).split() != [
            ticket["boot"][0], ticket["rootfs"][0]
        ]:
            raise Refused("return ticket files on /data do not hash as running V6 pair")
    slot_cmd = getattr(a, "slot_bin", "lg6151m-slot") or "lg6151m-slot"
    if a.dry_run:
        report["dry_run"] = True
        report["trigger_mode"] = "switch-uncommitted"
        return 0
    if a.clean_v6_data:
        if not report.get("backup") and not a.backup:
            raise Refused("--clean-v6-data in standalone trigger requires --backup verified first", exit_code=2)
        if a.backup and tripbackup.verify(a.backup) != 0:
            raise Refused("--backup verification failed; refusing --clean-v6-data", exit_code=5)
    report["trigger_mode"] = "switch-uncommitted"
    ssh(a, "%s switch %s --uncommitted --allow-vendor-forensics --yes" % (slot_cmd, peer))
    if a.clean_v6_data:
        ssh(a, "rm -rf %s && sync; (sleep 3; reboot) >/dev/null 2>&1 &" % " ".join(V6_DATA_CLEAN_TARGETS))
        report["cleaned_v6_data"] = True
    else:
        ssh(a, "sync; (sleep 3; reboot) >/dev/null 2>&1 &")
    report["stage"] = "wait"
    return 0 if wait_for_stock(a, report) == "stock" else 6


def cmd_to_v6(a, report: dict) -> int:
    rows = rawshell.lock_rows()
    log_dir = Path(a.log_dir)
    if a.rehearse:
        if not a.backup:
            raise Refused("--rehearse requires --backup", exit_code=2)
        stock_boot, stock_rootfs = None, None
    else:
        try:
            stock_boot, stock_rootfs = verify_stock_archive(a.stock_dir, rows)
        except Refused:
            stock_boot, stock_rootfs = None, None
    if a.bundle:
        boot, rootfs = extract_bundle(a.bundle, log_dir / "bundle")
    elif a.boot and a.rootfs:
        boot, rootfs = a.boot, a.rootfs
    elif a.backup:
        boot, rootfs = pair_from_backup(a.backup, log_dir)
    else:
        raise Refused("give --bundle, --boot + --rootfs, or --backup", exit_code=2)
    digests = verify_v6_pair(boot, rootfs, rawshell.versions_rootfs_sha256s(), load_ledger(),
                             allow_custom=a.allow_custom)
    images = {
        "boot": boot, "rootfs": rootfs,
        "stock_boot": stock_boot, "stock_rootfs": stock_rootfs,
        "ssh_pubkey": read_ssh_pubkey(a.ssh_pubkey, a.key),
    }
    report["v6_pair"] = digests
    src = phase_serial_to_v6(a, images, rows, report)
    if report.get("box_needs_hand"):
        raise Refused("raw-shell session ended stranded", exit_code=7)
    if a.rehearse:
        report["state_final"] = wait_ssh(a, a.ssh_wait)
    else:
        phase_ssh_to_v6(a, images, src, report)
    return 0


def cmd_to_stock(a, report: dict) -> int:
    rows = rawshell.lock_rows()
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
            stop = start_kicker(a)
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
                raise Refused("raw shell needs sha256sum to verify RP0103 archive")
            slot = rawshell.slot_of(rawshell.parse_cmdline(raw.val("cat /proc/cmdline") or ""))
            if slot is None:
                raise Refused("cannot read active slot from /proc/cmdline")
            forced_backup_stock(a, raw, {}, slot, rawshell.stock_buildnum(raw), rows, report, log_dir)
            return 0
        finally:
            rawshell.reboot_session(con, report, caught_lk)
            con.close()
    TRIPS.mkdir(parents=True, exist_ok=True)
    out = a.out or (TRIPS / (time.strftime("%Y%m%d-%H%M%S") + "-v6-backup"))
    report["backup"] = str(out)
    return tripbackup.capture(a.host, a.key, list(tripbackup.PARTITIONS), out)


def cmd_verify(a, _report: dict) -> int:
    ok = True
    if a.backup:
        ok = tripbackup.verify(a.backup) == 0 and ok
    if a.stock_dir:
        verify_stock_archive(a.stock_dir, rawshell.lock_rows())
    if a.bundle or (a.boot and a.rootfs):
        with tempfile.TemporaryDirectory() as td:
            boot, rootfs = extract_bundle(a.bundle, Path(td)) if a.bundle else (a.boot, a.rootfs)
            digests = verify_v6_pair(boot, rootfs, rawshell.versions_rootfs_sha256s(),
                                     load_ledger(), allow_custom=a.allow_custom)
            print("verify v6 pair: OK (boot %s.. rootfs %s..)" % (digests["boot"][:12], digests["rootfs"][:12]))
    if not (a.backup or a.stock_dir or a.bundle or (a.boot and a.rootfs)):
        raise Refused("specify at least one of --backup, --stock-dir, --bundle, or --boot + --rootfs", exit_code=2)
    return 0 if ok else 4


def cmd_status(a, report: dict) -> int:
    info: dict = {"host": a.host, "candidates": []}
    if ssh_ok(a, "test -x /usr/sbin/lg6151m-slot || grep -qi openwrt /etc/openwrt_release"):
        info["os"] = "v6-ssh"
        info["upgrade"] = parse_kv(ssh(a, "lg6151m-upgrade status"))
        info["slot"] = parse_kv(ssh(a, "lg6151m-slot status --hashes"))
        info["return_ticket"] = ticket_paths(ssh(a, "cat %s 2>/dev/null || true" % TICKET_TSV))
        report["status"] = info
        return 0
    for host in stock_web.discover_hosts(preferred_host=a.host, stock_host=a.stock_host):
        page = stock_web.http_answers("http://%s/" % host, timeout=3.0)
        if page:
            kind = "stock" if page_is_stock(page[1]) else "other"
            info["candidates"].append({"host": host, "kind": kind, "http_status": page[0]})
    info["os"] = info["candidates"][0]["kind"] if info["candidates"] else "unreachable"
    report["status"] = info
    return 0 if info["os"] != "unreachable" else 3


def _add_common_net(p: argparse.ArgumentParser) -> None:
    p.add_argument("--host", default=DEFAULT_HOST)
    p.add_argument("--key", type=Path, default=DEFAULT_KEY)
    p.add_argument("--stock-host", default="")
    p.add_argument("--stock-dir", type=Path, default=STOCK_DIR)
    p.add_argument("--log-dir", default="")


def _add_serial_args(p: argparse.ArgumentParser) -> None:
    p.add_argument("--port", default="COM6")
    p.add_argument("--pc-ip")
    p.add_argument("--depot-port", type=int, default=0)
    p.add_argument("--reboot", choices=sorted(REBOOT_TEXT), default="manual")
    p.add_argument("--trap-timeout", type=float, default=600.0)
    p.add_argument("--timeout", type=float, default=900.0)
    p.add_argument("--hold", action="store_true")


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_v6 = sub.add_parser("to-v6", help="install or return to V6 OpenWrt from RP0103 stock")
    _add_common_net(p_v6)
    _add_serial_args(p_v6)
    p_v6.add_argument("--bundle", type=Path)
    p_v6.add_argument("--boot", type=Path)
    p_v6.add_argument("--rootfs", type=Path)
    p_v6.add_argument("--backup", type=Path)
    p_v6.add_argument("--allow-custom", action="store_true")
    p_v6.add_argument("--ssh-pubkey", type=Path, default=None)
    p_v6.add_argument("--rehearse", action="store_true")
    p_v6.add_argument("--transfer", choices=("auto", "depot", "serial"), default="auto")
    p_v6.add_argument("--ssh-wait", type=float, default=300.0)
    p_v6.add_argument("--yes", action="store_true")

    p_st = sub.add_parser("to-stock", help="move a V6 OpenWrt box directly back to RP0103 stock")
    _add_common_net(p_st)
    _add_serial_args(p_st)
    p_st.add_argument("--stage", choices=("prepare", "trigger", "all"), default="all")
    p_st.add_argument("--backup", type=Path)
    p_st.add_argument("--clean-v6-data", action="store_true")
    p_st.add_argument("--slot-bin", default="lg6151m-slot")
    p_st.add_argument("--dry-run", action="store_true")
    p_st.add_argument("--wait", type=float, default=600.0)
    p_st.add_argument("--settle", type=float, default=60.0)
    p_st.add_argument("--yes", action="store_true")

    p_bk = sub.add_parser("backup", help="verified backup of V6 slots or stock RP0103 archive")
    _add_common_net(p_bk)
    _add_serial_args(p_bk)
    p_bk.add_argument("--out", type=Path, default=None)
    p_bk.add_argument("--from-stock", action="store_true")

    p_vf = sub.add_parser("verify", help="offline verification of backup, stock archive, or V6 pair")
    p_vf.add_argument("--backup", type=Path, default=None)
    p_vf.add_argument("--stock-dir", type=Path, default=None)
    p_vf.add_argument("--bundle", type=Path, default=None)
    p_vf.add_argument("--boot", type=Path, default=None)
    p_vf.add_argument("--rootfs", type=Path, default=None)
    p_vf.add_argument("--allow-custom", action="store_true")

    p_ro = sub.add_parser("status", help="read-only V6 / stock status probe")
    _add_common_net(p_ro)
    return ap


def main(argv=None) -> int:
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
    if a.cmd in ("to-v6", "to-stock") and not a.yes:
        ap.error("refusing to write or reboot without --yes")
    if not a.log_dir:
        a.log_dir = str(REPO / "_local" / "evidence" / (time.strftime("%Y%m%d-%H%M%S") + "-" + a.cmd))
    log_dir = Path(a.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    report: dict = {"tool": "stocktrip", "cmd": a.cmd}
    if device_lock.acquire(OWNER, "stocktrip " + a.cmd) != 0:
        return 3
    hb = device_lock.Heartbeat(OWNER)
    hb.__enter__()
    rc = 0
    try:
        rc = {"to-v6": cmd_to_v6, "to-stock": cmd_to_stock, "backup": cmd_backup}[a.cmd](a, report)
    except Refused as exc:
        print("REFUSED: %s" % exc, file=sys.stderr)
        rc = 7 if report.get("box_needs_hand") else (exc.exit_code or STAGE_RC.get(report.get("stage"), 2))
        report["error"] = str(exc)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        print("FAILED: %s" % exc, file=sys.stderr)
        rc = 7 if report.get("box_needs_hand") else STAGE_RC.get(report.get("stage"), 1)
        report["error"] = str(exc)
    finally:
        hb.__exit__(None, None, None)
        device_lock.release(OWNER)
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
