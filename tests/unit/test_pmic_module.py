"""Host-only checks for the v5pmic probes and their build script.

The modules need a kernel tree and hardware; what a host can hold is the data
they carry. The register tables, the #defines and the compatible strings are
read structurally and compared with what owns the fact: the two reference
documents that recovered the map
(docs/reference/mt6361-regulator.md, docs/investigations/rtc-hardware.md) and
the board's device tree, which is what the kernel matches the driver against.
The read-only property is read off the calls the sources make, not off their
spelling. The build script is still a shell script with a fail-closed front end.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "src" / "lg6151m-pmic" / "mt6361-peek.c"
RTC_MODULE = ROOT / "src" / "lg6151m-pmic" / "mt6685-peek.c"
MAKEFILE = ROOT / "src" / "lg6151m-pmic" / "Makefile"
PMIC = MODULE.parent
BUILD = ROOT / "tools" / "build" / "pmic_module_build.sh"
PATCH = ROOT / "patches" / "kernel" / "0002-spmi-mtk-pmif-mt6990.patch"
DOC = ROOT / "docs" / "reference" / "mt6361-regulator.md"
RTC_DOC = ROOT / "docs" / "investigations" / "rtc-hardware.md"
DTS = ROOT / "board" / "lg6151m" / "mt6990-fiberhome-lg6151m.dts"
SPMI_NODE = "spmi@12804000"

# The SPMI and regmap calls that write a register: a probe that makes one is a
# writer, and one write to a rail's enable bit is a bricked supply.
WRITE_CALLS = (
    "spmi_register_write",
    "spmi_ext_register_write",
    "spmi_ext_register_writel",
    "regmap_write",
    "regmap_update_bits",
    "regmap_bulk_write",
)
# The entry points a probe reaches the part through: SPMI's own API, regmap's,
# and the controller's command hooks (read_cmd/write_cmd).
BUS_PREFIXES = ("spmi_", "regmap_")
BUS_SUFFIXES = ("_cmd",)
# What a bus call's name says about its direction, for the APIs no list knows.
WRITE_SHAPE = re.compile(r"write|update_bits|set_bits|clear_bits|rmw|_set\b")
# kernel/module/license.c: the MODULE_LICENSE strings the kernel accepts for a
# module that uses a GPL-only export such as spmi_ext_register_readl.
GPL_LICENCES = ("GPL", "GPL v2", "GPL and additional rights", "Dual BSD/GPL",
                "Dual MIT/GPL", "Dual MPL/GPL")


# -- reading the C sources and the documents as data --------------------------

def c_defines(src: str) -> dict[str, int]:
    """The `#define NAME <number>` constants a source declares."""
    return {name: int(value, 0) for name, value in
            re.findall(r"^#define\s+(\w+)\s+(0x[0-9a-fA-F]+|\d+)\s*$", src, re.M)}


def table_regs(src: str, name: str) -> list[int]:
    return [row["reg"] for row in peek_table(src, name)]


def peek_table(src: str, name: str) -> list[dict[str, object]]:
    """One `static const struct peek_reg <name>[]` as {reg, what, name} records."""
    body = re.search(name + r"\[\]\s*=\s*\{(.*?)\n\};", src, re.S)
    if body is None:
        raise AssertionError("%s[] is not in the probe" % name)
    return [{"reg": int(reg, 16), "what": what, "name": label}
            for reg, what, label in re.findall(
                r"\{\s*(0x[0-9a-fA-F]+)\s*,\s*\"([^\"]+)\"\s*,\s*\"([^\"]+)\"\s*\}",
                body.group(1))]


def call_names(src: str) -> set[str]:
    """Every function the source calls, by name."""
    return set(re.findall(r"\b([A-Za-z_]\w*)\s*\(", src))


def bus_accesses(src: str) -> set[str]:
    """The calls that reach a register bus - the only way to touch the part."""
    return {name for name in call_names(src)
            if name.startswith(BUS_PREFIXES) or name.endswith(BUS_SUFFIXES)}


def module_licences(src: str) -> list[str]:
    return re.findall(r"MODULE_LICENSE\(\s*\"([^\"]+)\"\s*\)", src)


def built_modules(makefile: str) -> set[str]:
    """The module names a kernel Makefile builds (`obj-m += <name>.o`)."""
    return set(re.findall(r"^obj-m\s*\+=\s*([\w-]+)\.o\s*$", makefile, re.M))


def bullet(doc: str, marker: str) -> str:
    """One markdown bullet, its continuation lines included."""
    lines = doc.splitlines()
    for index, line in enumerate(lines):
        if marker not in line:
            continue
        out = [line]
        for following in lines[index + 1:]:
            if not following.strip() or following.startswith("- "):
                break
            out.append(following)
        return "\n".join(out)
    raise AssertionError("the document has no bullet on %s" % marker)


def dts_node(text: str, node: str) -> str:
    """The body of one DTS node, by counting braces (a node has no other brace)."""
    start = text.index(node + " {")
    opening = text.index("{", start)
    depth = 0
    for index in range(opening, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[opening:index]
    raise AssertionError("%s has no closing brace" % node)


def dts_compatibles(text: str, node: str) -> set[str]:
    return set(re.findall(r"compatible\s*=\s*\"([^\"]+)\"", dts_node(text, node)))


def dts_cell(text: str, node: str, prop: str) -> int:
    """One single-cell integer property of a DTS node (`base = <0x580>`)."""
    found = re.search(r"\b%s\s*=\s*<\s*(0x[0-9a-fA-F]+|\d+)\s*>" % prop,
                      dts_node(text, node))
    if found is None:
        raise AssertionError("%s has no %s property" % (node, prop))
    return int(found.group(1), 0)


def rail_rows(doc: str) -> dict[str, dict[str, object]]:
    """The document's modem-rail table, by rail name.

    | rail | DTS name | type | enable reg | enable mask | vsel reg | ...
    """
    rows: dict[str, dict[str, object]] = {}
    for line in doc.splitlines():
        cells = [cell.strip().strip("`") for cell in line.strip().strip("|").split("|")]
        if len(cells) != 9 or not re.fullmatch(r"(BUCK|LDO)\d+", cells[0]):
            continue
        rows[cells[0]] = {"what": cells[2], "enable": int(cells[3], 16),
                          "vsel": int(cells[5], 16), "vsel_on": int(cells[7], 16)}
    if not rows:
        raise AssertionError("the document has no rail table")
    return rows


def measured_rtc_fields(doc: str) -> dict[str, int]:
    """The RTC block offsets the document measured, by field name.

    Each measured offset is followed in the same sentence by the field it is
    (`+0x12` is the seconds counter), so the join is on the field's name.
    """
    fields = {"second": "sec", "minute": "min", "hour": "hou", "day": "dom",
              "month": "mth"}
    out: dict[str, int] = {}
    for offset, word in re.findall(
            r"`\+0x([0-9a-fA-F]{2})`[^`]*?(second|minute|hour|day|month)", doc):
        out.setdefault(fields[word], int(offset, 16))
    return out


class Mt6361ProbeTests(unittest.TestCase):
    """The MT6361 probe's tables are the map the reference document recovered."""

    def setUp(self):
        self.src = MODULE.read_text(encoding="utf-8")
        self.doc = DOC.read_text(encoding="utf-8")
        self.bucks = peek_table(self.src, "buck_regs")
        self.ldos = peek_table(self.src, "ldo_regs")
        self.vsel = peek_table(self.src, "vsel_regs")

    def test_the_tables_cover_the_rails_the_document_counts(self):
        counts = re.search(r"(\d+)\s+bucks and (\d+)\s+LDOs", self.doc)
        self.assertIsNotNone(counts, "the document no longer counts its rails")
        self.assertEqual(len(self.bucks), int(counts.group(1)))
        self.assertEqual(len(self.ldos), int(counts.group(2)))

    def test_the_buck_walk_is_the_documents(self):
        """The document states the buck enable walk; the probe reads that walk."""
        walked = re.findall(r"`(0x[0-9a-fA-F]+)`", bullet(self.doc, "**BUCK n**"))
        self.assertEqual(table_regs(self.src, "buck_regs"),
                         [int(reg, 16) for reg in walked])

    def test_the_modem_rails_are_on_the_documents_registers(self):
        """Each row of the document's table names three registers the probe reads."""
        by_reg = {row["reg"]: row for row in self.bucks + self.ldos}
        vsel_by_reg = {row["reg"]: row for row in self.vsel}
        for rail, row in rail_rows(self.doc).items():
            with self.subTest(rail=rail):
                enable = by_reg.get(row["enable"])
                self.assertIsNotNone(enable, "%s: no table entry for 0x%04x"
                                     % (rail, row["enable"]))
                self.assertEqual(enable["what"], row["what"])
                self.assertTrue(enable["name"].startswith(rail),
                                "%s is read under the name %s" % (rail, enable["name"]))
                vsel = vsel_by_reg.get(row["vsel"])
                self.assertIsNotNone(vsel, "%s: no selector entry for 0x%04x"
                                     % (rail, row["vsel"]))
                self.assertTrue(vsel["name"].startswith(rail),
                                "%s selects through %s" % (rail, vsel["name"]))
                self.assertTrue(row["vsel_on"] in vsel_by_reg,
                                "%s: the vsel-on register 0x%04x is not read"
                                % (rail, row["vsel_on"]))

    def test_the_ldo_table_names_every_ldo_except_the_one_the_part_lacks(self):
        slots = re.search(r"n = 1\.\.(\d+)", self.doc)
        self.assertIsNotNone(slots, "the document no longer counts the LDO slots")
        missing = re.search(r"no LDO(\d+)", self.doc)
        self.assertIsNotNone(missing, "the document no longer names the missing LDO")
        wanted = {"LDO%d" % n for n in range(1, int(slots.group(1)) + 1)} \
            - {"LDO%s" % missing.group(1)}
        self.assertEqual({str(row["name"]).split("-")[0] for row in self.ldos}, wanted)

    def test_the_ldo_table_is_in_address_order(self):
        """Device tree order: each rail is one stride, or one slot, further on."""
        addresses = table_regs(self.src, "ldo_regs")
        strides = [later - earlier for earlier, later in zip(addresses, addresses[1:])]
        self.assertFalse([stride for stride in strides if stride not in (0x20, 0x40)],
                         "the LDO addresses are not walkable: %s" % strides)

    def test_the_probes_only_read_the_part(self):
        """One write to a rail's enable bit is a bricked supply; none is made."""
        for path in (MODULE, RTC_MODULE):
            with self.subTest(module=path.name):
                accesses = bus_accesses(path.read_text(encoding="utf-8"))
                self.assertTrue(accesses, "%s never reaches the part" % path.name)
                known = sorted(accesses & set(WRITE_CALLS))
                self.assertFalse(known, "%s writes through %s" % (path.name, known))
                shaped = sorted(call for call in accesses if WRITE_SHAPE.search(call))
                self.assertFalse(shaped, "%s reaches the part to write: %s"
                                 % (path.name, shaped))
                self.assertTrue([call for call in accesses if "read" in call],
                                "%s reads no register at all" % path.name)


class ProbeBindingTests(unittest.TestCase):
    """What makes a probe load: a GPL-compatible licence and a node that exists."""

    def test_every_probe_declares_a_gpl_compatible_licence(self):
        """spmi_ext_register_readl is a GPL-only export; any other licence refuses."""
        for path in (MODULE, RTC_MODULE):
            with self.subTest(module=path.name):
                licences = module_licences(path.read_text(encoding="utf-8"))
                self.assertTrue(licences, "%s declares no MODULE_LICENSE" % path.name)
                self.assertFalse([name for name in licences
                                  if name not in GPL_LICENCES],
                                 "%s declares %s; the kernel refuses its exports"
                                 % (path.name, licences))

    def test_every_probe_binds_a_node_the_board_declares(self):
        """A compatible the device tree does not carry never probes."""
        declared = dts_compatibles(DTS.read_text(encoding="utf-8"), SPMI_NODE)
        for path in (MODULE, RTC_MODULE):
            with self.subTest(module=path.name):
                bound = set(re.findall(r"\.compatible\s*=\s*\"([^\"]+)\"",
                                       path.read_text(encoding="utf-8")))
                self.assertEqual(bound - declared, set(),
                                 "%s binds %s, which %s does not declare"
                                 % (path.name, sorted(bound - declared), SPMI_NODE))


class RtcProbeTests(unittest.TestCase):
    """The MT6685 probe: the block and the fields the document measured."""

    def setUp(self):
        self.src = RTC_MODULE.read_text(encoding="utf-8")
        self.doc = RTC_DOC.read_text(encoding="utf-8")
        self.defines = c_defines(self.src)

    def test_the_probe_decodes_the_fields_the_document_measured(self):
        measured = measured_rtc_fields(self.doc)
        self.assertTrue(measured, "the document no longer records the RTC's fields")
        self.assertEqual({key: self.defines.get("OFF_" + key.upper())
                          for key in measured}, measured)

    def test_the_block_is_where_the_board_device_tree_puts_it(self):
        self.assertEqual(self.defines.get("RTC_BASE"),
                         dts_cell(DTS.read_text(encoding="utf-8"), "mt6685_rtc", "base"))

    def test_the_block_is_as_long_as_the_document_read(self):
        read = re.search(r"reads (\d+) bytes", self.doc)
        self.assertIsNotNone(read, "the document no longer states the block length")
        self.assertEqual(self.defines.get("RTC_BLOCK"), int(read.group(1)))


class BuildTests(unittest.TestCase):
    def test_the_makefile_builds_every_probe_source(self):
        """A probe the Makefile does not list is copied by the build and never built."""
        sources = {path.stem for path in PMIC.glob("*.c")}
        built = built_modules(MAKEFILE.read_text(encoding="utf-8"))
        self.assertFalse(sorted(sources - built),
                         "src/lg6151m-pmic has sources this Makefile does not build: %s"
                         % sorted(sources - built))

    def test_patch_file_mentions_the_soc_binding(self):
        text = PATCH.read_text(encoding="utf-8")
        self.assertIn("mediatek,mt6990-spmi", text)
        self.assertIn("vlp_pmif_clk_mux", text)

    def test_script_is_valid_shell(self):
        bash = shutil.which("bash")
        if bash is None:
            self.skipTest("bash is not available on this host")
        proc = subprocess.run([bash, "-n", str(BUILD)], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_script_refuses_a_tree_that_is_not_a_kernel(self):
        bash = shutil.which("bash")
        if bash is None:
            self.skipTest("bash is not available on this host")
        proc = subprocess.run(
            [bash, str(BUILD), "--src", str(ROOT / "not-a-kernel-tree")],
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 2)
        self.assertIn("usage:", proc.stderr)


if __name__ == "__main__":
    unittest.main()
