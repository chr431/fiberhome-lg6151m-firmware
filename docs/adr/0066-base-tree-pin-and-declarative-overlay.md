# ADR-0066: the V6 base tree is a pin plus a declarative overlay, and "reproducible" means identical content, not identical bytes

Status: **accepted 2026-12-12**.

> Amended 2026-12-13 (official OpenWrt base): the V6 base tree is switched from
> the third-party `openwrt-mt6990` fork to the pinned official
> `openwrt/openwrt` snapshot (`openwrt-upstream` @ `8ecfbbe00290`,
> `linux-6.18.44`) plus the clean in-repo MT6990 target overlay under
> `openwrt/target/mt6990/` (and `openwrt/target/mt76/patches/`), built from zero
> and verified on device Slot A (`boot_audit --v6` 6/6 OK, TX burst 100/100 0%
> loss). No public base-tree mirror is required.

> Amended 2026-12-12: the archive service does not return stable bytes for the
> pinned commit, so the lock row's sha256 is the custodied copy's digest and a
> download is verified by the commit's identity instead. `v6_prepare_tree.sh`
> checks the pax `comment` header against the pinned commit and a git tree
> hash of the unpacked directory against the row's `tree=<sha>` note; it uses
> the sha256 only when the archive is the custodied copy, and says which check
> ran.

> Amended 2026-12-13 (the kernel series and the split-back):
>
> 1. Decision 1 says every change is "either a row in `openwrt/target/overlay.tsv`
>    ... or an output of the entry point". There is now a third registry:
>    `openwrt/kernel/series.map` declares the kernel patch series and the entry
>    point installs it (`--series-only`), because a row per patch made the
>    overlay table a second copy of the series. `v6_single_source_check` refuses
>    a `patches/kernel/` file the map forgets.
> 2. The `989-*` consolidation was a **lossy** merge, not a reformatting: measured
>    on 2026-12-13 it carries 468 of the 576 changed lines of the five authority
>    patches it claimed to squash, and the 108 it dropped are the TX reclaim
>    machinery (`tx_reclaim_work`, its `INIT_WORK`/`schedule_work`, the
>    `napi_disable`/`napi_enable` pair, `MTK_TX_RECLAIMING`, the unpolled/early
>    diagnostic). Splitting it back to `0016`, `0018`, `0019`, `0020`, `0021`
>    therefore **restores** the authority rather than re-declaring the same
>    kernel, and the roadmap's device retest of the TX stall scenario is the
>    acceptance that closes it - it has not been run.

## Context

V6 replaces the userspace and stands on an OpenWrt tree (ADR-0060) that `main` will carry as `openwrt/`, holding only the overlay's sources and feed ([ADR-0063](0063-generation-model-by-reference.md)). The tree itself is not a build input in the sense V5's are. What is true today, from the scaffold material:

1. **The pin exists, but nothing provisions it.** `sources.lock` line 2 records `openwrt-mt6990` with commit `a40df9a5afb46716dea799acea69f17480df4d82` and sha256 `68e1be16009a98baf6577b8522f42cca5fe2fe8d7b189ee6eccf0833c1c131a3`, and a note that calls it a "codeload tar.gz; 36,640,559 B". The row's URL is the bare repository `https://github.com/13179415360/openwrt-mt6990-lg6851f`; `tools/build/fetch_inputs.py` skips every row whose URL does not end in an archive suffix (line 198) and, by default, only stages two named rows (line 184). No script downloads this tarball. The one consumer that reads the row, `tools/build/hostapd_build.py`, compares a tarball's hash with the pin (line 222) but is handed a path that must already exist - `tools/build/image_build.py` defaults it to a file under `_local/` (lines 398-399). And `openwrt/scripts/v6_prepare_tree.sh` has no fetch branch at all: it fails unless the extracted tree is already at `$OWRT_DIR` (lines 12-15). The tarball on the workstation is 36,640,559 bytes and hashes to the row's digest, so the pin is true; nothing in the repository provisions it.

2. **The preparation script makes eleven kinds of unregistered change to the base tree**, all in place, none of them written down anywhere the tree can be diffed against:
   - delete every `*lg6851f*` file and symlink under `mt6990/base-files`, the firmware directory, and one base-files binary, then prune empty directories (lines 19-22);
   - replace `base-files/lib/upgrade/platform.sh` whole (lines 26-28);
   - copy the board DTS into the target's `dts/` (lines 29-30);
   - copy the 13 board kernel patches into `target/linux/mediatek/patches-6.18/` (lines 31-32);
   - copy the mt76 patch into `package/kernel/mt76/patches/` (lines 33-35);
   - append the missing lines of a kernel config fragment to `mt6990/config-6.18` (lines 37-41);
   - append a device definition to `image/mt6990.mk` if it is absent (lines 43-63);
   - write `version` (line 66);
   - write `feeds.conf` (lines 67-72);
   - unpack a pinned theme tarball into `package/` (lines 74-90);
   - install feeds (lines 93-98).
   `make defconfig` then writes `.config` from a seed (lines 101-102). The 13 patches are exactly the files under `openwrt/target/patches-6.18/`; the deletions are scoped to `base-files`, so a directory at the top of the tree named `lg6851f_*` is not touched by them.

3. **The three feeds are floating heads.** The generated `feeds.conf` has three `src-git` lines with no commit suffix (lines 67-72). The build tree on the workstation checked out `luci` at `091aa6e870937e44f49c8f0a5e335cdfd4be555b`, `packages` at `8042af2ba8fa9a827734fe5484d5c114c11cf10e` and `routing` at `ea8633da9c461a9bdc62a0323439d31180762e03`. The output directory's `feeds.buildinfo` records `luci^26137045e85716b06bc19d75acf1a2b3cd26ac05`, `packages^9f4a0dc15ad787f6ab4e9ab3d51bf8edee9b8857` and `routing^ea8633da9c461a9bdc62a0323439d31180762e03`. The first two recorded commits exist in the feed clones and are older than their checked-out heads, so one `feeds.conf` produced at least two different `luci` and `packages` states on one workstation, and the file that is supposed to say what a build used no longer describes the tree it sits in. OpenWrt already resolves a floating head to a full commit when it writes that file; the pin is missing from the input, not unavailable.

4. **The tarball is not only a source tree.** Alongside `target/`, `package/`, `toolchain/` and the rest of an OpenWrt tree it carries `lg6851f_sign_tool/`, 422 entries holding MediaTek's signing toolchain: a nested `fg370-2305-opensdk/mtk/tools/common/security/` with a `cert_config/` tree of `*_cert1.der` blocks, a `sign_master/hsm_test_keys/RSA2048/` directory of private test keys (`*_prvk.pem`), a delivery-notes README, and a signed `reference/boot_b-reference.img`. That subtree is already declared in `sources.lock` line 3 as a separate row: `NOASSERTION`, "proprietary, no licence file, local-only, not part of the source offer and never shipped", used only by the lab signing step. A from-zero preparation would carry it into a build tree, because no step removes it, and the script deletes only inside `mt6990/base-files` and one named file, so it cannot reach a directory at the top of the tree. The extracted tree further holds an EC private key and its public half at the tree top, which the base tree's own `rules.mk` (lines 295-297) names as the package-signing keypair and `.gitignore` (lines 25-27) ignores; they are created by building, not shipped in the tarball.

5. **The compiler's identity is a directory name.** The tree builds its own toolchain under `staging_dir/toolchain-aarch64_cortex-a55+neon-vfpv4_gcc-14.4.0_musl`; the `gcc` in it reports `OpenWrt GCC 14.4.0` and its `ld` reports `GNU Binutils 2.46.1`. `toolchain.lock` has seven rows and none of them is that toolchain - it records the WSL host, two Ubuntu cross packages, the musl cross package, the MTK signer's Python, an optional zig and the test Python. `openwrt/scripts/v6_build_fast.sh` writes the directory name into `PATH` and into the kernel build path as a literal (lines 18 and 28), so the compiler that produced an image is recorded nowhere but in a directory name.

6. **Two kinds of artefact break byte equality as built.** The sysupgrade bundle is packed by writing a fresh `CONTROL` and running `tar -chf` over it and two symlinks (`v6_build_fast.sh` lines 111-125); a tar written that way records when each member was written, so the digest is a function of when the pack ran and not only of its inputs. And two signatures are randomised by construction: the boot image's chain is signed with RSA-PSS and a 32-byte salt (`tools/build/mtk_sign.py`, lines 12 and 152-154; `docs/reference/boot-image-signing.md` section "The chain"), and `docs/reference/release-signing.md` already records that for this reason "the boot image is not bit-identical"; and the package-signing key described above is minted per tree, so the index it signs differs between trees. The first is a defect in a tool of ours; the signatures are properties of the artefacts, and the inputs were identical.

## Decision

1. **The base tree is a pin plus a declarative overlay.** `openwrt/` holds only the overlay's sources and its feed, as ADR-0063's directory contract says. One entry point, `openwrt/scripts/v6_prepare_tree.sh`, is the only way the base tree comes into existence or changes. Its `--from-zero` mode fetches the pin named in `sources.lock`, verifies its digest, unpacks it into an empty directory, removes the entries on the removal list, applies the registered overlay row by row, generates the feed configuration from the feed lock, and produces the build configuration; its `--verify` mode recomputes the prepared tree's content manifest and compares it with the manifest the same pins produce. The run is idempotent: a second run over a prepared tree changes nothing and says so. An in-place manual change to the base tree is a defect, not a shortcut, and the prepared tree never enters git - it lives where `docs/reference/local-layout.md` places build trees. Every change the eleven steps above make becomes either a row in `openwrt/target/overlay.tsv` (path, type, source, reason) or an output of the entry point: `version` is derived from the pin, `feeds.conf` is generated from the lock, `.config` from the registered seed.

2. **Every external input has a pin, a digest and a mirror.** A pin that lives only on one personal fork is not a pin, so the base tarball has a second copy, held in private custody under the maintainer's backup, its digest checked at the yearly restore drill. It is not republished from this repository: its own lock row declares part of its content proprietary, local-only and never shipped, and a release asset is publication. A public mirror is a later decision for the legal review; if one is published, it is the prepared tree after the removal list, under its own digest recorded in the lock row, never the raw tarball. Each of the three feeds is pinned to a full commit in `openwrt/feeds.lock`, and the generated `feeds.conf` carries the `^<commit>` suffix that OpenWrt itself writes into `feeds.buildinfo`. The V6 toolchain's identity - the gcc, binutils and musl versions the base tree builds it from - is recorded in `toolchain.lock` by a script that reads them from the prepared tree, never typed by hand, and the build scripts take the directory name from the lock instead of embedding it.

3. **A removal list, applied before anything is built.** Third-party signing tools, key material and any vendor-signed image kept in the base tarball are removed at preparation time by an explicit registered list, not by a pattern that happens to match. The list names `lg6851f_sign_tool/` and everything under it - the cert blocks, the private test keys, the reference signed image - and the scrub of foreign `lg6851f` files in `base-files` becomes a registered row instead of an unnamed `find -delete`. Nothing on the list is a build input: the p25 signature is made by this repository's own signer from vendor inputs kept under `_local/`, exactly as it is for V5.

4. **What "reproducible" means for V6.** Two preparations from the same pins produce trees whose content manifests - path, mode, size and sha256 of every file - are identical. Two builds from such trees produce identical package manifests and identical rootfs file manifests, and byte-identical images, packages and bundles, except where a signature makes byte equality impossible by construction. The exception list is exactly: the boot image's certificate signature, because RSA-PSS salts it; the package index's signature, because the signing key is minted per build; and nothing else. Timestamps in a container are not an exception - a bundle whose digest depends on when it was packed is a defect to fix, and the packing is changed to be a function of its inputs. Every exception a release relies on is stated in that release's manifest, with the artefact it applies to. Compared with [ADR-0059](0059-reproducible-from-zero-release-images.md), this is the same bar applied to a tree we do not author: V6's input set is smaller and more verifiable - one 36.6 MB tarball with one digest and three feed commits, against a V5 lock of 26 rows and its own build system - and it is weaker exactly where the build system is OpenWrt's: the container formats are its build system's choices, the three feeds are other projects' content, and the fork's target and patch series are frozen at one commit that nobody here can advance except by re-pinning. The stronger claim - that a rebuild reproduces the maintainer's bytes - is made only for the artefacts the exception list does not name.

5. **Gates that refuse, not memories that remember.** Rules 1 to 3 are enforced by checks that fail, and each check lands with the change it guards:
   - a pin check (`tools/check/v6_pin_check.py`) refuses a lock row without a full commit and a 64-hex digest in archive form, a feed entry without a full 40-hex commit, a generated `feeds.conf` without the `^<commit>` suffix, and a V6 toolchain identity absent from `toolchain.lock`;
   - a single-source check refuses a generated artefact committed under `openwrt/` (a prepared tree, `.config`, `feeds.conf`, `version`), a second copy of the kernel patches, the board DTS or a `VERSION` file, and an overlay-table or removal-list row without both a source and a reason;
   - a nightly from-zero build on the workstation prepares from the pins into an empty directory, builds, and compares the content manifest and the package and file manifests with the previous run; a difference stops the round before a release is cut.

   `openwrt/README.md` is the document that states the entry point, its modes and the manifests; `tools/build/v6_image_audit.py` is where the build's own manifests are read and reported. Neither exists yet; this ADR names them as the homes the later changes fill.

## Consequences

- **The tree becomes a statement.** A prepared tree can be produced from the repository and the pins alone, so "what does the build start from" is answered by a digest and a lock file rather than by a build tree on one workstation. A feed that moved is a diff against `feeds.lock`, not a memory of what was checked out in December.
- **The vendor tool cannot ride in.** The list is applied before the build, so a signing SDK with private test keys is neither compiled, nor packaged, nor present in a tree anyone inspects, and the single-source check refuses a tree that reintroduces it.
- **Every change to the base tree now costs a registration.** An overlay row names a source file in the repository and a reason; a quick `cp` into the tree is refused. This is slower than the current script and is meant to be: the price of a tree that can be rebuilt is that its delta is written down.
- **Costs that are real.** A from-zero preparation costs a 36.6 MB download, an unpack and three feed clones; a second copy of the tarball must be kept and its digest checked, and it cannot be a public one while the tarball carries material its lock row says is never shipped; the toolchain row must be refreshed whenever the pin moves, or the lock drifts from the tree; and the nightly build occupies the workstation for the length of a full build.
- **Deliberately not claimed.** V6 is not claimed bit-for-bit reproducible as a whole, and the two exceptions above are not expected to go away: RSA-PSS keeps its salt, and a package-signing key minted per build keeps differing until it becomes a pinned input. Content equality - the same files with the same bytes - is claimed and checkable; byte equality is claimed only for the artefacts the exception list does not name. Nor is the fork claimed to be maintained: the pin is one frozen commit, and a fix in that tree's target or patches arrives only as a new pin with a new digest.

## Alternatives

- **Keep the fork as a floating input and the script as an imperative list.** Rejected. The evidence above is the reason: the pin is never fetched, the eleven edits leave no record, a feed's commit changed under one `feeds.conf` while the file that records it kept the old value, and a signing SDK with private test keys survives preparation. None of that is visible to a reviewer, so none of it can be gated; an in-place edit produces no diff, and a tree with no diff cannot be compared with the pin.
- **Vendor the whole base tree into git.** Rejected. The tarball is 36,640,559 bytes compressed and 14,082 entries, with 4,516 patch files; as a second copy in the repository it would double the tree ADR-0063 said must not exist, hide the delta from the pin (every fork change would arrive as a file diff among thousands), and make the upstream relationship unknowable.
- **Fork all three feeds into the organisation and pin the forks.** Rejected. The commits are already pinnable by hash, and a fork adds three repositories to mirror, review and keep in step for no additional information: the drift a fork would prevent is a moved head, which the pin and its digest already catch. Custody of content we do not author is not what is missing; a recorded commit is.
- **Pin a stock OpenWrt release tarball and carry the board support as patches.** Rejected for now, on evidence rather than preference. The pin's tree carries a `target/linux/mediatek/mt6990` subtarget (`target.mk`, `config-6.18` and its base-files), an `image/mt6990.mk` device table and a 169-file `patches-6.18` series, and it is the tree the V6 images were built from. Replacing it is not a supply-chain change but a platform change: it would need someone to prove the device boots on a stock tree, and the material at hand does not contain an upstream checkout to compare against, so this ADR does not claim what a stock tree lacks - only that changing what the build stands on is a different decision, made with a boot on the bench.
