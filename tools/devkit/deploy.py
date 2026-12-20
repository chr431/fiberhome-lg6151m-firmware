#!/usr/bin/env python3
"""deploy.py - put a new image on the box through the update chain, and judge it.

This is the normal image rung ([dev-loop.md](../../docs/runbooks/dev-loop.md)): no
serial port, no LK trap, and since ADR-0050 (dual-V5 A/B slots) it defaults
to symmetric A/B (`v5.update.v2`): writing the inactive slot directly, one soft
reboot, and a 10-minute `v5trial` auto-rollback guard if `commit` never lands.
Pass `--legacy-v1` only for the older two-phase `boot-update.img` chain.

The flow is seven steps:

  1. lock       the device lock, as for any write
  2. status     what the box runs, its anti-rollback floor, and whether a job is
                pending - read BEFORE anything is pushed, because an image at or
                below the floor is refused by the box after transfer
  3. bundle     tools/build/update_bundle.py create (`--format v2` by default),
                signed with the key in _local/keys/v5-update/
  4. push       push.py over SSH (LAN `192.168.9.1` or `--host 169.254.9.1` over usb0)
  5. apply      v5update apply on the box: verify, flash inactive slot, switch bootctrl, reboot
  6. wait       the box comes back on the new slot (one soft reboot by default);
                --timeout-apply bounds it
  7. audit + commit  boot_audit.py (active-slot aware) at the requested bar, then v5update commit

What it deliberately does not do: build the image, or decide that a failure is
acceptable. `--skip-rows` names rows a venue cannot satisfy tonight; those names
go into the report and into the verdict line, so an exempted pass is never
mistaken for a clean one. On a failed audit the job stays pending on purpose -
`v5update rollback` and `v5update commit` are both still available, and the tool
prints which one it would run.

The drill is not retired: it remains the fallback that writes `p25`/`p26` or
`p38`/`p39` over serial from LK without bootstrapping from an existing OS,
which is what disaster recovery needs. See docs/runbooks/dev-loop.md for the ladder.

Exit codes: 0 deployed and audited at the bar; 1 a step failed or the audit
failed; 3 deployed and booted but the plane did not meet the bar; 2 usage or a
refusal before anything was written.
"""
from __future__ import annotations

import argparse
import csv
import datetime
import json
import os
import pathlib
import re
import subprocess
import sys
import tarfile
import time

import boot_audit
import device_lock
from boot_audit import audit, image_version, sh, ssh

ROOT = boot_audit.ROOT
REMOTE_DIR = "/data/v5/update"
# Phase 2's kernel, as `image_build.py --stages kernel,boot,update-kernel`
# leaves it (signed and padded beside the unsigned image it packs). It used to
# default to `_local/build/update-image/`, a directory built by hand on
# 2026-11-20: after the g18 generation arrived, every bundle still carried that
# g16-DTB kernel (2026-11-25). A default that cannot be that stale build is the
# fix; update_bundle.py then refuses any pair whose DTBs disagree.
UPDATE_KERNEL = ROOT / "out" / "release" / "update-image" / "boot-update.img"
SIGN_KEY = ROOT / "_local" / "keys" / "v5-update" / "update.key"
# Every SSH call deploy makes is root (boot_audit.ssh), so the push must use the
# same identity. push.py's own default is the V5 legacy `toor`, which the
# production image does not have (measured 2026-12-12: both deploy runs needed
# LG_TOOR_USER=root set by hand before push.py would connect).
PUSH_USER = "root"


def boot_candidates(gen, build_root=None):
    """Every directory a generation's boot image has lived in.

    `_local/build/p1-g<N>/` is the g15-g17 layout; g18+ was built into
    `_local/build/g<N>/`, and `image_build.py` / dual-V5 releases copy signed
    `boot-g<N>.img` into `out/release/`. The file name is the identity, the
    directory is history.
    """
    root = pathlib.Path(build_root) if build_root else ROOT / "_local" / "build"
    out = [root / ("p1-g" + gen) / ("boot-g" + gen + ".img"),
           root / ("g" + gen) / ("boot-g" + gen + ".img")]
    if build_root is None:
        out.append(ROOT / "out" / "release" / ("boot-g" + gen + ".img"))
    return out


def boot_generation(boot) -> str | None:
    """The generation a boot image's name carries: boot-g<N>.img."""
    found = re.fullmatch(r"boot-(g[0-9]+)\.img", pathlib.Path(boot).name)
    return found.group(1) if found else None


def file_sha256(path) -> str:
    tools_dir = str(pathlib.Path(__file__).resolve().parents[1])
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    from lglib.hashing import sha256_file
    return sha256_file(path)


# The generation registry (ADR-0046) binds a label to its recipe and to its
# signed image. It is a table, and the table's reader went with the V5 build
# when `main` became the V6 tree, so the read lives here: the row is still
# what a bundle's --boot has to match.
REGISTRY = "configs/kernel/generations.tsv"


def registry_row(home, gen: str) -> dict[str, str] | None:
    """The generation's row of the registry, or None when it has none."""
    path = pathlib.Path(home) / REGISTRY
    if not path.is_file():
        return None
    with path.open(encoding="utf-8") as handle:
        for row in csv.DictReader(handle, delimiter="\t"):
            if (row.get("gen") or "").strip() == gen:
                return {name: (value or "").strip() for name, value in row.items()}
    return None


def registry_refusal(boot, rootfs, version, root=None) -> str:
    """Why this boot image is not a generation of the registry, or "" when it is.

    Until ADR-0046 the bundle took whatever `--boot` named, and the label on
    the box was a generation because flash-state's prose said so. The
    registry (configs/kernel/generations.tsv) is where a generation is bound
    to its recipe and to the signed image; this is read before the lock is
    taken, so a mismatch costs nothing. The image-build record beside the
    rootfs, when there is one, must carry the same generation.
    """
    home = pathlib.Path(root) if root else ROOT
    boot = pathlib.Path(boot)
    gen = boot_generation(boot)
    if gen is None:
        return "%s is not named boot-g<N>.img: a bundle carries a generation" % boot.name
    row = registry_row(home, gen)
    if row is None:
        return ("%s is not in %s: register its build and its signed image first"
                % (gen, REGISTRY))
    if not row["boot_img_sha256"]:
        return ("%s has no signed boot image on record: kernel_generation.py signed"
                " --gen %s --boot-img <image> comes first" % (gen, gen))
    digest = file_sha256(boot)
    if digest != row["boot_img_sha256"]:
        return ("%s is %s and the registry's %s is %s: not the image signed for this generation"
                % (boot.name, digest[:16], gen, row["boot_img_sha256"][:16]))
    record = rootfs.parent / ("image-build-%s.json" % version)
    if record.is_file():
        block = json.loads(record.read_text(encoding="utf-8")).get("kernel")
        if block and (block.get("gen") != gen or block.get("recipe") != row["recipe"]):
            return ("%s was built with %s recipe %s and the bundle carries %s recipe %s"
                    % (record.name, block.get("gen"), str(block.get("recipe"))[:16],
                       gen, row["recipe"][:16]))
        # when the record names the Image it packed, it must be the registry's;
        # a record from a run without the kernel stage names the recipe alone,
        # and the boot image's hash, checked above, is the identity that counts
        packed = (block or {}).get("image", {}).get("sha256")
        if packed and packed != row["image_sha256"]:
            return ("%s packed the Image %s and the registry's %s is %s"
                    % (record.name, packed[:16], gen, row["image_sha256"][:16]))
    return ""


def derive_boot(flash_state=None, build_root=None):
    """Slot A's kernel image, from the file that owns what the slot holds
    (ADR-0015). The last boot-g<N> a flashing row names is the generation
    the device runs; the p1-g16 constant this replaces was one generation
    stale (audit W9.1), and a forgotten --boot would have bundled an old
    kernel with a new p26. Returns (path, generation); raises ValueError
    when the file names no generation at all."""
    path = pathlib.Path(flash_state) if flash_state is not None else (
        ROOT / "_local" / "flash-state.tsv" if (ROOT / "_local" / "flash-state.tsv").is_file()
        else ROOT / "flash-state.tsv"
    )
    text = path.read_text(encoding="utf-8", errors="replace")
    generations = re.findall(r"boot-g(\d+)", text)
    if not generations:
        raise ValueError("no boot-g<N> generation named in %s" % path)
    gen = generations[-1]
    candidates = boot_candidates(gen, build_root)
    for candidate in candidates:
        if candidate.is_file():
            return candidate, gen
    return candidates[0], gen

# Bundle creation shells out to usign, which is a Linux binary built by
# tools/build/usign_build.sh: on Windows it has to run inside the WSL distro that
# builds the images, exactly as rootfs_release.py does. Everything else in this
# tool is host-side.
WSL_FALLBACK = "Ubuntu-24.04"


def wsl_distro() -> str:
    """The distribution the bundle tools run in.

    `LG_WSL_DISTRO` wins. Otherwise the first registered distribution, because
    hardcoding `Ubuntu-24.04` made the bundle step die on any other workstation
    (audit W9.4); the literal is only the last resort for a host where wsl.exe
    cannot be asked - a Linux host never calls this.
    """
    env = os.environ.get("LG_WSL_DISTRO")
    if env:
        return env
    try:
        proc = subprocess.run(["wsl.exe", "-l", "-q"], capture_output=True,
                              text=True, timeout=10)
        for line in proc.stdout.splitlines():
            name = line.replace("\x00", "").strip()
            if name:
                return name
    except (OSError, subprocess.SubprocessError):
        pass
    return WSL_FALLBACK


# Kept for callers that read the resolved name at import time.
WSL_DISTRO = os.environ.get("LG_WSL_DISTRO", WSL_FALLBACK)


def _platform(windows, root):
    """(is this the Windows shape, which repo to resolve against).

    Both are this host's unless a test names them, so the Windows shape - the
    one the workstation runs, and the one that shipped a version string as a
    path twice on 2026-11-20 - can be judged on any host.
    """
    return (os.name == "nt" if windows is None else windows), (pathlib.Path(root) if root else ROOT)


def bundle_command(version, boot, rootfs, bundle, mtk_cert,
                   boot_update=UPDATE_KERNEL, sign_key=SIGN_KEY, windows=None, root=None, ab=True):
    """The creation command, translated for the platform that can run it.

    The two kernel-side inputs default to the build tree's own files and are
    arguments because a host test has to be able to point them at a venue of its
    own: a tool that can only run on the workstation that happens to hold
    _local/build/update-image/ is a tool no gate can judge (2026-11-20, the
    dry-run test's third failure on a Linux clone).
    """
    windows, base = _platform(windows, root)
    translate = (lambda value: wsl_path(value, base)) if windows else str
    pairs = [("--version", version), ("--boot", boot)]
    if ab:
        pairs.append(("--format", "v2"))
    else:
        pairs.append(("--boot-update", boot_update))
    pairs += [("--rootfs", rootfs), ("--key", sign_key), ("--out", bundle)]
    if mtk_cert:
        pairs.append(("--mtk-cert", mtk_cert))
    paths = {"--boot", "--boot-update", "--rootfs", "--key", "--out", "--mtk-cert"}
    inner = ["python3", translate(base / "tools" / "build" / "update_bundle.py"), "create"]
    for flag, value in pairs:
        inner += [flag, translate(value) if flag in paths else str(value)]
    if not mtk_cert:
        inner.append("--no-mtk-cert")
    if not windows:
        return inner
    return ["wsl", "-d", wsl_distro(), "--"] + inner


def verify_command(bundle, windows=None, root=None):
    """The bundle check, run where the usign binary can execute (WSL on Windows).

    `--reuse` used to accept any same-named file over 1 MiB (audit W9.5): a
    truncated or foreign bundle then failed 80 MB later at the box's verify.
    """
    windows, base = _platform(windows, root)
    translate = (lambda value: wsl_path(value, base)) if windows else str
    inner = ["python3", translate(base / "tools" / "build" / "update_bundle.py"),
             "verify", translate(bundle),
             "--usign", translate(base / "_local" / "build" / "usign" / "host" / "usign")]
    if not windows:
        return inner
    return ["wsl", "-d", wsl_distro(), "--"] + inner


def push_user(explicit=""):
    """The account push.py is told: --user, else LG_TOOR_USER, else PUSH_USER.

    The precedence is push.py's own, with `root` where its `toor` default sits:
    the default must be the account the image actually has, and an operator who
    names another one for another box is still obeyed.
    """
    return explicit or os.environ.get("LG_TOOR_USER", "") or PUSH_USER


def push_command(local, remote, user, host=""):
    """The push.py argv: the bundle and the trust key take the same account.

    The account is an argument, not push.py's default, because the default is
    the V5 legacy `toor` and the production image has no such account
    (measured 2026-12-12: `Authentication failed` before either deploy).
    """
    cmd = [sys.executable, str(ROOT / "tools/devkit/push.py"),
           "--local", str(local), "--remote", remote,
           "--user", user, "--yes", "--skip-if-match"]
    if host:
        cmd += ["--host", host]
    return cmd


def apply_dispatched(rc):
    """Did `v5update apply` get past its own refusals?

    Success reboots the box, so the SSH channel dies with 255; a clean exit 0
    is also allowed. Any other code is the box refusing before the reboot
    (bad path, /data full, signature) - the old code recorded that as "phase 1
    dispatched" and then paid the full wait timeout for a reboot that was never
    coming (audit W9.3).
    """
    return rc in (0, 255)


def apply_reached_the_reboot(rc, output=""):
    """Did the apply reach the reboot, whatever the channel's exit code says?

    Success reboots the box, so the channel dies: normally 255, but through the
    Windows/MSYS path the same death arrives as 4294967295 (-1). On 2026-11-22
    that read as "refused before the reboot": the box went on to write phase 2
    and boot the new image while deploy.py released the lock and stopped, and
    the audit and the floor commit had to be run by hand.

    The apply's own last words are the stronger half of the evidence - it says
    "rebooting into phase 2" only after the update kernel is verified on p25 -
    so a dropped channel plus that line is a dispatch on any exit code, and a
    refusal (the floor, a bad signature) prints none of it.
    """
    if rc in (0, 255):
        return True
    low = (output or "").lower()
    return (
        "rebooting into phase 2" in low
        or "rebooting into slot" in low
        or ("upgrade staged on slot " in low and "rebooting" in low)
    )


def wsl_path(text, root=None):
    """A Windows path as WSL sees it: D:/Repo/x becomes /mnt/d/Repo/x.

    A relative path is resolved against the repo first: the tool runs with the
    repo as its working directory, and WSL's own is not that directory. `root`
    is that repo: this host's, or one a test names as a Windows host spells
    it, in which case the repo's own absolute paths are read as its. A path
    with no drive letter in front is given back as it came.

    The drive is looked for in the text itself, before any joining: a path
    that already carries one is complete, and pathlib's join of two such
    paths is not the same on every Python (2026-11-28: right on 3.12.3,
    doubled on the CI runner's)."""
    base = pathlib.Path(root) if root else ROOT
    windows = pathlib.PureWindowsPath(text)
    if not windows.drive:
        path = pathlib.Path(text)
        if not path.is_absolute():
            path = base / path
        elif base != ROOT and path.is_relative_to(ROOT):
            path = base / path.relative_to(ROOT)
        windows = pathlib.PureWindowsPath(path)
        if not windows.drive:
            return text
    drive = windows.drive.rstrip(":").lower()
    return "/mnt/%s%s" % (drive, str(windows)[2:].replace("\\", "/"))


STAGES = {"alpha": 0, "beta": 1, "rc": 2}
VERSION_RE = re.compile(r"(\d+)\.(\d+)\.(\d+)(?:-(alpha|beta|rc)\.(\d+)(?:\.dev\.(\d+))?)?")


def ver_key(version):
    """The box's own ordering (v5update `ver_key`): the charter's ladder.

    alpha.N < beta.N < rc.N < x.y.z, and a dev image sorts below its own
    number. Kept as a pure function because the refusal it powers ("below the
    floor") happens after an 80 MB push if it is wrong, and because the box and
    this tool must agree - the box is the one that refuses, so a disagreement
    here only costs a push.
    """
    m = VERSION_RE.fullmatch(version)
    if not m:
        return None
    major, minor, patch, stage, number, dev = m.groups()
    return (int(major), int(minor), int(patch),
            3 if stage is None else STAGES[stage], int(number or 0),
            1 if dev is None else 0, int(dev or 0))


def next_dev_image(version_key):
    """The dev image one step above `version_key`, for the refusal's advice."""
    major, minor, patch, stage, number, plain, dev = version_key
    if stage == 3:  # the plain release: a dev image is a pre-release, so the next patch opens a ladder
        return "%d.%d.%d-alpha.1.dev.1" % (major, minor, patch + 1)
    name = ("alpha", "beta", "rc")[stage]
    if plain:  # a release at the floor: its own dev images rank below it
        return "%d.%d.%d-%s.%d.dev.1" % (major, minor, patch, name, number + 1)
    return "%d.%d.%d-%s.%d.dev.%d" % (major, minor, patch, name, number, dev + 1)


def plan(version, running, floor, pending, bar):
    """What this session will do, and what it refuses to do. Pure, for the test."""
    steps = []
    if pending and pending != "none":
        return steps, ("a job is pending on the box (%s); `v5update status` names it - "
                       "commit or roll it back first" % pending.split()[0])
    vk, fk = ver_key(version), ver_key(floor)
    if vk is None:
        return steps, "version %r is not a V5 version (x.y.z[-stage.N[.dev.M]])" % version
    if floor and floor != "none" and fk is not None and vk <= fk:
        return steps, ("%s is at or below the anti-rollback floor %s; the box would refuse it "
                       "after the push. Build %s for a dev image"
                       % (version, floor, next_dev_image(fk)))
    steps = ["bundle", "push", "verify", "apply", "wait", "audit(%s)" % bar, "commit"]
    return steps, ""


def box_status(log, host=None):
    p = ssh("v5update status 2>/dev/null", log, 30, host=host) if host else ssh("v5update status 2>/dev/null", log, 30)
    out = {}
    for line in p.stdout.splitlines():
        line = line.strip()
        if "=" in line:
            key, _, value = line.partition("=")
            out[key] = value
    if p.returncode != 0 or not out:
        # A dead or absent v5update used to read as "no floor, no pending"
        # (audit W9.2), and the deploy walked on to an 80 MB push the box
        # would refuse. No answer is a refusal, not a clean slate.
        return None
    out.setdefault("running", "?")
    out.setdefault("floor", "none")
    out.setdefault("pending", "none")
    return out


def wait_for_boot(version, log, timeout_s, host=None):
    """The box reboots (once in symmetric A/B, twice in legacy v1); SSH is gone in between. Return (version, seconds)."""
    started = time.time()
    deadline = started + timeout_s
    saw_up = False
    while time.time() < deadline:
        p = ssh("cat /etc/v5-release 2>/dev/null", log, 15, host=host) if host else ssh("cat /etc/v5-release 2>/dev/null", log, 15)
        if p.returncode == 0:
            m = re.search(r'"version"\s*:\s*"([^"]+)"', p.stdout)
            if m:
                if m.group(1) == version:
                    return m.group(1), round(time.time() - started, 1)
                # up, but still the old pair: the reboot has not started or the
                # update kernel has not run yet.
                saw_up = True
        # One second, not five: the two reboots are the longest fixed costs of a
        # deploy, and a five-second poll spends up to five of them learning that
        # ssh already answers (measured 2026-11-20: 54.6 s of a 273 s run).
        time.sleep(1)
    return ("" if saw_up else "?"), round(time.time() - started, 1)


V6_REMOTE_DIR = "/data/v6/update"


def v6_sysupgrade_version(tar_path: pathlib.Path) -> str:
    """Read version= from CONTROL inside a V6 sysupgrade tarball, else root VERSION."""
    try:
        with tarfile.open(tar_path, "r:*") as tf:
            for member in tf.getmembers():
                if pathlib.Path(member.name).name == "CONTROL" and member.isfile():
                    f = tf.extractfile(member)
                    if f is not None:
                        for line in f.read().decode("utf-8", "replace").splitlines():
                            if line.startswith("version="):
                                return line.split("=", 1)[1].strip()
    except (OSError, tarfile.TarError):
        pass
    return (ROOT / "VERSION").read_text(encoding="utf-8").strip()


def wait_for_v6_boot(expected_version, log, timeout_s=300.0, poll_s=5.0, host=None):
    time.sleep(10)
    deadline = time.time() + timeout_s
    last = ""
    while time.time() < deadline:
        cmd = "cat /etc/lg6151m-release 2>/dev/null || true"
        p = ssh(cmd, log, 15, host=host) if host else ssh(cmd, log, 15)
        if p.returncode == 0 and p.stdout.strip():
            got = boot_audit._parse_v6_release_version(p.stdout)
            if got and got != "?":
                last = got
                if got == expected_version:
                    return got, round(timeout_s - (deadline - time.time()), 1)
        time.sleep(poll_s)
    return last, round(timeout_s, 1)


def deploy_v6(args, log_unused=None):
    sysupgrade = pathlib.Path(args.sysupgrade)
    if not sysupgrade.is_file():
        print("deploy: missing --sysupgrade %s" % sysupgrade, file=sys.stderr)
        return 2
    version = args.version or v6_sysupgrade_version(sysupgrade)
    skip = [s for s in args.skip_rows.split(",") if s]
    host = args.host or None
    user = push_user(args.user)

    if args.dry_run:
        print("deploy: would deploy V6 %s via %s (bar %s, skip %s)"
              % (version, sysupgrade.name, args.bar, ",".join(skip) or "none"))
        return 0

    stamp = datetime.datetime.now().strftime("%Y-%m-%d-%H%M")
    outdir = ROOT / "_local" / "evidence" / (stamp + "-v6-deploy")
    outdir.mkdir(parents=True, exist_ok=True)
    state = {"version": version, "mode": "v6", "bar": args.bar, "skip_rows": skip, "steps": []}
    with open(outdir / "deploy.log", "a", encoding="utf-8") as log:
        def step(name, ok, detail=""):
            state["steps"].append({"step": name, "ok": bool(ok), "detail": detail,
                                   "at": datetime.datetime.now().isoformat(timespec="seconds")})
            print("  %-8s %s %s" % (name, "ok  " if ok else "FAIL", detail), flush=True)

        p = boot_audit.sh([sys.executable, str(ROOT / "tools/devkit/device_lock.py"),
                           "acquire", "--owner", "deploy", "--purpose", "v6 update chain"],
                          log, 30)
        if p.returncode != 0:
            print("deploy: the device lock is held; nothing written", file=sys.stderr)
            return 2
        rc = 0
        heartbeat = device_lock.Heartbeat("deploy").__enter__()
        try:
            sp = (ssh("lg6151m-upgrade status", log, 20, host=host)
                  if host else ssh("lg6151m-upgrade status", log, 20))
            if sp.returncode != 0 or not sp.stdout.strip():
                step("status", False, "lg6151m-upgrade status unreadable")
                print("deploy: lg6151m-upgrade status unreadable; refusing", file=sys.stderr)
                return 2
            step("status", True, sp.stdout.strip().splitlines()[0][:120])

            mk = (ssh("mkdir -p %s" % V6_REMOTE_DIR, log, 20, host=host)
                  if host else ssh("mkdir -p %s" % V6_REMOTE_DIR, log, 20))
            if mk.returncode != 0:
                step("stage", False, "mkdir %s failed" % V6_REMOTE_DIR)
                return 1

            remote_tar = "%s/%s" % (V6_REMOTE_DIR, sysupgrade.name)
            p = sh(push_command(sysupgrade, remote_tar, user, args.host), log, 900)
            step("push", p.returncode == 0, sysupgrade.name)
            if p.returncode != 0:
                return 1

            p = (ssh("lg6151m-upgrade verify %s" % remote_tar, log, 600, host=host)
                 if host else ssh("lg6151m-upgrade verify %s" % remote_tar, log, 600))
            step("verify", p.returncode == 0, (p.stdout or p.stderr or "").strip().splitlines()[-1][:120]
                 if (p.stdout or p.stderr).strip() else "")
            if p.returncode != 0:
                return 1

            p = (ssh("lg6151m-upgrade apply %s" % remote_tar, log, 900, host=host)
                 if host else ssh("lg6151m-upgrade apply %s" % remote_tar, log, 900))
            out_txt = (p.stdout or "") + (p.stderr or "")
            notes = out_txt.strip().splitlines()
            note = notes[-1][:120] if notes else ""
            if not apply_reached_the_reboot(p.returncode, out_txt):
                step("apply", False, "refused before the reboot (rc %d) %s" % (p.returncode, note))
                print("deploy: lg6151m-upgrade apply did not dispatch (rc %d): %s"
                      % (p.returncode, note), file=sys.stderr)
                return 1
            step("apply", True, "v6-ab-ota dispatched (rc %d) %s" % (p.returncode, note))

            got, waited = (wait_for_v6_boot(version, log, args.timeout_apply, host=host)
                           if host else wait_for_v6_boot(version, log, args.timeout_apply))
            step("wait", got == version, "%s after %ss" % (got or "did not answer", waited))
            if got != version:
                print("deploy: the box did not come back on %s; job pending" % version, file=sys.stderr)
                return 1

            result = boot_audit.audit_v6(
                version, log,
                rootfs=args.rootfs or None,
                boot=args.boot or None,
                bar=args.bar,
                deadline_s=args.deadline,
                settle_s=getattr(args, "settle_s", 45.0),
                skip_rows=skip,
                host=host,
            )
            state["audit"] = result
            boot_audit.report(result, log)
            step("audit", result["verdict"] == "ok", "%s (%s s)" % (result["verdict"], result["elapsed_s"]))

            if result["verdict"] == "ok" and not args.no_commit:
                p = (ssh("lg6151m-upgrade commit", log, 120, host=host)
                     if host else ssh("lg6151m-upgrade commit", log, 120))
                step("commit", p.returncode == 0, (p.stdout or "").strip().splitlines()[-1][:120]
                     if p.stdout.strip() else "")
                if p.returncode != 0:
                    return 1
            elif result["verdict"] != "ok":
                rc = 3
            return rc
        finally:
            heartbeat.__exit__(None, None, None)
            sh([sys.executable, str(ROOT / "tools/devkit/device_lock.py"), "release",
                "--owner", "deploy"], log, 30)
            state["finished"] = datetime.datetime.now().isoformat(timespec="seconds")
            (outdir / "state.json").write_text(json.dumps(state, indent=2, sort_keys=True) + "\n",
                                               encoding="utf-8")
            write_report(outdir, state)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--v6", action="store_true", help="deploy a V6 OpenWrt sysupgrade tarball")
    ap.add_argument("--sysupgrade", default="", help="V6 sysupgrade tarball path")
    ap.add_argument("--version", default="", help="expected V6 version override")
    ap.add_argument("--rootfs", default="", help="the target slot rootfs image to deploy")
    ap.add_argument("--boot", default="",
                    help="the target slot boot image to deploy (default: current"
                         " generation derived from _local/flash-state.tsv)")
    ap.add_argument("--boot-update", default=str(UPDATE_KERNEL),
                    help="legacy v1 only: the update kernel carried as boot-update.img")
    ap.add_argument("--sign-key", default=str(SIGN_KEY),
                    help="the usign secret key the bundle is signed with")
    ap.add_argument("--bundle", default="", help="bundle path (default out/update-<version>.v5u)")
    ap.add_argument("--mtk-cert", default="", help="cert1.der: assert both boot images carry it")
    ap.add_argument("--trust-pubkey", default="",
                    help="usign public key the box should verify this bundle against, "
                         "pushed to /data/v5/update/update.pub for verify+apply only "
                         "(the first deploy of an image built with a new update key)")
    ap.add_argument("--host", default="",
                    help="device host IP/hostname (default from sshopts / LG_HOST; use 169.254.9.1 over usb0)")
    ap.add_argument("--user", default="",
                    help="SSH account push.py uses (default LG_TOOR_USER, else %s; "
                         "the production image has no `toor`)" % PUSH_USER)
    ap.add_argument("--bar", choices=sorted(boot_audit.DEADLINES), default="down")
    ap.add_argument("--deadline", type=float, default=None)
    ap.add_argument("--settle-s", type=float, default=60.0)
    ap.add_argument("--hold-s", type=float, default=30.0)
    ap.add_argument("--skip-rows", default="")
    ap.add_argument("--timeout-apply", type=float, default=300.0,
                    help="how long the reboot may take to answer with the new version")
    ap.add_argument("--no-commit", action="store_true", help="leave the job pending")
    ap.add_argument("--reuse", action="store_true", help="reuse an existing bundle of this version")
    ap.add_argument("--ab", action="store_true",
                    help="symmetric A/B OTA (v5.update.v2, now the default)")
    ap.add_argument("--legacy-v1", action="store_true",
                    help="use legacy two-phase v5.update.v1 bundle with boot-update.img")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args(argv)
    if args.v6:
        if not args.sysupgrade:
            ap.error("--sysupgrade is required with --v6")
        return deploy_v6(args)
    if not args.rootfs:
        ap.error("--rootfs is required unless --v6 is set")
    if args.ab and args.legacy_v1:
        ap.error("--ab and --legacy-v1 are mutually exclusive")
    use_ab = not args.legacy_v1
    host = args.host or None
    user = push_user(args.user)
    if args.trust_pubkey and not pathlib.Path(args.trust_pubkey).is_file():
        print("deploy: --trust-pubkey %s is not a file; nothing written"
              % args.trust_pubkey, file=sys.stderr)
        return 2

    rootfs = pathlib.Path(args.rootfs)
    if args.boot:
        boot = pathlib.Path(args.boot)
    else:
        try:
            boot, gen = derive_boot()
        except (OSError, ValueError) as exc:
            print("deploy: cannot derive the slot A kernel: %s" % exc,
                  file=sys.stderr)
            return 2
        if not boot.is_file():
            print("deploy: flash-state names boot-g%s but %s is missing;"
                  " build it or pass --boot"
                  % (gen, " nor ".join(str(p) for p in boot_candidates(gen))),
                  file=sys.stderr)
            return 2
    version = image_version(rootfs)
    bundle = pathlib.Path(args.bundle) if args.bundle else \
        ROOT / "out" / ("update-%s.v5u" % version)
    skip = [s for s in args.skip_rows.split(",") if s]

    stamp = datetime.datetime.now().strftime("%Y-%m-%d-%H%M")
    outdir = ROOT / "_local" / "evidence" / (stamp + "-deploy")
    boot_update = pathlib.Path(args.boot_update)
    sign_key = pathlib.Path(args.sign_key)
    req_inputs = (rootfs, boot, sign_key) if use_ab else (rootfs, boot, boot_update, sign_key)
    for path in req_inputs:
        if not path.is_file():
            print("deploy: missing input %s" % path, file=sys.stderr)
            return 2

    if args.dry_run:
        fmt = "v5.update.v2 (symmetric A/B)" if use_ab else "v5.update.v1 (legacy)"
        print("deploy: would deploy %s with %s (%s, bar %s, skip %s)"
              % (version, boot.name, fmt, args.bar, ",".join(skip) or "none"))
        print("deploy: steps " + " -> ".join(plan(version, "?", "none", "none", args.bar)[0]))
        return 0

    # the label is the registry's, the image is the one it names (ADR-0046):
    # read here, before the lock is taken and before anything is pushed
    refusal = registry_refusal(boot, rootfs, version)
    if refusal:
        print("deploy: " + refusal, file=sys.stderr)
        return 2

    outdir.mkdir(parents=True, exist_ok=True)
    state = {"version": version, "bar": args.bar, "skip_rows": skip, "steps": []}
    with open(outdir / "deploy.log", "a", encoding="utf-8") as log:
        def step(name, ok, detail=""):
            state["steps"].append({"step": name, "ok": bool(ok), "detail": detail,
                                   "at": datetime.datetime.now().isoformat(timespec="seconds")})
            print("  %-8s %s %s" % (name, "ok  " if ok else "FAIL", detail), flush=True)

        p = boot_audit.sh([sys.executable, str(ROOT / "tools/devkit/device_lock.py"),
                           "acquire", "--owner", "deploy", "--purpose", "update chain"],
                          log, 30)
        if p.returncode != 0:
            print("deploy: the device lock is held; nothing written", file=sys.stderr)
            return 2
        rc = 0
        # A deploy can outlive the lock's 900 s staleness window (the
        # identity bar measured ~7 min end to end), so the lock is touched
        # while the run continues - a stale-looking holder is how a second
        # session takes the box over mid-apply (2026-11-21 audit).
        heartbeat = device_lock.Heartbeat("deploy").__enter__()
        try:
            status = box_status(log, host=host) if host else box_status(log)
            if status is None:
                step("status", False, "v5update status unreadable")
                print("deploy: v5update status is unreadable (ssh failed or"
                      " answered nothing); refusing before the push",
                      file=sys.stderr)
                return 2
            state["status_before"] = status
            steps, refusal = plan(version, status["running"], status["floor"],
                                  status["pending"], args.bar)
            if refusal:
                step("status", False, refusal)
                print("deploy: " + refusal, file=sys.stderr)
                return 2
            step("status", True, "running %s, floor %s" % (status["running"], status["floor"]))

            if args.reuse and bundle.is_file() and bundle.stat().st_size > (1 << 20):
                p = sh(verify_command(bundle), log, 300)
                step("bundle", p.returncode == 0,
                     "reused %s (verify rc %d)" % (bundle.name, p.returncode))
                if p.returncode != 0:
                    print("deploy: the existing %s does not verify; remove it or"
                          " drop --reuse to build it again" % bundle.name,
                          file=sys.stderr)
                    return 1
            else:
                p = sh(bundle_command(version, boot, rootfs, bundle, args.mtk_cert,
                                      boot_update, sign_key, ab=use_ab), log, 900)
                step("bundle", p.returncode == 0, "%s (%d B)"
                     % (bundle.name, bundle.stat().st_size if bundle.is_file() else 0))
                if p.returncode != 0:
                    return 1

            push_cmd = push_command(bundle, "%s/%s" % (REMOTE_DIR, bundle.name),
                                    user, args.host)
            p = sh(push_cmd, log, 900)
            step("push", p.returncode == 0, bundle.name)
            if p.returncode != 0:
                return 1

            # The first deploy of an image built against a new update key: the
            # running system still trusts its own /etc/v5/keys/update.pub, so
            # the operator names the key this one bundle is verified with.
            # v5update reads V5_PUBKEY; after apply the new rootfs carries the
            # key itself and later deploys need no override.
            trusted = ""
            if args.trust_pubkey:
                pub = pathlib.Path(args.trust_pubkey)
                if not pub.is_file():
                    step("trust", False, "no such public key: %s" % pub)
                    return 2
                push_pub = push_command(pub, REMOTE_DIR + "/update.pub", user,
                                        args.host)
                p = sh(push_pub, log, 120)
                step("trust", p.returncode == 0, pub.name)
                if p.returncode != 0:
                    return 1
                trusted = "V5_PUBKEY=%s/update.pub " % REMOTE_DIR

            p = (ssh(trusted + "v5update verify %s/%s" % (REMOTE_DIR, bundle.name), log, 600, host=host)
                 if host else ssh(trusted + "v5update verify %s/%s" % (REMOTE_DIR, bundle.name), log, 600))
            step("verify", p.returncode == 0, (p.stdout or "").strip().splitlines()[-1][:120]
                 if p.stdout.strip() else "")
            if p.returncode != 0:
                return 1

            # apply reboots the box: the connection ending is the success signal.
            p = (ssh(trusted + "v5update apply %s/%s" % (REMOTE_DIR, bundle.name), log, 900, host=host)
                 if host else ssh(trusted + "v5update apply %s/%s" % (REMOTE_DIR, bundle.name), log, 900))
            notes = ((p.stdout or "") + (p.stderr or "")).strip().splitlines()
            note = notes[-1][:120] if notes else ""
            if not apply_reached_the_reboot(p.returncode,
                                           (p.stdout or "") + (p.stderr or "")):
                step("apply", False, "refused before the reboot (rc %d) %s"
                     % (p.returncode, note))
                print("deploy: v5update apply did not dispatch (rc %d): %s"
                      % (p.returncode, note), file=sys.stderr)
                return 1
            step("apply", True, "%s dispatched (rc %d) %s"
                 % ("ab-ota" if use_ab else "phase 1", p.returncode, note))

            got, waited = (wait_for_boot(version, log, args.timeout_apply, host=host)
                           if host else wait_for_boot(version, log, args.timeout_apply))
            step("wait", got == version, "%s after %ss" % (got or "did not answer", waited))
            if got != version:
                print("deploy: the box did not come back on %s; the job is still pending "
                      "(v5update status / rollback)" % version, file=sys.stderr)
                return 1

            result = (audit(rootfs, boot, log, bar=args.bar, deadline_s=args.deadline,
                            settle_s=args.settle_s, hold_s=args.hold_s, skip_rows=skip, host=host)
                      if host else audit(rootfs, boot, log, bar=args.bar, deadline_s=args.deadline,
                                         settle_s=args.settle_s, hold_s=args.hold_s, skip_rows=skip))
            state["audit"] = result
            boot_audit.report(result, log)
            step("audit", result["verdict"] == "ok",
                 "%s (%s s)" % (result["verdict"], result["elapsed_s"]))

            if result["verdict"] == "ok" and not args.no_commit:
                p = (ssh("v5update commit", log, 120, host=host)
                     if host else ssh("v5update commit", log, 120))
                step("commit", p.returncode == 0, (p.stdout or "").strip().splitlines()[-1][:120]
                     if p.stdout.strip() else "")
                if p.returncode != 0:
                    return 1
            elif result["verdict"] != "ok":
                rc = 3
                print("deploy: %s - the job is still pending. Judge it: "
                      "`v5update commit` if the box is fine on the new slot, "
                      "`v5update rollback` to go back (no reboot if the box "
                      "already returned by itself)."
                      % result["verdict"], file=sys.stderr)
            return rc
        finally:
            heartbeat.__exit__(None, None, None)
            sh([sys.executable, str(ROOT / "tools/devkit/device_lock.py"), "release",
                "--owner", "deploy"], log, 30)
            state["finished"] = datetime.datetime.now().isoformat(timespec="seconds")
            (outdir / "state.json").write_text(json.dumps(state, indent=2, sort_keys=True) + "\n",
                                               encoding="utf-8")
            write_report(outdir, state)


def write_report(outdir, state):
    rows = ["| step | s | verdict | detail |", "|---|---:|---|---|"]
    first = None
    prev = None
    for s in state.get("steps", []):
        at = datetime.datetime.fromisoformat(s["at"])
        if first is None:
            first = at
        took = (at - prev).total_seconds() if prev is not None else 0.0
        prev = at
        rows.append("| %s | %d | %s | %s |"
                    % (s["step"], round(took), "ok" if s["ok"] else "FAIL", s["detail"]))
    if first is not None and state.get("finished"):
        done = datetime.datetime.fromisoformat(state["finished"])
        rows.append("| **total** | **%d** | | |" % round((done - first).total_seconds()))
    audit_block = ""
    result = state.get("audit")
    if result:
        checks = "\n".join("| %s | %s | %s |" % (n, "ok" if w == g else "MISS", g)
                           for n, w, g in result["checks"])
        rows_block = "".join("- %s\n" % r for r in result["rows"])
        audit_block = ("\n## Audit (%s bar)\n\n| check | verdict | got |\n|---|---|---|\n%s\n"
                       % (result["bar"], checks))
        if rows_block:
            audit_block += "\nRows not ok:\n\n" + rows_block
        if result["skipped"]:
            audit_block += "\nExempted rows: %s\n" % ", ".join(result["skipped"])
    (outdir / "report.md").write_text(
        "# Deploy %s - %s\n\n%s\n%s" % (state.get("version"), outdir.name,
                                          "\n".join(rows), audit_block), encoding="utf-8")


if __name__ == "__main__":
    sys.exit(main())
