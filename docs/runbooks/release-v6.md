# Cutting a V6 release: build, CVE view, signed manifest, and tag

> **Scope.** The step-by-step operator procedure by which a V6 (`6.x`) build on
> `main` becomes a signed release under [the charter](../charter.md) sections
> 5.1–5.3. For frozen `5.0.x` releases on `release/5.0`, see
> [release.md](release.md).

## 1. Preconditions

- Stage entry criteria in [the charter](../charter.md) 5.1 and
  [checklist-state.tsv](../reference/checklist-state.tsv) are satisfied
  (`python3 tools/checklist/checklist.py check`).
- The release candidate image has been deployed to hardware via
  `tools/devkit/deploy.py --v6`, audited with `tools/devkit/boot_audit.py --v6`,
  and accepted by the operator.
- Clean working tree on a short-lived `release/<version>` branch off `main`.
- The V6 release signing key `_local/keys/lg6151m_release_ed25519` and its
  `.pub` (principal `release@lg6151m`, namespace `lg6151m-release`) are present
  on the workstation and recorded in
  [release_allowed_signers](../reference/release_allowed_signers).
- Staged V6 build outputs exist under `_local/work/v6-stage/` (or `out/`):
  `boot-v6.img`, `rootfs-v6.squashfs`, `lg6151m-v6-sysupgrade.tar`, and
  `v6-image-audit.json`.

## 2. Build, Audit, and CVE View

1. Build and audit the V6 image deterministically:

```bash
bash openwrt/scripts/v6_build_fast.sh --all
python3 tools/build/v6_image_audit.py --out out/v6-image-audit.json
```

2. Generate and verify the V6 image-package CVE view and run the CVE gate:

```bash
python3 tools/build/v6_cve_view.py --audit out/v6-image-audit.json --out out/v6-cve-view.tsv
python3 tools/check/cvecheck.py --v6-view out/v6-cve-view.tsv
```

3. Run all repository gates before cutting the release commit:

```bash
make check
python3 tools/test/lgt.py contracts
python3 tools/test/lgt.py nightly
python3 tools/check/keycheck.py --strict
```

## 3. Release Commit and `releases/<version>/`

Update `VERSION`, `CHANGELOG.md` (`## [<version>] - <date>`),
`VERSIONS.tsv`, `docs/releases/v<version>.md`, and `docs/README.md`
(`python3 tools/check/docindex.py --write`) in the release-prep commit.
The `VERSIONS.tsv` rows for this version carry the three V6 deploy artifacts
(`boot`, `rootfs`, `sysupgrade`), their sha256 and exact byte count in the
optional `bytes` column, and the reviewed `redistributable=yes` value in
`VERSIONS.tsv`. A reviewed `firmware.lock` `no` row vetoes release even if
that column says yes.

Then generate and sign `releases/<version>/` (`manifest.json`,
`manifest.json.sig`, `SHA256SUMS`, `sbom.spdx.json`):

```bash
python3 tools/build/release.py --generation v6 --version <version> \
    --kind "<one line>" --notes "<one line>" \
    --commit <commit-the-image-was-built-from> \
    --audit out/v6-image-audit.json \
    --boot _local/work/v6-stage/boot-v6.img \
    --rootfs _local/work/v6-stage/rootfs-v6.squashfs \
    --sysupgrade _local/work/v6-stage/lg6151m-v6-sysupgrade.tar \
    --flashable --sbom
git add releases/<version>
git commit -m "release(<version>): V6 manifest, checksums and SBOM"
```

`release.py --generation v6` emits strict `schema: lg6151m.release.v2` with
`v6_identity` (`base_tree_pin`, `feeds_lock_sha256`, `kernel_config_sha256`),
runs `tools/build/sbom.py --v6-audit` to populate SPDX packages/licenses from
`v6-image-audit.json`, hashes `SHA256SUMS`, and signs `manifest.json` with
`release@lg6151m` / `lg6151m-release`. Each image is checked against its
unique `VERSIONS.tsv` row before a `verified:true` record is written.
`--flashable` is refused unless every registered deploy row is verified and
all three V6 kinds are present. `--sbom` is mandatory for strict manifests.

## 4. Merge, Tag, and Verify

1. Open the PR to `main`, wait for CI (`check`, `contracts`, `docs`) to pass,
   and squash-merge to `main` (charter 5.4).
2. On `main` at the squash-merged commit, create and push the signed tag, then
   run the release gate and independent verifier:

```bash
git checkout main && git pull --ff-only
python3 tools/build/release.py --generation v6 --version <version> --tag-only
git push origin v<version>
python3 tools/check/repocheck.py --release --generation v6

# Assemble the flat download set that a user receives, then verify every row.
verify_dir=$(mktemp -d)
cp releases/<version>/manifest.json releases/<version>/manifest.json.sig \
   releases/<version>/SHA256SUMS releases/<version>/sbom.spdx.json "$verify_dir/"
cp VERSION CHANGELOG.md "docs/releases/v<version>.md" "$verify_dir/"
cp _local/work/v6-stage/boot-v6.img \
   _local/work/v6-stage/rootfs-v6.squashfs \
   _local/work/v6-stage/lg6151m-v6-sysupgrade.tar "$verify_dir/"
python3 tools/verify_release.py --dir "$verify_dir"
rm -rf "$verify_dir"
```

3. Upload every signed artifact the manifest names to the GitHub Release attached
   to `v<version>`: the three binary artifacts plus the signed text artifacts
   (`VERSION`, `CHANGELOG.md`, release notes and SBOM) so a user can put one
   complete download set in a directory and run `verify_release.py` on it.
   Never commit binary artifacts into git.
