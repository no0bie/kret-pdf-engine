#!/usr/bin/env python3
"""Fetch and verify the local PDF benchmark corpora from category manifests.

A manifest is bench/manuals/<category>.json: a JSON list of objects with
    {"filename": "<basename>.pdf", "url": "https://...", "sha256": "<hex>",
     "pages": <int>, "title": "..."}

The corpus lives outside the project (never committed).  For every manifest in
the manuals directory this script makes sure corpus/<category>/<filename> exists
and is byte-identical to the manifest's sha256:

  * cached file with matching hash          -> "cached"   (no network request)
  * cached file with different hash         -> "drift"; with network access it
                                               is re-downloaded to a temp file
                                               and only replaced if the fresh
                                               download matches ("repaired"),
                                               otherwise it is left untouched
                                               and reported ("drifted")
  * missing file, network allowed           -> downloaded to a temp file, hashed
                                               while streaming, renamed into
                                               place only on an exact match
                                               ("fetched"); anything else is
                                               discarded ("hash-mismatch")
  * --offline / --verify                    -> no network at all; only checks
                                               what is already on disk

Pages are re-checked with pdfinfo when it is installed and the entry has an
integer "pages" value (disable with --no-page-check).

Exit status is 0 only when every manifest entry ends up present with the
expected sha256 (and pages), otherwise 1.

Examples:
    fetch.py --corpus /tmp/kret-no0bie/.../corpus
    fetch.py --corpus /tmp/kret-no0bie/.../corpus --offline --verify
    fetch.py --corpus /tmp/scratch-corpus --categories electronics
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from dataclasses import dataclass
from pathlib import Path

MANIFEST_KEYS = ("filename", "url", "sha256", "pages", "title")
SHA_RE = re.compile(r"^[0-9a-f]{64}$")

DEFAULT_UA = "Wget/1.21.4"  # accepted by every source host, incl. analog.com
CHUNK = 64 * 1024
OK_STATUSES = {"cached", "fetched", "repaired"}
_last_request = [0.0]  # monotonic time of the last network attempt


class EntryError(Exception):
    """Invalid manifest entry."""


@dataclass
class Entry:
    category: str
    filename: str
    url: str
    sha256: str
    pages: int | None
    title: str


@dataclass
class Result:
    entry: Entry
    status: str
    detail: str = ""
    wrote: bool = False
    sample: str = ""


@dataclass
class Totals:
    files: int = 0
    ok: int = 0
    fetched: int = 0
    cached: int = 0
    repaired: int = 0
    drift: int = 0
    failed: int = 0
    network_requests: int = 0


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def safe_basename(name: object) -> bool:
    if not isinstance(name, str) or not name or name != os.path.basename(name):
        return False
    if name in (".", "..") or "/" in name or "\\" in name or "\x00" in name:
        return False
    return name.lower().endswith(".pdf")


def load_manifest(path: Path, category: str) -> tuple[list[Entry], list[str]]:
    """Return (entries, problems). Problems are manifest-level errors."""
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return [], [f"{path.name}: cannot read manifest: {exc}"]
    if not isinstance(data, list):
        return [], [f"{path.name}: manifest is not a JSON list"]
    entries: list[Entry] = []
    problems: list[str] = []
    seen: set[str] = set()
    for i, item in enumerate(data):
        where = f"{path.name}[{i}]"
        if not isinstance(item, dict):
            problems.append(f"{where}: not an object")
            continue
        missing = [k for k in MANIFEST_KEYS if k not in item]
        if missing:
            problems.append(f"{where}: missing keys {', '.join(missing)}")
            continue
        filename, url, sha = item["filename"], item["url"], item["sha256"]
        pages, title = item["pages"], item["title"]
        if not safe_basename(filename):
            problems.append(f"{where}: filename must be a plain .pdf basename: {filename!r}")
            continue
        if not (isinstance(url, str) and url.startswith(("https://", "http://"))):
            problems.append(f"{where}: url is not http(s): {url!r}")
            continue
        if not (isinstance(sha, str) and SHA_RE.match(sha)):
            problems.append(f"{where}: sha256 is not 64 lowercase hex chars: {sha!r}")
            continue
        if pages is not None and (isinstance(pages, bool) or not isinstance(pages, int) or pages < 1):
            problems.append(f"{where}: pages must be a positive integer: {pages!r}")
            continue
        if not isinstance(title, str):
            problems.append(f"{where}: title must be a string")
            continue
        if filename in seen:
            problems.append(f"{where}: duplicate filename {filename}")
            continue
        seen.add(filename)
        entries.append(Entry(category, filename, url, sha, pages, title))
    return entries, problems


def pdf_pages(path: Path) -> int | None:
    """Page count from pdfinfo, or None if pdfinfo is not installed."""
    exe = shutil.which("pdfinfo")
    if not exe:
        return None
    try:
        proc = subprocess.run(
            [exe, str(path)], capture_output=True, text=True, timeout=60
        )
    except (OSError, subprocess.SubprocessError):
        return -1
    if proc.returncode != 0:
        return -1
    m = re.search(r"^Pages:\s+(\d+)\s*$", proc.stdout, re.M)
    return int(m.group(1)) if m else -1


def check_pdf(path: Path, expected_pages: int | None, check_pages: bool) -> str | None:
    """Return an error string, or None when the file looks acceptable."""
    try:
        with path.open("rb") as fh:
            head = fh.read(5)
    except OSError as exc:
        return f"unreadable: {exc}"
    if head[:4] != b"%PDF":
        return "not a PDF (missing %PDF header)"
    if not check_pages or expected_pages is None:
        return None
    pages = pdf_pages(path)
    if pages is None:
        return None  # pdfinfo absent: hash match is the acceptance criterion
    if pages < 0:
        return "pdfinfo cannot parse the file"
    if pages != expected_pages:
        return f"pages {pages} != manifest {expected_pages}"
    return None


def download(url: str, dest_tmp: Path, sha_expected: str, *, timeout: float,
             max_bytes: int, user_agent: str) -> tuple[bool, str]:
    """Stream url into dest_tmp; keep it only if its sha256 matches.

    Returns (accepted, detail).  dest_tmp is removed on any failure.
    """
    req = urllib.request.Request(
        url,
        headers={
            "User-Agent": user_agent,
            "Accept": "application/pdf,*/*;q=0.8",
            "Accept-Language": "en-US,en;q=0.9",
        },
    )
    deadline = time.monotonic() + timeout
    h = hashlib.sha256()
    total = 0
    try:
        with urllib.request.urlopen(req, timeout=min(timeout, 60.0)) as resp:
            status = getattr(resp, "status", 200)
            ctype = resp.headers.get("Content-Type", "")
            length = resp.headers.get("Content-Length")
            if status != 200:
                return False, f"HTTP {status}"
            if length and length.isdigit() and int(length) > max_bytes:
                return False, f"Content-Length {length} exceeds cap {max_bytes}"
            with dest_tmp.open("wb") as out:
                while True:
                    if time.monotonic() > deadline:
                        raise TimeoutError(f"exceeded {timeout:.0f} s total budget")
                    block = resp.read(CHUNK)
                    if not block:
                        break
                    total += len(block)
                    if total > max_bytes:
                        raise ValueError(f"body exceeds cap {max_bytes} bytes")
                    h.update(block)
                    out.write(block)
        if total == 0:
            return False, f"empty body (HTTP {status}, {ctype or 'no content-type'})"
        digest = h.hexdigest()
        if digest != sha_expected:
            return False, f"sha256-mismatch got {digest} after {total} bytes ({ctype})"
        with dest_tmp.open("rb") as fh:
            if fh.read(4) != b"%PDF":
                return False, f"downloaded {total} bytes but not a PDF ({ctype})"
        return True, f"downloaded {total} bytes"
    except (urllib.error.HTTPError, urllib.error.URLError, TimeoutError, ValueError,
            OSError, EOFError) as exc:
        return False, f"{type(exc).__name__}: {exc}"
    # On success the caller renames dest_tmp; on any failure the caller unlinks it.


def polite_pause(args) -> None:
    """Keep at least args.delay seconds between the end of one request and the
    start of the next, across the whole run (single-threaded, no bursts)."""
    now = time.monotonic()
    if _last_request[0]:
        wait = _last_request[0] + args.delay - now
        if wait > 0:
            time.sleep(wait)
    _last_request[0] = time.monotonic()


def unique_tmp(dest_dir: Path, filename: str) -> Path:
    fd, name = tempfile.mkstemp(prefix=f".{filename}.", suffix=".part", dir=dest_dir)
    os.close(fd)
    return Path(name)


def process(entry: Entry, corpus: Path, *, offline: bool, args, totals: Totals) -> Result:
    dest_dir = corpus / entry.category
    dest = dest_dir / entry.filename
    totals.files += 1

    def note(r: Result) -> Result:
        return r

    # 1. Cache
    if dest.exists():
        if not dest.is_file():
            return note(Result(entry, "failed", "cache path exists but is not a regular file"))
        actual = sha256_file(dest)
        if actual == entry.sha256:
            problem = check_pdf(dest, entry.pages, args.check_pages)
            if problem:
                return note(Result(entry, "failed", f"hash ok but {problem}"))
            return note(Result(entry, "cached"))
        drift = f"cached sha256 {actual[:16]}... != manifest {entry.sha256[:16]}..."
        if offline:
            return note(Result(entry, "drift", drift + " (offline: not repaired)"))
        # Repair attempt below.
        return note(repair(entry, dest_dir, dest, drift, args, totals))

    # 2. Missing
    if offline:
        return note(Result(entry, "missing", "not in corpus (offline: no download)"))
    return note(fetch_new(entry, dest_dir, dest, args, totals))


def fetch_new(entry: Entry, dest_dir: Path, dest: Path, args, totals: Totals) -> Result:
    dest_dir.mkdir(parents=True, exist_ok=True)
    tmp = unique_tmp(dest_dir, entry.filename)
    try:
        for attempt in range(args.retries + 1):
            if attempt:
                time.sleep(args.retry_delay)
            polite_pause(args)
            totals.network_requests += 1
            ok, detail = download(entry.url, tmp, entry.sha256, timeout=args.timeout,
                                  max_bytes=args.max_bytes, user_agent=args.user_agent)
            if ok:
                break
            if tmp.exists():
                tmp.unlink()
        else:
            return Result(entry, "hash-mismatch" if "sha256-mismatch" in detail else "failed",
                          detail + " (rejected, nothing stored)")
        problem = check_pdf(tmp, entry.pages, args.check_pages)
        if problem:
            tmp.unlink(missing_ok=True)
            return Result(entry, "failed", f"hash matched but {problem} (rejected)")
        os.replace(tmp, dest)
        return Result(entry, "fetched", detail, wrote=True)
    finally:
        if tmp.exists():
            tmp.unlink(missing_ok=True)


def repair(entry: Entry, dest_dir: Path, dest: Path, drift: str, args, totals: Totals) -> Result:
    tmp = unique_tmp(dest_dir, entry.filename)
    try:
        for attempt in range(args.retries + 1):
            if attempt:
                time.sleep(args.retry_delay)
            polite_pause(args)
            totals.network_requests += 1
            ok, detail = download(entry.url, tmp, entry.sha256, timeout=args.timeout,
                                  max_bytes=args.max_bytes, user_agent=args.user_agent)
            if ok:
                break
            if tmp.exists():
                tmp.unlink()
        else:
            return Result(entry, "drifted", f"{drift}; repair failed: {detail}")
        problem = check_pdf(tmp, entry.pages, args.check_pages)
        if problem:
            return Result(entry, "drifted", f"{drift}; repair rejected: {problem}")
        os.replace(tmp, dest)
        return Result(entry, "repaired", f"{drift}; replaced from source", wrote=True)
    finally:
        if tmp.exists():
            tmp.unlink(missing_ok=True)


def discover(manuals_dir: Path, wanted: list[str] | None) -> list[tuple[str, Path]]:
    if wanted:
        out = []
        for cat in wanted:
            p = manuals_dir / f"{cat}.json"
            if not p.is_file():
                raise SystemExit(f"error: manifest not found: {p}")
            out.append((p.stem, p))
        return out
    return [(p.stem, p) for p in sorted(manuals_dir.glob("*.json"))]


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Fetch/verify benchmark PDF corpora from bench/manuals/<category>.json manifests.",
        epilog="Exit status 0 only if every entry is present with the manifest sha256 (and pages).",
    )
    ap.add_argument("--corpus", required=True, type=Path,
                    help="corpus root; files are written to <corpus>/<category>/<filename>")
    ap.add_argument("--manuals-dir", type=Path, default=Path(__file__).resolve().parent,
                    help="directory holding <category>.json manifests (default: next to fetch.py)")
    ap.add_argument("--categories", nargs="+", metavar="NAME",
                    help="manifest names to consume (default: every *.json in --manuals-dir)")
    ap.add_argument("--offline", "--verify", dest="offline", action="store_true",
                    help="verify on-disk files only; never touch the network")
    ap.add_argument("--no-page-check", dest="check_pages", action="store_false",
                    help="verify sha256 only, do not compare pages with pdfinfo")
    ap.add_argument("--delay", type=float, default=1.5,
                    help="seconds to wait before each network request after the first (default 1.5)")
    ap.add_argument("--retries", type=int, default=1, help="retries per request (default 1)")
    ap.add_argument("--retry-delay", type=float, default=5.0, help="seconds between retries")
    ap.add_argument("--timeout", type=float, default=180.0,
                    help="per-request wall-clock and socket budget in seconds (default 180)")
    ap.add_argument("--max-mb", type=float, default=80.0,
                    help="per-file size cap in MiB; larger bodies are rejected (default 80)")
    ap.add_argument("--user-agent", default=DEFAULT_UA,
                    help=f"HTTP User-Agent (default: {DEFAULT_UA!r}; analog.com only answers this one)")
    ap.add_argument("--report-json", type=Path, help="also write a machine-readable run report here")
    ap.set_defaults(check_pages=True)
    args = ap.parse_args(argv)
    args.max_bytes = int(args.max_mb * 1024 * 1024)

    if args.delay < 0 or args.retries < 0 or args.timeout <= 0 or args.max_bytes <= 0:
        ap.error("delay/retries must be >= 0 and timeout/max-bytes must be positive")
    try:
        manifests = discover(args.manuals_dir, args.categories)
    except SystemExit as exc:
        print(str(exc), file=sys.stderr)
        return 2
    if not manifests:
        print(f"error: no *.json manifests in {args.manuals_dir}", file=sys.stderr)
        return 2

    all_results: list[Result] = []
    manifest_problems: list[str] = []
    ok = True
    network_requests = 0
    for category, path in manifests:
        entries, problems = load_manifest(path, category)
        manifest_problems.extend(problems)
        totals = Totals()
        mode = "offline verify" if args.offline else "fetch+verify"
        print(f"== {category}: {len(entries)} entries from {path} [{mode}]", flush=True)
        for entry in entries:
            result = process(entry, args.corpus, offline=args.offline, args=args, totals=totals)
            all_results.append(result)
            good = result.status in OK_STATUSES
            totals.ok += good
            if result.status == "fetched":
                totals.fetched += 1
            elif result.status == "cached":
                totals.cached += 1
            elif result.status == "repaired":
                totals.repaired += 1
            elif result.status in ("drift", "drifted"):
                totals.drift += 1
            if not good:
                totals.failed += 1
            mark = "ok  " if good else "FAIL"
            line = f"{mark} {result.status:<13} {category}/{entry.filename}"
            if result.detail:
                line += f"  [{result.detail}]"
            print(line, flush=True)
        network_requests += totals.network_requests
        # The totals object counts per-category; carry network use across.
        bad = totals.files - totals.ok
        ok = ok and bad == 0
        print(f"-- {category}: {totals.ok}/{totals.files} ok "
              f"(fetched {totals.fetched}, cached {totals.cached}, repaired {totals.repaired}, "
              f"drift {totals.drift}, failed {totals.failed}; "
              f"{totals.network_requests} network request(s))", flush=True)

    for p in manifest_problems:
        print(f"FAIL manifest: {p}", flush=True)
    if manifest_problems:
        ok = False

    if args.report_json:
        report = {
            "ok": ok,
            "offline": args.offline,
            "corpus": str(args.corpus),
            "manifests": [{"category": c, "path": str(p)} for c, p in manifests],
            "network_requests": network_requests,
            "manifest_problems": manifest_problems,
            "results": [
                {"category": r.entry.category, "filename": r.entry.filename,
                 "url": r.entry.url, "sha256": r.entry.sha256, "status": r.status,
                 "detail": r.detail}
                for r in all_results
            ],
        }
        args.report_json.parent.mkdir(parents=True, exist_ok=True)
        args.report_json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    total = len(all_results)
    good = sum(1 for r in all_results if r.status in OK_STATUSES)
    print(f"== TOTAL: {good}/{total} ok, {network_requests} network request(s), "
          f"mode={'offline' if args.offline else 'online'}: {'PASS' if ok else 'FAIL'}", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
