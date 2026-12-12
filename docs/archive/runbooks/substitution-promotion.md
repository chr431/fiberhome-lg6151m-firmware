# Promoting a proved component into the boot path
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/runbooks/substitution-promotion.md`; see [what `docs/archive/` means](../README.md).

> The procedure behind [protocol](../reference/substitution-protocol.md) section 5.
> Written before the first promotion and corrected by the first two: the
> responder's promotion on 2026-11-15 is the worked example, and every step below
> that says "measured" was measured that night
> ((local workstation capture)).

## 1. What a promotion is, and what it is not

A promotion changes **the default** a boot makes, not the result of one boot.
After it, a device that comes up came up because the replacement works, with no
role override anywhere on `/data`.

It is not:

- a cell that passed once - a cell is a measurement, a promotion is a default;
- a new version number - the first promotion lands in an intermediate
  (`<stage>.<next>.dev.<N>`) and the version waits for a stable confirmation
  ([AGENTS](../../../AGENTS.md) section 5);
- a reason to flash first - steps 1-3 run entirely from `/data`, and an image
  that is the only way back is not a promotion;
- **all-or-nothing.** The protocol proves one component at a time, so a role
  whose part three is open does not promote and does not block the other: on
  2026-11-15 the responder became the default while the file service stayed
  vendor (`V5_RPCD_IMPL=v5`, `V5_MDFS_IMPL=vendor`).

## 2. Preconditions

| Condition | How it is checked |
|---|---|
| The component is `proved`, all three parts | the verdict file from its hold, and section 2's rows in [the equivalence record](../../investigations/vendor-replacement-equivalence.md); the cell itself is [the cell runbook](substitution-cell.md) |
| The device boots slot A and the network is up | `cat /etc/v5-release`, `ip -4 addr show br-lan` |
| The role to promote is the only role changing | the other role's `V5_*_IMPL` names vendor |
| The device lock is held | `_local/device.lock` names this session |
| The rollback images are on `/data` | `rootfs-alpha.18.sq` and the previous `boot-g*.img` |
| The tree builds the binary the promotion will run | `tools/build/build_modem.sh` output, hashed |

## 3. Record the pre-state

One block, into `_local/evidence/<date>-substitution-promotion/pre-state.txt`.
Everything in it is compared again after the regression, so it is a list of
claims, not a look around:

```
cat /etc/v5-release
cat /data/v5/etc/modem.env
for p in /proc/[0-9]*; do readlink $p/exe; done | sort -u
cat /sys/kernel/ccci/boot
ip -4 addr show br-lan; ip route show default
sha256sum /data/v5/bin/v5mdfs /data/v5/bin/v5rpcd /usr/sbin/v5mdfs /usr/sbin/v5rpcd
```

The last line is the point: a staged binary whose hash differs from the image one
must be **named in the record**, not quietly left out. On 2026-11-15 the image's
`/usr/sbin/v5rpcd` (`8186b453…`) predated the commit that filled the port
header's length word (`86b3264`), so the promotion staged
`/data/v5/bin/v5rpcd` (`66bf9906…`) through `V5_RPCD=` and the next image is
rebuilt from the promoted commit. A promotion that names the binary it ran is
checkable; one that says "the image" while the image is older is not.

## 4. Step 1 - the default, in `/data`

[v5modem-up.sh](../../../src/lg6151m-modem/lg6151m-modem-up.sh) owns the decision. Its knobs, in
increasing precedence: the script's own per-role default, `V5_DAEMONS` (both
roles), `V5_RPCD_IMPL` / `V5_MDFS_IMPL` (one role each) - and anything that is
not exactly `v5` means vendor, so a typo falls back to the measured binary.

For one role, keep the other on vendor and name the binary:

```
cat > /data/v5/etc/modem.env <<'EOF'
V5_RPCD_IMPL=v5
V5_MDFS_IMPL=vendor
V5_RPCD=/data/v5/bin/v5rpcd
EOF
```

Then **boot cold**, from a restored start state. Not a "restart of the chain":

- `/etc/rc.d/S30modem` takes **no argument and has no `restart`** - it runs
  `timeout 120 /usr/sbin/v5modem-up.sh` once and returns. A warm swap means
  killing daemons by hand, and the file-service round of 2026-11-14 measured what
  a warm cell is worth: weaker than a cold one, and ambiguous when it stalls
  ([E35](../../investigations/ccci-rpcd-fsd.md)).
- A cold boot is also what the acceptance needs: the promoted binary has to take
  its role from the boot chain, not from an operator's shell.

The start state is restored before the boot and verified after the restore, so
the boot is comparable to the control boots:

```
for d in nvcfg nvdata protect_f protect_s; do rm -rf /mnt/vendor/$d/*; done
cd /mnt/vendor && tar -xpf /data/v5/state/s0/views.tar
fsd_bootdiff.py state --ssh root@192.168.9.1 --out S_after.tsv
fsd_bootdiff.py state --diff S0.tsv S_after.tsv     # must say: agree
# Then perform a 20-second physical power-cycle (unplug >= 20 s before reconnecting)
```

A quick (< 5 s) power blip is **not** enough here: a five-second cut left the board
dead twice on 2026-11-15, where a 20-second off window brought it up both times.

## 5. Step 2 - the hold

The hold is the acceptance ([protocol](../reference/substitution-protocol.md)
section 2 part 3); a single boot is not. Take it from the host, because the image
carries no python, and name the role's binary so the record says which one held:

```
python3 tools/devkit/cell_hold.py --ssh root@192.168.9.1 \
    --ssh-opt=-i --ssh-opt=_local/keys/v5-agent-ed25519 \
    --role v5rpcd=/data/v5/bin/v5rpcd \
    --role ccci_fsd=/data/v5/modem/ccci_fsd \
    --log /data/v5/logs/modem-up.log --log /data/v5/logs/v5rpcd.log \
    --dmesg --samples 20 --interval 60 \
    --out _local/evidence/<date>-substitution-promotion/hold-cold.tsv
```

Twenty samples sixty seconds apart is the protocol's minimum. Two holds, the
second across a reboot, is the stronger form; one cold hold in the promoted
configuration is the minimum this runbook accepts, and the 2026-11-15 promotion
took both forms of evidence (a cold hold, plus the 2026-11-13 hold in exactly the
configuration being promoted).

Rotate the logs first (`: > /data/v5/logs/modem-up.log`) **after** copying the
boot's own lines out: the tool counts every marker in the file, so a stale
`FAIL modem stuck` line from an earlier boot is a false failure - the tool
reports markers that *appear*, but the baseline is cleaner without them.

## 6. Step 3 - the whole-baseline regression

Promotion moves the baseline, so every component already in it is re-passed in
one boot ([protocol](../reference/substitution-protocol.md) section 5). The list
is the baseline itself, with the 2026-11-15 measurements as the worked row:

| Baseline member | Acceptance | 2026-11-15 |
|---|---|---|
| `v5mdboot` (T1) | `md1:4` reached, no `ccci_mdinit` in `/proc` | `md1:4`, no vendor bootstrap |
| `v5rpcd` (T2) | DRDI window `crc` equal to the recorded one, reply shapes unchanged | `crc=91250b18` |
| the promoted role's identity | `/proc/*/exe` names the binary the record names | `/data/v5/bin/v5rpcd` |
| the other role | unchanged, still the vendor binary | `/data/v5/modem/ccci_fsd` |
| modem data path | `ping 8.8.8.8` 0 % loss, DNS resolves, HTTP 200 | 0 % loss |
| network | `br-lan` up with the derived MAC; a client lease is the operator's row | `br-lan 192.168.9.1/24`, bearer `10.9.50.76/29` |
| WiFi | the AP MLD associates and carries the bearer | not re-measured tonight |
| boot control | `S98v5boot` cleared `TRY_A` (read back `01` -> `00`) | **not read back tonight** |
| the hold | `pass` | 20 samples 60 s apart, `md1:4` at every one |

One row failing is an **interaction**, and section 5 of the protocol says what to
do with it: bisect the baseline, do not weaken the signal, do not revert the
promotion on the strength of one boot.

## 7. Step 4 - into the image

Only after the regression: change the default in the script, not in `/data`.
Since 2026-11-15 the script defaults **each role on its own** - each role has
its own default and `V5_DAEMONS` still overrides both - because a pair default
cannot express "one role proved, one not". The pair the image ships is named
once in the script (`SHIPPED_RPCD`/`SHIPPED_MDFS`) and the per-role defaults,
the cell guard and the guard's revert all derive from it, so this step moves
that one line. Then the ordinary release path ([p1-build](p1-build.md)):

1. rebuild `v5mdfs`/`v5rpcd` from the promoted commit and record both hashes;
2. `<stage>.<next>.dev.<N>` image, `[Unreleased]` notes, no version bump;
3. `devput` the image to `/data`, flash p26 behind the four-fold gate with the
   read-back, software reboot - [vendor-slot-operations](../../runbooks/vendor-slot-operations.md);
4. `/etc/v5-release` on the device names that image, and
   `_local/flash-state.tsv` is updated in the same pull request;
5. the boot after that one clears `TRY_A`; a boot that does not is a failed
   promotion, and `/data` still holds the previous rootfs.

A promotion is not finished at step 3, and it is not finished at step 7 either:
the release note and the component's contract document carry the verdict, because
a reader in six months looks there and not at `/data`.

## 8. Rollback

In order, cheapest first:

1. `/data/v5/etc/modem.env` back to the previous role selection, cold boot;
2. the previous rootfs from `/data` (p26), which is why it is never deleted;
3. the previous boot image (p25), which needs the LK raw shell and is a partition
   write - [lk-raw-shell](../../runbooks/lk-raw-shell.md).

Never: rewrite `TRY_A` to force a slot, flash p39, or revert a promotion on the
strength of one failed boot with no logs read.

## 9. What the record must contain

Under `_local/evidence/<date>-substitution-promotion/`: the pre-state block, the
promotion boot's own words (`roles:` line, `/proc/*/exe`, `md1:N`, the DRDI
`crc`, the bearer, the ping), the hold TSV, the regression table with its per-row
command output, and the hashes of every binary the boot ran. The conclusions go
to [the equivalence record](../../investigations/vendor-replacement-equivalence.md)
and the component's contract document - an evidence file is never the deliverable
([AGENTS](../../../AGENTS.md) section 4, rule 9).
