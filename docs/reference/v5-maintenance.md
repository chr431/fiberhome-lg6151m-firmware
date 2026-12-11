# V5 maintenance: the three accepted classes, the flow, and the end of support

> `release/5.0` is the frozen V5 snapshot: userspace, tools, tests and docs,
> self-consistent and maintained only through the three classes accepted
> below. This page owns the admission rules, the flow a fix takes, the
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
planned exception: there is no bridge release to V6, and the closeout release
is `5.0.1` - the first release that ships a final version identity over the GA
payload, which is `5.0.0-beta.1`'s ([why](../releases/v5.0.0.md)).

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
