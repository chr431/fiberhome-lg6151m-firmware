"""Host unit tests for tools/devkit/stock_web.py."""
from __future__ import annotations

import http.server
import io
import sys
import threading
import unittest
import urllib.error
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import stock_web  # noqa: E402


class FakeStockHandler(http.server.BaseHTTPRequestHandler):
    routes_seen = []

    def log_message(self, fmt, *args):
        return

    def do_GET(self):
        self.routes_seen.append(("GET", self.path))
        if self.path in ("/", "/login.html"):
            body = b"<html><script src='/plugins/checkBrowser.js'></script>login.html</html>"
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(404)
        self.end_headers()


class StockWebTests(unittest.TestCase):
    def test_route_parsers_and_candidate_discovery(self):
        table = stock_web.parse_windows_routes(
            '[{"InterfaceIndex":40,"DestinationPrefix":"192.168.9.0/24","NextHop":"0.0.0.0"},'
            '{"InterfaceIndex":40,"DestinationPrefix":"0.0.0.0/0","NextHop":"192.168.9.1"},'
            '{"InterfaceIndex":10,"DestinationPrefix":"0.0.0.0/0","NextHop":"10.192.55.254"}]'
        )
        self.assertEqual(stock_web.interface_to("192.168.9.1", table), "40")
        self.assertEqual(stock_web.gateways("40", table), ["192.168.9.1"])
        self.assertEqual(stock_web.parse_windows_routes("invalid"), [])

        proc = (
            "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
            "eth0\t00000000\t0108A8C0\t0003\t0\t0\t100\t00000000\t0\t0\t0\n"
            "eth0\t0008A8C0\t00000000\t0001\t0\t0\t100\t00FFFFFF\t0\t0\t0\n"
        )
        linux = stock_web.parse_proc_routes(proc)
        self.assertEqual(stock_web.interface_to("192.168.8.1", linux), "eth0")
        self.assertEqual(stock_web.gateways("eth0", linux), ["192.168.8.1"])

        cands = stock_web.discover_hosts(preferred_host="192.168.9.1", stock_host="192.168.1.1", table=linux)
        self.assertEqual(cands[:3], ["192.168.1.1", "192.168.9.1", "192.168.8.1"])

    def test_page_classification(self):
        self.assertIs(stock_web.page_names_v5(b"<html>/api/v1/status v5-app</html>"), True)
        self.assertIs(stock_web.page_names_v5(b"window.location='login.html'"), False)
        self.assertIs(stock_web.page_names_v5(b"FiberHome CPE"), False)
        self.assertIsNone(stock_web.page_names_v5(b"<html>hello</html>"))

    def test_probe_host_and_cli_probe(self):
        FakeStockHandler.routes_seen = []
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), FakeStockHandler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            port = server.server_address[1]
            kind, status = stock_web.probe_host("127.0.0.1:%d" % port, timeout=3.0)
            self.assertEqual((kind, status), ("stock", 200))

            with (mock.patch.object(stock_web, "discover_hosts", return_value=["127.0.0.1:%d" % port]),
                  redirect_stdout(io.StringIO()) as out):
                rc = stock_web.main(["probe"])
            self.assertEqual(rc, 0)
            self.assertIn("kind=stock", out.getvalue())

            with (mock.patch.object(stock_web, "discover_hosts", return_value=["127.0.0.1"]),
                  mock.patch.object(stock_web, "probe_host", return_value=(None, None)),
                  redirect_stdout(io.StringIO())):
                rc = stock_web.main(["probe"])
            self.assertEqual(rc, 3)

            with redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit) as caught:
                    stock_web.main(["reboot"])
            self.assertEqual(caught.exception.code, 2)
        finally:
            server.shutdown()
            server.server_close()

    def test_redirect_refuses_disallowed_schemes(self):
        class RedirectHandler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(302)
                self.send_header("Location", "ftp://example.invalid/file")
                self.end_headers()

            def log_message(self, fmt, *args):
                pass

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), RedirectHandler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            port = server.server_address[1]
            url = "http://127.0.0.1:%d/" % port
            with self.assertRaisesRegex(urllib.error.URLError, "disallowed scheme"):
                stock_web._HTTP_OPENER.open(url, timeout=3.0)
            self.assertIsNone(stock_web.http_answers(url, timeout=3.0))
            self.assertIsNone(stock_web.http_answers("file:///etc/passwd", timeout=1.0))
        finally:
            server.shutdown()
            server.server_close()


if __name__ == "__main__":
    unittest.main()
