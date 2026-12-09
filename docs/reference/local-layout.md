# The `_local/` layout: what lives where, and who owns it

> `_local/` is untracked by design (AGENTS §2): source trees, build output,
> evidence, secrets. Untracked is not unregistered - this page is the
> registry of what a new session will find there and which tracked fact
> owns each class. It records locations and owners, never values.

## Registered locations

| What | Where | The tracked fact that owns it |
|---|---|---|
| Agent SSH key, known_hosts | `_local/keys/<key>`, `_local/known_hosts` | [access.md](../access.md) §3-4 |
| Update signing key pair | `_local/keys/v5-update/update.key` + `.pub` | [ADR-0025](../adr/0025-update-chain.md) |
| **Key backup archive** | `_local/backup/<archive>.7z` | [ADR-0037](../adr/0037-key-custody.md) and [key-custody](key-custody.md): header-encrypted offline backup |
| **Release signing key pair** | `_local/keys/release_ed25519` + `.pub` | `tools/build/release.py` (`--signing-key` default); beta+ signed tags and `manifest.json.sig` |
| WiFi passphrase + PSK hex | `_local/secrets/wifi_passphrase.txt`, `_local/secrets/wifi_psk_V5-WiFi-2G.hex` | leak terms (`_local/leak_terms.txt`, gated by `leak_check`) |
| Local flash state | `_local/flash-state.tsv` | [ADR-0015](../adr/0015-image-provenance.md); per-workstation device slot state |
| GUI test password (rotated by `_local/verify-pages.py`) | `_local/secrets/gui-test-password.txt` | this page (moved from `_local/` root 2026-11-21: a password does not live in a scratch dir) |
| Device lock | `_local/device.lock*`, `device.lock.history.log` | [access.md](../access.md) §5 |
| External source trees | `_local/src/<name>` | [sources.lock](../../sources.lock) |
| Pinned source tarballs | `_local/sources/pins/` | [sources.lock](../../sources.lock) via `fetch_inputs.py --sources` |
| Onboarding baseline (base rootfs, signed p25) | `_local/baseline/` | [build-inputs](build-inputs.md); installed from the signed `releases/baseline/<id>/manifest.json` |
| Toolchains | `_local/toolchains/<name>` | [toolchain.lock](../../toolchain.lock) |
| Local firmware copies (staging) | `_local/firmware/` | [firmware.lock](../../firmware.lock) owns the *device* paths; local staging copies live only here |
| Build output (host tests, images, sysroot) | `_local/build/**` | consumed by `make p1-*`, `make image` ([image-build](../runbooks/image-build.md)), `build_services.sh`, `rootfs_release.py`; `_local/build/p1-g<N>/boot-g<N>.img` is what `deploy.py` derives from flash-state |
| Evidence | `_local/evidence/<date>-<topic>/` | AGENTS §4 rule 9; a raw log is never the deliverable |
| One-off scripts and drafts | `_local/*.py`, `_local/pr*.md` | unregistered on purpose: scratch. If a script earns a second use, it moves to `tools/` and gets a TOOLS.tsv row |

## Conventions worth keeping

- **Evidence directories are `<date>-<topic>/`** (AGENTS §4). Early
  directories predate the rule (`e1-20261111`, bare `wifi/`, `modem/`) and
  are left as history; new evidence follows the rule.
- **Passwords live in `_local/secrets/`, keys in `_local/keys/`**,
  never in `_local/` root - the root is scratch, and scratch gets copied,
  zipped and pasted without a second look. **`_local/keys/` is the backup
  unit** (2026-11-21): the agent key, the update pair and the tag-signing
  pair all sit there, so one encrypted archive covers every key whose loss
  would force a reflash or break release continuity. The archive itself
  lives **outside** the folder it archives (`_local/backup/`), so uploading
  a backup can never upload the live keys. The WiFi and GUI test
  passwords stay in `_local/secrets/` - both are recoverable or rotatable and
  do not belong in that archive.
- **`_local/vendor/` and `_local/tools/`** hold vendor-side analysis
  tooling and workstation helpers outside the registered tool set; treat
  their contents as personal scratch until they earn a `tools/` promotion.

*Written by the 2026-11-21 audit round (W17): git and the external world
were registered tightly, the workspace interior was archaeology.*
