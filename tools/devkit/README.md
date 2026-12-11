# Devkit

Operator tools for the lab device. They are not used by CI, and nothing in
`tools/check` executes them. Every tool here has a row in
[tools/TOOLS.tsv](../TOOLS.tsv) and a host-only test in `tests/unit/`.

## The rules this directory exists to keep

**Do not write a serial, capture or recovery script - including inside
`_local/`.** Every program here owns the port, flushes, paces its reads and
gates its writes; a scratch script does not. The cost of learning that, all on
2026-11-13: a hand-written capture script returned 0 bytes and then held `COM6`
long enough to fail a verified tool with a permission error; a hand-written
recovery cmdlist wrote a partition node on a rootfs whose `/dev` is read-only
and cost a power cycle; a second one died on a shell without `od` and cost an LK
visit. If a capability is genuinely missing, extend the tool that owns the port
in the same pull request - with its registry row and its test - never a private
script beside it.

**A console capture is a flag, not a script.** A power-cycle boot is already
recorded raw by [serial_boot](serial_boot.py) to
`_local/evidence/serial/<stamp>-powercycle.raw`; a bounded capture of N seconds
belongs on [serial_cmd](serial_cmd.py), which already owns the port, the pacing
and the drain loop.

**Two entry points decide where an image goes.** [deploy.py](deploy.py) is the
normal path (signed bundle, update chain, no serial); [drill.py](drill.py) is
the exemption (recovery, a p25 change, a box that predates the chain). Both end
in [boot_audit.py](boot_audit.py), which is the one implementation of "did this
boot pass".

## LK (bootloader) path

All serial and LK tools require the soldered internal UART header documented in
[docs/access.md](../../docs/access.md#hardware-prerequisite-uart-header). Four
layers, each usable alone; the upper ones reuse the lower ones instead of
carrying their own copy of the serial dance.

| tool | layer | purpose |
|---|---|---|
| `lk_console.py` | transport | trap LK (15 ms Ctrl-C barrage), inject `init=/bin/sh`, reach the raw shell, mount /data; `--selftest` |
| `lk_write.py` | files | verified small-file writer: base64 one line per command, `__WOK<n>_$?` ack, md5 veto |
| `lk_flash.py` | partitions | generate a gated on-device plan, upload it, kick it, poll it: size check, dd, read-back hash, bootctrl |
| `lk_bootctrl.py` | bootctrl | read/write the bootctrl flags through `/dev/mmcblk0p1` offset 2060..2069 |
| `lk_rootfs.py` | p26 | stage a rootfs blob from the LK shell |

`lk_console` is the only module that owns the port stack. `lk_write` imports it,
`lk_flash` imports `lk_write`, and `lk_bootctrl`'s `Link` subclasses
`lk_console.Console` - the standalone copy it used to carry had drifted away
from the fixes in the original (audit W7b). Add capability at the lowest layer
that needs it.

Two conventions are shared rather than copied: `serialio.py` owns the busybox
line editor's cursor query/reply and the measured 6 ms character pace used by
`serial_boot`, `serial_cmd`, `serial_get`, `serial_put` and `serial_flash`, and
`sshopts.py` owns the device's host and key defaults (`LG_HOST`/`LG_KEY`) plus
the control channel's host-key policy. The booted-system tools' parsers -
`serial_get`'s chunk framing, `serial_put`'s verification answer,
`serial_flash`'s prefix arithmetic - are pure functions with host tests, so a
misframed 32 MiB read or a wrong byte count is caught before a device sees it.

### Exit codes

`0` success; `2` usage, a held lock, or a refusal before the device is touched;
`3` the venue is not ready (no trap, no raw shell, no answer); `4` a
verification failed (a read-back differs, a marker is not `_0`); `5` a safety
refusal (p39, a slot write without verified p25/p26).

Three legacy deviations are recorded rather than renamed, because callers
already branch on them: `serial_get` and `devput` return `3` for a hash or
digest mismatch, and `serial_deaf` returns `3` when pyserial is missing. A
caller treating `3` as "transient" is wrong for those two; new tools put "I ran
and the world disagreed" in `4` and reserve `3` for "I could not run". The
registry ([TOOLS.tsv](../../tools/TOOLS.tsv)) is where a new tool's code meets
this table.

### Provenance

`lk_write` and the plan/gate design of `lk_flash` are ports of the V4 bench
tools of the same name and its device-side gated flasher, which survived a year
of flash nights on this board. The mechanisms were kept; the V4 scaffolding
(serial broker, fixed link-local addressing) was dropped because V5 has a
working console path. The HTTP depot was dropped with it and is back as the
host side only ([`depot.py`](depot.py), 2026-12-03): a raw shell has no
`/dev/null` and speaks plain HTTP, so it needs a PC that serves and accepts
bytes without asking anything of the box. Do not rewrite these from scratch:
the per-line ack marker and the md5 veto each cost a bricked boot partition
to discover.

## Stock ↔ V5 round trip

[ADR-0051](../../docs/adr/0051-stock-v5-round-trip.md) decides what each
direction writes; the procedure is the
[round-trip runbook](../../docs/runbooks/stock-v5-round-trip.md). One rule
above both: **the forced backup** - no partition is written until a verified
copy of every byte it destroys exists on the PC, hashed on the box and again
on the PC, and the tools refuse when the two ends disagree. The vendor
firmware is never in the repository: the tools carry its digests
([firmware.lock](../../firmware.lock)), the bytes come from the operator's own
archive.

| tool | direction | purpose |
|---|---|---|
| `v5trip.py` | both | unified bidirectional round-trip & installer tool (`to-v5`, `to-stock`, `backup`, `restore-settings`, `verify`, `status`). Supports fresh pure-stock first install (auto RP0103 archive extraction, SSH pubkey staging, `vendor-md.sq` generation) as well as SSH V5 → stock return (`v5slot switch --uncommitted` fast path with `boot-hang=3` fallback, `--clean-v5-data` optional) and LK serial fallback |
| `stock_web.py` | stock → V5 | read-only host route discovery (`discover_hosts`) and HTTP probe distinguishing V5 vs RP0103 web UI |
| `tripbackup.py` | both | the forced backup itself (`capture`, `verify`) and `restore-settings`, bound to one box |
| `depot.py` | stock → V5 | the PC end of the HTTP depot: serves images, accepts digest-gated uploads; never connects out |
| `rawshell.py` | library | slot maths, answers read off an echoing console, digests, network probes, the serial upload, the host twin of the four-fold gate |

They reuse the layers above rather than the other way round: `v5trip.py` opens
the port through `lk_console`, stages files with `lk_write`, and writes
partitions with `lk_flash`'s plan - in the raw shell it never writes a partition
outside `lk_flash`, and over SSH the only writer of a slot pair is `v5slot`.

Both directions were walked on the box on 2026-12-03 (V5 → stock → V5), and
three rules in the code were paid for that day:

- **a raw-shell session ends in a reboot whose marker the tool has seen**,
  never in a closed port: the V5 kernel does not panic on console EOF, and a
  box left that way sat six hours in a silent shell;
- **every encoder on the box is fed through a pipe**: the stock rootfs has
  OpenSSL 3, whose `openssl base64` refuses a bare file argument, and no
  `base64` applet; a pull that fails quotes the encoder's own words;
- **the vendor firmware's address is read off the PC's new DHCP lease**, never
  assumed - it came up on another address than V5 and than its own settings
  file said.

## Booted-system path (no broker)

These speak the 921600 8N1 console directly, one process per call, and answer
the BusyBox ESC[6n cursor query themselves. `devd`/`devctl` are retired.

| tool | purpose |
|---|---|
| `serial_cmd.py` | run shell commands, `--put` a small file, `--run` a remote script |
| `serial_put.py` | offset-addressed upload: every chunk is verified with a device-side SHA-256 and retried on mismatch (~25-40 KiB/s) |
| `serial_get.py` | read a byte range back from a block device, chunked and hash-verified |
| `serial_flash.py` | write a signed 32 MiB p25 image (prefix + zeroed tail), verify the whole-partition hash, only then reboot |
| `serial_boot.py` | wait for boot markers, then quiesce the NICs and check that user space is alive |
| `p26_gate.py`, `push.py`, `serial_deaf.py` | p26 four-fold mount gate, guarded push, console-deafness detector |
| `fsd_replay.py` | replay a recorded CCCI file-service trace against this repository's daemon: `--trace` decodes a capture into a sanitised fixture, `--fixture --replay --binary --roots` starts the daemon on a pseudo-terminal, feeds it the recorded requests and compares every answer's op, frame count, element count, element lengths and codes; `--explained` holds the mismatches the capture itself accounts for; a capture that logged every record twice is detected and kept once (`--keep-duplicates` to see the artefact) |
| `cell_hold.py` | sample one substitution cell (daemons alive by `/proc/PID/exe`, `md1:N`, failure markers) and write the hold record the protocol's third part rests on; `--root` reads a tree, `--ssh HOST` takes the samples on a booted device (the image carries no python) |

Rules that keep these safe (learned the hard way):

* the console line editor truncates long lines - keep commands short;
* a long `base64` burst must be bounded with `head -c N`, otherwise the shell
  stays blocked in `head` and looks dead (Ctrl-C recovers);
* never write only a prefix of a boot image: LK hashes the whole 32 MiB
  partition, so the tail must be written or zeroed, and `sha256sum
  /dev/mmcblk0p25` must equal the local file before any reboot;
* `p39` is read-only; only `sha256sum`/`cmp` style reads are allowed there;
* build ethernet kernels with the **release** config profile, not the lab
  instrument one (see `docs/archive/runbooks/p1-build.md` section 10.1).
