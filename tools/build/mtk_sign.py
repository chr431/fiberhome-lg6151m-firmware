#!/usr/bin/env python3
"""Independent MTK boot-image signer.

The vendor SDK's `sign_flow.py` is not used. The tool builds the same
cert1 + cert2 chain the device's LK accepts, from vendor *inputs* - the static
cert1 block, a cert2 template and the IMAGE test key - and signs the two
SHA-256 hashes the cert2 TBS carries:

    A = sha256(image[page_size:])     the boot image body
    B = sha256(image[:page_size])     the boot header page

The signature is RSA-PSS/SHA-256 with a 32-byte salt over the cert2 TBS. The
signed image is the unsigned image, the cert1 block, the cert2 block, then
zeros to the partition size.

Commands:
  extract  split a signed image into the cert1 block and the cert2 DER
  sign     build a signed image from unsigned + cert1 + cert2 + IMAGE key
  verify   check the hashes and the cert2 signature in a signed image

The cert1 block and the IMAGE key are vendor material: keep them under
`_local/` and never commit or republish them. `cryptography` is a host
dependency (see docs/reference/build-environment.md).
"""
from __future__ import annotations

import argparse
import hashlib
import sys
from pathlib import Path

try:
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import padding, rsa
    HAVE_CRYPTO = True
except ImportError:  # pragma: no cover - the message is the test
    HAVE_CRYPTO = False

BOOT_MAGIC = b"ANDROID!"
CERT_MAGIC = 0x58881688
CERT1_NAME = b"cert1"
CERT2_NAME = b"cert2"
CERT1_BLOCK = 2256
CERT2_DER = 981
CERT2_HEADER = 512
CERT2_BLOCK = 1504
CERT2_A_OFF = 499          # 32-byte body hash, inside the TBS
CERT2_B_OFF = 555          # 32-byte header hash, inside the TBS
CERT2_SIG_OFF = 725        # 256-byte RSA-PSS signature
CERT2_TBS = slice(4, 648)
CERT2_SPKI = slice(181, 475)
CERT2_SIG_FIELD = slice(720, 725)
CERT2_OUTER = b"\x30\x82\x03\xd1"
CERT2_TBS_HEAD = b"\x30\x82\x02\x80"
CERT2_SIG_HEAD = b"\x03\x82\x01\x01\x00"
DEFAULT_PARTITION = 32 * 1024 * 1024


class SignError(RuntimeError):
    """The input is not a shape this signer can prove."""


def _u32(data: bytes, off: int) -> int:
    return int.from_bytes(data[off:off + 4], "little")


def boot_parts(image: bytes) -> tuple[int, bytes, bytes]:
    """Return (page_size, header_page, body) for an Android boot v2 image."""
    if len(image) < 2048 or image[:8] != BOOT_MAGIC:
        raise SignError("not an Android boot image: ANDROID! magic missing")
    page = _u32(image, 36)
    if page not in (2048, 4096, 8192, 16384, 32768, 65536):
        raise SignError(f"unsupported page size {page}")
    if _u32(image, 40) != 2:
        raise SignError("only Android boot header v2 is signed here")
    if len(image) % page:
        raise SignError(f"image length {len(image)} is not a multiple of page size {page}")
    return page, image[:page], image[page:]


def check_cert1(block: bytes) -> bytes:
    if len(block) != CERT1_BLOCK:
        raise SignError(f"cert1 block is {len(block)} B, expected {CERT1_BLOCK}")
    if _u32(block, 0) != CERT_MAGIC or _u32(block, 4) != 1733:
        raise SignError("cert1 header magic or length is not the known block")
    if block[8:13] != CERT1_NAME:
        raise SignError("cert1 header does not name cert1")
    return block


def check_cert2(der: bytes) -> bytes:
    if len(der) != CERT2_DER:
        raise SignError(f"cert2 DER is {len(der)} B, expected {CERT2_DER}")
    if der[:4] != CERT2_OUTER or der[4:8] != CERT2_TBS_HEAD:
        raise SignError("cert2 DER does not have the expected outer/TBS lengths")
    if der[CERT2_SIG_FIELD] != CERT2_SIG_HEAD:
        raise SignError("cert2 signature field is not at the expected offset")
    if der[CERT2_SPKI][:4] != b"\x30\x82\x01\x22":
        raise SignError("cert2 public key is not at the expected offset")
    return der


def cert2_header(der_len: int) -> bytes:
    """The 512-byte cert2 header, as the MTK chain carries it."""
    head = bytearray(b"\xff" * CERT2_HEADER)
    head[16:40] = b"\x00" * 24
    head[0:4] = CERT_MAGIC.to_bytes(4, "little")
    head[4:8] = der_len.to_bytes(4, "little")
    head[8:16] = CERT2_NAME + b"\x00" * 3
    for off, value in ((40, 0x12345678), (44, 0xFFFFFFFF), (48, 0x58891689),
                       (52, 0x200), (56, 1), (60, 0x02000002), (64, 1),
                       (68, 0x10), (72, 0), (76, 0x22345678)):
        head[off:off + 4] = value.to_bytes(4, "little")
    return bytes(head)


def cert2_block(der: bytes) -> bytes:
    block = cert2_header(len(der)) + check_cert2(der)
    block += b"\x00" * ((16 - len(block) % 16) % 16)
    if len(block) != CERT2_BLOCK:
        raise SignError(f"cert2 block is {len(block)} B, expected {CERT2_BLOCK}")
    return block


def _load_key(path: Path):
    if not HAVE_CRYPTO:
        raise SignError("the host needs the python 'cryptography' package")
    try:
        return serialization.load_pem_private_key(path.read_bytes(), password=None)
    except Exception as exc:  # noqa: BLE001 - the CLI must say what failed
        raise SignError(f"{path}: not a readable PEM private key: {exc}") from exc


def _public_spki(key) -> bytes:
    return key.public_key().public_bytes(
        serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)


def sign(unsigned: bytes, cert1: bytes, cert2: bytes, image_key: Path,
         partition_size: int = DEFAULT_PARTITION) -> bytes:
    """Return the signed, padded image; raises SignError on any shape mismatch."""
    page, header, body = boot_parts(unsigned)
    check_cert1(cert1)
    der = bytearray(check_cert2(cert2))
    key = _load_key(image_key)
    if _public_spki(key) != bytes(der[CERT2_SPKI]):
        raise SignError("the IMAGE key does not match the cert2 public key")
    der[CERT2_A_OFF:CERT2_A_OFF + 32] = hashlib.sha256(body).digest()
    der[CERT2_B_OFF:CERT2_B_OFF + 32] = hashlib.sha256(header).digest()
    signature = key.sign(bytes(der[CERT2_TBS]),
                         padding.PSS(mgf=padding.MGF1(hashes.SHA256()),
                                     salt_length=32),
                         hashes.SHA256())
    der[CERT2_SIG_OFF:CERT2_SIG_OFF + 256] = signature
    out = bytes(unsigned) + check_cert1(cert1) + cert2_block(bytes(der))
    if len(out) > partition_size:
        raise SignError(f"signed image {len(out)} B exceeds the {partition_size} B partition")
    return out + b"\x00" * (partition_size - len(out))


def split(signed: bytes, unsigned: bytes) -> tuple[bytes, bytes]:
    """Return (cert1 block, cert2 DER) from a signed image and its unsigned prefix."""
    boot_parts(unsigned)
    base = len(unsigned)
    if len(signed) < base + CERT1_BLOCK + CERT2_BLOCK:
        raise SignError("signed image is shorter than its cert chain")
    cert1 = check_cert1(signed[base:base + CERT1_BLOCK])
    block = signed[base + CERT1_BLOCK:base + CERT1_BLOCK + CERT2_BLOCK]
    if _u32(block, 0) != CERT_MAGIC or _u32(block, 4) != CERT2_DER:
        raise SignError("cert2 header magic or length is not the known block")
    if block[8:13] != CERT2_NAME:
        raise SignError("cert2 header does not name cert2")
    der = check_cert2(block[CERT2_HEADER:CERT2_HEADER + CERT2_DER])
    return cert1, der


def verify(signed: bytes, unsigned: bytes) -> dict:
    """Check the chain, both hashes and the cert2 self-signature."""
    if not HAVE_CRYPTO:
        raise SignError("the host needs the python 'cryptography' package")
    page, header, body = boot_parts(unsigned)
    cert1, der = split(signed, unsigned)
    base = len(unsigned)
    if signed[:base] != unsigned:
        raise SignError("the signed image does not start with the unsigned image")
    if signed[base + CERT1_BLOCK + CERT2_BLOCK:].strip(b"\x00"):
        raise SignError("non-zero bytes after the cert2 block")
    a = bytes(der[CERT2_A_OFF:CERT2_A_OFF + 32])
    b = bytes(der[CERT2_B_OFF:CERT2_B_OFF + 32])
    if a != hashlib.sha256(body).digest():
        raise SignError("cert2 body hash does not match the image")
    if b != hashlib.sha256(header).digest():
        raise SignError("cert2 header hash does not match the image")
    pub = serialization.load_der_public_key(bytes(der[CERT2_SPKI]))
    if not isinstance(pub, rsa.RSAPublicKey):
        raise SignError("cert2 public key is not RSA")
    pub.verify(bytes(der[CERT2_SIG_OFF:CERT2_SIG_OFF + 256]),
               bytes(der[CERT2_TBS]),
               padding.PSS(mgf=padding.MGF1(hashes.SHA256()), salt_length=32),
               hashes.SHA256())
    return {"page_size": page, "cert1_bytes": len(cert1), "cert2_bytes": len(der),
            "body_sha256": a.hex(), "header_sha256": b.hex()}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("extract", help="split a signed image into cert1 and cert2")
    p.add_argument("--image", required=True, type=Path)
    p.add_argument("--unsigned", required=True, type=Path)
    p.add_argument("--cert1-out", required=True, type=Path)
    p.add_argument("--cert2-out", required=True, type=Path)

    p = sub.add_parser("sign", help="build a signed image")
    p.add_argument("--unsigned", required=True, type=Path)
    p.add_argument("--cert1", required=True, type=Path)
    p.add_argument("--cert2-template", required=True, type=Path)
    p.add_argument("--image-key", required=True, type=Path)
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--partition-size", type=int, default=DEFAULT_PARTITION)

    p = sub.add_parser("verify", help="check a signed image")
    p.add_argument("--image", required=True, type=Path)
    p.add_argument("--unsigned", required=True, type=Path)

    args = parser.parse_args(argv)
    try:
        if args.cmd == "extract":
            cert1, der = split(args.image.read_bytes(), args.unsigned.read_bytes())
            args.cert1_out.write_bytes(cert1)
            args.cert2_out.write_bytes(der)
            print(f"cert1 {len(cert1)} B -> {args.cert1_out}")
            print(f"cert2 {len(der)} B -> {args.cert2_out}")
        elif args.cmd == "sign":
            signed = sign(args.unsigned.read_bytes(), args.cert1.read_bytes(),
                          args.cert2_template.read_bytes(), args.image_key,
                          args.partition_size)
            args.out.write_bytes(signed)
            print(f"signed {len(signed)} B -> {args.out}")
        else:
            info = verify(args.image.read_bytes(), args.unsigned.read_bytes())
            print("verify OK: " + " ".join(f"{k}={v}" for k, v in info.items()))
    except SignError as exc:
        print(f"mtk_sign: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
