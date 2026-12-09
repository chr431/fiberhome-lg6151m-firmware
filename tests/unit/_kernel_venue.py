"""A small repository and a small base: the venue of the kernel tools' tests.

tools/build/kernel_base.py, kernel_generation.py and kernel_build.sh read a
repository, two tarballs and a cross toolchain. A test builds all of it in a
temporary directory (ADR-0045: a host test builds its own venue): a kernel of
five files, a fork with two overlays and four patches, a sources.lock and a
toolchain.lock that agree with them, two shell scripts answering for
aarch64-linux-gnu-gcc and -ld, and a git commit for `prepare` to cut from.
Nothing is read from this repository's own kernel inputs and nothing is
written into it.

The V5 series has the shape that matters here: 0001 and 0002 both change
drivers/x.c and 0002's context is 0001's line, as 0004 and 0006 overlap in the
real series, so one of them reversed alone must fail on a correct tree.
"""
from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))
import kernel_identity as ki  # noqa: E402

BUILD = ROOT / "tools" / "build"
GCC_LINE = "aarch64-linux-gnu-gcc (venue) 13.3.0"
LD_LINE = "GNU ld (venue) 2.42"
DTS_MAKEFILE = "arch/arm64/boot/dts/mediatek/Makefile"
X = "drivers/x.c"
Y = "drivers/y.c"
Z = "drivers/z.c"
FORK_TOP = "openwrt-mt6990-lg6851f-main"
KERNEL_TOP = "linux-6.18.44"
GEN = "g7"

TRACKED_DTS = 'dts-v1/1;\n\n/ {\n\tcompatible = "v5,venue";\n};\n'
X_SOURCE = ("int a = 1;\nint b = 2;\nint c = 3;\n"
            "int d = 4;\nint e = 5;\nint f = 6;\n")
Y_SOURCE = "one\ntwo\nthree\nfour\nfive\n"
Z_SOURCE = "alpha\nbeta\ngamma\n"
SOURCES_HEAD = "name\turl\tref\tsha256\tlicense\tnotes\n"
FORK_URL = "https://github.com/13179415360/openwrt-mt6990-lg6851f"
FORK_REF = "a40df9a5afb46716dea799acea69f17480df4d82"
KERNEL_URL = "https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.44.tar.xz"

# the V5 series: x.c twice (the second context is the first change), the DT, the hook
SERIES = {
    "0001-x-change-b.patch": f"""--- a/{X}
+++ b/{X}
@@ -1,3 +1,3 @@
 int a = 1;
-int b = 2;
+int b = 20;
 int c = 3;
""",
    "0002-x-change-c.patch": f"""--- a/{X}
+++ b/{X}
@@ -2,3 +2,3 @@
 int b = 20;
-int c = 3;
+int c = 30;
 int d = 4;
""",
    "0003-dts-venue.patch": f"""--- a/{ki.TREE_DTS}
+++ b/{ki.TREE_DTS}
@@ -2,4 +2,4 @@
 
 / {{
-\tcompatible = "v5,venue";
+\tcompatible = "v5,venue-patched";
 }};
""",
    "0004-dts-mediatek-build-venue-dtb.patch": f"""--- a/{DTS_MAKEFILE}
+++ b/{DTS_MAKEFILE}
@@ -1 +1,2 @@
 dtb-$(CONFIG_ARCH_MEDIATEK) += other.dtb
+dtb-$(CONFIG_ARCH_MEDIATEK) += mt6990-fiberhome-lg6151m.dtb
""",
}
# the fork's series: one clean, one that needs patch(1)'s fuzz, one that never applies
FORK_PATCHES = {
    ("target/linux/generic/backport-6.18", "010-clean.patch"): f"""--- a/{X}
+++ b/{X}
@@ -4,3 +4,3 @@
 int d = 4;
-int e = 5;
+int e = 50;
 int f = 6;
""",
    ("target/linux/generic/hack-6.18", "030-needs-fuzz.patch"): f"""--- a/{Y}
+++ b/{Y}
@@ -1,4 +1,4 @@
 ONE
 two
-three
+THREE
 four
""",
    ("target/linux/generic/hack-6.18", "031-broken.patch"): f"""--- a/{Z}
+++ b/{Z}
@@ -1,3 +1,3 @@
 delta
-epsilon
+EPSILON
 zeta
""",
}
OVERLAYS = ("target/linux/generic/files/drivers/overlaid.c",
            "target/linux/mediatek/files/drivers/overlaid-too.c",
            "target/linux/mediatek/files-6.18/drivers/overlaid-618.c")


def write(path: Path, text: str, mode: int | None = None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")
    if mode is not None:
        path.chmod(mode)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def tar_of(directory: Path, member: str, archive: Path) -> str:
    with tarfile.open(archive, "w:gz") as tar:
        tar.add(directory / member, arcname=member)
    return sha256(archive)


class Venue:
    def __init__(self, root: Path):
        self.root = root
        self.repo = root / "repo"
        self.bin = root / "bin"
        self.fork = root / "fork.tar.gz"
        self.kernel = root / "kernel.tar.gz"
        self.old = root / "old"

    def run(self, *argv: str, check: bool = False, env: dict | None = None,
            cwd: Path | None = None) -> subprocess.CompletedProcess:
        environment = {**os.environ, "PATH": f"{self.bin}{os.pathsep}{os.environ.get('PATH', '')}",
                       "LC_ALL": "C"}
        environment.update(env or {})
        return subprocess.run([str(part) for part in argv], capture_output=True, text=True,
                              env=environment, cwd=str(cwd or self.repo), check=check)

    def tool(self, name: str, *argv: str, **kw) -> subprocess.CompletedProcess:
        return self.run(sys.executable, BUILD / name, "--repo", self.repo, *argv, **kw)

    def commit(self) -> None:
        self.run("git", "add", "-A", check=True)
        self.run("git", "-c", "user.name=venue", "-c", "user.email=venue@localhost",
                 "commit", "-q", "-m", "venue", check=True)

    def archive(self) -> Path:
        return self.repo / ki.BASE_ARCHIVE


def make(root: Path, broken: bool = False) -> Venue:
    """The venue: tarballs, a repository, a toolchain and a commit."""
    venue = Venue(root)
    staging = root / "staging"
    fork = staging / FORK_TOP
    kernel = staging / KERNEL_TOP
    for rel in OVERLAYS:
        write(fork / rel, f"int {Path(rel).stem.replace('-', '_')}(void) {{ return 0; }}\n")
    for (directory, name), text in FORK_PATCHES.items():
        if name == "031-broken.patch" and not broken:
            continue
        write(fork / directory / name, text)
    write(kernel / "Makefile", "VERSION = 6\nPATCHLEVEL = 18\nSUBLEVEL = 44\n")
    write(kernel / X, X_SOURCE)
    write(kernel / Y, Y_SOURCE)
    write(kernel / Z, Z_SOURCE)
    write(kernel / DTS_MAKEFILE, "dtb-$(CONFIG_ARCH_MEDIATEK) += other.dtb\n")
    fork_sha = tar_of(staging, FORK_TOP, venue.fork)
    kernel_sha = tar_of(staging, KERNEL_TOP, venue.kernel)
    shutil.rmtree(staging)

    repo = venue.repo
    write(repo / "sources.lock", SOURCES_HEAD + "\n".join([
        "\t".join(["openwrt-mt6990", FORK_URL, FORK_REF, fork_sha, "GPL-2.0", "venue"]),
        "\t".join(["linux-6.18.44", KERNEL_URL, "6.18.44", kernel_sha, "GPL-2.0", "venue"])]) + "\n")
    write(repo / "toolchain.lock", "name\tversion\tsource\tsha256\tnotes\n" + "\n".join([
        "\t".join(["gcc-aarch64-linux-gnu", GCC_LINE, "venue", "-", ""]),
        "\t".join(["binutils-aarch64-linux-gnu", LD_LINE, "venue", "-", ""])]) + "\n")
    for name, text in SERIES.items():
        write(repo / ki.PATCH_DIR / name, text)
    write(repo / ki.BOARD / Path(ki.TREE_DTS).name, TRACKED_DTS)
    write(repo / ki.BOARD / "dts.sha256", f"{hashlib.sha256(TRACKED_DTS.encode()).hexdigest()}  "
          f"{Path(ki.TREE_DTS).name}\n")
    write(repo / ki.BASE_CONFIG, "CONFIG_BASE=y\n# CONFIG_OFF is not set\n")
    write(repo / Path(ki.PROFILE), "CONFIG_FIELD=y\n")
    write(repo / "tools" / "build" / "config_merge.py",
          (BUILD / "config_merge.py").read_text(encoding="utf-8"))
    write(venue.bin / ki.GCC, f"#!/bin/sh\necho '{GCC_LINE}'\n", 0o755)
    write(venue.bin / ki.LD, f"#!/bin/sh\necho '{LD_LINE}'\n", 0o755)
    venue.run("git", "init", "-q")
    venue.commit()
    return venue


def derive(venue: Venue, out: Path, *more: str) -> subprocess.CompletedProcess:
    return venue.tool("kernel_base.py", "derive", "--fork", venue.fork, "--kernel", venue.kernel,
                      "--out", out, *more)


def derivation(venue: Venue) -> Path:
    """The two leftovers of the lab tree, attributed as the real ones are."""
    path = venue.root / "derivation.tsv"
    write(path, "kind\tpattern\tnote\n"
          f"leftover\t{ki.TREE_DTS}\tthe lab board DT\n"
          f"leftover\t{DTS_MAKEFILE}\tthe DTB hook line\n")
    return path


def lab_tree(derived: Path, old: Path) -> None:
    """What the V4 script left in its tree: a hand-made DT and the hook line."""
    shutil.copytree(derived, old)
    write(old / ki.TREE_DTS, 'dts-v1/1;\n/ { compatible = "lab,hand-edited"; };\n')
    write(old / DTS_MAKEFILE, (old / DTS_MAKEFILE).read_text(encoding="utf-8")
          + "dtb-$(CONFIG_ARCH_MEDIATEK) += mt6990-fiberhome-lg6151m.dtb\n")


def registered(venue: Venue) -> None:
    """Run the real landing on the venue: derive, compare with the lab tree, register."""
    derived = venue.root / "derived"
    result = derive(venue, derived)
    if result.returncode != 0:
        raise RuntimeError("venue: kernel_base.py derive failed: " + result.stderr.strip()[-300:])
    report = venue.root / "compare.json"
    lab_tree(derived, venue.old)
    compared = venue.tool("kernel_base.py", "compare", "--a", derived, "--b", venue.old,
                          "--report", report)
    if compared.returncode != 0:
        raise RuntimeError("venue: kernel_base.py compare failed: " + compared.stderr.strip()[-300:])
    result = venue.tool("kernel_base.py", "register", "--tree", derived, "--report", report,
                        "--derivation", derivation(venue))
    if result.returncode != 0:
        raise RuntimeError("venue: kernel_base.py register failed: " + result.stderr.strip()[-300:])
    venue.commit()


def make_shims(bin_dir: Path, kind: str) -> None:
    """`make`, as kbuild's stand-in.

    kind "fail" exits 99 if it is ever reached. kind "fake" answers the goals
    kernel_build.sh asks and writes what kbuild would, with the clock it was
    given: `date` for a legacy row (the shim kernel_build.sh puts first on
    PATH), KBUILD_BUILD_TIMESTAMP for a commit row.
    """
    fake = """#!/bin/sh
O=""
INSTALL=""
for arg in "$@"; do
    case "$arg" in
        O=*) O=${arg#O=} ;;
        INSTALL_MOD_PATH=*) INSTALL=${arg#INSTALL_MOD_PATH=} ;;
    esac
done
[ -n "$O" ] || { echo "fake make: no O=" >&2; exit 2; }
NOW=${KBUILD_BUILD_TIMESTAMP:-$(date)}
case " $* " in
    *" olddefconfig "*) exit 0 ;;
    *" modules_install "*) mkdir -p "$INSTALL/stamped"; exit 0 ;;
    *" Image "*|*" Image dtbs modules "*)
        mkdir -p "$O/arch/arm64/boot/dts/mediatek" "$O/include/generated" "$O/init" "$O/usr"
        if [ ! -e "$O/usr/gen_init_cpio" ]; then
            cat > "$O/usr/gen_init_cpio" <<'STUB'
#!/bin/sh
# the stand-in records the arguments it was called with, as kbuild's tool would take them
args="$*"
out=""
while [ $# -gt 0 ]; do
    if [ "$1" = "-o" ]; then out=$2; shift; fi
    shift
done
printf '%s\\n' "$args" > "$out"
STUB
            chmod 0755 "$O/usr/gen_init_cpio"
        fi
        printf 'image of %s\\n' "$NOW" > "$O/arch/arm64/boot/Image"
        printf 'dtb\\n' > "$O/arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dtb"
        : > "$O/System.map"
        printf '#define UTS_VERSION "#1 SMP %s"\\n' "$NOW" > "$O/include/generated/utsversion.h"
        printf 'Linux version 6.18.44-v5 (root@venue) (gcc) #1 SMP %s\\n' "$NOW" > "$O/init/version-timestamp.o"
        echo 1 > "$O/.version"
        "$O/usr/gen_init_cpio" -o "$O/usr/initramfs_data.cpio"
        exit 0 ;;
esac
exit 0
"""
    write(bin_dir / "make", fake if kind == "fake" else '#!/bin/sh\necho "MAKE_REACHED $*" >&2\nexit 99\n', 0o755)


def tree_of(venue: Venue, gen: str = GEN) -> Path:
    return venue.root / "managed" / "kernel" / gen


def prepare(venue: Venue, gen: str = GEN, *more: str) -> subprocess.CompletedProcess:
    return venue.tool("kernel_generation.py", "prepare", "--gen", gen,
                      "--root", venue.root / "managed", *more)


def temporary() -> tempfile.TemporaryDirectory:
    return tempfile.TemporaryDirectory(prefix="v5-kernel-venue-")


def clone(venue: Venue, root: Path) -> Venue:
    """A venue of the test's own, made from one a class built once.

    The repository (its git history and its registered base) and the two
    toolchain scripts are copied; the tarballs, which no test writes, are
    the shared venue's. A module that built its tarballs, its git commit and
    its registration for every test spent most of its time there.
    """
    shutil.copytree(venue.repo, root / "repo", symlinks=True)
    shutil.copytree(venue.bin, root / "bin", symlinks=True)
    fresh = Venue(root)
    fresh.fork, fresh.kernel = venue.fork, venue.kernel
    return fresh
