# ADR-0052: version names are the charter's ladder, in all three mirrors

> Status: **accepted 2026-12-03** by the Lead. The box enters beta when every
> functional must row is done ([charter](../charter.md) 5.1, PR #214); the
> update chain could not carry a beta. This ADR records the change ordered by
> the Lead and the image that carries it. It extends
> [ADR-0025](0025-update-chain.md)'s version order; nothing else in that ADR
> changes.

> V6 applicability: V6 decision pending - ADR-0061 settles the V6 version and update chain that replaces this grammar.

## Context

The charter (5.1) has named four stages since it was written:
`5.0.0-alpha.1`, `5.0.0-beta.1`, `5.0.0-rc.1`, `5.0.0`, with `.dev.M` for an
intermediate image (AGENTS.md section 5). The update chain never caught up.
Its grammar lives in three places, by design:

| mirror | where | who refuses |
|---|---|---|
| `ver_key` (awk) | [rootfs/usr/sbin/v5update](../../rootfs/usr/sbin/v5update) | the box, after the push |
| `parse_version` | [tools/build/update_bundle.py](../../tools/build/update_bundle.py) | the bundle build, before anything is signed |
| `ver_key` | [tools/devkit/deploy.py](../../tools/devkit/deploy.py) | the plan, before the push |

All three accepted one shape only, `x.y.z-alpha.N[.dev.M]`. The first
`5.0.0-beta.1` bundle would have been refused three times: by the tool that
builds it, by the deploy plan, and by the box. The ladder was in the charter
and in no code.

## Decision

1. **One grammar.** A version is `x.y.z`, `x.y.z-alpha.N`, `x.y.z-beta.N` or
   `x.y.z-rc.N`, each with an optional `.dev.M`. Nothing else is a version;
   the empty string is not one either (`ver_key ""` used to succeed with an
   empty key: awk on no input prints nothing and exits 0, while `ver_cmp`
   already refused an empty key and `commit` after a rollback did not).
2. **One order.** The sort key is `(major, minor, patch, stage, number, plain,
   dev)` with stage `alpha < beta < rc < none`, `plain` 1 without `.dev.M` and
   0 with it. So `alpha.99 < beta.1.dev.1 < beta.1 < rc.1 < 5.0.0`, a dev image
   sorts below its own number as before, and `5.0.0-rc.9 < 5.0.1-alpha.0`. The
   awk key is the fixed-width digit string it always was, compared as a string.
3. **One table.** [tests/unit/test_version_ladder.py](../../tests/unit/test_version_ladder.py)
   cuts `ver_key` out of the script, runs it under the host sh on one table
   of accepted and refused names, and holds both Python parsers to the same
   keys and the same refusals. It also runs the script's own `verify` on a
   beta dev image over an alpha floor and under a beta floor.
4. **deploy.py's advice follows the floor.** The refusal below the floor names
   one concrete name above it in the floor's own stage (it used to name the
   refused version's number plus one, which for a name far below the floor
   advised another name the box refuses).
5. **The change travels in an alpha-named image.** `5.0.0-alpha.43.dev.3`
   differs from the running `alpha.43.dev.2` in `/usr/sbin/v5update` only
   (`_local/flash-state.tsv`). The old grammar accepts it because
   it is alpha-named; from there the box judges beta and rc names.

## Consequences

- **An image older than `alpha.43.dev.3` cannot judge a beta floor.** It
  refuses a beta name in either direction, which is the safe way to be wrong:
  no pre-dev.3 image applies a beta bundle. But once a beta is *committed* the
  shared `/data/v5/update/state` says so, and such an image then refuses every
  bundle at all, because it cannot order the floor it reads. For the update
  chain that is a one-way door: after the first `beta.N` commit, a return to
  slot A's `alpha.43.dev.2` ends updates until a `dev.3` or later image is put
  back by the [drill](../runbooks/drill.md). The automatic trial return is not
  affected: it happens before `commit`, and the floor is not raised.
- **The first beta is deployed from `dev.3` or later**, never from a pre-dev.3
  image: the deploy plan and the bundle build accept the name, the box must
  too.
- [doccheck](../../tools/check/doccheck.py)'s device-claim check knows the
  whole ladder, plain release included. It matched alpha names only, and would
  have gone silent at the first beta.
- [v5check](../../tools/check/v5check.py)'s `SEMVER` (the `VERSION` file) already
  accepted the three stages and still does not accept `.dev.M`, which is right:
  `VERSION` names a release, never an intermediate.

## Alternatives

- **A real semver library.** BusyBox sh is the only parser the box guarantees,
  and the box is the one that refuses; the three mirrors stay, and the table
  is what keeps them one grammar.
- **Accept any `x.y.z-<word>.<N>` and order the words alphabetically.** That
  would rank `rc` below `beta`. The charter names three stages; the code names
  the same three.
