"""The device control channel's SSH policy, in one place.

Before this module the policy was per tool: `push.py` could pin the host key by
md5 (`LG_HOST_KEY_FP`) and failed closed, while `boot_audit` - which also runs
`v5update apply`/`commit` - connected with `StrictHostKeyChecking=no`, i.e. it
accepted whatever answered on 192.168.9.1. `soak_poll` and `fsd_bootdiff`
carried their own copies of the same lax option (audit W9.6).

The policy here is trust-on-first-use against a known_hosts file this
repository owns: the first connection records the key, every later connection
must match it, and a changed identity is refused rather than continued. That is
weaker than a pre-shared pin and stronger than no check; a caller that has the
fingerprint should set `LG_HOST_KEY_FP`, which `push.py` enforces in-process.

Why a repo file and not `~/.ssh/known_hosts`: the lab box is one host with one
identity, and its key belongs beside the evidence it produces, like the device
lock. The path is `_local/known_hosts` - untracked, like every other secret-
adjacent artefact (AGENTS.md invariant 4).
"""
from __future__ import annotations

import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KNOWN_HOSTS = ROOT / "_local" / "known_hosts"

# The device's identity, once. Six tools carried their own copy of these two
# values; only push.py honoured an environment override, so the rest could not
# be pointed at a second box (audit W7b).
HOST = os.environ.get("LG_HOST", "192.168.9.1")
KEY = Path(os.environ.get("LG_KEY", str(ROOT / "_local" / "keys" / "v5-agent-ed25519")))


def options(connect_timeout: int = 8) -> list[str]:
    """The ssh(1) arguments every device control connection starts from."""
    KNOWN_HOSTS.parent.mkdir(parents=True, exist_ok=True)
    return [
        "-o", "BatchMode=yes",
        "-o", "PasswordAuthentication=no",
        "-o", "KbdInteractiveAuthentication=no",
        "-o", "IdentitiesOnly=yes",
        "-o", "StrictHostKeyChecking=accept-new",
        "-o", "UserKnownHostsFile=%s" % KNOWN_HOSTS,
        "-o", "ConnectTimeout=%d" % int(connect_timeout),
    ]
