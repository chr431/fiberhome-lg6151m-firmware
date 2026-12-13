# Key custody: what must survive, and how it is rebuilt

> The decision behind this page is [ADR-0037](../adr/0037-key-custody.md): one
> trusted update key, no keyring, custody as one encrypted offline backup and a
> rehearsed reflash. This page is the operating design: key inventory, backup
> verification, and the loss/leak/rotation procedures.
>
> **Release signing is a separate identity**
> ([ADR-0058](../adr/0058-release-signing.md),
> [release-signing.md](release-signing.md)): `release_ed25519` signs
> `manifest.json` and annotated release tags (`v5-release-2026`).

## 1. Inventory

Every private key stays untracked under `_local/keys/` or offline. The public
trust roots (`openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub` and
`docs/reference/release_allowed_signers`) are tracked in git; no SSH login
keys are baked into tracked image files.

| asset | private half | public half pinned where | loss | leak |
|---|---|---|---|---|
| Update signing key (usign/ed25519) | `_local/keys/v5-update/update.key` | tracked: `openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub`, baked into every image; the bundle's verification root | no new signed bundles; recover from offline backup, else new key + image + reflash | attacker can sign an image the device accepts; floor blocks downgrade, not a malicious higher version; revoke by new key + image + reflash |
| Release signing key (SSH ed25519, V5) | `_local/keys/release_ed25519` (passphrase-protected) | tracked: `docs/reference/release_allowed_signers` (`release@v5`, `chr431@users.noreply.github.com`), fingerprint `SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk` | no new beta+ manifest or tag signatures; old releases still verify; recover from offline backup | can sign a beta+ manifest or tag; rotate by a new key, a signed notice and a re-cut |
| Release signing key (SSH ed25519, V6+, D8) | `_local/keys/lg6151m_release_ed25519` (passphrase-protected; minted before first V6 beta) | tracked: `docs/reference/release_allowed_signers` (`release@lg6151m`, namespace `lg6151m-release`) | no new V6 manifest or tag signatures; old releases still verify; recover from offline backup | can sign a V6 manifest or tag; rotate by a new key, a signed notice and a re-cut |
| Operator device login key (SSH) | operator's own SSH key | operator places public key at `/data/v5/etc/authorized_keys` (staged at boot by `v5ssh-keys`, or managed via GUI **SSH access**) | no SSH; replace on `/data` via serial console or GUI | root SSH to devices trusting that key; rotate on `/data` or via GUI |

Note on OTA key continuity: the device OTA `usign` keypair (`update.key` /
`update.pub`) continues uninterrupted across V5 (`release/5.0`) and V6 (`main`),
so V5 devices can verify and apply V6 signed bundles without re-flashing keys.

Tracked image trees must contain zero baked SSH login keys in git (`keycheck.py` enforces this in CI). A
**prod** image strips both paths during build; a local **dev** build may inject
workstation keys from `_local/keys/` before packing.

## 2. Encrypted backup custody

- Keep private signing halves (`_local/keys/v5-update/update.key`,
  `_local/keys/release_ed25519`, and `_local/keys/lg6151m_release_ed25519`
  once minted) in an AES-256 header-encrypted archive
  (`7z -mhe=on`, e.g. `_local/backup/<archive>.7z`) outside `_local/keys/`.
- Before cutting the first V6 beta/GA release, mint
  `_local/keys/lg6151m_release_ed25519` (passphrase-protected Ed25519), append
  `release@lg6151m namespaces="lg6151m-release"` to
  `docs/reference/release_allowed_signers`, refresh the encrypted backup
  archive, and run the restore drill below.
- Store the archive passphrase offline (never in git, never beside the archive)
  and verify header encryption and key pairing after any rotation.

## 3. The restore drill

Run on a clean workstation after rotating or restoring keys:

```bash
Z=<7z binary>
$Z t  <backup-archive.7z>               # integrity + passphrase
mkdir -p /tmp/restore && $Z x -o/tmp/restore <backup-archive.7z>
cd /tmp/restore/keys 2>/dev/null || cd /tmp/restore

# 1. verify the update key signs and the tracked public key verifies
echo msg > /tmp/m && usign -S -s v5-update/update.key -m /tmp/m -x /tmp/m.sig \
  && usign -V -p <repo>/rootfs/etc/v5/keys/update.pub -m /tmp/m -x /tmp/m.sig \
  && echo UPDATE_KEY_OK

# 2. verify local keys and archive encryption (on the signing workstation)
python3 <repo>/tools/check/keycheck.py --strict

rm -rf /tmp/restore /tmp/m /tmp/m.sig
```

[`keycheck.py`](../../tools/check/keycheck.py) runs Tier 1 checks in `make check`
(validates `update.pub`, verifies zero baked SSH login keys in `rootfs/`, and
scans all tracked files for private key material).

## 4. Loss, leak, rotation

**Lost (backup intact).** Restore the key from the encrypted backup, confirm
its fingerprint against the tracked public key, and continue. No image change,
no reflash.

**Lost (backup gone too).** The update path is down; the device still runs.
Generate a new update key, bake its public half into a new image, and reflash
over [lk-raw-shell](../runbooks/lk-raw-shell.md) /
[recovery](../runbooks/recovery.md) using the serial console.

**Leaked.** Treat every image signed after the suspected exposure as
untrusted. Generate a new key, bake it, and reflash every device - the floor
only refuses downgrades, so nothing else stops a higher malicious bundle.

**Rotation (no incident).** Same as a leak, on purpose: new key, new image,
reflash, new encrypted backup, updated fingerprints in the tracked public keys.
