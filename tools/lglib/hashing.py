"""Streaming digest helpers shared across LG6151M tools."""
from __future__ import annotations

import hashlib
from pathlib import Path

DEFAULT_CHUNK = 1 << 20


def file_digest(path: str | Path, algo: str = "sha256", chunk: int = DEFAULT_CHUNK) -> str:
    """Return hex digest of `path` streamed in `chunk`-byte blocks."""
    hasher = hashlib.new(algo)
    with Path(path).open("rb") as fh:
        for block in iter(lambda: fh.read(chunk), b""):
            hasher.update(block)
    return hasher.hexdigest()


def sha256_file(path: str | Path, chunk: int = DEFAULT_CHUNK) -> str:
    """Return lowercase SHA-256 hex digest of `path`."""
    return file_digest(path, "sha256", chunk)


def md5_file(path: str | Path, chunk: int = DEFAULT_CHUNK) -> str:
    """Return lowercase MD5 hex digest of `path`."""
    return file_digest(path, "md5", chunk)


def sha256_bytes(data: bytes) -> str:
    """Return lowercase SHA-256 hex digest of raw bytes."""
    return hashlib.sha256(data).hexdigest()
