# The two vendor CCCI services: RPC and the file service

> Behavioural contract only: what the modem asks for, what it accepts, and what
> `v5rpcd` / `v5mdfs` must answer. Vendor listings and raw captures are not
> carried in this repository.

## The RPC surface

The kernel answers most RPC op ids itself (`port_rpc.c`). Exactly three are
forwarded to a user-space port (`port_rpc.c:1587-1594`):

| `op_id` | Name | What the modem asks for |
|---|---|---|
| `0x400f` | `IPC_RPC_QUERY_AP_SYS_PROPERTY` | an AP system property |
| `0x4010` | `IPC_RPC_SAR_TABLE_IDX_QUERY_OP` | the SAR table index |
| `0x4014` | `IPC_RPC_AMMS_DRDI_CONTROL` | AMMS v3 DRDI control |

The user-space side owns the CCCI header (`PORT_F_USER_HEADER`): the
character device hands it over and expects it back. A reply that writes only
`{op_id, para_num, value}` is malformed.

## The file service

Frames on `/dev/ccci_fs` are packet lists:

| direction | frame |
|---|---|
| request | `[ccci_header 16 B][u32 op_id][u32 packet_count][(u32 len, bytes)*]` |
| reply | `[ccci_header 16 B][u32 op_id \| 0xffff0000][u32 packet_count][(u32 len, bytes)*]` |

Packets are padded to four bytes. The driver fills `data[1]` and the channel
on write, so a reply leaves them zero.

### Operations

| `op_id` | operation | request packets | reply packets |
|---|---|---|---|
| `0x1001` | Open | (name, UTF-16LE), (u32 flags) | (u32 handle) |
| `0x1002` | Seek | (u32 handle), (u32 offset), (u32 whence) | (u32 position) |
| `0x1004` | Write | (u32 handle), (bytes) | (u32 status), (u32 written) |
| `0x1005` | Close | (u32 handle) | (u32 status) |
| `0x1009` | GetFileSize | (u32 handle) | (u32 status), (u32 size) |
| `0x100c` | Delete/Move | (name), (name), (u32 flags) | (u32 status) |
| `0x1022` | CMPT (composite read) | (name), (44-byte params) | (8 B {opid_map, 0}), (u32 mtime), (u32 length), (bytes) |
| `0x1024` | CMPTW (composite write) | (name), (44-byte params), (bytes) | (8 B {opid_map, 0}), (u32 handle), (u32 length) |

`0x1003` is a bulk read, `0x1007`/`0x1008` are CreateDir/RemoveDir, and
`0x1006` is a global query with no arguments. A cold boot at the vendor
daemon's debug level 4 counted 2,596 requests: Open 283, Seek 327, bulk read
722, Write 137, Close 279, CreateDir 1, Size 70, Move/Delete 29, `0x1010` 27,
`0x1022` 552, `0x1024` 160, and a handful of one-off ops. Every op is
answered except the shape where a record spans frames: only the part that
completes the record is answered.

### The composite parameter block

| offset | word |
|---|---|
| +0 | opid_map (a step bitmap, not an op id) |
| +4 | reserved |
| +8 | reserved |
| +12 | `open(2)` flag |
| +16 | timestamp |
| +20 | offset |
| +24 | whence |
| +28 | reserved |
| +32 | length |
| +36 | handle (write block) |
| +40 | timestamp (write block) |

The block is 40 bytes for a read and 44 for a write. Reading `length` one word
early is not cosmetic: the modem compares the reply's byte count against it and
reports `CMPT_R 25:25, read len(exp/r):640:1932` when they differ.

### Steps

| step | `0x1022` read | `0x1024` write |
|---|---|---|
| open the name | mandatory | `0x01`, only when block+32 is negative |
| size | `0x02` | - |
| seek | `0x04` | `0x04` |
| move the data | `0x08` read | `0x20` write |
| close | `0x10` | `0x10` |

A read without `0x01` is refused before any file is opened
(`0xfffffff9`); a write that names a file, carries `file_handle:-1` and does
not set `0x01` is refused (`0xfffffffe`); a write that carries a handle uses
it and needs no bit. Every other step has its own refusal (`0xfffffffd` seek,
`0xfffffffc` data, `0xfffffffb` close, `0xfffffffa` close-without-its-bit,
`0xfffffffe` size).

### Path roots

| index | root | observed drive |
|---|---|---|
| 0 | `/mnt/vendor/nvdata/md` | `Z` |
| 1 | `/mnt/vendor/protect_f/md` | `X` |
| 2 | `/mnt/vendor/protect_s/md` | `Y` (move destination) |
| 3 | `/vendor/firmware` | - |
| 4 | `/mnt/vendor/nvdata/md_cmn` | - |
| 5 | `/mnt/vendor/mdlpm` | - |
| 6 | `/mnt/vendor/mdota2` | `T` |
| 7 | `/mnt/vendor` | - |
| 8 | `/vendor/etc/md` | - |

The drive letters are `Z X Y W V U T S R`. The measured pairs are `Z`->0,
`X`->1, `Y`->2 and `T`->6; a responder resolves the rest by trying the
roots in order and taking the first whose parent directory exists, and logs
the choice.

### Errors

| condition | code the modem sees |
|---|---|
| `ENOENT` (2) | -9 |
| `EACCES` (13) | -16 |
| `EMFILE` (24) | -5 |
| every other errno in 2..24 | -18 |
| an op the dispatcher does not implement | -2 |
| a path no root holds | -19 |

`-9` is right only for a missing file. A permission denial, a handle
exhaustion and a path outside the nine roots all have their own code.

## DRDI window

The AMMS v3 DRDI control (`0x4014`) is part of the boot, not an extra: the
modem asks the AP to copy pieces of the DRDI image into a 64 KiB shared window,
and the copy must be byte for byte. `v5rpcd` implements it. A boot with an
unknown component answers neither the RPC nor the file-service question, which
is why [the substitution protocol](../archive/reference/substitution-protocol.md)
introduces one component at a time.

## Boot behaviour

- The modem reads NVRAM calibration through CMPT, writes NVRAM records through
  CMPTW, moves/deletes records through `0x100c`, and streams its own log and
  trace files through Open/Write/Close - that family is most of the traffic.
- The vendor answers a request in about 150 us; a reply that is late is a reply
  the modem has already timed out on.
- `v5rpcd` is the default RPC responder. `v5mdfs` serves the whole measured
  file-service contract, but the cold-boot `md1:4` proof is still open: the
  measured branch that stops is inside the modem's `dev_fs.c`, not the daemon.
  `v5mdfs` is therefore `instrument`, not `replaced`.

## Open items

- The drive-letter map is measured for `Z`/`X`/`Y`/`T`; the other five
  letters are resolved by trying the roots in order.
- The file-service cold-boot proof is open; the responder's contract, replay
  and wire are measured, and the failure is in the modem.
- The RPC responder is promoted; the SAR table query (`0x4010`) and the DRDI
  copy (`0x4014`) are part of every boot.
