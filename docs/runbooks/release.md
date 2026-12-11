# Cutting a release: the directory, the signed tag and the gate of charter 5.3

> **Scope.** The order of the steps by which a version becomes a release under
> [the charter](../charter.md) 5.2 and 5.3: a signed tag whose tree carries
> `releases/<version>/` with the manifest, the checksum list and the SBOM, and
> whose message names the manifest's digest. The rule is the charter's; this
> page is only the procedure. It was not walked between `alpha.15` and
> `alpha.41` - the tags were made by hand and no directory was written - so the
> gate now reads the tag's own tree
> (the audit (pre-beta archive)). Who decides a
> release is charter 10: the Release manager and the Lead.

## 1. Preconditions

- The dev line's last image went on the box through the update chain, was
  audited, and **the operator accepted it**
  ([AGENTS](../../AGENTS.md) section 5: a release number is for an image a
  human confirmed stable).
- A clean tree on a short `release/<version>` branch off `release/5.0` (V5
  releases are cut there; `main` carries V6).
- The release key is present: `_local/keys/release_ed25519` beside its `.pub`
  ([release-signing.md](../reference/release-signing.md)); git signs with the
  private half and names the public one. The pre-beta tag key
  `v5_deploy_ed25519` is legacy and is not used for a new tag.
- The release's artifacts are on this workstation where
  [VERSIONS.tsv](../../VERSIONS.tsv) names them, if `--device-image` is used.

## 2. The build commit

A release is two pull requests on `release/5.0`, not one: a squash merge
creates a new commit, and the build has to name a commit that stays on the
branch. The first is the build commit.

It carries `VERSION`, the `## [<version>] - <date>` heading of
`CHANGELOG.md`, the release notes `docs/releases/v<version>.md` from
[the template](../templates/release.md) - changes, risks, rollback, known
issues, verification - and the index (`python3 tools/check/docindex.py
--write`). It does not carry the `VERSIONS.tsv` rows: those name the
artifacts' hashes, which do not exist until the build has run.

Before the build, and before the manifest: `make check`. Before a release also
the nightly tier (`python3 tools/test/v5t.py nightly`,
[test-discipline](../reference/test-discipline.md)) and
`make keycheck-strict` ([ADR-0037](../adr/0037-key-custody.md)).

Squash-merge it, then build from that commit on `release/5.0` with a clean
tree. The image records that commit's short sha in `/etc/v5-release`;
`release.py --commit` records the full one in the manifest.

## 3. The release commit

The second pull request is the release commit: the `VERSIONS.tsv` rows and
`releases/<version>/`, made after the build. `release.py` refuses a dirty
tree and reads the rows for `--device-image`, so on the unmerged branch:
commit the rows, run the tool on the clean tree, then fold the directory
into that commit.

```bash
git add VERSIONS.tsv && git commit -m "release(<version>): manifest, checksums and SBOM"
python3 tools/build/release.py --version <version> --kind "<one line>" \
    --notes "<one line>" --commit <the build commit> \
    --device-image <the release's rootfs, as VERSIONS.tsv names it> \
    --boot-unsigned <the unsigned boot payload> --flashable --sbom
git add releases/<version> && git commit --amend --no-edit
```

`--flashable` and `--boot-unsigned` are required when the release publishes a
signed boot image and its unsigned counterpart: the manifest then records
both, and without them it says `flashable: false` and carries no
`boot_unsigned_sha256`.

The amend is safe because the branch is not merged yet; the pull request
stays one commit, and its squash merge is the release commit.

`release.py` refuses a version that is not the tree's, a dirty tree, a missing
artifact, and - with `--device-image` - an image that is not registered for
this version or does not hash to its row. It signs `manifest.json` with the
release key and writes `manifest.json.sig`; a missing key, a missing signers
file or a signature that does not verify is a refusal. It writes
`releases/<version>/` (`SHA256SUMS`, `manifest.json`, `manifest.json.sig`,
`sbom.spdx.json`) and nothing else. The
manifest's `commit` is the commit the image was built from, which is not the
commit that holds the manifest: a manifest cannot contain the hash of a commit
that contains it.

`--sbom` writes the SBOM the release publishes:
`tools/build/sbom.py --created` takes `SOURCE_DATE_EPOCH` when it is set, so
export it as the build commit's time to publish the same document the image
records (`git show -s --format=%ct <build commit>`). Without it the stamp is
the wall clock and the released SBOM differs from the image's digest.

The four files go into the pull request. `v5check --release` reads them from
the tag's tree, so a manifest or its signature left uncommitted is a release
without one.

## 4. The tag

Squash-merge the pull request (one commit on a linear history, charter 5.4),
then on `release/5.0` at that commit:

```bash
python3 tools/build/release.py --version <version> --tag-only
git push origin v<version>
python3 tools/check/v5check.py --release     # make release-check
python3 tools/check/v5check.py --tag-audit
```

`--tag-only` needs a clean tree, an existing manifest and its valid signature;
it makes the annotated, SSH-signed tag with `manifest sha256 <digest>` in its
message, and it puts the tag on `HEAD`. So run it at the release commit: the
tag sits on `release/5.0`'s squash commit, not on the build commit. Verify it
with
`git -c gpg.ssh.allowedSignersFile=docs/reference/release_allowed_signers tag -v
v<version>`.

## 5. What the gate reads

`v5check --release` fails unless the tree is clean, `HEAD` is tagged
`v<VERSION>`, and **every** release in VERSIONS.tsv that is neither
pre-charter nor pre-manifest has:

- an annotated, signed tag;
- `releases/<version>/manifest.json`, `manifest.json.sig`, `SHA256SUMS` and
  `sbom.spdx.json` in the tag's tree;
- a manifest that names its own version and the digest of its `SHA256SUMS`;
- every artifact the manifest hashes, in the tag's tree, hashing to it;
- a tag message that names the manifest's digest;
- for beta and later, a manifest signature that verifies against
  `docs/reference/release_allowed_signers` (ADR-0058).

It compares `HEAD` with the tags (`git tag --points-at HEAD`); it does not
compare the manifest's `commit` field with `HEAD`. The tag names the release
commit, the manifest names the build commit, and both are right.

## Abort conditions

- `release.py` exits 2: on a missing or wrong input nothing is written. A
  failed signature comes after `SHA256SUMS`, `manifest.json` and
  `sbom.spdx.json` were written, so it leaves `releases/<version>/` without
  `manifest.json.sig`. Fix what it named and rerun; the rerun overwrites them.
- `v5check --release` fails after the tag was pushed: the tag names a commit
  that is not a release. Do not move it silently; a moved ref is a rewritten
  release (the tag audit's argument). Cut the next version instead, and
  record why.

## Evidence

`python3 tools/check/v5check.py --tag-audit` is the record: every ledger
release as signed with its directory, grandfathered, or an enforced gap.
