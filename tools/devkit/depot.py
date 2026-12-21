#!/usr/bin/env python3
"""depot.py - a plain-HTTP file depot the box can pull from and push to.

Why it exists
-------------
docs/access.md lists an "Ethernet + HTTP depot" channel for images and large
files: in the LK raw shell the box has a working NIC and the vendor rootfs
carries /fhrom/bin/curl, but no V5 tool has offered the PC side of that channel
since the V4 scaffolding was dropped (tools/devkit/README.md, Provenance; the
comment in lk_write.py still points at a `lk_selfdrive.py` that does not exist).
A box in the raw shell is BusyBox `sh` as PID 1 on a read-only rootfs, with
`/data` at `/mnt/data` and no /dev/null; it can do plain HTTP/1.1 and nothing
else. This is the other end of that link.

What it does
------------
A directory served read-only, plus an optional directory that accepts uploads:

    device:  curl -o /mnt/data/boot.img http://PC:8931/boot.img
             wget -O /mnt/data/boot.img http://PC:8931/boot.img
             curl -T /mnt/data/state.txt http://PC:8931/up/state.txt
             curl -T f 'http://PC:8931/up/f?sha256=<64 hex>'

    PC:      python3 tools/devkit/depot.py serve --dir DIR [--uploads DIR]
             python3 tools/devkit/depot.py list --dir DIR
             python3 tools/devkit/depot.py --selftest

Routes
------
    GET  /ping              -> 200 "depot" (a liveness line a shell can grep)
    GET  /  or  /list       -> <name>\\t<bytes>\\t<sha256>, one per regular file
    GET/HEAD /<name>        -> the file, application/octet-stream, with length
    PUT/POST /up/<name>     -> store the body; ?sha256=/&md5= is a veto
    anything else           -> 404

The library form is `Depot(serve_dir, upload_dir=None, host="0.0.0.0", port=0)`
with `start()` (a daemon thread; returns the bound port), `.port`, `.stop()` and
a thread-safe `.records` list - one dict per request: `ts`, `method`, `path`,
`bytes`, `sha256`, `status`, `seconds` - so an orchestrator can say which side
was wrong when a transfer failed. `bytes` is the response entity's size (the
upload body's, for a PUT/POST) and `sha256` the digest of the file or body it
names, empty where there is none. Set `.on_record` to a callable to be told as
each one lands (the CLI prints and journals them that way).

Safety
------
This tool never connects anywhere and never touches a device. It binds one
listening socket on the address given, reads the serve directory and writes
only into the uploads directory (its state file is `depot.log` there);
`--selftest` opens no socket and touches only a temp file. Names are guarded
by `safe_name`, and a resolved path must still sit in the serve directory, so
a request cannot reach outside it. `--uploads` may not be inside
`--dir`, nor the reverse. No administrator rights are needed.

The direction is PC-inbound, which devput.py's docstring records as blocked by
a default workstation firewall (measured 2026-11-12): admit the port once
before blaming the box.

Exit codes follow tools/devkit/README.md: 0 done, 2 usage, 4 the world
disagreed (a transfer that failed its digest is the server's answer, not this
process's exit).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import stat
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

_TOOLS_DIR = str(Path(__file__).resolve().parents[1])
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)
from lglib.hashing import md5_file as _lg_md5_file  # noqa: E402
from lglib.hashing import sha256_file as _lg_sha256_file  # noqa: E402

CHUNK = 1 << 16
NAME_RE = re.compile(r"[A-Za-z0-9._-]{1,64}")
HEX_RE = {
    "sha256": re.compile(r"[0-9a-fA-F]{64}"),
    "md5": re.compile(r"[0-9a-fA-F]{32}"),
}
_ALGOS = {"sha256": hashlib.sha256, "md5": hashlib.md5}
TEXT = "text/plain; charset=utf-8"


# ---------------------------------------------------------------- pure helpers
def safe_name(name: str) -> str:
    """The only file names this depot will serve or store, or ValueError.

    One path component, no dot-files, no '..', no separator and no drive
    letter: a request can name a file, never a location.
    """
    if not isinstance(name, str) or not NAME_RE.fullmatch(name):
        raise ValueError("unsafe name %r: [A-Za-z0-9._-]{1,64} only" % (name,))
    if ".." in name:
        raise ValueError("unsafe name %r: no '..'" % (name,))
    if name.startswith("."):
        raise ValueError("unsafe name %r: no leading dot" % (name,))
    if ":" in name or "/" in name or "\\" in name:
        raise ValueError("unsafe name %r: no separator or drive letter" % (name,))
    return name


def digest_of(data: bytes, algo: str) -> str:
    """The hex digest of `data` under `algo` (sha256 or md5), or ValueError."""
    try:
        ctor = _ALGOS[algo.lower()]
    except (AttributeError, KeyError):
        raise ValueError("unsupported digest %r: sha256 or md5" % (algo,)) from None
    return ctor(data).hexdigest()


def sha256_file(path) -> str:
    return _lg_sha256_file(path, CHUNK)


def md5_file(path) -> str:
    return _lg_md5_file(path, CHUNK)


def _split(target: str) -> tuple[str, str]:
    """(path, query) of a request target, without ever treating it as a URL."""
    path, _, query = target.partition("?")
    path = path.partition("#")[0]
    return path, query


def _inside(child: Path, parent: Path) -> bool:
    try:
        child.relative_to(parent)
    except ValueError:
        return False
    return True


def _expected_digests(query: str) -> dict[str, str]:
    """The ?sha256=/?md5= vetoes on an upload, lower-cased; ValueError if bad."""
    wanted: dict[str, str] = {}
    for pair in query.split("&"):
        if not pair:
            continue
        key, _, value = pair.partition("=")
        algo = key.lower()
        if algo not in HEX_RE:  # an unknown query key is not ours to refuse
            continue
        if not HEX_RE[algo].fullmatch(value):
            raise ValueError("%s must be a %d-character hex digest"
                             % (algo, 64 if algo == "sha256" else 32))
        wanted[algo] = value.lower()
    return wanted


def _unlink(path) -> None:
    try:
        os.unlink(path)
    except OSError:
        pass


# ---------------------------------------------------------------- the library
class Depot:
    """Serve `serve_dir` read-only over HTTP/1.1; accept uploads if asked.

    `records` is the request journal, appended to under a lock. `on_record`,
    when set, is called with each new entry from the handling thread.
    """

    def __init__(self, serve_dir, upload_dir=None, host: str = "0.0.0.0",  # noqa: S104 - reachable from LAN box
                 port: int = 0) -> None:
        self.serve_dir = Path(serve_dir).resolve()
        if not self.serve_dir.is_dir():
            raise ValueError("depot: serve_dir is not a directory: %s" % self.serve_dir)
        self.upload_dir = Path(upload_dir).resolve() if upload_dir is not None else None
        if self.upload_dir is not None and (
                self.upload_dir == self.serve_dir
                or _inside(self.upload_dir, self.serve_dir)
                or _inside(self.serve_dir, self.upload_dir)):
            raise ValueError("depot: upload_dir and serve_dir may not contain each other")
        self.host = host
        self._port = int(port)
        self.records: list[dict] = []
        self._lock = threading.Lock()
        self._httpd = None
        self._thread = None
        self.on_record = None

    @property
    def port(self) -> int:
        return self._port

    def start(self) -> int:
        """Bind, then serve in a daemon thread; returns the bound port."""
        if self._httpd is not None:
            raise RuntimeError("depot: already started on port %d" % self._port)
        if self.upload_dir is not None:
            self.upload_dir.mkdir(parents=True, exist_ok=True)
        try:
            httpd = _Server((self.host, self._port), _Handler)
        except OSError as exc:
            raise RuntimeError("depot: cannot bind %s:%s: %s"
                               % (self.host, self._port, exc)) from exc
        httpd.depot = self
        self._httpd = httpd
        self._port = httpd.server_address[1]
        # A short poll: stop() is one Ctrl-C away and must not wait half a second.
        self._thread = threading.Thread(target=httpd.serve_forever, kwargs={"poll_interval": 0.05},
                                        name="depot-%d" % self._port, daemon=True)
        self._thread.start()
        return self._port

    def stop(self) -> None:
        """Stop serving and release the port; safe to call twice."""
        httpd, self._httpd = self._httpd, None
        thread, self._thread = self._thread, None
        if httpd is None:
            return
        httpd.shutdown()
        httpd.server_close()
        if thread is not None:
            thread.join(timeout=5)

    def serve_path(self, name: str):
        """The path `name` denotes inside serve_dir, or None (unsafe/absent)."""
        try:
            safe_name(name)
        except ValueError:
            return None
        candidate = (self.serve_dir / name).resolve()
        if candidate.parent != self.serve_dir or not candidate.is_file():
            return None
        return candidate

    def listing(self) -> str:
        """`<name>\\t<bytes>\\t<sha256>`, one per regular file, sorted by name."""
        rows = []
        for entry in os.scandir(self.serve_dir):
            try:
                safe_name(entry.name)
                info = entry.stat(follow_symlinks=False)
            except (OSError, ValueError):
                continue
            if not stat.S_ISREG(info.st_mode):
                continue
            try:
                digest = sha256_file(entry.path)
            except OSError:
                continue
            rows.append((entry.name, info.st_size, digest))
        rows.sort()
        return "".join("%s\t%d\t%s\n" % row for row in rows)

    def add_record(self, record: dict) -> None:
        with self._lock:
            self.records.append(record)
        callback = self.on_record
        if callback is not None:
            try:
                callback(record)
            except Exception:  # a journal writer must not end the transfer
                pass


class _Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    block_on_close = False


# ---------------------------------------------------------------- the wire
class _Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "v5depot/1"
    sys_version = ""

    # The journal is the log; stderr would interleave with the CLI's stdout.
    def log_message(self, fmt, *args):
        pass

    def log_error(self, fmt, *args):
        pass

    @property
    def depot(self) -> Depot:
        return self.server.depot

    # -- one entry per request, whatever the handler did
    def _run(self, method: str, handler) -> None:
        started = time.monotonic()
        self._status = 500
        self._nbytes = 0
        self._digest = ""
        self._responded = False
        self._recorded = False
        self._method = method
        self._started = started
        self._target = self.path[:512]
        try:
            handler()
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True
        except Exception:  # one broken transfer never kills the server
            self.close_connection = True
            if not self._responded:  # never a second response on one request
                try:
                    self._send(500, b"depot: internal error\n")
                except Exception:
                    pass
        finally:
            # A streamed file is journaled here: its digest is known only
            # after the last block went out.
            if not self._recorded:
                self._record()

    def _record(self) -> None:
        """Put this request's entry in the journal, once."""
        self._recorded = True
        self.depot.add_record({
            "ts": time.strftime("%Y-%m-%dT%H:%M:%S"),
            "method": self._method,
            "path": self._target,
            "bytes": int(self._nbytes),
            "sha256": self._digest,
            "status": int(self._status),
            "seconds": round(time.monotonic() - self._started, 3),
        })

    def _send(self, status: int, body: bytes = b"", content_type: str = TEXT,
              head: bool = False, count: bool = True) -> None:
        self._status = status
        self._responded = True
        if count:
            self._nbytes = len(body)
        # Journaled before the answer leaves (2026-12-03). The entry used to
        # land in _run's finally, a few microseconds after the write, and a
        # client that read the journal on the answer's heel found it empty -
        # about once in a hundred CI runs.
        self._record()
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        if self.close_connection:
            self.send_header("Connection", "close")
        self.end_headers()
        if body and not head:
            self.wfile.write(body)

    def _reject(self, status: int, message: bytes) -> None:
        """Answer before a body was read: close, or the body parses as a request."""
        self.close_connection = True
        self._send(status, message)

    def _not_found(self, head: bool = False) -> None:
        self._send(404, b"not found\n", head=head)

    # -- routes
    def do_GET(self):
        self._run("GET", lambda: self._get(head=False))

    def do_HEAD(self):
        self._run("HEAD", lambda: self._get(head=True))

    def do_PUT(self):
        self._run("PUT", self._put)

    def do_POST(self):
        self._run("POST", self._put)

    def do_DELETE(self):
        self._run("DELETE", self._not_found)

    def do_PATCH(self):
        self._run("PATCH", self._not_found)

    def do_OPTIONS(self):
        self._run("OPTIONS", self._not_found)

    def do_TRACE(self):
        self._run("TRACE", self._not_found)

    def do_CONNECT(self):
        self._run("CONNECT", self._not_found)

    def _get(self, head: bool) -> None:
        path, _query = _split(self.path)
        if path == "/ping":
            self._send(200, b"depot", head=head)
            return
        if path in ("/", "/list"):
            self._send(200, self.depot.listing().encode("utf-8"), head=head)
            return
        if path.startswith("/") and path.count("/") == 1:
            target = self.depot.serve_path(path[1:])
            if target is None:
                self._not_found(head)
                return
            self._file(target, head)
            return
        self._not_found(head)

    def _file(self, target, head: bool) -> None:
        size = target.stat().st_size
        self._status = 200
        self._nbytes = size
        self.send_response(200)
        self._responded = True
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(size))
        self.end_headers()
        hasher = hashlib.sha256()
        with target.open("rb") as fh:
            for block in iter(lambda: fh.read(CHUNK), b""):
                hasher.update(block)
                if not head:
                    self.wfile.write(block)
        self._digest = hasher.hexdigest()

    def _put(self) -> None:
        path, query = _split(self.path)
        if not path.startswith("/up/") or path.count("/") != 2:
            self._reject(404, b"not found\n")
            return
        name = path[4:]
        if self.depot.upload_dir is None:
            self._reject(404, b"uploads are disabled on this depot\n")
            return
        try:
            safe_name(name)
        except ValueError:
            self._reject(404, b"not found\n")
            return
        # The box's curl always sends a length for -T; chunked is not read.
        if self.headers.get("Transfer-Encoding", "").strip():
            self._reject(411, b"length required: chunked bodies are not read\n")
            return
        raw_length = self.headers.get("Content-Length")
        if raw_length is None:
            self._reject(411, b"length required: no Content-Length\n")
            return
        try:
            length = int(raw_length)
            if length < 0:
                raise ValueError
        except ValueError:
            self._reject(400, b"bad Content-Length\n")
            return
        try:
            wanted = _expected_digests(query)
        except ValueError as exc:
            self._reject(400, ("%s\n" % exc).encode("utf-8"))
            return

        part = self.depot.upload_dir / (name + ".part")
        final = self.depot.upload_dir / name
        sha = hashlib.sha256()
        md5 = hashlib.md5(usedforsecurity=False)
        got = 0
        try:
            with part.open("wb") as fh:
                remaining = length
                while remaining > 0:
                    block = self.rfile.read(min(CHUNK, remaining))
                    if not block:
                        raise ConnectionError("body ended after %d of %d bytes"
                                              % (got, length))
                    fh.write(block)
                    sha.update(block)
                    md5.update(block)
                    got += len(block)
                    remaining -= len(block)
            os.replace(part, final)
        except Exception:
            _unlink(part)
            raise
        self._nbytes = got
        self._digest = sha.hexdigest()
        actual = {"sha256": self._digest, "md5": md5.hexdigest()}
        for algo in ("sha256", "md5"):
            if algo in wanted and wanted[algo] != actual[algo]:
                _unlink(final)
                self._send(422, ("%s mismatch: wanted %s got %s\n"
                                 % (algo, wanted[algo], actual[algo])).encode("utf-8"),
                           count=False)
                return
        self._send(200, ("stored %s %d bytes sha256 %s\n"
                         % (name, got, self._digest)).encode("utf-8"), count=False)


# ---------------------------------------------------------------- CLI
def selftest() -> int:
    """The guards and the digests, in memory; no socket is opened."""
    for good in ("boot.img", "p26.bin", "a", "A-1_2.tar.gz", "x" * 64):
        assert safe_name(good) == good, good
    for bad in ("../x", "a/b", "a\\b", "C:x", ".hidden", "", "..", "x" * 65,
                "a b", "a\nb", "lost+found"):
        try:
            safe_name(bad)
        except ValueError:
            pass
        else:
            raise AssertionError("safe_name accepted %r" % (bad,))

    data = b"v5-depot selftest\x00\xff"
    assert digest_of(data, "sha256") == hashlib.sha256(data).hexdigest()
    assert digest_of(data, "md5") == hashlib.md5(data, usedforsecurity=False).hexdigest()
    assert digest_of(b"", "sha256") == (
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")
    assert digest_of(b"", "md5") == "d41d8cd98f00b204e9800998ecf8427e"
    try:
        digest_of(data, "sha1")
    except ValueError:
        pass
    else:
        raise AssertionError("digest_of accepted sha1")
    with tempfile.TemporaryDirectory(prefix="v5-depot-selftest-") as td:
        path = Path(td) / "known.bin"
        path.write_bytes(data)
        assert sha256_file(path) == hashlib.sha256(data).hexdigest()
        assert md5_file(path) == hashlib.md5(data, usedforsecurity=False).hexdigest()
    print("selftest ok")
    return 0


def cmd_list(args: argparse.Namespace) -> int:
    path = Path(args.dir)
    if not path.is_dir():
        raise SystemExit("depot: --dir is not a directory: %s" % path)
    sys.stdout.write(Depot(path).listing())
    return 0


def cmd_serve(args: argparse.Namespace, parser: argparse.ArgumentParser) -> int:
    serve_dir = Path(args.dir).resolve()
    if not serve_dir.is_dir():
        parser.error("--dir is not a directory: %s" % args.dir)
    upload_dir = Path(args.uploads).resolve() if args.uploads else None
    if upload_dir is not None and (upload_dir == serve_dir
                                   or _inside(upload_dir, serve_dir)
                                   or _inside(serve_dir, upload_dir)):
        parser.error("--uploads and --dir may not contain each other")

    log = None
    if upload_dir is not None:
        upload_dir.mkdir(parents=True, exist_ok=True)
        try:
            log = open(upload_dir / "depot.log", "a", encoding="utf-8", newline="\n")
        except OSError as exc:
            raise SystemExit("depot: cannot write the journal in --uploads: %s" % exc) from exc

    depot = Depot(serve_dir, upload_dir=upload_dir, host=args.host, port=args.port)

    def journal(record: dict) -> None:
        print("%s %-6s %3d %9d  %s  %s"
              % (record["ts"], record["method"], record["status"], record["bytes"],
                 (record["sha256"] or "-")[:12], record["path"]), flush=True)
        if log is not None:
            log.write(json.dumps(record, sort_keys=True) + "\n")
            log.flush()

    depot.on_record = journal
    try:
        port = depot.start()
    except Exception as exc:
        if log is not None:
            log.close()
        raise SystemExit(str(exc)) from exc
    print("depot: serving %s" % serve_dir, flush=True)
    print("depot: device pull  http://PC:%d/<name>   device push  http://PC:%d/up/<name>"
          % (port, port), flush=True)
    print("depot: bound %s:%d%s; Ctrl-C to stop" % (args.host, port,
          ("; journal %s" % (upload_dir / "depot.log")) if log is not None else ""),
          flush=True)
    try:
        while True:
            time.sleep(0.5)
    except KeyboardInterrupt:
        print("\ndepot: stopped", flush=True)
    finally:
        depot.stop()
        if log is not None:
            log.close()
    return 0


def main(argv=None) -> int:
    try:  # a GBK console must never kill a live session (2026-11-09)
        sys.stdout.reconfigure(errors="replace")
    except Exception:
        pass

    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--selftest", action="store_true",
                    help="check the name guard and the digests, no socket opened")
    sub = ap.add_subparsers(dest="command")
    serve = sub.add_parser("serve", help="serve --dir (and accept uploads) until Ctrl-C",
                           description="Serve a directory over HTTP/1.1. Writes only "
                                       "into the uploads directory (--uploads): the "
                                       "transfers, and depot.log beside them.")
    serve.add_argument("--dir", required=True, help="the directory GET serves")
    serve.add_argument("--port", type=int, default=8931, help="0 picks a free port")
    serve.add_argument("--host", default="0.0.0.0",  # noqa: S104 - reachable from LAN box
                       help="bind address (0.0.0.0 is reachable from the box)")
    serve.add_argument("--uploads", default=None,
                       help="the only directory written; may not overlap --dir")
    listing = sub.add_parser("list", help="print the listing, without a server",
                             description="Print <name>\\t<bytes>\\t<sha256> for "
                                         "--dir, exactly as GET /list would.")
    listing.add_argument("--dir", required=True)

    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()
    if args.command == "serve":
        return cmd_serve(args, serve)
    if args.command == "list":
        return cmd_list(args)
    ap.print_help()
    return 2


if __name__ == "__main__":
    sys.exit(main())
