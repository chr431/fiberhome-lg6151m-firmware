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
- A clean tree on a short `release/<version>` branch off `main`.
- The release key is present: `_local/keys/release_ed25519` beside its `.pub`
  ([release-signing.md](../reference/release-signing.md)); git signs with the
  private half and names the public one. The pre-beta tag key
  `v5_deploy_ed25519` is legacy and is not used for a new tag.
- The release's artifacts are on this workstation where
  [VERSIONS.tsv](../../VERSIONS.tsv) names them. Each deploy row for a strict
  release records its exact size in the optional `bytes` column and a reviewed
  `redistributable=yes` in the optional column of the same name.

## 2. The cut

One commit carries `VERSION`, the `## [<version>] - <date>` heading of
`CHANGELOG.md`, the release notes `docs/releases/v<version>.md` from
[the template](../templates/release.md) - changes, risks, rollback, known
issues, verification - the VERSIONS.tsv rows of the artifacts, and the index
(`python3 tools/check/docindex.py --write`). Charter 5.2: all of it in the
same change.

Before the manifest: `make check`. Before a release also the nightly tier
(`python3 tools/test/lgt.py nightly`,
[test-discipline](../reference/test-discipline.md)) and
`make keycheck-strict` ([ADR-0037](../adr/0037-key-custody.md)).

## 3. The directory

```bash
python3 tools/build/release.py --version <version> --kind "<one line>" \
    --notes "<one line>" --commit <the commit the image was built from> \
    --boot <boot.img> --rootfs <rootfs.squashfs> --bundle <update.v5u> \
    --flashable --sbom
git add releases/<version>
git commit -m "release(<version>): manifest, checksums and SBOM"
```

`release.py` refuses a version that is not the tree's, a dirty tree, a missing
artifact, an image whose basename, kind, version, sha256 or byte count does not
uniquely match its `VERSIONS.tsv` row, an unregistered file, and any
`redistributable=no` or uncontrolled value. It writes `verified:true` only
for a row whose actual bytes were checked, and emits a matching
`verification` record. `--flashable` requires every registered V5 artifact
(boot, rootfs, bundle) to be present and verified. The builder always requires
`--sbom` and refuses a manifest with no deploy artifact. It signs
`manifest.json` with the release key and writes `manifest.json.sig`; a
missing key, a missing signers file or a signature that does not verify is a
refusal. It writes `releases/<version>/` (`SHA256SUMS`, `manifest.json`,
`manifest.json.sig`, `sbom.spdx.json`) and nothing else. The manifest
`schema` is strict `v5.release.v3`; the old v1/v2 schemas are accepted only
for exact recorded legacy manifest bytes. The manifest `commit` is the commit
the image was built from, which is not the commit that holds the manifest: a
manifest cannot contain the hash of a commit that contains it.

The four files go into the pull request. `repocheck --release` reads them from
the tag's tree, so a manifest or its signature left uncommitted is a release
without one.

## 4. The tag

Merge the pull request (a merge commit, charter 5.4), then on `main` at that
commit:

```bash
python3 tools/build/release.py --version <version> --tag-only
git push origin v<version>
python3 tools/check/repocheck.py --release     # make release-check
python3 tools/check/repocheck.py --tag-audit
```

`--tag-only` needs a clean tree, an existing manifest and its valid signature;
it makes the annotated, SSH-signed tag with `manifest sha256 <digest>` in its
message. The tag sits on `main`'s merge commit. Verify it with
`git -c gpg.ssh.allowedSignersFile=docs/reference/release_allowed_signers tag -v
v<version>`.

## 5. What the gate reads

`repocheck --release` fails unless the tree is clean, `HEAD` is tagged
`v<VERSION>`, and **every** release in VERSIONS.tsv that is neither
pre-charter nor pre-manifest has:

- an annotated, signed tag;
- `releases/<version>/manifest.json`, `manifest.json.sig`, `SHA256SUMS` and
  `sbom.spdx.json` in the tag's tree;
- a manifest that names its own version and the digest of its `SHA256SUMS`;
- every artifact the manifest hashes, in the tag's tree, hashing to it;
- `artifacts[]` and `deploy_artifacts[]` complete, unique, non-empty where
  required, with strict rows matching this version's `VERSIONS.tsv` rows by
  path basename, kind, source, target, sha256 and bytes;
- each `verified:true` deploy row carrying a matching verification record;
  `redistributable:yes` with no controlled `no` veto; and for
  `flashable:true`, all required kinds present and every deploy row verified;
- a tag message that names the manifest's digest;
- for beta and later, a manifest signature that verifies against
  `docs/reference/release_allowed_signers` (ADR-0058).

## Abort conditions

- `release.py` exits 2: nothing was written - fix what it named and rerun.
- `repocheck --release` fails after the tag was pushed: the tag names a commit
  that is not a release. Do not move it silently; a moved ref is a rewritten
  release (the tag audit's argument). Cut the next version instead, and
  record why.

## Evidence

`python3 tools/check/repocheck.py --tag-audit` is the record: every ledger
release as signed with its directory, grandfathered, or an enforced gap.
