# ADR-0069: first-boot authority is wired-only; Wi-Fi opens with per-device PSKs

Status: **accepted 2026-12-19**

## Context

[ADR-0064](0064-v6-security-baseline.md) decision 4 makes the first management
session a password-setting session, but it did not settle who may reach that
session. The alpha.2 defaults started both radios before a root password
existed and shipped one fleet-wide Wi-Fi passphrase, which the public README
also printed. A neighbour who knew that phrase could join the LAN and win the
first-setter race. Separately, the root password was passed as arguments to
the first-boot helper and to OpenSSL, so it could be read from another
process's command line during the short hashing window.

There is no factory-provisioned per-device label, display, or authenticated
pairing channel to rely on yet. This decision therefore uses the physical
wired LAN as the first-boot authority boundary and removes the shared Wi-Fi
credential entirely.

## Decision

1. **No radio before a root credential.** Until `/etc/shadow` carries a valid
   root password hash, both Wi-Fi devices and both default access points stay
   disabled. Fresh defaults seed the disabled state and a dedicated init
   script runs `lg6151m-firstboot-auth enforce` at START=10, before
   `S20network` can bring radios up. The helper re-applies the gate whenever
   it runs, and records `/etc/lg6151m/firstboot.gated` so an interrupted
   password transition is repaired on the next boot. The wired LAN and serial
   console remain the only first-boot paths; USB OOB still does not expose
   LuCI (ADR-0064 decision 5).
2. **The first-boot trust boundary is the operator's wired segment.** A fresh
   box cannot be claimed over Wi-Fi. Authority to finish setup is physical
   presence on the wired LAN; no stronger user identity is claimed for that
   segment.
3. **A claimed device gets unique per-device keys.** On the first successful
   root-password set, generate independent 128-bit PSKs from the OS CSPRNG for
   the 2.4 GHz and 5 GHz default APs, commit them through UCI batch stdin, and
   only then enable the radios. The keys exist only in the device's local
   wireless configuration; the next-boot recovery path regenerates them if
   the transition was interrupted. A failure to generate random material
   leaves the radios disabled and never falls back to a shared value.
4. **Retired shared Wi-Fi credentials are rotated on upgrade.** Devices
   upgraded from an older V6 release may still carry the retired fleet-wide
   passphrase in `/etc/config/wireless`. In the claimed state `enforce`
   matches its SHA-256 fingerprint and replaces only that value with a random
   per-device PSK. User-chosen keys are not changed. The retired literal is
   not shipped in the tree or documentation.
5. **Passwords never travel through argv.** `set-password` reads the password
   and confirmation from stdin and rejects positional arguments. The CGI pipes
   the two fields to it, and OpenSSL hashes with `passwd -6 -stdin` (or the
   legacy fallback with the same stdin contract). No password reaches a
   process command line or log.

## Consequences

- A fresh device must be claimed from its wired LAN port; default Wi-Fi no
  longer works before setup. After the password is set, both default SSIDs
  come up with unique keys visible to the signed-in administrator in the
  wireless configuration.
- An upgraded device that still used the shared passphrase rotates it once.
  Existing wireless clients must use the new key from the wireless page.
- A failed random or UCI write leaves Wi-Fi off; the operator can still reach
  the wired management plane and retry/reboot. The gate is fail-closed by
  default rather than opening a shared key.
- The first administrator is whoever can use the physical wired segment on a
  factory-fresh box. Obtaining stronger enrolment proof needs hardware or
  manufacturing provisioning outside this change.

## Alternatives

- **Keep a fixed default PSK and a sign printed in the public repository.**
  Rejected: it gives every nearby observer a pre-authentication entry into the
  unclaimed management LAN.
- **Use the factory MAC or serial as a deterministic per-device PSK.**
  Rejected: both are observable on the air and do not constitute secret
  entropy.
- **Require a button press to open a short enrollment window.** Deferred: it
  would cover extra physical-presence cases, but needs an input path and UX
  that this board's current first-boot flow does not have.
- **Disable Wi-Fi permanently.** Rejected: the product still needs its
  default wireless function after the operator has claimed the device.
