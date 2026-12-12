# v5logd and v5state speak different line protocols on different sockets, and
# a log line sent to state.sock is dropped with "ERR command" - which is how
# v5led's panel verdicts, v5timed's clock steps and v5webd's own errors were
# silently lost until 2026-11-21 (every caller had `(void)` in front of it, so
# nothing surfaced). What is left here is the drift guard: no daemon may hand a
# state socket to lg_log_line, and the socket every logging daemon defaults to
# is the one v5logd actually listens on - a join between the five sources, not
# a substring of any one of them. It reads source and manifests; it builds no
# venue and touches no device.
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "src"
SERVICES = ROOT / "rootfs/etc/v5/services"

# v5super's log_msg takes the socket as a parameter named `sock`, so a name
# check cannot judge it - its call sites pass the log socket it owns
# (v5super.c: "const char *log_socket = \"/run/v5/log.sock\""), pinned by the
# same scan below in spirit: the pattern only fires on *.state_socket names.
CALL = re.compile(r"lg_log_line\(\s*([A-Za-z0-9_>\.\-]+)")

# The daemons that log through v5logd's socket. Each carries its own default
# and a --log-socket override; the default is what a boot without arguments
# uses, which is every boot.
LOGGING_DAEMONS = (
    ("v5led", "lg6151m-led/lg6151m-led.c"),
    ("v5timed", "v5timed/v5timed.c"),
    ("v5webd", "v5webd/v5webd.c"),
    ("v5keyd", "lg6151m-keyd/lg6151m-keyd.c"),
)


def manifest_entries(name):
    """One service manifest as the supervisor parses it: key = value pairs.

    Comments and blank lines are dropped, so a value is what v5super reads and
    execs - not a line of a file this test spells back.
    """
    entries = {}
    for line in (SERVICES / ("%s.svc" % name)).read_text(encoding="utf-8").splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        key, _, value = stripped.partition("=")
        entries[key.strip()] = value.strip()
    return entries


def absolute_literals_for(source, variable):
    """Every absolute path literal on a line that mentions `variable`.

    A daemon names its default beside the field it lands in, so this reads the
    value a boot would use without matching the assignment's spelling: `x = "/p"`
    and `snprintf(x, sizeof x, "%s", "/p")` both answer "/p".
    """
    found = set()
    for line in source.splitlines():
        if variable not in line:
            continue
        found.update(s for s in re.findall(r'"([^"]*)"', line) if s.startswith("/"))
    return found


class DaemonLogChannelTests(unittest.TestCase):
    def test_no_daemon_logs_into_the_state_socket(self):
        offenders = []
        for path in sorted(SRC.rglob("*.c")):
            for lineno, line in enumerate(
                    path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
                if "lg_log_line(" not in line:
                    continue
                m = CALL.search(line)
                if m and "state_socket" in m.group(1):
                    offenders.append("%s:%d" % (path.relative_to(ROOT), lineno))
        self.assertEqual(
            offenders, [],
            "log lines must go to the log socket, not the state socket: %s" % offenders)

    def test_every_logging_daemon_defaults_to_the_socket_v5logd_listens_on(self):
        """The default is an agreement between five binaries.

        v5logd binds a path and each daemon carries the same one as its
        default; a daemon that loses it comes back as a NULL-ref skip (the
        2026-11-21 defect), and a daemon that drifts to another path logs into
        a socket nobody reads. Comparing the two extracted values keeps the
        path in one place: the test never spells it.
        """
        listener = absolute_literals_for(
            (SRC / "v5logd" / "v5logd.c").read_text(encoding="utf-8"), "socket_path")
        self.assertEqual(len(listener), 1,
                         "v5logd must bind one socket path: %r" % listener)
        sink_text = (SRC / "common" / "lg_sink_v5.c").read_text(encoding="utf-8")
        for name, rel_src in LOGGING_DAEMONS:
            with self.subTest(daemon=name):
                text = (SRC / rel_src).read_text(encoding="utf-8")
                if "lg_sink_init(" in text:
                    default = absolute_literals_for(
                        sink_text.split("LG_PATH_LOG_SOCK:")[1].split("case ")[0], "return")
                    self.assertEqual(default, listener,
                                     "%s (via lg_sink_v5) must default to the socket v5logd binds" % name)
                else:
                    default = absolute_literals_for(text, "log_socket")
                    self.assertEqual(default, listener,
                                     "%s must default to the socket v5logd binds" % name)

    def test_the_sink_does_not_depend_on_the_state_bus(self):
        # A bus failure must not take the log sink with it (2026-11-22): the
        # sink's only bus use is publishing health.logd_* facts, which retry.
        entries = manifest_entries("v5logd")
        depends = entries.get("depends", "").replace(",", " ").split()
        self.assertNotIn("v5state", depends,  # v5t: invariant v5super resolves this manifest's start order, so a v5state dependency would make the log sink wait for the bus it must outlive
                         "v5logd.svc must start while v5state is down")

    def test_dnsmasq_logs_through_the_supervisor_pipe(self):
        # --log-facility=- is dnsmasq's own "log to stderr" value: v5super
        # forwards the child's stderr to v5logd as src=dnsmasq. A path here was
        # unbounded and held open by dnsmasq, which the logs class could never
        # reclaim.
        entries = manifest_entries("dnsmasq")
        args = entries.get("args", "").split()
        self.assertIn("--log-facility=-", args,  # v5t: text-ok dnsmasq's CLI value "-" is the interface v5super's pipe relies on
                      "dnsmasq must write to stderr, not an unbounded file")


if __name__ == "__main__":
    unittest.main()
