#!/usr/bin/env python3
"""The case register: names and positions pinned, functions joined to the tree.

docs/reference/board-io-registry.md is the one place that says what a hand can
touch on this box and what each thing does. A row's name and physical position
are constants - the case does not change with a build - so they are pinned by
digest here, and a rename, a reorder or a moved jack has to be a two-file change
that reviews as what it is. A function cell is a claim about the code, so the
same module joins it to the tree both sides parsed: the panel's channel set and
each lamp's pin against the board DT and v5led, the wired jacks against the two
boot scripts that own them, the USB row against the gadget script and the two
network models, and the power key's settings against the daemon and the driver.
The "no function" rows are held too: nothing reads the WPS key, and only the
PMIC driver reports the power key - the peek that measured its pin does not.

The digest is the pin, not a copy of the table. When a rename is real, edit the
register and run this module: the failure prints the canonical text to pin, so
the fix is one paste plus the ADR that justifies changing a constant.
"""

import hashlib
import json
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REGISTER = ROOT / "docs" / "reference" / "board-io-registry.md"
DTS = ROOT / "board" / "lg6151m" / "mt6990-fiberhome-lg6151m.dts"
V5LED = ROOT / "src" / "lg6151m-led" / "lg6151m-led.c"
NL = chr(10)

# sha256 of "<id>|<name>|<position>" per row plus a trailing newline, in table
# order, and the row count. The value is the case itself (operator, 2026-11-27);
# nothing in the tree can compute it, which is why it is a pin.
PINS = {
    "FRONT": ("f1e313def56c6fb584c77b7a3a9272c9d4984096d49180eabc22ff52fd3cb8fb", 5),
    "BOTTOM": ("003cb754365ad03f099ec40dad2a1a4f40a05cee73d6996fc59abf8d5b925d09", 3),
    "BACK": ("ef99d33633c9a78bcb588cb7e25bff19c01c1bfd1130263035e0c9a3aa7c01a9", 5),
}


def table(tag):
    """One marked table as rows of [id, name, position, function, proof]."""
    text = REGISTER.read_text(encoding="utf-8")
    begin = "<!-- BOARD-IO:" + tag + " -->"
    end = "<!-- /BOARD-IO:" + tag + " -->"
    if begin not in text or end not in text:
        raise AssertionError(tag + ": the table markers are gone from " + REGISTER.name)
    block = text.split(begin, 1)[1].split(end, 1)[0]
    lines = [ln for ln in block.splitlines() if ln.startswith("|")]
    rows = []
    for line in lines[2:]:  # header and the --- separator
        cells = [c.strip() for c in line.split("|")[1:-1]]
        if len(cells) != 5:
            raise AssertionError(tag + ": a row is not five cells: " + repr(line))
        rows.append(cells)
    return rows


def canonical(rows):
    return "".join(r[0] + "|" + r[1] + "|" + r[2] + NL for r in rows)


def bare(cell):
    return cell.strip().strip("`")


def read(path):
    return path.read_text(encoding="utf-8")


def scan(cache, bases, needles, suffixes=(".c", ".h", ".sh", ".conf", ".json", ".svc")):
    """Files under the named trees that mention any needle. Text only."""
    hits = []
    for base in bases:
        for path in (ROOT / base).rglob("*"):
            if not path.is_file() or path.suffix not in suffixes:
                continue
            text = cache.get(path)
            if text is None:
                text = path.read_text(encoding="utf-8", errors="ignore")
                cache[path] = text
            if any(n in text for n in needles):
                hits.append(str(path.relative_to(ROOT)))
    return sorted(hits)


# include/dt-bindings/gpio/gpio.h: the flag the gpio-keys binding reads to know
# that a closed key pulls the pad low, so a press is 0.
DT_ACTIVE_LOW = 1

# A lamp's channel: the DT label the kernel's gpio-leds driver makes a device
# of, and the only name v5led can reach one by.
PANEL_CHANNEL = r"(?:lg6851f|5g_evb)[a-z0-9_:-]*"

DTS_LED = re.compile(r'label = "([^"]+)";\s*gpios = <([^>]+)>;')


def node_body(text, header):
    """The body of the device-tree node opened by `header {`."""
    at = text.find(header + " {")
    if at < 0:
        raise AssertionError(header + " is gone from the device tree")
    depth = 0
    for i in range(at + len(header), len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[at + len(header) + 1:i]
    raise AssertionError("the node " + header + " is not closed")


def gpio_cells(spec):
    """(controller, pin, flags) of one dt gpios value."""
    cells = spec.split()
    if len(cells) != 3:
        raise AssertionError("a gpios value is three cells: <" + spec + ">")
    try:
        flags = int(cells[2], 0)
    except ValueError:
        flags = {"GPIO_ACTIVE_HIGH": 0, "GPIO_ACTIVE_LOW": 1}[cells[2]]
    return cells[0], int(cells[1], 0), flags


def dt_leds():
    """The gpio-leds node as {label: pin} - what the kernel makes a lamp of."""
    body = node_body(read(DTS), "gpio_leds")
    return {label: gpio_cells(spec)[1] for label, spec in DTS_LED.findall(body)}


def backticked(text, pattern):
    """The tokens `text` writes in backticks, keeping those matching `pattern`."""
    return {token for token in re.findall(r"`([^`]+)`", text)
            if re.fullmatch(pattern, token)}


def register_channels():
    """The front table's panel channels."""
    return {channel for row in table("FRONT") for cell in row[3:5]
            for channel in backticked(cell, PANEL_CHANNEL)}


def register_pins():
    """The front table's per-lamp pin claim: {channel: pio}.

    Row 1 writes the WAN lamp's channel as `channel` (pio 16; ...); rows 2-4
    write theirs as `channel` pio N colour.
    """
    claims = {}
    for row in table("FRONT"):
        for cell in row[3:5]:
            for channel, pin in re.findall(
                    r"`(" + PANEL_CHANNEL + r")`\s*\(?\s*pio (\d+)", cell):
                claims[channel] = int(pin)
    return claims


def c_array_strings(text, name):
    """The string literals of one C initializer, its comments removed."""
    body = text.split(name, 1)[1].split("};", 1)[0]
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    return re.findall(r'"([^"]+)"', re.sub(r"//[^\n]*", "", body))


def v5led_channels():
    """The channel names in v5led's led_names[] initializer."""
    return set(c_array_strings(read(V5LED), "led_names[LG_LED_COUNT]"))


def shell_assign(text, name):
    """One shell assignment's value - the script's own data, not its spelling."""
    found = re.search(r"^%s=(.*)$" % re.escape(name), text, re.M)
    if found is None:
        raise AssertionError("no %s= in the script" % name)
    return bare(found.group(1)).strip("\"'")


def shell_default(text, name):
    """The fallback of `NAME=${V5_SOMETHING:-<fallback>}`."""
    found = re.search(r"^%s=\$\{[A-Z0-9_]+:-([^}]*)\}$" % re.escape(name), text, re.M)
    if found is None:
        raise AssertionError("no defaulted %s= in the script" % name)
    return found.group(1).strip()


def c_value(text, name):
    """One #define or initializer value from a C file, by its name."""
    found = (re.search(r"#define\s+%s\s+([0-9a-zA-Z_]+)\s*$" % re.escape(name), text, re.M)
             or re.search(r"\b%s\s*=\s*(\"[^\"]*\"|[0-9]+)\s*;" % re.escape(name), text))
    if found is None:
        raise AssertionError("no %s in the C file" % name)
    return found.group(1)


def c_int(text, name):
    return int(c_value(text, name), 0)


def c_str(text, name):
    return c_value(text, name).strip('"')


def wired(row):
    """The ethernet device a row's cells name."""
    return {dev for cell in row[3:5] for dev in backticked(cell, r"eth[0-9]")}


class CaseRegisterTest(unittest.TestCase):
    def all_rows(self):
        rows = []
        for tag in ("FRONT", "BOTTOM", "BACK"):
            rows.extend(table(tag))
        return rows

    def row(self, name):
        for r in self.all_rows():
            if bare(r[1]) == name:
                return r
        self.fail("the register has no row named " + name)

    # -- the constants -------------------------------------------------

    def test_the_names_and_positions_are_the_frozen_set(self):
        for tag, (want, count) in PINS.items():
            rows = table(tag)
            self.assertEqual(len(rows), count, tag + ": the case has that many rows")
            got = hashlib.sha256(canonical(rows).encode("utf-8")).hexdigest()
            if got != want:
                self.fail(
                    tag + ": a name or a physical position changed. A constant of the"
                    " case cannot move silently: if the case really changed, write the"
                    " ADR and pin this digest:" + NL + got + NL + "canonical rows:" + NL
                    + canonical(rows))

    def test_the_rows_are_thirteen_numbered_rows_and_no_name_repeats(self):
        # The digest is the pin, not a copy of the names: this test only holds
        # the shape a reader relies on (1..13, one row per name).
        rows = self.all_rows()
        self.assertEqual([r[0] for r in rows], [str(i) for i in range(1, 14)])
        names = [bare(r[1]) for r in rows]
        self.assertEqual(len(set(names)), len(names), "a name appears twice")

    # -- the functions, proved against the tree -------------------------

    def test_every_row_states_a_function_and_cites_a_file_that_exists(self):
        for r in self.all_rows():
            self.assertTrue(r[3].strip(), bare(r[1]) + ": an empty function cell")
            if "no software path" in r[4]:
                # A row with no software behind it has no file to cite: the
                # case is the evidence, and the register says so in the cell.
                continue
            cited = re.findall(
                "(?:src|rootfs|docs|board|configs|tests|tools)/[A-Za-z0-9_./-]+", r[4])
            self.assertTrue(cited, bare(r[1]) + ": no file proves the function claim")
            for ref in cited:
                self.assertTrue((ROOT / ref).exists(), bare(r[1]) + ": " + ref + " does not exist")

    def test_the_panel_channels_are_one_set_in_the_register_the_dt_and_v5led(self):
        """One set of channel names: the front table, the board DT and v5led.

        The DT is the interface - the kernel's gpio-leds driver makes a
        /sys/class/leds device per `label`, and v5led reaches a lamp only
        through that label - so the register, the DT and the driver's name
        array are joined as sets, not searched for as strings. A channel the
        register promises and the DT lacks is a lamp the box cannot light.

        The three unused stock channels (`5g_evb_sim`, `wifi_mesh`,
        `net_mode`) stay outside the set on purpose: the register records
        them as candidates for LED-PWR, and no measurement has tied one to it.
        """
        named = register_channels()
        driven = v5led_channels()
        self.assertEqual(named, driven, "the register and v5led disagree about the panel")
        leds = dt_leds()
        # Every LG6851F channel the DT declares is a lamp some row owns. The
        # stock 5g_evb_* namespace is the vendor's: the register claims the one
        # lamp it uses (voice) and records the other three as unmeasured.
        panel = {label for label in leds if label.startswith("lg6851f:")}
        claimed = {channel for channel in named if channel.startswith("lg6851f:")}
        self.assertEqual(panel, claimed,
                         "the DT carries a panel channel the register does not name")
        for channel in sorted(driven):
            with self.subTest(channel=channel):
                self.assertIn(channel, leds, "v5led drives a channel the DT does not declare")

    def test_each_lamp_channel_sits_on_the_pin_the_register_states(self):
        """The register's "pio N" per lamp, against the DT's gpios cell.

        The pin is the hardware fact the kernel hands the LED, and the 5G
        lamp's colour order is only as good as the pin each channel is on:
        the DT's "5g-fair"/"5g-bad" labels are historical, so the pin is what
        ties the register's green/orange/red to a wire. Every lamp must state
        its pin, or the claim silently leaves the join.
        """
        claims = register_pins()
        self.assertEqual(set(claims), register_channels(), "every lamp states its pin")
        leds = dt_leds()
        for channel, pin in sorted(claims.items()):
            with self.subTest(channel=channel):
                self.assertEqual(leds.get(channel), pin,
                                 channel + ": the DT does not put the channel on that pio")

    def test_the_wired_jacks_carry_the_roles_the_register_states(self):
        """LAN2 is the LAN bridge's port and LAN1/WAN the uplink's, both parsed.

        Each script's own assignment is the code half - S35lan bridges the
        port it lists, S36wan owns the one it names - and the register's row
        is the case half. A script that swapped ports would leave the back
        panel's labels lying about which jack carries the management side.
        """
        lan = set(shell_assign(read(ROOT / "rootfs/etc/rc.d/S35lan"), "PORTS").split())
        wan = shell_assign(read(ROOT / "rootfs/etc/rc.d/S36wan"), "WAN_DEV")
        self.assertEqual(lan, wired(self.row("LAN2")),
                         "the LAN bridge is not on the jack's port")
        self.assertEqual({wan}, wired(self.row("LAN1/WAN")),
                         "the uplink is not on the jack's port")

    def test_usb_stays_a_device_mode_management_link(self):
        """The gadget's function set, its address and its zone, joined.

        test_usb_gadget.py proves what S38usb builds and binds and what the
        `usb` zone admits; this joins the register's row to the same values,
        so the page cannot claim a function set, an address or a zone the
        image does not carry. Membership and leases are asserted here because
        the model, not the script, is where they would appear.
        """
        cells = " ".join(self.row("USB-C")[3:5])
        gadget = re.search(r"binds one gadget \(`([^`]+)`", cells)
        carries = re.search(r"`(usb[0-9])` carries `([0-9.]+/[0-9]+)`", cells)
        zone_name = re.search(r"one nft zone \(`([^`]+)`\)", cells)
        for found, what in ((gadget, "function set"), (carries, "address"),
                            (zone_name, "zone")):
            self.assertIsNotNone(found, "the register no longer states the USB " + what)
        interface, address, stated_zone = carries.group(1), carries.group(2), zone_name.group(1)

        script = read(ROOT / "rootfs/etc/rc.d/S18usb")
        self.assertEqual(shell_default(script, "FUNCS"), gadget.group(1))
        self.assertEqual(shell_default(script, "ADDR"), address)

        zones = json.loads(read(ROOT / "configs/net/nft.json"))["zones"]
        carrying = [name for name, zone in zones.items() if interface in zone["interfaces"]]
        self.assertEqual(len(carrying), 1, "the USB link sits in exactly one zone")
        self.assertEqual(carrying[0], stated_zone, "the zone is not the one the register names")
        model = json.loads(read(ROOT / "configs/net/net.json"))
        link = next(iface for iface in model["interfaces"] if iface["name"] == interface)
        self.assertFalse(link.get("master"), "the USB link is never a br-lan member")
        pools = json.loads(read(ROOT / "configs/net/dhcp.json"))["pools"]
        self.assertFalse([pool for pool in pools if pool["interface"] == interface],
                         "the register promises no DHCP on the USB link")

    def test_the_reset_hole_is_still_the_key_the_register_names(self):
        """The DT's gpio-keys node, parsed: pad 110, active low, KEY_RESTART.

        The node is the interface - the kernel's gpio-keys driver reads the
        pad and reports `linux,code` - so the register's "pio 110" and
        `KEY_RESTART` are joined to the node's own cells rather than looked
        up in its text. A moved pad or a re-coded key is a different button.
        """
        node = node_body(read(DTS), "button-reset")
        spec = re.search(r"gpios = <([^>]+)>;", node)
        code = re.search(r"linux,code = <([^>]+)>;", node)
        self.assertIsNotNone(spec, "the reset node carries no gpios")
        self.assertIsNotNone(code, "the reset node carries no key code")
        _controller, pin, flags = gpio_cells(spec.group(1))
        row = self.row("RESET")
        stated_pin = re.search(r"pio (\d+)", " ".join(row[3:5]))
        self.assertIsNotNone(stated_pin, "the register no longer states the reset pad")
        self.assertEqual(pin, int(stated_pin.group(1)),
                         "the DT's reset pad is not the register's pio")
        self.assertEqual(flags, DT_ACTIVE_LOW, "a pressed key pulls the pad low")
        self.assertEqual({code.group(1).strip()}, backticked(" ".join(row[3:5]), r"KEY_[A-Z_]+"),
                         "the DT's key code is not the one the register names")
        key_core = read(ROOT / "src/lg6151m-keyd/key_core.h")
        self.assertEqual(key_core.count("#define LG_KEY_RESTART 0x198"), 1)

    # -- the absences: a "no function" row must stay true --------------

    def test_wps_key_reader_is_v5keyd_boot_check_only(self):
        cache = {}
        hits = scan(cache, ("src", "rootfs"), ("KEY_WPS",))
        self.assertEqual(hits, ["src/lg6151m-keyd/lg6151m-keyd.c"],
                         "WPS key reader must be v5keyd (--boot-check slot switch) only")
        for path in (ROOT / "rootfs").rglob("*"):
            if path.is_file() and path.suffix in (".conf", ".sh"):
                self.assertNotIn("wps_state", read(path), str(path) + ": hostapd WPS is configured")

    def test_the_power_key_has_exactly_its_readers_and_one_reporter(self):
        """ADR-0044: the PMIC driver reports it, v5keyd decides, nothing else.

        A fourth file that names the key is a second reader, and a second
        reader is a second opinion about what a press means. The third is the
        read-only peek that measured the pin; it is a tool, never an image's,
        and it must not report: a second input reporter would publish the same
        press twice, under two names.
        """
        cache = {}
        hits = scan(cache, ("src", "rootfs"), ("KEY_POWER", "powerkey"))
        self.assertEqual(hits, ["src/lg6151m-keyd/lg6151m-keyd.c", "src/lg6151m-pmic/mt6361-keys-peek.c",
                                "src/lg6151m-pmic/mt6361-pwrkey.c"],
                         "the power key's readers changed")
        reporters = [path for path in hits
                     if "input_report_key" in read(ROOT / path)]
        self.assertEqual(reporters, ["src/lg6151m-pmic/mt6361-pwrkey.c"],
                         "only the driver may report the key; the peek only measures it")

    def test_the_power_key_settings_are_the_ones_the_register_states(self):
        """The 4 s hold, its tool and the 8 s ceiling, joined doc to code.

        ADR-0044 fixes the numbers; the register repeats them for a reader and
        the daemon is where they take effect (p2_scenarios `power_key` proves
        the behaviour with the real binary). Here the two statements are
        parsed and compared, so a change on either side has to be one change.
        """
        cells = " ".join(self.row("POWER")[3:5])
        hold = re.search(r"`--power-hold-ms`, (\d+)", cells)
        tool = re.search(r"-> `(/[^`]+)`", cells)
        ceiling = re.search(r"past about (\d+) s", cells)
        for found, what in ((hold, "hold"), (tool, "tool"), (ceiling, "ceiling")):
            self.assertIsNotNone(found, "the register no longer states the power key's " + what)
        daemon = read(ROOT / "src/lg6151m-keyd/lg6151m-keyd.c")
        self.assertEqual(c_int(daemon, "c.power_hold_ms"), int(hold.group(1)))
        self.assertEqual(c_str(daemon, "c.power_tool"), tool.group(1))
        self.assertEqual(c_int(daemon, "POWER_HOLD_MAX_MS"), int(ceiling.group(1)) * 1000)

    def test_the_pmic_register_is_the_one_the_register_names(self):
        """Bit 4 of MT6361 0x0c0, read only - the address and the direction.

        The register number came from the vendor kernel's driver and the
        level from the peek on the box; the code must read the same register,
        and the driver must stay a reader: ADR-0044 records that a write to
        the PMIC's mode or time registers moves the hard cut and the power-on
        hold, whose meaning is unmeasured.
        """
        cells = " ".join(self.row("POWER")[3:5])
        stated = re.search(r"`(0x[0-9a-fA-F]{3})`", cells)
        self.assertIsNotNone(stated, "the register no longer states the PMIC register")
        driver = read(ROOT / "src/lg6151m-pmic/mt6361-pwrkey.c")
        self.assertEqual(c_int(driver, "MT6361_REG_PWRKEY_STAT"), int(stated.group(1), 16))
        self.assertNotIn("spmi_ext_register_writel", driver,  # v5t: invariant ADR-0044: the PMIC's mode and time registers are the preloader's; a write could move the 8 s hard cut, so the key driver reads and never writes
                         "the key driver must stay read-only: the mode registers are the PMIC's")

    def test_the_power_lamp_is_still_driven_by_nobody(self):
        array = read(V5LED).split("led_names[LG_LED_COUNT]")[1].split("};")[0]
        self.assertNotIn("5g_evb_sim", array)
        self.assertIn("no V5 function and no identified channel", self.row("LED-PWR")[3])


if __name__ == "__main__":
    unittest.main()
