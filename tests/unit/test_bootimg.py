import gzip
import struct
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import bootimg  # noqa: E402


def arm64_image(size=0x1000):
    raw = bytearray(size)
    raw[0x38:0x3C] = b"ARM\x64"
    struct.pack_into("<QQQ", raw, 8, 0x80000, size, 0)
    return bytes(raw)


def config(**overrides):
    cfg = {
        "name": "mt6990",
        "cmdline": "bootopt=64S3,32N2,64N2 ",
        "kernel_addr": 0,
        "ramdisk_addr": 16777216,
        "second_addr": 15728640,
        "tags_addr": 0,
        "page_size": 2048,
        "header_version": 2,
        "os_version": 131072,
        "dtb_addr": 32505856,
        "partition_size": 33554432,
    }
    cfg.update(overrides)
    return cfg


def dtb():
    body = bytearray(64)
    body[:4] = b"\xd0\x0d\xfe\xed"
    struct.pack_into(">I", body, 4, len(body))
    return bytes(body)


class BootImgTests(unittest.TestCase):
    def test_v2_header_and_payload(self):
        raw = arm64_image()
        image = bootimg.build_image(raw, dtb(), config())
        self.assertEqual(image[:8], b"ANDROID!")
        (
            _magic,
            kernel_size,
            kernel_addr,
            ramdisk_size,
            ramdisk_addr,
            second_size,
            second_addr,
            tags_addr,
            page_size,
            header_version,
            os_version,
        ) = struct.unpack_from("<8s10I", image, 0)
        self.assertEqual(kernel_addr, 0)
        self.assertEqual(ramdisk_size, 0)
        self.assertEqual(ramdisk_addr, 16777216)
        self.assertEqual(second_size, 0)
        self.assertEqual(second_addr, 15728640)
        self.assertEqual(tags_addr, 0)
        self.assertEqual(page_size, 2048)
        self.assertEqual(header_version, 2)
        self.assertEqual(os_version, 131072)
        self.assertEqual(image[48:64].split(b"\0")[0], b"mt6990")
        self.assertEqual(image[64:576].split(b"\0")[0], b"bootopt=64S3,32N2,64N2 ")
        self.assertEqual(struct.unpack_from("<I", image, 1644)[0], 1660)
        self.assertEqual(struct.unpack_from("<I", image, 1648)[0], len(dtb()))
        self.assertEqual(struct.unpack_from("<Q", image, 1652)[0], 32505856)
        payload = image[page_size : page_size + kernel_size]
        self.assertEqual(gzip.decompress(payload), raw)
        self.assertEqual(len(image) % page_size, 0)

    def test_bss_inclusive_image_size_is_allowed(self):
        raw = bytearray(arm64_image())
        struct.pack_into("<Q", raw, 16, len(raw) + 4096)
        image = bootimg.build_image(bytes(raw), dtb(), config())
        self.assertEqual(image[:8], b"ANDROID!")

    def test_pad_to_partition(self):
        image = bootimg.build_image(arm64_image(), dtb(), config(partition_size=8192))
        padded = bootimg.pad_to_partition(image, config(partition_size=8192))
        self.assertEqual(len(padded), 8192)
        self.assertTrue(padded.startswith(image))

    def test_rejects_non_arm64(self):
        with self.assertRaises(ValueError):
            bootimg.build_image(b"\0" * 0x100, dtb(), config())

    def test_rejects_oversize(self):
        with self.assertRaises(ValueError):
            bootimg.build_image(arm64_image(), dtb(), config(partition_size=1024))

    def test_load_config(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "boot.json"
            path.write_text(__import__("json").dumps(config()), encoding="utf-8")
            cfg = bootimg.load_config(path)
            self.assertEqual(cfg["page_size"], 2048)


if __name__ == "__main__":
    unittest.main()
