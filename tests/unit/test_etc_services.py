"""Host-only checks for rootfs/etc/services, the image's service-name database.

libc answers a port-by-name lookup from /etc/services, and BusyBox asks by
name (libbb's bb_lookup_port, built with FEATURE_ETC_SERVICES): wget looks up
http, https, ftp and ftps before it connects, telnet looks up telnet when no
port is given, rdate looks up time, and the fakeidentd helper looks up
identd. A name the file does not carry kills the applet with
"bad port '<name>'". Every image up to alpha.37.dev.20 shipped no file at all,
so wget could not fetch one URL: measured 2026-11-23 on dev.20, the same
static busybox dies without the file and fetches the GUI page from a chroot
that has it (evidence _local/evidence/2026-11-23-wget-services/).

The file is parsed here the way libc reads it - name, port/protocol, aliases -
from a copy of the tracked file in a venue of this test's own. The host's own
resolver and its /etc/services are never asked.
"""
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TRACKED = REPO / "rootfs/etc/services"

# The names BusyBox looks up by a name of its own, and what each must answer.
# Source: busybox 1.36.1 networking/wget.c (parse_url: ftp, ftps, https,
# http), networking/telnet.c (telnet), util-linux/rdate.c (time) and
# networking/isrv_identd.c (identd - BusyBox's own name; IANA lists ident and
# auth on that port). The tree is not in git, so the list is written here.
BUSYBOX_NAMES = {
    "http": (80, "tcp"),
    "https": (443, "tcp"),
    "ftp": (21, "tcp"),
    "ftps": (990, "tcp"),
    "telnet": (23, "tcp"),
    "time": (37, "tcp"),
    "identd": (113, "tcp"),
}


def read_entries(text):
    """(name, port, protocol, aliases, lineno) for every entry, or raise.

    The rules are the ones libc's readers depend on: a line is skipped only
    when its FIRST character is '#', so a trailing "# note" on an entry line
    would be read as aliases named "#" and "note"; the second field is
    <port>/<protocol>; everything after it is an alias.
    """
    entries = []
    for lineno, line in enumerate(text.split("\n"), 1):
        if not line:
            continue
        if line[0] == "#":
            continue
        fields = line.split()
        if len(fields) < 2:
            raise ValueError("line %d: no port/protocol field" % lineno)
        port, slash, protocol = fields[1].partition("/")
        if (not slash or not port.isdigit() or protocol not in ("tcp", "udp")
                or not 0 < int(port) < 65536):
            raise ValueError("line %d: %r is not <port>/<tcp|udp>" % (lineno, fields[1]))
        name = fields[0]
        if not name or name.startswith("#"):
            raise ValueError("line %d: %r is not a service name" % (lineno, name))
        entries.append((name, int(port), protocol, fields[2:], lineno))
    return entries


def lookup(entries, name, protocol):
    """libc's getservbyname: the first entry whose name or alias and
    protocol both match answers; nothing else does."""
    for primary, port, proto, aliases, _ in entries:
        if proto == protocol and name in (primary, *aliases):
            return port
    return None


class ServicesFileTest(unittest.TestCase):
    def setUp(self):
        # The venue: a copy of the tracked file, read back from the venue.
        self.raw = TRACKED.read_bytes()
        with tempfile.TemporaryDirectory() as tmp:
            venue = Path(tmp) / "services"
            venue.write_bytes(self.raw)
            self.text = venue.read_text(encoding="ascii")
        self.entries = read_entries(self.text)

    def test_the_file_is_ascii_with_a_final_newline(self):
        # read_text(encoding="ascii") in setUp is the encoding check.
        self.assertTrue(self.text.endswith("\n"), "the last entry needs its newline")
        self.assertNotIn("\r", self.text, "libc reads the file in text mode but a CR is not a separator everywhere")

    def test_every_line_is_short(self):
        # musl reads with getline and glibc with a bounded buffer; a line
        # this short is inside every reader's limit.
        longest = max(len(line) for line in self.text.split("\n"))
        self.assertLessEqual(longest, 100, "a services line longer than 100 characters")

    def test_an_entry_line_carries_no_inline_comment(self):
        # libc skips a line only when its first character is '#'. "#" after
        # an entry is an alias named "#" - harmless-looking and wrong.
        for _, _, _, aliases, lineno in self.entries:
            self.assertNotIn("#", aliases, "line %d" % lineno)

    def test_no_name_answers_two_ports_on_one_protocol(self):
        # getservbyname returns the first match; a second one is an
        # ambiguity nobody can see from the output.
        seen = {}
        for primary, port, proto, aliases, lineno in self.entries:
            for name in (primary, *aliases):
                key = (name, proto)
                self.assertNotIn(key, seen, "%s/%s on lines %d and %d"
                                 % (name, proto, seen.get(key, 0), lineno))
                seen[key] = lineno

    def test_the_names_busybox_looks_up_resolve_to_their_ports(self):
        for name, (port, protocol) in BUSYBOX_NAMES.items():
            self.assertEqual(lookup(self.entries, name, protocol), port,
                             "%s/%s" % (name, protocol))

    def test_a_tcp_and_udp_service_answers_on_both(self):
        # The same name on two protocols is two entries, not a duplicate.
        for name in ("echo", "discard", "daytime", "chargen", "time",
                     "domain", "bootps", "bootpc"):
            for protocol in ("tcp", "udp"):
                self.assertIsNotNone(lookup(self.entries, name, protocol),
                                     "%s/%s" % (name, protocol))

    def test_the_aliases_are_the_two_the_header_names(self):
        # One fact, one place: the header says identd and rdp, and no entry
        # adds a third.
        aliases = {a for _, _, _, al, _ in self.entries for a in al}
        self.assertEqual(aliases, {"identd", "rdp"})
        self.assertIn("the two aliases are identd", self.text)
        self.assertEqual(lookup(self.entries, "rdp", "tcp"), 3389)

    def test_the_file_names_its_source(self):
        self.assertIn("https://www.iana.org/assignments/", self.text)


class ServicesInstalledTest(unittest.TestCase):
    """The layered image takes a tracked file only when the build names it.

    rootfs_release.overlay_files is that name list - a new file under
    rootfs/ that nobody added there never reaches the image (rcS, found
    2026-11-11). The function is run into a venue and its calls are compared.
    """

    def test_the_layered_build_installs_the_file_world_readable(self):
        sys.path.insert(0, str(REPO / "tools" / "build"))
        import rootfs_release as rr

        calls = []
        real = rr.copy_file

        def spy(src, dst, mode=None):
            calls.append((Path(src), Path(dst), mode))
            return real(src, dst, mode)

        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "image"
            rr.copy_file = spy
            try:
                copied = rr.overlay_files(out, REPO)
            finally:
                rr.copy_file = real
            self.assertIn((TRACKED, out / "etc/services", 0o644), calls)
            # As paths: the list holds str(relative_to()), which is
            # backslashes on a Windows host and slashes on the Linux one that
            # builds the image.
            self.assertIn(Path("rootfs/etc/services"),
                          [Path(name) for name in copied])
            self.assertEqual((out / "etc/services").read_bytes(), TRACKED.read_bytes())


if __name__ == "__main__":
    unittest.main()
