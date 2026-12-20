"""Shared schema constants and lexical checks for the release chain.

The verifier and the repository gate both apply these definitions, but each
performs its own I/O and integrity joins: this module only names the strict
schemas, the one recorded legacy list entry, and the row vocabulary so the
builder, verifier and gate cannot drift apart.
"""
from __future__ import annotations

import hashlib
import re
from pathlib import Path

SHA256_RE = re.compile(r"^[0-9a-f]{64}$")

STRICT_SCHEMA_FIVE = "v5.release.v3"
V6_STRICT_SCHEMA = "lg6151m.release.v2"
STRICT_SCHEMAS = {STRICT_SCHEMA_FIVE: "v5", V6_STRICT_SCHEMA: "v6"}
LEGACY_SCHEMAS = frozenset({"v5.release.v1", "v5.release.v2", "lg6151m.release.v1"})

# Narrow, immutable compatibility record: only the exact manifest bytes of
# the already-signed 5.0.0-beta.1 directory in this history may use the old
# schema.  The version string alone is never a grandfathered identity.
LEGACY_MANIFESTS = frozenset({
    ("5.0.0-beta.1",
     "28f770b89894e4fa9502e5055882699296157300b3ddad8770068e277e8ec1c1"),
})

REQUIRED_DEPLOY_KINDS = {
    "v5": ("boot", "rootfs", "bundle"),
    "v6": ("boot", "rootfs", "sysupgrade"),
}
ALLOWED_DEPLOY_KINDS = frozenset(k for kinds in REQUIRED_DEPLOY_KINDS.values() for k in kinds)

VERIFICATION_METHOD = "sha256-bytes-against-registry-v1"
VERIFICATION_REGISTRY = "VERSIONS.tsv"
VERIFICATION_COMMAND = "tools/build/release.py"

VERSIONS_BASE_COLUMNS = (
    "path", "version", "kind", "target", "sha256", "source", "notes",
)
VERSIONS_OPTIONAL_COLUMNS = ("bytes", "redistributable")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def valid_sha256(value) -> bool:
    return isinstance(value, str) and SHA256_RE.fullmatch(value) is not None


def valid_bytes(value) -> bool:
    return type(value) is int and value >= 0


def safe_relative_path(value) -> bool:
    """A portable relative path, without traversal or platform aliases."""
    if not isinstance(value, str) or not value:
        return False
    if value.startswith("/") or "\\" in value or "\x00" in value:
        return False
    if any(ord(ch) < 32 for ch in value):
        return False
    if re.match(r"^[A-Za-z]:", value):
        return False
    parts = value.split("/")
    return all(part not in ("", ".", "..") for part in parts)


def safe_basename(value) -> bool:
    return safe_relative_path(value) and "/" not in value and value not in (".", "..")


def manifest_generation(manifest) -> str | None:
    if not isinstance(manifest, dict):
        return None
    schema = manifest.get("schema")
    if schema in STRICT_SCHEMAS:
        return STRICT_SCHEMAS[schema]
    if schema in LEGACY_SCHEMAS:
        return "v6" if str(schema).startswith("lg6151m") else "v5"
    return None


def manifest_policy(manifest, raw: bytes):
    """Return (policy, generation) for a manifest, or None when unsupported.

    Strict schemas are always strict.  An old schema is a legacy record only
    when both its version and the exact manifest bytes are on the recorded
    list; there is no version-string or opt-out path for new manifests.
    """
    if not isinstance(manifest, dict):
        return None
    schema = manifest.get("schema")
    if schema in STRICT_SCHEMAS:
        return ("strict", STRICT_SCHEMAS[schema])
    if schema in LEGACY_SCHEMAS:
        key = (manifest.get("version"), sha256_bytes(raw))
        if key in LEGACY_MANIFESTS:
            return ("legacy", "v6" if str(schema).startswith("lg6151m") else "v5")
    return None


def load_versions_text(text: str) -> list[dict]:
    """Parse VERSIONS.tsv, accepting the controlled optional columns."""
    lines = [line for line in text.splitlines() if line.strip() and not line.startswith("#")]
    if not lines:
        raise ValueError("VERSIONS.tsv: no header row")
    header = tuple(cell.strip() for cell in lines[0].split("\t"))
    if len(set(header)) != len(header):
        raise ValueError("VERSIONS.tsv: duplicate column name")
    missing = [name for name in VERSIONS_BASE_COLUMNS if name not in header]
    if missing:
        raise ValueError("VERSIONS.tsv: missing column(s): " + ", ".join(missing))
    rows: list[dict] = []
    for number, line in enumerate(lines[1:], 2):
        cells = line.split("\t")
        if len(cells) > len(header):
            raise ValueError(f"VERSIONS.tsv:{number}: more cells than header")
        cells += [""] * (len(header) - len(cells))
        rows.append({name: cell.strip() for name, cell in zip(header, cells, strict=True)})
    return rows


def load_versions(path: Path) -> list[dict]:
    return load_versions_text(Path(path).read_text(encoding="utf-8"))


def rows_for_version(rows: list[dict], version: str) -> list[dict]:
    return [row for row in rows if (row.get("version") or "").strip() == version]


def registry_row_bytes(row: dict) -> int | None:
    raw = (row.get("bytes") or "").strip()
    if not raw:
        return None
    try:
        value = int(raw)
    except ValueError as exc:
        raise ValueError(f"VERSIONS.tsv: bytes is not an integer for {row.get('path', '?')}") from exc
    if value < 0:
        raise ValueError(f"VERSIONS.tsv: bytes is negative for {row.get('path', '?')}")
    return value


def row_basename(row: dict) -> str:
    return Path(str(row.get("path", ""))).name


def verification_record_problem(row: dict):
    """The strict row's verified flag must carry a matching, fixed-shape record."""
    if type(row.get("verified")) is not bool:
        return "verified must be a boolean"
    if row["verified"]:
        evidence = row.get("verification")
        if not isinstance(evidence, dict):
            return "verified=true requires a verification record"
        expected = {
            "method": VERIFICATION_METHOD,
            "result": "match",
            "registry": VERIFICATION_REGISTRY,
            "command": VERIFICATION_COMMAND,
            "sha256": row.get("sha256"),
            "observed_bytes": row.get("bytes"),
        }
        for key, value in expected.items():
            if evidence.get(key) != value:
                return f"verification.{key} does not match the deploy row"
    elif row.get("verification") is not None:
        return "verified=false must not carry a verification record"
    return None

