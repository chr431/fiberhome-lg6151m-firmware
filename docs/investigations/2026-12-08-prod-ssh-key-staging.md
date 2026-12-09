# Prod SSH key staging: the stager order, both paths, and the tmpfs mode

## Question

Why did a `profile=prod` image with no baked operator key deny every SSH key,
even on the boot where `v5ssh-keys` reported that it had staged the `/data`
key? ADR-0058 makes the prod image keyless, so the staging path is the only
way in and its failure is a lockout risk.

## Method

Three dev images went through `deploy.py`'s signed update chain: `dev.5` (the
first keyless prod image), `dev.7` (both paths staged), and `dev.8` (the fix).
Each boot wrote `/data/v5/logs/boot.log`; the deploy state is under
`_local/evidence/<stamp>-deploy/`. The decisive check was a live test on
`dev.4`: mount a tmpfs over `/root/.ssh`, `chmod 700`, copy
`/data/v5/etc/authorized_keys`, open a new SSH session, then unmount and confirm
the original file returned.

## Evidence

- **dev.5**: the boot log has no `ssh-keys` line. `S40ssh` exited at its
  "dropbear already running" check before the stager call; the prod rootfs had
  no baked key, so SSH denied and the trial rolled back to `dev.4`
  ((local workstation capture)).
- **dev.7**: the boot log shows both destinations staged -
  `ssh-keys: staged 2 key line(s) in /etc/dropbear` and the same for
  `/root/.ssh` - yet SSH denied and the trial rolled back
  ((local workstation capture); boot log lines 4643/4645).
- **live test on dev.4**: a tmpfs over `/root/.ssh` with `chmod 700` and the
  `/data` key accepted a new SSH session; the original key returned after
  `umount`. A fresh tmpfs is mode 1777, and dropbear refuses a world-writable
  `.ssh` directory.
- **dev.8**: both paths staged with a 700-mode directory; the audit passed at
  the down bar in 61.0 s (`50 ok / 0 degraded / 0 down / 4 unknown`), the
  commit set the floor to `5.0.0-alpha.48.dev.8`, and SSH after boot used only
  the key staged from `/data` ((local workstation capture),
  (local workstation capture)).

## Conclusion

Three conditions, each sufficient to deny every key on its own:

1. **The stager must run before `S40ssh`'s early exit.** `v5super` can start
   dropbear from the inittab respawn, and the "already running" branch returns
   before the host-key section where the stager first lived.
2. **Stage both paths.** The image carries neither
   `/etc/dropbear/authorized_keys` nor `/root/.ssh/authorized_keys`; the
   effective path on this dropbear is root's `~/.ssh`, while the build comment
   named `/etc/dropbear`. A stager that writes one path is a 50% guess.
3. **The tmpfs must be 700.** A fresh tmpfs is 1777; dropbear refuses the
   file in a world-writable `.ssh` directory even when the file itself is 600.

`v5ssh-keys` now runs immediately after the port publication (before the
early exit), loops over both paths, `chmod 700`s each tmpfs, copies the
`/data` key, and returns non-zero if a destination cannot be written. A dev
image without an operator file keeps its baked key.

## Open items

- The operator still places `/data/v5/etc/authorized_keys` through the existing
  channel (`push.py` or the serial console). A GUI upload page would make a
  fresh public box self-service; it is not built.
- The release key ceremony from ADR-0058 remains; the beta tag is refused by
  `v5check --release` until `release_ed25519` is in
  `release_allowed_signers`.
