#!/usr/bin/env python3
"""Verify or (re)fetch the v2 alternate manuals corpus from the local cache.

The v2 corpus is the v1 manifests (bench/manuals/<category>.json, read-only)
with the entries listed in bench/manuals/v2/overlay.json replaced.  The overlay
is explicitly versioned ("schema": "bestpdf-manuals-manifest-overlay/v2",
"version": 2) and pins the sha256 of every v1 manifest it builds on, so an
edited v1 manifest or a stale overlay fails loudly instead of being papered
over.  v1 files are never written by this script.

Cache layout (same as fetch.py): <corpus>/<category>/<filename>.  The default
corpus is bench/manuals/corpus, which is ignored by git; PDFs must never be
staged or committed.

Modes:
  --offline / --verify   no network: hash and page-count every document
  (default)              fetch missing files and repair drifted ones only;
                         files that already match are never re-downloaded

Exit status is 0 only when all 100 documents are present with the v2 sha256
and the expected page count (pdfinfo), otherwise 1.

Examples:
  python3 bench/manuals/v2/fetch_v2.py --offline
  python3 bench/manuals/v2/fetch_v2.py --corpus bench/manuals/corpus --offline --report-json bench/manuals/v2/verification-report.json
  python3 bench/manuals/v2/fetch_v2.py --corpus /path/to/fresh-corpus
  python3 bench/manuals/v2/fetch_v2.py --print-effective
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
MANUALS_DIR = HERE.parent
REPO_ROOT = MANUALS_DIR.parent.parent
DEFAULT_OVERLAY = HERE / "overlay.json"
DEFAULT_CORPUS = MANUALS_DIR / "corpus"
OVERLAY_SCHEMA = "bestpdf-manuals-manifest-overlay/v2"
OVERLAY_VERSION = 2
SHA_RE = re.compile(r"^[0-9a-f]{64}$")
MANIFEST_KEYS = ("filename", "url", "sha256", "pages", "title")

# The download helpers and manifest loader are the v1 ones, imported read-only.
sys.path.insert(0, str(MANUALS_DIR))
import fetch as base_fetch  # noqa: E402


class OverlayError(Exception):
    """Invalid overlay or inconsistent base manifests."""


def file_sha256(path: Path) -> str:
    return base_fetch.sha256_file(path)


def resolve_repo_path(value: str) -> Path:
    path = Path(value)
    return path if path.is_absolute() else REPO_ROOT / path


def _display_path(path: Path) -> str:
    try:
        return str(path.resolve().relative_to(REPO_ROOT.resolve()))
    except ValueError:
        return str(path)


def load_overlay(path: Path) -> dict:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise OverlayError(f"{path}: cannot read overlay: {exc}") from exc
    if not isinstance(data, dict):
        raise OverlayError(f"{path}: overlay is not a JSON object")
    if data.get("schema") != OVERLAY_SCHEMA:
        raise OverlayError(
            f"{path}: schema is {data.get('schema')!r}, expected {OVERLAY_SCHEMA!r}"
        )
    if data.get("version") != OVERLAY_VERSION or isinstance(data.get("version"), bool):
        raise OverlayError(
            f"{path}: version is {data.get('version')!r}, expected {OVERLAY_VERSION}"
        )
    base = data.get("base")
    if not isinstance(base, dict) or base.get("version") != 1:
        raise OverlayError(f"{path}: base.version must be 1")
    manifests = base.get("manifests")
    if not isinstance(manifests, list) or not manifests:
        raise OverlayError(f"{path}: base.manifests must be a non-empty list")
    for i, item in enumerate(manifests):
        where = f"{path}: base.manifests[{i}]"
        if not isinstance(item, dict) or not all(
            isinstance(item.get(k), str) for k in ("category", "path", "sha256")
        ):
            raise OverlayError(f"{where}: needs string category, path and sha256")
        if not SHA_RE.match(item["sha256"]):
            raise OverlayError(f"{where}: sha256 is not 64 lowercase hex chars")
    overrides = data.get("overrides")
    if not isinstance(overrides, list) or not overrides:
        raise OverlayError(f"{path}: overrides must be a non-empty list")
    seen: set[tuple[str, str]] = set()
    for i, item in enumerate(overrides):
        where = f"{path}: overrides[{i}]"
        if not isinstance(item, dict):
            raise OverlayError(f"{where}: not an object")
        category, filename = item.get("category"), item.get("filename")
        if not isinstance(category, str) or not isinstance(filename, str):
            raise OverlayError(f"{where}: category and filename must be strings")
        if (category, filename) in seen:
            raise OverlayError(f"{where}: duplicate override {category}/{filename}")
        seen.add((category, filename))
        sup = item.get("supersedes")
        if not isinstance(sup, dict) or not all(k in sup for k in ("url", "sha256", "pages")):
            raise OverlayError(f"{where}: supersedes needs url, sha256 and pages")
        entry = item.get("entry")
        if not isinstance(entry, dict):
            raise OverlayError(f"{where}: entry is not an object")
        missing = [k for k in MANIFEST_KEYS if k not in entry]
        if missing:
            raise OverlayError(f"{where}: entry missing keys {', '.join(missing)}")
        if entry["filename"] != filename:
            raise OverlayError(f"{where}: entry.filename does not match override filename")
        if not base_fetch.safe_basename(filename):
            raise OverlayError(f"{where}: filename must be a plain .pdf basename")
        if not isinstance(entry["url"], str) or not entry["url"].startswith(("https://", "http://")):
            raise OverlayError(f"{where}: entry.url is not http(s)")
        if not isinstance(entry["sha256"], str) or not SHA_RE.match(entry["sha256"]):
            raise OverlayError(f"{where}: entry.sha256 is not 64 lowercase hex chars")
        pages = entry["pages"]
        if isinstance(pages, bool) or not isinstance(pages, int) or pages < 1:
            raise OverlayError(f"{where}: entry.pages must be a positive integer")
        if not isinstance(entry["title"], str):
            raise OverlayError(f"{where}: entry.title must be a string")
        if entry["sha256"] == sup["sha256"]:
            raise OverlayError(f"{where}: entry.sha256 equals supersedes.sha256")
    return data


def build_effective(overlay: dict) -> tuple[dict[str, list], list[dict]]:
    """Return ({category: [Entry, ...]}, applied overrides) for the v2 corpus."""
    effective: dict[str, list] = {}
    order: dict[str, dict[str, int]] = {}
    for i, pin in enumerate(overlay["base"]["manifests"]):
        category, relpath = pin["category"], pin["path"]
        if category in effective:
            raise OverlayError(f"base.manifests[{i}]: duplicate category {category!r}")
        path = resolve_repo_path(relpath)
        if path.resolve() != (MANUALS_DIR / f"{category}.json").resolve():
            raise OverlayError(
                f"base.manifests[{i}]: {relpath} is not bench/manuals/{category}.json"
            )
        if not path.is_file():
            raise OverlayError(f"base manifest missing: {path}")
        actual = file_sha256(path)
        if actual != pin["sha256"]:
            raise OverlayError(
                f"base manifest {relpath} changed (sha256 {actual[:16]}..., pinned "
                f"{pin['sha256'][:16]}...); v1 manifests must not be edited, create a "
                "new overlay version instead"
            )
        entries, problems = base_fetch.load_manifest(path, category)
        if problems:
            raise OverlayError(f"base manifest {relpath}: " + "; ".join(problems))
        effective[category] = entries
        order[category] = {e.filename: n for n, e in enumerate(entries)}

    applied: list[dict] = []
    for i, ov in enumerate(overlay["overrides"]):
        category, filename = ov["category"], ov["filename"]
        if category not in effective:
            raise OverlayError(
                f"overrides[{i}]: category {category!r} is not in base.manifests"
            )
        entries = effective[category]
        index = next((n for n, e in enumerate(entries) if e.filename == filename), None)
        if index is None:
            raise OverlayError(
                f"overrides[{i}]: {category}/{filename} is not in the v1 manifest"
            )
        old = entries[index]
        sup = ov["supersedes"]
        if old.sha256 != sup["sha256"] or old.url != sup["url"] or old.pages != sup["pages"]:
            raise OverlayError(
                f"overrides[{i}]: {category}/{filename} in the v1 manifest does not match "
                "the overlay's supersedes fields (url, sha256, pages)"
            )
        raw = ov["entry"]
        entries[index] = base_fetch.Entry(
            category, filename, raw["url"], raw["sha256"], raw["pages"], raw["title"]
        )
        applied.append(
            {
                "category": category,
                "filename": filename,
                "v1": {"url": old.url, "sha256": old.sha256, "pages": old.pages},
                "v2": {"url": raw["url"], "sha256": raw["sha256"], "pages": raw["pages"]},
                "reason": ov.get("reason", ""),
            }
        )

    expected = overlay.get("expected_documents")
    total = sum(len(v) for v in effective.values())
    if isinstance(expected, int) and total != expected:
        raise OverlayError(
            f"effective v2 manifest has {total} documents, overlay expects {expected}"
        )
    hashes = [e.sha256 for v in effective.values() for e in v]
    if len(set(hashes)) != len(hashes):
        raise OverlayError("effective v2 manifest declares duplicate sha256 values")

    # Keep the original v1 document order inside each category.
    for cat in effective:
        effective[cat].sort(key=lambda e: order[cat][e.filename])
    return effective, applied


def check_document(path: Path, entry, check_pages: bool) -> dict:
    """Hash and page-count one cached PDF against its effective v2 entry."""
    out = {
        "category": entry.category,
        "filename": entry.filename,
        "path": str(path),
        "url": entry.url,
        "expected_sha256": entry.sha256,
        "actual_sha256": None,
        "sha256_ok": False,
        "expected_pages": entry.pages,
        "actual_pages": None,
        "pages_ok": False,
        "bytes": None,
        "status": "missing",
        "detail": "",
    }
    if not path.exists():
        return out
    if not path.is_file():
        out["status"] = "failed"
        out["detail"] = "cache path exists but is not a regular file"
        return out
    out["bytes"] = path.stat().st_size
    actual = file_sha256(path)
    out["actual_sha256"] = actual
    out["sha256_ok"] = actual == entry.sha256
    if not out["sha256_ok"]:
        out["status"] = "drift"
        out["detail"] = (
            f"sha256 {actual[:16]}... != v2 manifest {entry.sha256[:16]}..."
        )
        return out
    try:
        with path.open("rb") as fh:
            head = fh.read(4)
    except OSError as exc:
        out["status"] = "failed"
        out["detail"] = f"unreadable: {exc}"
        return out
    if head != b"%PDF":
        out["status"] = "failed"
        out["detail"] = "hash ok but not a PDF (missing %PDF header)"
        return out
    if check_pages:
        pages = base_fetch.pdf_pages(path)
        if pages is None:
            out["status"] = "failed"
            out["detail"] = "pdfinfo is not installed; cannot verify page count"
            return out
        if pages < 0:
            out["status"] = "failed"
            out["detail"] = "pdfinfo cannot parse the file"
            return out
        out["actual_pages"] = pages
        out["pages_ok"] = pages == entry.pages
        if not out["pages_ok"]:
            out["status"] = "failed"
            out["detail"] = f"pages {pages} != manifest {entry.pages}"
            return out
    else:
        out["pages_ok"] = True
    out["status"] = "cached"
    return out


def arg_namespace(args) -> argparse.Namespace:
    return argparse.Namespace(
        delay=args.delay, retries=args.retries,
        timeout=args.timeout, max_bytes=args.max_bytes,
        user_agent=args.user_agent,
    )


def download_into(entry, dest_dir: Path, dest: Path, args, totals: dict) -> tuple[bool, str]:
    """Download entry.url to dest via a temp file; keep it only on exact match."""
    dest_dir.mkdir(parents=True, exist_ok=True)
    tmp = base_fetch.unique_tmp(dest_dir, entry.filename)
    net = arg_namespace(args)
    detail = ""
    try:
        for attempt in range(args.retries + 1):
            if attempt:
                time.sleep(args.retry_delay)
            base_fetch.polite_pause(net)
            totals["network_requests"] += 1
            ok, detail = base_fetch.download(
                entry.url, tmp, entry.sha256, timeout=args.timeout,
                max_bytes=args.max_bytes, user_agent=args.user_agent,
            )
            if ok:
                break
            if tmp.exists():
                tmp.unlink()
        else:
            return False, ("sha256-mismatch " if "sha256-mismatch" in detail else "") + detail
        problem = base_fetch.check_pdf(tmp, entry.pages, args.check_pages)
        if problem:
            return False, f"hash matched but {problem}"
        os.replace(tmp, dest)
        return True, detail
    finally:
        if tmp.exists():
            tmp.unlink(missing_ok=True)


def process_entry(entry, corpus: Path, args, totals: dict, check_pages: bool) -> dict:
    dest_dir = corpus / entry.category
    dest = dest_dir / entry.filename
    result = check_document(dest, entry, check_pages)
    if result["status"] == "cached":
        totals["cached"] += 1
        return result
    if args.offline:
        if result["status"] == "drift":
            result["detail"] += " (offline: not repaired)"
        elif result["status"] == "missing":
            result["detail"] = "not in corpus (offline: no download)"
        totals["failed"] += 1
        return result
    was_drift = result["status"] == "drift"
    ok, detail = download_into(entry, dest_dir, dest, args, totals)
    if not ok:
        if was_drift:
            result["status"] = "drifted"
            result["detail"] += f"; repair failed: {detail}"
        else:
            result["status"] = "hash-mismatch" if "sha256-mismatch" in detail else "failed"
            result["detail"] = detail + " (rejected, nothing stored)"
        totals["failed"] += 1
        return result
    fresh = check_document(dest, entry, check_pages)
    if fresh["status"] != "cached":
        fresh["status"] = "failed"
        totals["failed"] += 1
        return fresh
    fresh["status"] = "repaired" if was_drift else "fetched"
    fresh["detail"] = detail
    totals[fresh["status"]] += 1
    return fresh


def print_effective(overlay: dict, effective: dict[str, list]) -> None:
    out = {
        "schema": "bestpdf-manuals-effective-manifest/v2",
        "version": 2,
        "base": overlay["base"],
        "overrides": [
            {"category": ov["category"], "filename": ov["filename"]}
            for ov in overlay["overrides"]
        ],
        "manifests": {
            cat: [
                {"filename": e.filename, "url": e.url, "sha256": e.sha256,
                 "pages": e.pages, "title": e.title}
                for e in entries
            ]
            for cat, entries in effective.items()
        },
    }
    print(json.dumps(out, indent=2, ensure_ascii=False))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Verify or fetch the v2 alternate manuals corpus "
                    "(v1 manifests + bench/manuals/v2/overlay.json).",
        epilog="Exit status 0 only if every v2 document is present with its "
               "manifest sha256 and page count.",
    )
    ap.add_argument("--corpus", type=Path, default=DEFAULT_CORPUS,
                    help=f"corpus root (default: {_display_path(DEFAULT_CORPUS)})")
    ap.add_argument("--overlay", type=Path, default=DEFAULT_OVERLAY,
                    help="v2 overlay JSON (default: bench/manuals/v2/overlay.json)")
    ap.add_argument("--offline", "--verify", dest="offline", action="store_true",
                    help="verify cached files only; never touch the network")
    ap.add_argument("--no-page-check", dest="check_pages", action="store_false",
                    help="verify sha256 only; skip the pdfinfo page-count check")
    ap.add_argument("--print-effective", action="store_true",
                    help="print the effective v2 manifests as JSON and exit")
    ap.add_argument("--report-json", type=Path,
                    help="also write a machine-readable verification report here")
    ap.add_argument("--delay", type=float, default=1.5,
                    help="seconds between network requests (default 1.5)")
    ap.add_argument("--retries", type=int, default=1, help="retries per request (default 1)")
    ap.add_argument("--retry-delay", type=float, default=5.0,
                    help="seconds between retries (default 5)")
    ap.add_argument("--timeout", type=float, default=180.0,
                    help="per-request wall-clock budget in seconds (default 180)")
    ap.add_argument("--max-mb", type=float, default=80.0,
                    help="per-file size cap in MiB (default 80)")
    ap.add_argument("--user-agent", default=base_fetch.DEFAULT_UA,
                    help=f"HTTP User-Agent (default: {base_fetch.DEFAULT_UA!r})")
    ap.set_defaults(check_pages=True)
    args = ap.parse_args(argv)
    args.max_bytes = int(args.max_mb * 1024 * 1024)
    if args.delay < 0 or args.retries < 0 or args.timeout <= 0 or args.max_bytes <= 0:
        ap.error("delay/retries must be >= 0 and timeout/max-mb must be positive")
    args.corpus = args.corpus.resolve()
    overlay_path = args.overlay.resolve()

    try:
        overlay = load_overlay(overlay_path)
        effective, applied = build_effective(overlay)
    except OverlayError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    if args.print_effective:
        print_effective(overlay, effective)
        return 0

    totals = {"files": 0, "ok": 0, "cached": 0, "fetched": 0, "repaired": 0,
              "failed": 0, "network_requests": 0}
    results: list[dict] = []
    mode = "offline verify" if args.offline else "fetch+verify"
    print(f"== manuals-v2: overlay {_display_path(overlay_path)} "
          f"(schema {overlay['schema']}, version {overlay['version']}) [{mode}]", flush=True)
    ok_all = True
    pages_expected_total = 0
    pages_verified_total = 0
    for category, entries in effective.items():
        print(f"-- {category}: {len(entries)} documents", flush=True)
        for entry in entries:
            totals["files"] += 1
            pages_expected_total += entry.pages
            res = process_entry(entry, args.corpus, args, totals, args.check_pages)
            if res["status"] in ("cached", "fetched", "repaired"):
                totals["ok"] += 1
                pages_verified_total += res["actual_pages"] or 0
            else:
                ok_all = False
            res["path"] = _display_path(Path(res["path"]))
            results.append(res)
            line = f"{'ok  ' if res['status'] in ('cached', 'fetched', 'repaired') else 'FAIL'} " \
                   f"{res['status']:<13} {category}/{entry.filename}"
            pages = f" pages {res['actual_pages']}/{res['expected_pages']}"
            if res["detail"] and res["status"] not in ("cached", "fetched", "repaired"):
                line += f"  [{res['detail']}]"
            print(line + pages, flush=True)

    ok = ok_all and all(r["sha256_ok"] and r["pages_ok"] for r in results)
    print(f"== v2 TOTAL: {totals['ok']}/{totals['files']} ok "
          f"(cached {totals['cached']}, fetched {totals['fetched']}, "
          f"repaired {totals['repaired']}, failed {totals['failed']}; "
          f"{totals['network_requests']} network request(s); "
          f"pages {pages_verified_total}/{pages_expected_total}; "
          f"mode={'offline' if args.offline else 'online'}): {'PASS' if ok else 'FAIL'}",
          flush=True)

    if args.report_json:
        report = {
            "schema": "bestpdf-manuals-v2-verification/v2",
            "version": 2,
            "ok": ok,
            "offline": bool(args.offline),
            "checked_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "corpus": _display_path(args.corpus),
            "overlay": {
                "path": _display_path(overlay_path),
                "sha256": file_sha256(overlay_path),
                "schema": overlay["schema"],
                "version": overlay["version"],
                "name": overlay.get("name"),
            },
            "base_manifests": overlay["base"]["manifests"],
            "applied_overrides": applied,
            "summary": {
                "documents": totals["files"],
                "ok": totals["ok"],
                "cached": totals["cached"],
                "fetched": totals["fetched"],
                "repaired": totals["repaired"],
                "failed": totals["failed"],
                "network_requests": totals["network_requests"],
                "pages_expected": pages_expected_total,
                "pages_verified": pages_verified_total,
                "bytes_total": sum(r["bytes"] or 0 for r in results if r["status"] in ("cached", "fetched", "repaired")),
                "unique_sha256": len({r["expected_sha256"] for r in results}),
            },
            "results": results,
        }
        args.report_json.parent.mkdir(parents=True, exist_ok=True)
        args.report_json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
