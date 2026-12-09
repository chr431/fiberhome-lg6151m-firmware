"""Secret-contract and fail-closed tests for the P4 WiFi skeleton scripts.

Every script here is run, not read. The renderer, the probe and wifi-ap.sh take
V5_WIFI_* overrides for exactly this purpose, so a test builds a mkdtemp data
root, runs the real script under the host's POSIX sh, and judges what it
renders, what it exits with, and what it leaves on disk. A rendered config is
read only through parse_conf() - hostapd's own key=value grammar - so a
renderer that is re-spelled but renders the same keys still passes.
"""

import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CFG = ROOT / "configs" / "wifi"
SRC = ROOT / "src" / "v5wifi"
BRINGUP = ROOT / "rootfs" / "usr" / "sbin" / "v5wifi-bringup.sh"

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _posix  # noqa: E402

_posix.bootstrap()
MISSING_TOOLS = _posix.missing(os.environ.get("PATH", ""))
SH = shutil.which("sh")

PASSPHRASE = "s3cr3t-probe-passphrase"
PSK_HEX = "d41ae41296c869b35226c57ef7dd4ce8b5646137250845cdc0d6861838b17989"

# hostapd's secret-bearing keys: a tracked template that carries one with a
# value is a credential in git, and leak_check's generic shapes do not cover
# these names, so this scan is the gate.
SECRET_KEYS = re.compile(r"^\s*(wpa_passphrase|wpa_psk|sae_password|wpa_psk_file)\s*=\s*\S", re.M)

# The bring-up block that reads the operator's wifi.env (v5wifi-bringup.sh),
# sliced out by BringupDocumentTests because the script cannot run on a host.
DOC_BLOCK_START = 'if [ -r "$WIFI_ENV" ]; then'
DOC_BLOCK_END = "# The source-built mt7996e is the only build"

# The five modules modules.dep orders, and the one that may come from the
# patched module root (src/v5wifi/wifi-probe.sh).
DEPENDENCIES = (
    "kernel/net/wireless/cfg80211.ko",
    "kernel/net/mac80211/mac80211.ko",
    "kernel/drivers/net/wireless/mediatek/mt76/mt76.ko",
    "kernel/drivers/net/wireless/mediatek/mt76/mt76-connac-lib.ko",
)
PATCHED_MODULE = "kernel/drivers/net/wireless/mediatek/mt76/mt7996/mt7996e.ko"


def run(args, env):
    return subprocess.run(
        args, env=env, capture_output=True, text=True, check=False, timeout=60
    )


def parse_conf(path):
    """A rendered hostapd config, in hostapd's own grammar.

    `key=value` lines; comments and blanks ignored; every value kept in file
    order under its key, so a key that appears twice is visible (hostapd
    resolves that by last-wins, which is the bug class) instead of hidden by a
    dict.
    """
    conf = {}
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        conf.setdefault(key.strip(), []).append(value)
    return conf


def stub(path, body):
    """Write an executable sh stub into the venue."""
    path.write_text("#!/bin/sh\n" + body, encoding="utf-8")
    path.chmod(0o755)
    return path


@unittest.skipIf(SH is None, "no POSIX sh available")
@unittest.skipIf(bool(MISSING_TOOLS), "host userland lacks: " + ", ".join(MISSING_TOOLS))
class _RenderVenue(unittest.TestCase):
    """A render venue: the tracked templates, a secret, and a mkdtemp data root.

    The renderer takes every path from the environment, so this is the device
    layout in miniature and the script under test runs unmodified.
    """

    TEMPLATES = ("hostapd-common.conf", "hostapd-2g.conf", "hostapd-5g.conf")

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.tpl = self.root / "stage" / "etc"
        self.tpl.mkdir(parents=True)
        for name in self.TEMPLATES:
            shutil.copy(CFG / name, self.tpl / name)
        (self.root / "secrets").mkdir()
        self.key_file = self.root / "secrets" / "wifi_psk"
        self.key_file.write_text(PSK_HEX + "\n", encoding="utf-8")
        os.chmod(self.key_file, 0o600)
        self.env = {
            "PATH": os.environ.get("PATH", ""),
            "V5_WIFI_ROOT": str(self.root),
            "V5_WIFI_IFACE": "wlan0",
        }

    def gen(self, band, *args, drop=(), **extra):
        env = dict(self.env)
        for key in drop:
            env.pop(key, None)
        env.update(extra)
        return run([SH, str(SRC / "wifi-runtime-conf.sh"), band, *args], env)

    def render(self, band, *args, drop=(), **extra):
        """Render `band`, insist it succeeded, and parse what it wrote."""
        proc = self.gen(band, *args, drop=drop, **extra)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        return self.conf(band), proc

    def conf(self, band):
        return parse_conf(self.root / "run" / ("hostapd-%s.conf" % band))

    def one(self, conf, key):
        """The single value hostapd would use, so a second line fails here."""
        values = conf.get(key, [])
        self.assertEqual(len(values), 1, "%s lines: %r" % (key, values))
        return values[0]

    def last(self, conf, key):
        """The value hostapd ends up using where the template also sets the key.

        hostapd parses the file in order and a later line wins, which is what
        makes the runtime block authoritative; a fresh render concatenates the
        template's line with the runtime's.
        """
        values = conf.get(key, [])
        self.assertTrue(values, "%s is missing" % key)
        return values[-1]


class WifiRuntimeConfTests(_RenderVenue):
    """The secret contract: what reaches the 0600 runtime config, and what does not."""

    def test_templates_have_no_secret(self):
        # The key scan is the gate. A literal check on this module's own
        # fixture values adds nothing to it: the scan covers every value of
        # every secret-bearing key, in any template.
        for path in sorted(CFG.glob("*.conf")):
            text = path.read_text(encoding="utf-8")
            self.assertIsNone(
                SECRET_KEYS.search(text),
                f"{path.name} carries a secret-bearing key with a value",
            )

    def test_templates_have_no_deprecated_dump_file(self):
        # hostapd -t reports dump_file as DEPRECATED and not used anymore.
        for path in sorted(CFG.glob("*.conf")):
            self.assertNotIn("dump_file", path.read_text(encoding="utf-8"))

    def test_wpa2_uses_pre_derived_psk(self):
        conf, proc = self.render("2g")
        self.assertEqual(self.one(conf, "wpa_psk"), PSK_HEX)
        self.assertNotIn("wpa_passphrase", conf)
        self.assertEqual(self.one(conf, "interface"), "wlan0")
        self.assertEqual(self.one(conf, "hw_mode"), "g")
        path = self.root / "run" / "hostapd-2g.conf"
        mode = stat.S_IMODE(path.stat().st_mode)
        self.assertEqual(mode, 0o600, f"runtime conf mode {oct(mode)}")
        self.assertNotIn(PSK_HEX, proc.stdout + proc.stderr)

    def test_wpa2_accepts_plaintext_passphrase(self):
        # The image ships the source-built hostapd 2.12, which accepts
        # wpa_passphrase. (The P4 vendor hostapd did not; that is what the
        # 64-hex PSK path is for, and it still wins when the secret is 64 hex.)
        self.key_file.write_text(PASSPHRASE + "\n", encoding="utf-8")
        conf, proc = self.render("2g")
        self.assertEqual(self.one(conf, "wpa_passphrase"), PASSPHRASE)
        self.assertNotIn("wpa_psk", conf)
        self.assertNotIn(PASSPHRASE, proc.stdout + proc.stderr)

    def test_wpa3_emits_sae_password(self):
        self.key_file.write_text(PASSPHRASE + "\n", encoding="utf-8")
        conf, proc = self.render("5g", V5_WIFI_SECURITY="wpa3")
        # wpa_key_mgmt and ieee80211w are also in the 5g template; hostapd takes
        # the runtime block's line because it comes last.
        self.assertEqual(self.last(conf, "wpa_key_mgmt"), "SAE")
        self.assertEqual(self.one(conf, "sae_password"), PASSPHRASE)
        self.assertEqual(self.one(conf, "sae_pwe"), "2")
        self.assertEqual(self.last(conf, "ieee80211w"), "2")
        self.assertNotIn("wpa_psk", conf)
        self.assertEqual(self.one(conf, "hw_mode"), "a")
        self.assertNotIn(PASSPHRASE, proc.stdout + proc.stderr)

    def test_missing_secret_fails_closed(self):
        self.key_file.unlink()
        proc = self.gen("2g")
        self.assertNotEqual(proc.returncode, 0)
        self.assertFalse((self.root / "run" / "hostapd-2g.conf").exists())

    def test_empty_secret_fails_closed(self):
        self.key_file.write_text("\n", encoding="utf-8")
        proc = self.gen("2g")
        self.assertNotEqual(proc.returncode, 0)
        self.assertFalse((self.root / "run" / "hostapd-2g.conf").exists())

    def test_short_secret_rejected(self):
        self.key_file.write_text("short\n", encoding="utf-8")
        proc = self.gen("2g", V5_WIFI_SECURITY="wpa3")
        self.assertNotEqual(proc.returncode, 0)

    def test_missing_interface_fails_closed(self):
        proc = self.gen("2g", drop=("V5_WIFI_IFACE",))
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("V5_WIFI_IFACE", proc.stderr)

    def test_unknown_band_rejected(self):
        proc = self.gen("6g")
        self.assertNotEqual(proc.returncode, 0)

    def test_secret_only_first_line_used(self):
        self.key_file.write_text(PSK_HEX + "\n# trailing comment line\n", encoding="utf-8")
        conf, _ = self.render("2g")
        # The value is exactly the first line: had the comment reached the key,
        # hostapd's PSK would not be PSK_HEX any more.
        self.assertEqual(self.one(conf, "wpa_psk"), PSK_HEX)

    def test_ssid_override_replaces_the_template_line(self):
        conf, _ = self.render("2g", V5_WIFI_SSID="Lab-5G")
        self.assertEqual(conf["ssid"], ["Lab-5G"], "one ssid line, the override")

    def test_ssid_override_keeps_the_template_when_unset(self):
        conf, _ = self.render("2g")
        self.assertEqual(self.one(conf, "ssid"), "V5-WiFi")

    def test_ssid_override_refuses_what_hostapd_would(self):
        for value, why in (("x" * 33, "33 bytes"), ("bad\x07ssid", "control")):
            with self.subTest(why=why):
                proc = self.gen("2g", V5_WIFI_SSID=value)
                self.assertNotEqual(proc.returncode, 0, f"{why} was accepted")
                self.assertIn("SSID", proc.stderr)

    def test_empty_ssid_variable_means_unset(self):
        # An empty value is "no override", the same rule the bridge and the
        # secret follow: the generator only overrides what it is told to.
        conf, _ = self.render("2g", V5_WIFI_SSID="")
        self.assertEqual(self.one(conf, "ssid"), "V5-WiFi")

    def test_update_rewrites_only_the_managed_keys(self):
        # Render once, then add the MLO tail S35lan appends: --update must keep
        # it (it is not this file's key) and replace the identity and the secret.
        self.render("2g")
        conf_path = self.root / "run" / "hostapd-2g.conf"
        with conf_path.open("a", encoding="utf-8") as fh:
            fh.write("ieee80211be=1\nmld_ap=1\nmld_link_id=0\n")
        new_key = self.root / "secrets" / "wifi_psk2"
        new_key.write_text(PASSPHRASE + "\n", encoding="utf-8")
        os.chmod(new_key, 0o600)
        conf, _ = self.render("2g", "--update", V5_WIFI_SSID="Lab-After",
                              V5_WIFI_SECRET=str(new_key))
        self.assertEqual(conf["ssid"], ["Lab-After"])
        self.assertEqual(conf["interface"], ["wlan0"])
        self.assertEqual(self.one(conf, "wpa_passphrase"), PASSPHRASE)
        self.assertNotIn("wpa_psk", conf)
        self.assertEqual(self.one(conf, "mld_ap"), "1", "the MLO tail must survive an update")
        self.assertEqual(self.one(conf, "ieee80211be"), "1",
                         "hostapd refuses mld_ap=1 without the EHT prerequisite")
        # No channel/width in the document: the template's band block must
        # survive an identity-only update.
        self.assertEqual(self.one(conf, "hw_mode"), "g", "an identity update must keep the band")
        self.assertEqual(conf["channel"], ["6"], "an identity update must keep the channel")
        self.assertEqual(self.one(conf, "ieee80211ax"), "1", "HE is the EHT prerequisite")
        self.assertEqual(conf["wpa"], ["2"], "one wpa= line, not two")


class WifiBandDocumentTests(_RenderVenue):
    """The radio's channel and width from the document (ADR-0032).

    The renderer is the one place a channel reaches hostapd; these cases pin
    the three shapes the page can ask for - 2.4 GHz at 40 MHz, 5 GHz at 80, and
    the shipped 160 - plus the --update path that must replace, not duplicate,
    the keys the template already carries.
    """

    def test_5g_80mhz_emits_a_center_channel(self):
        conf, _ = self.render("5g", V5_WIFI_5G_CHANNEL="149", V5_WIFI_5G_WIDTH="80")
        self.assertEqual(self.one(conf, "channel"), "149")
        self.assertEqual(self.one(conf, "vht_oper_chwidth"), "1")
        self.assertEqual(self.one(conf, "vht_oper_centr_freq_seg0_idx"), "155")
        self.assertEqual(self.one(conf, "he_oper_chwidth"), "1")
        self.assertEqual(self.one(conf, "eht_oper_centr_freq_seg0_idx"), "155")
        self.assertNotIn("ieee80211h", conf, "80 MHz below 149 needs no DFS")

    def test_5g_160mhz_needs_dfs_and_center_50(self):
        conf, _ = self.render("5g", V5_WIFI_5G_CHANNEL="36", V5_WIFI_5G_WIDTH="160")
        self.assertEqual(self.one(conf, "vht_oper_chwidth"), "2")
        self.assertEqual(self.one(conf, "vht_oper_centr_freq_seg0_idx"), "50")
        self.assertEqual(self.one(conf, "ieee80211h"), "1")
        self.assertEqual(conf["channel"], ["36"])

    def test_2g_40mhz_sets_ht40_plus(self):
        conf, _ = self.render("2g", V5_WIFI_2G_CHANNEL="6", V5_WIFI_2G_WIDTH="40")
        self.assertEqual(self.one(conf, "channel"), "6")
        self.assertEqual(self.one(conf, "ht_capab"), "[HT40+][SHORT-GI-20][SHORT-GI-40]")

    def test_2g_20mhz_has_no_ht40(self):
        conf, _ = self.render("2g", V5_WIFI_2G_CHANNEL="11", V5_WIFI_2G_WIDTH="20")
        self.assertEqual(self.one(conf, "channel"), "11")
        self.assertEqual(self.one(conf, "ht_capab"), "[SHORT-GI-20][SHORT-GI-40]")

    def test_absent_keys_render_the_shipped_defaults(self):
        conf, _ = self.render("5g")
        self.assertEqual(self.one(conf, "channel"), "36")
        self.assertEqual(self.one(conf, "vht_oper_chwidth"), "2")

    def test_update_replaces_the_channel_once(self):
        self.render("5g")
        conf, _ = self.render("5g", "--update", V5_WIFI_5G_CHANNEL="44", V5_WIFI_5G_WIDTH="80")
        self.assertEqual(conf["channel"], ["44"], "one channel line, the document's")
        self.assertEqual(conf["vht_oper_chwidth"], ["1"])
        self.assertEqual(self.one(conf, "vht_oper_centr_freq_seg0_idx"), "42",
                         "an 80 MHz update below 149 centres on 42, not the template's 50")


class _GuestVenue(_RenderVenue):
    """The guest BSS' venue: its own secret, its own bridge, its own template."""

    def setUp(self):
        super().setUp()
        shutil.copy(CFG / "hostapd-guest.conf", self.tpl / "hostapd-guest.conf")
        self.key_file = self.root / "secrets" / "wifi_guest_psk"
        self.key_file.write_text(PASSPHRASE + "\n", encoding="utf-8")
        os.chmod(self.key_file, 0o600)
        self.env.update({
            "V5_WIFI_IFACE": "ap-guest",
            "V5_WIFI_BRIDGE": "br-guest",
            "V5_WIFI_SECRET": str(self.key_file),
        })

    def gen(self, band="guest", *args, **extra):
        return super().gen(band, *args, **extra)

    def render(self, band="guest", *args, **extra):
        return super().render(band, *args, **extra)


class WifiGuestBandTests(_GuestVenue):
    """The guest BSS (ADR-0022) renders onto its own bridge, once."""

    def test_guest_band_renders_one_bridge_line(self):
        conf, proc = self.render()
        self.assertEqual(conf["bridge"], ["br-guest"], "one bridge line, and it is the guest's")
        self.assertEqual(self.one(conf, "interface"), "ap-guest")
        self.assertEqual(self.one(conf, "ssid"), "V5-WiFi-Guest")
        # Guests may talk to each other (2026-11-26): the isolation is between
        # the guest network and the main network, and the bridge line above is
        # where it lives. A comment may name ap_isolate; no setting may.
        self.assertNotIn("ap_isolate", conf)
        self.assertEqual(self.one(conf, "wpa_passphrase"), PASSPHRASE)
        self.assertNotIn(PASSPHRASE, proc.stdout + proc.stderr)

    def test_guest_band_is_a_single_2g_segment(self):
        # It is deliberately not MLO: a guest link on the LAN's MLD would share
        # its association state and its roaming, and the isolation this exists
        # for is a bridge question, not a radio one (ADR-0022).
        conf, _ = self.render()
        self.assertEqual(self.one(conf, "hw_mode"), "g")
        self.assertNotIn("ieee80211be", conf)
        self.assertFalse([key for key in conf if key.startswith("mld_")],
                         "a guest BSS is not a link of the LAN's MLD")

    def test_guest_band_without_a_bridge_fails_closed(self):
        proc = self.gen("guest", drop=("V5_WIFI_BRIDGE",))
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("V5_WIFI_BRIDGE", proc.stderr)
        self.assertFalse((self.root / "run" / "hostapd-guest.conf").exists())

    def test_lan_band_keeps_the_common_bridge(self):
        # The override belongs to the guest: a LAN band must still be on br-lan,
        # from the common file, with no second line.
        conf, _ = self.render("2g", drop=("V5_WIFI_BRIDGE",), V5_WIFI_IFACE="wlan0")
        self.assertEqual(conf["bridge"], ["br-lan"])
        self.assertEqual(self.one(conf, "ssid"), "V5-WiFi")


class WifiApScriptTests(unittest.TestCase):
    """wifi-ap.sh, run: the pidfile decides liveness, the wrapper launches hostapd.

    AGENTS.md section 7: a command line that *mentions* a role is not an
    instance of it, so a decoy process whose argv names the band must not read
    as a running AP - and the pidfile, which the wrapper owns, must.
    """

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.run_dir = self.root / "run"
        self.bin = self.root / "bin"
        self.stage = self.root / "stage"
        for path in (self.run_dir, self.bin, self.stage / "lib"):
            path.mkdir(parents=True)
        self.argv = self.root / "hostapd.argv"
        self.loglines = self.root / "v5ctl.log"
        self.env = {
            "PATH": os.environ.get("PATH", ""),
            "V5_WIFI_ROOT": str(self.root),
            "V5_WIFI_STAGE": str(self.stage),
            "V5_WIFI_HOSTAPD": str(stub(self.bin / "hostapd", (
                'printf "%s\\n" "$@" > "$V5_TEST_HOSTAPD_ARGV"\n'
                'echo "AP-ENABLED"\n'
                "exec sleep 60\n"))),
            "V5_WIFI_CONFGEN": str(stub(self.bin / "confgen", "exit 0\n")),
            # The shipped wrapper, not a copy of its logic. wifi-ap.sh insists on
            # an executable wrapper and git records src/v5wifi/*.sh as 0644 (the
            # image install sets the device mode), so the venue's entry point
            # execs it under sh - one exec, so the pidfile is still the wrapper's.
            "V5_WIFI_LOGWRAP": str(stub(self.bin / "logwrap",
                                        'exec sh "%s" "$@"\n' % (SRC / "v5hostapd.sh"))),
            "V5_WIFI_IFACE": "wlan0",
            "V5_WIFI_SECURITY": "wpa2",
            "V5CTL": str(stub(self.bin / "v5ctl",
                              'printf "%s\\n" "$*" >> "$V5_TEST_V5CTL_LOG"\n')),
            "V5_HOSTAPD_RUNDIR": str(self.run_dir),
            "V5_TEST_HOSTAPD_ARGV": str(self.argv),
            "V5_TEST_V5CTL_LOG": str(self.loglines),
        }

    def ap(self, *args):
        """Run wifi-ap.sh with its output in a file, not a captured pipe.

        `up` leaves the wrapper and its hostapd child behind holding the
        script's stdout; a pipe would never reach EOF and the run would block
        until the daemon it just started was gone.
        """
        out = self.root / ("ap-%s.log" % args[0])
        with out.open("w", encoding="utf-8") as fh:
            proc = subprocess.run([SH, str(SRC / "wifi-ap.sh"), *args],
                                  env=dict(self.env), stdout=fh,
                                  stderr=subprocess.STDOUT, check=False, timeout=60)
        return subprocess.CompletedProcess(proc.args, proc.returncode,
                                           out.read_text(encoding="utf-8"), "")

    def test_up_launches_hostapd_through_the_log_wrapper(self):
        pid_file = self.run_dir / "hostapd-2g.pid"
        self.addCleanup(self._release, pid_file)
        proc = self.ap("up", "2g")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertTrue(pid_file.is_file(), proc.stdout + proc.stderr)
        # hostapd is the wrapper's child and stays in the foreground: its argv
        # is the config and nothing else, so no -B (-B closes the stdio the log
        # plane reads) and no -P (the wrapper owns the pidfile).
        self.assertEqual(self.argv.read_text(encoding="utf-8").split(),
                         [str(self.run_dir / "hostapd-2g.conf")])
        # The daemon's own line reached the log plane under the band's src name.
        lines = self.loglines.read_text(encoding="utf-8").splitlines()
        self.assertTrue([line for line in lines
                         if "AP-ENABLED" in line and "--src hostapd-2g" in line], lines)
        down = self.ap("down", "2g")
        self.assertEqual(down.returncode, 0, down.stdout + down.stderr)
        self.assertFalse(pid_file.exists(), "down leaves no pidfile behind")

    def test_status_reads_the_pidfile_not_a_command_line_mention(self):
        # A sleeper whose argv names the band, so a `pgrep -f` implementation
        # would call it a running AP. It is one process (no child to orphan),
        # its stdio is not ours, and cleanup ends it; the 60 is its lifetime,
        # not a wait in this test.
        decoy = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(60)", "hostapd-2g"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(decoy.wait)
        self.addCleanup(decoy.kill)
        idle = self.ap("status", "2g")
        self.assertEqual(idle.returncode, 0)
        self.assertIn("not running", idle.stdout)
        (self.run_dir / "hostapd-2g.pid").write_text("%d\n" % decoy.pid, encoding="utf-8")
        live = self.ap("status", "2g")
        self.assertIn("pid %d" % decoy.pid, live.stdout)

    def _release(self, pid_file):
        """Take the wrapper down if a failed run left it behind."""
        try:
            pid = int(pid_file.read_text(encoding="utf-8").strip())
        except (OSError, ValueError):
            return
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass


class BringupDocumentTests(_RenderVenue):
    """The bring-up's document block, run, with the renderer as its child.

    v5wifi-bringup.sh cannot run whole on a host: it writes /data and /sys and
    calls /usr/sbin by absolute path. So the block that reads the operator's
    wifi.env is sliced out and run in the venue, followed by the real renderer
    as a child process - what the block exports is all that child can see.
    That is the property that failed on 2026-11-20: a variable `.` sets but
    does not export is invisible to the renderer, both bands fell back to ACS,
    and an AP that scans forever never beacons
    (docs/investigations/wifi-radio-dead-2026-11-20.md).
    """

    def setUp(self):
        super().setUp()
        self.doc = self.root / "etc" / "wifi.env"
        self.doc.parent.mkdir()
        self.doc.write_text(
            "WIFI_SSID=Doc-SSID\n"
            "WIFI_2G_CHANNEL=11\n"
            "WIFI_2G_WIDTH=40\n"
            "WIFI_5G_CHANNEL=44\n"
            "WIFI_5G_WIDTH=80\n",
            encoding="utf-8",
        )
        self.driver = stub(self.root / "document-block.sh", "".join([
            "LOG=$1\n",
            "WIFI_ENV=$2\n",
            "log() { printf '%s\\n' \"$*\" >>\"$LOG\"; }\n",
            self.document_block(),
            "\n",
            'sh "$3" 2g || exit 1\n',
            'exec sh "$3" 5g\n',
        ]))

    def document_block(self):
        script = BRINGUP.read_text(encoding="utf-8")
        head, opening, rest = script.partition(DOC_BLOCK_START)
        block = (opening + rest).partition(DOC_BLOCK_END)[0]
        if not head or not opening or not block.strip().endswith("fi"):
            raise AssertionError("%s no longer has the wifi.env block" % BRINGUP)
        return block

    def test_the_document_block_exports_the_channel_to_the_renderer(self):
        # The renderer runs under `sh` because git records src/v5wifi/*.sh as
        # 0644 - the image install sets the device mode - and the property here
        # is what crosses a process boundary, not where the exec bit lives.
        proc = run([SH, str(self.driver), str(self.root / "bringup.log"), str(self.doc),
                    str(SRC / "wifi-runtime-conf.sh")], dict(self.env))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        two = self.conf("2g")
        self.assertEqual(self.one(two, "ssid"), "Doc-SSID")
        # 11, not the template's 6: the channel has to come from the document.
        self.assertEqual(self.one(two, "channel"), "11")
        self.assertEqual(self.one(two, "ht_capab"), "[HT40+][SHORT-GI-20][SHORT-GI-40]")
        five = self.conf("5g")
        self.assertEqual(self.one(five, "channel"), "44")
        self.assertEqual(self.one(five, "vht_oper_chwidth"), "1")
        self.assertEqual(self.one(five, "vht_oper_centr_freq_seg0_idx"), "42")


@unittest.skipIf(SH is None, "no POSIX sh available")
@unittest.skipIf(bool(MISSING_TOOLS), "host userland lacks: " + ", ".join(MISSING_TOOLS))
class WifiProbeRootTests(unittest.TestCase):
    """Host-side fail-closed tests for firmware/module root overrides."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.fw = self.root / "custom-firmware"
        self.sysroot = self.root / "fake-sys"
        self.modroot = self.root / "fake-modules"
        self.system_modroot = self.root / "system-modules"
        self.run = self.root / "run"
        self.bin = self.root / "bin"
        for path in (
            self.fw / "mediatek" / "mt7996",
            self.sysroot / "module" / "firmware_class" / "parameters",
            self.sysroot / "class" / "ieee80211",
            self.sysroot / "class" / "net",
            self.sysroot / "bus" / "pci" / "devices",
            self.modroot,
            self.run,
            self.bin,
        ):
            path.mkdir(parents=True, exist_ok=True)
        (self.fw / "regulatory.db").write_bytes(b"regdb")
        (self.fw / "regulatory.db.p7s").write_bytes(b"signature")
        (self.sysroot / "module" / "firmware_class" / "parameters" / "path").write_text(
            "", encoding="utf-8"
        )
        (self.root / "proc_modules").write_text("", encoding="utf-8")
        self.dmesg = self.root / "dmesg.txt"
        self.dmesg.write_text("boot line\n", encoding="utf-8")
        # Two stubs, each making a claim observable: an insmod that records the
        # order it is handed modules, and a tee that fails - the probe writes
        # its log with shell redirection, so a `| tee` would lose every line
        # the tests below read, on a device userland that has no tee.
        self.insmod = stub(self.bin / "insmod",
                           'printf "%s\\n" "${1##*/}" >> "$V5_TEST_INSMOD_LOG"\n')
        stub(self.bin / "tee", 'echo "tee was used" >&2\nexit 1\n')
        self.env = {
            "PATH": os.pathsep.join([str(self.bin), os.environ.get("PATH", "")]),
            "V5_WIFI_ROOT": str(self.root),
            "V5_WIFI_RUN_DIR": str(self.run),
            "V5_WIFI_FIRMWARE_ROOT": str(self.fw),
            "V5_WIFI_MOD_ROOT": str(self.modroot),
            "V5_WIFI_SYSTEM_MOD_ROOT": str(self.system_modroot),
            "V5_WIFI_INSMOD_CMD": "true",
            "V5_WIFI_SYS_DIR": str(self.sysroot),
            "V5_WIFI_PROC_MODULES": str(self.root / "proc_modules"),
            "V5_WIFI_DMESG_FILE": str(self.dmesg),
            "V5_WIFI_KREL": "test-kernel",
        }

    def probe(self, load=False, drop=(), **extra):
        env = dict(self.env)
        for key in drop:
            env.pop(key, None)
        env.update(extra)
        args = [SH, str(SRC / "wifi-probe.sh")]
        if not load:
            args.append("--no-load")
        return run(args, env)

    def stage_stack(self):
        """The five modules modules.dep orders: four stock, the patched mt7996e."""
        for rel in DEPENDENCIES:
            path = self.system_modroot / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"dependency")
        patched = self.modroot / PATCHED_MODULE
        patched.parent.mkdir(parents=True, exist_ok=True)
        patched.write_bytes(b"patched")

    def test_roots_are_honored_before_cfg80211(self):
        proc = self.probe()
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        log_text = (self.run / "wifi-probe.log").read_text(encoding="utf-8")
        self.assertIn(f"firmware root={self.fw}", log_text)
        self.assertIn(f"module root={self.modroot}", log_text)
        self.assertIn("regdb checked: ok", log_text)
        path = self.sysroot / "module" / "firmware_class" / "parameters" / "path"
        self.assertEqual(path.read_text(encoding="utf-8"), str(self.fw))
        self.assertIn("firmware_class/parameters/path", log_text)

    def test_missing_regdb_signature_fails_closed(self):
        (self.fw / "regulatory.db.p7s").unlink()
        proc = self.probe()
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("signed regulatory database missing", proc.stdout)
        path = self.sysroot / "module" / "firmware_class" / "parameters" / "path"
        self.assertEqual(path.read_text(encoding="utf-8"), "")

    def test_missing_firmware_class_path_fails_closed(self):
        (self.sysroot / "module" / "firmware_class" / "parameters" / "path").unlink()
        proc = self.probe()
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("refusing to load cfg80211", proc.stdout)

    def test_eeprom_default_bin_message_stops_probe(self):
        self.dmesg.write_text(
            "boot line\nmt7996e: eeprom load fail, use default bin\n",
            encoding="utf-8",
        )
        proc = self.probe()
        self.assertEqual(proc.returncode, 3, proc.stdout + proc.stderr)
        self.assertIn("eeprom_override=yes", proc.stdout)

    def test_probe_loads_the_stack_in_modules_dep_order(self):
        self.stage_stack()
        record = self.root / "insmod.log"
        proc = self.probe(load=True, V5_WIFI_INSMOD_CMD=str(self.insmod),
                          V5_TEST_INSMOD_LOG=str(record))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(record.read_text(encoding="utf-8").split(),
                         ["cfg80211.ko", "mac80211.ko", "mt76.ko",
                          "mt76-connac-lib.ko", "mt7996e.ko"])

    def test_module_root_defaults_to_the_running_kernel(self):
        proc = self.probe(load=True, drop=("V5_WIFI_MOD_ROOT", "V5_WIFI_SYSTEM_MOD_ROOT"))
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        log_text = (self.run / "wifi-probe.log").read_text(encoding="utf-8")
        self.assertIn("not found in /lib/modules/test-kernel", log_text)

    def test_unset_firmware_root_is_the_data_partition(self):
        proc = self.probe(drop=("V5_WIFI_ROOT", "V5_WIFI_FIRMWARE_ROOT"))
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertIn("/data/v5/firmware", proc.stdout)

    def test_unset_firmware_root_follows_the_data_root(self):
        fw = self.root / "firmware"
        (fw / "mediatek" / "mt7996").mkdir(parents=True)
        for name in ("regulatory.db", "regulatory.db.p7s"):
            (fw / name).write_bytes(b"x")
        proc = self.probe(drop=("V5_WIFI_FIRMWARE_ROOT",))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        path = self.sysroot / "module" / "firmware_class" / "parameters" / "path"
        self.assertEqual(path.read_text(encoding="utf-8"), str(fw))

    def test_patched_module_uses_mod_root_without_system_fallback(self):
        self.stage_stack()
        proc = self.probe(load=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        log_text = (self.run / "wifi-probe.log").read_text(encoding="utf-8")
        self.assertIn(f"loaded mt7996e from {self.modroot}/{PATCHED_MODULE}", log_text)
        self.assertIn(f"dependency cfg80211 from {self.system_modroot}", log_text)
        self.assertNotIn(f"loaded mt7996e from {self.system_modroot}", log_text)


if __name__ == "__main__":
    unittest.main()
