#!/usr/bin/env python3
"""Independent, read-only audit of the local PDF corpus against category manifests.

A manifest is bench/manuals/<category>.json: a JSON list of objects with
    {"filename": "<basename>.pdf", "url": "https://...", "sha256": "<hex>",
     "pages": <int>, "title": "..."}
For every requested category (default: equipment, electronics, technical) this
script cross-checks <corpus>/<category>/<filename> against the manifest
(presence, SHA-256, page count) and independently measures every PDF in the
corpus directory, listed or not:

  * pdfinfo               encryption status, copy permission, page count
  * pdffonts              embedded / subset / Unicode counts and font types
  * pdfimages -list       image codec counts (the poppler "enc" column)
  * SHA-256               of the actual bytes on disk
  * duplicates            equal SHA-256 within and across categories

Everything is read-only: PDFs are only opened for hashing or passed as an
argument to Poppler's query tools; pdfimages is always called with -list and no
image root, so nothing is extracted.  No network access, no downloads, no git.
Every Poppler subprocess is time-bounded by --timeout (seconds, per call) and
is killed with its process group if it overruns.

Exit status:
  0  every requested category is clean (manifest ok, every entry present with
     matching SHA-256 and page count, every corpus PDF listed, every Poppler
     call succeeded, no duplicate SHA-256 groups)
  1  audit ran but coverage or integrity is not clean
  2  usage/setup error (bad arguments, corpus directory or Poppler tool missing,
     JSON report could not be written)

Examples:
    python3 bench/manuals/audit.py --corpus /path/to/corpus
    python3 bench/manuals/audit.py --corpus /path/to/corpus --json - | jq .summary
    python3 bench/manuals/audit.py --corpus /path/to/corpus --categories equipment,electronics \\
        --timeout 90 --jobs 8 --json /tmp/corpus-audit.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Sequence

SCHEMA = "bestpdf-manual-audit/1"
KNOWN_CATEGORIES = ("equipment", "electronics", "technical")
MANIFEST_KEYS = ("filename", "url", "sha256", "pages", "title")
SHA_RE = re.compile(r"^[0-9a-f]{64}$")
TOOLS = ("pdfinfo", "pdffonts", "pdfimages")
# Per tool call.  pdfimages -list on the large scanned historical manuals takes
# 70-140 s on this machine (measured 2026-12-18, 8 workers), so 60 s is too
# short for a complete audit.  Override with --timeout for a quicker pass.
DEFAULT_TIMEOUT_S = 300.0
DEFAULT_JOBS = 4
MAX_STDERR = 2000
HASH_CHUNK = 1024 * 1024

# Codec names reported by poppler's pdfimages -list "enc" column, in the order
# used for text output.  "image" is poppler's label for raw/Flate image data;
# any other codec poppler reports is still counted under its own name.
CODEC_ORDER = ("jpeg", "jpx", "jbig2", "ccitt", "image")
# Type labels printed by Poppler's pdffonts (26.12), longest first so that
# "CID TrueType (OT)" is not mistaken for a shorter suffix.  The OT variants
# for plain TrueType / CID Type 0 are included for other Poppler builds.
FONT_TYPE_SUFFIXES = (
    "CID TrueType (OT)",
    "CID Type 0C (OT)",
    "CID Type 0 (OT)",
    "CID TrueType",
    "CID Type 0C",
    "CID Type 0",
    "TrueType (OT)",
    "TrueType",
    "Type 1C (OT)",
    "Type 1C",
    "Type 1",
    "Type 3",
    "unknown",
)


# --------------------------------------------------------------------------- #
# Data holders
# --------------------------------------------------------------------------- #

@dataclass(frozen=True)
class ManifestEntry:
    category: str
    filename: str
    url: str
    sha256: str
    pages: int | None
    title: str


@dataclass
class ToolRun:
    """Result of one time-bounded subprocess call."""

    status: str  # "ok" | "timeout" | "error" | "not-found"
    returncode: int | None
    stdout: str
    stderr: str
    elapsed_s: float
    error: str | None


# --------------------------------------------------------------------------- #
# Time-bounded subprocesses
# --------------------------------------------------------------------------- #

def _elapsed(start: float) -> float:
    return round(time.monotonic() - start, 3)


def _decode(data: bytes | None) -> str:
    return (data or b"").decode("utf-8", "replace")


def _clip(text: str, limit: int = MAX_STDERR) -> str:
    if len(text) <= limit:
        return text
    return text[:limit] + f"... [{len(text) - limit} more characters]"


def _kill_process_group(proc: subprocess.Popen) -> None:
    """Kill the child and anything it spawned; never let cleanup hang."""
    try:
        if os.name == "posix":
            os.killpg(proc.pid, signal.SIGKILL)
        else:
            proc.kill()
    except (ProcessLookupError, PermissionError, OSError):
        try:
            proc.kill()
        except OSError:
            pass


def run_bounded(cmd: Sequence[str], *, timeout: float, label: str) -> ToolRun:
    """Run cmd without a shell, with a hard wall-clock timeout.

    stdout/stderr are captured via pipes (a PDF path is never interpreted by a
    shell).  On timeout the whole process group is killed, then reaped with a
    bounded grace period so a stuck child cannot block the audit.
    """
    start = time.monotonic()
    try:
        proc = subprocess.Popen(
            list(cmd),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            start_new_session=(os.name == "posix"),
        )
    except FileNotFoundError:
        return ToolRun("not-found", None, "", "", _elapsed(start), f"{label} executable not found: {cmd[0]}")
    except OSError as exc:
        return ToolRun("error", None, "", "", _elapsed(start), f"{label} could not start: {exc}")

    try:
        out_b, err_b = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        _kill_process_group(proc)
        try:
            out_b, err_b = proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            for stream in (proc.stdout, proc.stderr):
                if stream is not None:
                    try:
                        stream.close()
                    except OSError:
                        pass
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
            out_b, err_b = b"", b""
        return ToolRun(
            "timeout", proc.returncode, _decode(out_b), _decode(err_b), _elapsed(start),
            f"{label} timed out after {timeout:g}s",
        )

    out, err, elapsed = _decode(out_b), _decode(err_b), _elapsed(start)
    if proc.returncode != 0:
        first = next((ln.strip() for ln in (err + "\n" + out).splitlines() if ln.strip()), "")
        msg = f"{label} exited with status {proc.returncode}"
        if first:
            msg += f": {first[:300]}"
        return ToolRun("error", proc.returncode, out, err, elapsed, msg)
    return ToolRun("ok", 0, out, err, elapsed, None)


def probe_tool_version(exe: str, timeout: float) -> str | None:
    """First line of `<tool> -v` (bounded), used only for the report header."""
    run = run_bounded([exe, "-v"], timeout=min(timeout, 10.0), label=f"{Path(exe).name} -v")
    for stream in (run.stdout, run.stderr):
        for line in stream.splitlines():
            if line.strip():
                return line.strip()
    return None


# --------------------------------------------------------------------------- #
# Hashing
# --------------------------------------------------------------------------- #

def hash_file(path: Path) -> tuple[str, int, bool]:
    """Return (sha256 hex, bytes read, starts with %PDF).  Read-only."""
    digest = hashlib.sha256()
    size = 0
    head = b""
    with path.open("rb") as fh:
        while True:
            block = fh.read(HASH_CHUNK)
            if not block:
                break
            if not head:
                head = block[:8]
            digest.update(block)
            size += len(block)
    return digest.hexdigest(), size, head.startswith(b"%PDF")


# --------------------------------------------------------------------------- #
# Manifest loading and validation
# --------------------------------------------------------------------------- #

def _safe_pdf_basename(name: object) -> bool:
    if not isinstance(name, str) or not name or name != os.path.basename(name):
        return False
    if name in (".", "..") or "/" in name or "\\" in name or "\x00" in name:
        return False
    return name.lower().endswith(".pdf")


def _entry_error(filename: object, url: object, sha: object, pages: object, title: object) -> str | None:
    if not _safe_pdf_basename(filename):
        return f"filename must be a plain .pdf basename: {filename!r}"
    if not (isinstance(url, str) and url.startswith(("https://", "http://"))):
        return f"url is not http(s): {url!r}"
    if not (isinstance(sha, str) and SHA_RE.match(sha)):
        return f"sha256 is not 64 lowercase hex chars: {sha!r}"
    if pages is not None and (isinstance(pages, bool) or not isinstance(pages, int) or pages < 1):
        return f"pages must be a positive integer: {pages!r}"
    if not isinstance(title, str):
        return "title must be a string"
    return None


def load_manifest(path: Path, category: str) -> tuple[list[ManifestEntry], dict[str, Any]]:
    """Validate one category manifest.  Never raises for bad manifest content."""
    info: dict[str, Any] = {
        "path": str(path),
        "present": False,
        "status": "missing",
        "raw_entries": None,
        "valid_entries": 0,
        "problems": [],
        "duplicate_filenames": [],
        "duplicate_sha256": [],
    }
    if not path.is_file():
        return [], info
    info["present"] = True
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except OSError as exc:
        info["status"] = "unreadable"
        info["error"] = f"cannot read manifest: {exc}"
        return [], info
    except json.JSONDecodeError as exc:
        info["status"] = "invalid-json"
        info["error"] = f"invalid JSON: {exc}"
        return [], info
    if not isinstance(data, list):
        info["status"] = "not-list"
        info["error"] = "manifest is not a JSON list"
        return [], info

    info["raw_entries"] = len(data)
    entries: list[ManifestEntry] = []
    problems: list[str] = []
    seen: set[str] = set()
    dup_filenames: list[str] = []

    for i, item in enumerate(data):
        where = f"{path.name}[{i}]"
        if not isinstance(item, dict):
            problems.append(f"{where}: not an object")
            continue
        missing = [k for k in MANIFEST_KEYS if k not in item]
        if missing:
            problems.append(f"{where}: missing keys {', '.join(missing)}")
            continue
        filename, url, sha, pages, title = (item[k] for k in MANIFEST_KEYS)
        err = _entry_error(filename, url, sha, pages, title)
        if err:
            problems.append(f"{where}: {err}")
            continue
        if filename in seen:
            problems.append(f"{where}: duplicate filename {filename}")
            if filename not in dup_filenames:
                dup_filenames.append(filename)
            continue
        seen.add(filename)
        entries.append(ManifestEntry(category, filename, url, sha, pages, title))

    by_sha: dict[str, list[str]] = defaultdict(list)
    for entry in entries:
        by_sha[entry.sha256].append(entry.filename)
    duplicate_sha256: list[dict[str, Any]] = []
    for sha, names in by_sha.items():
        if len(names) > 1:
            duplicate_sha256.append({"sha256": sha, "filenames": names})
            problems.append(f"{path.name}: duplicate sha256 {sha[:12]}... shared by {', '.join(names)}")

    info["valid_entries"] = len(entries)
    info["problems"] = problems
    info["duplicate_filenames"] = dup_filenames
    info["duplicate_sha256"] = duplicate_sha256
    info["status"] = "ok" if not problems else "has-problems"
    return entries, info


# --------------------------------------------------------------------------- #
# Poppler output parsing
# --------------------------------------------------------------------------- #

def _first_int(value: str | None) -> int | None:
    if value is None:
        return None
    m = re.match(r"^\s*(-?\d+)\b", value)
    return int(m.group(1)) if m else None


def _yesno(value: str | None) -> bool | None:
    if value is None:
        return None
    text = value.strip().lower()
    if text == "yes":
        return True
    if text == "no":
        return False
    return None


def parse_pdfinfo(stdout: str) -> dict[str, str]:
    """Parse pdfinfo's `Key: value` lines; the first occurrence wins."""
    fields: dict[str, str] = {}
    for line in stdout.splitlines():
        m = re.match(r"^([^:]+?):\s*(.*)$", line)
        if m:
            key = m.group(1).strip()
            if key not in fields:
                fields[key] = m.group(2).strip()
    return fields


def _empty_permissions() -> dict[str, str | None]:
    return {"print": None, "copy": None, "change": None, "add_notes": None, "algorithm": None}


def parse_encryption(raw: str | None) -> dict[str, Any]:
    """Interpret pdfinfo's `Encrypted:` value.

    Unencrypted: "no" -> copy allowed (unrestricted).
    Encrypted:   "yes (print:no copy:no change:no addNotes:no algorithm:RC4)".
    """
    result: dict[str, Any] = {"encrypted": None, "permissions": _empty_permissions(),
                              "copy_permission": "unknown"}
    if raw is None:
        return result
    low = raw.strip().lower()
    if low.startswith("no"):
        result["encrypted"] = False
        result["copy_permission"] = "yes"
        return result
    if not low.startswith("yes"):
        return result
    result["encrypted"] = True
    tokens: dict[str, str] = {}
    for key, value in re.findall(r"([A-Za-z][A-Za-z0-9_-]*)\s*:\s*([^\s)]+)", raw):
        tokens[key.lower()] = value.lower()
    result["permissions"] = {
        "print": tokens.get("print"),
        "copy": tokens.get("copy"),
        "change": tokens.get("change"),
        "add_notes": tokens.get("addnotes"),
        "algorithm": tokens.get("algorithm"),
    }
    copy = tokens.get("copy")
    result["copy_permission"] = copy if copy in ("yes", "no") else "unknown"
    return result


_PASSWORD_RE = re.compile(
    r"incorrect password|password required|requires a password|encrypted and requires|bad password",
    re.IGNORECASE,
)


def summarize_pdfinfo(run: ToolRun) -> dict[str, Any]:
    res: dict[str, Any] = {
        "status": run.status,
        "ok": False,
        "returncode": run.returncode,
        "elapsed_s": run.elapsed_s,
        "error": run.error,
        "stderr": _clip(run.stderr.strip()),
        "pages": None,
        "pdf_version": None,
        "page_size": None,
        "tagged": None,
        "javascript": None,
        "encrypted": None,
        "encryption_raw": None,
        "encryption_status": "unknown",
        "permissions": _empty_permissions(),
        "copy_permission": "unknown",
        "copy_restricted": None,
        "password_required": False,
    }

    if run.status != "ok":
        if run.status == "error" and _PASSWORD_RE.search(run.stderr + "\n" + run.stdout):
            res["status"] = "password-required"
            res["password_required"] = True
            res["encryption_status"] = "password-required"
        return res

    fields = parse_pdfinfo(run.stdout)
    pages = _first_int(fields.get("Pages"))
    encryption_raw = fields.get("Encrypted")
    enc = parse_encryption(encryption_raw)

    res["pages"] = pages
    res["pdf_version"] = fields.get("PDF version")
    res["page_size"] = fields.get("Page size")
    res["tagged"] = _yesno(fields.get("Tagged"))
    res["javascript"] = _yesno(fields.get("JavaScript"))
    res["encryption_raw"] = encryption_raw
    res["encrypted"] = enc["encrypted"]
    res["permissions"] = enc["permissions"]
    res["copy_permission"] = enc["copy_permission"]
    if enc["encrypted"] is False:
        res["encryption_status"] = "not-encrypted"
        res["copy_permission"] = "yes"
        res["copy_restricted"] = False
    elif enc["encrypted"] is True:
        res["encryption_status"] = "encrypted"
        res["copy_restricted"] = {"yes": False, "no": True}.get(enc["copy_permission"])

    if pages is None:
        res["status"] = "parse-error"
        res["error"] = "pdfinfo output has no Pages field"
        res["ok"] = False
    else:
        res["ok"] = True
    return res


_FONT_HEADER_RE = re.compile(r"^\s*name\s+type\s+encoding\s+emb\s+sub\s+uni\s+object ID\s*$")
_FONT_ROW_RE = re.compile(
    r"^(?P<left>.+?)\s+(?P<emb>yes|no)\s+(?P<sub>yes|no)\s+(?P<uni>yes|no)\s+"
    r"(?P<obj>\[none\]|-?\d+\s+\d+)\s*$"
)


def _split_font_left(left: str) -> tuple[str, str, str] | None:
    """Split 'name type encoding' where type and name can contain spaces."""
    m = re.match(r"^(?P<name_type>.+)\s+(?P<encoding>\S+)$", left.strip())
    if not m:
        return None
    name_type, encoding = m.group("name_type").strip(), m.group("encoding")
    for ftype in FONT_TYPE_SUFFIXES:
        if name_type == ftype:
            return "", ftype, encoding
        suffix = " " + ftype
        if name_type.endswith(suffix) and len(name_type) > len(suffix):
            return name_type[: -len(suffix)].strip(), ftype, encoding
    return None


def parse_pdffonts(stdout: str) -> tuple[list[dict[str, str]] | None, list[str], str | None]:
    """Return (rows, unparsed_lines, error).  Rows are None when no header."""
    lines = stdout.splitlines()
    header_seen = False
    rows: list[dict[str, str]] = []
    unparsed: list[str] = []
    for line in lines:
        if not header_seen:
            if _FONT_HEADER_RE.match(line):
                header_seen = True
            continue
        stripped = line.strip()
        if not stripped or set(stripped) <= {"-", " "}:
            continue
        m = _FONT_ROW_RE.match(line.rstrip())
        if not m:
            unparsed.append(stripped)
            continue
        left = _split_font_left(m.group("left"))
        if left is None:
            unparsed.append(stripped)
            continue
        name, ftype, encoding = left
        rows.append({
            "name": name or "[none]",
            "type": ftype,
            "encoding": encoding,
            "emb": m.group("emb"),
            "sub": m.group("sub"),
            "uni": m.group("uni"),
        })
    if not header_seen:
        return None, unparsed, "pdffonts output has no table header"
    if unparsed and not rows:
        return None, unparsed, f"no pdffonts row could be parsed ({len(unparsed)} unparsed)"
    return rows, unparsed, None


def summarize_pdffonts(run: ToolRun) -> dict[str, Any]:
    res: dict[str, Any] = {
        "status": run.status,
        "ok": False,
        "returncode": run.returncode,
        "elapsed_s": run.elapsed_s,
        "error": run.error,
        "stderr": _clip(run.stderr.strip()),
        "total": None,
        "embedded": None,
        "subset": None,
        "unicode": None,
        "types": None,
        "not_embedded": None,
        "unparsed_rows": 0,
    }
    if run.status != "ok":
        return res

    rows, unparsed, error = parse_pdffonts(run.stdout)
    res["unparsed_rows"] = len(unparsed)
    if error is not None or rows is None:
        res["status"] = "parse-error"
        res["error"] = error
        return res

    counts = {key: Counter(row[key] for row in rows) for key in ("emb", "sub", "uni")}
    types = Counter(row["type"] for row in rows)
    res["total"] = len(rows)
    res["embedded"] = {"yes": counts["emb"].get("yes", 0), "no": counts["emb"].get("no", 0)}
    res["subset"] = {"yes": counts["sub"].get("yes", 0), "no": counts["sub"].get("no", 0)}
    res["unicode"] = {"yes": counts["uni"].get("yes", 0), "no": counts["uni"].get("no", 0)}
    res["types"] = dict(sorted(types.items()))
    res["not_embedded"] = sorted({row["name"] for row in rows if row["emb"] == "no"})
    res["unparsed_rows"] = len(unparsed)
    if unparsed:
        res["status"] = "parse-error"
        res["error"] = (
            f"could not parse {len(unparsed)} pdffonts row(s); first: {unparsed[0][:200]!r}"
        )
        return res
    res["status"] = "ok"
    res["ok"] = True
    return res


_IMAGES_HEADER_RE = re.compile(
    r"^\s*page\s+num\s+type\s+width\s+height\s+color\s+comp\s+bpc\s+enc\s+interp\s+"
    r"object ID\s+x-ppi\s+y-ppi\s+size\s+ratio\s*$"
)


def parse_pdfimages(stdout: str) -> tuple[list[dict[str, Any]] | None, list[str], str | None]:
    """Parse `pdfimages -list` rows; codec is the poppler `enc` column."""
    header_seen = False
    rows: list[dict[str, Any]] = []
    unparsed: list[str] = []
    for raw in stdout.splitlines():
        line = raw.rstrip()
        if not header_seen:
            if _IMAGES_HEADER_RE.match(line):
                header_seen = True
            continue
        stripped = line.strip()
        if not stripped or set(stripped) <= {"-", " "}:
            continue
        parts = stripped.split()
        if len(parts) >= 10 and parts[0].isdigit() and parts[1].isdigit():
            rows.append({"page": int(parts[0]), "type": parts[2].lower(), "codec": parts[8].lower()})
        else:
            unparsed.append(stripped)
    if not header_seen:
        return None, unparsed, "pdfimages -list output has no table header"
    if unparsed and not rows:
        return None, unparsed, f"no pdfimages row could be parsed ({len(unparsed)} unparsed)"
    return rows, unparsed, None


def summarize_pdfimages(run: ToolRun) -> dict[str, Any]:
    res: dict[str, Any] = {
        "status": run.status,
        "ok": False,
        "returncode": run.returncode,
        "elapsed_s": run.elapsed_s,
        "error": run.error,
        "stderr": _clip(run.stderr.strip()),
        "total": None,
        "pages_with_images": None,
        "codecs": None,
        "types": None,
        "unparsed_rows": 0,
    }
    if run.status != "ok":
        return res

    rows, unparsed, error = parse_pdfimages(run.stdout)
    res["unparsed_rows"] = len(unparsed)
    if error is not None or rows is None:
        res["status"] = "parse-error"
        res["error"] = error
        return res

    codecs = Counter(row["codec"] for row in rows)
    types = Counter(row["type"] for row in rows)
    res["total"] = len(rows)
    res["pages_with_images"] = len({row["page"] for row in rows})
    res["codecs"] = dict(sorted(codecs.items()))
    res["types"] = dict(sorted(types.items()))
    res["unparsed_rows"] = len(unparsed)
    if unparsed:
        res["status"] = "parse-error"
        res["error"] = (
            f"could not parse {len(unparsed)} pdfimages row(s); first: {unparsed[0][:200]!r}"
        )
        return res
    res["status"] = "ok"
    res["ok"] = True
    return res


# --------------------------------------------------------------------------- #
# Per-document audit (pure read-only)
# --------------------------------------------------------------------------- #

def audit_document(
    path: Path,
    category: str,
    entry: ManifestEntry | None,
    exes: dict[str, str],
    timeout: float,
) -> dict[str, Any]:
    doc: dict[str, Any] = {
        "category": category,
        "filename": path.name,
        "relpath": f"{category}/{path.name}",
        "path": str(path),
        "bytes": None,
        "sha256": None,
        "header_pdf": None,
        "read_error": None,
        "manifest": None,
        "pdfinfo": None,
        "pdffonts": None,
        "pdfimages": None,
    }

    try:
        sha, size, header_ok = hash_file(path)
        doc["sha256"], doc["bytes"], doc["header_pdf"] = sha, size, header_ok
    except OSError as exc:
        doc["read_error"] = f"{type(exc).__name__}: {exc}"
        try:
            doc["bytes"] = path.stat().st_size
        except OSError:
            pass

    text_path = str(path)
    commands = {
        "pdfinfo": [exes["pdfinfo"], text_path],
        "pdffonts": [exes["pdffonts"], text_path],
        "pdfimages": [exes["pdfimages"], "-list", text_path],
    }
    doc["pdfinfo"] = summarize_pdfinfo(run_bounded(commands["pdfinfo"], timeout=timeout, label="pdfinfo"))
    doc["pdffonts"] = summarize_pdffonts(run_bounded(commands["pdffonts"], timeout=timeout, label="pdffonts"))
    doc["pdfimages"] = summarize_pdfimages(run_bounded(commands["pdfimages"], timeout=timeout, label="pdfimages"))

    info = doc["pdfinfo"]
    if entry is None:
        doc["manifest"] = {
            "listed": False,
            "status": "unlisted",
            "verified": False,
            "sha_match": None,
            "pages_match": None,
            "expected_sha256": None,
            "expected_pages": None,
        }
        return doc

    sha_match = (doc["sha256"] == entry.sha256) if doc["sha256"] is not None else None
    pages_match: bool | None = None
    if entry.pages is not None and info["pages"] is not None:
        pages_match = info["pages"] == entry.pages

    if doc["sha256"] is None:
        status = "read-error"
    elif sha_match is False:
        status = "sha-mismatch"
    elif entry.pages is None or pages_match is True:
        status = "verified"
    elif pages_match is False:
        status = "pages-mismatch"
    else:
        status = "unverified"

    doc["manifest"] = {
        "listed": True,
        "status": status,
        "verified": status == "verified",
        "sha_match": sha_match,
        "pages_match": pages_match,
        "expected_sha256": entry.sha256,
        "expected_pages": entry.pages,
    }
    return doc


# --------------------------------------------------------------------------- #
# Coverage, duplicate detection and summary
# --------------------------------------------------------------------------- #

def build_coverage(
    category: str,
    cat_dir: Path,
    entries: list[ManifestEntry],
    missing_entries: list[dict[str, Any]],
    docs: list[dict[str, Any]],
    other_entries: list[str],
) -> dict[str, Any]:
    listed = [d for d in docs if d["manifest"]["listed"]]
    sha_mismatches = [
        {"filename": d["filename"], "expected": d["manifest"]["expected_sha256"], "actual": d["sha256"]}
        for d in listed if d["manifest"]["sha_match"] is False
    ]
    page_mismatches: list[dict[str, Any]] = []
    pages_checked = pages_matched = 0
    for d in listed:
        expected = d["manifest"]["expected_pages"]
        actual = d["pdfinfo"]["pages"]
        if expected is not None and actual is not None:
            pages_checked += 1
            if actual == expected:
                pages_matched += 1
            else:
                page_mismatches.append({"filename": d["filename"], "expected": expected, "actual": actual})
    pages_expected = sum(1 for e in entries if e.pages is not None)
    unlisted_docs = [d for d in docs if not d["manifest"]["listed"]]
    read_errors = [{"filename": d["filename"], "error": d["read_error"]} for d in docs if d["read_error"]]

    tool_failures = {"pdfinfo": 0, "pdffonts": 0, "pdfimages": 0, "timeouts": 0}
    for d in docs:
        for tool in TOOLS:
            if not d[tool]["ok"]:
                tool_failures[tool] += 1
                if d[tool]["status"] == "timeout":
                    tool_failures["timeouts"] += 1

    fully_measured = sum(
        1 for d in docs
        if d["sha256"] is not None and all(d[t]["ok"] for t in TOOLS)
    )
    return {
        "corpus_dir": str(cat_dir),
        "corpus_dir_exists": cat_dir.is_dir(),
        "manifest_entries": len(entries),
        "corpus_pdfs": len(docs),
        "present": len(listed),
        "missing": len(missing_entries),
        "sha_matched": sum(1 for d in listed if d["manifest"]["sha_match"] is True),
        "sha_mismatched": len(sha_mismatches),
        "pages_expected": pages_expected,
        "pages_checked": pages_checked,
        "pages_matched": pages_matched,
        "pages_mismatched": len(page_mismatches),
        "pages_unchecked": pages_expected - pages_checked,
        "verified": sum(1 for d in listed if d["manifest"]["verified"]),
        "unlisted": len(unlisted_docs),
        "read_errors": len(read_errors),
        "fully_measured": fully_measured,
        "distinct_sha": len({d["sha256"] for d in docs if d["sha256"]}),
        "tool_failures": tool_failures,
        "sha_mismatches": sha_mismatches,
        "page_mismatches": page_mismatches,
        "unlisted_files": [d["filename"] for d in unlisted_docs],
        "read_error_files": read_errors,
        "other_entries": other_entries,
    }


def build_category_issues(
    category: str,
    manifest_info: dict[str, Any],
    coverage: dict[str, Any],
    docs: list[dict[str, Any]],
) -> list[str]:
    issues: list[str] = []
    status = manifest_info["status"]
    if status == "missing":
        issues.append(f"manifest {category}.json is missing ({manifest_info['path']})")
    elif status in ("unreadable", "invalid-json", "not-list"):
        issues.append(f"manifest {category}.json: {manifest_info.get('error') or status}")
    elif status == "has-problems":
        issues.extend(f"manifest: {problem}" for problem in manifest_info["problems"])

    if not coverage["corpus_dir_exists"]:
        issues.append(f"corpus directory is missing or not a directory: {coverage['corpus_dir']}")

    for item in coverage["read_error_files"]:
        issues.append(f"unreadable file: {item['filename']} ({item['error']})")
    for d in docs:
        if d["header_pdf"] is False:
            issues.append(f"missing %PDF header: {d['filename']}")
    for item in coverage["sha_mismatches"]:
        actual = (item["actual"] or "unreadable")[:12]
        issues.append(
            f"sha256 mismatch: {item['filename']} (manifest {item['expected'][:12]}..., actual {actual}...)"
        )
    for d in docs:
        m = d["manifest"]
        if (
            m["listed"] and m["sha_match"] is True and m["expected_pages"] is not None
            and m["pages_match"] is None
        ):
            issues.append(f"manifest page count unverified: {d['filename']} (pdfinfo gave no page count)")
        for tool in TOOLS:
            if not d[tool]["ok"]:
                issues.append(f"{tool} failed on {d['filename']}: {d[tool]['error'] or d[tool]['status']}")
        info = d["pdfinfo"]
        if info["ok"]:
            if info["encrypted"] is None:
                issues.append(f"pdfinfo reported no Encrypted status for {d['filename']}")
            elif info["encrypted"] is True and info["copy_permission"] == "unknown":
                issues.append(
                    f"copy permission could not be parsed for {d['filename']} "
                    f"(Encrypted: {info['encryption_raw']!r})"
                )

    for name in coverage["unlisted_files"]:
        issues.append(f"not in manifest: {name}")
    return issues


def find_duplicates(
    docs: list[dict[str, Any]],
    entries_by_category: dict[str, list[ManifestEntry]],
) -> dict[str, Any]:
    actual_by_sha: dict[str, list[dict[str, Any]]] = defaultdict(list)
    by_name: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for d in docs:
        if d["sha256"]:
            actual_by_sha[d["sha256"]].append(
                {"category": d["category"], "filename": d["filename"], "relpath": d["relpath"]}
            )
        by_name[d["filename"]].append({"category": d["category"], "sha256": d["sha256"]})

    actual_groups: list[dict[str, Any]] = []
    for sha, files in actual_by_sha.items():
        if len(files) <= 1:
            continue
        files_sorted = sorted(files, key=lambda f: (f["category"], f["filename"]))
        categories = sorted({f["category"] for f in files_sorted})
        per_category = Counter(f["category"] for f in files_sorted)
        actual_groups.append({
            "sha256": sha,
            "count": len(files_sorted),
            "categories": categories,
            "across_groups": len(categories) > 1,
            "within_group": any(n > 1 for n in per_category.values()),
            "files": files_sorted,
        })
    actual_groups.sort(key=lambda g: (g["files"][0]["category"], g["files"][0]["filename"], g["sha256"]))

    manifest_by_sha: dict[str, list[dict[str, str]]] = defaultdict(list)
    for category, entries in entries_by_category.items():
        for entry in entries:
            manifest_by_sha[entry.sha256].append({"category": category, "filename": entry.filename})
    manifest_groups: list[dict[str, Any]] = []
    for sha, files in manifest_by_sha.items():
        if len(files) <= 1:
            continue
        files_sorted = sorted(files, key=lambda f: (f["category"], f["filename"]))
        categories = sorted({f["category"] for f in files_sorted})
        manifest_groups.append({
            "sha256": sha,
            "count": len(files_sorted),
            "categories": categories,
            "across_groups": len(categories) > 1,
            "files": files_sorted,
        })
    manifest_groups.sort(key=lambda g: (g["files"][0]["category"], g["files"][0]["filename"], g["sha256"]))

    same_name = []
    for name, files in sorted(by_name.items()):
        categories = sorted({f["category"] for f in files})
        if len(categories) > 1:
            same_name.append({
                "filename": name,
                "categories": categories,
                "files": sorted(files, key=lambda f: f["category"]),
            })

    return {
        "distinct_sha": len(actual_by_sha),
        "hashed_pdfs": sum(len(v) for v in actual_by_sha.values()),
        "actual_sha_groups": actual_groups,
        "manifest_sha_groups": manifest_groups,
        "same_filename_across_groups": same_name,
    }


def add_duplicate_issues(
    categories_by_name: dict[str, dict[str, Any]],
    duplicates: dict[str, Any],
) -> None:
    actual_shas: set[str] = set()
    for group in duplicates["actual_sha_groups"]:
        actual_shas.add(group["sha256"])
        desc = ", ".join(f["relpath"] for f in group["files"])
        for category in group["categories"]:
            if category in categories_by_name:
                categories_by_name[category]["issues"].append(
                    f"duplicate sha256 {group['sha256'][:12]}...: {desc}"
                )
    for group in duplicates["manifest_sha_groups"]:
        if group["sha256"] in actual_shas or len(group["categories"]) < 2:
            continue  # a within-manifest duplicate is already a manifest problem
        desc = ", ".join(f"{f['category']}/{f['filename']}" for f in group["files"])
        for category in group["categories"]:
            if category in categories_by_name:
                categories_by_name[category]["issues"].append(
                    f"manifest declares duplicate sha256 {group['sha256'][:12]}...: {desc}"
                )


def _sum_fixed(counters: list[dict[str, int]]) -> dict[str, int]:
    yes = sum(c.get("yes", 0) for c in counters)
    no = sum(c.get("no", 0) for c in counters)
    return {"yes": yes, "no": no}


def build_summary(
    categories: list[dict[str, Any]],
    docs: list[dict[str, Any]],
    duplicates: dict[str, Any],
) -> dict[str, Any]:
    cov_keys = (
        "manifest_entries", "corpus_pdfs", "present", "missing", "sha_matched",
        "sha_mismatched", "pages_expected", "pages_checked", "pages_matched",
        "pages_mismatched", "pages_unchecked", "verified", "unlisted",
        "read_errors", "fully_measured",
    )
    coverage_agg = {
        key: sum(c["coverage"][key] for c in categories)
        for key in cov_keys
    }
    tool_failures = {
        tool: sum(c["coverage"]["tool_failures"][tool] for c in categories)
        for tool in ("pdfinfo", "pdffonts", "pdfimages", "timeouts")
    }
    tool_failures["total"] = tool_failures["pdfinfo"] + tool_failures["pdffonts"] + tool_failures["pdfimages"]

    actual_groups = duplicates["actual_sha_groups"]
    manifest_groups = duplicates["manifest_sha_groups"]

    # Encryption and copy permissions from pdfinfo.
    encryption = {
        "not_encrypted": 0, "encrypted": 0, "password_locked": 0, "unknown": 0,
        "copy_allowed": 0, "copy_restricted": 0, "copy_permission_unknown": 0,
    }
    pages_total = 0
    for d in docs:
        info = d["pdfinfo"]
        if info["pages"] is not None:
            pages_total += info["pages"]
        if info["encrypted"] is False:
            encryption["not_encrypted"] += 1
        elif info["encrypted"] is True:
            encryption["encrypted"] += 1
        elif info["password_required"]:
            encryption["password_locked"] += 1
        else:
            encryption["unknown"] += 1
        if info["copy_permission"] == "yes":
            encryption["copy_allowed"] += 1
        elif info["copy_permission"] == "no":
            encryption["copy_restricted"] += 1
        else:
            encryption["copy_permission_unknown"] += 1

    # Font summary across documents whose pdffonts call succeeded.
    font_docs = font_total = 0
    emb: list[dict[str, int]] = []
    sub: list[dict[str, int]] = []
    uni: list[dict[str, int]] = []
    font_types: Counter = Counter()
    for d in docs:
        f = d["pdffonts"]
        if f["ok"]:
            font_docs += 1
            font_total += f["total"]
            emb.append(f["embedded"])
            sub.append(f["subset"])
            uni.append(f["unicode"])
            font_types.update(f["types"])
    fonts_summary = {
        "docs": font_docs,
        "total": font_total,
        "embedded": _sum_fixed(emb),
        "subset": _sum_fixed(sub),
        "unicode": _sum_fixed(uni),
        "types": dict(sorted(font_types.items())),
    }

    # Image / codec summary across documents whose pdfimages call succeeded.
    image_docs = image_total = images_pages = 0
    codecs: Counter = Counter()
    image_types: Counter = Counter()
    for d in docs:
        im = d["pdfimages"]
        if im["ok"]:
            image_docs += 1
            image_total += im["total"]
            images_pages += im["pages_with_images"]
            codecs.update(im["codecs"])
            image_types.update(im["types"])
    images_summary = {
        "docs": image_docs,
        "total": image_total,
        "pages_with_images": images_pages,
        "codecs": dict(sorted(codecs.items())),
        "types": dict(sorted(image_types.items())),
    }

    categories_clean = sum(1 for c in categories if c["clean"])
    return {
        "clean": bool(categories) and all(c["clean"] for c in categories),
        "categories": len(categories),
        "categories_clean": categories_clean,
        "manifests_expected": len(categories),
        "manifests_present": sum(1 for c in categories if c["manifest"]["present"]),
        "manifests_ok": sum(1 for c in categories if c["manifest"]["status"] == "ok"),
        "manifests_missing": sum(1 for c in categories if c["manifest"]["status"] == "missing"),
        "manifest_problems": sum(len(c["manifest"]["problems"]) for c in categories),
        "issues": sum(len(c["issues"]) for c in categories),
        "corpus_pdfs": coverage_agg["corpus_pdfs"],
        "docs_fully_measured": coverage_agg["fully_measured"],
        "docs_verified": coverage_agg["verified"],
        "pages_total": pages_total,
        "coverage": coverage_agg,
        "distinct_sha": duplicates["distinct_sha"],
        "hashed_pdfs": duplicates["hashed_pdfs"],
        "duplicate_sha_groups": len(actual_groups),
        "cross_group_duplicate_sha_groups": sum(1 for g in actual_groups if g["across_groups"]),
        "within_group_duplicate_sha_groups": sum(1 for g in actual_groups if g["within_group"]),
        "manifest_duplicate_sha_groups": len(manifest_groups),
        "same_filename_across_groups": len(duplicates["same_filename_across_groups"]),
        "tool_failures": tool_failures,
        "encryption": encryption,
        "fonts": fonts_summary,
        "images": images_summary,
    }


# --------------------------------------------------------------------------- #
# Text report
# --------------------------------------------------------------------------- #

def _fmt_counts(counts: dict[str, int], preferred: Sequence[str] = ()) -> str:
    if not counts:
        return "-"
    keys = [k for k in preferred if k in counts] + sorted(k for k in counts if k not in preferred)
    return ", ".join(f"{k}={counts[k]}" for k in keys)


def _fmt_counts_desc(counts: dict[str, int]) -> str:
    if not counts:
        return "-"
    items = sorted(counts.items(), key=lambda kv: (-kv[1], kv[0]))
    return ", ".join(f"{k}={v}" for k, v in items)


def _manifest_status_text(status: str) -> str:
    return status


def render_text(report: dict[str, Any]) -> str:
    lines: list[str] = []
    add = lines.append
    summary = report["summary"]
    cats = report["categories"]
    dups = report["duplicates"]

    add(f"PDF corpus audit  ({report['schema']})")
    add(f"generated: {report['generated_at']}")
    add(f"corpus:    {report['corpus']}")
    add(f"manifests: {report['manuals_dir']}")
    tool_bits = ", ".join(
        f"{name} {info.get('version') or 'unknown'} [{info['path']}]"
        for name, info in report["tools"].items()
    )
    add(f"tools:     {tool_bits}")
    add(
        f"options:   timeout={report['options']['timeout_s']:g}s per call, "
        f"jobs={report['options']['jobs']}, categories={','.join(report['options']['categories'])}"
    )
    add("")

    # Coverage table -------------------------------------------------------
    add("Coverage")
    headers = ["category", "manifest", "entries", "files", "verified", "distinct-SHA",
               "unlisted", "missing", "sha-bad", "page-bad", "tool-fails", "clean"]
    rows: list[list[str]] = []
    for c in cats:
        m, cov, tf = c["manifest"], c["coverage"], c["coverage"]["tool_failures"]
        fails = tf["pdfinfo"] + tf["pdffonts"] + tf["pdfimages"]
        rows.append([
            c["category"], _manifest_status_text(m["status"]), str(m["valid_entries"]),
            str(cov["corpus_pdfs"]), f"{cov['verified']}/{cov['manifest_entries']}",
            str(cov["distinct_sha"]), str(cov["unlisted"]), str(cov["missing"]),
            str(cov["sha_mismatched"]), str(cov["pages_mismatched"]), str(fails),
            "yes" if c["clean"] else "no",
        ])
    tcov = summary["coverage"]
    ttf = summary["tool_failures"]
    rows.append([
        "TOTAL", f"{summary['manifests_ok']}/{summary['manifests_expected']} ok",
        str(tcov["manifest_entries"]), str(summary["corpus_pdfs"]),
        f"{tcov['verified']}/{tcov['manifest_entries']}", str(summary["distinct_sha"]),
        str(tcov["unlisted"]), str(tcov["missing"]), str(tcov["sha_mismatched"]),
        str(tcov["pages_mismatched"]), str(ttf["total"]), "yes" if summary["clean"] else "no",
    ])
    widths = [max(len(headers[i]), *(len(r[i]) for r in rows)) for i in range(len(headers))]
    add("  " + "  ".join(headers[i].ljust(widths[i]) for i in range(len(headers))).rstrip())
    add("  " + "  ".join("-" * widths[i] for i in range(len(headers))))
    for idx, row in enumerate(rows):
        if idx == len(rows) - 1:
            add("  " + "  ".join("-" * widths[i] for i in range(len(headers))))
        add("  " + "  ".join(row[i].ljust(widths[i]) for i in range(len(headers))).rstrip())
    add("")

    # Per-category details -------------------------------------------------
    add("Category detail")
    for c in cats:
        m, cov, tf = c["manifest"], c["coverage"], c["coverage"]["tool_failures"]
        fails = tf["pdfinfo"] + tf["pdffonts"] + tf["pdfimages"]
        add(f"  [{c['category']}]")
        if m["present"]:
            add(
                f"    manifest: {m['path']} [{m['status']}; raw entries {m['raw_entries']}, "
                f"valid entries {m['valid_entries']}, problems {len(m['problems'])}]"
            )
        else:
            add(f"    manifest: {m['path']} [missing]")
        add(f"    corpus:   {cov['corpus_dir']} ({cov['corpus_pdfs']} PDF(s), distinct SHA {cov['distinct_sha']})")
        add(
            f"    coverage: present {cov['present']}/{cov['manifest_entries']}; "
            f"sha256 ok {cov['sha_matched']}, bad {cov['sha_mismatched']}; "
            f"pages ok {cov['pages_matched']}/{cov['pages_expected']} "
            f"(checked {cov['pages_checked']}/{cov['pages_expected']}, unchecked {cov['pages_unchecked']}); "
            f"verified {cov['verified']}/{cov['manifest_entries']}; "
            f"unlisted {cov['unlisted']}; unreadable {cov['read_errors']}; missing {cov['missing']}"
        )
        add(
            f"    tools:    failed calls pdfinfo {tf['pdfinfo']}, pdffonts {tf['pdffonts']}, "
            f"pdfimages {tf['pdfimages']} (timeouts {tf['timeouts']}, total fails {fails}); "
            f"fully measured {cov['fully_measured']}/{cov['corpus_pdfs']}"
        )
        if cov["other_entries"]:
            add(f"    non-PDF entries ignored: {', '.join(cov['other_entries'])}")
        add(f"    clean:    {'yes' if c['clean'] else 'no'}")
        if c["issues"]:
            add(f"    issues ({len(c['issues'])}):")
            for issue in c["issues"]:
                add(f"      - {issue}")
        else:
            add("    issues:   none")
        add("")

    # Duplicates -----------------------------------------------------------
    add("Duplicates")
    actual = dups["actual_sha_groups"]
    manifest_groups = dups["manifest_sha_groups"]
    cross = sum(1 for g in actual if g["across_groups"])
    within = sum(1 for g in actual if g["within_group"])
    add(
        f"  distinct SHA-256: {dups['distinct_sha']} across {dups['hashed_pdfs']} hashed PDF(s); "
        f"duplicate groups: {len(actual)} (across groups {cross}, within group {within})"
    )
    if actual:
        add(f"  actual duplicate SHA-256 groups ({len(actual)}):")
        for g in actual:
            add(
                f"    - {g['sha256']}  count={g['count']}  across_groups={'yes' if g['across_groups'] else 'no'}"
                f"  within_group={'yes' if g['within_group'] else 'no'}"
            )
            for f in g["files"]:
                add(f"        {f['relpath']}")
    else:
        add("  actual duplicate SHA-256 groups: none")
    if manifest_groups:
        add(f"  manifest-declared duplicate SHA-256 groups ({len(manifest_groups)}):")
        for g in manifest_groups:
            files = ", ".join(f"{f['category']}/{f['filename']}" for f in g["files"])
            add(f"    - {g['sha256']}  count={g['count']}  across_groups={'yes' if g['across_groups'] else 'no'}: {files}")
    else:
        add("  manifest-declared duplicate SHA-256 groups: none")
    same_name = dups["same_filename_across_groups"]
    if same_name:
        add(f"  same filename in more than one group ({len(same_name)}):")
        for item in same_name:
            detail = ", ".join(
                f"{f['category']} sha={(f['sha256'] or 'unreadable')[:12]}" for f in item["files"]
            )
            add(f"    - {item['filename']}: {detail}")
    else:
        add("  same filename in more than one group: none")
    add("")

    # Characteristics ------------------------------------------------------
    enc = summary["encryption"]
    fonts = summary["fonts"]
    images = summary["images"]
    add("Characteristics (audited PDFs)")
    add(f"  pages: {summary['pages_total']} total reported by pdfinfo across {summary['docs_fully_measured']} fully measured PDF(s)")
    add(
        f"  encryption: not encrypted {enc['not_encrypted']}, encrypted {enc['encrypted']}, "
        f"password-locked {enc['password_locked']}, unknown {enc['unknown']}"
    )
    add(
        f"  copy permission: allowed {enc['copy_allowed']}, restricted {enc['copy_restricted']}, "
        f"unknown {enc['copy_permission_unknown']}"
    )
    add(
        f"  fonts ({fonts['docs']} docs): {fonts['total']} rows; "
        f"embedded yes={fonts['embedded']['yes']} no={fonts['embedded']['no']}; "
        f"subset yes={fonts['subset']['yes']} no={fonts['subset']['no']}; "
        f"unicode yes={fonts['unicode']['yes']} no={fonts['unicode']['no']}; "
        f"types: {_fmt_counts_desc(fonts['types'])}"
    )
    add(
        f"  images ({images['docs']} docs): {images['total']} images on {images['pages_with_images']} page(s); "
        f"codecs: {_fmt_counts(images['codecs'], CODEC_ORDER)}; types: {_fmt_counts_desc(images['types'])}"
    )
    add("")

    # Per-document detail --------------------------------------------------
    add("Per-document detail")
    add(
        "  legend: status ok=PDF header, SHA-256 and all three tools ok; enc=pdfinfo Encrypted flag "
        "(pw=password required, ?=unknown); copy=copy allowed; fonts=embedded/total; "
        "images=total[codec counts]; manifest=verification state; warn=ok tool(s) that wrote to stderr."
    )
    for c in cats:
        add(f"  [{c['category']}] {len(c['documents'])} PDF(s)")
        for d in c["documents"]:
            tools_ok = all(d[t]["ok"] for t in TOOLS)
            ok = d["sha256"] is not None and d["header_pdf"] is True and tools_ok
            info = d["pdfinfo"]
            if info["encrypted"] is True:
                enc_tok = "yes"
            elif info["encrypted"] is False:
                enc_tok = "no"
            elif info["password_required"]:
                enc_tok = "pw"
            else:
                enc_tok = "?"
            fonts_info = d["pdffonts"]
            if fonts_info["ok"]:
                fonts_tok = f"{fonts_info['embedded']['yes']}/{fonts_info['total']}"
            else:
                fonts_tok = "FAIL"
            images_info = d["pdfimages"]
            if images_info["ok"]:
                if images_info["codecs"]:
                    images_tok = f"{images_info['total']}[{_fmt_counts(images_info['codecs'], CODEC_ORDER)}]"
                else:
                    images_tok = "0"
            else:
                images_tok = "FAIL"
            warn = [t for t in TOOLS if d[t]["ok"] and d[t]["stderr"]]
            sha_tok = d["sha256"][:12] if d["sha256"] else "------------"
            pages_tok = str(info["pages"]) if info["pages"] is not None else "?"
            line = (
                f"    {'ok' if ok else 'FAIL':<4} {d['filename']}  pages={pages_tok} "
                f"enc={enc_tok} copy={info['copy_permission']} sha={sha_tok} "
                f"manifest={d['manifest']['status']} fonts={fonts_tok} images={images_tok}"
            )
            if warn:
                line += f" warn={','.join(warn)}"
            add(line)
        add("")

    if summary["clean"]:
        add("Result: CLEAN (exit 0)")
    else:
        add(
            f"Result: NOT CLEAN (exit 1): {summary['issues']} issue(s) in "
            f"{summary['categories'] - summary['categories_clean']}/{summary['categories']} category(ies)"
        )
    return "\n".join(lines) + "\n"


# --------------------------------------------------------------------------- #
# CLI
# --------------------------------------------------------------------------- #

def _parse_args(argv: Sequence[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Independent, read-only audit of the local PDF corpus against category manifests.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Exit status: 0 clean, 1 coverage/integrity findings, 2 usage or setup error.\n"
            "Examples:\n"
            "  audit.py --corpus /path/to/corpus\n"
            "  audit.py --corpus /path/to/corpus --json - | jq .summary\n"
            "  audit.py --corpus /path/to/corpus --categories equipment,electronics --timeout 90 --jobs 8\n"
        ),
    )
    parser.add_argument(
        "--corpus", required=True, type=Path,
        help="corpus root; PDFs live in <corpus>/<category>/ and must already be on disk",
    )
    parser.add_argument(
        "--manuals-dir", type=Path, default=Path(__file__).resolve().parent,
        help="directory holding <category>.json manifests (default: next to audit.py)",
    )
    parser.add_argument(
        "--categories", default=",".join(KNOWN_CATEGORIES),
        help="comma-separated category names (default: %(default)s)",
    )
    parser.add_argument(
        "--timeout", type=float, default=DEFAULT_TIMEOUT_S,
        help="seconds allowed for each pdfinfo/pdffonts/pdfimages call (default: %(default)g)",
    )
    parser.add_argument(
        "--jobs", type=int, default=DEFAULT_JOBS,
        help="documents audited in parallel (default: %(default)d)",
    )
    parser.add_argument(
        "--json", metavar="PATH",
        help="write the full JSON report to PATH; '-' prints JSON instead of the text report",
    )
    args = parser.parse_args(argv)

    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be a positive finite number of seconds")
    if args.jobs < 1:
        parser.error("--jobs must be >= 1")

    categories: list[str] = []
    for part in args.categories.split(","):
        name = part.strip()
        if not name:
            continue
        if name in (".", "..") or name.startswith(".") or "/" in name or "\\" in name or "\x00" in name:
            parser.error(f"invalid category name: {name!r}")
        if name not in categories:
            categories.append(name)
    if not categories:
        parser.error("--categories must name at least one category")
    args.category_list = categories
    return args


def main(argv: Sequence[str] | None = None) -> int:
    args = _parse_args(argv)
    corpus = args.corpus.expanduser().resolve()
    manuals_dir = args.manuals_dir.expanduser().resolve()
    if not corpus.is_dir():
        print(f"error: corpus directory not found: {corpus}", file=sys.stderr)
        return 2

    exes: dict[str, str] = {}
    missing_tools: list[str] = []
    for tool in TOOLS:
        exe = shutil.which(tool)
        if exe:
            exes[tool] = exe
        else:
            missing_tools.append(tool)
    if missing_tools:
        print(
            "error: required Poppler tool(s) not found on PATH: " + ", ".join(missing_tools),
            file=sys.stderr,
        )
        return 2
    tools_info = {
        tool: {"path": exes[tool], "version": probe_tool_version(exes[tool], args.timeout)}
        for tool in TOOLS
    }

    # Load manifests and discover PDFs per category, then audit all documents
    # in one bounded thread pool.  Read-only throughout.
    cat_meta: list[dict[str, Any]] = []
    tasks: list[tuple[str, Path, ManifestEntry | None]] = []
    for category in args.category_list:
        cat_dir = corpus / category
        entries, manifest_info = load_manifest(manuals_dir / f"{category}.json", category)
        by_name = {entry.filename: entry for entry in entries}
        pdf_files: list[Path] = []
        other_entries: list[str] = []
        if cat_dir.is_dir():
            for child in sorted(cat_dir.iterdir(), key=lambda p: p.name):
                if child.is_file() and child.suffix.lower() == ".pdf":
                    pdf_files.append(child)
                else:
                    other_entries.append(child.name)
        for pdf in pdf_files:
            tasks.append((category, pdf, by_name.get(pdf.name)))
        cat_meta.append({
            "category": category,
            "dir": cat_dir,
            "entries": entries,
            "manifest": manifest_info,
            "other_entries": other_entries,
        })

    def work(task: tuple[str, Path, ManifestEntry | None]) -> dict[str, Any]:
        category, path, entry = task
        return audit_document(path, category, entry, exes, args.timeout)

    with ThreadPoolExecutor(max_workers=min(args.jobs, max(1, len(tasks)))) as pool:
        docs_ordered = list(pool.map(work, tasks))
    docs_by_category: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for doc in docs_ordered:
        docs_by_category[doc["category"]].append(doc)

    categories_out: list[dict[str, Any]] = []
    entries_by_category: dict[str, list[ManifestEntry]] = {}
    for meta in cat_meta:
        category = meta["category"]
        entries: list[ManifestEntry] = meta["entries"]
        docs = docs_by_category.get(category, [])
        entries_by_category[category] = entries
        present_names = {d["filename"] for d in docs}
        missing_entries = [
            {"filename": e.filename, "sha256": e.sha256, "pages": e.pages, "title": e.title}
            for e in entries if e.filename not in present_names
        ]
        coverage = build_coverage(
            category, meta["dir"], entries, missing_entries, docs, meta["other_entries"]
        )
        manifest_out = dict(meta["manifest"])
        manifest_out["missing_entries"] = missing_entries
        issues = build_category_issues(category, manifest_out, coverage, docs)
        categories_out.append({
            "category": category,
            "clean": False,  # finalised after duplicate issues are attached
            "issues": issues,
            "manifest": manifest_out,
            "coverage": coverage,
            "documents": docs,
        })

    duplicates = find_duplicates(docs_ordered, entries_by_category)
    categories_by_name = {c["category"]: c for c in categories_out}
    add_duplicate_issues(categories_by_name, duplicates)
    for c in categories_out:
        c["clean"] = not c["issues"]

    summary = build_summary(categories_out, docs_ordered, duplicates)
    report = {
        "schema": SCHEMA,
        "generated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "corpus": str(corpus),
        "manuals_dir": str(manuals_dir),
        "tools": tools_info,
        "options": {
            "timeout_s": args.timeout,
            "jobs": args.jobs,
            "categories": args.category_list,
        },
        "summary": summary,
        "categories": categories_out,
        "duplicates": duplicates,
    }

    if args.json == "-":
        output = json.dumps(report, indent=2, ensure_ascii=False) + "\n"
    else:
        if args.json:
            try:
                Path(args.json).expanduser().write_text(
                    json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
                )
            except OSError as exc:
                print(f"error: cannot write JSON report to {args.json}: {exc}", file=sys.stderr)
                return 2
        output = render_text(report)

    try:
        sys.stdout.write(output)
        sys.stdout.flush()
    except BrokenPipeError:
        try:
            sys.stdout.close()
        except OSError:
            pass
    return 0 if report["summary"]["clean"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
