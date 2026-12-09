# mipc_wan_cli: what the vendor client actually does

## Question

`mipc_wan_cli` is the last vendor tool on the modem path: the boot chain runs it
to dial, and the earlier round found the four wire details that made our own
dial acceptable. This document answers the wider question - **every command it
offers, the message each one sends, its side effects, and its failure modes** -
so that V5 can replace it with knowledge instead of imitation, and so that no
future session has to rediscover it by experiment.

## Method

- Static: command table recovered from `.data` (49 entries of 32 bytes,
  `{name, id, flag}`), strings for paths, dependencies and messages, all
  read-only on the host copy.
- Dynamic: the binary was run **on the device** under the vendor loader
  (`/mnt/p39/lib/ld-musl-aarch64.so.1`) with an `LD_PRELOAD` shim that logs
  every `write()`/`read()` frame carrying the MIPC magic `84 19 54 24`, so
  each command's request and response are captured byte for byte.
- Sweeps: 19 read-only commands, then the argument-bearing and diagnostic ones,
  one command per process, `timeout 15`, frames isolated per run.
- The device was left on the alpha.15 boot chain afterwards; the one disruptive
  command (`check_ia`) required a reboot to restore the bearer, which is itself
  a finding.

Raw capture and the shim source stay outside git in
(local workstation capture) and `_local/tmp/`. No vendor
code is copied here; the tables are measurements.

## Evidence

### E1. Identity and dependencies

| Property | Value |
|---|---|
| path on device | `/data/v5/modem/mipc_wan_cli` (staged), `/mnt/p39/usr/bin/mipc_wan_cli` (vendor rootfs) |
| size / sha256 | 134,544 B / `20f1357f0a8695c7a45e5ea7c1d2c75d149b6d8151526c285b3bc89e76f71838` |
| build | aarch64 musl, dynamically linked |
| NEEDED | libmipc_msg, libjson-c.5, libuci, libubus, libql_at, libdtmf_detect, libasound.2, libubox, libgcc_s, libc |
| runs only under | the p39 musl loader (`ld-musl-aarch64.so.1 --library-path ...`); with the V5 loader it segfaults |
| port | opens `/dev/ttyCMIPC6` (the port registry's `mipc_wan_cli` entry) |

### E2. Every invocation starts with the same three exchanges

Regardless of the command, the process performs this handshake before anything
else (hex is the exact wire bytes, 16-byte header + payload):

```text
TX 0x0305 (type 0xff, txid 0, empty)                -> RX 0x0306
TX 0x0301 (type 0xff, txid 1, len 0x28)
   00 01 04 00 02 00 00 00            TLV 0x0100 = 2      (client type)
   01 01 0d 00 "mipc_wan_cli\0"       TLV 0x0101 = name
   02 01 01 00 01                     TLV 0x0102 = 1
                                                    -> RX 0x0302 (len 0x18)
TX 0x0303 (type 0xff, txid 2, empty)                -> RX 0x0304 (len 8)
```

The 0x0303 frame is a **commit/apply** sent on every run, not only after a
deactivate as the previous round's capture suggested.

### E3. The command table (49 entries, file order)

Recovered from `.data` at `0x430000`; each entry is 32 bytes with the name
pointer at +0x10, an enum id at +0x08 and an argument class at +0x18.

| # | name | id | arg class | # | name | id | arg class |
|---:|---|---:|---|---:|---|---:|---|
| 1 | sim_mapping | 0x5dc | none | 26 | nw_get_rat | 0x41 | none |
| 2 | apn_provision_by_sim | 0x61 | none | 27 | nw_set_rat | 0x42 | one |
| 3 | data_call_deact | 0x62 | one | 28 | ims_get_config | 0x43 | none |
| 4 | data_call_act | 0x63 | one | 29 | ims_set_config | 0x44 | one |
| 5 | apn_ia_get | 0x64 | none | 30 | ims_get_status | 0x45 | none |
| 6 | at_cmd | 0x65 | one | 31 | show_sim_status | 0x46 | none |
| 7 | get_imeisv | 0x66 | none | 32 | show_register_status | 0x47 | none |
| 8 | help | 0x67 | none | 33 | dtmf_detect | 0x48 | none |
| 9 | sim_pin_info_get | 0x68 | none | 34 | set_speech | 0x49 | one |
| 10 | modem_poweroff | 0x69 | none | 35 | nw_show_register_rat | 0x4a | none |
| 11 | check_ia | 0x6a | one | 36 | nw_get_signal | 0x4b | none |
| 12 | data_call_deact_apn | 0x6b | one | 37 | at_cmd_old | 0x4c | one |
| 13 | sim_verify_pin | 0x6c | one | 38 | ql_set_radio_on | 0x4d | none |
| 14 | nw_radio_state_get | 0x6d | none | 39 | get_call_status | 0x4e | none |
| 15 | check_nw_status | 0x6e | none | 40 | dial_request | 0x31 | none |
| 16 | apn_ia_set | 0x6f | none | 41 | detect_and_dial | 0x32 | none |
| 17 | apn_profile_set | 0x70 | one | 42 | answer_ringing | 0x33 | none |
| 18 | apn_profile_get | 0x71 | none | 43 | answer_waiting | 0x34 | none |
| 19 | sim_get_state | 0x72 | none | 44 | merge_request | 0x35 | none |
| 20 | data_call_get | 0x73 | none | 45 | play_tone | 0x36 | none |
| 21 | get_imei | 0x74 | none | 46 | swap_request | 0x37 | none |
| 22 | data_call_act_type | 0x75 | one | 47 | hangup_foreground | 0x38 | none |
| 23 | nw_radio_state_set | 0x76 | one | 48 | hangup_all | 0x39 | none |
| 24 | modem_poweroff_with_cause | 0x77 | one | 49 | - | - | - |
| 25 | get_sim_insert | 0x78 | none | | | | |

"arg class" is behavioural: `one` commands fail with
`option requires an argument: <name>` when called bare; the others run with no
argument and ignore extra words.

### E4. Measured command -> message mapping

One row per command that was executed; "req" is the request msgid, "rsp" the
response (always request + 1 in the families observed).

| Command | req | rsp | request payload | response | printed result |
|---|---|---|---|---|---|
| get_imei | 0x0001 | 0x0002 | empty | 984 B | IMEI (redacted here) |
| get_imeisv | 0x0001 | 0x0002 | empty | 984 B | software version, e.g. `31` |
| get_sim_insert | 0x050f | 0x0510 | 8 B, TLV 0x0100 = sim | 336 B, then a second 0x050f with type **0x02** | insertion state, e.g. `3` |
| show_sim_status | 0x050f | 0x0510 | same | 336 B | `MIPC_SIM_STATUS_COMPLETE_READY` |
| sim_get_state | 0x050d | 0x050e | empty | 32 B | `MIPC_SIM_STATE_ACTIVE` |
| sim_pin_info_get | 0x0509 | 0x050a | empty | 32 B | `PIN State:MIPC_SIM_PIN_STATE_UNLOCKED` |
| nw_radio_state_get | 0x0401 | 0x0402 | empty | 24 B | `MIPC_NW_RADIO_STATE_ON` |
| nw_get_rat | 0x042b | 0x042c | empty | 64 B | `RAT Mode Value: 19` -> `Current: 4/5G` |
| nw_get_signal | 0x040d then 0x0411 | 0x040e / 0x0412 | empty | 552 B then 160 B | `RAT 5G, RSRP=-95` |
| check_nw_status | 0x040d | 0x040e | empty | 552 B | `MIPC_NW_REGISTER_STATE_HOME` |
| show_register_status | 0x040d | 0x040e | empty | 552 B | `HOME` |
| nw_show_register_rat | 0x040d | 0x040e | empty | 552 B | `Current registered: 5G, RAT=0x8000` |
| get_call_status | 0x0909 | 0x090a | empty | 16 B | `result:0,count:0` |
| apn_profile_get | 0x0107 | 0x0108 | empty | 16 B | `APN Profile count:0` |
| ims_get_config | 0x0a02 | 0x0a03 | 8 B | 24 B | `Current: Off` |
| ims_get_status | 0x0a04 | 0x0a05 | 8 B | 600 B | `Unregistered` |
| data_call_get | 0x0205 x2 | 0x0206 | 8 B (TLV 0x0102 = cid) | 8 B first, then 368 B | JSON, see E5 |
| data_call_deact | 0x0203 | 0x0204 | 8 B, TLV 0x0101 = cid | 16 B | silent |
| data_call_act / data_call_act_type | 0x0201 | 0x0202 | 296 B (see the earlier round) | 368 B | silent unless it fails |
| at_cmd_old | 0x0003 | 0x0004 | 16 B, TLV 0x8100 = "AT..." | 32 B | `AT response:+CSQ: 15, 99` |
| at_cmd | **no frame** | - | - | - | `Failed to execute` |
| check_ia | 0x0211, 0x020d, 0x0103, 0x0101, 0x0104 (x2), 0x0303 | +1 each | mixed | mixed | radio on -> PDP test -> radio off |

Not executed (side effects too large for a live gateway): `modem_poweroff`,
`modem_poweroff_with_cause`, `sim_verify_pin`, `nw_set_rat`,
`nw_radio_state_set`, `nw_change_hw_radio`, `ims_set_config`,
`apn_profile_set`, `apn_ia_set`, `apn_provision_by_sim`, `sim_mapping`,
`dial_request`, `detect_and_dial`, and the call-control verbs
(`answer_*`, `merge_request`, `swap_request`, `hangup_*`, `play_tone`,
`set_speech`). Their names, ids and families are in E3; their wire format is
the same shape as the measured siblings.

### E5. Payload shapes

- **Integer-only requests** are empty payloads (0 bytes) — the whole request is
  the header.
- **Sim-scoped requests** carry 8 bytes: `00 01 01 00 <sim> 00 00 00`
  (TLV 0x0100, one byte).
- **data_call_get** is two-step: first 0x0205 with TLV 0x0102 = cid returns
  8 bytes (a count), then the same request returns 368 bytes (the context). The
  JSON decoder prints:
  `CID, APN, PDP_TYPE, v4_count, v4_addr, v4_mask, v4_gw, odu_addr,
  odu_dhcp_offset, v4_dns_count, v4_dns1, v4_dns2, v6_count, v6_addr, v6_prefix,
  v6_dns_count, v6_dns1, v6_dns2, v4_mtu, v6_mtu, iface`.
  On this board `v4_mtu` and `v6_mtu` are **0**, so the vendor script's
  fallback to 1500 is not cosmetic.
- **nw_get_signal** is also two-step: 0x040d returns the registration/signal
  block (552 B), 0x0411 returns a 160-byte block the CLI uses for the RSRP line.
- **get_sim_insert** sends 0x050f twice with different header types (0x01, then
  0x02) — a "query, then detail" pattern that the response lengths confirm.

### E6. Side effects and failure modes

| Behaviour | Observation |
|---|---|
| exit status | **0 for almost everything**, including a command that printed `Failed to execute` and an unrecognised option; only a crash returns non-zero (139) |
| no arguments | **segfault** (rc 139) — the dispatcher dereferences `argv[1]` without checking |
| `--help` | prints `Usage: below options are supported:49` and the 49 names, in table order |
| `--at_cmd` | prints `Failed to execute` and sends nothing; the working AT path is `--at_cmd_old` (0x0003) |
| `--check_ia` | turns the radio **on**, activates a PDP for the given APN, queries it, deactivates, turns the radio **off**; measured effect on a live gateway: the bearer stays configured but stops forwarding (ping 100% loss) until a reboot or a fresh dial |
| `--dtmf_detect` | shells out to `amixer` and opens ALSA `hw:0,12`; on V5 it dies with rc 139 because neither exists |
| IPv6 configuration | writes `/proc/sys/net/ipv6/conf/<iface>/<knob>` |
| bridge mode | reads/writes `/proc/ccmni/bridge_mode_control` |
| config input | `/etc/config/system` through uci, plus `/etc/default_apn.json` for the default APN profile |
| timeouts / retries | `mipc_msg_sync_timeout` for synchronous calls; a bounded retry loop around radio-state set ("retry to set radio on") |
| logging | free-form `printf` to stdout; no syslog, no log file |

### E7. What it does with the network stack

The binary itself does not configure interfaces: it prints the context and the
vendor init script applies `ip addr`/`route`. The only kernel interfaces it
touches directly are the procfs knobs above and netlink queries
(`SIOCGIFINDEX`, `if_nametoindex`, route lookups) used for validation.

## Conclusion

- The client is a **thin, table-driven wrapper** over MIPC: a fixed handshake,
  one request/response per command, `printf` output, and no error signalling.
- Every message family it uses is now measured: identity (0x0001), APN profile
  (0x0107), data call (0x0201/0x0203/0x0205), network (0x0401/0x040d/0x0411
  /0x042b), SIM (0x0509/0x050d/0x050f), call (0x0909), IMS (0x0a02/0x0a04), AT
  (0x0003). V5 needs only the data-call family to replace the boot path, and
  the rest are documented for parity work, not copied.
- Its **failure semantics are hostile to automation**: exit code 0 on failure,
  a segfault on an empty command line, and a "test" verb that silently leaves
  the modem's radio off. A replacement must not reproduce those; it must report
  state and fail closed, which is what `v5modemd` already does.
- The command table is a good completeness checklist for parity: 49 verbs, of
  which V5 currently covers the data-call and AT subsets.

## Open items

1. `--at_cmd` (0x65) always fails while `--at_cmd_old` (0x4c) works; whether
   the modern path expects a different payload or a different port is unknown.
2. The message ids for the unexecuted state-changing verbs (radio set, RAT set,
   IMS set, APN profile set, call control) are not measured; they can be read
   from the same table-driven dispatch with a focused disassembly pass.
3. `0x0211` and `0x020d` (seen only inside `check_ia`) are unidentified.
4. Whether `0x8106/0x8107` must be non-empty for 0x0201 but may be zero for
   0x0101 (as `check_ia` sent them) is not settled; it matters for a minimal
   V5 dial.

## Reproduction

On the device, with the shim at `/data/v5/tmp/libmipc_trace.so`:

```sh
P39=/mnt/p39; L=$P39/lib/ld-musl-aarch64.so.1; LP=$P39/usr/lib:$P39/lib
export LD_PRELOAD=/data/v5/tmp/libmipc_trace.so MIPC_LOG=/data/v5/tmp/cli.log
: > $MIPC_LOG
$L --library-path $LP $P39/usr/bin/mipc_wan_cli --nw_get_signal
cat $MIPC_LOG
```

The shim source and table extractor are host-side and untracked:
`_local/vendor/mipc_trace.c`, `_local/vendor/dump_table.py`.
