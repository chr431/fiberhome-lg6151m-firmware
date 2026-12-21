#!/usr/bin/env python3
"""Build an Android boot v2 image for the LG6151M MT6990 boot partition.

The header recipe is deliberately source-controlled: the lab packer in the
external OpenWrt tree produced a boot image that LK accepted, but V5 must not
depend on that tree for a host-side artifact. This tool implements the same
documented v2 layout:

  header page | gzip(kernel) pages | ramdisk pages | second pages |
  recovery_dtbo pages | dtb pages

The LG6151M boot partition is 32 MiB; this tool fails closed if the unsigned
image does not fit. Signing (MTK sign_flow.py) is a separate lab step because
the production key ceremony is not closed yet.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import struct
import sys
from pathlib import Path

BOOT_MAGIC = b"ANDROID!"
BOOT_V2_HEADER_SIZE = 1660
ARM64_MAGIC_OFFSET = 0x38
ARM64_MAGIC = b"ARM\x64"


def cstr(value: str, size: int) -> bytes:
    raw = (value or "").encode("ascii", "ignore")
    if len(raw) >= size:
        raw = raw[: size - 1]
    return raw + b"\0" * (size - len(raw))


def pad(data: bytes, page_size: int) -> bytes:
    rem = len(data) % page_size
    if rem == 0:
        return data
    return data + b"\0" * (page_size - rem)


def boot_id(*blobs: bytes) -> bytes:
    """The Android boot v2 id field: SHA-1 over length-prefixed blobs."""
    digest = hashlib.sha1(usedforsecurity=False)
    for blob in blobs:
        digest.update(blob)
        digest.update(struct.pack("<I", len(blob)))
    return digest.digest().ljust(32, b"\0")


def validate_arm64_image(raw: bytes) -> tuple[int, int, int]:
    if len(raw) < ARM64_MAGIC_OFFSET + 4:
        raise ValueError("kernel is too short to be an arm64 Image")
    if raw[ARM64_MAGIC_OFFSET : ARM64_MAGIC_OFFSET + 4] != ARM64_MAGIC:
        raise ValueError(
            f"kernel is not an arm64 Image: magic={raw[ARM64_MAGIC_OFFSET:ARM64_MAGIC_OFFSET + 4]!r}"
        )
    text_offset, image_size, flags = struct.unpack_from("<QQQ", raw, 8)
    if image_size == 0:
        raise ValueError("arm64 Image header has image_size=0")
    # image_size is the in-memory image size and legitimately includes BSS;
    # the file only carries text+data, so image_size may exceed len(raw).
    return text_offset, image_size, flags


def validate_dtb(dtb: bytes) -> int:
    if len(dtb) < 8 or dtb[:4] != b"\xd0\x0d\xfe\xed":
        raise ValueError("DTB does not start with the FDT magic")
    total = struct.unpack_from(">I", dtb, 4)[0]
    if total != len(dtb):
        raise ValueError(f"DTB header size={total} does not equal file size={len(dtb)}")
    return total


def load_config(path: Path) -> dict:
    cfg = json.loads(path.read_text(encoding="utf-8"))
    required = {
        "name": str,
        "cmdline": str,
        "kernel_addr": int,
        "ramdisk_addr": int,
        "second_addr": int,
        "tags_addr": int,
        "page_size": int,
        "os_version": int,
        "dtb_addr": int,
        "partition_size": int,
        "header_version": int,
    }
    for key, typ in required.items():
        if key not in cfg or not isinstance(cfg[key], typ):
            raise ValueError(f"config missing or invalid {key!r}")
    if cfg["header_version"] != 2:
        raise ValueError("this tool implements boot header v2 only")
    if cfg["page_size"] < 512 or cfg["page_size"] & (cfg["page_size"] - 1):
        raise ValueError("page_size must be a power of two >= 512")
    if cfg["partition_size"] <= 0:
        raise ValueError("partition_size must be positive")
    return cfg


def build_image(kernel_raw: bytes, dtb: bytes, cfg: dict) -> bytes:
    text_offset, image_size, flags = validate_arm64_image(kernel_raw)
    validate_dtb(dtb)
    page_size = int(cfg["page_size"])
    kernel = gzip.compress(kernel_raw, compresslevel=9, mtime=0)
    ramdisk = b""
    second = b""
    recovery_dtbo = b""

    header = bytearray()
    header += BOOT_MAGIC
    header += struct.pack(
        "<10I",
        len(kernel),
        int(cfg["kernel_addr"]),
        len(ramdisk),
        int(cfg["ramdisk_addr"]),
        len(second),
        int(cfg["second_addr"]),
        int(cfg["tags_addr"]),
        page_size,
        int(cfg["header_version"]),
        int(cfg["os_version"]),
    )
    header += cstr(cfg.get("name", ""), 16)
    cmdline = cfg.get("cmdline", "")
    header += cstr(cmdline[:511], 512)
    header += boot_id(kernel, ramdisk, second, recovery_dtbo, dtb)
    header += cstr(cmdline[511:], 1024)
    header += struct.pack("<I", len(recovery_dtbo))
    header += struct.pack("<Q", 0)
    header += struct.pack("<I", BOOT_V2_HEADER_SIZE)
    header += struct.pack("<I", len(dtb))
    header += struct.pack("<Q", int(cfg["dtb_addr"]))
    if len(header) != BOOT_V2_HEADER_SIZE:
        raise ValueError(f"bad header size {len(header)}")

    image = pad(bytes(header), page_size)
    image += pad(kernel, page_size)
    image += pad(ramdisk, page_size)
    image += pad(second, page_size)
    image += pad(recovery_dtbo, page_size)
    image += pad(dtb, page_size)
    if len(image) > int(cfg["partition_size"]):
        raise ValueError(
            f"boot image {len(image)} bytes exceeds partition {cfg['partition_size']} bytes"
        )
    return image


def pad_to_partition(image: bytes, cfg: dict) -> bytes:
    size = int(cfg["partition_size"])
    if len(image) > size:
        raise ValueError(f"boot image {len(image)} bytes exceeds partition {size} bytes")
    return image + b"\0" * (size - len(image))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--config", required=True, type=Path, help="boot v2 JSON config")
    ap.add_argument("--kernel", required=True, type=Path, help="arm64 Image")
    ap.add_argument("--dtb", required=True, type=Path, help="board DTB")
    ap.add_argument("--out", required=True, type=Path, help="output boot image")
    ap.add_argument("--pad-to-partition", action="store_true", help="pad output to partition_size")
    ap.add_argument("--report", type=Path, help="optional JSON report")
    args = ap.parse_args()

    cfg = load_config(args.config)
    raw = args.kernel.read_bytes()
    dtb = args.dtb.read_bytes()
    text_offset, image_size, flags = validate_arm64_image(raw)
    image = build_image(raw, dtb, cfg)
    if args.pad_to_partition:
        image = pad_to_partition(image, cfg)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(image)

    report = {
        "schema": "v5.bootimg.v2",
        "config": str(args.config),
        "kernel": {"path": str(args.kernel), "bytes": len(raw), "sha256": hashlib.sha256(raw).hexdigest()},
        "dtb": {"path": str(args.dtb), "bytes": len(dtb), "sha256": hashlib.sha256(dtb).hexdigest()},
        "image": {
            "path": str(args.out),
            "bytes": len(image),
            "sha256": hashlib.sha256(image).hexdigest(),
            "padded": bool(args.pad_to_partition),
        },
        "header": {
            "version": cfg["header_version"],
            "page_size": cfg["page_size"],
            "partition_size": cfg["partition_size"],
            "kernel_gzip_bytes": len(gzip.compress(raw, compresslevel=9, mtime=0)),
            "kernel_image_size": image_size,
            "text_offset": text_offset,
            "flags": flags,
            "dtb_addr": cfg["dtb_addr"],
        },
    }
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError) as exc:
        print(f"bootimg: FAIL {exc}", file=sys.stderr)
        raise SystemExit(1) from exc
