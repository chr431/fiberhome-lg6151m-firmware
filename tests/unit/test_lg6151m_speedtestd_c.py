"""Host unit and HTTP/HTTPS integration tests for lg6151m-speedtestd."""
from __future__ import annotations

import http.client
import json
import os
import shutil
import signal
import ssl
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

import pytest

pytestmark = pytest.mark.needs("cc", "openssl")

from _c_suite import HOST_TESTS, CSuite, run_runner


def _read_state(path: Path, timeout: float = 5.0) -> dict[str, str]:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.is_file():
            data: dict[str, str] = {}
            for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
                if "=" in line:
                    k, v = line.split("=", 1)
                    data[k.strip()] = v.strip()
            if data.get("ready") == "1" and "port" in data:
                return data
        time.sleep(0.05)
    raise AssertionError(f"daemon state file {path} not ready within {timeout}s")


def _encode_chunked(chunks: list[bytes]) -> bytes:
    out = bytearray()
    for c in chunks:
        out.extend(f"{len(c):x}\r\n".encode("ascii"))
        out.extend(c)
        out.extend(b"\r\n")
    out.extend(b"0\r\n\r\n")
    return bytes(out)


class SpeedtestDaemonTest(CSuite):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="lg-speedtest-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def _ensure_binary(self) -> Path:
        exe = HOST_TESTS / "lg6151m-speedtestd"
        if not exe.is_file():
            done = run_runner("tests/unit/c/run_speedtest_tests.sh")
            self.assertEqual(done.returncode, 0, f"build failed:\n{done.stdout}\n{done.stderr}")
        return exe

    def _start_daemon(
        self,
        exe: Path,
        token: str,
        *,
        idle_timeout: int = 2,
        cert: Path | None = None,
        key: Path | None = None,
        allowed_origin_host: str = "127.0.0.1",
    ) -> tuple[subprocess.Popen[str], dict[str, str], Path]:
        tok_file = self.tmp / "token.txt"
        tok_file.write_text(token + "\n", encoding="utf-8")
        os.chmod(tok_file, 0o600)
        state_file = self.tmp / f"state-{time.monotonic_ns()}.txt"
        argv = [
            str(exe),
            "--bind", "127.0.0.1",
            "--port", "0",
            "--token-file", str(tok_file),
            "--client-ip", "127.0.0.1",
            "--allowed-origin-host", allowed_origin_host,
            "--state-file", str(state_file),
            "--idle-timeout", str(idle_timeout),
            "--max-lifetime", "30",
        ]
        if cert is not None and key is not None:
            argv += ["--cert", str(cert), "--key", str(key)]
        proc = subprocess.Popen(
            argv,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        self.addCleanup(self._stop_proc, proc)
        state = _read_state(state_file)
        return proc, state, state_file

    @staticmethod
    def _stop_proc(proc: subprocess.Popen[str]) -> None:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)

    def test_core(self) -> None:
        self.assert_suite("tests/unit/c/run_speedtest_tests.sh", "test_speedtest_core: ")

    def test_daemon_http_and_https(self) -> None:
        exe = self._ensure_binary()
        auth_val = "0123456789abcdef" * 2

        # --- HTTP mode ---
        proc, state, state_file = self._start_daemon(exe, auth_val, idle_timeout=2)
        port = int(state["port"])
        self.assertEqual(state["proto"], "http")

        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
        try:
            # OPTIONS preflight: valid origin allowed, invalid origin rejected
            conn.request("OPTIONS", "/ping", headers={"Origin": "http://127.0.0.1:80"})
            resp = conn.getresponse()
            resp.read()
            self.assertEqual(resp.status, 204)
            self.assertEqual(resp.getheader("Access-Control-Allow-Origin"), "http://127.0.0.1:80")
            self.assertEqual(resp.getheader("Vary"), "Origin")

            conn.request("OPTIONS", "/ping", headers={"Origin": "http://evil.example"})
            resp = conn.getresponse()
            resp.read()
            self.assertEqual(resp.status, 403)
            conn.close()

            # Wrong token rejected with 403
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
            conn.request("GET", "/ping", headers={"X-Speedtest-Token": "ffffffffffffffffffffffffffffffff"})
            resp = conn.getresponse()
            resp.read()
            self.assertEqual(resp.status, 403)
            conn.close()

            # Valid Keep-Alive session: ping, dl bytes, dl chunked, ul CL, ul chunked, stats
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
            auth = {"X-Speedtest-Token": auth_val, "Origin": "http://127.0.0.1"}

            conn.request("GET", "/ping", headers=auth)
            resp = conn.getresponse()
            resp.read()
            self.assertEqual(resp.status, 204)
            self.assertEqual(resp.getheader("Access-Control-Allow-Origin"), "http://127.0.0.1")

            want_dl = 2 * 1024 * 1024
            conn.request("GET", f"/dl?bytes={want_dl}", headers=auth)
            resp = conn.getresponse()
            body = resp.read()
            self.assertEqual(resp.status, 200)
            self.assertEqual(len(body), want_dl)
            self.assertNotIn(b"\x00\x00\x00\x00", body[:4096])

            conn.request("GET", "/dl?duration_ms=250", headers=auth)
            resp = conn.getresponse()
            chunked_dl = resp.read()
            self.assertEqual(resp.status, 200)
            self.assertGreater(len(chunked_dl), 0)

            ul_payload = b"L" * (1024 * 1024)
            conn.request("POST", "/ul", body=ul_payload, headers=auth)
            resp = conn.getresponse()
            ul_json = json.loads(resp.read().decode("utf-8"))
            self.assertEqual(resp.status, 200)
            self.assertEqual(ul_json["rx_bytes"], len(ul_payload))
            self.assertGreater(ul_json["duration_us"], 0)  # lgt: clock-ok JSON field contract (>0), not a wall-clock bound

            chunked_ul = _encode_chunked([b"a" * 32768, b"b" * 16384])
            hdrs = dict(auth, **{"Transfer-Encoding": "chunked"})
            conn.request("POST", "/ul", body=chunked_ul, headers=hdrs)
            resp = conn.getresponse()
            ul_json2 = json.loads(resp.read().decode("utf-8"))
            self.assertEqual(resp.status, 200)
            self.assertEqual(ul_json2["rx_bytes"], 49152)

            conn.request("GET", "/stats", headers=auth)
            resp = conn.getresponse()
            stats = json.loads(resp.read().decode("utf-8"))
            self.assertEqual(resp.status, 200)
            self.assertGreaterEqual(stats["dl_bytes"], want_dl)
            self.assertGreaterEqual(stats["ul_bytes"], len(ul_payload) + 49152)
            self.assertEqual(stats["client_ip"], "127.0.0.1")
        finally:
            conn.close()

        # Verify automatic idle-timeout exit within ~4.5s and state-file cleanup
        rc = proc.wait(timeout=6)
        self.assertEqual(rc, 0, f"HTTP daemon failed idle exit: stderr={proc.stderr.read() if proc.stderr else ''}")
        self.assertFalse(state_file.exists(), "state file should be unlinked on clean exit")

        # --- HTTPS mode ---
        cert = self.tmp / "srv.crt"
        key = self.tmp / "srv.key"
        openssl = shutil.which("openssl")
        self.assertIsNotNone(openssl)
        assert openssl is not None
        subprocess.run(
            [
                openssl, "req", "-x509", "-newkey", "ec",
                "-pkeyopt", "ec_paramgen_curve:prime256v1",
                "-nodes", "-keyout", str(key), "-out", str(cert),
                "-days", "1", "-subj", "/CN=127.0.0.1",
            ],
            check=True,
            capture_output=True,
        )

        proc_s, state_s, state_file_s = self._start_daemon(
            exe, auth_val, idle_timeout=10, cert=cert, key=key,
        )
        self.assertEqual(state_s["proto"], "https")
        port_s = int(state_s["port"])

        ctx = ssl.create_default_context(cafile=str(cert))
        ctx.check_hostname = False
        sconn = http.client.HTTPSConnection("127.0.0.1", port_s, context=ctx, timeout=10)
        try:
            auth_s = {"X-Speedtest-Token": auth_val, "Origin": "https://127.0.0.1"}

            sconn.request("GET", "/ping", headers=auth_s)
            resp = sconn.getresponse()
            resp.read()
            self.assertEqual(resp.status, 204)
            self.assertEqual(resp.getheader("Access-Control-Allow-Origin"), "https://127.0.0.1")

            want_tls_dl = 1024 * 1024
            sconn.request("GET", f"/dl?bytes={want_tls_dl}", headers=auth_s)
            resp = sconn.getresponse()
            tls_dl = resp.read()
            self.assertEqual(resp.status, 200)
            self.assertEqual(len(tls_dl), want_tls_dl)

            tls_ul = b"S" * (512 * 1024)
            sconn.request("POST", "/ul", body=tls_ul, headers=auth_s)
            resp = sconn.getresponse()
            tls_ul_json = json.loads(resp.read().decode("utf-8"))
            self.assertEqual(resp.status, 200)
            self.assertEqual(tls_ul_json["rx_bytes"], len(tls_ul))

            sconn.request("GET", "/stats", headers=auth_s)
            resp = sconn.getresponse()
            tls_stats = json.loads(resp.read().decode("utf-8"))
            self.assertEqual(resp.status, 200)
            self.assertGreaterEqual(tls_stats["dl_bytes"], want_tls_dl)
            self.assertGreaterEqual(tls_stats["ul_bytes"], len(tls_ul))
            self.assertEqual(tls_stats["client_ip"], "127.0.0.1")
        finally:
            sconn.close()

        proc_s.send_signal(signal.SIGTERM)
        rc_s = proc_s.wait(timeout=5)
        self.assertEqual(rc_s, 0, f"HTTPS daemon failed SIGTERM exit: stderr={proc_s.stderr.read() if proc_s.stderr else ''}")
        self.assertFalse(state_file_s.exists(), "HTTPS state file should be unlinked on SIGTERM")

    def test_unlink_token_and_cleanup_nft_table_validation(self) -> None:
        exe = self._ensure_binary()
        auth_val = "abcdef0123456789" * 2
        tok_file = self.tmp / "ephemeral-token.txt"
        tok_file.write_text(auth_val + "\n", encoding="utf-8")
        os.chmod(tok_file, 0o600)

        for bad_name in ("", "bad;name", "bad-name", "a" * 64, "foo bar"):
            bad = subprocess.run(
                [
                    str(exe),
                    "--bind", "127.0.0.1",
                    "--port", "0",
                    "--token-file", str(tok_file),
                    "--cleanup-nft-table", bad_name,
                ],
                capture_output=True,
                text=True,
                timeout=5,
            )
            self.assertEqual(bad.returncode, 2, f"expected rejection for {bad_name!r}, got rc={bad.returncode}")

        state_file = self.tmp / "state-unlink.txt"
        proc = subprocess.Popen(
            [
                str(exe),
                "--bind", "127.0.0.1",
                "--port", "0",
                "--token-file", str(tok_file),
                "--unlink-token",
                "--cleanup-nft-table", "lg6151m_test_tbl",
                "--state-file", str(state_file),
                "--idle-timeout", "1",
                "--max-lifetime", "10",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        self.addCleanup(self._stop_proc, proc)
        _read_state(state_file)
        rc = proc.wait(timeout=5)
        self.assertEqual(rc, 0, proc.stderr.read() if proc.stderr else "")
        self.assertFalse(tok_file.exists(), "token file should be unlinked on idle exit with --unlink-token")
        self.assertFalse(state_file.exists(), "state file should be unlinked on idle exit")


if __name__ == "__main__":
    unittest.main()
