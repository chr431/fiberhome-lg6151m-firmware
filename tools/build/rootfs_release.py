#!/usr/bin/env python3
"""Assemble and verify the V5 alpha rootfs image.

Host-only. It never writes a device, never downloads source, and never puts
firmware binaries into git. It starts from an existing base rootfs tree or
squashfs image, overlays the tracked V5 service/config files, writes release
identity and a build manifest, enforces the four-fold p26 gate and the size
budget, then calls mksquashfs with deterministic options.

Overlay roots (`--overlay-root`, repeatable) may carry image-internal
symlinks: a relative link must stay inside the staged tree and exist there, an
absolute link must name a path the assembled image provides. The ADR-0024
compatibility plane, the ca bundle and iproute2 all ship such links
(ld-musl -> libc.so, cert.pem -> /etc/ssl/certs/..., rtstat -> lnstat), and
the rule keeps the original intent: a staged tree cannot smuggle a host path
into the image. `--health-extra` appends tracked registry rows (one file per
new service), and the assembled image's manifests and registry are judged with
the same rules as `make healthcheck` before anything is packed.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MAX_BYTES = 128 * 1024 * 1024
MARGIN = 0.10

# legal-review.md section 3: a release artifact excludes vendor userspace. The
# base is a declared build input, normally the previous release's image, so a
# vendor binary an older base carried cannot be removed by editing the tracked
# overlay - the overlay is a layer on top, not the tree. These two were staged
# by wifi_overlay.py until 2026-11-16 and stayed in the image through that base
# after that (measured on alpha.23 with unsquashfs -ll: iw 141,608 B,
# libnl-tiny.so.1 67,992 B). What replaced them is
# docs/reference/vendor-components.md: v5wifid creates the AP netdevs over
# generic netlink, and nothing else loads libnl-tiny.
VENDOR_BINARIES = ("usr/sbin/iw", "usr/lib/libnl-tiny.so.1")


class VendorBinaryError(RuntimeError):
    pass


def vendor_ban_list(repo: Path) -> tuple:
    """Every vendor-userspace artifact the registry names, as image paths.

    The 2026-11-16 audit's item 2: the ban list was the two hardcoded paths
    above, so a *new* vendor binary staged into an image would have been
    invisible to every gate. docs/reference/vendor-components.md owns the
    registry; its status column decides - "replaced" and "partial" rows
    join the ban automatically (a `lib/X` row bans both `lib/X` and
    `usr/lib/X`, because the vendor rootfs and our image layout disagree on
    the prefix), while "vendor" rows are the recorded floor: the musl
    loader/libc our dynamically linked source-built tools (hostapd, nft)
    still need, and banning them failed the gate on the shipping
    alpha.26.dev.2 image (measured 2026-11-17). The hardcoded pair stays as
    a floor, so a broken parse can only mis-ban, never un-ban.
    """
    paths = set(VENDOR_BINARIES)
    registry = repo / "docs" / "reference" / "vendor-components.md"
    for line in registry.read_text(encoding="utf-8").splitlines():
        cols = [c.strip() for c in line.split("\t")]
        if len(cols) < 6 or "/" not in cols[0] or " " in cols[0] or cols[0].startswith("#"):
            continue
        if not cols[-1].startswith(("replaced", "partial")):
            continue
        paths.add(cols[0])
        if cols[0].startswith("lib/"):
            paths.add("usr/" + cols[0])
    return tuple(sorted(paths))


def strip_vendor(root: Path, ban=VENDOR_BINARIES) -> list[str]:
    """Remove the vendor userspace the base image carries; return what went."""
    removed: list[str] = []
    for rel in ban:
        path = root / rel
        if path.is_symlink() or path.exists():
            path.unlink()
            removed.append(rel)
    return removed


def image_entries(entries: list[str], ban=VENDOR_BINARIES) -> list[str]:
    """The deny-listed paths among `unsquashfs -l` lines, as tree paths."""
    found: list[str] = []
    for line in entries:
        name = line.strip()
        if name.startswith("squashfs-root/"):
            name = name[len("squashfs-root/"):]
        name = name.lstrip("/")
        if name in ban:
            found.append(name)
    return found


def unsquashfs_list(image: Path) -> list[str]:
    proc = subprocess.run(["unsquashfs", "-l", str(image)],
                          capture_output=True, text=True)
    if proc.returncode != 0:
        raise VendorBinaryError(
            "unsquashfs -l failed: " + (proc.stderr.strip() or proc.stdout.strip()))
    return proc.stdout.splitlines()


def verify_image(image: Path, lister=None, ban=VENDOR_BINARIES) -> None:
    """Fail when the release artifact still carries a vendor binary."""
    found = image_entries((lister or unsquashfs_list)(image), ban)
    if found:
        raise VendorBinaryError(
            "release artifact carries vendor userspace: " + ", ".join(found)
            + " (docs/reference/legal-review.md section 3)")


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def run(cmd: list[str], env: dict[str, str] | None = None) -> None:
    proc = subprocess.run(cmd, text=True, capture_output=True, env=env)
    if proc.returncode != 0:
        raise RuntimeError(" ".join(cmd) + ": " + (proc.stderr.strip() or proc.stdout.strip()))


def copy_file(src: Path, dst: Path, mode: int | None = None) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)
    if mode is not None:
        dst.chmod(mode)


def init_from_zero(out: Path, repo: Path) -> list[str]:
    """Create a clean FHS rootfs skeleton from tracked repo/rootfs files."""
    copied: list[str] = []
    for d in (
        "bin", "sbin", "lib", "usr/bin", "usr/sbin", "usr/lib",
        "etc", "etc/init.d", "etc/rc.d", "etc/v5", "etc/dropbear",
        "root", "root/.ssh", "proc", "sys", "dev", "run", "tmp", "mnt", "data",
        "vendor/etc/md",
    ):
        (out / d).mkdir(parents=True, exist_ok=True)
    for rel, mode in (
        ("init", 0o755),
        ("etc/preinit", 0o755),
        ("etc/hostname", 0o644),
        ("etc/hosts", 0o644),
        ("etc/motd", 0o644),
        ("etc/resolv.conf", 0o644),
        ("etc/v5/profile", 0o644),
    ):
        src = repo / "rootfs" / rel
        if src.is_file():
            copy_file(src, out / rel, mode)
            copied.append(str(src.relative_to(repo)))
    for src in sorted((repo / "rootfs/etc/init.d").glob("*")):
        if src.is_file():
            copy_file(src, out / "etc/init.d" / src.name, 0o755)
            copied.append(str(src.relative_to(repo)))
    return copied


def overlay_files(out: Path, repo: Path, profile: str = "dev") -> list[str]:
    copied: list[str] = []
    # Service manifests and declarative configs are tracked in the repository.
    for src in sorted((repo / "rootfs/etc/v5/services").glob("*.svc")):
        copy_file(src, out / "etc/v5/services" / src.name, 0o644)
        copied.append(str(src.relative_to(repo)))
    for src in sorted((repo / "rootfs/etc/v5/cfg").glob("*.json")):
        copy_file(src, out / "etc/v5/cfg" / src.name, 0o644)
        copied.append(str(src.relative_to(repo)))
    for src in sorted((repo / "configs/net").glob("*.json")):
        copy_file(src, out / "etc/v5/net" / src.name, 0o644)
        copied.append(str(src.relative_to(repo)))
    for src in sorted((repo / "configs/wifi").glob("*.conf")):
        copy_file(src, out / "etc/v5/wifi" / src.name, 0o644)
        copied.append(str(src.relative_to(repo)))
    # The gateway GUI's bundle (ADR-0026). Tracked text, served read-only from
    # /usr/share/v5web; webcheck.py gates what may appear in it.
    web_root = repo / "rootfs/usr/share/v5web"
    if web_root.is_dir():
        for src in sorted(p for p in web_root.rglob("*") if p.is_file()):
            # The sleeve is the repository's: "rootfs/" names the tree, it is not
            # part of the image path. This used to be out / src.relative_to(repo),
            # which put the bundle one directory deep (measured 2026-11-19 on
            # alpha.33.dev.1: /rootfs/usr/share/v5web inside the squashfs, where
            # --www /usr/share/v5web would never find it).
            rel = src.relative_to(web_root)
            copy_file(src, out / "usr/share/v5web" / rel, 0o644)
            copied.append(str(src.relative_to(repo)))
    # The storage budget table: v5disk reads it, storagecheck.py validates it,
    # and docs/reference/storage-budget.md owns the numbers (ADR-0017).
    for src in sorted((repo / "configs/storage").glob("*.tsv")):
        copy_file(src, out / "etc/v5/storage" / src.name, 0o644)
        copied.append(str(src.relative_to(repo)))
    # The health check registry: v5health reads it, healthcheck.py validates
    # it, and docs/archive/reference/health-plane.md owns the thresholds (ADR-0018).
    for src in sorted((repo / "configs/health").glob("*.tsv")):
        copy_file(src, out / "etc/v5/health" / src.name, 0o644)
    # The time service's server list (configs/time/servers.conf is the owner;
    # docs/reference/time-service.md records the policy).
    for src in sorted((repo / "configs/time").glob("*.conf")):
        copy_file(src, out / "etc/v5/time" / src.name, 0o644)
        copied.append(str(src.relative_to(repo)))
    for src in sorted((repo / "src/v5wifi").glob("*.sh")):
        copy_file(src, out / "usr/sbin" / src.name, 0o755)
        copied.append(str(src.relative_to(repo)))
    # The modem bring-up script is tracked source: it owns the dial and must
    # not depend on anything under /data/v5/bin (that path held the vendor
    # client's script before 2026-11-12).
    for src in sorted((repo / "src/lg6151m-modem").glob("*.sh")):
        copy_file(src, out / "usr/sbin" / src.name, 0o755)
        copied.append(str(src.relative_to(repo)))
    # The mount point of the modem's operator data - the R: drive of the file
    # service, the vendor rootfs's vendor/etc/md (ADR-0049). The tree itself
    # is the vendor's and is never packed: lg6151m-modem-up.sh binds it there
    # read-only at boot. The rootfs is a read-only squashfs, so an empty
    # directory in the image is the only place the bind can land.
    (out / "vendor/etc/md").mkdir(parents=True, exist_ok=True)
    copied.append("dir:vendor/etc/md")
    # The update chain's phase-1 script and the public half of its signing
    # key (ADR-0025): tracked sh like S98v5boot, while the private key stays
    # in _local/keys and has no image path at all.
    # Tracked device scripts that no compiler produces: the control plane's
    # appliers (ADR-0032) live beside the daemon that runs them. A control
    # whose program is missing answers 501 to every save, which is exactly the
    # state the WiFi page was in until this block existed - the script was
    # tracked and never installed (measured 2026-11-20 on dev.12:
    # /usr/sbin/v5wifi-apply.sh absent, so a "wifi" POST had nothing to run).
    for src in sorted((repo / "rootfs/usr/sbin").glob("*.sh")):
        copy_file(src, out / "usr/sbin" / src.name, 0o755)
        copied.append(str(src.relative_to(repo)))
    update = repo / "rootfs/usr/sbin/v5update"
    if update.is_file():
        copy_file(update, out / "usr/sbin/v5update", 0o755)
        copied.append("rootfs/usr/sbin/v5update")
    # The reset tool (ADR-0043) is v5update's sibling: tracked sh, no suffix,
    # and reached by name from S08v5reset and the Reset key's daemon - so it
    # is named here rather than left to the *.sh glob above.
    reset = repo / "rootfs/usr/sbin/v5reset"
    if reset.is_file():
        copy_file(reset, out / "usr/sbin/v5reset", 0o755)
        copied.append("rootfs/usr/sbin/v5reset")
    # The dual-slot A/B tool (ADR-0050): tracked sh, no suffix, reached by
    # operators over SSH and by the Phase 2 updater.
    slot_tool = repo / "rootfs/usr/sbin/v5slot"
    if slot_tool.is_file():
        copy_file(slot_tool, out / "usr/sbin/v5slot", 0o755)
        copied.append("rootfs/usr/sbin/v5slot")
    trial_tool = repo / "rootfs/usr/sbin/v5trial"
    if trial_tool.is_file():
        copy_file(trial_tool, out / "usr/sbin/v5trial", 0o755)
        copied.append("rootfs/usr/sbin/v5trial")
    irq_tool = repo / "rootfs/usr/sbin/v5irq"
    if irq_tool.is_file():
        copy_file(irq_tool, out / "usr/sbin/v5irq", 0o755)
        copied.append("rootfs/usr/sbin/v5irq")
    # The operator-key stager (ADR-0058) has no .sh suffix, so the glob above
    # does not reach it; it is named here like v5update/v5reset/v5slot.
    ssh_keys = repo / "rootfs/usr/sbin/v5ssh-keys"
    if ssh_keys.is_file():
        copy_file(ssh_keys, out / "usr/sbin/v5ssh-keys", 0o755)
        copied.append("rootfs/usr/sbin/v5ssh-keys")
    # What a reset removes: v5reset reads it, tests/unit/test_reset_paths.py
    # keeps it equal to the persisted paths the image's code names, and
    # docs/adr/0043-reset-key.md owns the decision.
    for src in sorted((repo / "configs/reset").glob("*.tsv")):
        copy_file(src, out / "etc/v5/reset" / src.name, 0o644)
        copied.append(str(src.relative_to(repo)))
    for src in sorted((repo / "rootfs/etc/v5/keys").glob("*.pub")):
        copy_file(src, out / "etc/v5/keys" / src.name, 0o644)
        copied.append(str(src.relative_to(repo)))
    # The service-name database. libc answers a port-by-name lookup from
    # /etc/services and BusyBox asks by name - wget looks up http, https, ftp
    # or ftps before it connects, telnet looks up telnet, rdate looks up time
    # - so with no file each of them dies with "bad port '<name>'". That is
    # what every image did until dev.21: wget could not fetch one URL
    # (measured 2026-11-23). The file is new, and a new file reaches the
    # layered image only by being named here.
    services = repo / "rootfs/etc/services"
    if services.is_file():
        copy_file(services, out / "etc/services", 0o644)
        copied.append(str(services.relative_to(repo)))
    # Identity and access. The base image carries the vendor root password hash
    # on both root and toor (found on the device 2026-11-10), so the tracked
    # locked shadow must overlay it, and SSH must work by key only. The group
    # file goes with them: an account the tree adds (the plugin's, ADR-0054)
    # is a passwd line and a group line, and without the second the box showed
    # `gid=940` with no name (alpha.43.dev.7, found 2026-12-05).
    for rel, mode in (("etc/passwd", 0o644), ("etc/shadow", 0o600), ("etc/group", 0o644)):
        src = repo / "rootfs" / rel
        if src.is_file():
            copy_file(src, out / rel, mode)
            copied.append(str(src.relative_to(repo)))
    # rcS is tracked as well and owns the P1 LAN fallback and the boot marker;
    # without this the image keeps the base image's stale copy (found on
    # 2026-11-11 when a fixed rcS never reached the image).
    rcs = repo / "rootfs/etc/init.d/rcS"
    if rcs.is_file():
        copy_file(rcs, out / "etc/init.d/rcS", 0o755)
        copied.append(str(rcs.relative_to(repo)))
    # The shutdown action inittab runs (etc/init.d/v5shutdown): tracked sh like
    # rcS, and named here for the same reason - the base image has no such
    # file, so a table that points at a script the layer does not carry would
    # unmount nothing.
    shutdown = repo / "rootfs/etc/init.d/v5shutdown"
    if shutdown.is_file():
        copy_file(shutdown, out / "etc/init.d/v5shutdown", 0o755)
        copied.append(str(shutdown.relative_to(repo)))
    # inittab owns the supervisor's single start point (the v5super respawn
    # line). Without this the image keeps the base image's stale copy - the
    # 2026-11-13 supervisor storm came from exactly that: a P2 base inittab
    # respawning v5super while rc.d started a second one.
    inittab = repo / "rootfs/etc/inittab"
    if inittab.is_file():
        copy_file(inittab, out / "etc/inittab", 0o644)
        copied.append(str(inittab.relative_to(repo)))
    copied.extend(install_operator_keys(out, repo, profile))
    if profile == "prod":
        for rel in ("etc/dropbear/authorized_keys", "root/.ssh/authorized_keys"):
            p = out / rel
            if p.exists() or p.is_symlink():
                raise RuntimeError("prod image still carries " + rel)

    # Optional P5 read-only init script; never starts md1 by default.
    optional = repo / "rootfs/etc/init.d/v5modemd"
    if optional.is_file():
        copy_file(optional, out / "etc/init.d/v5modemd", 0o755)
        copied.append(str(optional.relative_to(repo)))
    # rc.d service scripts: rcS runs /etc/rc.d/S* in name order. S35lan is the
    # LAN side (WiFi AP, br-lan, NAT, DHCP) and must follow S30modem so the
    # bearer its NAT rules name already exists.
    for s in sorted((repo / "rootfs/etc/rc.d").glob("S*")):
        copy_file(s, out / "etc/rc.d" / s.name, 0o755)
        copied.append(str(s.relative_to(repo)))
    # Retired boot scripts that older base images still carry: deleting them
    # from the tracked tree cannot reach through the layering, so remove them
    # explicitly. S06v5super: the supervisor has exactly one start point
    # (the inittab respawn line) since 2026-11-13 - two supervisors caused a
    # restart storm on every boot. S10network: it put the LAN address on the
    # eth0 *member port* from /data/v5/etc/network.conf, the alpha.10 defect
    # that S35lan now owns and that the bridge must be the only owner of; the
    # port is a WAN port since alpha.17 and must never hold a LAN address.
    for stale in ("etc/rc.d/S06v5super", "etc/rc.d/S10network", "etc/rc.d/S38usb"):
        p = out / stale
        if p.exists():
            p.unlink()
            copied.append("removed:" + stale)
    return copied


OVERLAY_META = ("manifest.json", "SHA256SUMS")


def overlay_modes(src: Path) -> dict[str, int]:
    """Modes declared by <src>/manifest.json, so a Windows host keeps them.

    NTFS does not carry Unix permission bits, so guessing 0755 from st_mode
    would strip the executable bit off hostapd and nft when the image is
    assembled on Windows. The overlay's own manifest is the owner of that
    fact; a tree without one falls back to the source bits.
    """
    modes: dict[str, int] = {}
    manifest = src / "manifest.json"
    if not manifest.is_file():
        return modes
    try:
        data = json.loads(manifest.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return modes
    for item in data.get("items", []):
        try:
            modes[str(item["path"])] = int(str(item["mode"]), 8)
        except (KeyError, TypeError, ValueError):
            continue
    return modes


def _image_link_ok(src: Path, out: Path, link: Path, target: str) -> bool:
    """A staged link may only point at something the image itself provides."""
    if target.startswith("/"):
        return (out / target.lstrip("/")).exists()
    resolved = (link.parent / target).resolve()
    try:
        resolved.relative_to(src.resolve())
    except ValueError:
        return False
    return resolved.exists()


def overlay_tree(out: Path, src: Path) -> list[dict[str, object]]:
    """Copy a prepared tree (for example the WiFi overlay) into the image.

    The tree is built by one owner (tools/build/wifi_overlay.py) from pinned
    inputs; this function only copies it and records what landed. Files are
    copied first and links second, so an absolute link may name a file the
    same tree provides (cert.pem -> /etc/ssl/certs/ca-certificates.crt). A
    link whose target is not provided by the image is refused: the image must
    not depend on anything that only resolves on this host. A base image may
    carry a symlink where the overlay provides a file (the musl runtime is
    `libc.so -> ld-musl-aarch64.so.1` in the base); the link is replaced, never
    written through, or the payload would land on the link's old target.
    The overlay's manifest.json/SHA256SUMS describe the overlay itself and are
    not payload, so they are not copied.
    """
    if not src.is_dir():
        raise RuntimeError("overlay root is not a directory: " + str(src))
    declared = overlay_modes(src)
    rows: list[dict[str, object]] = []
    links: list[Path] = []
    for p in sorted(src.rglob("*")):
        rel = p.relative_to(src)
        if str(rel) in OVERLAY_META or rel.parts[0] == "host":
            continue
        if p.is_symlink():
            links.append(rel)
            continue
        if p.is_dir():
            continue
        if not p.is_file():
            raise RuntimeError("overlay root contains a special file: " + str(rel))
        dst = out / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        if dst.is_symlink():
            dst.unlink()
        shutil.copyfile(p, dst)
        mode = declared.get(str(rel))
        if mode is None:
            mode = 0o755 if p.stat().st_mode & 0o111 else 0o644
        dst.chmod(mode)
        rows.append({"path": str(rel), "bytes": p.stat().st_size,
                     "sha256": sha256(p), "mode": "%04o" % mode})
    for rel in links:
        link = src / rel
        target = os.readlink(link)
        if not _image_link_ok(src, out, link, target):
            raise RuntimeError(
                "overlay root symlink does not resolve in the image: %s -> %s"
                % (rel, target))
        dst = out / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        if dst.is_symlink() or dst.exists():
            dst.unlink()
        os.symlink(target, dst)
        rows.append({"path": str(rel), "link": target})
    return rows


def apply_health_extra(out: Path, files: list[Path]) -> list[dict[str, str]]:
    """Append tracked registry rows to the image's health table.

    A manifest that ships must ship with its row (ADR-0018 rule 4). A staged
    tree such as the ADR-0024 plane carries its own manifest, and its row
    lives in a tracked file next to it; `--health-extra` is how the pair
    reaches the image together. Rows are appended to the assembled tree only:
    the repository table never grows, so an image without the plane never
    carries a row for a service it does not run.
    """
    added: list[dict[str, str]] = []
    if not files:
        return added
    table = out / "etc/v5/health/checks.tsv"
    if not table.is_file():
        raise RuntimeError("no health registry in the image: " + str(table))
    lines = table.read_text(encoding="utf-8").splitlines()
    header: list[str] | None = None
    for line in lines:
        if line.strip() and not line.startswith("#"):
            header = line.split("\t")
            break
    if header is None:
        raise RuntimeError("health registry has no header: " + str(table))
    ids = {
        line.split("\t")[0]
        for line in lines[1:]
        if line.strip() and not line.startswith("#")
    }
    for path in files:
        for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            if not line.strip() or line.startswith("#"):
                continue
            cells = line.split("\t")
            if len(cells) != len(header):
                raise RuntimeError("%s:%d: expected %d columns, got %d"
                                   % (path, number, len(header), len(cells)))
            if cells[0] in ids:
                raise RuntimeError("%s:%d: duplicate id %s" % (path, number, cells[0]))
            ids.add(cells[0])
            lines.append(line)
            added.append({"path": str(path), "id": cells[0]})
    table.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return added


def image_registry_gate(out: Path) -> int:
    """Judge the assembled image's health registry with healthcheck's rules.

    `healthcheck.py` gates the repository tree; an image can add a manifest
    (an overlay root) or a row (`--health-extra`) the repository never saw.
    This runs the same parser and the same `check()` over the image, so
    "every shipped manifest has its row" holds for what actually ships.
    """
    spec = importlib.util.spec_from_file_location(
        "v5_healthcheck", ROOT / "tools" / "check" / "healthcheck.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    manifest_dir = out / "etc/v5/services"
    table = out / "etc/v5/health/checks.tsv"
    storage = out / "etc/v5/storage/classes.tsv"
    for path in (manifest_dir, table, storage):
        if not path.exists():
            raise RuntimeError("image is missing " + str(path))
    rows, rate = module.parse_table(table)
    manifests = module.parse_manifests(manifest_dir)
    reserve, partition = module.parse_storage_scalars(storage)
    errors = module.check(rows, rate, manifests, reserve, partition)
    if errors:
        raise RuntimeError("image health registry failed: " + "; ".join(errors))
    return len(rows)


def copy_licenses(out: Path, repo: Path) -> list[str]:
    """Ship the notice bundle: NOTICE, LICENSE and every LICENSES/ text."""
    dest = out / "usr/share/licenses/v5"
    copied: list[str] = []
    sources = [repo / "NOTICE", repo / "LICENSE"]
    if (repo / "LICENSES").is_dir():
        sources += sorted((repo / "LICENSES").glob("*"))
    for src in sources:
        if src.is_file():
            copy_file(src, dest / src.name, 0o644)
            copied.append(str(src.relative_to(repo)))
    return copied


def copy_bins(out: Path, bin_dirs: list[Path]) -> list[dict[str, object]]:
    rows: list[dict[str, object]] = []
    for directory in bin_dirs:
        for src in sorted(directory.iterdir()):
            if not src.is_file() or src.name.startswith("."):
                continue
            dst = out / "usr/sbin" / src.name
            # A base image may carry dropbearkey -> dropbear; copying through
            # the link would overwrite the server with the key tool.
            if dst.is_symlink():
                dst.unlink()
            copy_file(src, dst, 0o755)
            rows.append({"path": f"usr/sbin/{src.name}", "bytes": src.stat().st_size, "sha256": sha256(src)})
    return rows


def write_identity(out: Path, args) -> None:
    (out / "etc/v5-release").write_text(json.dumps({
        "schema": "v5.release-identity.v1",
        "version": args.version,
        "git_sha": args.git_sha,
        "dirty": bool(args.dirty),
        "build_time": args.build_time,
        "profile": args.profile,
        "builder": args.builder,
        "sbom_sha256": args.sbom_sha256,
    }, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
    manifest = {
        "schema": "v5.rootfs.release.v1",
        "version": args.version,
        "git_sha": args.git_sha,
        "profile": args.profile,
        "build_time": args.build_time,
        "builder": args.builder,
        "sbom_sha256": args.sbom_sha256,
    }
    (out / "etc/v5/build.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n",
                                          encoding="utf-8", newline="\n")


def gate(out: Path) -> dict[str, object]:
    proc = subprocess.run([sys.executable, str(ROOT / "tools/devkit/p26_gate.py"),
                           "--root", str(out), "--json"], text=True, capture_output=True)
    if proc.returncode != 0:
        raise RuntimeError("four-fold p26 gate failed: " + (proc.stdout + proc.stderr).strip())
    return json.loads(proc.stdout)


def tree_size(out: Path) -> tuple[int, int]:
    total = files = 0
    for p in out.rglob("*"):
        if p.is_file() and not p.is_symlink():
            total += p.stat().st_size
            files += 1
    return total, files


sys.path.insert(0, str(Path(__file__).resolve().parent))
from rootfs import install_busybox, read_applets  # noqa: E402  (the tree builder owns the layout)


def prune_stale_applets(root: Path, applets: set) -> list:
    """Remove busybox applet links the new BusyBox no longer installs.

    The base image is the previous release, and an overlay is a layer on top:
    replacing `bin/busybox` with one built without an applet leaves the old
    link behind, so `/bin/ip` resolves to a BusyBox that answers "applet not
    found" while the real toolkit sits at `/sbin/ip`. Measured 2026-11-18 on
    alpha.29: `/bin/ip -> busybox` (an applet) and `/sbin/ip` (iproute2
    6.18.0), and CONFIG_FEATURE_PREFER_APPLETS made every ash script run the
    applet regardless of PATH - two implementations of one fact. The applet
    list the BusyBox build writes (<out>.links) is the authority for what the
    new binary answers, so a link whose name is not in it goes.
    """
    removed: list = []
    for sub in ("bin", "sbin", "usr/bin", "usr/sbin"):
        d = root / sub
        if not d.is_dir():
            continue
        for p in sorted(d.iterdir()):
            if not p.is_symlink():
                continue
            target = os.readlink(p)
            resolved = (p.parent / target).resolve() if not target.startswith("/") else Path(target)
            if resolved.name != "busybox":
                continue
            if p.name in applets:
                continue
            p.unlink()
            removed.append(f"{sub}/{p.name}")
    return removed



def install_operator_keys(out: Path, repo: Path, profile: str) -> list[str]:
    """A dev image keeps the baked login keys; a prod image carries none.

    The base image may already carry both files, so prod removes them instead
    of only skipping the copy. This dropbear is built with
    AuthorizedKeysFile=/etc/dropbear/authorized_keys (verified on the device
    2026-11-10); ~/.ssh alone is not read. A prod operator stages their key
    through /usr/sbin/v5ssh-keys (ADR-0058).
    """
    paths = ("root/.ssh/authorized_keys", "etc/dropbear/authorized_keys")
    if profile == "dev":
        actions = []
        for rel in paths:
            src = repo / "rootfs" / rel
            if not src.is_file():
                continue
            dst = out / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            copy_file(src, dst, 0o600)
            actions.append("+" + rel)
        sshdir = out / "root/.ssh"
        if sshdir.is_dir():
            sshdir.chmod(0o700)
        return actions
    actions = []
    for rel in paths:
        dst = out / rel
        if dst.exists() or dst.is_symlink():
            dst.unlink()
            actions.append("-" + rel)
    return actions


def build(args) -> int:
    repo = args.repo.resolve()
    work = Path(tempfile.mkdtemp(prefix="v5-alpha7-rootfs-", dir=args.tmp_root))
    out = work / "root"
    try:
        zero_files: list[str] = []
        if args.from_zero:
            if not args.busybox or not args.applet_list:
                raise RuntimeError("--from-zero requires --busybox and --applet-list")
            zero_files = init_from_zero(out, repo)
        elif args.base_image:
            run(["unsquashfs", "-no-progress", "-d", str(out), str(args.base_image.resolve())])
        elif args.base_root:
            shutil.copytree(args.base_root.resolve(), out, symlinks=True)
        else:
            raise RuntimeError("choose --base-image, --base-root, or --from-zero")
        overlays = zero_files + overlay_files(out, repo, args.profile)
        # The base image's own vendor userspace goes before anything is packed:
        # this is the only place that sees the assembled tree (see VENDOR_BINARIES).
        ban = vendor_ban_list(repo)
        stripped = strip_vendor(out, ban)
        overlays.extend("removed:" + rel for rel in stripped)
        tree: list[dict[str, object]] = []
        for root in args.overlay_root or []:
            tree.extend(overlay_tree(out, Path(root).resolve()))
        # After the overlays, so this sees the BusyBox that is going in, not the
        # one the base image carried.
        applets_installed = 0
        applets_removed: list = []
        if args.busybox:
            # Install the new BusyBox and its links, then drop links the new
            # binary does not answer: an overlay adds files, it cannot delete
            # the previous release's applet symlink.
            applet_names = read_applets(Path(args.applet_list).resolve())
            install_busybox(out, Path(args.busybox).resolve(), applet_names)
            applets_installed = len(applet_names)
            applets_removed = prune_stale_applets(out, set(applet_names))
            overlays.extend("removed:" + rel for rel in applets_removed)
        bins = copy_bins(out, [Path(p).resolve() for p in args.bin_dir])
        licenses = copy_licenses(out, repo)
        health_extra = apply_health_extra(
            out, [Path(p).resolve() for p in args.health_extra])
        registry_rows = image_registry_gate(out)
        write_identity(out, args)
        gate_result = gate(out)
        used, files = tree_size(out)
        if used > int(MAX_BYTES * (1 - MARGIN)):
            raise RuntimeError(f"rootfs budget exceeded: {used} bytes")
        manifest = json.loads((out / "etc/v5/build.json").read_text(encoding="utf-8"))
        base_entry = (
            {"mode": "from-zero"} if args.from_zero else
            {"path": (args.base_image or args.base_root).name,
             "sha256": sha256(args.base_image or args.base_root)
             if (args.base_image or args.base_root).is_file() else None}
        )
        manifest.update({
            "base": base_entry,
            "overlay_files": overlays,
            "vendor_binaries_removed": stripped,
            "operator_keys": "dev" if args.profile == "dev" else "none",
            "stale_applets_removed": applets_removed,
            "applets_installed": applets_installed,
            "overlay_tree": tree,
            "binaries": bins,
            "licenses": licenses,
            "health_extra": health_extra,
            "registry_rows": registry_rows,
            "files": files,
            "bytes": used,
            "limit_bytes": MAX_BYTES,
            "margin_bytes": MAX_BYTES - used,
            "four_fold_gate": gate_result,
        })
        (out / "etc/v5/build.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n",
                                              encoding="utf-8", newline="\n")
        image = args.squashfs.resolve()
        image.parent.mkdir(parents=True, exist_ok=True)
        if image.exists():
            image.unlink()
        # mksquashfs refuses SOURCE_DATE_EPOCH together with -fstime.
        squash_env = dict(os.environ)
        squash_env.pop("SOURCE_DATE_EPOCH", None)
        # -fstime pins only the superblock; without -all-time every inode
        # keeps its staging mtime, and two builds of the same tree differ
        # (measured 2026-11-19: identical args, two shas).
        # ZSTD level 19 preserves compact partition footprint (~26-28 MiB under
        # the 115 MiB ceiling) while decompressing several times faster than XZ
        # on the 4x Cortex-A55 SoC (kernel has CONFIG_SQUASHFS_ZSTD=y + PERCPU).
        run(["mksquashfs", str(out), str(image), "-noappend", "-comp", "zstd",
             "-Xcompression-level", "19", "-b", "131072",
             "-all-root", "-no-exports", "-no-progress", "-processors", "1",
             "-all-time", str(args.epoch), "-fstime", str(args.epoch)], squash_env)
        if image.stat().st_size > int(MAX_BYTES * (1 - MARGIN)):
            raise RuntimeError("squashfs budget exceeded")
        # The tree above is what we meant to pack; this is what we packed.
        verify_image(image, ban=ban)
        result = {
            "ok": True,
            "image": str(image),
            "bytes": image.stat().st_size,
            "sha256": sha256(image),
            "tree": {"bytes": used, "files": files},
            "gate": gate_result,
            "binary_count": len(bins),
            "vendor_binaries_removed": stripped,
            "operator_keys": "dev" if args.profile == "dev" else "none",
            "stale_applets_removed": applets_removed,
            "applets_installed": applets_installed,
        }
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n",
                                   encoding="utf-8", newline="\n")
        print(json.dumps(result, indent=2, sort_keys=True))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


def selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        base = tmp / "base"
        (base / "etc/init.d").mkdir(parents=True)
        (base / "etc/rc.d").mkdir(parents=True)
        (base / "etc/init.d/rcS").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        (base / "etc/passwd").write_text("toor:x:0:0:root:/:/bin/sh\n", encoding="utf-8")
        (base / "etc/shadow").write_text("toor:*:1::::::\n", encoding="utf-8")
        (base / "etc/rc.d/S98v5boot").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        assert gate(base)["pass"] is True
        assert tree_size(base)[1] >= 4
        # Vendor userspace: the base image carries it, the overlay cannot remove
        # it (it is a layer, not the tree), and the packed image is re-checked.
        (base / "usr/sbin").mkdir(parents=True)
        (base / "usr/lib").mkdir(parents=True)
        (base / "usr/sbin/iw").write_bytes(b"vendor")
        (base / "usr/lib/libnl-tiny.so.1").write_bytes(b"vendor")
        (base / "usr/sbin/v5wifid").write_bytes(b"ours")
        assert strip_vendor(base) == ["usr/sbin/iw", "usr/lib/libnl-tiny.so.1"], "strip"
        assert not (base / "usr/sbin/iw").exists()
        assert (base / "usr/sbin/v5wifid").exists(), "strip took a source-built tool"
        assert strip_vendor(base) == [], "second strip must be a no-op"
        reg_ban = vendor_ban_list(Path(__file__).resolve().parents[2])
        assert "usr/sbin/iw" in reg_ban and "usr/lib/libnl-tiny.so.1" in reg_ban, "floor"
        assert "usr/lib/libnvram.so" in reg_ban and "usr/lib/libccci.so" in reg_ban, "partial rows are banned"
        for kept in ("usr/lib/ld-musl-aarch64.so.1", "lib/libc.so", "lib/libgcc_s.so.1"):
            assert kept not in reg_ban, "vendor floor must not be banned: " + kept
        assert len(reg_ban) >= 8, "registry parse slipped" 
        assert image_entries(["squashfs-root/usr/sbin/iw",
                              "squashfs-root/usr/sbin/v5wifid"]) == ["usr/sbin/iw"]
        verify_image(tmp / "none.img", lister=lambda p: ["squashfs-root/usr/sbin/v5wifid"])
        try:
            verify_image(tmp / "none.img",
                         lister=lambda p: ["squashfs-root/usr/lib/libnl-tiny.so.1"])
        except VendorBinaryError:
            pass
        else:
            raise AssertionError("verify_image accepted a vendor binary")
        # overlay_tree: copies modes, refuses symlinks.
        ov = tmp / "ov"
        (ov / "usr/sbin").mkdir(parents=True)
        tool_file = ov / "usr/sbin/tool"
        tool_file.write_text("#!/bin/sh\n", encoding="utf-8")
        tool_file.chmod(0o755)
        (ov / "lib/firmware").mkdir(parents=True)
        (ov / "lib/firmware/blob.bin").write_bytes(b"firmware")
        (ov / "manifest.json").write_text(json.dumps({"items": [
            {"path": "usr/sbin/tool", "mode": "0755",
             "sha256": sha256(ov / "usr/sbin/tool")},
            {"path": "lib/firmware/blob.bin", "mode": "0644",
             "sha256": sha256(ov / "lib/firmware/blob.bin")},
        ]}), encoding="utf-8")
        dest = tmp / "dest"
        rows = overlay_tree(dest, ov)
        assert len(rows) == 2, rows
        assert {r["path"]: r["mode"] for r in rows} == {
            "usr/sbin/tool": "0755", "lib/firmware/blob.bin": "0644"}, rows
        if os.name != "nt":
            assert stat.S_IMODE((dest / "usr/sbin/tool").stat().st_mode) == 0o755
            assert stat.S_IMODE((dest / "lib/firmware/blob.bin").stat().st_mode) == 0o644
        # overlay_tree: copies modes, accepts image-internal symlinks and
        # refuses links that only resolve on this host (the ADR-0024 plane
        # and the ca bundle ship links of the accepted kind).
        (ov / "link").symlink_to("usr/sbin/tool")
        rows = overlay_tree(dest, ov)
        assert any(r.get("link") == "usr/sbin/tool" for r in rows), rows
        assert (dest / "link").is_symlink()
        (ov / "escape").symlink_to("../outside")
        try:
            overlay_tree(dest, ov)
        except RuntimeError as exc:
            assert "does not resolve in the image" in str(exc), exc
        else:
            raise AssertionError("overlay_tree accepted a host-resolving symlink")
    print("rootfs_release selftest: OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--repo", type=Path, default=ROOT)
    ap.add_argument("--base-image", type=Path)
    ap.add_argument("--base-root", type=Path)
    ap.add_argument("--from-zero", action="store_true",
                    help="assemble a clean rootfs from zero without --base-image or --base-root")
    ap.add_argument("--bin-dir", action="append", default=[])
    ap.add_argument("--overlay-root", action="append", default=[],
                    help="prepared tree to copy into the image (repeatable); "
                         "image-internal symlinks are allowed and validated")
    ap.add_argument("--busybox", type=Path, default=None,
                    help="install this BusyBox binary (with --applet-list)")
    ap.add_argument("--applet-list", type=Path, default=None,
                    help="the BusyBox build's .links list; with --busybox it "
                         "installs the links and removes the stale ones")
    ap.add_argument("--health-extra", action="append", default=[],
                    help="tracked registry row file appended to the image's "
                         "checks.tsv; use with the overlay that ships its manifest")
    ap.add_argument("--squashfs", type=Path)
    ap.add_argument("--report", type=Path)
    ap.add_argument("--version", default="5.0.0-alpha.7")
    ap.add_argument("--git-sha", default="unknown")
    ap.add_argument("--dirty", action="store_true")
    ap.add_argument("--build-time", default=os.environ.get("SOURCE_DATE_EPOCH", "0"))
    ap.add_argument("--epoch", type=int, default=int(os.environ.get("SOURCE_DATE_EPOCH", "0")))
    ap.add_argument("--profile", choices=["dev", "prod"], default="dev")
    ap.add_argument("--builder", default="dsh-lead")
    ap.add_argument("--sbom-sha256", default="unknown")
    ap.add_argument("--tmp-root", default="/tmp")
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    if not args.squashfs or sum(map(bool, (args.base_image, args.base_root, args.from_zero))) != 1:
        ap.error("build requires --squashfs and exactly one of --base-image/--base-root/--from-zero")
    if args.from_zero and args.builder == "dsh-lead":
        args.builder = "reproducible"
    if not args.bin_dir:
        ap.error("build requires at least one --bin-dir")
    if bool(args.busybox) != bool(args.applet_list):
        ap.error("--busybox and --applet-list go together")
    return build(args)


if __name__ == "__main__":
    raise SystemExit(main())
