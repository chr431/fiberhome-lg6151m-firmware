#!/usr/bin/env python3
"""Scan the worktree (and optionally history) for credentials, private terms, and MACs.

The worktree set is tracked files plus untracked files that git does not
ignore, so a new document is scanned before anyone remembers to add it. Pass
--tracked-only to scan exactly what a clean CI checkout would contain.

--history judges every commit's added lines on the private terms and private
key headers only: the generic shapes are common in accepted fixtures and
published defaults, so they are a worktree rule, not a history rule. It
refuses to pass on a shallow clone."""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import os
import re
import subprocess
import tempfile
from pathlib import Path

from _common import ROOT

PRIVATE_KEY = re.compile(r"-----BEGIN [A-Z ]*PRIVATE KEY-----")
ASSIGN = re.compile(r"(?i)\b(password|passwd|pass|secret|token|api[_-]?key)\s*[:=]\s*['\"]?([^\s'\"]{6,})")
MAC = re.compile(r"(?i)\b(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\b")
HOST_ABS_PATH = re.compile(r"(?:[A-Za-z]:\\|/mnt/[a-z]/|/Users/)")
IPV4_RE = re.compile(r"\b(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})\b")
LOCAL_EVIDENCE_RE = re.compile(
    r"_local/evidence/(?!(?:<|audit/push\.tsv\b|[a-z0-9-]+-YYYYMMDD\b|[a-z0-9-]+/<stamp>))[A-Za-z0-9_.*-]+"
)
SKIP_EXT = {".png",".jpg",".jpeg",".gif",".pdf",".woff",".woff2",".ico",".zip",".gz",".xz",".img",".squashfs",".ko",".so",".bin",".pyc",".pyo"}
PUBLIC_IP_ALLOW_PREFIX = (
    "192.168.", "10.", "169.254.", "127.", "0.", "255.",
    "192.0.2.", "198.51.100.", "203.0.113.", "198.18.", "198.19.",
    "224.", "239.",
)
PUBLIC_IP_ALLOW_EXACT = {"223.5.5.5", "119.29.29.29", "8.8.8.8", "8.8.4.4", "1.1.1.1", "9.9.9.9", "208.67.220.220", "208.67.222.222", "132.163.97.4"}
MAC_ALLOW_EXACT = {"06:16:26:36:46:56"}
# History hits that were reviewed and accepted because a purge is a
# history rewrite (audit W5). The file names commits and hashed terms only.
HISTORY_BASELINE = ROOT / "tools" / "check" / "leak_history_baseline.tsv"


def load_terms(path: Path | None) -> list[str]:
    if not path or not path.exists():
        return []
    terms = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            terms.append(line.casefold())
    return terms


def files(root: Path = ROOT, tracked_only: bool = False) -> list[Path]:
    """Tracked files plus untracked, non-ignored ones (or tracked only)."""
    listing = ["git", "-C", str(root), "ls-files", "-z"]
    if not tracked_only:
        listing += ["--cached", "--others", "--exclude-standard"]
    try:
        out = subprocess.check_output(listing, stderr=subprocess.DEVNULL)
        return [root / p.decode("utf-8") for p in out.split(b"\0") if p]
    except (OSError, subprocess.CalledProcessError):
        result = []
        for path in root.rglob("*"):
            if ".git" in path.parts or "_local" in path.parts or "out" in path.parts or "__pycache__" in path.parts:
                continue
            if path.is_file() and path.suffix.lower() not in SKIP_EXT:
                result.append(path)
        return result


def scan_text(text: str, terms: list[str]) -> list[str]:
    hits: list[str] = []
    if PRIVATE_KEY.search(text):
        hits.append("private-key")
    if ASSIGN.search(text):
        hits.append("credential-assignment")
    if any(m.lower() not in MAC_ALLOW_EXACT for m in MAC.findall(text)):
        hits.append("mac-address")
    low = text.casefold()
    for i, term in enumerate(terms):
        if term and term in low:
            hits.append(f"term-{i+1}")
    return hits


def _is_disallowed_public_ip(ip_match: re.Match[str]) -> bool:
    parts = [int(g) for g in ip_match.groups()]
    if any(p > 255 for p in parts) or parts[0] < 8:
        return False
    ip = ip_match.group(0)
    if ip in PUBLIC_IP_ALLOW_EXACT or ip.startswith(PUBLIC_IP_ALLOW_PREFIX):
        return False
    if parts[0] == 172 and 16 <= parts[1] <= 31:
        return False
    if parts[0] == 100 and 64 <= parts[1] <= 127:
        return False
    return True


def public_structure_hits(rel_path: str, line: str) -> list[str]:
    """Enforce public-repo hygiene on docs and configs."""
    hits: list[str] = []
    norm = rel_path.replace("\\", "/")
    if norm in {"README.md", "CHANGELOG.md", "docs/reference/checklist-state.tsv"} or norm.startswith("docs/"):
        if LOCAL_EVIDENCE_RE.search(line):
            hits.append("dead-local-evidence")
    if norm.startswith(("docs/", "configs/")) and norm != "configs/net/lab-netns.json":
        if HOST_ABS_PATH.search(line):
            hits.append("host-absolute-path")
        for m in IPV4_RE.finditer(line):
            if _is_disallowed_public_ip(m):
                hits.append("disallowed-public-ip")
                break
    return hits


def scan_file(path: Path, terms: list[str], root: Path = ROOT) -> list[tuple[int, list[str]]]:
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    try:
        rel_path = str(path.relative_to(root))
    except ValueError:
        rel_path = path.name
    out = []
    for n, line in enumerate(text.splitlines(), 1):
        hits = scan_text(line, terms)
        hits.extend(public_structure_hits(rel_path, line))
        if hits:
            out.append((n, hits))
    return out


def term_label(term: str) -> str:
    """A stable name for a term that does not write the term into the baseline."""
    return "term:" + hashlib.sha256(term.encode("utf-8")).hexdigest()[:8]


def history_line_hits(text: str, terms: list[str]) -> list[str]:
    """What a history line is judged on: private terms and key material.

    The generic shapes are deliberately not judged here. The record is full
    of accepted fixtures and published defaults - MAC addresses a fixture
    builds to avoid, the GUI's published default credential, generic
    credential assignments in prose - so scanning them in history would make
    the gate red for the history it exists to keep. A rotated private term, or
    a private key, must not survive unseen (2026-11-21 audit, W5).
    """
    hits: list[str] = []
    if PRIVATE_KEY.search(text):
        hits.append("private-key")
    low = text.casefold()
    for term in terms:
        if term and term in low:
            hits.append(term_label(term))
    return hits


def is_shallow(root: Path = ROOT) -> bool:
    try:
        out = subprocess.check_output(
            ["git", "-C", str(root), "rev-parse", "--is-shallow-repository"],
            text=True,
            stderr=subprocess.DEVNULL,
            timeout=10,
        )
    except (OSError, subprocess.CalledProcessError, subprocess.TimeoutExpired):
        return False
    return out.strip() == "true"


def history_findings(
    root: Path = ROOT, terms: list[str] | None = None
) -> list[tuple[str, str]]:
    """(commit, hit) for added lines that hold a private term or a private key.

    Shards `rev-list --all` across parallel `git log --no-walk=unsorted -i -G`
    workers (matching `git log`'s exact diff semantics, including root commits),
    then inspects only matching commits' added lines.
    """
    terms = terms or []
    all_commits = subprocess.check_output(
        ["git", "-C", str(root), "rev-list", "--all"],
        text=True,
        errors="replace",
        timeout=60,
    ).split()
    if not all_commits:
        return []
    pattern = "|".join([re.escape(t) for t in terms if t] + [PRIVATE_KEY.pattern])
    workers = max(1, min(8, os.cpu_count() or 4, len(all_commits)))
    shards = [all_commits[i::workers] for i in range(workers)]

    def _find_candidates(shard: list[str]) -> list[str]:
        res = subprocess.run(
            ["git", "-C", str(root), "log", "--no-walk=unsorted", "--format=%H", "-i", "-G", pattern, "--stdin", "--"],
            input="\n".join(shard) + "\n",
            capture_output=True,
            text=True,
            errors="replace",
            timeout=180,
            check=True,
        )
        return res.stdout.split()

    if workers == 1:
        hit_set = set(_find_candidates(shards[0]))
    else:
        pool = concurrent.futures.ThreadPoolExecutor(max_workers=workers)
        interrupted = False
        try:
            hit_set = {c for batch in pool.map(_find_candidates, shards) for c in batch}
        except KeyboardInterrupt:
            interrupted = True
            raise
        finally:
            pool.shutdown(wait=not interrupted, cancel_futures=True)
    # Preserve `rev-list --all` order deterministically.
    commits = [c for c in all_commits if c in hit_set]
    if not commits:
        return []

    def _scan_commit(commit: str) -> list[tuple[str, str]]:
        diff = subprocess.check_output(
            ["git", "-C", str(root), "show", "--format=", "--unified=0", commit, "--"],
            text=True,
            errors="replace",
            timeout=120,
        )
        hits: list[tuple[str, str]] = []
        for line in diff.splitlines():
            if not line.startswith("+") or line.startswith("+++"):
                continue
            for hit in history_line_hits(line[1:], terms):
                hits.append((commit, hit))
        return hits

    if len(commits) == 1:
        return _scan_commit(commits[0])
    scan_pool = concurrent.futures.ThreadPoolExecutor(max_workers=max(1, min(8, os.cpu_count() or 4, len(commits))))
    scan_interrupted = False
    try:
        return [item for batch in scan_pool.map(_scan_commit, commits) for item in batch]
    except KeyboardInterrupt:
        scan_interrupted = True
        raise
    finally:
        scan_pool.shutdown(wait=not scan_interrupted, cancel_futures=True)


def load_baseline(path: Path | None) -> set[tuple[str, str]]:
    """Accepted (commit, hit) pairs; a row never contains the term itself."""
    rows: set[tuple[str, str]] = set()
    if not path or not path.exists():
        return rows
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        parts = [cell.strip() for cell in line.split("\t")]
        if len(parts) < 2:
            continue
        rows.add((parts[0], parts[1]))
    return rows


def selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "sample.txt"
        sample = "pass" + "word = hunter2\n" + "AA" + ":BB:CC:DD:EE:FF\nforbidden-term\n"
        p.write_text(sample, encoding="utf-8")
        hits = scan_file(p, ["forbidden-term"])
        kinds = {h for _, hs in hits for h in hs}
        if "credential-assignment" not in kinds or "mac-address" not in kinds or "term-1" not in kinds:
            print("leak_check selftest: FAIL", kinds)
            return 1
    print("leak_check selftest: OK")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--terms-file", default="_local/leak_terms.txt", help="optional private terms file (not committed)")
    ap.add_argument("--require-terms", action="store_true",
                    help="fail closed if the private terms file is absent or empty")
    ap.add_argument("--allow-no-terms", action="store_true",
                    help="accepted for compatibility; generic and public-structure checks always run without a terms file")
    ap.add_argument("--history", action="store_true",
                    help="also scan every commit's added lines for private terms and "
                         "private keys; needs full history (fails closed on a shallow clone)")
    ap.add_argument("--history-baseline", default=str(HISTORY_BASELINE),
                    help="reviewed, accepted history hits (commit and hashed term only)")
    ap.add_argument(
        "--tracked-only",
        action="store_true",
        help="scan git-tracked files only (what a clean CI checkout holds)",
    )
    ap.add_argument("--selftest", action="store_true", help="run internal self-test")
    ap.add_argument("--quiet", action="store_true", help="only print failures")
    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()
    terms_path = Path(args.terms_file)
    if not terms_path.is_absolute():
        terms_path = ROOT / terms_path
    terms = load_terms(terms_path)
    if not terms and args.require_terms and not args.allow_no_terms:
        print(f"FAIL leak_check: no terms file at {terms_path} (--require-terms)")
        return 1
    findings = []
    scan_paths = [p for p in files(tracked_only=args.tracked_only)
                  if p.suffix.lower() not in SKIP_EXT and p.is_file()]
    if scan_paths:
        def _scan(p: Path) -> tuple[Path, list[tuple[int, list[str]]]]:
            return p, scan_file(p, terms, root=ROOT)

        workers = max(1, min(8, os.cpu_count() or 4, len(scan_paths)))
        pool = concurrent.futures.ThreadPoolExecutor(max_workers=workers)
        interrupted = False
        try:
            for path, file_hits in pool.map(_scan, scan_paths):
                for line, hits in file_hits:
                    findings.append(f"{path.relative_to(ROOT)}:{line}: {','.join(hits)}")
        except KeyboardInterrupt:
            interrupted = True
            raise
        finally:
            pool.shutdown(wait=not interrupted, cancel_futures=True)
    if args.history:
        if is_shallow(ROOT):
            # A shallow clone has no history to judge; passing would be the
            # gate claiming coverage it does not have.
            print(
                "FAIL leak_check: this is a shallow clone, so a history scan "
                "would prove nothing. Fetch the full history "
                "(actions/checkout fetch-depth: 0)."
            )
            return 1
        try:
            found = history_findings(ROOT, terms)
        except (OSError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
            # Never print exc.cmd, which carries the -G private-terms pattern.
            detail = (getattr(exc, "stderr", None) or "").strip() if isinstance(exc, subprocess.CalledProcessError) else ""
            if isinstance(exc, subprocess.CalledProcessError):
                msg = f"git exited {exc.returncode}" + (f": {detail.splitlines()[-1]}" if detail else "")
            elif isinstance(exc, subprocess.TimeoutExpired):
                msg = f"git timed out after {exc.timeout}s"
            else:
                msg = str(exc)
            print(f"FAIL leak_check: history scan failed: {msg}")
            return 1
        baseline_path = Path(args.history_baseline)
        if not baseline_path.is_absolute():
            baseline_path = ROOT / baseline_path
        baseline = load_baseline(baseline_path)
        accepted = [hit for hit in found if hit in baseline]
        for commit, hit in found:
            if (commit, hit) not in baseline:
                findings.append(f"history:{commit[:12]}: {hit}")
        if accepted:
            print(
                "WARN leak_check: %d historical hit(s) accepted by %s - a purge is a "
                "history rewrite, so the exposure is recorded there, not forgotten"
                % (len(accepted), baseline_path.relative_to(ROOT))
            )
        if terms:
            for commit, hit in sorted(baseline - set(found)):
                print(
                    "WARN leak_check: baseline row %s %s matches nothing - delete it"
                    % (commit[:12], hit)
                )
    if findings:
        for finding in findings:
            print(f"ERROR {finding}")
        print(f"leak_check: FAIL ({len(findings)} findings)")
        return 1
    if not args.quiet:
        print(f"leak_check: OK ({len(terms)} private terms, generic patterns)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
