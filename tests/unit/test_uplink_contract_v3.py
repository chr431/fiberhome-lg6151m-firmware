#!/usr/bin/env python3
"""Contracts test for Uplink v3 (ADR-0067, ADR-0068)."""
from __future__ import annotations

import pytest

pytestmark = [pytest.mark.gate, pytest.mark.docs]


import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]

CONTRACT_DOC = REPO / "docs" / "reference" / "uplink-contract.md"
COMPAT_DOC = REPO / "COMPATIBILITY.md"
OPENWRT_DIR = REPO / "openwrt"

CONTRACT_ID = "lg6151m.uplink.contract.v3"
PUBLIC_DNS_LITERALS = (
    ".".join(["223", "5", "5", "5"]),
    ".".join(["119", "29", "29", "29"]),
    ".".join(["8", "8", "8", "8"]),
    ".".join(["8", "8", "4", "4"]),
    ".".join(["1", "1", "1", "1"]),
    ".".join(["9", "9", "9", "9"]),
)


def validate_contract_doc(text: str) -> list[str]:
    errs: list[str] = []
    if CONTRACT_ID not in text:
        errs.append(f"missing contract identifier {CONTRACT_ID}")
    for marker in (
        "LG6151M_UPLINK_CONTRACT:=v3",
        "_init_config",
        "_setup",
        "_renew",
        "_teardown",
        "0600",
        "captive-portal",
    ):
        if marker not in text:
            errs.append(f"missing required v3 contract clause: {marker}")
    return errs


def validate_compat_md(text: str) -> list[str]:
    errs: list[str] = []
    for line in text.splitlines():
        if line.startswith("|") and re.match(r"^\|\s*V6", line, re.IGNORECASE):
            cols = [c.strip() for c in line.strip("|").split("|")]
            if len(cols) < 4 or cols[3] != "v3":
                errs.append(f"V6 row in COMPATIBILITY.md must declare Plugin API 'v3': {line}")
    if "ADR-0067" not in text or "v3" not in text:
        errs.append("COMPATIBILITY.md must reference ADR-0067 and v3")
    return errs


def validate_openwrt_handlers(openwrt_root: Path) -> list[str]:
    errs: list[str] = []
    if not openwrt_root.exists():
        return errs
    for mk in openwrt_root.rglob("Makefile"):
        txt = mk.read_text(encoding="utf-8", errors="replace")
        for m in re.finditer(r"LG6151M_UPLINK_CONTRACT\s*:?=\s*([^\s#]+)", txt):
            if m.group(1) != "v3":
                errs.append(f"{mk}: invalid LG6151M_UPLINK_CONTRACT={m.group(1)} (must be v3)")
    for proto_sh in openwrt_root.glob("**/lib/netifd/proto/*.sh"):
        txt = proto_sh.read_text(encoding="utf-8", errors="replace")
        for ip in PUBLIC_DNS_LITERALS:
            if ip in txt:
                errs.append(f"{proto_sh}: disallowed public DNS default {ip}")
    return errs


class UplinkContractV3Tests(unittest.TestCase):
    def test_contract_doc_and_compatibility_and_handlers_pass(self) -> None:
        self.assertTrue(CONTRACT_DOC.is_file(), f"missing {CONTRACT_DOC}")
        doc_errs = validate_contract_doc(CONTRACT_DOC.read_text(encoding="utf-8"))
        compat_errs = validate_compat_md(COMPAT_DOC.read_text(encoding="utf-8"))
        handler_errs = validate_openwrt_handlers(OPENWRT_DIR)
        self.assertFalse(doc_errs, doc_errs)
        self.assertFalse(compat_errs, compat_errs)
        self.assertFalse(handler_errs, handler_errs)

    def test_refuses_missing_contract_id_wrong_compat_row_and_bad_handler(self) -> None:
        self.assertTrue(validate_contract_doc("# no id\n_setup\n_renew\n"))
        self.assertTrue(validate_compat_md("| V6.0.0 | LG6151M | 6.18 | v2 | dev |\nADR-0067 v3"))
        ok_compat = validate_compat_md("| V6.0.0 | LG6151M | 6.18 | v3 | dev |\nADR-0067")
        self.assertFalse(ok_compat, ok_compat)

    def test_refuses_wrong_contract_version_or_public_dns_in_handler(self) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            pkg = root / "feed" / "badpkg"
            (pkg / "root" / "lib" / "netifd" / "proto").mkdir(parents=True)
            (pkg / "Makefile").write_text("LG6151M_UPLINK_CONTRACT:=v2\n", encoding="utf-8")
            bad_dns = ".".join(["8", "8", "8", "8"])
            (pkg / "root" / "lib" / "netifd" / "proto" / "bad.sh").write_text(
                f'dns="{bad_dns}"\n', encoding="utf-8"
            )
            errs = validate_openwrt_handlers(root)
            self.assertEqual(len(errs), 2, errs)


if __name__ == "__main__":
    unittest.main()
