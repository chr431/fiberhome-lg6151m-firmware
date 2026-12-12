"""Host tests for tools/devkit/push.py - the key-only SSH transport.

row 63 of the checklist says the transport has one way in, the key. These tests
hold push.py to that, and they hold it without a device and without a socket:

* push.py imports paramiko at module scope, and the suite runs both where
  paramiko is installed (this workstation has 5.0.0) and where it is not (a
  bare python3), so a fake paramiko module is installed before the tool is
  imported and every attempt the tool would have made is read back from it;
* the fake records the kwargs of every connect, which is where a password
  fallback would show up, and the key loader raises if it is ever handed a
  second argument;
* the password environment variables the old build read are set by setUp(), so
  "it still works with them set" is the tested condition rather than an
  assumption.

Nothing here is a credential: the key file is a few bytes under mkdtemp that
the fake loader never parses.
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import os
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
DEVKIT = ROOT / "tools" / "devkit"
# Discovery runs from the repository root and a direct run does not, so the
# package import below works both ways.
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))


def make_fake_paramiko() -> types.ModuleType:
    """A paramiko that answers like paramiko and connects to nothing."""
    mod = types.ModuleType("paramiko")

    class SSHException(Exception):
        pass

    class PasswordRequiredException(SSHException):
        pass

    class AuthenticationException(SSHException):
        pass

    class MissingHostKeyPolicy:
        def missing_host_key(self, client, hostname, key):
            raise NotImplementedError

    class AutoAddPolicy(MissingHostKeyPolicy):
        def missing_host_key(self, client, hostname, key):
            client.get_host_keys().add(hostname, key.get_name(), key)

    class Ed25519Key:
        loaded: list = []
        needs_passphrase = False

        def __init__(self, path):
            self.path = path

        def get_name(self) -> str:
            return "ssh-ed25519"

        @classmethod
        def from_private_key_file(cls, path, *args, **kwargs):
            if args or kwargs:
                raise AssertionError("the key loader was handed a secret: %r %r" % (args, kwargs))
            if cls.needs_passphrase:
                raise PasswordRequiredException("this key needs a passphrase")
            cls.loaded.append(str(path))
            return cls(str(path))

    class SSHClient:
        connects: list = []
        instances: list = []
        fail = None

        def __init__(self):
            self.closed = False
            self.policy = None
            self.host_keys = {}
            SSHClient.instances.append(self)

        def set_missing_host_key_policy(self, policy):
            self.policy = policy

        def get_host_keys(self):
            return self

        def add(self, hostname, keytype, key):
            self.host_keys[(hostname, keytype)] = key

        def close(self):
            self.closed = True

        def connect(self, **kwargs):
            SSHClient.connects.append(kwargs)
            if SSHClient.fail is not None:
                raise SSHClient.fail
            return None

        @classmethod
        def reset(cls):
            cls.connects = []
            cls.instances = []
            cls.fail = None

    for name, value in {
        "SSHException": SSHException,
        "PasswordRequiredException": PasswordRequiredException,
        "AuthenticationException": AuthenticationException,
        "MissingHostKeyPolicy": MissingHostKeyPolicy,
        "AutoAddPolicy": AutoAddPolicy,
        "Ed25519Key": Ed25519Key,
        "PKey": Ed25519Key,
        "SSHClient": SSHClient,
    }.items():
        setattr(mod, name, value)
    return mod


FAKE = make_fake_paramiko()
_REAL_PARAMIKO = sys.modules.get("paramiko")
sys.modules["paramiko"] = FAKE
sys.path.insert(0, str(DEVKIT))
try:
    import push  # noqa: E402
finally:
    sys.path.remove(str(DEVKIT))
    if _REAL_PARAMIKO is None:
        del sys.modules["paramiko"]
    else:
        sys.modules["paramiko"] = _REAL_PARAMIKO

FORBIDDEN_ARGS = ("password", "passphrase", "key_filename")


class FakeHostKey:
    def __init__(self, blob: bytes):
        self.blob = blob

    def asbytes(self) -> bytes:
        return self.blob

    def get_name(self) -> str:
        return "ssh-ed25519"


class _StubShell:
    """The one thing already_staged() asks of a session: one command, one line."""

    def __init__(self, text: str) -> None:
        self.text = text
        self.commands: list[str] = []

    def exec_command(self, command: str, timeout: int = 30):
        self.commands.append(command)
        return None, io.BytesIO(self.text.encode()), io.BytesIO(b"")


class StagedSkipTests(unittest.TestCase):
    """--skip-if-match: a file the box already holds costs a hash, not a transfer."""

    def test_a_matching_remote_hash_skips_the_transfer(self) -> None:
        shell = _StubShell("deadbeef  /data/v5/update/x.bin\n")
        self.assertTrue(push.already_staged(shell, "/data/v5/update/x.bin", "deadbeef"))
        self.assertIn("v5sha256 /data/v5/update/x.bin", shell.commands[0])
        self.assertIn("|| sha256sum /data/v5/update/x.bin", shell.commands[0])

    def test_an_empty_answer_is_not_a_match(self) -> None:
        self.assertFalse(push.already_staged(_StubShell(""), "/data/v5/update/x.bin", "deadbeef"))

    def test_a_different_hash_is_not_a_match(self) -> None:
        shell = _StubShell("cafe  /data/v5/update/x.bin\n")
        self.assertFalse(push.already_staged(shell, "/data/v5/update/x.bin", "deadbeef"))


class PushKeyOnlyTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.key = self.base / "agent-ed25519"
        self.key.write_text("a placeholder: the fake key loader never parses it\n",
                            encoding="utf-8")
        self.client_cls = push.paramiko.SSHClient
        self.pkey_cls = push.paramiko.Ed25519Key
        self.client_cls.reset()
        self.pkey_cls.loaded.clear()
        self.pkey_cls.needs_passphrase = False
        # The credential environment the password build read. Set, not relied on:
        # every test below runs with it present and none of them may use it.
        self.env = {}
        for name in ("LG_HOST", "LG_TOOR_USER", "LG_HOST_KEY_FP", "LG_TOOR_PASS", "LG_SECRETS_DIR"):
            self.env[name] = os.environ.get(name)
        self.addCleanup(self.restore_env)
        # The credential the old build read is present in every test below; the
        # rest of the environment is cleared so a developer's shell cannot move
        # an assertion.
        os.environ["LG_TOOR_PASS"] = "should-never-be-read"
        for name in ("LG_HOST", "LG_TOOR_USER", "LG_HOST_KEY_FP", "LG_SECRETS_DIR"):
            os.environ.pop(name, None)

    def restore_env(self):
        for name, value in self.env.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value

    def plant_secrets(self) -> Path:
        """A device_local.py that records being imported; nothing may import it."""
        marker = self.base / "device_local.marker"
        secrets = self.base / "secrets"
        secrets.mkdir(exist_ok=True)
        (secrets / "device_local.py").write_text(
            "open(%r, 'w').write('imported')\n"
            "HOST = '192.0.2.9'\n"
            "TOOR_USER = 'toor'\n"
            "TOOR_PASS = 'dev'\n"
            "HOST_KEY_FP = ''\n" % str(marker), encoding="utf-8")
        os.environ["LG_SECRETS_DIR"] = str(secrets)
        return marker

    # --- one way in: the key ------------------------------------------------

    def test_the_default_key_is_the_agent_key(self) -> None:
        # The same path soak_poll.py ships, and the one docs/access.md section 3
        # owns. Resolved against the repository, not the caller's directory.
        from tools.devkit import soak_poll
        self.assertEqual(push.DEFAULT_KEY, str(push.sshopts.KEY))
        self.assertEqual(push.DEFAULT_KEY, soak_poll.DEFAULT_KEY)
        self.assertEqual(push.default_key(), push.sshopts.KEY)

    def test_no_key_refuses_and_names_the_path(self) -> None:
        marker = self.plant_secrets()
        missing = self.base / "no-such-key"
        with self.assertRaises(SystemExit) as caught:
            push.load_config(str(missing))
        message = str(caught.exception)
        self.assertIn("no key", message)
        self.assertIn(str(missing), message)
        self.assertIn("--key", message)
        self.assertFalse(marker.exists(), "the secrets module was imported at run time")
        self.assertNotIn("v5_device_local", sys.modules)
        self.assertEqual(self.client_cls.connects, [], "no connect without a key")

    def test_host_argument_overrides_default_host(self) -> None:
        cfg = push.load_config(str(self.key), host="169.254.9.1")
        self.assertEqual(cfg["host"], "169.254.9.1")

    def test_the_cli_refuses_without_a_key_and_exits_nonzero(self) -> None:
        marker = self.plant_secrets()
        local = self.base / "blob.bin"
        local.write_bytes(b"payload")
        argv = sys.argv
        sys.argv = ["push.py", "--local", str(local), "--remote", "/data/x",
                    "--key", str(self.base / "absent"), "--yes"]
        try:
            with self.assertRaises(SystemExit) as caught:
                push.main()
        finally:
            sys.argv = argv
        self.assertIsInstance(caught.exception.code, str,
                              "a refusal, not argparse's exit code 2")
        self.assertIn("no key", caught.exception.code)
        self.assertFalse(marker.exists())
        self.assertEqual(self.client_cls.connects, [])

    def test_the_cli_offers_no_password_flag(self) -> None:
        argv = sys.argv
        sys.argv = ["push.py", "--help"]
        buf = io.StringIO()
        try:
            with contextlib.redirect_stdout(buf):
                with self.assertRaises(SystemExit):
                    push.main()
        finally:
            sys.argv = argv
        help_text = buf.getvalue()
        self.assertIn("--key", help_text)
        for flag in ("--password", "--passphrase", "--pass", "--secret"):
            self.assertNotIn(flag, help_text, "%s would be a second way in" % flag)

    def test_a_key_is_the_whole_configuration(self) -> None:
        marker = self.plant_secrets()
        cfg = push.load_config(str(self.key))
        self.assertEqual(cfg["key"], self.key)
        self.assertEqual(sorted(cfg), ["host", "key", "pin", "user"],
                         "a credential field would be a second way in")
        self.assertFalse(marker.exists(), "the secrets module was imported at run time")

    def test_a_passphrase_protected_key_is_refused_not_prompted(self) -> None:
        self.pkey_cls.needs_passphrase = True
        with self.assertRaises(SystemExit) as caught:
            push.load_key(self.key)
        message = str(caught.exception)
        self.assertIn("passphrase-protected", message)
        self.assertIn("no password path", message)

    # --- what a connect actually sends --------------------------------------

    def test_the_connect_is_key_only(self) -> None:
        cfg = push.load_config(str(self.key))
        client = push.connect(cfg, retries=1)
        self.assertIs(client, self.client_cls.instances[0])
        self.assertEqual(self.pkey_cls.loaded, [str(self.key)])
        self.assertEqual(len(self.client_cls.connects), 1)
        call = self.client_cls.connects[0]
        self.assertEqual(call["hostname"], push.DEFAULT_HOST)
        self.assertEqual(call["port"], 22)
        self.assertEqual(call["username"], push.DEFAULT_USER)
        self.assertIsInstance(call["pkey"], self.pkey_cls)
        self.assertIs(call["allow_agent"], False)
        self.assertIs(call["look_for_keys"], False)
        for forbidden in FORBIDDEN_ARGS:
            self.assertNotIn(forbidden, call, "%s is a second way in" % forbidden)

    def test_a_refused_key_is_not_followed_by_a_password_attempt(self) -> None:
        cfg = push.load_config(str(self.key))
        self.client_cls.fail = push.paramiko.AuthenticationException("Authentication failed.")
        with self.assertRaises(SystemExit) as caught:
            push.connect(cfg, retries=2)
        self.assertIn("cannot connect", str(caught.exception))
        self.assertEqual(len(self.client_cls.connects), 2,
                         "one attempt per retry, and nothing after the last one")
        for call in self.client_cls.connects:
            self.assertIn("pkey", call)
            for forbidden in FORBIDDEN_ARGS:
                self.assertNotIn(forbidden, call)
        self.assertTrue(all(c.closed for c in self.client_cls.instances))

    def test_host_override_still_lands_in_the_connect(self) -> None:
        os.environ["LG_HOST"] = "192.0.2.10"
        os.environ["LG_TOOR_USER"] = "toor"
        cfg = push.load_config(str(self.key))
        self.assertEqual(cfg["host"], "192.0.2.10")
        self.assertEqual(cfg["user"], "toor")
        push.connect(cfg, retries=1)
        self.assertEqual(self.client_cls.connects[0]["hostname"], "192.0.2.10")

    def test_an_explicit_user_wins_over_the_environment(self) -> None:
        # The drill knows every other SSH call it makes is root; the V6 box
        # authorises root only, and push.py's `toor` default failed there with
        # `Authentication failed` (measured 2026-12-12). --user is the caller's
        # way to say so without an environment variable.
        os.environ["LG_TOOR_USER"] = "toor"
        cfg = push.load_config(str(self.key), user="root")
        self.assertEqual(cfg["user"], "root")

    # --- the pin half of row 63 --------------------------------------------

    def test_a_host_key_mismatch_is_not_retried(self) -> None:
        cfg = push.load_config(str(self.key))
        cfg["pin"] = "0" * 32
        self.client_cls.fail = push.paramiko.SSHException(
            "host key fingerprint mismatch: got abc expect " + "0" * 32)
        with self.assertRaises(push.paramiko.SSHException):
            push.connect(cfg, retries=3)
        self.assertEqual(len(self.client_cls.connects), 1,
                         "a mismatched pin is a refusal, not a retry")

    def test_the_pin_policy_remembers_a_match_and_refuses_a_mismatch(self) -> None:
        host_key = FakeHostKey(b"the-device-host-key")
        pin = hashlib.md5(host_key.asbytes()).hexdigest()
        client = self.client_cls()
        push.PinPolicy(pin).missing_host_key(client, "192.168.9.1", host_key)
        self.assertIn(("192.168.9.1", "ssh-ed25519"), client.host_keys)
        with self.assertRaises(push.paramiko.SSHException) as caught:
            push.PinPolicy("0" * 32).missing_host_key(self.client_cls(), "192.168.9.1", host_key)
        self.assertIn("fingerprint mismatch", str(caught.exception))


class NoParamikoTests(unittest.TestCase):
    """A host without paramiko gets one sentence, not an ImportError.

    Measured 2026-11-25: the drill could not stage a g18 image and the only
    word was `ModuleNotFoundError: No module named 'paramiko'` from a
    subprocess. paramiko is genuinely required - `connect()` carries every
    control call, and only the bulk bytes can take the system ssh - so the
    contract is "refuse in a sentence", not "work without it".
    """

    def setUp(self) -> None:
        self.cfg = {"host": "h", "user": "u", "pin": "", "key": Path("/k")}

    def without_paramiko(self):
        saved = push.paramiko
        push.paramiko = None
        self.addCleanup(lambda: setattr(push, "paramiko", saved))

    def test_the_refusal_names_paramiko_and_the_control_calls(self) -> None:
        self.without_paramiko()
        with self.assertRaises(SystemExit) as caught:
            push._paramiko()
        text = str(caught.exception)
        self.assertIn("paramiko", text)
        self.assertIn("control", text)

    def test_choosing_a_transport_refuses_before_the_write(self) -> None:
        self.without_paramiko()
        with mock.patch("shutil.which", return_value="/usr/bin/ssh"):
            with self.assertRaises(SystemExit):
                push.choose_transport("auto", self.cfg)

    def test_a_host_that_has_it_still_gets_the_faster_bulk_path(self) -> None:
        with mock.patch("shutil.which", return_value="/usr/bin/ssh"):
            self.assertEqual(push.choose_transport("auto", self.cfg), "ssh")


class NativeTransportTests(unittest.TestCase):
    """The bulk pipe. The system ssh must keep the paramiko path's one way in:
    the named key, no password, no agent, no other identity."""

    cfg = {"host": "192.168.9.1", "user": "toor", "pin": "",
           "key": Path("/keys/v5-agent-ed25519")}

    def test_the_argv_carries_the_key_and_no_password_path(self) -> None:
        argv = push.native_ssh_argv(self.cfg, "/data/v5/update/x.v5u")
        self.assertEqual(argv[0], "ssh")
        opts = {}
        for i in range(len(argv) - 1):
            if argv[i] == "-o":
                key, _, value = argv[i + 1].partition("=")
                opts[key] = value
        self.assertEqual(opts["BatchMode"], "yes")
        self.assertEqual(opts["PasswordAuthentication"], "no")
        self.assertEqual(opts["KbdInteractiveAuthentication"], "no")
        self.assertEqual(opts["IdentitiesOnly"], "yes")
        self.assertIn("-i", argv)
        self.assertEqual(argv[argv.index("-i") + 1], str(self.cfg["key"]))
        self.assertEqual(argv[-2], "toor@192.168.9.1")
        self.assertEqual(argv[-1], "cat > /data/v5/update/x.v5u")
        for word in FORBIDDEN_ARGS:
            self.assertFalse(any(word in arg for arg in argv), word)

    def test_the_transport_is_the_system_ssh_unless_a_pin_says_otherwise(self) -> None:
        with mock.patch.object(push.shutil, "which", return_value="/usr/bin/ssh"):
            self.assertEqual(push.choose_transport("auto", self.cfg), "ssh")
            # A host-key pin is enforced in-process, so it keeps the paramiko
            # path: ssh's argv cannot say an md5 fingerprint.
            pinned = dict(self.cfg, pin="aa:bb:cc:dd")
            self.assertEqual(push.choose_transport("auto", pinned), "paramiko")
        with mock.patch.object(push.shutil, "which", return_value=None):
            self.assertEqual(push.choose_transport("auto", self.cfg), "paramiko")
        self.assertEqual(push.choose_transport("ssh", dict(self.cfg, pin="aa")), "ssh")

    def test_upload_native_streams_the_file_and_reports_ssh_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            local = Path(td) / "x.bin"
            local.write_bytes(b"payload-bytes")
            seen = {}

            class _Proc:
                returncode = 0
                stderr = b""

            def fake_run(argv, stdin=None, stdout=None, stderr=None, timeout=None):
                seen["argv"] = argv
                seen["data"] = stdin.read()
                return _Proc()

            with mock.patch.object(push.subprocess, "run", fake_run):
                self.assertTrue(push.upload_native(self.cfg, "/data/x.part", local))
            self.assertEqual(seen["data"], b"payload-bytes")
            self.assertEqual(seen["argv"][-1], "cat > /data/x.part")

            class _Bad(_Proc):
                returncode = 255
                stderr = b"Permission denied (publickey)"

            with mock.patch.object(push.subprocess, "run", lambda *a, **k: _Bad()):
                self.assertFalse(push.upload_native(self.cfg, "/data/x.part", local))

    def test_the_remote_digest_asks_the_box_hasher_first(self) -> None:
        shell = _StubShell("83afa7db9a7b7f0148e7a0a86aa76a06030e460065e06cced0252325ecaf6eb1  /data/x\n")
        self.assertEqual(push.remote_digest(shell, "/data/x"),
                         "83afa7db9a7b7f0148e7a0a86aa76a06030e460065e06cced0252325ecaf6eb1")
        self.assertEqual(len(shell.commands), 1)
        # The box's AF_ALG hasher first (116 MB/s), busybox's 2 MB/s second.
        self.assertTrue(shell.commands[0].startswith("v5sha256 /data/x"))
        self.assertIn("|| sha256sum /data/x", shell.commands[0])
        self.assertEqual(push.remote_digest(_StubShell(""), "/data/x"), "")

    def test_the_bulk_hash_is_the_file_not_the_buffer(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            local = Path(td) / "x.bin"
            local.write_bytes(b"abc" * 1000)
            self.assertEqual(push.sha256_file(local), hashlib.sha256(b"abc" * 1000).hexdigest())


class PushAuditTests(unittest.TestCase):
    """access.md section 4 item 4: connect/write/read, no credential values."""

    def _audit(self, tmp: str) -> tuple:
        log = Path(tmp) / "evidence" / "audit" / "push.tsv"
        local = Path(tmp) / "bundle.v5u"
        local.write_bytes(b"x" * 1024)
        cfg = {"host": "192.168.9.1", "user": "toor", "key": str(Path(tmp) / "agent-key")}
        audit = push.PushAudit(cfg, local, "/data/v5/update/bundle.v5u", "ab" * 32)
        return log, cfg, audit

    def test_one_row_records_the_invocation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            log, cfg, audit = self._audit(tmp)
            with mock.patch.object(push, "AUDIT_LOG", log):
                audit.event("connect", "ssh")
                audit.event("write", "1024/ssh/1")
                audit.event("read", "match/1")
                audit.finish(True)
            text = log.read_text(encoding="utf-8")
            self.assertTrue(text.startswith("# v5.push.audit.v1"))
            rows = [line for line in text.splitlines() if not line.startswith("#")]
            self.assertEqual(len(rows), 1)
            cols = rows[0].split("\t")
            self.assertEqual(len(cols), 9)
            self.assertEqual(cols[1], "192.168.9.1")
            self.assertEqual(cols[2], "toor")
            self.assertEqual(cols[5], "1024")
            self.assertEqual(cols[6], "ab" * 32)
            self.assertIn("connect:ssh", cols[7])
            self.assertEqual(cols[8], "ok")
            self.assertNotIn(cfg["key"], text, "the audit row must not name the key")

    def test_a_failure_is_a_row_too_and_finish_is_idempotent(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            log, _cfg, audit = self._audit(tmp)
            with mock.patch.object(push, "AUDIT_LOG", log):
                audit.event("connect", "failed")
                audit.finish(False, "cannot connect")
                audit.finish(True)
            rows = [line for line in log.read_text(encoding="utf-8").splitlines()
                    if not line.startswith("#")]
            self.assertEqual(len(rows), 1)
            self.assertTrue(rows[0].split("\t")[8].startswith("error:cannot connect"))


if __name__ == "__main__":
    unittest.main()
