# The supervisor boot storm: two start points, dead supervision from second 4

## Question

Every boot logged a restart storm ~4 s in and ended it with
`restart_budget_exhausted` for v5logd, v5state and v5health - "supervisor
will not be asked again". The modem and network paths were unaffected, so
this hid in plain sight through the whole md1:5 investigation. What started
twice?

## Evidence

`/data/v5/incidents.tsv` on 2026-11-13 carried the storm on every boot with
an uptime clock under 5 s, every image era that had it: `restart_requested`
bouncing between instances until every budget was gone. The process table
showed the cause directly: two `v5super` processes, one with the full rc.d
argument list (PPid from S06v5super), one bare (inittab respawn), and two
complete sets of v5logd/v5state/v5health.

Root cause chain:

1. the image's `/etc/inittab` was a P2 table (`::respawn:/usr/sbin/v5super`)
   that entered through the untracked `_local/build/p2-rootfs-stage` base
   layer - `overlay_files()` never copied `etc/inittab`, so the tracked P1
   table in the repository never reached the image;
2. the tracked `S06v5super` also started a supervisor with the explicit
   socket arguments;
3. v5super's defaults equal those arguments, so both instances supervised
   the same manifest set; each judged the other's copies as duplicate
   instances (a health fault **by design**), and the restart war burned every
   budget within a second.

## Fix

- the P2 inittab is tracked (`rootfs/etc/inittab`) and `overlay_files()`
  copies it, so the base image can never resurrect its copy (00a94c1);
- S06v5super is gone - the supervisor has exactly one start point, the
  inittab respawn line; busybox init starts it after rcS completes;
- v5super performs the S05v5logd bootstrap-sink handover itself at startup
  (`v5_takeover_sink`: terminate the sink, bounded 3 s wait, consume the
  pidfile, unlink the sockets) - previously S06's job (00a94c1);
- layering cannot delete, so retired boot scripts are unlinked explicitly in
  `overlay_files()` (b24072c) - dropping S06 from the tree alone left the
  base's copy in the first dev.11 build.

Verified on alpha.16.dev.11 (2026-11-13): one bare `v5super` as an init
child, one set of services, zero storm entries in the boot's incidents
window.

## Lessons

- An image build that overlays must own **every** boot-chain file or the
  base layer decides it; "not copied" is not "not present".
- Deletion needs an explicit mechanism in a layered build; source-tree
  removal is invisible to the base layers.
- A supervisor's duplicate-instance detection is only a fault story when
  there is one supervisor; with two, the detection itself becomes the
  outage. The S05/S06 comments had the either/or rule right - what was
  missing was the build enforcing it.

## Open items

None.
