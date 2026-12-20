#!/bin/sh
# tools/test/venue.sh - make this Linux host the proving venue (ADR-0045).
#
# The venue is CI's: Ubuntu 24.04, Python 3.12, the tools the gates and the
# suites name. Run it once inside WSL (`wsl -d Ubuntu-24.04 -- bash
# tools/test/venue.sh`) or on any Linux box; `lgt doctor` says what is still
# missing afterwards. It installs packages and nothing else: no device, no
# key, no network beyond the package manager.
set -eu

# liblua5.4-dev: the plugin host's interpreter for the suites that link it
# (ADR-0054); a workstation may build the pinned release instead
# (sh tools/build/lua_build.sh host), and lua_flags.sh prefers that one.
PACKAGES="make rsync git shellcheck patch squashfs-tools libssl-dev liblua5.4-dev gcc python3 python3-venv python3-pytest python3-pytest-xdist"
OPTIONAL="python3-pil"

have() { command -v "$1" >/dev/null 2>&1; }

echo "venue: $(. /etc/os-release 2>/dev/null && echo "${PRETTY_NAME:-unknown}") on $(uname -m)"

if ! have apt-get; then
    echo "venue: no apt-get here; install by hand: $PACKAGES" >&2
    exit 2
fi

missing=""
for package in $PACKAGES; do
    if ! dpkg -s "$package" >/dev/null 2>&1; then
        missing="$missing $package"
    fi
done
if [ -n "$missing" ]; then
    echo "venue: installing$missing"
    SUDO=""
    if [ "$(id -u)" -ne 0 ]; then
        SUDO="sudo"
    fi
    # shellcheck disable=SC2086
    $SUDO apt-get update -qq
    # shellcheck disable=SC2086
    $SUDO DEBIAN_FRONTEND=noninteractive apt-get install -y -qq $missing $OPTIONAL
else
    echo "venue: every package present"
fi

python3 - <<'EOF'
import subprocess, sys
want = "3.12"
have = "%d.%d" % (sys.version_info[0], sys.version_info[1])
print("venue: python %s (pinned %s) %s" % (have, want, "ok" if have == want else "MISMATCH"))
sys.exit(0 if have == want else 1)
EOF

echo "venue: ready - python3 tools/test/lgt.py doctor says what it proves"
