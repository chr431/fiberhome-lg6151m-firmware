# V5 maintenance: the accepted classes, the flow, and the end of support

> `release/5.0` is the frozen V5 snapshot: userspace, tools, tests and docs,
> self-consistent and maintained only through the classes accepted below -
> the three, plus the time-limited closeout exception that ends with `5.0.1`. This page owns the admission rules, the flow a fix takes, the
> forward-port rule and the end of support. Security reporting is
> [SECURITY.md](../../SECURITY.md); the pre-release gates are
> [the charter](../charter.md) 6.2; the GA marker is
> [5.0.0](../releases/v5.0.0.md).

## End of support

V5 is maintained until the **later** of two dates:

- six months after V6 GA (V6 is the next generation, developed on `main`), and
- **2027-06-30**, an absolute floor.

V6's GA date is not set, so the end date cannot be named today; 2027-06-30 is
the earliest it can be. After that date no fix is accepted and no V5 release
is cut.

## What is accepted after the freeze

Only three classes of change are accepted on `release/5.0`:

1. **A reproducible defect reported by a user.** The report carries the
   reproduction; a defect that cannot be reproduced is not in this class.
2. **A CVE rated High or above that affects a shipped component.** A Critical
   CVE gets a conclusion within 14 days.
3. **Breakage of the build or signing chain that prevents shipping a security
   fix.**

Features, refactors, routine dependency updates, documentation restyling and
anything that is not one of the three classes are declined. There is no
planned exception beyond the closeout window below: there is no bridge release
to V6, and the closeout release is `5.0.1` - the first release that ships a
final version identity over the GA payload, which is `5.0.0-beta.1`'s
([why](../releases/v5.0.0.md)).

## Closeout-support changes

While `5.0.1` is the open closeout release, two further classes are accepted
on `release/5.0`, and nothing else:

1. **A documentation correction without which the closeout cannot be cut by a
   runbook that is true.** What qualifies is measured against the tools: a
   step the tools refuse, or a command that no longer names what the tree
   carries. A restyle is not in this class.
2. **A test-hygiene fix that keeps the suite sound.** It changes no shipped
   byte; the defect is in the test's own harness or venue, and the script
   under test is untouched.

Each pull request in these classes names the closeout in its description.
The window closes when `5.0.1` is released; after it, the three classes
stand alone.

The changes this reading covers are the two corrections to
[release.md](../runbooks/release.md) that landed before this rule was written -
the flow rewritten as the tools do it, and the flags a boot-image release
passes - and the modem-window harness reap in `tests/unit/test_modem_up.py`.

## The flow

Fixes are developed on `release/5.0` itself, never cherry-picked from `main`.

1. Branch `fix/5.0.x-<topic>` off `release/5.0`.
2. Open a pull request into `release/5.0`. Its description names the class it
   belongs to (1, 2 or 3) and, for a reported defect, the reproduction.
3. The three CI jobs - `docs`, `check` and `contracts` - must pass. `ci.yml`
   runs them on every pull request and on every push to `release/*`
   ([the workflow](../../.github/workflows/ci.yml)).
4. Squash merge: one commit per fix on `release/5.0`.
5. A release is cut only when a fix ships: a build commit (`VERSION`,
   `CHANGELOG.md`, the release notes), the artifacts built from it, a release
   commit (the `VERSIONS.tsv` rows and `releases/<version>/`), then an
   annotated, SSH-signed tag on the release commit, then `v5check --release`
   on the tagged commit
   ([release.md](../runbooks/release.md), [the charter](../charter.md) 5.3,
   [ADR-0058](../adr/0058-release-signing.md)).

## Forward ports

If `main` has the same defect, a separate forward-port pull request is opened
there; the V5 fix and the forward port reference each other. A forward port is
its own pull request against `main`'s gates - it does not ride on the V5
change. After the freeze there is no automatic flow between `main` and
`release/5.0` in either direction.
