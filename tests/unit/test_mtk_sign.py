import pytest

pytestmark = pytest.mark.needs('cryptography')

import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import mtk_sign  # noqa: E402

try:
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    HAVE_CRYPTO = True
except ImportError:  # pragma: no cover - CI without the host dependency
    HAVE_CRYPTO = False


def boot_image(size=4096):
    raw = bytearray(size)
    raw[:8] = b"ANDROID!"
    raw[36:40] = (2048).to_bytes(4, "little")
    raw[40:44] = (2).to_bytes(4, "little")
    for i in range(2048, size):
        raw[i] = i & 0xFF
    return bytes(raw)


def cert1_block():
    raw = bytearray(2256)
    raw[0:4] = (0x58881688).to_bytes(4, "little")
    raw[4:8] = (1733).to_bytes(4, "little")
    raw[8:13] = b"cert1"
    return bytes(raw)


def cert2_template(public_spki):
    raw = bytearray(981)
    raw[0:4] = b"\x30\x82\x03\xd1"
    raw[4:8] = b"\x30\x82\x02\x80"
    raw[181:181 + len(public_spki)] = public_spki
    raw[720:725] = b"\x03\x82\x01\x01\x00"
    return bytes(raw)


@unittest.skipUnless(HAVE_CRYPTO, "host lacks python cryptography")
class MtkSignTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        cls.spki = cls.key.public_key().public_bytes(
            serialization.Encoding.DER,
            serialization.PublicFormat.SubjectPublicKeyInfo)

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.key_path = self.dir / "IMAGE.pem"
        self.key_path.write_bytes(self.key.private_bytes(
            serialization.Encoding.PEM,
            serialization.PrivateFormat.PKCS8,
            serialization.NoEncryption()))

    def tearDown(self):
        self.tmp.cleanup()

    def test_refuses_a_non_boot_image(self):
        with self.assertRaises(mtk_sign.SignError):
            mtk_sign.sign(b"not a boot image", cert1_block(),
                          cert2_template(self.spki), self.key_path)

    def test_refuses_a_key_that_does_not_match_the_cert2(self):
        other = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        other_spki = other.public_key().public_bytes(
            serialization.Encoding.DER,
            serialization.PublicFormat.SubjectPublicKeyInfo)
        with self.assertRaises(mtk_sign.SignError):
            mtk_sign.sign(boot_image(), cert1_block(),
                          cert2_template(other_spki), self.key_path)

    def test_refuses_a_partition_too_small(self):
        with self.assertRaises(mtk_sign.SignError):
            mtk_sign.sign(boot_image(), cert1_block(),
                          cert2_template(self.spki), self.key_path,
                          partition_size=4096)

    def test_roundtrip_signs_and_verifies(self):
        unsigned = boot_image()
        signed = mtk_sign.sign(unsigned, cert1_block(),
                               cert2_template(self.spki), self.key_path,
                               partition_size=8192)
        self.assertEqual(len(signed), 8192)
        self.assertEqual(signed[:len(unsigned)], unsigned)
        info = mtk_sign.verify(signed, unsigned)
        self.assertEqual(info["body_sha256"],
                         __import__("hashlib").sha256(unsigned[2048:]).hexdigest())
        self.assertEqual(info["header_sha256"],
                         __import__("hashlib").sha256(unsigned[:2048]).hexdigest())


if __name__ == "__main__":
    unittest.main()
