# Release signing: the key, the manifest, and how a user verifies a download

> The decision is [ADR-0058](../adr/0058-release-signing.md). The device-side
> update signature is [ADR-0025](../adr/0025-update-chain.md); key custody is
> [key-custody.md](key-custody.md). This page is the operating design: the
> three roles, the signed object, the commands, the distribution boundary and
> the key lifecycle.

**Rollout status (2026-12-08).** The tooling is implemented: `release.py`
signs `manifest.json`, `repocheck --release` requires the signature for beta and
later, and `verify_release.py` is the user verifier. The `release_ed25519` key
was generated on 2026-12-08 (`v5-release-2026`,
`SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk`); its public half is in
`release_allowed_signers` for `release@v5` and the tagger principal, and its
private half is kept passphrase-protected offline/under `_local/keys/`.
`5.0.0-beta.1` is the first signed public release target.

## 1. Scope

This page covers the signature a person checks on a downloaded release. It
does not cover:

- the device's OTA signature: `v5update` verifies the `.v5u` manifest with the
  update key ([update.md](../runbooks/update.md));
- the MediaTek boot signature LK checks on p25
  ([boot-image-signing.md](boot-image-signing.md));
- reproducible builds. The rootfs is deterministic; the boot image is not
  bit-identical because the vendor signer salts RSA-PSS. The signature attests
  the artifact, and the recipe is published so a user can rebuild the rootfs
  and compare.

## 2. The trust chain

The release chain is one identity with two signatures over the same release:

```text
release_ed25519 (offline)
   |-- signs v* tag  -------------> tag object in git
   |-- signs manifest.json -------> manifest.json.sig
                                        |
                                        v
                                  manifest.json
                                   |-- commit, locks, SBOM digest, floor
                                   |-- artifacts[]        (files in git)
                                   |-- deploy_artifacts[] (rootfs, boot, .v5u)
                                        |
                                        v
                                  user hashes the downloaded files
```

The device has its own, separate chain:

```text
update.key (usign/ed25519, offline)
   `-- signs .v5u manifest ----> v5update on the box verifies it + floor
```

The two chains meet only at the artifact: the release signature covers the
`.v5u` file's hash, and the device verifies the `.v5u` manifest inside it.

## 3. Key inventory

| role | private half | public half | baked into an image? | tool |
|---|---|---|---|---|
| Device OTA root | `_local/keys/v5-update/update.key` | `rootfs/etc/v5/keys/update.pub` | yes | usign |
| Release identity | `_local/keys/release_ed25519` (passphrase-protected) + offline backup | `docs/reference/release_allowed_signers` | no | ssh-keygen |
| Device login | the user's own key | the user's device | no project key | ssh |

Current release identity:

| name | fingerprint | generated | custodian |
|---|---|---|---|
| `v5-release-2026` | `SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk` | 2026-12-08 | Lead (V5 `release@v5`, namespace `v5-release`) |
| `lg6151m-release-2026` | pending mint before V6 beta | V6+ (D8) | Lead (V6 `release@lg6151m`, namespace `lg6151m-release`) |

For V6 (`generation: "v6"`, strict schema `lg6151m.release.v2`), `release.py --generation v6`
defaults to `_local/keys/lg6151m_release_ed25519`, principal `release@lg6151m`,
and namespace `lg6151m-release`; `verify_release.py` auto-selects this
principal and namespace from the manifest while keeping the device OTA `usign`
root continuous across V5 and V6 ([key-custody.md](key-custody.md)).

The release key is Ed25519, passphrase-protected, and backed up in the
encrypted archive ([key-custody.md](key-custody.md)). It is never copied into
`rootfs/`. The private half is not on the build host's disk unencrypted; the
build host keeps the public half, the passphrase-protected working copy and the
archive. The offline-medium rule in section 9.1 remains the target for a
rotation.

## 4. What is signed

| object | signed by | why |
|---|---|---|
| `manifest.json` | `release_ed25519` | The authoritative record: version, commit, locks, SBOM digest, floor, `artifacts[]`, `deploy_artifacts[]` |
| `v*` tag | `release_ed25519` (Git SSH signing) | The tag names the release commit and the `SHA256SUMS` digest |
| `SHA256SUMS` | not directly; covered by the tag and by `manifest.json` | A convenience list over files in git; `manifest.json` names its digest |
| `.v5u` manifest | `update.key` (usign) | The device's own gate; unchanged |

`manifest.json.sig` is a detached SSH signature over the exact bytes of
`manifest.json`, namespace `v5-release`. The signature file is ASCII armored
and small.

## 5. Release directory and manifest

```text
releases/<version>/
  manifest.json
  manifest.json.sig
  SHA256SUMS
  sbom.spdx.json
```

`manifest.json` is written before it is signed. It carries the release key
fingerprint, so the signer and the reader agree on the identity without a
second file. `SHA256SUMS` covers `VERSION`, `CHANGELOG.md`, the release notes
and `sbom.spdx.json`; the strict builder always creates the SBOM. It cannot
name firmware images, which are outside git. The manifest binds `SHA256SUMS`
by `manifest_sha256`, binds the SBOM separately with `sbom_sha256`, and lists
the images in `deploy_artifacts[]`. The tag message names the same
`SHA256SUMS` digest, so tag and manifest converge on one value.

New releases use one of the strict schemas: `v5.release.v3` or
`lg6151m.release.v2`. The old `v5.release.v1`/`v2` and
`lg6151m.release.v1` schemas are legacy-only: the verifier and release gate
accept them only for the exact manifest bytes of the already-recorded signed
beta (currently `5.0.0-beta.1`). A new manifest cannot opt out by writing an
old schema.

| field | meaning |
|---|---|
| `schema` | `v5.release.v3` or `lg6151m.release.v2` |
| `version`, `tag`, `commit`, `created_at`, `kind`, `flashable` | identity |
| `release_key` | `{scheme, principal, namespace, fingerprint}` or `null` when unsigned |
| `manifest_sha256` | SHA-256 of `SHA256SUMS` |
| `artifacts[]` | `{path, bytes, sha256}` for files in git |
| `deploy_artifacts[]` | `{version, kind, target, path, bytes, sha256, source, redistributable, verified, observed_bytes}` for images, plus `verification` when verified is true |
| `locks` | SHA-256 of `sources.lock`, `firmware.lock`, `toolchain.lock` |
| `sbom_sha256` | SHA-256 of `sbom.spdx.json` |
| `floor` | the anti-rollback floor the bundle carries |
| `notes` | one line; history belongs in the release notes |

`deploy_artifacts[].path` is the artifact release basename, not a workstation
path. The local build path stays in `VERSIONS.tsv` and is not published.
Strict rows must match exactly one `VERSIONS.tsv` row for the version (kind,
source, target, path basename, sha256, bytes). The optional `bytes` and
`redistributable` columns in that owner file are mandatory for a strict
release; the builder never appends an unregistered file and never writes
`verified:true` just because a file exists. A checked row records
`verification: {method: sha256-bytes-against-registry-v1, result: match,
registry: VERSIONS.tsv, command: tools/build/release.py, sha256,
observed_bytes}` with values equal to that row. `redistributable` must be the
reviewed value `yes`; a matching `no` in `firmware.lock` (or the firmware
inventory) always vetoes it. `yes` is the only permitted value; `no`,
`unknown` or an empty column are release errors, not warnings.

Strict `flashable:true` also requires non-empty deploy rows of every kind
required for the generation (V5: boot/rootfs/bundle; V6:
boot/rootfs/sysupgrade), every one `verified:true`, and every registered row
present. A non-flashable manifest must say so explicitly; zero deploy rows
never passes as a flashable release.

## 6. Signing

Once, offline:

```bash
ssh-keygen -t ed25519 -a 100 -C "v5-release-2026" -f release_ed25519
ssh-keygen -lf release_ed25519.pub
```

Each release, after `release.py` writes `manifest.json`:

```bash
ssh-keygen -Y sign -f _local/keys/release_ed25519 -n v5-release \
  releases/<version>/manifest.json
ssh-keygen -Y verify -f docs/reference/release_allowed_signers \
  -I release@v5 -n v5-release \
  -s releases/<version>/manifest.json.sig < releases/<version>/manifest.json
```

`release.py` does the same in code: it reads the public key, writes the
fingerprint into the manifest, signs, verifies, and fails closed. The existing
`--signing-key` option names the private half; its default is
`_local/keys/release_ed25519`. The signature file is written next to the
manifest and committed with it.

The tag uses the same key:

```bash
git config gpg.format ssh
git config user.signingkey _local/keys/release_ed25519.pub
git config gpg.ssh.allowedSignersFile docs/reference/release_allowed_signers
git tag -s v<version> -m "v<version>: <kind>; manifest sha256 <digest>"
git tag -v v<version>
```

The tagger address is the principal Git matches; the manifest uses
`release@v5`. Both keys are in the same `release_allowed_signers` file, so one
downloaded file verifies both.

## 7. Verifying a download

The one command:

```bash
python3 tools/verify_release.py --dir <download-dir>
```

It:

1. reads `manifest.json`, `manifest.json.sig` and the tracked
   `release_allowed_signers`;
2. runs `ssh-keygen -Y verify` with principal `release@v5`, namespace
   `v5-release` (or the V6 principal and namespace selected by the schema);
3. validates strict schema types, required fields, safe unique paths,
   complete deploy kinds for `flashable:true`, verification records, and
   `redistributable:yes`;
4. checks `manifest_sha256` against the actual `SHA256SUMS`, every checksum
   row against `artifacts[]`, and `sbom_sha256` against the actual signed
   `sbom.spdx.json`;
5. hashes every `artifacts[]` and `deploy_artifacts[]` file and checks bytes;
6. reports both checked counts and the version, commit and signer identity.

The `--dir` must contain the complete download: the four metadata files and
every signed file by basename (`VERSION`, `CHANGELOG.md`, the release note,
SBOM and all deploy artifacts). `artifacts[].path` records the repository
path for provenance; the verifier reads the basename in the download folder.

Exit codes: 0 verified, 1 signature failure, 2 missing manifest, signature or
signers, or invalid manifest structure; 3 missing artifact or content/digest
mismatch.
Manual equivalent:

```bash
ssh-keygen -Y verify -f docs/reference/release_allowed_signers -I release@v5 \
  -n v5-release -s manifest.json.sig < manifest.json
# then hash each file and compare with deploy_artifacts in the manifest
```

Tag verification:

```bash
git -c gpg.ssh.allowedSignersFile=docs/reference/release_allowed_signers \
  tag -v v<version>
```

On Windows the OpenSSH client that ships with the OS has `ssh-keygen`; Git
Bash has it too. `verify_release.py` uses Python's `hashlib`, so `sha256sum` is
not required.

## 8. `release_allowed_signers`

Format: `principal [options] keytype key [comment]`.

```text
# release artifacts
release@v5 ssh-ed25519 AAAA... v5-release-2026

# release tags (beta+)
chr431@users.noreply.github.com ssh-ed25519 AAAA... v5-release-2026
```

- The manifest principal is `release@v5`.
- The tag principal is the tagger e-mail; Git matches it. If the tagger
  address changes, add the new principal; do not rewrite old tags.
- `valid-after` and `valid-before` options exist if a rotation needs a hard
  window. This project records dates in this page instead, because a mis-set
  window makes an old release unverifiable.
- The file holds public keys only. A private key in it is a leak; `leak_check`
  refuses a private-key header.
- The file is convenient, not the root of trust. A user who wants the
  strongest check compares the fingerprint in this page with the one in the
  release notes and the repository history; a compromised repository can swap
  both the key and the file.

## 9. Key lifecycle

### 9.1 Generation

Offline machine or a live USB. `ssh-keygen -t ed25519 -a 100`. Record:

- fingerprint (`ssh-keygen -lf`),
- date,
- custodian,
- archive digest after the backup is updated.

Recorded at the 2026-12-08 ceremony: `v5-release-2026`,
`SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk`, custodian Lead.

### 9.2 Custody

- Private half: `_local/keys/release_ed25519` on the signing host
  (passphrase-protected) and in offline encrypted backup; never baked and
  never committed.
- Public half: `docs/reference/release_allowed_signers` in git; fingerprint in
  this page, the README and the GitHub Release body.

### 9.3 Rotation

- Annual, or on suspicion.
- Generate a new key; add it to `release_allowed_signers` with the same
  principals; keep the old public key for old releases.
- Cut the next release with the new key; old releases remain verifiable.
- Record the effective date and fingerprint in section 3.

### 9.4 Revocation

- There is no online revocation. Publish a `REVOKED` section here, signed by
  the new key (and by the old key if it is still trusted), and remove the old
  key from the current signers file only after the notice is published.
- Keep a dated `release_allowed_signers` history (or an archive file) so old
  releases can still be verified; a revoked key verifies history, not new
  releases.
- For the device OTA root, revocation is a new image and a reflash
  ([key-custody.md](key-custody.md)); the release key cannot revoke it.

### 9.5 Compromise

- Treat every artifact signed after the suspected exposure as untrusted.
- Generate a new key, publish the notice, re-cut the latest release, and ask
  users to verify the new fingerprint out of band.
- If the update key is also suspected, the device path is a reflash; the two
  investigations are separate.

## 10. Distribution boundary

- **Only `redistributable: yes` artifacts leave the project.** `firmware.lock`
  marks the modem, bootloader, TEE and vendor data `no`; the rootfs's WiFi
  firmware is upstream linux-firmware
  (`packages/p4-firmware-inventory.tsv`). The release tool must refuse a
  deploy artifact whose row is `no`.
- **The rootfs must not carry a project login key.** A `prod` image removes
  `rootfs/etc/dropbear/authorized_keys` and `rootfs/root/.ssh/authorized_keys`;
  the operator places their own key at `/data/v5/etc/authorized_keys` and
  `v5ssh-keys` stages it into both `/etc/dropbear` and root's `~/.ssh` before
  dropbear starts (ADR-0058). A signed image that
  trusts the maintainer's key is a signed backdoor, not a release.
- **The boot image is MTK-signed for LK.** The release signature covers its
  hash; it does not replace the vendor chain. The `SBC_EN=0` / RP0103
  precondition is in the release notes.
- **Raw flash has no device gate.** A p26 written by `dd` or the LK raw shell
  is not verified by the device; the release signature is the only gate on
  that path. The `.v5u` update chain is the recommended path because
  `v5update` verifies the usign signature and the floor.

## 11. Failure modes

| symptom | cause | action |
|---|---|---|
| `ssh-keygen: no matching key found` | principal or key not in the signers file | check `-I`; the manifest principal is `release@v5` |
| `signature verification failed` | wrong namespace, tampered file, wrong key | re-download; check `-n v5-release`; compare the fingerprint |
| `Good signature` but hash mismatch | artifact replaced after signing | stop; the signature covers the manifest, not the image; the image hash is in the manifest |
| `git tag -v` says no signature | old tag, or missing `gpg.ssh.allowedSignersFile` | configure the file; old tags use the legacy principal |
| `verify_release.py` exits 2 | missing manifest/signature/signers or invalid schema/structure | download the complete release set; do not opt a new release into a legacy schema |

## 12. What the signature does not prove

- It does not prove the build machine was clean; it proves the holder of the
  key signed this manifest.
- It does not prove the vendor blobs are licensed for redistribution; the
  `redistributable` check does.
- It does not classify the release for export control. A binary carrying TLS or
  SSH may carry notification duties in some jurisdictions; record the
  classification before publishing.
- It does not prove LK will accept the boot image; the MTK chain does.
- It does not prove the rootfs is reproducible; the deterministic recipe and
  a rebuild do.
- It does not revoke a key online; the repository notice does.

## 13. Migration and rollout status

1. The current tag key `v5_deploy_ed25519` is also a device login key. It
   stays in `release_allowed_signers` as the legacy tag principal so the
   annotated pre-beta tags verify; it is not used for a new tag.
2. Generate `release_ed25519`; add it to the signers file; record the
   fingerprint.
3. Change `release.py`'s default `--signing-key` to the release key; add the
   manifest signature; add the `repocheck --release` check.
4. Re-cut `5.0.0-beta.1` with the new key. Do not re-sign the alpha tags.
5. Remove the baked login keys from the release rootfs before the first
   public image.

As of 2026-12-08 the tooling (step 3), the key ceremony (step 2) and the
prod keyless image (step 5) are done; step 4 (re-cut `5.0.0-beta.1` with the
new key) is next. The fingerprint table above carries the generated identity.

## 14. References

- [ADR-0058](../adr/0058-release-signing.md) - the decision.
- [ADR-0037](../adr/0037-key-custody.md) - key custody and the open items this
  design closes.
- [ADR-0025](../adr/0025-update-chain.md) - the device update signature.
- [key-custody.md](key-custody.md) - the archive and the restore drill.
- [release.md](../runbooks/release.md) - the release procedure.
- [boot-image-signing.md](boot-image-signing.md) - the MTK chain.
- [update.md](../runbooks/update.md) - the device-side update path.
