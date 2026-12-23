"""soak_poll.py - sample a booted V5 box on a fixed cadence, and say what changed.

Row 31 (24 h reliability) needs one instrument and no daemon: a client-side
poll that records what the box already publishes, every N minutes, into a file
that survives the session. This is that poll. One sample is one SSH round trip
that reads only published state - `/run/v5/health.json`, the netlink writer's
`status`, the default routes, a WAN ping, the guest bridge's members, available
memory - so a sample changes nothing on the device and holds no lock.

Why a tool and not a shell loop: the campaign's value is in the *comparison*
between samples, and that comparison has rules (a reboot shows up as a new
boot id, a health row that fell over, a writer that stopped converging, a path
that lost its onlink flag, a guest bridge that lost its station port). Writing
those rules once, with a fixture-driven test, is what makes two samples
comparable and a 24 h file readable at the end.

The sample block travels on stdin (`sh -s`), not in an argv: a multi-line block
passed as one ssh argument is re-split by the far side, and the box's shell is
dash with busybox tools.

usage:
  python3 tools/devkit/soak_poll.py --out _local/evidence/2026-11-17-soak24 \
      --hours 24 --interval 300
  python3 tools/devkit/soak_poll.py --v6 --out _local/evidence/soak24-v6 \
      --hours 24 --interval 300
  python3 tools/devkit/soak_poll.py --out /tmp/s --once --fixture sample.txt
"""
from __future__ import annotations

import argparse
import datetime as _dt
import re
import subprocess
import sys
import time
from pathlib import Path

try:
    import sshopts
except ImportError:  # imported as tools.devkit.soak_poll (host tests)
    from . import sshopts

DEFAULT_HOST = sshopts.HOST
DEFAULT_KEY = str(sshopts.KEY)

# The block runs on the box with "sh -s". Every line is a key=value pair; the
# parser below refuses a line that is not one, so a mangled read cannot be
# mistaken for a zero.
BLOCK = """\
echo "up_s=$(cut -d' ' -f1 /proc/uptime)"
echo "boot=$(cut -c1-8 /proc/sys/kernel/random/boot_id)"
H=$(cat /run/v5/health.json 2>/dev/null)
echo "health=$(echo "$H" | tr ',' '\\n' | sed -n 's/.*"overall":"\\([a-z]*\\)".*/\\1/p' | head -1)"
echo "down=$(echo "$H" | tr ',' '\\n' | sed -n 's/.*"down":\\([0-9]*\\).*/\\1/p' | head -1)"
echo "degraded=$(echo "$H" | tr ',' '\\n' | sed -n 's/.*"degraded":\\([0-9]*\\).*/\\1/p' | head -1)"
echo "unknown=$(echo "$H" | tr ',' '\\n' | sed -n 's/.*"unknown":\\([0-9]*\\).*/\\1/p' | head -1)"
N=$(v5netd status 2>/dev/null)
echo "converged=$(echo "$N" | tr ',' '\\n' | sed -n 's/.*"converged":\\([a-z]*\\).*/\\1/p' | head -1)"
echo "residual=$(echo "$N" | tr ',' '\\n' | sed -n 's/.*"residual_ops":\\([0-9]*\\).*/\\1/p' | head -1)"
echo "probe=$(echo "$N" | tr ',' '\\n' | sed -n 's/.*"state":"\\([a-z]*\\)".*/\\1/p' | head -1)"
echo "psent=$(echo "$N" | tr ',' '\\n' | sed -n 's/.*"sent":\\([0-9]*\\).*/\\1/p' | head -1)"
echo "pans=$(echo "$N" | tr ',' '\\n' | sed -n 's/.*"answered":\\([0-9]*\\).*/\\1/p' | head -1)"
R=$(ip -4 route show default 2>/dev/null)
echo "bmetric=$(echo "$R" | grep wwan0 | sed -n 's/.* metric \\([0-9]*\\).*/\\1/p')"
echo "wmetric=$(echo "$R" | grep eth1 | sed -n 's/.* metric \\([0-9]*\\).*/\\1/p')"
echo "bonlink=$(echo "$R" | grep wwan0 | grep -c onlink)"
P=$(ping -c 4 -W 2 223.5.5.5 2>/dev/null)
echo "loss=$(echo "$P" | sed -n 's/.* \\([0-9]*\\)% packet loss.*/\\1/p')"
echo "rtt=$(echo "$P" | sed -n 's/.*= [0-9.]*\\/\\([0-9.]*\\)\\/.*/\\1/p')"
echo "guest=$(ls /sys/class/net/br-guest/brif 2>/dev/null | grep -c ap-guest)"
echo "memkb=$(sed -n 's/^MemAvailable: *\\([0-9]*\\) kB/\\1/p' /proc/meminfo)"
"""

BLOCK_V6 = """\
echo "up_s=$(cut -d' ' -f1 /proc/uptime)"
echo "boot=$(cut -c1-8 /proc/sys/kernel/random/boot_id)"
H=$(lg6151m-health 2>/dev/null | head -n1)
echo "health=$(echo "$H" | sed -n 's/.*overall=\\([a-z]*\\).*/\\1/p')"
echo "down=$(echo "$H" | sed -n 's/.*down=\\([0-9]*\\).*/\\1/p')"
echo "degraded=$(echo "$H" | sed -n 's/.*degraded=\\([0-9]*\\).*/\\1/p')"
W=$(lg6151m-wanprobe status 2>/dev/null)
echo "active_uplink=$(echo "$W" | sed -n 's/^active_uplink=//p' | head -n1)"
echo "primary_state=$(echo "$W" | sed -n 's/^primary_state=//p' | head -n1)"
echo "primary_up=$(echo "$W" | sed -n 's/^primary_up=//p' | head -n1)"
echo "backup_up=$(echo "$W" | sed -n 's/^backup_up=//p' | head -n1)"
echo "last_switch_ms=$(echo "$W" | sed -n 's/^last_switch_ms=//p' | head -n1)"
R=$(ip -4 route show default 2>/dev/null)
echo "wmetric=$(echo "$R" | grep eth1 | sed -n 's/.* metric \\([0-9]*\\).*/\\1/p' | head -n1)"
echo "bmetric=$(echo "$R" | grep wwan0 | sed -n 's/.* metric \\([0-9]*\\).*/\\1/p' | head -n1)"
echo "wwan_ip_cnt=$(ip -4 addr show wwan0 2>/dev/null | grep -c ' inet ' || true)"
echo "wwan_v6=$(ip -6 route show default 2>/dev/null | grep -c wwan0 || true)"
P=$(ping -c 4 -W 2 __PING_TARGET__ 2>/dev/null)
echo "loss=$(echo "$P" | sed -n 's/.* \\([0-9]*\\)% packet loss.*/\\1/p')"
echo "rtt=$(echo "$P" | sed -n 's/.*= [0-9.]*\\/\\([0-9.]*\\)\\/.*/\\1/p')"
echo "temp_max_mc=$(sed -n 's/^hw\\.temp_max=//p' /run/lg6151m/lg6151m-hwmon.state 2>/dev/null | head -n1)"
echo "memkb=$(sed -n 's/^MemAvailable: *\\([0-9]*\\) kB/\\1/p' /proc/meminfo)"
echo "dmesg_err=$(dmesg 2>/dev/null | grep -cE 'BUG:|Call Trace|Out of memory|Kernel panic' || true)"
"""

COLUMNS = (
    "ts", "up_s", "boot", "health", "down", "degraded", "unknown",
    "converged", "residual", "probe", "psent", "pans",
    "bmetric", "bonlink", "wmetric", "loss", "rtt", "guest", "memkb",
)

COLUMNS_V6 = (
    "ts", "up_s", "boot", "health", "down", "degraded",
    "active_uplink", "primary_state", "primary_up", "backup_up", "last_switch_ms",
    "wmetric", "bmetric", "wwan_ip_cnt", "wwan_v6", "loss", "rtt",
    "temp_max_mc", "memkb", "dmesg_err",
)

PING_TARGET_RE = re.compile(r"^[A-Za-z0-9._:-]+$")
DEFAULT_PING_TARGET = "223.5.5.5"

LINE_RE = re.compile(r"^([a-z0-9_]+)=(.*)$")


def render_block_v6(ping_target: str = DEFAULT_PING_TARGET) -> str:
    """Render the V6 probe shell block after strictly validating ping_target."""
    if not PING_TARGET_RE.match(ping_target):
        raise ValueError("invalid ping target: %r" % (ping_target,))
    return BLOCK_V6.replace("__PING_TARGET__", ping_target)


def parse_block(text: str) -> dict[str, str]:
    """key=value lines to a dict; a line that is not one is dropped, not guessed."""
    out: dict[str, str] = {}
    for raw in text.replace("\r", "").splitlines():
        m = LINE_RE.match(raw.strip())
        if m:
            out[m.group(1)] = m.group(2).strip()
    return out


def build_record(raw: dict[str, str], now: _dt.datetime | None = None,
                 columns: tuple[str, ...] = COLUMNS) -> dict[str, str]:
    """A full row: the sample plus the client-side timestamp, blanks kept blank."""
    ts = (now or _dt.datetime.now(_dt.UTC)).strftime("%Y-%m-%dT%H:%M:%SZ")
    row = {k: raw.get(k, "") for k in columns}
    row["ts"] = ts
    return row


def _int(row: dict[str, str], key: str) -> int | None:
    try:
        return int(row[key])
    except (KeyError, TypeError, ValueError):
        return None


def compare(prev: dict[str, str] | None, row: dict[str, str],
            loss_alert: int = 50, mem_floor_kb: int = 32768) -> list[str]:
    """What changed that a reader must not have to notice themselves."""
    alerts: list[str] = []
    if not row.get("boot") or not row.get("up_s"):
        return ["NO-DATA the sample carried no uptime and no boot id"]
    if prev is None:
        if row.get("health") != "ok":
            alerts.append("HEALTH %s on the first sample (down=%s unknown=%s)"
                          % (row.get("health", "?"), row.get("down", "?"),
                             row.get("unknown", "?")))
        return alerts
    if row["boot"] != prev.get("boot"):
        alerts.append("REBOOT %s -> %s at up=%ss"
                      % (prev.get("boot", "?"), row["boot"], row.get("up_s", "?")))
    if row.get("health") != prev.get("health"):
        alerts.append("HEALTH %s -> %s (down=%s unknown=%s)"
                      % (prev.get("health", "?"), row.get("health", "?"),
                         row.get("down", "?"), row.get("unknown", "?")))
    if row.get("converged") != prev.get("converged"):
        alerts.append("NETD converged %s -> %s (residual=%s)"
                      % (prev.get("converged", "?"), row.get("converged", "?"),
                         row.get("residual", "?")))
    if row.get("probe") != prev.get("probe"):
        alerts.append("PROBE %s -> %s" % (prev.get("probe", "?"), row.get("probe", "?")))
    if row.get("bmetric") != prev.get("bmetric"):
        alerts.append("PATH bearer metric %s -> %s"
                      % (prev.get("bmetric") or "0", row.get("bmetric") or "0"))
    if row.get("bonlink") != prev.get("bonlink"):
        alerts.append("PATH bearer onlink %s -> %s (0 means the flag was dropped)"
                      % (prev.get("bonlink", "?"), row.get("bonlink", "?")))
    if row.get("guest") != prev.get("guest"):
        alerts.append("GUEST ap-guest on br-guest %s -> %s"
                      % (prev.get("guest", "?"), row.get("guest", "?")))
    loss = _int(row, "loss")
    if loss is not None and loss >= loss_alert:
        alerts.append("WAN loss %d%% (rtt=%sms)" % (loss, row.get("rtt") or "?"))
    mem = _int(row, "memkb")
    if mem is not None and mem < mem_floor_kb:
        alerts.append("MEM available %d kB under the %d kB floor" % (mem, mem_floor_kb))
    return alerts


def compare_v6(prev: dict[str, str] | None, row: dict[str, str],
               loss_alert: int = 50, mem_floor_kb: int = 65536,
               temp_ceil_mc: int = 85000) -> list[str]:
    """Alert rules for V6 OpenWrt soak samples (rows 31 and 55)."""
    alerts: list[str] = []
    if not row.get("boot") or not row.get("up_s"):
        return ["NO-DATA the sample carried no uptime and no boot id"]
    if prev is None:
        if row.get("health") != "ok":
            alerts.append("HEALTH %s on the first sample (down=%s degraded=%s)"
                          % (row.get("health", "?"), row.get("down", "?"),
                             row.get("degraded", "?")))
    else:
        if row["boot"] != prev.get("boot"):
            alerts.append("REBOOT %s -> %s at up=%ss"
                          % (prev.get("boot", "?"), row["boot"], row.get("up_s", "?")))
        if row.get("health") != prev.get("health"):
            alerts.append("HEALTH %s -> %s (down=%s degraded=%s)"
                          % (prev.get("health", "?"), row.get("health", "?"),
                             row.get("down", "?"), row.get("degraded", "?")))
        if row.get("active_uplink") != prev.get("active_uplink"):
            alerts.append("UPLINK %s -> %s"
                          % (prev.get("active_uplink") or "?",
                             row.get("active_uplink") or "?"))
        if row.get("primary_state") != prev.get("primary_state"):
            alerts.append("WANPROBE %s -> %s"
                          % (prev.get("primary_state") or "?",
                             row.get("primary_state") or "?"))
        prev_err = _int(prev, "dmesg_err")
        cur_err = _int(row, "dmesg_err")
        if prev_err is not None and cur_err is not None and cur_err > prev_err:
            alerts.append("DMESG errors %d -> %d" % (prev_err, cur_err))
    wwan_ips = _int(row, "wwan_ip_cnt")
    if wwan_ips is not None and wwan_ips != 1:
        kind = "drop" if wwan_ips == 0 else "zombie multi-address"
        alerts.append("WWAN-IP count=%d (%s)" % (wwan_ips, kind))
    temp = _int(row, "temp_max_mc")
    if temp is not None and temp >= temp_ceil_mc:
        alerts.append("TEMP %d mC >= %d mC ceiling" % (temp, temp_ceil_mc))
    loss = _int(row, "loss")
    if loss is not None and loss >= loss_alert:
        alerts.append("WAN loss %d%% (rtt=%sms)" % (loss, row.get("rtt") or "?"))
    mem = _int(row, "memkb")
    if mem is not None and mem < mem_floor_kb:
        alerts.append("MEM available %d kB under the %d kB floor" % (mem, mem_floor_kb))
    return alerts


def sample(host: str, key: str, timeout: int = 30,
           block: str = BLOCK) -> tuple[int, str]:
    """One round trip: the block on stdin, the answer on stdout."""
    argv = ["ssh", "-i", key] + sshopts.options(6) + ["root@%s" % host, "sh -s"]
    try:
        p = subprocess.run(argv, input=block, capture_output=True, text=True,
                           timeout=timeout)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return 255, "error=%s" % exc.__class__.__name__
    return p.returncode, p.stdout


def write_row(path: Path, row: dict[str, str],
              columns: tuple[str, ...] = COLUMNS) -> None:
    new = not path.exists()
    with path.open("a", encoding="utf-8", newline="\n") as fh:
        if new:
            fh.write("\t".join(columns) + "\n")
        fh.write("\t".join(row.get(c, "") for c in columns) + "\n")


def last_row(path: Path,
             columns: tuple[str, ...] = COLUMNS) -> dict[str, str] | None:
    """The last usable row of an earlier run, so a restart still sees the boot id."""
    if not path.exists():
        return None
    last = None
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines()[1:]:
        fields = line.split("\t")
        if len(fields) == len(columns):
            last = dict(zip(columns, fields, strict=True))
    return last


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="sample a booted V5/V6 box on a cadence")
    ap.add_argument("--out", required=True, help="directory for samples.tsv and alerts.log")
    ap.add_argument("--host", default=DEFAULT_HOST)
    ap.add_argument("--key", default=DEFAULT_KEY)
    ap.add_argument("--v6", action="store_true", help="sample a V6 OpenWrt box")
    ap.add_argument("--ping-target", default=DEFAULT_PING_TARGET,
                    help="IPv4/hostname probed by --v6 ping check")
    ap.add_argument("--interval", type=int, default=300, help="seconds between samples")
    ap.add_argument("--hours", type=float, default=24.0, help="how long to keep sampling")
    ap.add_argument("--once", action="store_true", help="one sample, then exit")
    ap.add_argument("--fixture", help="read the block's output from a file instead of ssh")
    ap.add_argument("--loss-alert", type=int, default=50, help="WAN loss percent that alerts")
    ap.add_argument("--mem-floor-kb", type=int, default=None)
    ap.add_argument("--temp-ceil-mc", type=int, default=85000,
                    help="V6 max thermal ceiling in millidegrees C")
    args = ap.parse_args(argv)

    columns = COLUMNS_V6 if args.v6 else COLUMNS
    block = render_block_v6(args.ping_target) if args.v6 else BLOCK
    mem_floor_kb = (65536 if args.v6 else 32768) if args.mem_floor_kb is None else args.mem_floor_kb

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    samples = out / "samples.tsv"
    alerts_path = out / "alerts.log"

    prev = last_row(samples, columns)
    deadline = time.time() + args.hours * 3600.0
    rounds = 0
    while True:
        if args.fixture:
            text = Path(args.fixture).read_text(encoding="utf-8", errors="replace")
            rc = 0
        else:
            rc, text = sample(args.host, args.key, block=block)
        row = build_record(parse_block(text) if rc == 0 else {}, columns=columns)
        write_row(samples, row, columns)
        if args.v6:
            alerts = compare_v6(prev, row, args.loss_alert, mem_floor_kb, args.temp_ceil_mc)
        else:
            alerts = compare(prev, row, args.loss_alert, mem_floor_kb)
        if rc != 0 and not args.fixture:
            alerts = ["UNREACHABLE ssh rc=%d at %s" % (rc, row["ts"])] + alerts
        for a in alerts:
            line = "%s %s\n" % (row["ts"], a)
            with alerts_path.open("a", encoding="utf-8", newline="\n") as fh:
                fh.write(line)
            print(line.rstrip())
        if args.v6:
            print("sample %d %s up=%s boot=%s health=%s uplink=%s state=%s "
                  "wwan_ip=%s v6=%s loss=%s rtt=%s temp=%s mem=%s dmesg_err=%s"
                  % (rounds + 1, row["ts"], row["up_s"] or "-", row["boot"] or "-",
                     row["health"] or "-", row["active_uplink"] or "-",
                     row["primary_state"] or "-", row["wwan_ip_cnt"] or "-",
                     row["wwan_v6"] or "-", row["loss"] or "-", row["rtt"] or "-",
                     row["temp_max_mc"] or "-", row["memkb"] or "-",
                     row["dmesg_err"] or "-"))
        else:
            print("sample %d %s up=%s boot=%s health=%s converged=%s probe=%s "
                  "bearer=%s wire=%s loss=%s guest=%s"
                  % (rounds + 1, row["ts"], row["up_s"] or "-", row["boot"] or "-",
                     row["health"] or "-", row["converged"] or "-", row["probe"] or "-",
                     row["bmetric"] or "0", row["wmetric"] or "-", row["loss"] or "-",
                     row["guest"] or "-"))
        if row.get("boot") and row.get("up_s"):
            prev = row
        rounds += 1
        if args.once or time.time() + args.interval > deadline:
            break
        time.sleep(args.interval)
    return 0


if __name__ == "__main__":
    sys.exit(main())
