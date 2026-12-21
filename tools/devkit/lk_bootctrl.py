#!/usr/bin/env python3
"""Reusable LK bootctrl tool for LG6151M.

Safety model:
- Default is dry-run. A write requires --yes.
- Only p1 offset 2060..2069 is written; raw /dev/mmcblk0 is rejected.
- p39 is never touched.
- The raw shell must be reached through the documented LK chain, or --resume
  must find a live raw shell.
- A readback mismatch stops before reboot.
- A slot-A write is REFUSED unless p25 and p26 hash-match the expectations
  read from --flash-state: each partition's newest row, which must carry an
  md5 over N bytes (vendor-slot boots may revert them; see
  docs/investigations/ab-slot-vendor-overwrite.md). There is no override
  flag: a blind return is not a decision this tool will make. If the
  images fail verification, restore them first per
  docs/runbooks/vendor-slot-operations.md section 4.
- Raw-shell commands stay short: lines beyond ~500 characters lose tail
  bytes to serial input overrun on the vendor console (measured 2026-11-12).
- The tool does not log in to Linux and holds no credentials.
"""
from __future__ import annotations

import argparse
import hashlib
import re
import time
from dataclasses import dataclass
from pathlib import Path
from typing import NamedTuple

import lk_console

P1_OFFSET = 2060
P1_SIZE = 10
BOOTCTRL = {
    "a": bytes.fromhex("0f000100000e00010000"),
    "b": bytes.fromhex("00000100000e00010000"),
}
EXPECTED_TEXT = {
    "a": "0f 00 01 00 00 0e 00 01 00 00",
    "b": "00 00 01 00 00 0e 00 01 00 00",
}
HEXDUMP_RE = re.compile(r"^\s*[0-9a-fA-F]+\s+((?:[0-9a-fA-F]{2}\s+){1,16})", re.M)
# busybox dd prints "N bytes (...) copied, " without a newline, so hexdump's
# first row lands mid-line and the line-anchored pattern above misses it
# (measured 2026-11-16: the md5 fallback then refused a perfectly readable
# bootctrl whose TRY_B counter LK had bumped past the digest whitelist). The
# relaxed form still cannot match an md5 line - 32 hex chars carry no
# whitespace after the eighth - nor hexdump's trailing offset row, which has
# no byte pairs behind it.
HEXDUMP_RE_MIDLINE = re.compile(r"[0-9a-fA-F]{8}\s+((?:[0-9a-fA-F]{2}\s+){1,16})")


def bootctrl_bytes(slot: str) -> bytes:
    if slot not in BOOTCTRL:
        raise ValueError("slot must be a or b")
    return BOOTCTRL[slot]


def octal_escape(data: bytes) -> str:
    return "".join("\\%03o" % b for b in data)


def parse_hexdump(text: str) -> bytes:
    for pattern in (HEXDUMP_RE, HEXDUMP_RE_MIDLINE):
        for match in pattern.finditer(text):
            raw = match.group(1).split()
            try:
                data = bytes(int(x, 16) for x in raw)
            except ValueError:
                continue
            if len(data) >= P1_SIZE:
                return data[:P1_SIZE]
    raise ValueError("no 10-byte hexdump in output")


def assert_safe_command(cmd: str) -> None:
    if "of=/dev/mmcblk0" in cmd and "of=/dev/mmcblk0p1" not in cmd:
        raise ValueError("refusing raw /dev/mmcblk0 write")
    if "of=/dev/mmcblk0p39" in cmd:
        raise ValueError("refusing p39 write")


def write_command(p1: str, data: bytes) -> str:
    cmd = "printf '%s' | dd of=%s bs=1 seek=%d count=%d conv=notrunc" % (
        octal_escape(data), p1, P1_OFFSET, P1_SIZE
    )
    assert_safe_command(cmd)
    return cmd


def read_command(p1: str) -> str:
    return "dd if=%s bs=1 skip=%d count=%d | hexdump -C" % (p1, P1_OFFSET, P1_SIZE)


def md5_read_command(node: str) -> str:
    """Readback that needs no hexdump: md5 over exactly the ten bootctrl bytes.

    The vendor raw shell has no od, and the busybox build is not guaranteed to
    carry hexdump (docs/runbooks/lk-raw-shell.md section 10), so the primary
    readback is not always available. md5sum is present on every shell measured
    here, and ten bytes against two known patterns is unambiguous.
    """
    cmd = "dd if=%s bs=1 skip=%d count=%d | md5sum | cut -c1-32" % (node, P1_OFFSET, P1_SIZE)
    assert_safe_command(cmd)
    return cmd


def bootctrl_from_md5(digest: str) -> bytes:
    """Map a ten-byte md5 back to a known pattern; an unknown one is not a guess.

    Returning the expected bytes for an unrecognised digest would turn a failed
    readback into a success, which is the one outcome this tool must never
    produce. The two patterns differ, so the mapping is unique.
    """
    want = digest.strip().lower()
    for data in BOOTCTRL.values():
        if hashlib.md5(data, usedforsecurity=False).hexdigest() == want:
            return data
    raise ValueError("unknown bootctrl digest %s -- refusing to guess" % want)


def block_node_command(node: str, tag: str) -> str:
    """Prove a path is a block device before (and after) writing through it.

    A plain dd creates a regular file when the node is missing, and a write into
    that file verifies perfectly while the eMMC never changes (measured
    2026-11-14: /mnt/mmcblk0p1 became a 2070-byte regular file, the bootctrl
    bytes stayed at the vendor fallback state, and only this check catches it).
    """
    return "[ -b %s ] && echo BLK_%s" % (node, tag)


def verify_bootctrl(data: bytes, slot: str) -> bool:
    return data == bootctrl_bytes(slot)


@dataclass
class ImageExpect:
    partition: str  # "p25" / "p26"
    md5: str        # md5 over exactly `bytes` bytes from offset 0
    bytes: int
    image: str      # provenance note (not verified on device)

MIB = 1048576
MD5_RE = re.compile(r"\b([0-9a-f]{32})\b")
MD5_FULL = re.compile(r"[0-9a-f]{32}")


class Unused(NamedTuple):
    """A p25/p26 ledger row this tool cannot verify on the device."""
    line: int
    partition: str
    digest: str     # the ledger's second column as written
    newest: bool    # True when no later row of that partition follows


def parse_flash_state(path: str, report: list | None = None) -> dict:
    """Read flash-state.tsv rows into {partition: ImageExpect}.

    Format: tab-separated `partition  md5  bytes  image  note`, `#` comments.
    Only p25/p26 rows are used by this tool; the file is the shared image
    provenance record (see docs/adr/0015-image-provenance.md).

    The ledger is chronological: what a partition holds is its newest row.
    Only an md5 over N bytes can be verified on the raw shell, and the rows
    of 2026-11-19..11-22 carry a sha256-16 prefix instead. The parser used
    to stop at the first of them, which is how it refused the repository's
    own ledger (2026-11-29). Such a row is history once an md5 row follows
    it. It is never skipped over: as the newest row of its partition it
    leaves that partition without an expectation, so a slot-A write is
    refused rather than verified against an older image. Every p25/p26 row
    that carries no md5 is put in `report` as an `Unused`, in file order.
    """
    newest, older = {}, []
    for number, line in enumerate(Path(path).read_text(encoding="utf-8").splitlines(), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        cols = [c.strip() for c in line.split("\t")]
        part = cols[0]
        if part not in ("p25", "p26"):
            continue
        if part in newest:
            older.append(newest[part])
        newest[part] = (number, cols)

    def usable(cols):
        """(md5, bytes) when the row can be verified on the device, else None."""
        if len(cols) < 3 or not MD5_FULL.fullmatch(cols[1]):
            return None
        try:
            n = int(cols[2])
        except ValueError:
            return None
        return (cols[1], n) if n > 0 else None

    unused = [Unused(number, cols[0], cols[1] if len(cols) > 1 else "", False)
              for number, cols in older if usable(cols) is None]
    expects = {}
    for part, (number, cols) in newest.items():
        found = usable(cols)
        if found is None:
            unused.append(Unused(number, part, cols[1] if len(cols) > 1 else "", True))
            continue
        expects[part] = ImageExpect(part, found[0], found[1], cols[3] if len(cols) > 3 else "")
    if report is not None:
        report.extend(sorted(unused))
    return expects


def unused_rows_text(path: str, unused: list) -> list:
    """What main prints about ledger rows it could not use, the newest first."""
    lines = []
    for row in unused:
        if row.newest:
            lines.append("flash-state %s line %d, %s: %r is not an md5 over a byte count, and it is the"
                         " newest %s row - no expectation for %s"
                         % (path, row.line, row.partition, row.digest, row.partition, row.partition))
    history = [row for row in unused if not row.newest]
    if history:
        parts = "/".join(sorted({row.partition for row in history}))
        lines.append("flash-state %s: %d older %s rows carry no md5 and are not used (lines %s)"
                     % (path, len(history), parts, ", ".join(str(row.line) for row in history)))
    return lines


def missing_for_slot(slot: str, expects: dict) -> list:
    """A slot-A write needs both image expectations; slot B verifies only."""
    if slot != "a":
        return []
    return [p for p in ("p25", "p26") if p not in expects]


def hash_command(node: str, length: int) -> str:
    """Short raw-shell command md5-ing exactly `length` bytes from `node`.

    One dd when the length is MiB-exact, a two-dd group for the remainder.
    49 x 262144 is 12845056, not 12849152 - state windows in bytes, and keep
    the line short (vendor-console overrun eats long tails).
    """
    if length % MIB == 0:
        return "dd if=%s bs=%d count=%d | md5sum | cut -c1-32" % (node, MIB, length // MIB)
    whole, rem = divmod(length, MIB)
    return ("(dd if=%s bs=%d count=%d; dd if=%s bs=1 skip=%d count=%d) | md5sum | cut -c1-32"
            % (node, MIB, whole, node, whole * MIB, rem))


def node_command(partition: str, node: str) -> str:
    """Create /mnt/<partition> from /proc/partitions (vendor-proven pattern)."""
    return ("set -- $(awk -v n=%s '$4==n{print $1,$2}' /proc/partitions); "
            "mknod %s b $1 $2" % (partition, node))


@dataclass
class Plan:
    slot: str
    resume: bool
    reboot: bool
    p1: str = "/dev/mmcblk0p1"


class Link(lk_console.Console):
    """The LK transport: one serial stack, not a second copy of it.

    This used to re-implement the port, the drain, the Ctrl-C trap and the raw
    shell entry. The copy had drifted: it lacked lk_console's SHELL_PROBE poke
    loop (2026-11-11: a PID-1 shell that answers but prints nothing until
    poked) and verified "kcmdline append" in one shot instead of per token.
    Audit W7b found exactly that - a fix landed in one copy and not the other -
    so the class is now a thin subclass: lk_console owns trap, drain, raw and
    enter_raw_shell; this file keeps the two verbs LK's command grammar needs.
    """

    def send(self, text: str, pace: float = 0.006):
        """Character-paced write terminated by CR (LK's console reads CR)."""
        for ch in text:
            self.s.write(ch.encode())
            self.s.flush()
            time.sleep(pace)
        self.s.write(b"\r")
        self.s.flush()

    def command(self, cmd: str, wait: float = 2.0) -> str:
        assert_safe_command(cmd)
        # Drop whatever the previous verb left behind: the raw shell is noisy,
        # and a stale marker is how a substring gate passes on the wrong line.
        self.s.reset_input_buffer()
        self.buf.clear()
        self.send(cmd, 0.006)
        return self.drain(wait)


def read_bootctrl(link: Link, p1: str) -> bytes:
    # Drop stale console output before the read; the raw shell is noisy.
    link.s.reset_input_buffer()
    link.buf.clear()
    out = link.command(read_command(p1), 10)
    try:
        return parse_hexdump(out)
    except ValueError:
        pass
    # No hexdump on this shell: same ten bytes, hashed instead of dumped.
    link.s.reset_input_buffer()
    link.buf.clear()
    out = link.command(md5_read_command(p1), 8)
    match = MD5_RE.search(out)
    if not match:
        raise ValueError("no 10-byte readback (hexdump or md5) in output")
    return bootctrl_from_md5(match.group(1))


def require_block_node(link: Link, node: str, tag: str) -> None:
    """Abort unless the path really is a block device; never write into a file."""
    link.s.reset_input_buffer()
    link.buf.clear()
    out = link.command(block_node_command(node, tag), 2)
    if ("BLK_%s" % tag) not in out.replace("\r", ""):
        raise SystemExit("%s is not a block device -- refusing to write (mknod failed?)" % node)


def plan_text(plan: Plan, expects: dict) -> str:
    data = bootctrl_bytes(plan.slot)
    lines = [
        "LK bootctrl plan",
        "  slot: %s" % plan.slot,
        "  bytes: %s" % data.hex(" "),
        "  write: p1 offset %d..%d" % (P1_OFFSET, P1_OFFSET + P1_SIZE - 1),
        "  resume: %s" % plan.resume,
        "  reboot: %s" % plan.reboot,
        "  image expectations:",
    ]
    for part in ("p25", "p26"):
        e = expects.get(part)
        lines.append("    %s: %s" % (part, ("%s over %d bytes (%s)" % (e.md5, e.bytes, e.image)) if e else "NONE"))
    if plan.slot == "a":
        lines.append("    (a slot-A write is refused unless both p25 and p26 are given)")
    lines.append("  dry-run: yes (add --yes to execute)")
    return "\n".join(lines)


def selftest() -> int:
    assert bootctrl_bytes("a") == bytes.fromhex("0f000100000e00010000")
    assert bootctrl_bytes("b") == bytes.fromhex("00000100000e00010000")
    assert octal_escape(b"\x0f\x00") == "\\017\\000"
    assert parse_hexdump("00000000  0f 00 01 00 00 0e 00 01  00 00  |..........|") == bootctrl_bytes("a")
    assert verify_bootctrl(bootctrl_bytes("a"), "a")
    cmd = write_command("/dev/mmcblk0p1", bootctrl_bytes("a"))
    assert "seek=2060" in cmd and "count=10" in cmd and "p1" in cmd
    try:
        assert_safe_command("dd of=/dev/mmcblk0 bs=1 seek=2061 count=1")
        raise AssertionError("raw device write accepted")
    except ValueError:
        pass
    assert missing_for_slot("a", {}) == ["p25", "p26"]
    assert missing_for_slot("a", {"p25": None}) == ["p26"]
    assert missing_for_slot("b", {}) == []
    assert "count=32" in hash_command("/mnt/x", 32 * MIB)
    two = hash_command("/mnt/x", 13021184)
    assert "skip=12582912" in two and "count=438272" in two and len(two) < 130
    assert len(hash_command("/mnt/x", 33554432)) < 60
    print("lk_bootctrl selftest: OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--slot", choices=["a", "b"], help="target slot")
    ap.add_argument("--verify", action="store_true", help="read and verify only")
    ap.add_argument("--resume", action="store_true", help="raw shell is already alive; skip the LK trap")
    ap.add_argument("--no-reboot", action="store_true", help="leave the raw shell instead of rebooting")
    ap.add_argument("--yes", action="store_true", help="execute the write/reboot (otherwise dry-run)")
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--log-dir", default="_local/evidence/lk")
    ap.add_argument("--flash-state", default="_local/flash-state.tsv",
                    help="image provenance TSV (partition/md5/bytes/image); "
                         "a slot-A write is refused unless the newest p25 and p26 "
                         "rows carry an md5 over N bytes")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()

    if args.selftest:
        return selftest()
    if not args.slot and not args.verify:
        ap.error("choose --slot a|b or --verify")

    expects = {}
    unused = []
    if Path(args.flash_state).exists():
        expects = parse_flash_state(args.flash_state, unused)
    elif args.slot == "a" and args.yes:
        print("flash state file %s not found" % args.flash_state)
    for line in unused_rows_text(args.flash_state, unused):
        print(line)

    log_dir = Path(args.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    plan = Plan(slot=args.slot or "a", resume=args.resume, reboot=not args.no_reboot)
    if not args.verify and not args.yes:
        print(plan_text(plan, expects))
        return 0
    if args.verify and not args.yes:
        print("verify plan: read p1 offset 2060..2069 from a live raw shell")
        print("add --yes to execute")
        return 0

    missing = missing_for_slot(plan.slot, expects)
    if missing and not args.verify:
        print("REFUSED: slot-A write without verified %s images" % " and ".join(missing))
        print("The vendor slot may have reverted them (ab-slot-vendor-overwrite).")
        print("Add p25/p26 rows to %s (see docs/adr/0015-image-provenance.md);"
              % args.flash_state)
        print("restore images first if they fail verification"
              " (vendor-slot-operations.md section 4).")
        return 5

    link = Link(args.port, log_dir / f"lk_bootctrl-{stamp}.raw")
    try:
        if not plan.resume:
            print("arm Ctrl-C trap; power-cycle the device now")
            if not link.trap():
                print("TRAP FAILED")
                return 2
        if plan.resume:
            ready = _probe(link)
        else:
            ready = link.enter_raw_shell(boot_wait=240.0)
        if not ready:
            print("RAW SHELL NOT READY")
            return 3
        print("raw shell ready")
        r = link.command("mount -t proc proc /proc", 3)
        print(r[-200:])
        link.command("echo 0 > /proc/sysrq-trigger", 2)
        link.command("mount -t devtmpfs devtmpfs /dev", 2)

        mounted = []

        def resolve_node(name):
            r = link.command("ls /dev/%s" % name, 2)
            if name in r and "No such" not in r:
                return "/dev/%s" % name
            # Mount the tmpfs at most once per session: a mount per node buries
            # the nodes of the earlier calls under a fresh empty /mnt, and the
            # write then lands in a regular file and still verifies (2026-11-14).
            if not mounted:
                link.command("mkdir -p /mnt", 1)
                link.command("mount -t tmpfs tmpfs /mnt", 2)
                mounted.append(True)
            node = "/mnt/%s" % name
            link.command("rm -f %s" % node, 1)
            link.command(node_command(name, node), 3)
            require_block_node(link, node, name)
            return node

        p1 = resolve_node("mmcblk0p1")
        print("p1 node: %s" % p1)
        before = read_bootctrl(link, p1)
        print("before: %s" % before.hex(" "))
        if args.verify:
            ok = verify_bootctrl(before, plan.slot)
            print("verify: %s" % ("OK" if ok else "FAIL"))
            return 0 if ok else 4
        bad = []
        for part in ("p25", "p26"):
            e = expects.get(part)
            if not e:
                continue
            node = resolve_node("mmcblk0" + part)
            out = link.command(hash_command(node, e.bytes), 15)
            m = MD5_RE.search(out)
            got = m.group(1) if m else None
            status = "OK" if got == e.md5 else "MISMATCH(%s)" % got
            print("image %s: %s expected %s over %d bytes" % (part, status, e.md5, e.bytes))
            if got != e.md5:
                bad.append(part)
        if bad:
            print("IMAGE VERIFICATION FAILED for %s -- not writing bootctrl" % ",".join(bad))
            print("restore first per docs/runbooks/vendor-slot-operations.md section 4")
            return 6
        # Prove the target is still the device node before and after the write:
        # a buried node lets dd create a file whose readback always matches.
        require_block_node(link, p1, "mmcblk0p1")
        link.command(write_command(p1, bootctrl_bytes(plan.slot)), 2)
        link.command("sync", 2)
        require_block_node(link, p1, "mmcblk0p1")
        after = read_bootctrl(link, p1)
        print("after:  %s" % after.hex(" "))
        if not verify_bootctrl(after, plan.slot):
            print("READBACK MISMATCH -- not rebooting")
            return 4
        if plan.reboot:
            print("rebooting")
            link.command("echo b > /proc/sysrq-trigger", 2)
        return 0
    finally:
        link.close()


def _probe(link: Link) -> bool:
    link.s.reset_input_buffer()
    link.buf.clear()
    link.s.write(b"\r")
    link.s.flush()
    r = link.drain(2.5)
    return "~ #" in r or "/ #" in r or "BusyBox" in r


if __name__ == "__main__":
    raise SystemExit(main())
