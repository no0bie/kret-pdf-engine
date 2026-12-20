#!/usr/bin/env python3
"""Coordinator for the BestPDF "real manuals" benchmark.

Benchmarks one engine library (``LIB``) on a corpus of real technical PDFs and
writes a reproducible JSON report with per-page latency percentiles, peak RSS,
repeated-navigation timings, quality (MAE, CER, missing glyphs) and explicit
accounting of every failed page.

Pipeline
--------
1. Scan one or more ``--corpus`` directories recursively for ``*.pdf``, dedupe
   by SHA-256, count pages with Poppler ``pdfinfo`` and deterministically pick
   ``--target-docs`` documents (100 by default) and ``--target-pages`` unique
   pages (1000 by default) with stratified sampling.
2. Measure phase: for every document run ``worker.py LIB PDF PAGES OUTDIR`` in
   a fresh Python subprocess with its own session/process group, working
   directory and output directory.  A whole-process-group timeout bounds every
   worker.  A document whose worker times out or misbehaves is recorded as a
   failure and all of its pages are counted as failed.
3. Quality phase: for every measured page call
   ``metrics.compare(pdf_path, page_number, png_path, txt_path)`` from the
   sibling ``metrics.py``.  This runs after the workers finish so quality
   scoring can never contaminate the measured latencies.
4. Assemble ``<output>/report.json`` atomically, including failures, latency
   percentiles, peak RSS, repeated navigation, quality and missing glyphs.

Resume
------
Per-document state is kept in ``<output>/work/<doc_id>/state.json`` and is
reused when its fingerprint matches (document hash, selected pages, library,
worker, metrics, coordinator, Poppler versions, jobs, Python, platform).
Completed documents are never measured twice.  Failed or interrupted documents
are retried on the next run; ``--reuse-failures`` keeps cached failures
instead, ``--force`` ignores the cache.  ``--plan-only`` prints the selection
plan and exits.

Exit codes: 0 complete (all planned pages ok and targets met), 1 report
written but incomplete, 2 configuration/usage error, 130 interrupted.
Requires Linux/POSIX Python 3.10+ and Poppler's ``pdfinfo`` on PATH.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import datetime
import hashlib
import importlib.util
import json
import math
import os
import platform
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from collections import Counter
from typing import Any, Callable, Mapping, Sequence

sys.dont_write_bytecode = True

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_OUTPUT = os.path.join(SCRIPT_DIR, "results")
WORKER_NAME = "worker.py"
METRICS_NAME = "metrics.py"

REPORT_SCHEMA = "bestpdf-manuals-bench/v1"
PLAN_SCHEMA = "bestpdf-manuals-plan/v1"
STATE_SCHEMA = 2

# Reference-derived engine-search recall.  run.py derives query terms from
# Poppler pdftotext (via metrics.derive_reference_queries, which enforces PDF
# copy permissions) and writes them to the worker directory; worker.py runs
# them after all timed phases and reports counts only.  No query text ever
# reaches report.json.
REFERENCE_QUERY_FILE = "reference-queries.json"
REFERENCE_QUERY_SOURCE = "poppler-pdftotext"
REFERENCE_QUERY_POLICY_DEFAULTS = {
    "source": REFERENCE_QUERY_SOURCE,
    "max_queries_per_page": 3,
    "min_token_length": 4,
    "max_token_length": 64,
}

DEFAULT_TARGET_DOCS = 100
DEFAULT_TARGET_PAGES = 1000
DEFAULT_SEED = 2026
DEFAULT_JOBS = 1
DEFAULT_METRICS_JOBS = 4
DEFAULT_TIMEOUT_S = 300.0
DEFAULT_KILL_GRACE_S = 5.0

PDFINFO_TIMEOUT_S = 60.0
TOOL_VERSION_TIMEOUT_S = 15.0
STDERR_TAIL_CHARS = 1200
ERROR_TEXT_LIMIT = 800

TIMING_KEYS = ("render_ms", "extract_ms", "search_ms", "repeat_ms")
# Per-page fields that must be null (never numeric, never zero) on render-only pages.
RENDER_ONLY_NULL_FIELDS = ("extract_ms", "search_ms", "search_hits", "search_target_hits")
QUALITY_KEYS = ("mae", "cer", "missing_glyphs")
WORKER_DOC_STATUSES = ("ok", "timeout", "worker_failed", "missing_result", "invalid_result")
WORKER_PAGE_FAILURES = ("worker_error", "invalid_page", "missing_page", "duplicate_page")
MEASURED_STATUSES = ("ok", "metrics_error")
FAILURE_STAGES = ("doc", "worker", "metrics")

PAGE_SELECTION_METHOD = "stratified-midpoint-v1"
ALLOCATION_METHODS = ("even", "proportional")
ALLOCATION_METHOD_NAMES = {
    "even": "even-waterfill-v1",
    "proportional": "proportional-largest-remainder-min1-v1",
}
DEFAULT_ALLOCATION = "even"
DOC_SAMPLE_METHOD = "seeded-sha256-rank-v1"

# Policy for copy-restricted PDFs (pdfinfo reports an Encrypted line with copy:no):
# the worker runs with this environment variable so it skips text extraction and
# text search, and metrics.compare skips CER from the PDF's own permissions.
# Change RENDER_ONLY_POLICY (not just the env name) whenever this policy changes
# so cached worker results produced under the old policy are invalidated.
RENDER_ONLY_ENV = "BP_MANUAL_RENDER_ONLY"
RENDER_ONLY_POLICY = {"env": RENDER_ONLY_ENV, "value": "1", "when": "copy:no"}

_PAGES_RE = re.compile(r"(?m)^Pages:\s+(\d+)\s*$")
_COPY_NO_RE = re.compile(r"\bcopy:no\b")


class ConfigError(Exception):
    """Invalid invocation or environment, raised before any worker runs."""


# ---------------------------------------------------------------------------
# Small utilities
# ---------------------------------------------------------------------------

def log(message: str) -> None:
    print(message, file=sys.stderr, flush=True)


def iso_now() -> str:
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def r4(value: float) -> float:
    return round(float(value), 4)


def short_text(value: Any, limit: int = 500) -> str:
    text = " ".join(str(value).split())
    if len(text) > limit:
        return text[: max(0, limit - 3)] + "..."
    return text


def is_number(value: Any) -> bool:
    """True for finite int/float values (bools are not numbers here)."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    return math.isfinite(float(value))


def sha256_file(path: str, chunk_size: int = 1 << 20) -> tuple[str, int]:
    digest = hashlib.sha256()
    size = 0
    with open(path, "rb") as handle:
        while True:
            chunk = handle.read(chunk_size)
            if not chunk:
                break
            digest.update(chunk)
            size += len(chunk)
    return digest.hexdigest(), size


def atomic_write_bytes(path: str, data: bytes) -> None:
    directory = os.path.dirname(path) or "."
    fd, tmp_path = tempfile.mkstemp(prefix=".run-", dir=directory)
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp_path, path)
    except BaseException:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise


def atomic_write_json(path: str, payload: Any) -> None:
    text = json.dumps(payload, indent=2, ensure_ascii=False, allow_nan=False) + "\n"
    atomic_write_bytes(path, text.encode("utf-8"))


def remove_tree(path: str) -> None:
    if os.path.islink(path) or os.path.isfile(path):
        os.unlink(path)
    elif os.path.isdir(path):
        shutil.rmtree(path)


def remove_file(path: str) -> None:
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def read_tail(path: str, limit: int = STDERR_TAIL_CHARS) -> str:
    try:
        with open(path, "rb") as handle:
            handle.seek(0, os.SEEK_END)
            size = handle.tell()
            handle.seek(max(0, size - limit))
            data = handle.read()
    except OSError:
        return ""
    return data.decode("utf-8", "replace").strip()


# ---------------------------------------------------------------------------
# Statistics
# ---------------------------------------------------------------------------

def percentile(sorted_values: Sequence[float], pct: float) -> float:
    """Percentile with linear interpolation between order statistics (R-7)."""
    if not sorted_values:
        raise ValueError("percentile of empty sequence")
    if len(sorted_values) == 1:
        return float(sorted_values[0])
    position = (len(sorted_values) - 1) * (pct / 100.0)
    low = math.floor(position)
    high = math.ceil(position)
    if low == high:
        return float(sorted_values[low])
    fraction = position - low
    return sorted_values[low] + (sorted_values[high] - sorted_values[low]) * fraction


def distribution(values: Sequence[float]) -> dict[str, Any] | None:
    """Summarise values as n/min/mean/p50/p90/p95/p99/max, or None if empty."""
    if not values:
        return None
    ordered = sorted(float(value) for value in values)
    return {
        "n": len(ordered),
        "min": r4(ordered[0]),
        "mean": r4(sum(ordered) / len(ordered)),
        "p50": r4(percentile(ordered, 50)),
        "p90": r4(percentile(ordered, 90)),
        "p95": r4(percentile(ordered, 95)),
        "p99": r4(percentile(ordered, 99)),
        "max": r4(ordered[-1]),
    }


# ---------------------------------------------------------------------------
# Deterministic page allocation and stratified selection
# ---------------------------------------------------------------------------

def allocate_pages(page_counts: Sequence[int], total_pages: int, method: str = "even") -> list[int]:
    """Allocate a page budget across documents using ``method``.

    ``even`` (default): water-filling.  Every document gets the same share
    (``total_pages // docs``, plus one page for the first ``total_pages % docs``
    documents), capped at its own page count; the surplus left by documents
    shorter than that share is redistributed evenly among the documents that
    still have room, repeating until the budget is spent or every page of
    every document is used.  With 100 documents and 1000 pages each document
    gets exactly 10 pages unless it has fewer than 10 pages itself.

    ``proportional``: one page each, the rest shared in proportion to each
    document's remaining capacity via Hamilton's largest remainder rule.

    Both are deterministic, never exceed ``N_d`` and sum to
    ``min(total_pages, sum(page_counts))``.
    """
    if method == "even":
        return allocate_pages_even(page_counts, total_pages)
    if method == "proportional":
        return allocate_pages_proportional(page_counts, total_pages)
    raise ValueError(f"unknown page allocation method: {method!r}")


def allocate_pages_even(page_counts: Sequence[int], total_pages: int) -> list[int]:
    """Equal-share water-filling allocation (see :func:`allocate_pages`)."""
    counts = [int(n) for n in page_counts]
    doc_count = len(counts)
    if any(n < 1 for n in counts):
        raise ValueError("every document needs at least one page")
    if doc_count == 0:
        if total_pages != 0:
            raise ValueError("cannot allocate pages to an empty document list")
        return []
    total = min(int(total_pages), sum(counts))
    if total < 0:
        raise ValueError("page budget must be non-negative")

    alloc = [0] * doc_count
    active = list(range(doc_count))
    remaining = total
    while remaining > 0 and active:
        share, extra = divmod(remaining, len(active))
        if share == 0:
            for i in active[:extra]:
                alloc[i] += 1
            remaining = 0
            break
        capped = [i for i in active if counts[i] - alloc[i] <= share]
        if capped:
            for i in capped:
                remaining -= counts[i] - alloc[i]
                alloc[i] = counts[i]
                active.remove(i)
            continue
        for position, i in enumerate(active):
            alloc[i] += share + (1 if position < extra else 0)
        remaining = 0
    if sum(alloc) != total or any(alloc[i] > counts[i] for i in range(doc_count)):
        raise RuntimeError("page allocation invariant violated")
    return alloc


def allocate_pages_proportional(page_counts: Sequence[int], total_pages: int) -> list[int]:
    """Proportional allocation (one page each, then largest remainder)."""
    counts = [int(n) for n in page_counts]
    doc_count = len(counts)
    if any(n < 1 for n in counts):
        raise ValueError("every document needs at least one page")
    if doc_count == 0:
        if total_pages != 0:
            raise ValueError("cannot allocate pages to an empty document list")
        return []
    total = min(int(total_pages), sum(counts))
    if total < doc_count:
        raise ValueError("page budget is smaller than the number of documents")

    alloc = [1] * doc_count
    remaining = total - doc_count
    if remaining == 0:
        return alloc

    capacity = [counts[i] - alloc[i] for i in range(doc_count)]
    capacity_sum = sum(capacity)
    quotas = []
    floors = []
    used = 0
    for i in range(doc_count):
        numerator = remaining * capacity[i]
        floor_value, remainder = divmod(numerator, capacity_sum)
        floors.append(floor_value)
        quotas.append(remainder)
        used += floor_value
        alloc[i] += floor_value
    leftover = remaining - used
    if leftover:
        order = sorted(
            (i for i in range(doc_count) if quota_positive(quotas[i])),
            key=lambda i: (-quotas[i], -capacity[i], i),
        )
        if leftover > len(order):
            raise RuntimeError("largest-remainder allocation overflow")
        for i in order[:leftover]:
            alloc[i] += 1
    if sum(alloc) != total or any(alloc[i] > counts[i] for i in range(doc_count)):
        raise RuntimeError("page allocation invariant violated")
    return alloc


def quota_positive(remainder: int) -> bool:
    return remainder > 0


def stratified_pages(page_count: int, k: int) -> list[int]:
    """Pick ``k`` unique 1-based pages from ``1..page_count``.

    The page range is split into ``k`` near-equal contiguous strata; the
    lower-median page of each stratum is selected.  Strata are disjoint, so
    pages are unique and strictly ascending, and the selection spreads
    deterministically from the start to the end of the document.
    """
    if k < 1 or page_count < k:
        raise ValueError("need 1 <= k <= page_count")
    pages = []
    for i in range(k):
        start = (i * page_count) // k
        end = ((i + 1) * page_count) // k
        size = end - start
        offset = (size - 1) // 2
        pages.append(start + offset + 1)
    return pages


# ---------------------------------------------------------------------------
# Corpus scanning, page counting, plan building
# ---------------------------------------------------------------------------

def prepare_roots(corpus_args: Sequence[str]) -> list[dict[str, Any]]:
    if not corpus_args:
        raise ConfigError("at least one --corpus directory is required")
    roots: list[dict[str, Any]] = []
    for index, raw in enumerate(corpus_args):
        path = os.path.abspath(os.path.expanduser(raw))
        if not os.path.isdir(path):
            raise ConfigError(f"--corpus is not a directory: {raw}")
        label = os.path.basename(os.path.normpath(path)) or f"root{index + 1}"
        roots.append({"index": index, "path": path, "label": label})
    if len(roots) == 1:
        roots[0]["label"] = ""
    else:
        counts = Counter(root["label"] for root in roots)
        used: Counter[str] = Counter()
        for root in roots:
            label = root["label"]
            if counts[label] > 1:
                used[label] += 1
                root["label"] = f"{label}#{used[label]}"
    return roots


def discover_pdfs(roots: Sequence[Mapping[str, Any]]) -> tuple[list[dict[str, Any]], list[dict[str, str]]]:
    """Find every ``*.pdf`` (case-insensitive) below each root, without following directory symlinks."""
    found: list[dict[str, Any]] = []
    walk_errors: list[dict[str, str]] = []
    for root in roots:
        base = root["path"]
        label = root["label"]

        def on_error(exc: OSError, _base: str = base) -> None:
            walk_errors.append({"root": _base, "error": short_text(f"{type(exc).__name__}: {exc}", 300)})

        for dirpath, dirnames, filenames in os.walk(base, followlinks=False, onerror=on_error):
            dirnames.sort()
            for name in sorted(filenames):
                if not name.lower().endswith(".pdf"):
                    continue
                full = os.path.join(dirpath, name)
                try:
                    if not os.path.isfile(full):
                        continue
                except OSError:
                    continue
                rel = os.path.relpath(full, base).replace(os.sep, "/")
                found.append({
                    "corpus_index": root["index"],
                    "corpus_root": base,
                    "root_relpath": rel,
                    "relpath": f"{label}/{rel}" if label else rel,
                    "path": os.path.abspath(full),
                })
    found.sort(key=lambda item: (item["corpus_index"], item["root_relpath"]))
    return found, walk_errors


def _parse_encrypted_line(stdout: str) -> tuple[bool | None, str | None]:
    """Read pdfinfo's ``Encrypted:`` line: (True/False/None, raw value or None)."""
    for line in stdout.splitlines():
        if line.startswith("Encrypted:"):
            value = line.split(":", 1)[1].strip()
            if not value:
                return None, None
            lowered = value.lower()
            if lowered == "no" or lowered.startswith("no "):
                return False, value
            if lowered == "yes" or lowered.startswith("yes ") or lowered.startswith("yes("):
                return True, value
            return None, value
    return None, None


def probe_pdf(pdfinfo_exe: str, pdf_path: str) -> dict[str, Any]:
    """Ask Poppler ``pdfinfo`` for the page count and encryption status.

    Encrypted PDFs that pdfinfo can open without a password (owner-password or
    permission-restricted files) are reported normally with ``encrypted`` True.
    PDFs pdfinfo cannot open return ``pages`` None plus the error text; their
    ``encrypted`` flag is still filled in when pdfinfo printed one.
    """
    probe: dict[str, Any] = {"pages": None, "encrypted": None, "encryption": None, "error": None}
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    env["LANG"] = "C"
    try:
        proc = subprocess.run(
            [pdfinfo_exe, pdf_path],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=PDFINFO_TIMEOUT_S,
            env=env,
        )
    except subprocess.TimeoutExpired:
        probe["error"] = f"pdfinfo timed out after {PDFINFO_TIMEOUT_S:g} s"
        return probe
    except OSError as exc:
        probe["error"] = f"pdfinfo failed to start: {type(exc).__name__}: {exc}"
        return probe
    stdout = proc.stdout.decode("utf-8", "replace")
    stderr = proc.stderr.decode("utf-8", "replace")
    encrypted, encryption = _parse_encrypted_line(stdout)
    probe["encrypted"] = encrypted
    probe["encryption"] = encryption
    match = _PAGES_RE.search(stdout)
    if proc.returncode != 0 or match is None:
        detail = short_text(stderr, 240) or short_text(stdout, 240) or "no output"
        probe["error"] = f"pdfinfo exited with code {proc.returncode}: {detail}"
        return probe
    pages = int(match.group(1))
    if pages < 1:
        probe["error"] = f"pdfinfo reported {pages} pages"
        return probe
    probe["pages"] = pages
    return probe


def canonical_sha256(payload: Any) -> str:
    """sha256 of the canonical JSON encoding (sorted keys, compact, ASCII)."""
    blob = json.dumps(payload, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode("utf-8")
    return hashlib.sha256(blob).hexdigest()


def plan_sha256(docs: Sequence[Mapping[str, Any]], target_docs: int, target_pages: int, seed: int) -> str:
    """Hash of the document/page selection: same corpus, targets and seed give the same value."""
    payload = {
        "schema": PLAN_SCHEMA,
        "targets": {"docs": target_docs, "pages": target_pages},
        "seed": seed,
        "docs": [
            {"relpath": doc["relpath"], "sha256": doc["sha256"], "pages": list(doc["pages"])}
            for doc in docs
        ],
    }
    return canonical_sha256(payload)


def build_plan(
    roots: Sequence[Mapping[str, Any]],
    target_docs: int,
    target_pages: int,
    seed: int,
    pdfinfo_exe: str,
    allocation: str = DEFAULT_ALLOCATION,
) -> dict[str, Any]:
    """Scan the corpus and build the deterministic document/page plan.

    Every scanned PDF is accounted for: duplicates (same sha256), unreadable
    files and files pdfinfo cannot open land in explicit corpus lists with
    their reason, never silently dropped.  pdfinfo's ``Encrypted:`` line is
    recorded per document (``encrypted``, ``encryption``, ``copy_restricted``)
    and encrypted documents stay in the plan like any other.
    """
    if allocation not in ALLOCATION_METHOD_NAMES:
        raise ValueError(f"unknown page allocation method: {allocation!r}")
    allocation_method = ALLOCATION_METHOD_NAMES[allocation]
    files, walk_errors = discover_pdfs(roots)
    duplicates: list[dict[str, Any]] = []
    unreadable: list[dict[str, Any]] = []
    distinct: list[dict[str, Any]] = []
    seen: dict[str, dict[str, Any]] = {}
    hashed_files: list[tuple[str, str]] = []

    for item in files:
        try:
            digest, size = sha256_file(item["path"])
        except OSError as exc:
            unreadable.append({"relpath": item["relpath"], "error": short_text(f"{type(exc).__name__}: {exc}", 300)})
            continue
        hashed_files.append((item["relpath"], digest))
        if digest in seen:
            duplicates.append({"relpath": item["relpath"], "same_as": seen[digest]["relpath"], "sha256": digest})
            continue
        doc = dict(item)
        doc["sha256"] = digest
        doc["size_bytes"] = size
        seen[digest] = doc
        distinct.append(doc)

    corpus_sha = canonical_sha256({"schema": "bestpdf-manuals-corpus/v1", "files": sorted(hashed_files)})

    unusable: list[dict[str, Any]] = []
    usable: list[dict[str, Any]] = []
    for doc in distinct:
        probe = probe_pdf(pdfinfo_exe, doc["path"])
        doc["encrypted"] = probe["encrypted"]
        doc["encryption"] = probe["encryption"]
        doc["copy_restricted"] = (
            None if probe["encrypted"] is None
            else bool(probe["encrypted"] and _COPY_NO_RE.search(probe["encryption"] or ""))
        )
        if probe["pages"] is None:
            unusable.append({
                "relpath": doc["relpath"],
                "path": doc["path"],
                "sha256": doc["sha256"],
                "encrypted": probe["encrypted"],
                "encryption": probe["encryption"],
                "error": probe["error"] or "unknown pdfinfo error",
            })
            continue
        doc["page_count"] = probe["pages"]
        usable.append(doc)

    usable_count = len(usable)
    available_pages = sum(doc["page_count"] for doc in usable)
    docs_wanted = min(target_docs, usable_count, target_pages)

    doc_selection: dict[str, Any] = {"method": "all", "seed": None, "candidates": usable_count, "chosen": docs_wanted}
    if usable_count > docs_wanted:
        def rank(doc: Mapping[str, Any]) -> str:
            key = f"{seed}:{doc['sha256']}:{doc['relpath']}".encode("utf-8")
            return hashlib.sha256(key).hexdigest()

        chosen = sorted(usable, key=lambda doc: (rank(doc), doc["relpath"]))[:docs_wanted]
        doc_selection = {"method": DOC_SAMPLE_METHOD, "seed": seed, "candidates": usable_count, "chosen": docs_wanted}
    else:
        chosen = list(usable)
    chosen.sort(key=lambda doc: doc["relpath"])

    budget = allocate_pages([doc["page_count"] for doc in chosen], target_pages, allocation) if chosen else []
    width = max(3, len(str(max(len(chosen) - 1, 0))))
    docs: list[dict[str, Any]] = []
    for index, (doc, k) in enumerate(zip(chosen, budget)):
        docs.append({
            "id": f"d{index:0{width}d}",
            "relpath": doc["relpath"],
            "path": doc["path"],
            "sha256": doc["sha256"],
            "size_bytes": doc["size_bytes"],
            "page_count": doc["page_count"],
            "pages": stratified_pages(doc["page_count"], k),
            "encrypted": doc["encrypted"],
            "encryption": doc["encryption"],
            "copy_restricted": doc["copy_restricted"],
        })

    docs_selected = len(docs)
    pages_selected = sum(len(doc["pages"]) for doc in docs)
    if not all(1 <= page <= doc["page_count"] for doc in docs for page in doc["pages"]):
        raise RuntimeError("selected page out of range")
    if sum(len(doc["pages"]) for doc in docs) != len({(doc["sha256"], p) for doc in docs for p in doc["pages"]}):
        raise RuntimeError("selected pages are not unique")

    even_share = target_pages // docs_selected if allocation == "even" and docs_selected else 0
    corpus = {
        "roots": [root["path"] for root in roots],
        "pdfs_found": len(files),
        "distinct_docs": len(distinct),
        "duplicates": duplicates,
        "unreadable": unreadable,
        "unusable": unusable,
        "usable_docs": usable_count,
        "available_pages": available_pages,
        "walk_errors": walk_errors,
        "content_sha256": corpus_sha,
        "encrypted_docs": sum(1 for doc in distinct if doc.get("encrypted") is True),
        "copy_restricted_docs": sum(1 for doc in distinct if doc.get("copy_restricted") is True),
        "encryption_unknown_docs": sum(1 for doc in distinct if doc.get("encrypted") is None),
    }
    plan = {
        "target_docs": target_docs,
        "target_pages": target_pages,
        "docs_selected": docs_selected,
        "pages_selected": pages_selected,
        "docs_shortfall": max(0, target_docs - docs_selected),
        "pages_shortfall": max(0, target_pages - pages_selected),
        "complete": docs_selected == target_docs and pages_selected == target_pages,
        "doc_selection": doc_selection,
        "page_selection": {"method": PAGE_SELECTION_METHOD, "allocation": allocation_method},
        "pages_per_doc": {
            "min": min((len(doc["pages"]) for doc in docs), default=0),
            "max": max((len(doc["pages"]) for doc in docs), default=0),
            "even": len({len(doc["pages"]) for doc in docs}) <= 1,
        },
        "short_docs_below_even_share": [
            {"doc": doc["id"], "relpath": doc["relpath"], "page_count": doc["page_count"], "pages_selected": len(doc["pages"])}
            for doc in docs
            if allocation == "even" and len(doc["pages"]) < even_share
        ],
        "selection_sha256": plan_sha256(docs, target_docs, target_pages, seed),
    }
    return {
        "schema": PLAN_SCHEMA,
        "seed": seed,
        "targets": {"docs": target_docs, "pages": target_pages},
        "allocation": allocation,
        "plan_sha256": plan["selection_sha256"],
        "corpus": corpus,
        "plan": plan,
        "docs": docs,
    }


def shortfall_message(plan_doc: Mapping[str, Any]) -> str:
    corpus = plan_doc["corpus"]
    plan = plan_doc["plan"]
    detail = (
        f"{corpus['pdfs_found']} PDF file(s) found, {corpus['distinct_docs']} distinct by sha256, "
        f"{len(corpus['duplicates'])} duplicate(s) skipped, {len(corpus['unusable'])} unusable, "
        f"{len(corpus['unreadable'])} unreadable"
    )
    return (
        f"corpus does not meet the benchmark target: selected {plan['docs_selected']}/{plan['target_docs']} docs "
        f"and {plan['pages_selected']}/{plan['target_pages']} pages ({detail}). "
        "Supply more PDFs or pass --allow-partial to run the reduced plan."
    )


# ---------------------------------------------------------------------------
# Fingerprint and per-document state
# ---------------------------------------------------------------------------

def doc_fingerprint(doc: Mapping[str, Any], fp_context: Mapping[str, Any]) -> str:
    """Hash everything that determines whether a cached result is still valid."""
    payload = {
        "state_schema": STATE_SCHEMA,
        "doc": {"relpath": doc["relpath"], "sha256": doc["sha256"], "size_bytes": doc["size_bytes"]},
        "pages": list(doc["pages"]),
        "page_selection": PAGE_SELECTION_METHOD,
        "context": fp_context,
    }
    blob = json.dumps(payload, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode("utf-8")
    return hashlib.sha256(blob).hexdigest()


def _fresh_cache() -> dict[str, Any]:
    return {
        "worker_reused": False,
        "quality_entries_reused": 0,
        "quality_entries_computed": 0,
        "failure_record_reused": False,
    }


def _state_complete(worker: Mapping[str, Any], quality: Mapping[str, Any], pages_planned: Sequence[int]) -> bool:
    if worker.get("worker_status") != "ok":
        return False
    worker_pages = worker.get("pages") or {}
    for page in pages_planned:
        entry = worker_pages.get(str(page))
        if not isinstance(entry, dict) or entry.get("status") != "ok":
            return False
        q = quality.get(str(page))
        if not isinstance(q, dict) or q.get("error"):
            return False
    return True


def load_state(path: str) -> dict[str, Any] | None:
    """Load a cached state file; any structural problem means 'no usable cache'."""
    try:
        with open(path, "r", encoding="utf-8") as handle:
            state = json.load(handle)
    except (OSError, ValueError):
        return None
    try:
        if not isinstance(state, dict) or state.get("schema") != STATE_SCHEMA:
            return None
        if not isinstance(state.get("fingerprint"), str):
            return None
        worker = state.get("worker")
        if not isinstance(worker, dict) or worker.get("worker_status") not in WORKER_DOC_STATUSES:
            return None
        if not isinstance(worker.get("pages"), dict):
            return None
        if not isinstance(state.get("quality"), dict):
            return None
        if not isinstance(state.get("recall"), dict):
            return None
        if not isinstance(state.get("complete"), bool):
            return None
    except (TypeError, KeyError):
        return None
    return state


def save_state(path: str, state: Mapping[str, Any]) -> None:
    payload = dict(state)
    payload["saved_at"] = iso_now()
    atomic_write_json(path, payload)


# ---------------------------------------------------------------------------
# Worker execution (measure phase)
# ---------------------------------------------------------------------------

ABORT = threading.Event()
_ACTIVE: dict[int, subprocess.Popen] = {}
_ACTIVE_LOCK = threading.Lock()


def _signal_group(proc: subprocess.Popen, sig: int) -> None:
    try:
        if hasattr(os, "killpg"):
            os.killpg(proc.pid, sig)
        else:  # pragma: no cover - non-POSIX fallback
            proc.send_signal(sig)
    except OSError:
        pass


def kill_active_workers() -> None:
    """Kill every registered worker process group (used on interrupt or fatal error)."""
    with _ACTIVE_LOCK:
        procs = list(_ACTIVE.values())
    for proc in procs:
        _signal_group(proc, signal.SIGKILL)


def _rc_text(rc: int | None) -> str:
    if rc is None:
        return "no exit status"
    if rc < 0:
        try:
            return f"signal {signal.Signals(-rc).name} ({rc})"
        except ValueError:
            return f"signal {-rc}"
    return f"exit code {rc}"


def _terminate_group(proc: subprocess.Popen, grace_s: float) -> int | None:
    """SIGTERM the worker's process group, then SIGKILL whatever is left."""
    _signal_group(proc, signal.SIGTERM)
    try:
        proc.wait(timeout=grace_s)
    except subprocess.TimeoutExpired:
        pass
    # Sweep the group even if the leader already exited: straggler children die here too.
    _signal_group(proc, signal.SIGKILL)
    rc = proc.wait()
    return rc


def execute_worker(
    cmd: Sequence[str],
    cwd: str,
    timeout_s: float,
    grace_s: float,
    env: Mapping[str, str],
    stdout_path: str,
    stderr_path: str,
) -> dict[str, Any]:
    """Run a worker subprocess in isolation and enforce the timeout.

    The child gets its own session (process group), its own cwd and log files.
    On timeout the whole group is signalled, so grandchildren cannot outlive
    the worker.  Returns raw execution facts for ``parse_worker_result``.
    """
    run: dict[str, Any] = {
        "returncode": None,
        "timed_out": False,
        "aborted": False,
        "duration_ms": None,
        "stderr_tail": "",
        "launch_error": None,
    }
    started = time.monotonic()
    try:
        out_handle = open(stdout_path, "wb")
        err_handle = open(stderr_path, "wb")
    except OSError as exc:
        run["launch_error"] = f"cannot open worker logs: {type(exc).__name__}: {exc}"
        return run

    with out_handle, err_handle:
        try:
            proc = subprocess.Popen(
                list(cmd),
                cwd=cwd,
                stdin=subprocess.DEVNULL,
                stdout=out_handle,
                stderr=err_handle,
                start_new_session=True,
                close_fds=True,
                env=dict(env),
            )
        except OSError as exc:
            run["launch_error"] = f"{type(exc).__name__}: {exc}"
            run["duration_ms"] = round((time.monotonic() - started) * 1000.0, 3)
            return run

        with _ACTIVE_LOCK:
            _ACTIVE[proc.pid] = proc
        try:
            if ABORT.is_set():
                _signal_group(proc, signal.SIGKILL)
            try:
                proc.wait(timeout=timeout_s)
            except subprocess.TimeoutExpired:
                run["timed_out"] = True
                _terminate_group(proc, grace_s)
        finally:
            with _ACTIVE_LOCK:
                _ACTIVE.pop(proc.pid, None)

        run["returncode"] = proc.returncode
        run["duration_ms"] = round((time.monotonic() - started) * 1000.0, 3)
        run["aborted"] = ABORT.is_set()
    run["stderr_tail"] = read_tail(stderr_path)
    return run


def _page_failure(status: str, message: str) -> dict[str, Any]:
    return {
        "status": status,
        "reason": status,
        "error": short_text(message, ERROR_TEXT_LIMIT),
        "render_ms": None,
        "extract_ms": None,
        "search_ms": None,
        "repeat_ms": None,
        "search_hits": None,
        "text_skipped": None,
        "search_na": None,
    }


_RECALL_COUNT_KEYS = ("queries", "found", "missed", "inconclusive", "errors")


def _parse_reference_search(raw_ref: Any, planned: Sequence[int], warnings: list[str]) -> dict[str, Any] | None:
    """Validate the optional worker ``reference_search`` block (counts only)."""
    if raw_ref is None:
        return None
    if not isinstance(raw_ref, dict):
        warnings.append(f"ignored reference_search: expected an object, got {type(raw_ref).__name__}")
        return None
    normalized: dict[str, Any] = {"pages": {}}
    raw_error = raw_ref.get("error")
    if isinstance(raw_error, str) and raw_error.strip():
        normalized["error"] = short_text(raw_error, ERROR_TEXT_LIMIT)
    pages_raw = raw_ref.get("pages", {})
    if not isinstance(pages_raw, dict):
        warnings.append("ignored reference_search.pages: not an object")
        return normalized
    planned_set = {int(page) for page in planned}
    for key, entry in pages_raw.items():
        if not isinstance(key, str) or not key.isdigit() or int(key) < 1:
            warnings.append(f"ignored reference_search page key {key!r}")
            continue
        page = int(key)
        if page not in planned_set:
            warnings.append(f"ignored reference_search for unrequested page {page}")
            continue
        if not isinstance(entry, dict):
            warnings.append(f"ignored reference_search page {page}: not an object")
            continue
        counts: dict[str, int] = {}
        valid = True
        for name in _RECALL_COUNT_KEYS:
            value = entry.get(name)
            if isinstance(value, bool) or not isinstance(value, int) or value < 0:
                valid = False
                break
            counts[name] = value
        if not valid:
            warnings.append(f"ignored reference_search page {page}: counts must be non-negative integers")
            continue
        if counts["queries"] != counts["found"] + counts["missed"] + counts["inconclusive"] + counts["errors"]:
            warnings.append(f"ignored reference_search page {page}: query outcome counts do not add up")
            continue
        if counts["queries"] == 0:
            warnings.append(f"ignored reference_search page {page}: zero queries")
            continue
        normalized["pages"][str(page)] = counts
    return normalized


def parse_worker_result(
    result_path: str,
    pages_planned: Sequence[int],
    run: Mapping[str, Any],
    timeout_s: float,
    render_only: bool = False,
) -> dict[str, Any]:
    """Validate OUTDIR/result.json against the worker contract.

    Contract-valid pages become status ``ok`` (measured).  Per-page problems are
    attributed to that page; whole-file problems make the document's status a
    failure code and leave every planned page to be counted as not run.

    ``render_only`` is True for copy-restricted documents, whose worker runs
    with ``BP_MANUAL_RENDER_ONLY=1``.  For those pages the contract is:
    ``render_ms`` and ``repeat_ms`` numeric; ``extract_ms``, ``search_ms``,
    ``search_hits`` and ``search_target_hits`` null (never a zero score for an
    unmeasured phase); ``text_skipped`` true.  For every other document
    ``render_ms``, ``extract_ms``, ``repeat_ms`` and ``text_skipped`` (false)
    are required.  ``search_ms`` is either a number with an integer
    ``search_hits`` or null, where null is valid not-applicable only when the
    worker reports no searchable token (``search_term`` null/empty,
    ``search_rc`` null/0, ``search_hits`` null/0) and no page error: blank and
    image-only scan pages keep their render, repeated render, extraction and
    quality measurement and are stored with ``search_na`` true and null
    ``search_hits`` so they never enter the search statistics as zero.
    """
    record: dict[str, Any] = {
        "worker_status": "invalid_result",
        "error": None,
        "render_only": bool(render_only),
        "returncode": run.get("returncode"),
        "timed_out": bool(run.get("timed_out")),
        "duration_ms": run.get("duration_ms"),
        "timeout_s": float(timeout_s),
        "open_ms": None,
        "peak_mib": None,
        "stderr_tail": run.get("stderr_tail") or "",
        "warnings": [],
        "reference_search": None,
        "pages": {},
    }

    def fail(status: str, message: str) -> dict[str, Any]:
        record["worker_status"] = status
        record["error"] = short_text(message, ERROR_TEXT_LIMIT)
        record["open_ms"] = None
        record["peak_mib"] = None
        record["pages"] = {}
        return record

    if run.get("launch_error"):
        return fail("worker_failed", f"could not start worker: {run['launch_error']}")
    rc = run.get("returncode")
    if record["timed_out"]:
        suffix = f" ({_rc_text(rc)})" if rc not in (0, None) else ""
        return fail("timeout", f"timeout: worker exceeded {timeout_s:g} s and its process group was killed{suffix}")
    if not os.path.isfile(result_path):
        if rc not in (0, None):
            tail = short_text(run.get("stderr_tail") or "", 240)
            detail = f": {tail}" if tail else ""
            return fail("worker_failed", f"worker exited with {_rc_text(rc)} without writing result.json{detail}")
        return fail("missing_result", "worker exited with code 0 but did not write result.json")

    try:
        with open(result_path, "r", encoding="utf-8", errors="replace") as handle:
            raw = json.load(handle)
    except ValueError as exc:
        return fail("invalid_result", f"result.json is not valid JSON: {exc}")
    except OSError as exc:
        return fail("missing_result", f"cannot read result.json: {type(exc).__name__}: {exc}")

    if not isinstance(raw, dict):
        return fail("invalid_result", f"result.json top level is {type(raw).__name__}, expected an object")
    if render_only and raw.get("reference_search") is not None:
        return fail(
            "invalid_result",
            "render-only copy-restricted result must not contain reference_search "
            "(no text extraction or search is permitted for a copy:no document)",
        )
    pages_raw = raw.get("pages")
    if not isinstance(pages_raw, list):
        return fail("invalid_result", "result.json field 'pages' is missing or not a list")
    peak = raw.get("peak_mib")
    if not (is_number(peak) and float(peak) > 0):
        return fail("invalid_result", f"result.json field 'peak_mib' is {peak!r}, expected a positive number")
    open_raw = raw.get("open_ms")
    if open_raw is not None and not (is_number(open_raw) and float(open_raw) >= 0):
        return fail("invalid_result", f"result.json field 'open_ms' is {open_raw!r}, expected a non-negative number or null")

    warnings: list[str] = record["warnings"]
    by_page: dict[int, list[dict[str, Any]]] = {}
    for index, entry in enumerate(pages_raw):
        if not isinstance(entry, dict):
            warnings.append(f"ignored result.pages[{index}]: not an object ({type(entry).__name__})")
            continue
        page_value = entry.get("page")
        if isinstance(page_value, bool) or not isinstance(page_value, int):
            warnings.append(f"ignored result.pages[{index}]: invalid page number {page_value!r}")
            continue
        by_page.setdefault(page_value, []).append(entry)

    planned = [int(page) for page in pages_planned]
    extra = sorted(set(by_page) - set(planned))
    if extra:
        shown = ", ".join(str(page) for page in extra[:10])
        warnings.append(f"result.json has {len(extra)} unrequested page(s): {shown}")

    pages_out: dict[str, dict[str, Any]] = {}
    for page in planned:
        entries = by_page.get(page, [])
        if not entries:
            pages_out[str(page)] = _page_failure("missing_page", f"page {page} is missing from result.json")
            continue
        if len(entries) > 1:
            pages_out[str(page)] = _page_failure("duplicate_page", f"page {page} appears {len(entries)} times in result.json")
            continue
        entry = entries[0]
        error_value = entry.get("error")
        reported: str | None = None
        if error_value is not None:
            if isinstance(error_value, str):
                if error_value.strip():
                    reported = error_value.strip()
            else:
                reported = f"worker reported error {error_value!r}"
        if reported is not None:
            pages_out[str(page)] = _page_failure("worker_error", reported)
            continue

        values: dict[str, Any] = {}
        problem: str | None = None
        if render_only:
            # Pixel work always happens: render and the repeated render must be numbers.
            for key in ("render_ms", "repeat_ms"):
                value = entry.get(key)
                if is_number(value) and float(value) >= 0:
                    values[key] = float(value)
                else:
                    problem = f"{key}={value!r} (expected a finite number >= 0 for a rendered page)"
                    break
            # Text phases are skipped: null only, never a zero score.
            if problem is None:
                for key in RENDER_ONLY_NULL_FIELDS:
                    value = entry.get(key)
                    if value is not None:
                        problem = (
                            f"{key}={value!r} (render-only copy-restricted page must report null, "
                            "not a score for an unmeasured phase)"
                        )
                        break
            if problem is None and entry.get("text_skipped") is not True:
                problem = f"text_skipped={entry.get('text_skipped')!r} (expected true for a render-only copy-restricted page)"
            if problem is None:
                values.update({
                    "extract_ms": None,
                    "search_ms": None,
                    "search_hits": None,
                    "text_skipped": True,
                    "search_na": True,
                })
        else:
            # Visual work and text extraction always happen on a full page.
            for key in ("render_ms", "extract_ms", "repeat_ms"):
                value = entry.get(key)
                if is_number(value) and float(value) >= 0:
                    values[key] = float(value)
                else:
                    problem = f"{key}={value!r} (expected a finite number >= 0)"
                    break
            if problem is None:
                hits = entry.get("search_hits")
                search_value = entry.get("search_ms")
                if search_value is None:
                    # Valid not-applicable: the page produced no searchable token
                    # (blank or image-only scan), the worker raised no error, so
                    # the stored search is skipped.  The page stays measured and
                    # keeps its render, repeat render, extraction and quality.
                    term = entry.get("search_term")
                    search_rc = entry.get("search_rc")
                    if (
                        isinstance(hits, bool) or hits not in (None, 0)
                        or term not in (None, "")
                        or isinstance(search_rc, bool) or search_rc not in (None, 0)
                    ):
                        problem = (
                            "search_ms=null is only valid for a page with no searchable token and no error "
                            f"(search_hits={hits!r}, search_term={term!r}, search_rc={search_rc!r}); "
                            "expected search_ms as a finite number >= 0"
                        )
                    else:
                        values["search_ms"] = None
                        values["search_hits"] = None
                        values["search_na"] = True
                elif is_number(search_value) and float(search_value) >= 0:
                    if isinstance(hits, bool) or not isinstance(hits, int) or hits < 0:
                        problem = f"search_hits={hits!r} (expected an integer >= 0)"
                    else:
                        values["search_ms"] = float(search_value)
                        values["search_hits"] = hits
                        values["search_na"] = False
                else:
                    problem = f"search_ms={search_value!r} (expected a finite number >= 0 or null)"
            if problem is None and entry.get("text_skipped") is True:
                problem = "text_skipped=true (only copy-restricted documents run render-only; this one is not)"
            if problem is None:
                values["text_skipped"] = False
        if problem is not None:
            pages_out[str(page)] = _page_failure("invalid_page", f"page {page} violates the worker contract: {problem}")
            continue
        pages_out[str(page)] = {"status": "ok", "reason": None, "error": None, **values}

    open_value = None if open_raw is None else float(open_raw)
    measured = sum(1 for entry in pages_out.values() if entry["status"] == "ok")
    if measured > 0 and open_value is None:
        return fail("invalid_result", f"result.json field 'open_ms' is null although {measured} page(s) were measured")

    record["worker_status"] = "ok"
    record["error"] = None
    record["open_ms"] = open_value
    record["peak_mib"] = float(peak)
    record["reference_search"] = _parse_reference_search(raw.get("reference_search"), planned, warnings)
    record["pages"] = pages_out
    if rc not in (0, None):
        warnings.append(f"worker exited with {_rc_text(rc)} but produced a valid result.json, which was accepted")
    return record


MAX_REFERENCE_QUERIES_PER_PAGE = 8
MAX_REFERENCE_QUERY_CHARS = 256


def _prepare_reference_queries(
    doc: Mapping[str, Any],
    cfg: Mapping[str, Any],
    query_path: str,
) -> dict[str, Any]:
    """Derive reference queries for one document (never for copy:no PDFs).

    Copy rights are enforced twice: the coordinator refuses copy-restricted
    documents outright, and ``metrics.derive_reference_queries`` independently
    checks the PDF's /P copy bit before running pdftotext.  The returned
    ``recall`` metadata holds only exclusion reasons (no query text); the
    terms themselves are staged in ``query_path`` for the worker and deleted
    as soon as the worker exits.
    """
    meta: dict[str, Any] = {"source": REFERENCE_QUERY_SOURCE, "doc_excluded": None, "pages": {}}
    if doc.get("copy_restricted"):
        meta["doc_excluded"] = "copy_restricted"
        return meta
    derive = cfg.get("derive_reference_queries")
    if not callable(derive):
        meta["doc_excluded"] = "reference_query_unavailable"
        return meta
    try:
        derived = derive(doc["path"], list(doc["pages"]))
    except Exception as exc:
        meta["doc_excluded"] = "reference_query_error"
        meta["error"] = short_text(f"{type(exc).__name__}: {exc}", ERROR_TEXT_LIMIT)
        return meta
    if not isinstance(derived, Mapping) or not isinstance(derived.get("pages"), Mapping):
        meta["doc_excluded"] = "reference_query_error"
        meta["error"] = "derive_reference_queries returned a malformed result"
        return meta
    permitted = derived.get("permitted")
    if permitted is False:
        meta["doc_excluded"] = "copy_restricted"
        return meta
    if permitted is not True:
        meta["doc_excluded"] = "copy_permission_unknown"
        return meta

    payload_pages: dict[str, list[str]] = {}
    for page in doc["pages"]:
        key = str(page)
        entry = derived["pages"].get(key)
        if not isinstance(entry, Mapping):
            meta["pages"][key] = {"excluded": "reference_query_error", "error": None}
            continue
        raw_error = entry.get("error")
        error_text = short_text(raw_error, ERROR_TEXT_LIMIT) if isinstance(raw_error, str) and raw_error.strip() else None
        excluded = entry.get("excluded")
        raw_queries = entry.get("queries")
        queries: list[str] = []
        if excluded is None and isinstance(raw_queries, list):
            for term in raw_queries:
                if not isinstance(term, str) or not term.strip() or "\x00" in term:
                    continue
                term = term.strip()
                if len(term) > MAX_REFERENCE_QUERY_CHARS:
                    continue
                queries.append(term)
                if len(queries) >= MAX_REFERENCE_QUERIES_PER_PAGE:
                    break
        if excluded is None and queries:
            meta["pages"][key] = {"excluded": None, "error": None}
            payload_pages[key] = queries
        else:
            reason = excluded if isinstance(excluded, str) and excluded.strip() else "reference_query_error"
            meta["pages"][key] = {"excluded": reason, "error": error_text}
    if payload_pages:
        atomic_write_json(query_path, {"pages": payload_pages})
    return meta


def measure_doc(task: Mapping[str, Any]) -> tuple[str, str, Any]:
    """Worker-thread task: run worker.py for one document and persist its state.

    Returns ``(doc_id, outcome, payload)`` where outcome is ``fresh`` (payload
    is the new state), ``aborted`` (interrupted, nothing persisted) or the
    task raises on truly unexpected errors.
    """
    doc = task["doc"]
    doc_id = doc["id"]
    cfg = task["cfg"]
    if ABORT.is_set():
        return doc_id, "aborted", None

    base = os.path.join(cfg["output_dir"], "work", doc_id)
    worker_dir = os.path.join(base, "worker")
    state_path = os.path.join(base, "state.json")
    os.makedirs(base, exist_ok=True)
    # Fresh measurement: drop stale worker output and the old cache first, so an
    # interrupted rerun can never be mistaken for a completed one on resume.
    remove_tree(worker_dir)
    os.makedirs(worker_dir)
    remove_file(state_path)

    recall_meta = _prepare_reference_queries(doc, cfg, os.path.join(worker_dir, REFERENCE_QUERY_FILE))

    pages_csv = ",".join(str(page) for page in doc["pages"])
    cmd = [
        cfg["python"],
        cfg["worker_path"],
        cfg["lib_path"],
        doc["path"],
        pages_csv,
        worker_dir,
    ]
    # Copy-restricted PDFs (pdfinfo: Encrypted ... copy:no) run the worker in
    # render-only mode: no text extraction or text search, pixel work only.
    doc_env = dict(cfg["worker_env"])
    doc_env.pop(RENDER_ONLY_ENV, None)
    if doc.get("copy_restricted"):
        doc_env[RENDER_ONLY_ENV] = str(RENDER_ONLY_POLICY["value"])
    try:
        run = execute_worker(
            cmd,
            cwd=worker_dir,
            timeout_s=cfg["timeout_s"],
            grace_s=cfg["kill_grace_s"],
            env=doc_env,
            stdout_path=os.path.join(base, "worker.stdout.log"),
            stderr_path=os.path.join(base, "worker.stderr.log"),
        )
    finally:
        # Query terms come from the reference text; never leave them staged.
        remove_file(os.path.join(worker_dir, REFERENCE_QUERY_FILE))
    if run.get("aborted") or ABORT.is_set():
        return doc_id, "aborted", None

    worker = parse_worker_result(
        os.path.join(worker_dir, "result.json"),
        doc["pages"],
        run,
        cfg["timeout_s"],
        render_only=bool(doc.get("copy_restricted")),
    )
    state: dict[str, Any] = {
        "schema": STATE_SCHEMA,
        "fingerprint": task["fingerprint"],
        "worker": worker,
        "quality": {},
        "recall": recall_meta,
        "complete": False,
    }
    state["complete"] = _state_complete(worker, state["quality"], doc["pages"])
    save_state(state_path, state)
    return doc_id, "fresh", state


# ---------------------------------------------------------------------------
# Quality phase (metrics.compare)
# ---------------------------------------------------------------------------

def load_metrics_module(metrics_path: str) -> Any:
    """Import the sibling ``metrics.py`` as module ``metrics`` and check compare()."""
    directory = os.path.dirname(metrics_path)
    if directory not in sys.path:
        sys.path.insert(0, directory)
    spec = importlib.util.spec_from_file_location("metrics", metrics_path)
    if spec is None or spec.loader is None:
        raise ConfigError(f"cannot load metrics module from {metrics_path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules["metrics"] = module
    try:
        spec.loader.exec_module(module)
    except Exception as exc:
        sys.modules.pop("metrics", None)
        raise ConfigError(f"importing {metrics_path} failed: {type(exc).__name__}: {exc}") from exc
    if not callable(getattr(module, "compare", None)):
        raise ConfigError(f"{metrics_path} does not define a callable compare(pdf_path, page_number, png_path, txt_path)")
    return module


def _quality_error(reason: str, message: str) -> dict[str, Any]:
    return {
        "mae": None,
        "cer": None,
        "missing_glyphs": None,
        "error": short_text(message, ERROR_TEXT_LIMIT),
        "reason": reason,
    }


def compare_page(
    metrics_module: Any,
    pdf_path: str,
    page: int,
    png_path: str,
    txt_path: str,
    require_txt: bool = True,
) -> dict[str, Any]:
    """Call metrics.compare for one page and validate its result.

    Never raises for metrics problems: returns an entry with ``error`` and
    ``reason`` set instead, so one bad compare cannot abort the benchmark.
    ``require_txt`` is False for copy-restricted PDFs, where the worker runs
    render-only and metrics.compare skips CER from the PDF's permissions (it
    never reads the text file in that case).  When metrics.compare reports
    ``ok`` False, or returns no usable numbers, the page becomes a
    ``metrics_error`` entry carrying metrics' own ``errors`` text when present.
    """
    missing = []
    if not os.path.isfile(png_path):
        missing.append(os.path.basename(png_path))
    if require_txt and not os.path.isfile(txt_path):
        missing.append(os.path.basename(txt_path))
    if missing:
        return _quality_error("artifacts_missing", f"missing artifact(s) for page {page}: {', '.join(missing)}")
    try:
        result = metrics_module.compare(pdf_path, page, png_path, txt_path)
    except Exception as exc:
        return _quality_error("compare_error", f"metrics.compare raised {type(exc).__name__}: {exc}")
    if isinstance(result, str):
        try:
            result = json.loads(result)
        except ValueError as exc:
            return _quality_error("invalid_metrics", f"metrics.compare returned a string that is not JSON: {exc}")
    if not isinstance(result, Mapping):
        return _quality_error("invalid_metrics", f"metrics.compare returned {type(result).__name__}, expected dict")

    values: dict[str, Any] = {}
    problems: list[str] = []
    for key in QUALITY_KEYS:
        if key not in result:
            problems.append(f"missing key {key!r}")
            continue
        value = result[key]
        if value is None:
            values[key] = None
            continue
        if not is_number(value):
            problems.append(f"{key}={value!r} is not a finite number")
            continue
        if float(value) < 0:
            problems.append(f"{key}={value!r} is negative")
            continue
        if key == "missing_glyphs":
            if float(value).is_integer():
                values[key] = int(value)
            else:
                problems.append(f"missing_glyphs={value!r} is not an integer")
            continue
        values[key] = float(value)
    if problems:
        return _quality_error("invalid_metrics", "invalid metrics.compare result: " + "; ".join(problems))

    errors_text = ""
    raw_errors = result.get("errors")
    if isinstance(raw_errors, (list, tuple)) and raw_errors:
        errors_text = short_text("; ".join(str(item) for item in raw_errors[:4]), 500)
    ok_flag = result.get("ok")
    if ok_flag is False:
        detail = errors_text or "metrics.compare reported ok=false without an error message"
        return _quality_error("compare_error", f"metrics.compare failed: {detail}")
    if ok_flag is not True and ok_flag is not None:
        return _quality_error("invalid_metrics", f"metrics.compare returned non-boolean ok={ok_flag!r}")
    if all(values[key] is None for key in QUALITY_KEYS):
        detail = (": " + errors_text) if errors_text else ""
        return _quality_error(
            "compare_metrics_null",
            "metrics.compare returned null for mae, cer and missing_glyphs" + detail,
        )
    return {
        "mae": values["mae"],
        "cer": values["cer"],
        "missing_glyphs": values["missing_glyphs"],
        "error": None,
        "reason": None,
    }


def quality_task(task: Mapping[str, Any]) -> tuple[str, int, dict[str, Any] | None]:
    if ABORT.is_set():
        return task["doc_id"], task["page"], None
    entry = compare_page(
        task["metrics"],
        task["pdf_path"],
        task["page"],
        task["png_path"],
        task["txt_path"],
        require_txt=bool(task.get("require_txt", True)),
    )
    return task["doc_id"], task["page"], entry


# ---------------------------------------------------------------------------
# Report assembly
# ---------------------------------------------------------------------------

def build_page_records(doc: Mapping[str, Any], state: Mapping[str, Any]) -> list[dict[str, Any]]:
    """Turn one document's state into final page records with failure attribution."""
    worker = state["worker"]
    doc_status = worker["worker_status"]
    quality = state.get("quality") or {}
    doc_id = doc["id"]
    records: list[dict[str, Any]] = []

    for page in doc["pages"]:
        key = str(page)
        record: dict[str, Any] = {
            "page": page,
            "status": "not_run",
            "stage": None,
            "reason": None,
            "error": None,
            "render_ms": None,
            "extract_ms": None,
            "search_ms": None,
            "repeat_ms": None,
            "repeat_x": None,
            "search_hits": None,
            "text_skipped": None,
            "search_na": None,
            "ref_queries": None,
            "ref_found": None,
            "ref_missed": None,
            "ref_inconclusive": None,
            "ref_errors": None,
            "ref_excluded": None,
            "mae": None,
            "cer": None,
            "missing_glyphs": None,
            "quality_error": None,
            "png": None,
            "txt": None,
        }
        if doc_status != "ok":
            record.update(
                status="not_run",
                stage="doc",
                reason=doc_status,
                error=worker.get("error") or f"worker produced no usable result ({doc_status})",
                ref_excluded="copy_restricted" if doc.get("copy_restricted") else "page_not_measured",
            )
            records.append(record)
            continue

        worker_pages = worker.get("pages") or {}
        entry = worker_pages.get(key)
        if not isinstance(entry, dict) or entry.get("status") != "ok":
            reason = (entry or {}).get("reason") or "missing_page"
            if reason not in WORKER_PAGE_FAILURES:
                reason = "missing_page"
            message = (entry or {}).get("error") or f"page {page} has no usable worker result"
            record.update(
                status=reason,
                stage="worker",
                reason=reason,
                error=message,
                ref_excluded="copy_restricted" if doc.get("copy_restricted") else "page_not_measured",
            )
            records.append(record)
            continue

        render_ms = entry["render_ms"]
        repeat_ms = entry["repeat_ms"]
        render_only = bool(doc.get("copy_restricted"))
        record.update(
            render_ms=render_ms,
            extract_ms=entry.get("extract_ms"),
            search_ms=entry.get("search_ms"),
            repeat_ms=repeat_ms,
            repeat_x=r4(repeat_ms / render_ms) if render_ms > 0 else None,
            search_hits=entry.get("search_hits"),
            text_skipped=render_only,
            search_na=entry.get("search_na"),
            png=f"work/{doc_id}/worker/{page}.png",
            # Render-only (copy:no) pages have no text extract and no N.txt artifact.
            txt=None if render_only else f"work/{doc_id}/worker/{page}.txt",
        )

        if render_only:
            record["ref_excluded"] = "copy_restricted"
        else:
            recall = worker.get("reference_search")
            recall_entry = None
            if isinstance(recall, Mapping) and isinstance(recall.get("pages"), Mapping):
                recall_entry = recall["pages"].get(key)
            if isinstance(recall_entry, Mapping) and all(
                isinstance(recall_entry.get(name), int) and not isinstance(recall_entry.get(name), bool)
                and recall_entry.get(name) >= 0
                for name in _RECALL_COUNT_KEYS
            ):
                record.update(
                    ref_queries=recall_entry["queries"],
                    ref_found=recall_entry["found"],
                    ref_missed=recall_entry["missed"],
                    ref_inconclusive=recall_entry["inconclusive"],
                    ref_errors=recall_entry["errors"],
                    ref_excluded=None,
                )
            else:
                recall_meta = state.get("recall") if isinstance(state.get("recall"), Mapping) else {}
                page_meta = (recall_meta.get("pages") or {}).get(key) if isinstance(recall_meta.get("pages"), Mapping) else None
                reason = recall_meta.get("doc_excluded")
                if not reason and isinstance(page_meta, Mapping):
                    reason = page_meta.get("excluded")
                record["ref_excluded"] = reason if isinstance(reason, str) and reason else "recall_not_measured"

        q = quality.get(key)
        if isinstance(q, dict) and not q.get("error"):
            record.update(
                status="ok",
                mae=q.get("mae"),
                cer=q.get("cer"),
                missing_glyphs=q.get("missing_glyphs"),
            )
        elif q is None:
            message = f"no quality entry was recorded for page {page}"
            record.update(status="metrics_error", stage="metrics", reason="quality_missing", error=message, quality_error=message)
        else:
            message = q.get("error") or "metrics.compare failed"
            record.update(
                status="metrics_error",
                stage="metrics",
                reason=q.get("reason") or "compare_error",
                error=message,
                quality_error=message,
            )
        records.append(record)
    return records


def build_doc_record(
    doc: Mapping[str, Any],
    state: Mapping[str, Any],
    cache: Mapping[str, Any],
    fingerprint: str | None = None,
) -> dict[str, Any]:
    worker = state["worker"]
    pages = build_page_records(doc, state)
    complete = worker["worker_status"] == "ok" and all(page["status"] == "ok" for page in pages)
    return {
        "id": doc["id"],
        "relpath": doc["relpath"],
        "fingerprint": fingerprint if fingerprint is not None else state.get("fingerprint"),
        "path": doc["path"],
        "sha256": doc["sha256"],
        "size_bytes": doc["size_bytes"],
        "page_count": doc["page_count"],
        "encrypted": doc.get("encrypted"),
        "encryption": doc.get("encryption"),
        "copy_restricted": doc.get("copy_restricted"),
        "worker_env": ({RENDER_ONLY_ENV: str(RENDER_ONLY_POLICY["value"])} if doc.get("copy_restricted") else {}),
        "pages_planned": list(doc["pages"]),
        "worker_status": worker["worker_status"],
        "complete": complete,
        "returncode": worker.get("returncode"),
        "timed_out": bool(worker.get("timed_out")),
        "timeout_s": worker.get("timeout_s"),
        "duration_ms": worker.get("duration_ms"),
        "open_ms": worker.get("open_ms"),
        "peak_mib": worker.get("peak_mib"),
        "error": worker.get("error"),
        "stderr_tail": worker.get("stderr_tail") or "",
        "warnings": list(worker.get("warnings") or []),
        "cache": dict(cache),
        "pages": pages,
    }


def collect_failures(doc_records: Sequence[Mapping[str, Any]]) -> list[dict[str, Any]]:
    """One failure entry per page that is not fully ok (latency-valid but unscored pages included)."""
    failures: list[dict[str, Any]] = []
    for doc in doc_records:
        for page in doc["pages"]:
            if page["status"] == "ok":
                continue
            failures.append({
                "doc": doc["id"],
                "relpath": doc["relpath"],
                "encrypted": doc.get("encrypted"),
                "copy_restricted": doc.get("copy_restricted"),
                "page": page["page"],
                "stage": page["stage"],
                "reason": page["reason"],
                "error": page["error"],
            })
    return failures


def summarize_search_recall(doc_records: Sequence[Mapping[str, Any]]) -> dict[str, Any]:
    """Independent reference-query recall, kept separate from candidate hit_rate.

    ``recall`` is ``queries_found / queries_evaluated`` where a query is
    evaluated when the engine returned a definitive outcome (found on the
    target page, or missed).  Queries whose search hit the engine's
    MAX_SEARCH_HITS cap before reaching the target page (``inconclusive``) or
    whose search call errored are excluded from the denominator and counted
    separately.  Pages are excluded with an explicit reason: copy-restricted
    render-only pages, non-permitting PDFs, pages without reference text or
    without an eligible token, pages not measured, and measured pages whose
    worker returned no reference_search block.  No query text is stored.
    """
    pages_planned = 0
    evaluated_pages = 0
    pages_any_found = 0
    excluded: Counter[str] = Counter()
    issued = found_total = missed_total = inconclusive_total = errored_total = 0

    for doc in doc_records:
        for page in doc["pages"]:
            pages_planned += 1
            excluded_reason = page.get("ref_excluded")
            queries = page.get("ref_queries")
            found = page.get("ref_found")
            missed = page.get("ref_missed")
            inconclusive = page.get("ref_inconclusive")
            errored = page.get("ref_errors")
            counts = (queries, found, missed, inconclusive, errored)
            valid_counts = (
                all(isinstance(value, int) and not isinstance(value, bool) and value >= 0 for value in counts)
                and queries > 0
                and queries == found + missed + inconclusive + errored
            )
            if excluded_reason is None and valid_counts:
                issued += queries
                found_total += found
                missed_total += missed
                inconclusive_total += inconclusive
                errored_total += errored
                if found + missed > 0:
                    evaluated_pages += 1
                    if found > 0:
                        pages_any_found += 1
                else:
                    excluded["no_evaluable_query"] += 1
            else:
                reason = excluded_reason if isinstance(excluded_reason, str) and excluded_reason else "recall_not_measured"
                excluded[reason] += 1

    evaluated_queries = found_total + missed_total
    return {
        "pages_planned": pages_planned,
        "pages_evaluated": evaluated_pages,
        "pages_with_any_found": pages_any_found,
        "page_recall": r4(pages_any_found / evaluated_pages) if evaluated_pages else None,
        "pages_not_evaluated": pages_planned - evaluated_pages,
        "excluded_by_reason": dict(sorted(excluded.items())),
        "queries_issued": issued,
        "queries_evaluated": evaluated_queries,
        "queries_found": found_total,
        "queries_missed": missed_total,
        "queries_inconclusive": inconclusive_total,
        "queries_errored": errored_total,
        "recall": r4(found_total / evaluated_queries) if evaluated_queries else None,
    }


def summarize(doc_records: Sequence[Mapping[str, Any]], failures: Sequence[Mapping[str, Any]]) -> dict[str, Any]:
    latency: dict[str, list[float]] = {
        "open": [], "render": [], "extract": [], "search": [], "repeat": [], "repeat_over_render": [],
    }
    peaks: list[float] = []
    hits: list[float] = []
    mae: list[float] = []
    cer: list[float] = []
    glyphs: list[float] = []

    docs_complete = 0
    docs_worker_failed = 0
    docs_measured = 0
    pages_ok = 0
    pages_metrics_failed = 0
    pages_failed = 0
    search_na_count = 0

    for doc in doc_records:
        measured_here = 0
        for page in doc["pages"]:
            status = page["status"]
            if status == "ok":
                pages_ok += 1
            elif status == "metrics_error":
                pages_metrics_failed += 1
            else:
                pages_failed += 1
            if status in MEASURED_STATUSES:
                measured_here += 1
                latency["render"].append(page["render_ms"])
                latency["repeat"].append(page["repeat_ms"])
                # Text phases are null on render-only (copy:no) pages and are
                # left out of the statistics entirely, never counted as zero.
                if page["extract_ms"] is not None:
                    latency["extract"].append(page["extract_ms"])
                if page["search_ms"] is not None:
                    latency["search"].append(page["search_ms"])
                if page["repeat_x"] is not None:
                    latency["repeat_over_render"].append(page["repeat_x"])
                if page["search_hits"] is not None:
                    hits.append(page["search_hits"])
                # Full pages whose text had no searchable token (blank or
                # image-only scan): search is not applicable, not a zero score.
                if page.get("search_na") and not page.get("text_skipped"):
                    search_na_count += 1
            if status == "ok":
                if page["mae"] is not None:
                    mae.append(page["mae"])
                if page["cer"] is not None:
                    cer.append(page["cer"])
                if page["missing_glyphs"] is not None:
                    glyphs.append(page["missing_glyphs"])
        if doc["complete"]:
            docs_complete += 1
        if doc["worker_status"] != "ok":
            docs_worker_failed += 1
        if measured_here > 0:
            docs_measured += 1
            if is_number(doc["open_ms"]):
                latency["open"].append(float(doc["open_ms"]))
            if is_number(doc["peak_mib"]):
                peaks.append(float(doc["peak_mib"]))

    pages_planned = sum(len(doc["pages_planned"]) for doc in doc_records)
    by_stage = {stage: 0 for stage in FAILURE_STAGES}
    for failure in failures:
        stage = failure["stage"]
        by_stage[stage] = by_stage.get(stage, 0) + 1
    by_reason = dict(sorted(Counter(failure["reason"] for failure in failures).items()))

    glyph_stats = distribution(glyphs)
    if glyph_stats is not None:
        glyph_stats["sum"] = int(sum(glyphs))
        glyph_stats["pages_with_missing"] = sum(1 for value in glyphs if value > 0)

    caches = [doc["cache"] for doc in doc_records]
    resume = {
        "workers_run": sum(1 for cache in caches if not cache["worker_reused"]),
        "workers_reused": sum(1 for cache in caches if cache["worker_reused"]),
        "quality_entries_computed": sum(cache["quality_entries_computed"] for cache in caches),
        "quality_entries_reused": sum(cache["quality_entries_reused"] for cache in caches),
        "failure_records_reused": sum(1 for cache in caches if cache["failure_record_reused"]),
    }

    return {
        "docs_planned": len(doc_records),
        "docs_complete": docs_complete,
        "docs_incomplete": len(doc_records) - docs_complete,
        "docs_worker_failed": docs_worker_failed,
        "docs_measured": docs_measured,
        "pages_planned": pages_planned,
        "pages_measured": pages_ok + pages_metrics_failed,
        "pages_ok": pages_ok,
        "pages_metrics_failed": pages_metrics_failed,
        "pages_failed": pages_failed,
        "failures_total": len(failures),
        "failures_by_stage": by_stage,
        "failures_by_reason": by_reason,
        "warnings_total": sum(len(doc["warnings"]) for doc in doc_records),
        "resume": resume,
        "latency_ms": {
            "open": distribution(latency["open"]),
            "render": distribution(latency["render"]),
            "extract": distribution(latency["extract"]),
            "search": distribution(latency["search"]),
            "repeat": distribution(latency["repeat"]),
            "repeat_over_render": distribution(latency["repeat_over_render"]),
        },
        "peak_mib": distribution(peaks),
        "quality": {
            "mae": distribution(mae),
            "cer": distribution(cer),
            "missing_glyphs": glyph_stats,
        },
        "search": {
            "pages_measured": len(hits),
            "pages_not_applicable": search_na_count,
            "pages_with_hits": sum(1 for value in hits if value > 0),
            "total_hits": int(sum(hits)) if hits else None,
            "hits": distribution(hits),
        },
        "search_recall": summarize_search_recall(doc_records),
    }


COHORTS = ("encrypted", "unencrypted", "unknown")


def _cohort_of(doc: Mapping[str, Any]) -> str:
    encrypted = doc.get("encrypted")
    if encrypted is True:
        return "encrypted"
    if encrypted is False:
        return "unencrypted"
    return "unknown"


def assemble_report(
    plan_doc: Mapping[str, Any],
    doc_records: Sequence[Mapping[str, Any]],
    config: Mapping[str, Any],
    environment: Mapping[str, Any],
    started_at: str,
    duration_s: float,
    fingerprints: Mapping[str, str] | None = None,
    fp_context: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    """Build the report: totals, per-cohort totals (encrypted vs not), failures, docs, manifest."""
    failures = collect_failures(doc_records)
    summary = summarize(doc_records, failures)
    plan_complete = bool(plan_doc["plan"]["complete"])
    all_pages_ok = summary["pages_ok"] == summary["pages_planned"]

    # Bookkeeping invariants: every planned page is either ok, quality-failed or failed,
    # and each non-ok page appears exactly once in the failures list.
    if summary["pages_ok"] + summary["pages_metrics_failed"] + summary["pages_failed"] != summary["pages_planned"]:
        raise RuntimeError("page accounting invariant violated")
    if summary["pages_planned"] != plan_doc["plan"]["pages_selected"]:
        raise RuntimeError("report pages do not match the plan")
    if len(failures) != summary["pages_metrics_failed"] + summary["pages_failed"]:
        raise RuntimeError("failure accounting invariant violated")

    cohorts: dict[str, Any] = {}
    for cohort in COHORTS:
        members = [doc for doc in doc_records if _cohort_of(doc) == cohort]
        member_ids = {doc["id"] for doc in members}
        cohort_failures = [failure for failure in failures if failure["doc"] in member_ids]
        cohorts[cohort] = summarize(members, cohort_failures) if members else None
    summary["cohorts"] = cohorts

    context = dict(fp_context or {})
    manifest = {
        "corpus_sha256": plan_doc["corpus"].get("content_sha256"),
        "plan_sha256": plan_doc.get("plan_sha256"),
        "state_schema": STATE_SCHEMA,
        "inputs": {
            "lib_sha256": context.get("lib_sha256"),
            "worker_sha256": context.get("worker_sha256"),
            "metrics_sha256": context.get("metrics_sha256"),
            "coordinator_sha256": (config.get("coordinator") or {}).get("sha256"),
            "reference": context.get("reference"),
            "python": context.get("python"),
            "platform": {
                "system": (context.get("platform") or {}).get("system"),
                "machine": (context.get("platform") or {}).get("machine"),
            },
            "jobs": context.get("jobs"),
            "allocation_method": context.get("allocation_method"),
            "render_only_policy": context.get("render_only_policy"),
            "reference_query_policy": context.get("reference_query_policy"),
        },
        "fingerprints": dict(fingerprints or {}),
    }

    return {
        "schema": REPORT_SCHEMA,
        "generated_at": iso_now(),
        "started_at": started_at,
        "duration_s": round(float(duration_s), 3),
        "complete": bool(plan_complete and all_pages_ok),
        "plan_complete": plan_complete,
        "all_pages_ok": all_pages_ok,
        "manifest": manifest,
        "config": dict(config),
        "environment": dict(environment),
        "corpus": plan_doc["corpus"],
        "plan": plan_doc["plan"],
        "summary": summary,
        "failures": failures,
        "docs": [dict(doc) for doc in doc_records],
    }


def environment_info() -> dict[str, Any]:
    ram_mib = None
    try:
        if hasattr(os, "sysconf") and "SC_PHYS_PAGES" in os.sysconf_names and "SC_PAGE_SIZE" in os.sysconf_names:
            ram_mib = round(os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES") / (1024.0 * 1024.0), 1)
    except (ValueError, OSError):
        pass
    return {
        "platform": platform.platform(),
        "system": platform.system(),
        "release": platform.release(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
        "ram_mib": ram_mib,
        "python": platform.python_version(),
        "python_implementation": platform.python_implementation(),
    }


def _fmt_dist(stats: Mapping[str, Any] | None, keys: Sequence[str] = ("p50", "p95", "p99", "max")) -> str:
    if not stats:
        return "n/a"
    return " ".join(f"{key}={stats[key]}" for key in keys)


def format_summary(report: Mapping[str, Any], report_path: str) -> str:
    summary = report["summary"]
    latency = summary["latency_ms"]
    state = "COMPLETE" if report["complete"] else "INCOMPLETE"
    lines = [
        f"manuals benchmark [{state}]: {summary['docs_complete']}/{summary['docs_planned']} docs complete, "
        f"{summary['pages_ok']}/{summary['pages_planned']} pages ok, {summary['pages_metrics_failed']} quality failed, "
        f"{summary['pages_failed']} failed",
        f"  latency ms ({summary['pages_measured']} measured pages): "
        f"render[{_fmt_dist(latency['render'])}] extract[{_fmt_dist(latency['extract'])}] "
        f"search[{_fmt_dist(latency['search'])}] repeat[{_fmt_dist(latency['repeat'])}]",
        f"  docs ({summary['docs_measured']} measured): open_ms[{_fmt_dist(latency['open'], ('p50', 'p95', 'max'))}] "
        f"repeat/render[{_fmt_dist(latency['repeat_over_render'], ('p50', 'p95', 'max'))}] "
        f"peak_mib[{_fmt_dist(summary['peak_mib'], ('p50', 'p95', 'max'))}]",
        f"  quality: mae[{_fmt_dist(summary['quality']['mae'])}] cer[{_fmt_dist(summary['quality']['cer'])}] "
        f"missing_glyphs[{_fmt_dist(summary['quality']['missing_glyphs'])}]",
    ]
    glyphs = summary["quality"]["missing_glyphs"]
    if glyphs:
        lines.append(f"  missing glyphs: {glyphs['pages_with_missing']} page(s) affected, {glyphs['sum']} total")
    recall = summary.get("search_recall") or {}
    if recall:
        query_rate = "n/a" if recall["recall"] is None else f"{recall['recall']:.4f}"
        page_rate = "n/a" if recall["page_recall"] is None else f"{recall['page_recall']:.4f}"
        lines.append(
            f"  search recall (independent reference queries): recall={query_rate} "
            f"({recall['queries_found']}/{recall['queries_evaluated']} queries, "
            f"{recall['queries_inconclusive']} inconclusive, {recall['queries_errored']} errored), "
            f"page_recall={page_rate} ({recall['pages_with_any_found']}/{recall['pages_evaluated']} pages), "
            f"excluded pages={recall['pages_not_evaluated']} {recall['excluded_by_reason']}"
        )
    for cohort_name in COHORTS:
        cohort = (summary.get("cohorts") or {}).get(cohort_name)
        if not cohort:
            continue
        lines.append(
            f"  cohort {cohort_name}: {cohort['docs_complete']}/{cohort['docs_planned']} docs complete, "
            f"{cohort['pages_ok']}/{cohort['pages_planned']} pages ok, {cohort['pages_metrics_failed']} quality failed, "
            f"{cohort['pages_failed']} failed; failures {cohort['failures_by_reason']}; "
            f"mae[{_fmt_dist(cohort['quality']['mae'], ('p50', 'p95', 'max'))}] "
            f"cer[{_fmt_dist(cohort['quality']['cer'], ('p50', 'p95', 'max'))}]"
        )
    resume = summary["resume"]
    lines.append(
        f"  resume: workers run={resume['workers_run']} reused={resume['workers_reused']}; "
        f"quality computed={resume['quality_entries_computed']} reused={resume['quality_entries_reused']}; "
        f"cached failure records reused={resume['failure_records_reused']}"
    )
    if report["failures"]:
        lines.append(
            f"  failures: {summary['failures_total']} by stage {summary['failures_by_stage']} "
            f"by reason {summary['failures_by_reason']}"
        )
    if not report["plan_complete"]:
        plan = report["plan"]
        lines.append(f"  plan shortfall: docs -{plan['docs_shortfall']}, pages -{plan['pages_shortfall']}")
    lines.append(f"  report: {report_path} (wall {report['duration_s']} s)")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Tooling discovery
# ---------------------------------------------------------------------------

def tool_version(exe: str | None) -> str:
    if not exe:
        return "missing"
    try:
        proc = subprocess.run(
            [exe, "-v"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=TOOL_VERSION_TIMEOUT_S,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        return f"unknown ({type(exc).__name__})"
    text = proc.stdout.decode("utf-8", "replace")
    for line in text.splitlines():
        if line.strip():
            return short_text(line, 120)
    return "unknown"


def reference_info(pdfinfo_exe: str) -> dict[str, dict[str, Any]]:
    """Locate Poppler tools and their versions (reference renderer/text for metrics)."""
    info: dict[str, dict[str, Any]] = {}
    for name in ("pdfinfo", "pdftoppm", "pdftotext"):
        exe = pdfinfo_exe if name == "pdfinfo" else shutil.which(name)
        info[name] = {"path": exe, "version": tool_version(exe)}
    return info


# ---------------------------------------------------------------------------
# Orchestration
# ---------------------------------------------------------------------------

def _run_pool(
    tasks: Sequence[Mapping[str, Any]],
    fn: Callable[[Mapping[str, Any]], Any],
    max_workers: int,
    name: str,
    on_done: Callable[[Any], None],
    kill_workers_on_error: bool,
) -> None:
    """Run tasks on a thread pool; on interrupt or error abort and kill workers."""
    if not tasks:
        return
    executor = concurrent.futures.ThreadPoolExecutor(max_workers=max_workers, thread_name_prefix=name)
    try:
        futures = [executor.submit(fn, task) for task in tasks]
        for future in concurrent.futures.as_completed(futures):
            on_done(future.result())
    except BaseException:
        ABORT.set()
        if kill_workers_on_error:
            kill_active_workers()
        executor.shutdown(wait=True, cancel_futures=True)
        raise
    else:
        executor.shutdown(wait=True)


def _validate_args(args: argparse.Namespace) -> None:
    if args.target_docs < 1:
        raise ConfigError("--target-docs must be >= 1")
    if args.target_pages < 1:
        raise ConfigError("--target-pages must be >= 1")
    if args.jobs < 1:
        raise ConfigError("--jobs must be >= 1")
    if args.metrics_jobs < 1:
        raise ConfigError("--metrics-jobs must be >= 1")
    if not (args.timeout_s > 0) or not math.isfinite(args.timeout_s):
        raise ConfigError("--timeout must be a positive number of seconds")
    if args.kill_grace < 0 or not math.isfinite(args.kill_grace):
        raise ConfigError("--kill-grace must be >= 0 seconds")
    if args.page_allocation not in ALLOCATION_METHOD_NAMES:
        raise ConfigError("--page-allocation must be one of: " + ", ".join(ALLOCATION_METHODS))
    if not args.plan_only and not args.lib:
        raise ConfigError("--lib PATH is required (path to libkret_pdf_engine.so)")


def run_benchmark(args: argparse.Namespace) -> int:
    emit = (lambda message: None) if args.quiet else log
    ABORT.clear()
    started_wall = time.monotonic()
    started_at = iso_now()

    _validate_args(args)
    roots = prepare_roots(args.corpus)
    pdfinfo_exe = shutil.which("pdfinfo")
    if not pdfinfo_exe:
        raise ConfigError("Poppler 'pdfinfo' was not found on PATH; it is required to count pages before selecting them")

    runtime: dict[str, Any] | None = None
    if not args.plan_only:
        runtime = prepare_runtime(args, emit)

    plan_doc = build_plan(roots, args.target_docs, args.target_pages, args.seed, pdfinfo_exe, args.page_allocation)
    if args.plan_only:
        sys.stdout.write(json.dumps(plan_doc, indent=2, ensure_ascii=False) + "\n")
        return 0
    assert runtime is not None
    if not plan_doc["plan"]["complete"] and not args.allow_partial:
        raise ConfigError(shortfall_message(plan_doc))

    docs: list[dict[str, Any]] = plan_doc["docs"]
    docs_by_id = {doc["id"]: doc for doc in docs}
    output_dir: str = runtime["output_dir"]
    cfg: dict[str, Any] = runtime["cfg"]
    fp_context: dict[str, Any] = runtime["fp_context"]
    metrics_module = runtime["metrics_module"]
    plan_stats = plan_doc["plan"]
    emit(
        f"manuals bench: {plan_stats['docs_selected']} docs / {plan_stats['pages_selected']} pages selected "
        f"(targets {args.target_docs}/{args.target_pages}, allocation={plan_stats['page_selection']['allocation']}, "
        f"pages/doc {plan_stats['pages_per_doc']['min']}-{plan_stats['pages_per_doc']['max']}, "
        f"plan complete={plan_stats['complete']}); "
        f"{plan_doc['corpus']['pdfs_found']} PDF(s) found, {plan_doc['corpus']['distinct_docs']} distinct, "
        f"{plan_doc['corpus']['usable_docs']} usable, {plan_doc['corpus']['encrypted_docs']} encrypted "
        f"({plan_doc['corpus']['copy_restricted_docs']} copy:no), plan sha256 {plan_doc['plan_sha256'][:12]}"
    )

    # ---- Decide, per document, what can be reused and what must run ----------
    states: dict[str, dict[str, Any]] = {}
    caches: dict[str, dict[str, Any]] = {}
    measure_tasks: list[dict[str, Any]] = []
    fingerprints = {doc["id"]: doc_fingerprint(doc, fp_context) for doc in docs}
    reused_workers = 0
    for doc in docs:
        doc_id = doc["id"]
        fingerprint = fingerprints[doc_id]
        state_path = os.path.join(output_dir, "work", doc_id, "state.json")
        state = None if args.force else load_state(state_path)
        if state is not None and state.get("fingerprint") != fingerprint:
            state = None
        cache = _fresh_cache()
        if state is None:
            measure_tasks.append({"doc": doc, "fingerprint": fingerprint, "cfg": cfg})
            continue
        worker = state["worker"]
        worker_pages = worker.get("pages") or {}
        all_pages_measured = all(
            isinstance(worker_pages.get(str(page)), dict) and worker_pages[str(page)].get("status") == "ok"
            for page in doc["pages"]
        )
        if worker["worker_status"] == "ok" and all_pages_measured:
            # Valid measurements from a previous run: keep them, reuse successful
            # quality entries and recompute only missing / previously failed ones.
            cache["worker_reused"] = True
        elif args.reuse_failures:
            # Keep the cached failure record as-is (no worker, no compare retries).
            cache["worker_reused"] = True
            cache["failure_record_reused"] = not bool(state.get("complete"))
        else:
            # Failed or partial worker output: retry from scratch in this run.
            measure_tasks.append({"doc": doc, "fingerprint": fingerprint, "cfg": cfg})
            continue
        states[doc_id] = state
        caches[doc_id] = cache
        reused_workers += 1

    # ---- Measure phase: one isolated worker subprocess per task --------------
    total_docs = len(docs)
    measure_done = {"count": 0}

    def on_measure_done(result: tuple[str, str, Any]) -> None:
        doc_id, outcome, payload = result
        if outcome == "aborted":
            return
        doc = docs_by_id[doc_id]
        states[doc_id] = payload
        caches[doc_id] = _fresh_cache()
        measure_done["count"] += 1
        worker = payload["worker"]
        measured = sum(1 for entry in worker["pages"].values() if entry.get("status") == "ok")
        line = (
            f"[measure {measure_done['count']}/{len(measure_tasks)}] {doc_id} {doc['relpath']}: "
            f"worker={worker['worker_status']} measured {measured}/{len(doc['pages'])} page(s) "
            f"in {worker.get('duration_ms')} ms"
        )
        if doc.get("copy_restricted"):
            line += f" [render-only {RENDER_ONLY_ENV}=1, copy:no]"
        if worker.get("error"):
            line += f" ({short_text(worker['error'], 200)})"
        emit(line)

    if measure_tasks:
        emit(
            f"measure phase: {len(measure_tasks)} worker run(s), {reused_workers} doc(s) reused from cache, "
            f"jobs={args.jobs}, timeout={args.timeout_s:g} s per worker"
        )
        _run_pool(measure_tasks, measure_doc, args.jobs, "bench-measure", on_measure_done, kill_workers_on_error=True)
    elif reused_workers:
        emit(f"measure phase: all {reused_workers} doc(s) reused from cache, no worker run")

    missing_states = [doc["id"] for doc in docs if doc["id"] not in states]
    if missing_states:
        raise RuntimeError(f"internal error: no state for {missing_states[:5]}")

    # ---- Quality phase: metrics.compare after all timing measurements --------
    quality_tasks: list[dict[str, Any]] = []
    pending: Counter[str] = Counter()
    for doc in docs:
        doc_id = doc["id"]
        state = states[doc_id]
        cache = caches[doc_id]
        worker = state["worker"]
        if worker["worker_status"] != "ok":
            continue
        worker_pages = worker.get("pages") or {}
        quality = state["quality"]
        for page in doc["pages"]:
            key = str(page)
            entry = worker_pages.get(key)
            if not isinstance(entry, dict) or entry.get("status") != "ok":
                continue  # page was not measured, nothing to score
            cached = quality.get(key)
            if isinstance(cached, dict) and not cached.get("error"):
                cache["quality_entries_reused"] += 1
                continue
            if isinstance(cached, dict) and cached.get("error") and args.reuse_failures:
                cache["quality_entries_reused"] += 1
                continue
            cache["quality_entries_computed"] += 1
            pending[doc_id] += 1
            worker_dir = os.path.join(output_dir, "work", doc_id, "worker")
            quality_tasks.append({
                "doc_id": doc_id,
                "page": page,
                # Copy-restricted pages run render-only: no N.txt exists and
                # metrics.compare skips CER from the PDF's permissions.
                "require_txt": not bool(doc.get("copy_restricted")),
                "pdf_path": doc["path"],
                "png_path": os.path.join(worker_dir, f"{page}.png"),
                "txt_path": os.path.join(worker_dir, f"{page}.txt"),
                "metrics": metrics_module,
            })

    quality_done = {"count": 0, "docs": 0}

    def on_quality_done(result: tuple[str, int, dict[str, Any] | None]) -> None:
        doc_id, page, entry = result
        if entry is None:
            return
        doc = docs_by_id[doc_id]
        state = states[doc_id]
        state["quality"][str(page)] = entry
        pending[doc_id] -= 1
        quality_done["count"] += 1
        if pending[doc_id] == 0:
            state["complete"] = _state_complete(state["worker"], state["quality"], doc["pages"])
            save_state(os.path.join(output_dir, "work", doc_id, "state.json"), state)
            quality_done["docs"] += 1
            pages = build_page_records(doc, state)
            ok_pages = sum(1 for item in pages if item["status"] == "ok")
            scored_pages = sum(1 for item in pages if item["status"] in MEASURED_STATUSES)
            emit(
                f"[quality {quality_done['docs']}/{len(pending)}] {doc_id} {doc['relpath']}: "
                f"{ok_pages}/{scored_pages} measured page(s) scored, complete={state['complete']}"
            )

    if quality_tasks:
        emit(
            f"quality phase: {len(quality_tasks)} page compare(s) across {len(pending)} doc(s) with "
            f"{args.metrics_jobs} thread(s)"
        )
        _run_pool(quality_tasks, quality_task, args.metrics_jobs, "bench-quality", on_quality_done, kill_workers_on_error=False)
    else:
        emit("quality phase: nothing to compare, all measured pages already scored or none measured")

    # ---- Report ---------------------------------------------------------------
    doc_records = [
        build_doc_record(doc, states[doc["id"]], caches[doc["id"]], fingerprints[doc["id"]])
        for doc in docs
    ]
    report = assemble_report(
        plan_doc,
        doc_records,
        runtime["config"],
        environment_info(),
        started_at=started_at,
        duration_s=time.monotonic() - started_wall,
        fingerprints=fingerprints,
        fp_context=fp_context,
    )
    report_path = os.path.join(output_dir, "report.json")
    atomic_write_json(report_path, report)
    emit(format_summary(report, report_path))
    return 0 if report["complete"] else 1


def prepare_runtime(args: argparse.Namespace, emit: Callable[[str], None]) -> dict[str, Any]:
    """Validate tools and inputs that a real (non plan-only) run needs, before the corpus scan."""
    lib_path = os.path.abspath(os.path.expanduser(args.lib))
    if not os.path.isfile(lib_path):
        raise ConfigError(f"--lib is not a file: {args.lib}")
    worker_path = os.path.abspath(os.path.join(SCRIPT_DIR, WORKER_NAME))
    if not os.path.isfile(worker_path):
        raise ConfigError(f"{WORKER_NAME} not found next to run.py: {worker_path}")
    metrics_path = os.path.abspath(os.path.join(SCRIPT_DIR, METRICS_NAME))
    if not os.path.isfile(metrics_path):
        raise ConfigError(f"{METRICS_NAME} not found next to run.py: {metrics_path}")

    try:
        lib_sha, _ = sha256_file(lib_path)
        worker_sha, _ = sha256_file(worker_path)
        metrics_sha, _ = sha256_file(metrics_path)
        coordinator_sha, _ = sha256_file(os.path.abspath(__file__))
    except OSError as exc:
        raise ConfigError(f"cannot read benchmark input: {type(exc).__name__}: {exc}") from exc

    metrics_module = load_metrics_module(metrics_path)

    output_dir = os.path.abspath(os.path.expanduser(args.output))
    try:
        os.makedirs(output_dir, exist_ok=True)
    except OSError as exc:
        raise ConfigError(f"cannot create --output directory {args.output}: {exc}") from exc
    if not os.path.isdir(output_dir):
        raise ConfigError(f"--output is not a directory: {args.output}")

    reference = reference_info(shutil.which("pdfinfo") or "pdfinfo")
    reference_query_policy = dict(REFERENCE_QUERY_POLICY_DEFAULTS)
    for key, attr in (
        ("max_queries_per_page", "SEARCH_QUERY_MAX_PER_PAGE"),
        ("min_token_length", "SEARCH_QUERY_MIN_LENGTH"),
        ("max_token_length", "SEARCH_QUERY_MAX_CHARS"),
    ):
        value = getattr(metrics_module, attr, None)
        if isinstance(value, int) and not isinstance(value, bool) and value > 0:
            reference_query_policy[key] = value
    derive_reference_queries = getattr(metrics_module, "derive_reference_queries", None)
    if not callable(derive_reference_queries):
        derive_reference_queries = None
    worker_env = os.environ.copy()
    worker_env["PYTHONDONTWRITEBYTECODE"] = "1"
    # Never let an inherited render-only flag leak into a normal worker run; it
    # is added per document below, only for copy-restricted PDFs.
    worker_env.pop(RENDER_ONLY_ENV, None)

    # Everything here changes what a cached per-document state means.  When any
    # input changes (library, worker, metrics, coordinator validation schema,
    # Poppler tool versions, Python, platform, job count, allocation or the
    # copy-restricted render-only policy) the fingerprint changes and the
    # document is measured again instead of reusing stale results.
    fp_context = {
        "state_schema": STATE_SCHEMA,
        "lib_sha256": lib_sha,
        "worker_sha256": worker_sha,
        "metrics_sha256": metrics_sha,
        "reference": {name: entry["version"] for name, entry in reference.items()},
        "jobs": args.jobs,
        "allocation_method": ALLOCATION_METHOD_NAMES[args.page_allocation],
        "render_only_policy": RENDER_ONLY_POLICY,
        "reference_query_policy": reference_query_policy,
        "python": {"executable": sys.executable, "version": platform.python_version()},
        "platform": {
            "system": platform.system(),
            "machine": platform.machine(),
            "node": platform.node(),
        },
    }
    config = {
        "corpus": [os.path.abspath(os.path.expanduser(raw)) for raw in args.corpus],
        "output": output_dir,
        "lib": {"path": lib_path, "sha256": lib_sha},
        "worker": {"path": worker_path, "sha256": worker_sha},
        "metrics": {"path": metrics_path, "sha256": metrics_sha},
        "coordinator": {"path": os.path.abspath(__file__), "sha256": coordinator_sha},
        "python": {"executable": sys.executable, "version": platform.python_version()},
        "reference": reference,
        "target_docs": args.target_docs,
        "target_pages": args.target_pages,
        "seed": args.seed,
        "page_allocation": args.page_allocation,
        "jobs": args.jobs,
        "metrics_jobs": args.metrics_jobs,
        "timeout_s": args.timeout_s,
        "kill_grace_s": args.kill_grace,
        "render_only_policy": dict(RENDER_ONLY_POLICY),
        "reference_query_policy": reference_query_policy,
        "allow_partial": bool(args.allow_partial),
        "force": bool(args.force),
        "reuse_failures": bool(args.reuse_failures),
        "argv": list(sys.argv),
    }
    cfg = {
        "output_dir": output_dir,
        "python": sys.executable,
        "worker_path": worker_path,
        "lib_path": lib_path,
        "timeout_s": float(args.timeout_s),
        "kill_grace_s": float(args.kill_grace),
        "worker_env": worker_env,
        "derive_reference_queries": derive_reference_queries,
        "reference_query_policy": reference_query_policy,
    }
    return {
        "output_dir": output_dir,
        "metrics_module": metrics_module,
        "config": config,
        "fp_context": fp_context,
        "cfg": cfg,
    }


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="run.py",
        description=(
            "Reproducible BestPDF manuals benchmark: selects 100 real technical PDFs and 1000 unique "
            "pages from a corpus, measures worker.py (LIB) pages in isolated subprocesses, scores quality "
            "with metrics.compare and writes <output>/report.json."
        ),
        epilog=(
            "examples:\n"
            "  run.py --corpus corpus/ --lib engine/build/libkret_pdf_engine.so\n"
            "  run.py --corpus corpus/ --lib ../engine/build/libkret_pdf_engine.so --output /tmp/run1 --plan-only\n"
            "  run.py --corpus a/ --corpus b/ --lib LIB --jobs 1 --metrics-jobs 4 --timeout 300\n"
            "Exit codes: 0 complete, 1 report written but incomplete, 2 configuration error, 130 interrupted."
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--corpus", action="append", required=True, metavar="DIR",
        help="corpus directory scanned recursively for *.pdf (case-insensitive); repeat to merge several roots",
    )
    parser.add_argument(
        "--lib", metavar="PATH", default=None,
        help="engine shared library passed to worker.py as LIB (e.g. engine/build/libkret_pdf_engine.so); "
             "required unless --plan-only",
    )
    parser.add_argument(
        "--output", metavar="DIR", default=DEFAULT_OUTPUT,
        help=f"output folder for report.json and work/ (default: {DEFAULT_OUTPUT})",
    )
    parser.add_argument(
        "--target-docs", type=int, default=DEFAULT_TARGET_DOCS, metavar="N",
        help=f"distinct PDFs to benchmark (default: {DEFAULT_TARGET_DOCS})",
    )
    parser.add_argument(
        "--target-pages", type=int, default=DEFAULT_TARGET_PAGES, metavar="N",
        help=f"unique pages to benchmark in total (default: {DEFAULT_TARGET_PAGES})",
    )
    parser.add_argument(
        "--seed", type=int, default=DEFAULT_SEED, metavar="N",
        help=f"seed for document sampling when more docs exist than --target-docs (default: {DEFAULT_SEED}); "
             "page selection itself is seedless and deterministic",
    )
    parser.add_argument(
        "--page-allocation", choices=ALLOCATION_METHODS, default=DEFAULT_ALLOCATION,
        help="how the page budget is shared across the selected docs: 'even' (default) gives every doc the same "
             "share (10 pages each for 100 docs / 1000 pages) and redistributes the surplus of docs shorter than "
             "that share to docs with room; 'proportional' shares in proportion to page count, at least 1 per doc",
    )
    parser.add_argument(
        "--jobs", type=int, default=DEFAULT_JOBS, metavar="N",
        help=f"worker subprocesses run at once (default: {DEFAULT_JOBS}; keep at 1 for clean latency numbers)",
    )
    parser.add_argument(
        "--metrics-jobs", type=int, default=DEFAULT_METRICS_JOBS, metavar="N",
        help=f"threads calling metrics.compare in the quality phase (default: {DEFAULT_METRICS_JOBS})",
    )
    parser.add_argument(
        "--timeout", dest="timeout_s", type=float, default=DEFAULT_TIMEOUT_S, metavar="SECONDS",
        help=f"wall-clock limit per worker.py invocation before its process group is killed (default: {DEFAULT_TIMEOUT_S:g})",
    )
    parser.add_argument(
        "--kill-grace", type=float, default=DEFAULT_KILL_GRACE_S, metavar="SECONDS",
        help=f"seconds between SIGTERM and SIGKILL on timeout (default: {DEFAULT_KILL_GRACE_S:g})",
    )
    parser.add_argument(
        "--allow-partial", action="store_true",
        help="run even if the corpus cannot supply the requested docs/pages (report stays marked incomplete)",
    )
    parser.add_argument(
        "--force", action="store_true",
        help="ignore cached per-document state and re-run every worker and compare",
    )
    parser.add_argument(
        "--reuse-failures", action="store_true",
        help="on resume, keep cached failures (failed workers and failed compares) instead of retrying them",
    )
    parser.add_argument(
        "--plan-only", action="store_true",
        help="print the deterministic selection plan as JSON and exit; no workers, no report",
    )
    parser.add_argument(
        "--quiet", action="store_true",
        help="suppress progress lines and the final summary on stderr/stdout",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return run_benchmark(args)
    except ConfigError as exc:
        print(f"run.py: error: {exc}", file=sys.stderr)
        return 2
    except KeyboardInterrupt:
        print(
            "run.py: interrupted; finished documents stay cached under <output>/work and are reused on the next run",
            file=sys.stderr,
        )
        return 130


if __name__ == "__main__":
    sys.exit(main())
