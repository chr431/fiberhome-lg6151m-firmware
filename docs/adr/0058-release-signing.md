# ADR-0058: release signing is a separate SSH identity; the device update key is not a download key

> Status: **accepted 2026-12-08** by the Lead. This ADR decides the signatures on
> published releases; the operating design, key inventory and verification
> commands are [release-signing.md](../reference/release-signing.md). The
> device-side update signature is [ADR-0025](0025-update-chain.md) and is not
> changed here. Key custody remains [ADR-0037](0037-key-custody.md).

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 4 carries the repository governance, release signing included, over.

## Context

The beta release is the first one the project intends to publish. Until now
the repository's trust boundaries were private-workstation boundaries:

- the update key (`_local/keys/v5-update/update.key`, usign/ed25519) signs the
  `.v5u` bundle and its public half is baked into every image
  (`rootfs/etc/v5/keys/update.pub`); `v5update` verifies it on the box and the
  floor refuses a downgrade ([ADR-0025](0025-update-chain.md));
- the tag key (`_local/keys/v5_deploy_ed25519`, SSH ed25519) signs release
  tags, and is also baked into `rootfs/etc/dropbear/authorized_keys` and
  `rootfs/root/.ssh/authorized_keys` - the audit recorded that dual use as an
  accepted open item ([ADR-0037](0037-key-custody.md) "what remains open");
- there is no published release key, no `allowed_signers`, and no command a
  user can run to verify a download. `git tag -v` on this workstation fails
  for want of a signers file.

Publishing images changes the object being protected. A download is verified
by a person on a PC, not by `v5update` on the box. The person needs one
identity, one signature and one command; the device needs its OTA root to stay
exactly where it is. The two are different trust domains and must not share a
key:

- if the update key leaks, an attacker can sign a bundle every device accepts;
  the anti-rollback floor stops a downgrade, not a malicious higher version;
- if a download key leaks, an attacker can sign a rootfs a user flashes by
  hand; the device does not verify p26 on a raw write, so the download
  signature is the only gate on that path;
- if one key does both, either compromise is both compromises.

The tooling constraint is concrete: `gpg` is not installed on the build
workstation (a `git tag -v` fails with "cannot spawn gpg"), while `ssh-keygen`
is present, is used for the tags already, and its `-Y sign` / `-Y verify`
file-signing path works on this machine. A public verifier must not require a
tool the project itself cannot run.

## Decision

1. **Three roles, three keys, no sharing.**
   - **Device OTA root**: the existing usign/ed25519 update key. Baked into
     the image; signs the `.v5u` manifest; unchanged by this ADR.
   - **Release identity**: a new SSH ed25519 key, `release_ed25519`, generated
     offline, passphrase-protected, never baked into an image. It signs both
     the annotated `v*` tag (Git SSH signing) and the release manifest
     (`ssh-keygen -Y sign`, namespace `v5-release`).
   - **Device login**: the user's own key. A published image carries no
     project login key; the operator key currently baked into the image is
     removed before the first public image (a precondition of this ADR, not a
     consequence of it).
2. **The signed root of a release is `manifest.json`, not `SHA256SUMS`.**
   `SHA256SUMS` is a checksum list over files that are in git; it cannot name
   the firmware images, which are outside git. `manifest.json` lists both the
   repository artifacts and the deploy artifacts (`deploy_artifacts`) and is
   where the provenance lives (`commit` today; `locks`, `sbom_sha256` and
   `floor` are added by this decision). The detached signature is
   `manifest.json.sig`, so one signature covers the image hashes and the build
   inputs that produced them.
3. **One release identity for tag and manifest.** The same `release_ed25519`
   signs the tag and `manifest.json`. A user learns one fingerprint and
   verifies both; there is no second key to explain or rotate.
4. **The public key is tracked, the private key is not.**
   `docs/reference/release_allowed_signers` carries the public key with two
   principals: `release@v5` for the manifest and the tagger's address for the
   tag (Git matches the tagger e-mail). The pre-beta tag key is listed as a
   legacy principal so the annotated pre-beta tags still verify; it is not
   used for new releases.
5. **The gate enforces the signature.**
   `tools/build/release.py` signs `manifest.json` and verifies the signature
   immediately; `tools/check/v5check.py --release` refuses a release whose
   manifest signature is missing or does not verify against the tracked
   signers file. `tools/verify_release.py` is the user-side verifier: it
   checks the signature, then hashes the downloaded images against
   `deploy_artifacts`.
6. **The device path is unchanged.** `update_bundle.py` keeps signing the
   `.v5u` manifest with usign; `v5update` keeps verifying it and the floor.
   The release signature is an additional, independent gate for the person
   who downloads the file, not a replacement for the device's gate.
7. **Publish only what may be redistributed.** The signature attests
   provenance, not a licence. `firmware.lock` marks the modem, bootloader,
   TEE and vendor data `redistributable: no`; those bytes stay out of a
   published release. The rootfs's WiFi firmware is upstream linux-firmware
   (`packages/p4-firmware-inventory.tsv`), which may be redistributed; the
   release checks the inventory before it signs.
8. **The MTK boot signature is a separate chain.** The release signature
   covers the boot image's hash; it does not make LK accept an image. The
   vendor SDK's RSA2048 test chain remains the p25 gate
   ([boot-image-signing.md](../reference/boot-image-signing.md)), and the
   `SBC_EN=0` precondition is stated in the release notes.

## Consequences

**Positive.**

- A user verifies one manifest with one command and gets the image hashes,
  the commit, the locks and the SBOM digest in one object.
- The device OTA root is not exposed to downloaders and is not rotated by a
  release; the release key can rotate without a reflash.
- The annotated pre-beta tags stay verifiable through the legacy principal;
  no history rewrite and no re-signing.
- No new tool: `ssh-keygen` is present on Windows, Linux and macOS, and the
  repository already uses it for tags. `gpg` is not required.
- The signature is offline-verifiable; no network, no key server, no
  certificate authority.

**Costs and risks.**

- Two private keys to custody (update and release), plus the per-user login
  key that is no longer the project's. The archive grows by one small key.
- A release key compromise lets an attacker sign a rootfs for raw flashing;
  the device's OTA gate still rejects a bundle unless the update key is also
  compromised. The separation limits the blast radius; it does not remove it.
- There is no online revocation. A compromised key is revoked by publishing a
  new key and a signed notice; a user who does not check the repository
  cannot be protected automatically. This is the price of an offline root.
- `ssh-keygen -Y verify` is a long command; `tools/verify_release.py` exists
  to make the user path one command.
- The release key must be generated offline and kept off the build host. A
  key left in `_local/keys/` on an online workstation weakens the scheme.
- The beta tag must be re-cut with the new key. The old alpha tags keep the
  old key and are marked legacy; they are not re-signed.

## Alternatives

| alternative | why not |
|---|---|
| **GPG** | `gpg` is absent on the build workstation; key management and verification UX are heavier than the problem; the project already signs tags with SSH. |
| **minisign / signify** | The best standalone file-signing UX, but a new tool the user must install; the project would have to ship or document a binary. Revisit as an optional second signature if users ask. |
| **usign for downloads** | It is the device's tool, not the user's; most users do not have it. Reusing the update key would also merge the OTA and download trust domains. |
| **cosign / Sigstore keyless** | Strong provenance and a transparency log, but it attests a CI identity; the image is built on a workstation with vendor inputs and a device in the loop. Revisit when the build moves into CI; it can be a second signature then. |
| **reuse the update key** | One key for OTA and downloads: a leak compromises both, and the update key is the higher-value target because it is baked into every device. |
| **reuse the device login key** | It is already baked into every image and grants root; adding release signing to it makes one leak both a device login and a release forgery. |
| **sign each artifact separately** | More signatures to distribute and verify; the manifest already binds every artifact, so one signature over it is sufficient. |

## Rollout

1. Generate `release_ed25519` offline; record its fingerprint in
   [release-signing.md](../reference/release-signing.md); add the public key
   to `release_allowed_signers` with the legacy tag key.
2. Add `manifest.json.sig` to `release.py` and the `v5check --release` gate;
   add `verify_release.py` and its refusal test.
3. Update [release.md](../runbooks/release.md) and
   [key-custody.md](../reference/key-custody.md); add the release key to the
   encrypted archive.
4. Remove the baked operator/login keys from the release rootfs (the
   precondition in decision 1).
5. Cut `5.0.0-beta.1` with the new key; leave the alpha tags on the legacy
   principal.
6. Publish the manifest, its signature, the SBOM and only the
   redistributable artifacts.

## Open items

- The key ceremony has not run as of this ADR; the fingerprint row in
  [release-signing.md](../reference/release-signing.md) is filled at
  generation, not before.
- No transparency log. The repository, the signed tag and the GitHub Release
  are the record; Rekor or a second keyless signature is a later addition.
- The boot image's distribution and the `SBC_EN=0` support boundary are
  decided in the release notes, not here.
- The removal of the baked login keys changes `keycheck.py`'s tier-1
  expectation and is tracked as its own change.
