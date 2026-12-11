# ADR-0055: an address control is a trial - it holds only when the operator confirms it

> Status: **accepted 2026-12-04** by the Lead. Its first user is the wired uplink's
> address ([ADR-0054](0054-uplink-plugin-is-a-script-on-a-link.md), accepted
> the same day); the box's own address is the next candidate. The mechanics
> are in [the link design](../reference/uplink-links-design.md), section 8.

> V6 applicability: V5 userspace only - historical for V6; the trial engine and its `/data` pending records live in `v5webd`/`v5uplink`.

## Context

[ADR-0030](../archive/adr/0030-control-plane.md) gave every control one engine: the
document is staged, checked by its owner, applied, and verified - and a
verify that disagrees restores the previous document before the answer is
sent. One control was left out on purpose: "the box's own address, its
netmask, the WAN static quad - a wrong value strands the LAN the operator is
reading the page through; it needs a session-survival design of its own".
The GUI roadmap kept it as the first candidate for the round after this one
([section 12](../archive/reference/gui-usability-roadmap.md)).

ADR-0054 puts the wired uplink's address beside its login on one page, so
the design is owed now. Four facts shape it:

1. **Verify cannot see a lock-out.** From the box's side the new address is
   correct: it is on the port, the route is up, the owner agrees. What broke
   is the path the operator came in by, and the box cannot measure that path.
2. **The path at risk is the one the operator came in by.** For the wired
   uplink the firewall today admits only DHCP on that port
   ([nft.json](../../configs/net/nft.json)), so an operator on the LAN loses
   no session: what a wrong address costs there is the uplink itself, and
   the path of anybody who reaches the box through it - a tunnel, a remote
   hand. For the box's own LAN address, this mechanism's second user, a
   changed address also signs the operator out, because the session cookie
   is bound to the host.
3. **`/run` is tmpfs.** A revert owed by a timer in RAM dies with the power.
   An unconfirmed change must not outlive a reboot - and whatever was
   rendered from the trial document must not outlive it either.
4. **The engine runs in forked jobs, and the serve loop is the liveness**
   ([ADR-0034](../archive/adr/0034-deferred-control-jobs.md)). An undo that ran inside the
   serve loop, or at start before the loop turned, would be stopped by the
   `web.serve` row as soon as it passed 15 s.

## Decision

**A control that can move where the operator reaches the box is applied as
a trial, and holds only when it is confirmed inside a window.**

1. **Which controls.** A domain declares itself tentative when its document
   can move the operator's own path to the box. The first is the `uplink`
   domain's address half: mode, address, prefix, gateway, DNS and MTU. A
   change that moves no address - the login half, and every other domain -
   is applied directly, as today. `DELETE` - back to the image default - is
   a trial too when the default moves the address.
2. **A trial always has a previous document.** The engine does what
   ADR-0030 does - stage, the owner's check, keep the previous document,
   apply, verify - and then, instead of committing, writes a **pending
   record beside the document on `/data`**: which keys are on trial, and
   where the previous document is kept. The answer says `tentative: true`
   and `confirm_by_s` (60); nothing says "saved". When the domain had no
   document, the engine first writes the baseline - what the box is doing
   today, written down - as the document, and the trial is the second step.
   A baseline changes nothing in force, and it is what the undo returns to.
3. **The window lives in the engine, the record on the disk.** The record
   holds no time. The engine's own poll closes the window; a record found at
   the engine's start is by definition unconfirmed. A clock that steps from
   1970 to the truth in the middle of a window therefore changes nothing.
4. **Confirmed.** `POST /api/v1/control/<domain>/confirm` with
   `{"keep":true}`. Over SSH, `v5uplink confirm` asks the engine on its
   control socket, and when the engine is not running it does by hand what
   the engine would have done. All of it is one operation: the record is
   renamed `.confirmed`, and the previous documents go with it. The engine
   writes the `confirmed` row when its poll finds the record so renamed,
   from a job - as every row of the ledger is written. A record found
   renamed is a confirmed trial, never an undo.
5. **Not confirmed.** When the window closes, or the confirm said
   `{"keep":false}`, the previous document is restored **and applied
   again**, and the audit row says `reverted`, `unconfirmed`. With no
   previous document beside the record, nothing is deleted: what is in
   place is rendered, and the row says why. Every undo is a forked job
   under ADR-0034, never a call in the serve loop. At start the engine
   binds and begins serving first, and dispatches the undo of a record it
   finds only from inside the loop: a restarted `v5webd` owes no old trial,
   and cannot wedge on one.
6. **A reboot inside the window undoes the trial.** The document's owner,
   at boot, restores the previous document, **renders again everything that
   is rendered from it**, and only then runs. An address nobody confirmed
   does not survive the power going out, in the document or in a file made
   from it. This rule is what makes the window more than a UI promise.
7. **The previous document**, not the image default, is what comes back:
   the operator returns to where they were, not to the factory.
8. **The page says what is happening**: a countdown, what will be undone,
   and two buttons - *keep these settings* and *undo now*. Before the change
   is sent, the page says what is at stake for this domain: an operator who
   reaches the box through this very uplink loses that path, and a wrong
   address costs the uplink until the window closes.
9. **SSH is unchanged.** A document edited by hand carries no pending record
   and applies directly: SSH remains the way out of any mistake
   ([gui-plane](../reference/gui-plane.md), section 7).
10. **While a trial is open, the domain takes no other write.** A `POST` or
    a `DELETE` that arrives with a pending record is refused, `409 pending`:
    a second apply would make the unconfirmed document the previous one.
    The operator confirms or undoes first.
11. **Secrets move with the document.** A password the trial changed is kept
    beside its file as it was, and goes back with the document; a password
    first created by the trial is recorded in the pending record and removed
    on undo.

## Consequences

- The control engine gains a pending record, a confirm route, a job kind
  for the undo and one for the recording, and a deadline on its poll; the
  audit ledger gains three words: `tentative`, `confirmed` and
  `unconfirmed`.
- The `uplink` domain's deadline becomes 45 s, the `wan` domain's: the
  address path may wait out a DHCP attempt.
- `S36wan` gains one bounded step at the top of its address path: undo a
  pending record, and render.
- The wired address joins the page, which the roadmap asked for first.
- The box's own LAN address can become a control with the same mechanism and
  no new design; it needs its owner's boot-side check and a sign-out of its
  own.
- An operator who tries a wrong address is outside for at most the window,
  and never past a reboot.

## Alternatives

- **Leave the address to SSH**, the status quo. It is safe, and it fails the
  aim: the login cannot sit beside static and DHCP in the page if static and
  DHCP are not there.
- **A confirm that lives only in the browser.** A closed tab, a phone that
  leaves the WiFi, a reboot - each strands the operator.
- **A detached `sleep`-and-revert script**, which is how OpenWrt's rollback
  works. It is killed with its daemon, it can run twice, and the ledger never
  hears of it.
- **A longer window.** It only makes the operator wait; the mechanism does
  not depend on the length.
- **Queue a second write behind the trial.** It would be checked against a
  document nobody has kept.

## What this does not decide

- The box's own address as a control: the same mechanism, in its own round.
- Whether any other domain becomes tentative.
