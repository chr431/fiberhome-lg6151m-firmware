#!/usr/bin/env python3
"""rawshell.py -- the steps two round-trip tools share inside ONE raw-shell session.

Why this exists
---------------
A PID-1 /bin/sh in the LK raw shell reads EOF and panics the moment the serial
port closes (docs/runbooks/vendor-slot-operations.md), so every step of a
flash - trap, environment, digests, image transfer, the write - must happen
inside one tool invocation that owns COM6 from the Ctrl-C barrage to the
reboot. `lk_console.Console` owns the port and the pacing, `lk_write` the
small-file upload, `lk_flash` the gated write; none of them can hand a live
session to another process. This module adds what the stock<->V5 round trip
(ADR-0051) needs between them. It has no CLI: `stocktrip.py`
drive it.

What works in a raw shell, and what does not
-------------------------------------------
- Stock or V5 kernel, rootfs mounted read-only as `/`, `/data` mounted by the
  caller at `/mnt/data`, `/mnt` a tmpfs, `/dev` possibly read-only and empty:
  no `/dev/null`, no `2>/dev/null`, no `command -v`, no `base64` applet on the
  stock image (`openssl base64` is there), maybe no `sha256sum` (`md5sum` is).
- Partition nodes are built under /mnt from /proc/partitions, never hard-coded.
- The stock kernel may print modem logs on the console at any moment, so every
  value is asked for with a prefix and every command is retried when the
  answer is not well-formed.
- A marker must not appear in the shell's echo of the command that prints it:
  `echo "V"<n>"="$(cmd)` echoes as `V"12"="$(cmd)` and prints `V12=<value>`.

Safety
------
Nothing here writes a partition. The write is `lk_flash.build_plan`, uploaded
and run through `push_plan`; everything before it is reading.
"""
from __future__ import annotations

import base64
import hashlib
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import lk_write  # noqa: E402

# active slot -> (rootfs partition, boot partition)
SLOT = {"a": ("p26", "p25"), "b": ("p39", "p38")}
PEER = {"a": "b", "b": "a"}
PART_DEV = {"p1": "mmcblk0p1", "p7": "mmcblk0p7", "p8": "mmcblk0p8", "p9": "mmcblk0p9",
            "p10": "mmcblk0p10", "p25": "mmcblk0p25", "p26": "mmcblk0p26",
            "p38": "mmcblk0p38", "p39": "mmcblk0p39"}
BOOTCTRL_OFFSET = 2060
HEALTHY = {"a": "0f000100000e00010000", "b": "0e000100000f00010000"}
PART_BYTES = {"p25": 33554432, "p26": 134217728, "p38": 33554432, "p39": 134217728}
HEXLEN = {"sha256sum": 64, "md5sum": 32}
ALGO = {"sha256sum": "sha256", "md5sum": "md5"}
PLAN_REL = "v5/tmp/.lkplan.sh"
PLAN = "/mnt/data/" + PLAN_REL
PLOG = "/mnt/data/v5/tmp/.lkplan.log"


# ---------------------------------------------------------------- pure helpers
def parse_cmdline(text: str) -> dict:
    """bootslot, root and init out of a /proc/cmdline print; missing keys are absent."""
    out = {}
    for key in ("bootslot", "root", "init"):
        m = re.search(r"(?<![A-Za-z0-9_])%s=([^\s]+)" % key, text)
        if m:
            out[key] = m.group(1)
    return out


def slot_of(cmdline: dict) -> str | None:
    """The active slot from bootslot=a|b, else from root=/dev/mmcblk0p26|p39."""
    if cmdline.get("bootslot") in SLOT:
        return cmdline["bootslot"]
    root = cmdline.get("root", "")
    for slot, (rootfs, _boot) in SLOT.items():
        if root.endswith("mmcblk0" + rootfs):
            return slot
    return None


def node(part: str) -> str:
    return "/mnt/d%s" % part


def device_ip_for(pc_ip: str) -> str:
    """The address the box takes in the raw shell: the PC's subnet, host part 77.

    169.254.0.0/16 is link-local (no DHCP server answered), anything else is
    treated as a /24 - the shape every LAN on this box has used.
    """
    parts = pc_ip.split(".")
    if len(parts) != 4:
        raise ValueError("not an IPv4 address: %r" % pc_ip)
    if parts[:2] == ["169", "254"]:
        return "169.254.%s.77" % parts[2]
    return "%s.%s.%s.77" % tuple(parts[:3])


def netmask_for(pc_ip: str) -> str:
    return "255.255.0.0" if pc_ip.split(".")[:2] == ["169", "254"] else "255.255.255.0"


def b64_block_lines(text: str) -> tuple[bool, list[str], str | None]:
    """(seen, base64 lines, the first line that was not base64) between the markers.

    With the echo off, the shell's prompt sits in front of the START word on
    the same line - measured on the box, 2026-12-03: `~ # B64START` - so a
    line that ends with the word is the marker.
    """
    seen = False
    chunk: list[str] = []
    foreign = None
    for line in text.replace("\r", "").split("\n"):
        s = line.strip()
        if not seen:
            if s.endswith("B64START"):
                seen = True
            continue
        if s.endswith("B64END"):
            break
        if not s:
            continue
        if re.fullmatch(r"[A-Za-z0-9+/=]+", s):
            chunk.append(s)
        elif foreign is None:
            foreign = s
    return seen, chunk, foreign


def decode_b64_block(text: str) -> bytes | None:
    """Decode the base64 between the START and END lines; None when it is not clean.

    With the echo off, only the program prints those two words - the START on
    the prompt's line; anything else between them - a kernel log line, a stray
    prompt - makes the block dirty and the caller retries.
    """
    seen, chunk, foreign = b64_block_lines(text)
    if not seen or foreign is not None or not chunk:
        return None
    body = "".join(chunk)
    try:
        return base64.b64decode(body, validate=True)
    except Exception:
        return None


def digest_of(data: bytes, hasher: str) -> str:
    return hashlib.new(ALGO[hasher], data).hexdigest()


def padded_digest(path: Path, size: int, hasher: str = "sha256sum") -> str:
    """Digest of a file's bytes followed by zeros up to `size` bytes in total."""
    h = hashlib.new(ALGO[hasher])
    left = size
    with open(path, "rb") as fh:
        while True:
            buf = fh.read(1 << 20)
            if not buf:
                break
            h.update(buf)
            left -= len(buf)
    if left < 0:
        raise ValueError("%s is larger than %d bytes" % (path, size))
    zeros = bytes(1 << 20)
    while left > 0:
        n = min(left, len(zeros))
        h.update(zeros[:n])
        left -= n
    return h.hexdigest()


def file_digest(path: Path, hasher: str = "sha256sum") -> str:
    h = hashlib.new(ALGO[hasher])
    with open(path, "rb") as fh:
        for buf in iter(lambda: fh.read(1 << 20), b""):
            h.update(buf)
    return h.hexdigest()


def prefix_digest(path: Path, nbytes: int, hasher: str = "sha256sum") -> str:
    """Digest of the first nbytes of a file - what a squashfs extent hashes as."""
    h = hashlib.new(ALGO[hasher])
    left = nbytes
    with open(path, "rb") as fh:
        while left > 0:
            buf = fh.read(min(left, 1 << 20))
            if not buf:
                raise ValueError("%s is shorter than %d bytes" % (path, nbytes))
            h.update(buf)
            left -= len(buf)
    return h.hexdigest()


def boot_image_ok(path: Path) -> bool:
    """ANDROID! at 0 and the MTK cert1 marker - what v5slot checks before it writes.

    The marker sits deep inside the image (6.8 MiB into the stock boot image,
    10.1 MiB into g26), so the whole file is scanned, as the on-box check does.
    """
    if path.stat().st_size != PART_BYTES["p25"]:
        return False
    tail = b""
    with open(path, "rb") as fh:
        head = fh.read(8)
        if head != b"ANDROID!":
            return False
        for buf in iter(lambda: fh.read(1 << 20), b""):
            if b"cert1" in tail + buf:
                return True
            tail = buf[-4:]
    return False


def squashfs_extent_bytes(path: Path) -> int | None:
    """bytes_used of a squashfs image rounded up to 4 KiB, or None when it is not one."""
    with open(path, "rb") as fh:
        head = fh.read(64)
    if len(head) < 48 or head[:4] != b"hsqs":
        return None
    used = int.from_bytes(head[40:48], "little")
    if used < 4096 or used > PART_BYTES["p26"]:
        return None
    return (used + 4095) // 4096 * 4096


# ---------------------------------------------------------------- session driver
class Raw:
    """Commands over one live Console, each answer immune to the echo and to noise.

    The console echoes every command it is given, so a marker must be absent
    from the command's own echo and present only in what the command prints:
    `echo "V3"="$(cmd)` echoes as `V3"="$(cmd)` and prints `V3=<value>`. The
    first version wrote the `=` inside the quotes, the echo matched, every read
    stopped at the echo, and a clean console answered four good digests that
    the tool read as "no hash tool" (measured on the box, 2026-12-03).
    """

    def __init__(self, con):
        self.con = con
        self.n = 0
        self.hasher: str | None = None

    def _finish(self, out: str, pattern: str):
        """The value may arrive in the read after the marker: look once more when it is missing or empty."""
        m = re.search(pattern, out)
        if not m or m.group(1) == "":
            more = self.con.drain(0.3)
            if more:
                again = re.search(pattern, out + more)
                if again and again.group(1) != "":
                    return out + more, again
                m = m or again
        return out, m

    def sh(self, cmd: str, wait: float = 4.0):
        """Run cmd; return (output, exit code or -1). Waits for the code marker."""
        self.n += 1
        tag = "R%d" % self.n
        out = self.con.paced('%s; echo "%s"=$?' % (cmd, tag), wait=wait, until=((tag + "=").encode(),))
        out, m = self._finish(out, re.escape(tag) + r"=(\d+)")
        return out, (int(m.group(1)) if m else -1)

    def val(self, cmd: str, wait: float = 4.0):
        """echo "V<n>"="$(cmd)": the printed value with outer whitespace removed."""
        self.n += 1
        tag = "V%d" % self.n
        out = self.con.paced('echo "%s"="$(%s)"' % (tag, cmd), wait=wait, until=((tag + "=").encode(),))
        out, m = self._finish(out, re.escape(tag) + r"=([^\r\n]*)")
        return m.group(1).strip() if m else None

    def hash_of(self, path: str, wait: float = 300.0) -> str | None:
        """Digest of a file's bytes on the box.

        A path is read with `cat` - a bare path in a pipeline would be run as a
        command, and what would be hashed is the empty output of its failure.
        A pipeline that prints the bytes goes through `hash_reader`.
        """
        return self.hash_reader("cat %s" % path, wait)

    def hash_reader(self, reader: str, wait: float = 300.0) -> str | None:
        """Digest of what a pipeline prints; retried because console noise can cut a line."""
        if self.hasher is None:
            return None
        width = HEXLEN[self.hasher]
        for _ in range(3):
            v = self.val("%s | %s | cut -c1-%d" % (reader, self.hasher, width), wait=wait)
            if v and re.fullmatch(r"[0-9a-f]{%d}" % width, v):
                return v
        return None


def pick_hasher(raw: Raw) -> str | None:
    """sha256sum when the image has it, else md5sum, else None (nothing can be verified)."""
    for tool in ("sha256sum", "md5sum"):
        raw.hasher = tool
        for _ in range(2):
            v = raw.val("%s /proc/uptime | cut -c1-%d" % (tool, HEXLEN[tool]))
            if v and re.fullmatch(r"[0-9a-f]{%d}" % HEXLEN[tool], v):
                return tool
    raw.hasher = None
    return None


def make_node(raw: Raw, part: str) -> bool:
    out, code = raw.sh("rm -f %s; set -- $(grep ' %s$' /proc/partitions); "
                       "[ -n \"$2\" ] && mknod %s b $1 $2" % (node(part), PART_DEV[part], node(part)))
    return code == 0


def read_bootctrl(raw: Raw) -> bytes | None:
    """The ten bytes at p1[2060..2069], or None when no encoder is available."""
    if not make_node(raw, "p1"):
        return None
    for enc in ("openssl base64", "base64"):
        for _ in range(2):
            raw.n += 1
            tag = "B%d" % raw.n
            # stderr stays out of the pipe: dd's "10 bytes copied" report would
            # ride along into the encoder and the block would not be ten bytes
            out = raw.con.paced('echo "%s"="$(dd if=%s bs=1 skip=%d count=10 | %s | tr -d "\\n")'
                                % (tag, node("p1"), BOOTCTRL_OFFSET, enc), wait=4, until=((tag + "=").encode(),))
            out, m = raw._finish(out, re.escape(tag) + r"=([A-Za-z0-9+/=]{8,32})")
            if not m:
                continue
            try:
                data = base64.b64decode(m.group(1), validate=True)
            except Exception:
                continue
            if len(data) == 10:
                return data
    return None


def partition_digest(raw: Raw, part: str, nbytes: int | None = None) -> str | None:
    """Whole-partition digest (or of the first nbytes); None when it cannot be read."""
    if not make_node(raw, part):
        return None
    if nbytes is None:
        return raw.hash_of(node(part))
    return raw.hash_reader("head -c %d %s" % (nbytes, node(part)))


def capture_matches_box(raw: Raw, backup, parts, report: dict) -> bool:
    """Every partition the box is about to lose is the capture's bytes, hashed here and there.

    A rootfs partition is compared as a whole: a capture holds the whole 128 MiB,
    and a bare squashfs extent is zero-padded to it. Nothing is written here.
    """
    good = True
    for part in parts:
        image = Path(backup) / (part + ".img")
        try:
            local = (padded_digest(image, PART_BYTES[part], raw.hasher) if part in ("p26", "p39")
                     else file_digest(image, raw.hasher))
        except (OSError, ValueError):
            local = None
        got = partition_digest(raw, part)
        report["backup_check_" + part] = [got, local]
        if got is None or got != local:
            print("forced backup: %s on the box is %s, the capture says %s" % (part, got, local), flush=True)
            good = False
    return good


def b64_block_problem(text: str) -> str:
    """One line on why a pull block did not decode: the encoder's own words when it spoke.

    Measured on the stock RP0103 raw shell, 2026-12-03: `openssl base64 FILE`
    printed only `base64: Use -help for summary.` - OpenSSL 3 takes the input
    from stdin or -in, and the stock busybox has no base64 applet.
    """
    seen, chunk, foreign = b64_block_lines(text)
    if not seen:
        return "no B64START was ever printed"
    if foreign:
        return "something other than base64 came between the markers: %r" % foreign[:120]
    if not chunk:
        return "nothing came between the markers"
    return "the block did not decode cleanly (%d characters)" % sum(len(s) for s in chunk)


def pull_small(raw: Raw, remote: str, max_bytes: int = 4 << 20, notes: dict | None = None) -> bytes | None:
    """A small file off the box over the console, verified against the box's own digest.

    The echo is switched off in a command of its own first, so the command that
    prints the block is not echoed: nothing but the program can then put the
    START or END word on a line of their own. The file is piped into the
    encoder: stdin is the one input every base64 here takes. A failed pull
    leaves its reason in `notes["pull"]`.
    """
    want = raw.hash_of(remote)
    if want is None:
        if notes is not None:
            notes["pull"] = "the box did not hash %s" % remote
        return None
    con = raw.con
    size_text = raw.val("wc -c < %s" % remote)
    size = int(size_text) if size_text and size_text.isdigit() else max_bytes
    if size > max_bytes:
        if notes is not None:
            notes["pull"] = "%s is %d bytes, more than the %d this pull allows" % (remote, size, max_bytes)
        return None
    # base64 at a conservative 40 KiB/s, plus the box's own encoding time
    wait = max(120.0, size * 4 / 3 / 40000 + 40)
    problem = "no attempt was made"
    con.paced("stty -echo", wait=2)
    try:
        for enc in ("openssl base64", "base64"):
            for _ in range(3):
                raw.n += 1
                tag = "R%d" % raw.n
                out = con.paced('echo B64START; cat %s | %s; echo B64END; echo "%s"=$?'
                                % (remote, enc, tag), wait=wait, until=((tag + "=").encode(),))
                data = decode_b64_block(out)
                if data is not None and len(data) <= max_bytes and digest_of(data, raw.hasher) == want:
                    return data
                problem = b64_block_problem(out)
                if data is not None:
                    problem = "the block decoded to %d bytes that do not hash as the box's %s" % (len(data), want[:12])
    finally:
        con.paced("stty echo", wait=2)
    if notes is not None:
        notes["pull"] = problem
    return None


def stock_buildnum(raw: Raw) -> str | None:
    """BUILDNUM out of /etc/release when the running rootfs is the vendor image.

    The stock file reads `BUILDNUM: 92249` on its own line (RP0103; 476 is
    RP0102) - read from the archived stock rootfs on 2026-12-03.
    """
    out, code = raw.sh("grep -q '^BUILDNUM' /etc/release")
    if code != 0:
        return None
    v = raw.val("sed -n 's/^BUILDNUM:[[:space:]]*//p' /etc/release | tr -d '[:space:]'")
    return v or None


def warm_rootfs(raw: Raw, wait: float = 600.0) -> int | None:
    """Read every file of the running rootfs so it stays in the page cache.

    A rootfs is written while it is mounted: once its blocks carry the new
    image, any page the kernel has not cached yet would be decompressed from
    garbage. `find / -xdev` walks the root filesystem and nothing mounted on
    it (/proc, /sys, /dev, /data). The count of files read is returned; None
    when nothing was read.
    """
    text = raw.val("find / -xdev -type f -exec %s {} + | grep -c '^[0-9a-f]*  /'"
                   % (raw.hasher or "md5sum"), wait=wait)
    if text is None or not text.isdigit() or int(text) == 0:
        return None
    return int(text)


# ---------------------------------------------------------------- network + depot
def network_up(raw: Raw, pc_ip: str, ifaces=("eth0", "eth1"), wait: float = 15.0) -> tuple[str, str] | None:
    """Give the box an address on the PC's subnet; return (interface, address) when one reaches pc_ip."""
    dev_ip = device_ip_for(pc_ip)
    mask = netmask_for(pc_ip)
    raw.sh("ifconfig lo 127.0.0.1 up")
    for ifc in ifaces:
        raw.sh("ifconfig %s up" % ifc)
    deadline = time.time() + max(1.0, float(wait))
    while time.time() < deadline:
        for ifc in ifaces:
            v = raw.val("cat /sys/class/net/%s/carrier 2>/dev/null || echo 0" % ifc, wait=4.0)
            if v != "1":
                continue
            out, code = raw.sh("ifconfig %s %s netmask %s up" % (ifc, dev_ip, mask))
            if code != 0:
                continue
            _, ping_rc = raw.sh("ping -c 1 -W 1 %s >/dev/null 2>&1" % pc_ip, wait=4.0)
            if ping_rc == 0:
                return ifc, dev_ip
            raw.sh("ifconfig %s 0.0.0.0" % ifc)
        time.sleep(1.0)
    return None


def depot_fetch(raw: Raw, url: str, dest: str, want: str, wait: float = 900.0) -> bool:
    """Pull one file from the PC depot with the vendor curl (wget as fallback) and prove it."""
    curl = ("LD_LIBRARY_PATH=/fhrom/lib:/fhrom/usr/lib /fhrom/bin/curl -s --connect-timeout 8 "
            "--max-time %d -o %s %s" % (int(wait), dest, url))
    for cmd in (curl, "wget -O %s %s" % (dest, url), "wget -q -O %s %s" % (dest, url)):
        raw.sh(cmd, wait=wait)
        if raw.hash_of(dest, wait=300) == want:
            return True
        raw.sh("rm -f %s" % dest)
    return False


def blast_upload(con, local: Path, remote: str, hasher: str, chunk: int = 512 * 1024,
                 log=print) -> bool:
    """Serial upload for a box with no network: base64 blasts, each chunk proved on the box.

    The mechanism is serial_put.py's (one foreground `cat` ended by ^D, the
    staged size counted in bytes, a digest per chunk); the paths and the
    decoders are the raw shell's (/mnt/data staging, openssl base64 -d, the
    hasher the image has). ~33 KiB/s was measured on a quiet V5 console. A
    piece is appended only after its digest matched, so a bad chunk never
    reaches the target.
    """
    data = local.read_bytes()
    tag = "%04x" % (os.getpid() & 0xFFFF)
    marker = ("M" + tag).encode()
    say = 'echo "M"%s' % tag
    stage = "/mnt/data/.rs.bin"
    stage_b64 = "/mnt/data/.rs.b64"
    link = con.s
    width = HEXLEN[hasher]

    def pump(seconds: float) -> None:
        end = time.time() + seconds
        while time.time() + 0.001 < end:
            link.read(65536)

    def marked(text: str, timeout: float) -> str:
        con.buf.clear()
        link.write(text.encode() + b"\r")
        end = time.time() + timeout
        while time.time() < end:
            got = link.read(65536)
            if got:
                con._record(got)
                if marker in bytes(con.buf[-4096:]):
                    break
        out = bytes(con.buf)
        con.buf.clear()
        return out.decode("utf-8", "replace")

    con.paced("stty -echo", wait=2)
    # Every marker below is searched in raw output, so the bursts must not be
    # echoed back: prove the echo is off, or answer nothing rather than race it.
    if "echo ECHO_" in con.paced("echo ECHO_$((40+2))", wait=3):
        con.paced("stty echo", wait=2)
        log("serial upload: the console still echoes; the bursts would double the line's traffic")
        return False
    con.paced("rm -f %s %s %s" % (stage, stage_b64, remote), wait=2)
    t0 = time.time()
    done = 0
    while done < len(data):
        n = min(chunk, len(data) - done)
        piece = data[done:done + n]
        piece_want = digest_of(piece, hasher)
        payload = base64.b64encode(piece)
        blob = b"".join(payload[i:i + 1000] + b"\n" for i in range(0, len(payload), 1000))
        ok = False
        for attempt in range(1, 7):
            link.write(b"\x03")
            pump(0.2)
            marked("rm -f %s %s; %s" % (stage, stage_b64, say), 5.0)
            link.write(("cat > %s" % stage_b64).encode() + b"\r")
            pump(0.4)
            view = memoryview(blob)
            for i in range(0, len(blob), 4096):
                link.write(bytes(view[i:i + 4096]))
                if (i // 4096) % 16 == 15:
                    pump(0.002)
            link.write(b"\x04")
            answer = marked('echo "S=$(wc -c < %s)"; %s' % (stage_b64, say), 30.0)
            m = re.search(r"\bS=(\d+)", answer)
            if not m or int(m.group(1)) != len(blob):
                log("  serial %d/%d: staged %s of %s bytes, attempt %d"
                    % (done, len(data), m.group(1) if m else "?", len(blob), attempt))
                continue
            answer = marked('openssl base64 -d < %s > %s; echo "D=$(%s %s | cut -c1-%d)"; %s'
                            % (stage_b64, stage, hasher, stage, width, say), 180.0)
            d = re.search(r"\bD=([0-9a-f]+)", answer)
            if not d or d.group(1) != piece_want:
                log("  serial %d/%d: digest %s (want %s), attempt %d"
                    % (done, len(data), (d.group(1)[:12] if d else "?"), piece_want[:12], attempt))
                continue
            answer = marked('cat %s >> %s; echo "T=$(wc -c < %s)"; %s' % (stage, remote, remote, say), 180.0)
            t = re.search(r"\bT=(\d+)", answer)
            if not t or int(t.group(1)) != done + n:
                log("  serial: the target is %s bytes, expected %d" % (t.group(1) if t else "?", done + n))
                return False
            ok = True
            break
        if not ok:
            log("serial upload: the chunk at %d keeps failing" % done)
            return False
        done += n
        log("  serial %d/%d bytes  %.1f KiB/s" % (done, len(data), done / max(0.001, time.time() - t0) / 1024))
    con.paced("stty echo", wait=2)
    con.paced("rm -f %s %s" % (stage, stage_b64), wait=2)
    return True


# ---------------------------------------------------------------- repo ledgers
REPO = Path(__file__).resolve().parents[2]
WSL_DISTRO = "Ubuntu-24.04"


def lock_rows(repo: Path = REPO) -> dict:
    """firmware.lock by name: the digests every stock comparison is made against."""
    rows = {}
    with open(repo / "firmware.lock", encoding="utf-8") as fh:
        header = fh.readline().rstrip("\n").split("\t")
        for line in fh:
            if line.strip():
                cols = line.rstrip("\n").split("\t")
                rows[cols[0]] = dict(zip(header, cols, strict=False))
    return rows


def versions_rootfs_sha256s(repo: Path = REPO) -> set[str]:
    """The sha256 column of every deployable rootfs row in VERSIONS.tsv."""
    out = set()
    with open(repo / "VERSIONS.tsv", encoding="utf-8") as fh:
        lines = [ln for ln in fh.read().splitlines() if ln.strip() and not ln.startswith("#")]
    header = lines[0].split("\t")
    for line in lines[1:]:
        cols = line.split("\t")
        row = dict(zip(header, cols, strict=False))
        if row.get("kind") == "rootfs":
            out.add(row.get("sha256", ""))
    return out


def ledger_mentions(digest: str, repo: Path = REPO) -> bool:
    """True when VERSIONS.tsv or _local/flash-state.tsv records this digest in any column."""
    for name in ("VERSIONS.tsv", "_local/flash-state.tsv", "flash-state.tsv"):
        p = repo / name
        if p.is_file() and digest in p.read_text(encoding="utf-8"):
            return True
    return False


def _wsl_path(path: Path) -> str:
    text = str(path.resolve()).replace("\\", "/")
    m = re.match(r"([A-Za-z]):/(.*)", text)
    return "/mnt/%s/%s" % (m.group(1).lower(), m.group(2)) if m else text


def squashfs_tool(opts: list[str], image: Path, files: tuple[str, ...] = ()) -> bytes | None:
    """unsquashfs output: the native binary, or the WSL venue when the host is Windows.

    unsquashfs takes its options before the image and the file list after it
    (`-cat <image> etc/passwd`), the order p26_gate uses too.
    """
    def run(prefix: list[str], img: str) -> bytes | None:
        try:
            proc = subprocess.run(prefix + opts + [img] + list(files), capture_output=True, timeout=300)
        except (FileNotFoundError, subprocess.TimeoutExpired):
            return None
        return proc.stdout if proc.returncode == 0 else None

    out = run(["unsquashfs", "-no-progress"], str(image))
    if out is not None:
        return out
    return run(["wsl", "-d", WSL_DISTRO, "--", "unsquashfs", "-no-progress"], _wsl_path(image))


def squashfs_names(image: Path) -> list[str] | None:
    """Every path in a squashfs image, the way p26_gate's unsquashfs_list reads them."""
    out = squashfs_tool(["-ll"], image)
    if out is None:
        return None
    names = []
    for line in out.decode("utf-8", "replace").splitlines():
        match = re.search(r"squashfs-root/(\S+)", line)
        if match:
            names.append(match.group(1).rstrip("/"))
    return names


def four_fold_gate(image: Path) -> dict | None:
    """The host twin of the on-box gate on a rootfs image; None when unsquashfs is nowhere."""
    names = squashfs_names(image)
    if names is None:
        return None
    import p26_gate
    files = {key: (squashfs_tool(["-cat"], image, (p26_gate.GATE[key],)) if p26_gate.GATE[key] in names else None)
             for key in ("rcs", "passwd", "shadow")}
    rcd = [Path(n).name for n in names if n.startswith("etc/rc.d/")]
    return p26_gate.evaluate(files, rcd, names)


# ---------------------------------------------------------------- the session's end
# What a boot prints: the kernel's own acceptance of a reboot request, LK's first
# lines, the kernel banner, then V5's marker.
BOOT_MARKERS = (b"Restarting system", b"[PROFILE]", b"[LK]", b"dump_cmdline", b"MBOOT_PARAMS",
                b"V5_ROOTFS_READY", b"inux version")
HELD_TEXT = ("*** the box is left in the raw shell on COM6, as asked (--hold): it runs no "
             "service and boots nothing until it is rebooted ***")
STRANDED_TEXT = ("*** THE BOX IS STILL IN THE RAW SHELL: no service runs and SSH will never "
                 "answer. Power-cycle it manually at the plug ***")


def shell_answers(con) -> bool:
    """True while the raw shell still runs commands - and only that shell.

    V5's own console answers an Enter with a passwordless shell too, and
    `reboot -f` typed there would reset a running system. So the probe asks
    for the one thing that is true only under init=/bin/sh; the echo of the
    command shows the arithmetic, the answer the product.
    """
    try:
        out = con.paced("echo RAW$((40+2))_$(tr ' ' '\\n' < /proc/cmdline | grep -c '^init=/bin/sh$')",
                        wait=4)
    except Exception:
        return False
    return "RAW42_1" in out


def read_until_boot(con, seconds: float, seen: str = "") -> str | None:
    """What the console printed up to the first sign of a boot, or None.

    Every chunk is searched whole - a boot prints more between two reads than
    any tail window would hold - and so is `seen`, what the restarting command
    itself read: a warm reboot of this box reaches V5 inside the command's own
    wait, and a search that started after it saw nothing and sent a SysRq into
    the running system (2026-12-03, twice).
    """
    end = time.time() + seconds
    text = seen
    read_any = False
    while True:
        if any(marker in text.encode("utf-8", "replace") for marker in BOOT_MARKERS):
            return text
        if read_any and time.time() >= end:
            return None
        try:
            text += con.drain(3)
        except Exception:
            return None
        read_any = True


def wait_boot_marker(con, seconds: float) -> bool:
    """True when a boot starts on the console within the time given (one read at least)."""
    return read_until_boot(con, seconds) is not None


def reboot_session(con, report: dict, caught_lk: bool, hold: bool = False,
                   waits: tuple = (8.0, 90.0)) -> str:
    """End a raw-shell session so that no silent PID-1 shell is ever left behind.

    Closing the port is not an ending. On the vendor kernel the shell then read
    EOF and the kernel panicked (vendor-slot-operations.md, 2026-11-12); on the
    V5 kernel it stayed alive and silent for six hours, with no crash record,
    until a power cycle (2026-12-03). So the box is put on its way by the
    softest means that works, and the boot is waited for: `reboot -f`, then the
    serial SysRq, or else report `stranded` for manual power-cycling.

    Returns what happened, also left in report["session_end"]: "held",
    "lk-not-caught", "rebooting" (it was already on its way), "reboot -f",
    "sysrq", or "stranded" (a hand at the plug is needed).
    """
    def done(state: str) -> str:
        report["session_end"] = state
        print("session end: %s" % state, flush=True)
        return state

    if hold:
        print(HELD_TEXT, flush=True)
        return done("held")
    if not caught_lk:
        # LK was never caught: the box boots on its own, or is wherever it was
        return done("lk-not-caught")
    if read_until_boot(con, waits[0]) is not None:
        return done("rebooting")
    if not shell_answers(con):
        if read_until_boot(con, waits[1]) is not None:
            return done("rebooting")
    else:
        attempts = [("reboot -f", lambda: con.paced("sync; reboot -f", wait=15))]
        if hasattr(con, "reset"):
            attempts.append(("sysrq", lambda: con.reset()))
        for name, attempt in attempts:
            try:
                seen = attempt() or ""
            except Exception as exc:
                print("%s could not be sent: %r" % (name, exc), flush=True)
                continue
            booting = read_until_boot(con, waits[1], seen)
            if booting is None:
                continue
            if "Restarting system" in booting:
                return done(name)  # the kernel said so itself
            if not shell_answers(con):
                return done(name)
    print(STRANDED_TEXT, flush=True)
    return done("stranded")


# ---------------------------------------------------------------- the write
def push_plan(con, plan_text: str, log_dir: Path, timeout: float = 900.0) -> str:
    """Upload the lk_flash plan, run it in the foreground, and return what it printed.

    Raises SystemExit on a gate failure or a timeout, exactly as lk_flash.py
    does; the caller decides whether the console is gone (reboot) afterwards.
    """
    log_dir.mkdir(parents=True, exist_ok=True)
    plan_path = log_dir / ("lk-plan-%s.sh" % time.strftime("%Y%m%d-%H%M%S"))
    plan_path.write_text(plan_text, encoding="utf-8", newline="\n")
    print("plan -> %s" % plan_path, flush=True)
    if not lk_write.send_file(con, plan_path, PLAN_REL, 1.0):
        raise SystemExit("plan upload failed verification -- nothing executed")
    out = con.paced("sh %s" % PLAN, wait=300, until=(b"ALL OK", b"GATE:"))
    print(out[-600:], flush=True)
    if "GATE:" in out:
        raise SystemExit("plan failed: " + out[-600:])
    if "ALL OK" not in out:
        tail = con.paced("tail -n 6 %s" % PLOG, wait=10)
        if "GATE:" in tail:
            raise SystemExit("plan failed: " + tail)
        if "ALL OK" not in tail:
            end = time.time() + timeout
            while time.time() < end:
                tail = con.paced("tail -n 4 %s" % PLOG, wait=8)
                if "ALL OK" in tail:
                    break
                if "GATE:" in tail:
                    raise SystemExit("plan failed: " + tail)
                time.sleep(5)
            else:
                raise SystemExit("plan timed out after %.0fs, last log:\n%s" % (timeout, tail))
    print("*** every gate passed on device ***", flush=True)
    return out
