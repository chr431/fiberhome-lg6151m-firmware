# Legal and License Review (P0.6b)

> An engineering review, not legal advice. A qualified reviewer must confirm the
> conclusions before any public binary release. Initial review baseline:
> `c21dae1` (2026-12-08, 983 tracked files); reconciled on 2026-12-09 for the
> 24-row `sources.lock`, `LICENSES/` bundle, and onboarding baseline metadata.

## 0. Verdict

**The public repository contains no non-redistributable content.** Every tracked
file is text written for this project, or a source-level input whose licence
permits redistribution. The vendor material the firmware needs is present only
as names, sizes and SHA-256 in [firmware.lock](../../firmware.lock) and
[binary-inventory.tsv](binary-inventory.tsv).

| Question | Answer |
|---|---|
| Vendor firmware, bootloader, modem or WiFi blobs in git? | **No** - 37 rows in `firmware.lock`, all `redistributable=no`, hashes only |
| Vendor userspace binaries or libraries? | **No** - 270 inventory rows, metadata only; B2 is 0 since [ADR-0053](../adr/0053-modem-vendor-exception-ends.md) |
| Vendor SDK, signing tool or private keys? | **No** - they live in the pinned upstream tarball, not here (P1-3) |
| Credentials, private keys or baked SSH login keys? | **No** - `keycheck` tier 1; every account in `shadow` is locked |
| Personal data (MAC, IMEI, serial, real name)? | **No** - `leak_check --history` clean; the author identity is a GitHub noreply address |
| Third-party documents or datasheets? | **No** - hardware pages are reverse-engineering notes, not copies |
| Binary files at all? | **No** - `file --mime-type` reports text for every tracked path |
| Non-MIT source in the tree? | **Yes, three places, all redistributable**: 22 patch files (GPL-2.0), the board DTS (GPL-2.0-or-later OR MIT), four PMIC modules (GPL-2.0) |

The answer separates two questions that the word "release" hides:

- **Source publication: clear.** P1-1, P1-2 and the P1-3 record split are
  closed. None of them required removing content or withdrawing the repository.
- **Binary release: no legal blocker remains.** The notice bundle ships in the
  image, the signer is independent, and dropbear is built from a pinned
  release. The accepted risks are recorded in section 10.

## 1. Scope and method

This review covers what git tracks, what git history once held, and the build
inputs the locks name. It does not cover patent freedom-to-operate, export
classification, radio certification, or the law of any particular jurisdiction.

| Check | Command / source | Result |
|---|---|---|
| Tracked inventory | `git ls-files`, `git rev-list --objects --all` | 983 files, largest 290,975 B, no binary blob in history |
| File types | `git ls-files -z \| xargs -0 file --mime-type` | 100% `text/*` |
| Secrets and private terms | `tools/check/leak_check.py --history` | OK (5 private terms, generic patterns) |
| Key custody | `tools/check/keycheck.py` | tier 1 OK: 983 files, 0 private keys, 0 baked login keys |
| Licence labels | `git grep SPDX-License-Identifier` | 6 tags: 4x GPL-2.0, 1x GPL-2.0-or-later OR MIT, 1x ISC (a test fixture) |
| Build inputs | `sources.lock` (26 rows), `toolchain.lock`, `firmware.lock` (37 rows) | see sections 2-4 |
| SBOM | `make sbom` -> `out/sbom.spdx.json` | 26 packages, all from `sources.lock` |

## 2. License posture by tier

| Tier | What it is | Licence | In this repository? |
|---|---|---|---|
| Original V5 code | `src/`, `tools/`, `rootfs/`, docs, tests | MIT ([LICENSE](../../LICENSE)) | yes, source |
| Board DTS | `board/lg6151m/mt6990-fiberhome-lg6151m.dts` | `GPL-2.0-or-later OR MIT` (SPDX line 17) | yes, source |
| Kernel patches | `patches/kernel/` (21); `patches/wifi/` (1, retired - see `patches/README.md`) | GPL-2.0 by derivation; directory rule in `patches/README.md` (P1-1 closed) | yes, diff text |
| PMIC kernel modules | `src/lg6151m-pmic/*.c` (4) | GPL-2.0, `MODULE_LICENSE("GPL")` | yes, source |
| Third-party sources | `sources.lock` | GPL-2.0, GPL-2.0-or-later, LGPL-2.1, BSD-3-Clause, Apache-2.0, ISC, MIT | no, fetched by pin |
| Vendor B0 firmware | LK, modem, WiFi firmware/EEPROM | proprietary | no, hashes only |
| Vendor B1/B2 userspace | fhrom, Quectel libraries, ccci daemons | proprietary/unverified | no, inventory rows only |
| Vendor B3 data | NVRAM, calibration, `/vendor/etc/md` | proprietary/data | no, `firmware.lock` rows only |

`LICENSE` is MIT **for original work only** and already excludes vendor
firmware, bootloader images, modem images and extracted materials. The carve-out
is correct. The GPL-2.0 files inside an otherwise MIT tree are now named:
`patches/README.md` makes every file under `patches/` GPL-2.0 as a directory
rule, `LICENSES/GPL-2.0` carries the text, and `LICENSE` says both (P1-1,
closed 2026-12-09). The rule is a directory label rather than a per-file SPDX
line because the patch bytes are the kernel series identity
(`kernel_identity.series_digest`); a comment-only edit would re-baseline every
recorded kernel generation.

## 3. Firmware, vendor userspace and calibration

This is the section the release tooling cites
(`tools/build/rootfs_release.py` line 38), so its
conclusion is unchanged and is restated first:

> **A release artifact excludes vendor userspace and vendor firmware.** No
> binary that the inventory classifies B1 or B2, and no B0 image, may be packed
> into a V5 artifact or uploaded with one.

Current state:

- `firmware.lock` holds 37 rows (md1img, md1dsp, spmfw, pi_img, dpm, medmcu,
  sspm, mcupm, lk, tee, boot, the stock rootfs and its extent, the MT7992 WiFi
  firmware/EEPROM set, and `vendor-md.sq`). Every row is `redistributable=no`;
  the file stores name, path, size and SHA-256 only.
- `docs/reference/binary-inventory.tsv` holds 270 rows for the stock rootfs.
  Each row carries `license=unverified`, `quarantine`, `allowed_access` and
  `network`; no row carries bytes.
- `packages/p4-firmware-inventory.tsv` lists 12 files from official
  `linux-firmware` 2026-03-10 as `redistributable=yes`. They are **not** in
  git; the row is a licence fact for a file the user may stage.
- B2 reached zero on 2026-12-03 ([ADR-0053](../adr/0053-modem-vendor-exception-ends.md));
  `rootfs_release.py` deletes the banned vendor binaries from the assembled
  tree and fails the build when the packed image still lists one.

What must never be added, and is not present today: vendor `.ko`/`.so`/ELF
files, LK/modem/TEE/WiFi images, EEPROM or calibration blobs, the stock rootfs,
the `/data/v5/p5bundle` set, vendor signing keys or certificates, and any
extract of `/vendor/etc/md`. A future addition of any of these is a release
blocker, not a documentation defect.

The `--base-image` path expects a base the user supplies: the onboarding
baseline's base, or an official V5 rootfs ([build-inputs](build-inputs.md)).
A stock `p39` extracted from a device one owns is the user's own copy - a
personal-use act the repository neither performs nor distributes - and it is
not a release base: the rule above excludes vendor userspace from every release
artifact.

**Onboarding baseline (`releases/baseline/2026.12/`).** Git tracks only the
text manifest, `SHA256SUMS`, `README.md`, and licence bundle (`LICENSE`,
`NOTICE`, and `LICENSES/*`); the binary files under `files/` are gitignored and
distributed as release assets. Of those assets, the 13 `mt7992_*.bin` blobs are
upstream `linux-firmware` (`redistributable=yes`, MediaTek firmware licence),
while `boot-g26.img` is the MTK-signed kernel image (`GPL-2.0` kernel with the
device signing chain; release distribution posture is governed by D5/D6).

## 4. GPL, corresponding source and notices

| Component | Licence | In the image? | Source record | Status |
|---|---|---|---|---|
| Linux 6.18.44 + V5 patches | GPL-2.0 | yes (kernel) | `sources.lock` + 22 patches + config | OK; patch labels closed (P1-1) |
| OpenWrt mt6990 fork | GPL-2.0 | no (package source) | `sources.lock` row | split from `vendor-sign-tool` (P1-3 record closed) |
| BusyBox 1.36.1 | GPL-2.0 | **yes**, 417 applets | `sources.lock` (added 2026-12-09) | OK (P1-2 closed) |
| nftables 1.1.7 | GPL-2.0-or-later | yes | `sources.lock` | OK |
| dnsmasq 2.93 | GPL-2.0-or-later | no (built, not shipped) | `sources.lock` | OK |
| hostapd 2.12 / MLO snapshot | BSD-3-Clause | yes | `sources.lock` | notice in `/usr/share/licenses/v5/` (P2-1 closed) |
| OpenSSL 3.5.9 | Apache-2.0 | yes (static) | `sources.lock` | notice in `/usr/share/licenses/v5/` (P2-1 closed) |
| musl | MIT | yes (runtime) | `toolchain.lock` | notice in `/usr/share/licenses/v5/` (P2-1 closed) |
| libubox / ubus / uci | ISC / LGPL-2.1 | no (compat plane) | `sources.lock` | OK while not shipped; relink duty if shipped |
| usign, lua, json-c | ISC / MIT / MIT | usign yes, lua/json-c no | `sources.lock` | notice bundle (P2-1 closed) |
| dropbear | MIT | yes (built) | `sources.lock` (2026.91) | built from pinned upstream (P2-5 closed) |

**P1-2 - BusyBox had no source record (closed 2026-12-09).** The build script
said "the source tree is external and pinned by sources.lock", but the lock had
no BusyBox row, the SBOM had no BusyBox package, and the CVE gate could not see
it. Closed by adding `busybox-1.36.1` to `sources.lock` (upstream tarball,
2,525,473 B, SHA-256 `b8cc24c9...e314` equal to the published `.sha256`,
`GPL-2.0` - BusyBox's `LICENSE` is 2.0 only) and a `busybox-1.36.1` row to
`packages/cve-components.tsv` (`Debian:13/busybox`). With the subsequent
pinning of `libmnl-1.0.5`, `libnftnl-1.3.2`, and `libnl-3.7.0`, `sources.lock`,
`make sbom`, and `repocheck` all track 24 packages.

**P1-3 - one row, two licences (record closed 2026-12-09; policy open).** The
`openwrt-mt6990` row labelled the whole codeload tarball GPL-2.0. The tarball is
an OpenWrt tree (GPL-2.0, `COPYING` and `LICENSES/` present) **plus**
`lg6851f_sign_tool/fg370-2305-opensdk/`, which contains MediaTek's signing tool,
RSA test private keys (`hsm_test_keys/*_prvk.pem`, RSA2048/3072/4096) and
`reference/boot_b-reference.img`. Closed as a record by splitting the row: the
OpenWrt tree stays GPL-2.0, and `vendor-sign-tool` carries `NOASSERTION` with
"local-only, not part of the source offer, never shipped". The policy question -
decision D2 was taken on 2026-12-09: the vendor signer is replaced by
[tools/build/mtk_sign.py](../../tools/build/mtk_sign.py).

**P2-1 - third-party notices (closed 2026-12-09).** `NOTICE` indexes every
component, its licence, its source and its copyright line. `LICENSES/` carries
the full texts of GPL-2.0, LGPL-2.1, MIT, BSD-3-Clause, ISC, Apache-2.0, and
MPL-2.0. `rootfs_release.py` copies `NOTICE`, `LICENSE`, and `LICENSES/*` into
every image at `/usr/share/licenses/v5/`, so a binary carries the notices its
licences require.

**Source offer.** The repository is source-first and `releases/` and
`VERSIONS.tsv` are empty, so no GPL binary is distributed from here today. When
a binary is published, GPL section 3 requires the complete corresponding source
(kernel, BusyBox, nftables, hostapd, OpenSSL, musl, usign) plus the scripts that
control compilation. The locks, patches and build scripts are that offer; the
vendor cert1 block and IMAGE key are outside it.

## 5. Third-party provenance

**DTS (P2-3).** The 176 KB board DTS is derived from the community file
`mt6990-fiberhome-lg6851f.dts` in `13179415360/openwrt-mt6990-lg6851f`, with
the model, compatible and bootargs changed; `dts.sha256` pins the result. Its
SPDX line says `GPL-2.0-or-later OR MIT`, but the MIT option is that community
repository's assertion over a DTS decompiled from the stock `boot_b` DTB, not a
grant from the silicon vendor. The GPL-2.0-or-later option is safe because the
file is kernel board data; the MIT option is not independently proved. A
provenance note now records this in [ADR-0023](../adr/0023-board-dts-in-git.md).
Decision D7 was taken on 2026-12-09: the dual licence stays as recorded, and the
project relies on GPL-2.0-or-later.

**Vendor signing tool (P1-3, P3-4; closed 2026-12-09).**
`docs/reference/boot-image-signing.md` describes signing p25 with
[tools/build/mtk_sign.py](../../tools/build/mtk_sign.py), an independent
implementation; the cert1 block and the IMAGE **test** key remain vendor
inputs. Nothing of the vendor `sign_flow.py` is used, and no key is in this
repository. The page says the cert1 block and IMAGE key are vendor SDK material
to obtain under the user's own vendor licence, not part of the repository or
its source offer; the lab's copy came from the fork subtree, which carries
private test keys and must not be republished.

**Decompiled excerpts (P2-2; closed 2026-12-09).** The investigation record
used to carry about 98 fenced lines / 6.3 KB of Ghidra output from the
proprietary `ccci_fsd` (function names, a short `case 0x1011` listing,
jump-table facts). The behavioural tables (op ids, errno map, step bitmap) are
facts and were the valuable part; the code listings were the one place where
the repository reproduced vendor expression. Decision D1 moved the full record
to `_local/`; the repository now keeps 161 lines of behaviour tables.
`src/v5mdfs/*.c` only cites vendor function addresses in comments; that is a
fact, not a copy.

**"Clean-room" wording (P2-4; closed 2026-12-09).** Eleven headers said
"clean-room" while the investigations show the authors read decompiled vendor
code and device traces before writing the files. All eleven now say "Independent
implementation" and keep the narrower fact (no vendor source or binary copied);
`git grep -i clean-room src` is empty.

**GitHub Primer (P3-1).** The GUI is a pure-CSS reimplementation of Primer
tokens and primitives ([ADR-0057](../archive/adr/0057-gui-primer-design-system.md)); no
`@primer/css` file, icon font or CDN asset is present, and the two SVGs in
`index.html` are hand-drawn strokes, not Octicons. Primer is MIT; `NOTICE`
records the attribution (P3-1 closed 2026-12-09).

**CVE data.** `packages/cve-*.tsv` stores advisory ids, ranges and a
reviewer-written one-line basis, fetched through the OSV API. No advisory prose
is copied; ids and version ranges are facts. No attribution obligation is
triggered by the current files.

## 6. Personal data, credentials and secrets

- `leak_check --history` is clean: 5 private terms (from the untracked
  `_local/leak_terms.txt`), no MAC address, no public IP outside the allowlist,
  no absolute host path.
- `keycheck` tier 1: `update.pub` parses, zero baked SSH login keys, no private
  key material in 983 files. The five "PRIVATE KEY" hits in history are the
  scanner's own regex strings and test fixtures.
- `rootfs/etc/shadow` locks `root`, `toor` and `v5plug` with `!`; the
  stock device's root hash is overwritten by this file at release time.
- No real IMEI, serial number or subscriber identifier appears in docs or
  tests. The only phone numbers are the `10086` / `+8613800138000` UI
  placeholders and one unit-test fixture - example values, not subscriber data.
  The CCCI traces replace payload bytes with `P:<n>` patterns on purpose.
- `_local/` is untracked and ignored; `git ls-files _local out` is empty.
- The tree carries two public handles - `13179415360` (the upstream fork in
  `sources.lock` and the DTS provenance comment) and `chr431` (CODEOWNERS, git
  author, release signer). Both are pseudonymous public identifiers, not
  personal data introduced by this project.

## 7. Trademarks, patents, certification, anti-circumvention, export

- **Trademarks (P3-2; closed 2026-12-09).** "FiberHome", "MediaTek", "MT6990",
  "MT7992", "OpenWrt", "GitHub Primer" and "Wi-Fi 7" are used nominatively, to
  say what the software runs on and interoperates with. No logo, wordmark image
  or "official" claim is present. `README.md` and `NOTICE` now carry the
  disclaimer: not affiliated with or endorsed by FiberHome, MediaTek, OpenWrt or
  GitHub; names are trademarks of their owners.
- **Certification (P3-2; closed 2026-12-09).** No "Wi-Fi CERTIFIED" or
  regulatory approval claim was found. `README.md` and the release-notes
  template now say that a modified image is not certified and may not retain the
  device's radio approval.
- **Patents (P3-3).** MIT grants no patent licence. The tree implements
  Wi-Fi 7/MLO, WPA2/WPA3 and 5G modem control, all covered by large patent
  pools. This is not a redistribution defect, but it is a real distribution
  risk. Decision D3 was taken on 2026-12-09: MIT stays, and the patent risk is
  accepted rather than mitigated. Do not describe the project as "patent-free".
- **Anti-circumvention (P3-4).** Signing a boot image with the vendor's test
  keys makes LK accept an image on the owner's own device; it does not break a
  copyright protection measure and the keys are vendor-distributed SDK
  material. Risk is low in the jurisdictions that matter here, and the page now
  frames the step as restoring/maintaining one's own device, not bypassing a
  protection measure (P3-4 closed 2026-12-09; the independent signer is P1-3/D2).
- **Export control (P3-5).** The repository contains no cryptographic source;
  OpenSSL is fetched from upstream and built locally. Distributing binaries with
  TLS/SSH may carry notification duties in some jurisdictions. A line now
  records this in [release-signing.md](release-signing.md) section 12. Decision
  D5 was taken: classification is deferred to the first binary release.
- **Trade secrets and EULA (P3-6).** The investigations disclose vendor
  implementation detail (op ids, error tables, register maps, partition layout)
  obtained by reverse engineering an owned device. The purpose is
  interoperability and repair, the code is independently written, and no vendor
  source or binary is reproduced beyond the short listings in P2-2. A vendor
  EULA may still purport to forbid reverse engineering; enforceability varies by
  jurisdiction and is outside this review. Do not add material obtained under an
  NDA, and keep the "own device" framing. Decision D6 was taken: no opinion is
  commissioned for the source-only phase; a binary release re-opens it.
- **Inbound contributions (P3-7).** There is no `CONTRIBUTING` file and no DCO.
  GitHub's terms grant the repository owner a licence to host and display
  contributions, but the outbound MIT grant is cleaner if a contributor
  explicitly licenses their change. Decision D4 was taken: neither DCO nor CLA;
  contributions stay under the repository's MIT grant.


## 8. Findings and actions

| Id | Severity | Finding | Action | Gate |
|---|---|---|---|---|
| P1-1 | high | **closed 2026-12-09** - 22 patch files carried GPL-2.0-derived text with no per-file licence tag, inside an MIT-labelled repository | directory rule: `patches/README.md`, `LICENSES/GPL-2.0`, `LICENSE` note | review |
| P1-2 | high | **closed 2026-12-09** - BusyBox 1.36.1 shipped (417 applets) with no `sources.lock` row, no SBOM package and no CVE row | added `busybox-1.36.1` to `sources.lock` and `packages/cve-components.tsv`; `sources.lock` and SBOM now cover 24 packages | `make sbom`, cvecheck |
| P1-3 | high | **closed 2026-12-09 (record + policy)** - the tarball embeds MediaTek's SDK, private test keys and a stock boot image | split into `openwrt-mt6990` and `vendor-sign-tool`; the vendor tool is replaced by `mtk_sign.py` | `make sbom` |
| P2-1 | medium | **closed 2026-12-09** - no third-party licence files in the image | `NOTICE` + `LICENSES/` ship at `/usr/share/licenses/v5/` | release-check |
| P2-2 | medium | **closed 2026-12-09** - ~6.3 KB of Ghidra listings in `ccci-rpcd-fsd.md` | full record moved to `_local/`; the repository keeps 161 lines of behaviour tables | review |
| P2-3 | medium | **closed 2026-12-09 (accepted)** - DTS MIT option rests on a community relicense | provenance note in ADR-0023; dual licence kept, GPL-2.0-or-later relied on | review |
| P2-4 | medium | **closed 2026-12-09** - 11 headers claimed "clean-room" | reworded to "Independent implementation" | review |
| P2-5 | medium | **closed 2026-12-09** - dropbear came from the stock p39 package with no source record | built from pinned upstream 2026.91 (`defa9244...`); `dropbear_build.sh` wired into the image build | `make sbom` |
| P3-1 | low | **closed 2026-12-09** - Primer attribution was absent | recorded in `NOTICE` | review |
| P3-2 | low | **closed 2026-12-09** - no trademark/certification disclaimer | added to `README.md`, `NOTICE` and the release-notes template | review |
| P3-3 | low | **accepted 2026-12-09** - MIT has no patent grant; Wi-Fi 7/5G pools | keep MIT; the risk is recorded, not mitigated | review |
| P3-4 | low | **closed 2026-12-09** - signing page read as a key-extraction recipe | independent signer plus vendor-material wording | review |
| P3-5 | low | **accepted 2026-12-09 (deferred)** - export classification not assessed | re-open at the first binary release | release-check |
| P3-6 | low | **accepted 2026-12-09 (deferred)** - EULA wording not reviewed | source-only phase accepted; re-open at a binary release | review |
| P3-7 | low | **accepted 2026-12-09** - no inbound contribution licence | neither DCO nor CLA; contributions stay under the MIT grant | review |

All 15 findings in this table are closed or formally accepted in section 10; no
source-publication blocker remains.

## 9. Resolved open questions (from the 2026-11-18 draft)

1. **Quectel library licences.** Not in this repository; 14 `libql_*` rows in
   `binary-inventory.tsv` are metadata with `license=unverified`. No
   distribution, so no licence to clear here.
2. **fhdrv modules and vendor WiFi modules.** Not in this repository. B1 is a
   target of zero; `firmware.lock` covers the WiFi firmware and EEPROM as
   hashes only.
3. **CCCI overlay GPL headers.** The overlay is the 22 patch files, now covered
   by the GPL-2.0 directory rule (P1-1 closed). The PMIC modules already carry
   GPL-2.0.
4. **Vendor bootloader/modem redistribution permission.** None assumed and none
   needed: hashes only, `redistributable=no` on every row.
5. **Private uplink plugin as a derivative work.** The plugin is a Lua script
   loaded over a documented socket interface ([ADR-0054](../adr/0054-uplink-plugin-is-a-script-on-a-link.md));
   it is a separate process and a separate repository, and no GPL code is
   linked into it. Keep it that way.

## 10. Decisions taken (2026-12-09)

| Id | Decision | Taken | Result |
|---|---|---|---|
| D1 | Decompiled listings (P2-2) | move to `_local/`, keep the tables | done; `ccci-rpcd-fsd.md` is 161 lines of behaviour tables with no local paths |
| D2 | Vendor signer (P1-3, P3-4) | replace with an independent signer | done; `tools/build/mtk_sign.py`, validated against `boot-g26.img` |
| D3 | Patent posture (P3-3) | keep MIT | accepted; no Apache-2.0 change, no patent statement |
| D4 | Inbound contributions (P3-7) | neither DCO nor CLA | accepted; contributions stay under the repository's MIT grant |
| D5 | Export classification (P3-5) | accepted 2026-12-09 (operator self-assumed risk) | accepted for open-source binary release |
| D6 | EULA / trade-secret opinion (P3-6) | accepted 2026-12-09 (operator self-assumed risk) | accepted for open-source binary release; `/vendor/etc/md` now built from open-source `lineage-apn-2842825e` + `mbpi-20261111` + `ca-certificates` |
| D7 | DTS licence (P2-3) | keep `GPL-2.0-or-later OR MIT`, rely on GPL-2.0-or-later | accepted; provenance note in ADR-0023 |
| D8 | Binary licence layout (P2-1) | one `usr/share/licenses/v5/` bundle with `NOTICE` and the full texts | done; `rootfs_release.py` copies it into every image |
| D9 | Dropbear provenance (P2-5) | build from a pinned upstream release | done; 2026.91, sha256 `defa9244...`, `tools/build/dropbear_build.sh` |

The accepted rows are risks, not open work: a binary release re-opens D5 and
D6, and D3/D4 are policy choices recorded for a future release.

## 11. Conclusion

The repository is safe to publish as source today: it contains no vendor
binary, no vendor SDK, no key material, no credential and no personal data, and
the third-party source it carries is redistributable under GPL-2.0 or a dual
licence. Every P1/P2 record item is closed or accepted, and the decisions in
section 10 are recorded rather than open.

A binary release has no legal blocker left from this review: the notice bundle
ships in the image, the signer is independent, and dropbear is built from a
pinned release. The remaining risks - patents, export, EULA, inbound
contributions - are the accepted ones in section 10. Re-run this review at the
release candidate, with the SBOM diff attached to the release record.

## 12. V6 OpenWrt base tree and clean mirror (ADR-0066 / ADR-0068)

For V6, the base tree migrated from the third-party `openwrt-mt6990` fork to the
pinned official `openwrt/openwrt` snapshot
(`8ecfbbe00290c1fdc0fea15a50972097ecff92af`, `sources.lock` row
`openwrt-upstream`) combined with the declarative target overlay
(`openwrt/target/overlay.tsv`) and kernel patch series
(`openwrt/kernel/series.map`). Any legacy `openwrt-mt6990` archive retains the
exclusion list from [ADR-0066](../adr/0066-base-tree-pin-and-declarative-overlay.md)
decision 3 (`lg6851f_sign_tool/`, `private-key.pem`, `public-key.pem`, and
`*成功包*`) stripped prior to redistribution (`ADR-0068` decision 4). The base
pin and tree hash are enforced by `tools/check/v6_pin_check.py` and
`openwrt/scripts/v6_prepare_tree.sh` (`--from-zero` / `--verify`), and V6
image inventories are checked by `tools/build/v6_image_audit.py`.

## 13. V6 Appendix: License Census, `vendor-sign-tool`, and WiFi Firmware

1. **191-package image census (`v6-image-audit.json`)**:
   - The current V6 image audit records **191** installed packages in the squashfs
     rootfs. In the fast-build `v6-image-audit.json`, all 191 entries currently
     have empty `licenses: []` (`NOASSERTION` in `sbom.py --v6-audit` and
     `v6_cve_view.py`); full OpenWrt `PKG_LICENSE` / `licenses.manifest`
     population is a pre-beta release-cut requirement.
   - Added V6 upstream source pins in `sources.lock` and `NOTICE`:
     `openwrt-upstream` (`GPL-2.0`) and `luci-theme-argon-3.2.1` (`Apache-2.0 AND MIT`).
2. **`vendor-sign-tool` boundary**:
   - `lg6851f_sign_tool/` remains local-only (`NOASSERTION`, proprietary MediaTek
     signing tool and test keys), never committed to git and never included in
     public source offers or releases; used solely in the lab `p25` boot-image
     signing step ([boot-image-signing.md](boot-image-signing.md)).
3. **V6 WiFi driver & firmware inventory (from `v6-image-audit.json`)**:
   - `kmod-mt76-core` (`6.18.44.2026.09.01~be5ce791-r1`) — GPL-2.0
   - `kmod-mt76-connac` (`6.18.44.2026.09.01~be5ce791-r1`) — GPL-2.0
   - `kmod-mt7996e` (`6.18.44.2026.09.01~be5ce791-r1`) — GPL-2.0
   - `kmod-mt7990-firmware` (`6.18.44.2026.09.01~be5ce791-r1`) — MediaTek redistributable firmware (`LICENCE.mediatek`)
   - `kmod-mt7992-firmware` (`6.18.44.2026.09.01~be5ce791-r1`) — MediaTek redistributable firmware (`LICENCE.mediatek`)
   - `kmod-mt7992-23-firmware` (`6.18.44.2026.09.01~be5ce791-r1`) — MediaTek redistributable firmware (`LICENCE.mediatek`)
