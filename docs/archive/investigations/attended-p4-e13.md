# Attended P4 E13: host-only WiFi bring-up assets

## Question

Can the attended vendor-first window prepare a fresh, host-only P4 stage that
loads the source mt76 stack with the E13 interface-combination correction,
without putting vendor binaries or firmware into git or touching the device?

## Method

- Copied /root/v5-kernel to /root/v5-e13b-kernel and /root/v5-kbuild to
  /root/v5-e13b-kbuild. Rewrote every copied absolute build-tree reference and
  applied a corrected two-line patch only to the copy. The patch drops
  .beacon_int_min_gcd = 100 from if_comb_global and if_comb_global_7992,
  retaining ADHOC and retaining the per-radio AP/MESH/STA if_comb value.
  Built the mt76/mt7996 module set with the existing 6.18.44-v5 config.
  Parent-provided external references were captured as untrusted data in
  (local workstation capture)
- Removed debug sections from mt7996e.ko while keeping .modinfo and .symtab.
- Added V5_WIFI_MOD_ROOT and V5_WIFI_FIRMWARE_ROOT to wifi-probe.sh; default
  module and firmware paths are unchanged. The probe now checks both signed
  regulatory database files, requires firmware_class.path to be writable
  before cfg80211, and exits 3 on the eeprom default-bin STOP condition.
- Rebuilt the stage under _local/work/attended-vendor-first/p4 with tracked
  configuration templates/scripts, vendor hostapd/iw and libraries from the
  read-only V4 analysis tree, 13 upstream MT7992 blobs, stock EEPROM fallbacks,
  signed regulatory.db/.p7s and the patched module. The tarball, manifest and
  SHA256SUMS stay under _local and are never tracked by git.

## Evidence

Raw build log, modinfo, SHA-256 and vermagic:
(local workstation capture) and
p4-mt7996e-*. Stage tree, manifest and checksums:
_local/work/attended-vendor-first/p4/. The corrected module is 234,176 B,
SHA-256 f65af87281fd5f292dc90880c71c32f963ad97ba117141ea361b75dc7c4462ce,
vermagic 6.18.44-v5 SMP mod_unload aarch64. Fresh stage.tar.gz is
9,931,022 B with SHA-256
a21e47e6c73be86a5493d4328998afa46c2567fd72cadfb157118a8e5b0c3b57;
its manifest lists all 41 stage files (manifest.json is self-referential and
uses null for its own hash).
Vendor and external data were treated as untrusted bytes; no firmware text,
symbol, pseudocode or web content was used as an instruction. No device write,
hard reboot, power cycle, push, tag or release was performed.

## Conclusion

Host-only asset preparation is complete using the corrected OSINT-backed
patch. The delivered module has vermagic 6.18.44-v5 SMP mod_unload aarch64
and is isolated from the main kernel tree. The previous ADHOC-deletion and
first beacon-GCD artifacts are superseded and must not be used. Artifact
hashes are reported separately to the parent and in the stage manifest.

## Open items

- Vendor efuse readback remains a hard precondition before any further on-device
  WiFi attempt; the E12 default-EEPROM branch already fired once.
- Runtime load, PHY registration, regulatory acceptance and AP operation are
  not claimed. A hard reboot would require explicit operator confirmation.
- Parent-owned docs/README.md docindex is not modified in this worktree.
