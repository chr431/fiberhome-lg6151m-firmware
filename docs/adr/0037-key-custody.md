# ADR-0037: key custody is one encrypted archive, not a keyring

Status: **accepted 2026-11-21** (Lead; closes audit W12's custody half).

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 4 carries the repository governance, key custody included, over.

## Context

Audit W12 found the update chain's trust root - `_local/keys/v5-update/update.key`,
the private half of the key baked into every image at
`rootfs/etc/v5/keys/update.pub` - with no recorded custody, backup, rotation
or revocation anywhere. The same audit found the tag-signing key and the
device login keys in the same untracked directory, and noted that the charter's
"two-person review" for partition writes has no second person to hold it.

Two failure modes were separated before choosing a mechanism:

- **Loss**: the update path stops. The device keeps running; recovering means
  a new key, a new image and a reflash over the serial/LK path this project
  already uses for recovery.
- **Leak**: whoever holds the key can sign an image the device accepts. The
  anti-rollback floor refuses a downgrade but not a malicious higher version.
  Revoking the key requires an image or a keyring the device already trusts.

A keyring - several trusted public keys in the image, the next one rotating in
by a normal update - is the Debian/Fedora answer to the second mode (a new
keyring, signed by the old key, removes a compromised one). It was considered
and rejected here:

- the user base is a handful of technical people, not a fleet;
- every device has an attended recovery path (serial console, LK raw shell,
  p25/p26 write gates), so "reflash once" is an available operation, not a
  disaster;
- a keyring buys revocation-without-reflash, and that is the only thing it
  buys at this scale - at the cost of multi-key verification in `v5update`,
  per-key generation/expiry semantics, and a rotation ritual nothing else in
  the build needs.

The honest comparison is not "keyring versus nothing". It is "keyring plus its
ceremony" versus "one key, redundant custody, and a rehearsed reflash".

## Decision

1. **One trusted update key.** The image keeps a single public key at
   `rootfs/etc/v5/keys/update.pub`. Rotation and revocation are reflash
   operations (new key, new image, serial/LK recovery), not online updates.
2. **Custody is one encrypted archive of `_local/keys/`**, at
   `_local/backup/<archive>.7z`: 7-Zip AES-256 with the header encrypted
   (`-mhe=on`, so even the filenames are inside the cipher). The passphrase
   lives in a password manager and in the operator's memory - never beside the
   archive, never in the same account. Copies: a USB stick and two independent
   cloud providers (three copies, three failure domains).
3. **The archive is identified, not just stored.**
   [key-custody.md](../reference/key-custody.md) records its SHA-256, size and
   the date the operator's restore verification passed. Regenerating the
   archive (because a key changed) means a new digest and new copies.
4. **A restore drill is the acceptance.** An archive nobody has opened is a
   hope: the drill decrypts on a second machine and proves each private half
   by pairing it with its public half (usign sign/verify, `ssh-keygen -lf`).
5. **The gate is mechanical where it can be.**
   [`tools/check/keycheck.py`](../../tools/check/keycheck.py) runs in
   `make check`: it parses every baked public key, refuses tracked private key
   material, keeps the custody page naming every asset, and - when the
   workstation's keys are present - checks the pairing and that the archive is
   header-encrypted. `make keycheck-strict` additionally requires the local
   keys and the archive, for use before a release.

## Consequences

**What this buys.** A lost workstation no longer loses the project's ability to
sign: the archive restores it, and the drill proves the archive before the
emergency. A leaked key has a written, rehearsed path (new key, new image,
reflash), so the leak is an incident with a procedure instead of a dead end.

**What it deliberately does not buy.** No revocation without a reflash; no
rotation without a reflash; no defence against a compromised *workstation*
that also captures the passphrase. Those are the accepted costs of not running
a keyring, recorded here rather than discovered later.

**When to revisit.** A second maintainer, a user base we cannot ask to reflash,
or any commercial distribution. EU CRA (main obligations from 2027-12) and
ETSI EN 303 645 §5.3 make a secure-update mechanism - including revocation -
a legal requirement for products sold in the EU, and a keyring or a TUF-lite
root/targets split becomes the baseline then.

## What remains open (and is not hidden by this ADR)

- **The tag-signing key is also a device login key.** `v5_deploy_ed25519` and
  the agent key are both baked into `authorized_keys`, and
  `_local/work/sshlog.py` logs in with the deploy key. Separating "signs
  releases" from "logs into the box" is a small change with a lockout risk if
  done wrong; it is a separate decision.
- **`authorized_keys` carries no `from=` restriction.** Every baked key is
  root on any network that can reach the box's LAN side. Restricting the source
  is cheap security but breaks the operator's ability to change subnets; also
  a separate decision.
- **Two-person review had no second person.** The charter was amended on
  2026-11-21 to delete the requirement (section 10): the role table is a
  division of duties, not a headcount, and the safety of a critical write
  rests on the mechanical gates - device lock, pre-state, the four-fold p26
  gate, whole-partition read-back, the single-command drill/deploy shape -
  plus reproducible builds and signed tags.

## Alternatives considered and rejected

| option | why not now |
|---|---|
| keyring (Debian/Fedora pattern) | buys revocation without reflash only; reflash is available and the user base is tiny; adds multi-key semantics to `v5update` |
| TUF / Uptane roles | correct at fleet scale; for one signer and one device class it is ceremony without a threat it addresses |
| hardware token (YubiKey/Nitrokey) | the private key becomes non-exportable, but loss/backup then needs a second token and a PIN ceremony; the archive already covers loss, and a stolen token is a leak like a stolen laptop |
| dual-signing window | needs a second trusted key in the image - a keyring by another name |
