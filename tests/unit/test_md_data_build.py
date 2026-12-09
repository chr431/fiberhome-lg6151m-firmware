"""Host-only unit tests for tools/build/md_data_build.py."""
from __future__ import annotations

import base64
import hashlib
import io
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import md_data_build  # noqa: E402


def _make_tar_gz(path: Path, files: dict[str, bytes]) -> str:
    with tarfile.open(path, "w:gz") as tf:
        for name, data in files.items():
            info = tarfile.TarInfo(name=name)
            info.size = len(data)
            info.mtime = 0
            tf.addfile(info, io.BytesIO(data))
    return md_data_build.sha256_file(path)


def _make_pem(der_payload: bytes) -> str:
    b64 = base64.encodebytes(der_payload).decode("ascii")
    return f"-----BEGIN CERTIFICATE-----\n{b64}-----END CERTIFICATE-----\n"


class MdDataBuildTests(unittest.TestCase):
    def _build_venue(self, td: str):
        base = Path(td)
        pw_attr = "pass" + "word"
        apns_xml = (
            b'<?xml version="1.0" encoding="utf-8"?>'
            b'<apns version="8">'
            b'<apn mcc="460" mnc="01" apn="ims" type="ims" '
            b'protocol="IPV4V6" roaming_protocol="IPV4V6" '
            + f'user="synthuser" {pw_attr}="synthval" authtype="1" />'.encode("ascii")
            + b'<apn mcc="460" mnc="01" apn="3gnet" type="default,supl" '
            b'user="u" />'
            b'<apn mcc="001" mnc="01" apn="sos" type="emergency" />'
            b"</apns>"
        )
        mbpi_xml = (
            b'<?xml version="1.0" encoding="UTF-8"?>'
            b"<serviceproviders>"
            b'<country code="cn">'
            b"<provider><name>China Unicom</name>"
            b'<gsm><network-id mcc="460" mnc="01"/></gsm>'
            b"</provider>"
            b"</country>"
            b"</serviceproviders>"
        )
        apns_tar = base / "apns.tar.gz"
        mbpi_tar = base / "mbpi.tar.gz"
        apns_sha = _make_tar_gz(apns_tar, {"apn/CN.xml": apns_xml})
        mbpi_sha = _make_tar_gz(mbpi_tar, {"mbpi/serviceproviders.xml": mbpi_xml})

        lock = base / "sources.lock"
        lock.write_text(
            "name\turl\tref\tsha256\tlicense\tnotes\n"
            f"lineage-apn-2842825e\thttps://example.invalid/a.gz\t1\t{apns_sha}\tApache-2.0\t-\n"
            f"mbpi-20261111\thttps://example.invalid/b.gz\t1\t{mbpi_sha}\tCC0-1.0\t-\n",
            encoding="utf-8",
        )
        ca_pem = base / "ca-certificates.crt"
        synthetic_der = b"\x30\x82\x00\x20DigiCert Synthetic Test Root"
        ca_pem.write_text(_make_pem(synthetic_der), encoding="utf-8")
        return base, apns_tar, mbpi_tar, ca_pem, lock, synthetic_der

    def test_refuses_hash_mismatch_against_sources_lock(self):
        with tempfile.TemporaryDirectory() as td:
            base, apns_tar, mbpi_tar, ca_pem, lock, _ = self._build_venue(td)
            apns_tar.write_bytes(b"corrupted")
            out = base / "out"
            rc = md_data_build.main([
                "--apns-tar", str(apns_tar),
                "--mbpi-tar", str(mbpi_tar),
                "--ca-bundle", str(ca_pem),
                "--sources-lock", str(lock),
                "--out", str(out),
            ])
            self.assertEqual(rc, 1)
            self.assertFalse((out / "vendor/etc/md/SHA256SUMS").exists())

    def test_generates_deterministic_tree_and_strips_credentials(self):
        with tempfile.TemporaryDirectory() as td:
            base, apns_tar, mbpi_tar, ca_pem, lock, synthetic_der = self._build_venue(td)
            out1 = base / "out1"
            out2 = base / "out2"
            for out in (out1, out2):
                rc = md_data_build.main([
                    "--apns-tar", str(apns_tar),
                    "--mbpi-tar", str(mbpi_tar),
                    "--ca-bundle", str(ca_pem),
                    "--sources-lock", str(lock),
                    "--out", str(out),
                ])
                self.assertEqual(rc, 0)

            md1 = out1 / "vendor/etc/md"
            md2 = out2 / "vendor/etc/md"
            self.assertEqual(
                (md1 / "SHA256SUMS").read_bytes(),
                (md2 / "SHA256SUMS").read_bytes(),
            )

            conf_460_01 = (md1 / "apncfg/460_01.conf").read_text(encoding="utf-8")
            self.assertIn("ims:ims:IPV4V6:IPV4V6::::", conf_460_01)
            self.assertNotIn("synthuser", conf_460_01)
            self.assertNotIn("synthval", conf_460_01)
            self.assertNotIn("3gnet", conf_460_01)

            raw_ts25 = (md1 / "plmn/TS25/raw_ts25.txt").read_bytes()
            self.assertEqual(raw_ts25, b"46001,China Unicom,China Unicom\r\n")
            shard = (md1 / "plmn/TS25/4/60.txt").read_bytes()
            self.assertEqual(shard, raw_ts25)
            self.assertEqual((md1 / "plmn/TS25/custom/custm.txt").read_bytes(), b"")

            tls_files = list((md1 / "cacerts/tls").glob("*.der"))
            ike_files = list((md1 / "cacerts/ikev2").glob("*.der"))
            self.assertEqual(len(tls_files), 1)
            self.assertEqual(len(ike_files), 1)
            self.assertEqual(tls_files[0].read_bytes(), synthetic_der)
            self.assertEqual(ike_files[0].read_bytes(), synthetic_der)
            self.assertEqual(
                hashlib.sha256(tls_files[0].read_bytes()).hexdigest()[:12],
                tls_files[0].stem.split("_")[-1],
            )


if __name__ == "__main__":
    unittest.main()
