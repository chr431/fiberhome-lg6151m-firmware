# What the vendor CCCI bootstrap does, and what V5 does instead

## Question

`ccci_mdinit` is the daemon that starts the modem: without it nothing reaches
`md1:4`, and with it the whole 5G path works. What does it actually do, which
of those things does the modem need, and can V5 own the job without vendor
code? The other two daemons in the chain (`ccci_fsd`, `ccci_rpcd_com`) are
out of scope here; see
[vendor-residual-and-replacement](vendor-residual-and-replacement.md).

## Method

1. **Static.** The vendor binary (68,080 B, sha256 `5003d260...eb3c`, staged
   from the vendor rootfs, never executed outside the device) was disassembled
   for aarch64. Every `bl ...@plt` call site was resolved together with the
   argument registers in flight, and every `adrp`/`add` pair was resolved
   against the string table, so each syscall appears with the path or value it
   is given.
2. **Cross-check against our own kernel.** The CCCI driver is source in this
   repository's kernel (6.18.44 + [patches](../../patches/kernel/)), so the
   ioctl numbers, their handlers and their side effects are read facts, not
   vendor documentation. The files used are `ccci_core.h` (numbers),
   `fsm/ccci_fsm_ioctl.c` (handlers), `ccci_modem.c` (boot data) and
   `fsm/ccci_fsm_monitor.c` (the monitor node).
3. **Runtime.** The vendor daemon logs the boot data it sets, so one boot's
   `dmesg` supplies its inputs. Two controlled start attempts measured what a
   runtime restart can and cannot prove.
4. **Host tests.** Every decision that does not need the device (boot-data
   layout, the `/sys/kernel/ccci/boot` line, the NVRAM marker contract) lives
   in [src/lg6151m-mdboot/mdboot.c](../../src/lg6151m-mdboot/mdboot.c) and is covered by
   [tests/unit/c/test_v5mdboot.c](../../tests/unit/c/test_v5mdboot.c).

Raw disassembly, string dumps and the boot transcript stay outside git under
(local workstation capture) and
(local workstation capture).

## Evidence

### E1. The whole syscall surface, decoded

Eleven ioctl commands, one NVRAM marker and one owner node carry the entire
bootstrap. The numbers are the kernel's own macro values (`_IO('C', n)` and
friends), which is why they match the vendor binary exactly: the vendor used
the same header.

| Command | Name | Kernel handler | Vendor use | In `v5mdboot` |
|---|---|---|---|---|
| `0x4040432f` | `SET_BOOT_DATA`, `unsigned int[16]` | copies 16 words, calls `ccci_md_set_boot_data` | before start | **kept**, same values |
| `0x00004307` | `SEND_RUNTIME_DATA` | sets `aee_off_fast_reboot_enable = 1` | before start | **kept** |
| `0x8004431f` | `GET_MD_TYPE` | waits for the type LK saved (up to 300 s) | before start | **kept** |
| `0x0000430d` | `DO_START_MD` | `fsm_append_command(START)`, gated on comm | the trigger | **kept** |
| `0x80044301` | `GET_MD_STATE` | `ccci_fsm_get_md_state_for_user` | poll loop | **kept** |
| `0x8004433b` | `GET_MD_BOOT_MODE` | `put_user(md_boot_mode)` | logging only | dropped |
| `0x4004431d` | `SET_MD_IMG_EXIST` | copies `MAX_IMG_NUM` words, sets `md_img_type_is_set` | **before the start**: `main()` scans seventeen image paths on disk (`access()`) and declares what exists | **kept**, after the marker instead (kernel-side ordering is inert: the data is read back only by `GET_MD_IMG_EXIST`, which neither daemon issues) |
| `0x00004319` | `RELOAD_MD_TYPE` | `check_md_type` + `set_modem_support_cap` | **before the start**, with a file-based type (`/data/ccci_cfg/md_type`, `/sys/kernel/ccci/lk_md`) | **kept**, after the declare and gated on `GET_MD_TYPE` |
| `0x80044308` | `GET_MD_INFO` | `put_user(img_info.version)` | logging only | dropped |
| `0x00004315` | `SEND_BATTERY_INFO` | port message to the MD | monitor thread | not reproduced |
| `0x4004432e` | `SIM_LOCK_RANDOM_PATTERN` | stores the pattern | from `/dev/devmap` ids | not reproduced |
| `0x0000430c` | `DO_STOP_MD` | `fsm_append_command(STOP)` | on exit | `--stop` |
| `0x5004/5/6` | magic `'P'` IPC ioctls | time transfer over an IPC port | time sync | not reproduced (E6) |

`/dev/devmap` (`_IOR(0x64, 1, u32)`, twice) supplies the two ids the daemon
turns into the SIM-lock random pattern; it is not on the boot path.

### E2. The boot data it sets, measured

The daemon prints what it computes, so one boot answers the question:

    ccci_mdinit: read nvram ready mode len=1, mode=1, err=0
    ccci_mdinit: read boot mode struct len = 16
    ccci_mdinit: boot mode size = 3, tag = 1090521090, bootMode = 0
    ccci_mdinit: set md boot data:mdl=0 sbp=0 dbg_dump=-1 bootMode=0
    [ccci1/fsm]MD start ioctl called by ccci_mdinit

On this board the four words are `mdlog_mode=0`, `sbp_code=0`,
`dbg_dump=MD_DBG_DUMP_INVALID (0xffffffff)` and `boot_mode=0`.
`v5mdboot` defaults to exactly these and exposes each one as a flag.

### E3. The monitor node is the modem's owner

`/dev/ccci_monitor` is single-opener (`-EBUSY` on a second open,
`ccci_fsm_monitor.c:23-24`) and **its release path stops the modem**:

    ccci_fsm_monitor.c:35-52
      static int dev_char_close(struct inode *inode, struct file *file) {
          atomic_dec(&monitor_ctl->usage_cnt);
          ...
          ret = force_md_stop(monitor_ctl);

Measured twice on 2026-11-12: when the process holding the node exits, the
kernel logs `monitor close` and then `force_md_stop`, and the modem powers
off (`md_state 4 -> 7 -> 1`). That is why the vendor daemon never exits. A
bootstrap that returns at `md1:4` therefore switches the modem off, so holding
the node is part of the job, not a convenience: `v5mdboot` stays in the
foreground as the owner and releases the node only on a signal.

### E4. The kernel gates the start on a process name

    fsm/ccci_fsm_ioctl.c:525-541
      case CCCI_IOC_DO_START_MD:
      #if defined(CONFIG_MTK_ECCI_NO_MDINIT)
          ret = fsm_append_command(ctl, CCCI_COMMAND_START, 0);
      #else
          if (strncmp(current->comm, VALID_USER /* "ccci_mdinit" */,
                      strlen(VALID_USER)) == 0) { ... start ... }
          else { CCCI_ERROR_LOG(..., "drop invalid user:%s call MD start ioctl\n"); }
      #endif

`CONFIG_MTK_ECCI_NO_MDINIT` is not set in the V5 kernel configuration, so the
check is live, and the `else` branch still returns 0: a caller that is not
named right sees success and gets no start. `v5mdboot` therefore issues this
one ioctl inside a window where its own `comm` is `ccci_mdinit` and restores
it immediately after (`--no-comm-gate` drops the window for a kernel where the
check is gone). Measured working: the kernel logs `MD start ioctl called by
ccci_mdinit` for a process whose binary, argv and log line all say
`v5mdboot`.

Removing that check is kernel work, not userspace work, and is the right end
state: a file-permission check on `/dev/ccci_monitor` is a stronger claim than
a `current->comm` string. It is an open item rather than part of this change
because it needs a p25 build and flash of its own.

### E5. A runtime restart is not a valid oracle

Two measured attempts on 2026-11-12, both starting from a force-stopped modem
(`md1:1`), with `ccci_fsd` restarted and the NVRAM marker present:

| Attempt | Driver | Sequence | Outcome |
|---|---|---|---|
| 1 | vendor `ccci_mdinit`, after ours timed out | `1 -> 2` | stalls at 2; the FSM completes the start with `-1` ~55 s later |
| 2 | ours | `1 -> 2` | stalls at 2; same `-1` at the timeout |

The vendor daemon stalls exactly the same way, so the restart path is the
defect, not the replacement. The cold boot is the only valid oracle:

    [    7.642207] md_state change from 0 to 2
    [    8.052473] md_state change from 2 to 3
    [    9.282509] md_state change from 3 to 4

1.6 s from MD power-on to ready, either driver, from a cold start. A failed
attempt also wedges the FSM: the next `DO_START_MD` is queued (`command 1 is
appended 0`) and never processed, so each experiment costs a reboot. This is
the same shape as the rule already recorded in [p5-modem](p5-modem.md): every
`md1:5` is a reboot.

### E6. What is still unaccounted for

- **CCB users - CONFIRMED as the md1:5 root cause, now implemented.** The
  vendor daemon calls `cci_ccb_init_users()` (libccci) immediately before
  `DO_START_MD` and `cci_ccb_check_users()` after (a stub returning 0).
  That library writes the AP user table into the CCCI shared-memory control
  block (`port/port_smem.c`), which is what the MD's file and RPC channels
  read. Without it every boot from the evening of 2026-11-12 ended at
  `md1:5` (`ccci_shm_bm.c:602`) - across rootfs versions, cold and warm
  boots, restored NVRAM and a wiped protect_s; with it (commit f015253,
  `src/lg6151m-mdboot/ccb.c`) alpha.16.dev.10 reaches `md1:4` at 9 s and the
  data call passes ([round 24](ccci-rpcd-fsd.md)). The check call needs no
  counterpart: it is a stub in the vendor binary.
- **Battery-info monitor - implemented 2026-11-13 (8f76a71).** The vendor
  event loop (`read(fd, buf, 16)` dispatch, annot-ccci_mdinit.txt
  00402bdc..00402f40) is now reproduced in `src/lg6151m-mdboot/monitor.{h,c}` and
  wired into v5mdboot's hold loop: force/flight stop (DO_STOP_MD with the
  md-type arg vs 1), force/flight start and reset (re-run the start sequence
  without CCB re-registration), exception (flag; recovery arrives via the
  stop/start messages), battery 0x4315 (the kernel handler sources the
  voltage itself, ccci_fsm_ioctl.c:97-101), store-md-type 0x4321 with the
  vendor's zero-arg quirk plus `/data/ccci_cfg/md_type` persistence, and the
  SIM-lock pattern from /dev/devmap (rev16 per halfword, two byte swaps,
  xor - hand-vector tested). Every event re-acquires the wake lock and
  ensures cci_fsd runs (exact argv[0] match, spawn `ccci_fsd 0 0 100`).
  Not reproduced: the vendor's internal state predicates (401f28/401e3c)
  before stop/restart - the ioctls' effects are identical, the waits are
  not. No monitor message has ever fired on an observed boot, so the loop's
  device exercise is still open.
- **Wake lock.** The daemon acquires `/sys/power/wake_lock` at startup (and
  again on monitor events) and never releases it; `nvram_daemon` does the
  same. V5 takes no wake lock - inert while V5 never suspends, recorded so
  it is not rediscovered.
- **Time sync.** `/dev/ccci_ipc_5` does not exist on this board, so the vendor
  path fails at boot (`Open ipc port 2 fail`) and V5 loses nothing by
  dropping it.

### E7. The readiness gate, and what the owner's exit costs

Three measured facts, found the hard way on 2026-11-12:

1. **The ioctl state is not the @@md1:N@@ the system means.** While the FSM was
   at @@md1:2@@, @@3@@ and @@4@@, @@CCCI_IOC_GET_MD_STATE@@ reported 0, 1 and 2.
   A wait loop driven by the ioctl therefore times out on a *healthy* boot.
2. **The timeout used to close the owner node**, and that stops the modem: every
   boot reached @@md1:4@@ and then dropped to @@md1:1@@ at about 67 s
   (@@md_state 4 -> 7 -> 1@@).
3. **The vendor @@ccci_fsd@@ exits because of that stop, not before it.** Its
   own status thread prints @@md_state ... MD_STA_EV_STOP@@ and then signals
   itself (@@signal number=10@@). An earlier reading of the same line blamed the
   RPC responder; the ordering says otherwise.

Fix, in [v5mdboot](../../src/lg6151m-mdboot/lg6151m-mdboot.c): readiness is read from
@@/sys/kernel/ccci/boot@@, the ioctl is only logged, and a timeout keeps
holding the node instead of releasing it. Verified on alpha.16.dev.7: @@md1:4@@ at
35, 95 and 195 s, @@ping@@ 0% loss, @@mdboot.ready=1@@.

### E8. Result

Filled in from the cold-boot run of the image that carries `v5mdboot`; the
transcript is under (local workstation capture).

## E9. Audit corrections (2026-11-12, equivalence audit)

The [equivalence audit](vendor-replacement-equivalence.md) re-derived the
daemon's control flow from the disassembly and corrected this document in
three places:

1. **The marker gate is before the start, not after.** `402610` waits up to
   50 x 0.5 s for `/tmp/nvram_init` to read `1`, and only then sets boot
   data, sends runtime data, registers the CCB users and triggers
   `DO_START_MD`. When the 25 s expire it logs `Get nvram ready faild !!!`
   and **starts the modem anyway**. `v5mdboot` starts first and gates the
   declare on the marker instead - equivalent in the deployed chain (the
   script pre-writes the marker), a different standalone contract.
2. **The declare and the reload are first, not last** (see the corrected
   table rows above).
3. **The monitor read loop is a supervisor.** On an MD exception message
   the vendor stops the modem (`DO_STOP_MD`), restarts `ccci_fsd`, and
   re-runs the whole start sequence; battery and SIM-lock requests
   (`0x4315`, `0x432e`) are answered from the loop, and events re-acquire
   a `/sys/power/wake_lock` lock. `v5mdboot` holds the node but consumes
   no events - non-blocking for the kernel (a 16-slot queue, then drops),
   but the exception recovery is absent.

The audit also flagged one defect candidate in the replacement: on a
marker timeout `v5mdboot` **closes** the monitor, which runs
`force_md_stop()` - the same trap E7 paid for. The vendor never closes.

## Conclusion

- The bootstrap is small and fully readable: eleven ioctls, one marker file,
  one poll loop, one owner node. Nothing in it needs vendor code.
- Two of its properties are easy to miss and expensive to learn: the monitor
  node's release stops the modem, and the kernel identifies the starter by
  process name.
- The vendor's order is the specification (corrected by E9): monitor open,
  declare (disk scan), reload, MD type, **marker** (25 s, proceeds on
  timeout), boot data, runtime data, CCB users, start, poll (ioctl state 2),
  CCB check.
- A runtime restart cannot validate a change here. Only a cold boot can.

## Open items

1. Drop the `current->comm` gate in the kernel (p25 change) and retire
   `--comm-gate`.
2. ~~Reproduce the CCB user registration if the cold boot needs it.~~ Done:
   it was the md1:5 root cause (2026-11-13, f015253).
3. ~~Decide whether the battery-info monitor loop matters; measure before
   writing it.~~ Implemented 2026-11-13 (8f76a71); see E6. A device
   exercise of a real monitor message is still pending - none has fired on
   any observed boot.
4. ~~`v5mdboot`: a marker timeout closes the monitor and stops the modem
   (E9); it must keep holding instead.~~ Fixed in 6988df1, in-image since
   alpha.16.dev.10; the deliberate withhold boot is still to be run.
5. `ccci_fsd` and `ccci_rpcd_com` remain vendor; see
   [vendor-residual-and-replacement](vendor-residual-and-replacement.md).
