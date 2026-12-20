#!/usr/bin/env python3
"""Public-API benchmark worker for a single PDF.

Usage:
    python worker.py LIB PDF PAGES OUTDIR

PAGES is a comma-separated list of 1-based page numbers.  For every page the
worker writes OUTDIR/<page>.png and OUTDIR/<page>.txt and records timings in
OUTDIR/result.json.  All PDF work goes through the public C API in
include/kret_pdf_engine.h; only the Python standard library is used.

Environment:
    BP_MANUAL_RENDER_ONLY=1
        Render-only mode, used for copy-restricted (copy:no) documents.
        Opening, page geometry, the first render, OUTDIR/<page>.png and the
        second timing render are unchanged, but bp_extract_text and
        bp_search_text are never called and no OUTDIR/<page>.txt is written.
        Every page entry then carries ``"text_skipped": true`` with
        extract_ms, search_ms, search_hits, search_term, search_target_hits,
        extract_rc and search_rc left null, while render_ms, repeat_ms and
        repeat_rc stay measured for every rendered page.  result.json also
        carries a top-level ``"text_skipped": true``.  Unset, empty or 0
        selects the full benchmark (``"text_skipped": false`` on every page
        and at the top level); any other value is rejected with exit code 2.

Reference-derived search recall (non render-only runs only):
    When OUTDIR contains ``reference-queries.json`` written by the
    coordinator, the worker runs those independently derived queries (Poppler
    ``pdftotext`` text of the same page, never the engine's own extract)
    through ``bp_search_text`` *after* every timed phase and after the second
    render, so the existing render/extract/search timings and hit counts are
    unchanged.  ``result.json`` then carries a top-level
    ``"reference_search": {"pages": {"<page>": {"queries", "found", "missed",
    "inconclusive", "errors"}}}`` (counts only, no query text).  A query is
    ``found`` when at least one hit is on the target page and ``inconclusive``
    when the engine hit MAX_SEARCH_HITS without a target-page hit.  Render-only
    (copy:no) runs never read the file and never emit ``reference_search``.
"""

from __future__ import annotations

import ctypes
import json
import math
import os
import re
import struct
import sys
import tempfile
import time
import zlib
from collections import Counter


LONG_EDGE = 1200
RENDER_BG_RGBA = 0xFFFFFFFF
MAX_SEARCH_HITS = 1000
OPEN_ERR_CAP = 1024
# Set to "1" to benchmark copy:no documents render-only (see module docstring).
RENDER_ONLY_ENV = "BP_MANUAL_RENDER_ONLY"
REFERENCE_QUERY_FILE = "reference-queries.json"
MAX_REFERENCE_QUERIES_PER_PAGE = 8
MAX_REFERENCE_QUERY_CHARS = 256

_UINT_RE = re.compile(r"[0-9]+")
_TOKEN_RE = re.compile(r"[^\W_]+", re.UNICODE)


# ---------------------------------------------------------------------------
# ctypes declarations (must match include/kret_pdf_engine.h)
# ---------------------------------------------------------------------------

class BpPageBox(ctypes.Structure):
    _fields_ = [
        ("x0", ctypes.c_double),
        ("y0", ctypes.c_double),
        ("x1", ctypes.c_double),
        ("y1", ctypes.c_double),
        ("user_unit", ctypes.c_double),
        ("rotate", ctypes.c_int),
    ]


class BpRenderOpts(ctypes.Structure):
    _fields_ = [
        ("num_threads", ctypes.c_int),
        ("use_viewport", ctypes.c_int),
        ("vx0", ctypes.c_double),
        ("vy0", ctypes.c_double),
        ("vx1", ctypes.c_double),
        ("vy1", ctypes.c_double),
        ("bg_rgba", ctypes.c_uint32),
        ("font_dir", ctypes.c_char_p),
    ]


class BpTextSpan(ctypes.Structure):
    _fields_ = [
        ("text", ctypes.c_char_p),
        ("x0", ctypes.c_double),
        ("y0", ctypes.c_double),
        ("x1", ctypes.c_double),
        ("y1", ctypes.c_double),
        ("font_size", ctypes.c_double),
    ]


class BpSearchHit(ctypes.Structure):
    _fields_ = [
        ("page_idx", ctypes.c_int),
        ("snippet", ctypes.c_char * 256),
        ("x0", ctypes.c_double),
        ("y0", ctypes.c_double),
        ("x1", ctypes.c_double),
        ("y1", ctypes.c_double),
    ]


def load_library(path: str) -> ctypes.CDLL:
    """Load LIB and bind only public API functions used by this worker."""
    # A bare filename that exists in the current directory is a path, but
    # dlopen() would treat it as a soname and search the system directories.
    load_path = os.path.abspath(path) if os.path.exists(path) else path
    lib = ctypes.CDLL(load_path)

    lib.bp_open_file.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_open_file.restype = ctypes.c_void_p

    lib.bp_close.argtypes = [ctypes.c_void_p]
    lib.bp_close.restype = None

    lib.bp_page_count.argtypes = [ctypes.c_void_p]
    lib.bp_page_count.restype = ctypes.c_int

    lib.bp_page_info.argtypes = [
        ctypes.c_void_p,
        ctypes.c_int,
        ctypes.POINTER(BpPageBox),
    ]
    lib.bp_page_info.restype = ctypes.c_int

    lib.bp_render_page.argtypes = [
        ctypes.c_void_p,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.POINTER(BpRenderOpts),
        ctypes.POINTER(ctypes.c_uint8),
    ]
    lib.bp_render_page.restype = ctypes.c_int

    lib.bp_extract_text.argtypes = [
        ctypes.c_void_p,
        ctypes.c_int,
        ctypes.POINTER(ctypes.POINTER(BpTextSpan)),
        ctypes.POINTER(ctypes.c_int),
    ]
    lib.bp_extract_text.restype = ctypes.c_int

    lib.bp_free_text_spans.argtypes = [
        ctypes.POINTER(BpTextSpan),
        ctypes.c_int,
    ]
    lib.bp_free_text_spans.restype = None

    lib.bp_search_text.argtypes = [
        ctypes.c_void_p,
        ctypes.c_char_p,
        ctypes.POINTER(ctypes.POINTER(BpSearchHit)),
        ctypes.POINTER(ctypes.c_int),
        ctypes.c_int,
    ]
    lib.bp_search_text.restype = ctypes.c_int

    lib.bp_free_search_hits.argtypes = [ctypes.POINTER(BpSearchHit)]
    lib.bp_free_search_hits.restype = None

    return lib


# ---------------------------------------------------------------------------
# Small utilities
# ---------------------------------------------------------------------------

def elapsed_ms(t0_ns: int, t1_ns: int) -> float:
    return round((t1_ns - t0_ns) / 1_000_000.0, 3)


def add_error(entry: dict, message: str) -> None:
    if entry["error"]:
        entry["error"] = f"{entry['error']}; {message}"
    else:
        entry["error"] = message


def atomic_write(path: str, data: bytes) -> None:
    """Replace path with data without leaving a half-written file behind."""
    directory = os.path.dirname(path) or "."
    fd, tmp_path = tempfile.mkstemp(prefix=".worker-", dir=directory)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
        os.replace(tmp_path, path)
    except BaseException:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise


def peak_rss_mib():
    """Peak resident set size of this worker process, in MiB."""
    # Linux exposes the true process high-water mark here (KiB).
    try:
        with open("/proc/self/status", "r", encoding="ascii", errors="ignore") as fh:
            for line in fh:
                if line.startswith("VmHWM:"):
                    fields = line.split()
                    if len(fields) >= 2:
                        return round(int(fields[1]) / 1024.0, 3)
    except (OSError, ValueError):
        pass
    try:
        import resource

        usage = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
        if sys.platform == "darwin":
            return round(usage / (1024.0 * 1024.0), 3)
        return round(usage / 1024.0, 3)
    except (ImportError, OSError, ValueError):
        return None


def parse_pages(raw: str) -> list[int]:
    if not raw or not raw.strip():
        raise ValueError("PAGES is empty")
    pages: list[int] = []
    for part in raw.split(","):
        token = part.strip()
        if not token or not _UINT_RE.fullmatch(token):
            raise ValueError(f"invalid page number {part!r}")
        page = int(token)
        if page < 1:
            raise ValueError(f"page numbers are 1-based, got {part!r}")
        pages.append(page)
    if not pages:
        raise ValueError("PAGES is empty")
    return pages


def render_only_requested(env=None) -> bool:
    """Return True when the environment asks for render-only mode.

    BP_MANUAL_RENDER_ONLY=1 turns the mode on; unset, empty or 0 keeps the
    full benchmark.  Any other value raises ValueError rather than being
    guessed at, so a typo cannot silently re-enable text extraction on a
    copy:no document.
    """
    source = os.environ if env is None else env
    raw = source.get(RENDER_ONLY_ENV)
    value = "" if raw is None else raw.strip()
    if value in ("", "0"):
        return False
    if value == "1":
        return True
    raise ValueError(f"{RENDER_ONLY_ENV} must be 1 (render-only) or 0/unset, got {raw!r}")


# ---------------------------------------------------------------------------
# Output encoders
# ---------------------------------------------------------------------------

def write_png_rgba(path: str, width: int, height: int, rgba) -> None:
    """Write a caller-allocated RGBA8888 buffer as an 8-bit RGBA PNG."""
    row_bytes = width * 4
    expected = row_bytes * height
    if len(rgba) != expected:
        raise ValueError(f"RGBA buffer has {len(rgba)} bytes, expected {expected}")

    def png_chunk(tag: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(tag)
        crc = zlib.crc32(payload, crc) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    view = memoryview(rgba).cast("B")
    compressor = zlib.compressobj(level=6)
    parts: list[bytes] = []
    try:
        for y in range(height):
            start = y * row_bytes
            row = view[start:start + row_bytes].tobytes()
            parts.append(compressor.compress(b"\x00" + row))
        parts.append(compressor.flush())
    finally:
        view.release()
    idat = b"".join(parts)
    png = b"".join((
        b"\x89PNG\r\n\x1a\n",
        png_chunk(b"IHDR", ihdr),
        png_chunk(b"IDAT", idat),
        png_chunk(b"IEND", b""),
    ))
    atomic_write(path, png)


def join_extracted_text(span_texts: list[str]) -> str:
    """One extracted span per line, with a trailing newline when non-empty."""
    lines = [text.strip() for text in span_texts if text and text.strip()]
    if not lines:
        return ""
    return "\n".join(lines) + "\n"


def choose_search_term(span_texts: list[str]):
    """Pick one token that is literally present in the extracted text.

    Tokens unique on the page are preferred, then longer tokens, so the search
    query is as distinctive as the page text allows.  The returned string is
    verbatim from a single span, which is the unit bp_search_text matches on.
    """
    tokens: list[str] = []
    for text in span_texts:
        if not text:
            continue
        tokens.extend(_TOKEN_RE.findall(text))
    if not tokens:
        return None

    counts = Counter(token.casefold() for token in tokens)
    for min_len in (3, 2, 1):
        candidates = [(i, token) for i, token in enumerate(tokens) if len(token) >= min_len]
        if not candidates:
            continue
        _, best = min(
            candidates,
            key=lambda item: (
                0 if counts[item[1].casefold()] == 1 else 1,
                -len(item[1]),
                counts[item[1].casefold()],
                item[0],
            ),
        )
        return best
    return None


# ---------------------------------------------------------------------------
# Independent reference-derived search recall (optional second search)
# ---------------------------------------------------------------------------

def load_reference_queries(outdir: str):
    """Load OUTDIR/reference-queries.json, or None when the file is absent.

    The expected shape is ``{"pages": {"<1-based page>": ["term", ...]}}``.
    A malformed file raises ValueError; the caller records that as a recall
    error without invalidating the normal page measurements.
    """
    path = os.path.join(outdir, REFERENCE_QUERY_FILE)
    if not os.path.isfile(path):
        return None
    try:
        with open(path, "r", encoding="utf-8") as fh:
            raw = json.load(fh)
    except (OSError, ValueError) as exc:
        raise ValueError(f"cannot read {REFERENCE_QUERY_FILE}: {type(exc).__name__}: {exc}")
    if not isinstance(raw, dict) or not isinstance(raw.get("pages"), dict):
        raise ValueError(f"{REFERENCE_QUERY_FILE} must be an object with a 'pages' object")
    parsed: dict[int, list[str]] = {}
    for key, terms in raw["pages"].items():
        if not isinstance(key, str) or not _UINT_RE.fullmatch(key):
            raise ValueError(f"invalid page key {key!r} in {REFERENCE_QUERY_FILE}")
        page = int(key)
        if page < 1:
            raise ValueError(f"page keys are 1-based, got {key!r} in {REFERENCE_QUERY_FILE}")
        if not isinstance(terms, list) or not terms or len(terms) > MAX_REFERENCE_QUERIES_PER_PAGE:
            raise ValueError(f"page {page} must have 1..{MAX_REFERENCE_QUERIES_PER_PAGE} query terms")
        clean: list[str] = []
        for term in terms:
            if not isinstance(term, str) or not term.strip() or "\x00" in term:
                raise ValueError(f"page {page} has an invalid query term")
            term = term.strip()
            if len(term) > MAX_REFERENCE_QUERY_CHARS:
                raise ValueError(f"page {page} query term is longer than {MAX_REFERENCE_QUERY_CHARS} characters")
            clean.append(term)
        parsed[page] = clean
    return parsed


def summarize_reference_outcomes(outcomes: list[str]) -> dict:
    """Count query outcomes; no query text is retained."""
    counts = {"queries": len(outcomes), "found": 0, "missed": 0, "inconclusive": 0, "errors": 0}
    field = {"found": "found", "miss": "missed", "inconclusive": "inconclusive", "error": "errors"}
    for outcome in outcomes:
        if outcome not in field:
            raise ValueError(f"unknown reference search outcome {outcome!r}")
        counts[field[outcome]] += 1
    return counts


def search_reference_term(lib: ctypes.CDLL, doc, page_idx: int, term: str) -> str:
    """Run one reference query and classify its outcome as found/miss/inconclusive/error."""
    hits_ptr = ctypes.POINTER(BpSearchHit)()
    count = ctypes.c_int(0)
    rc = int(lib.bp_search_text(
        doc,
        term.encode("utf-8"),
        ctypes.byref(hits_ptr),
        ctypes.byref(count),
        MAX_SEARCH_HITS,
    ))
    try:
        if rc != 0:
            return "error"
        n = int(count.value)
        if n < 0 or n > MAX_SEARCH_HITS:
            raise RuntimeError(f"reference search returned invalid hit count {n}")
        if n == 0:
            return "miss"
        if not hits_ptr:
            raise RuntimeError(f"reference search returned {n} hits with a NULL pointer")
        target = False
        for i in range(n):
            if int(hits_ptr[i].page_idx) == page_idx:
                target = True
                break
        if target:
            return "found"
        if n >= MAX_SEARCH_HITS:
            return "inconclusive"
        return "miss"
    finally:
        if hits_ptr:
            lib.bp_free_search_hits(hits_ptr)


def run_reference_search(lib: ctypes.CDLL, doc, page_count: int,
                         entries: list[dict], reference_queries: dict) -> dict:
    """Search every planned page's reference-derived queries, after timing is done."""
    pages_out: dict[str, dict] = {}
    by_page = {int(entry["page"]): entry for entry in entries}
    for page in sorted(reference_queries):
        entry = by_page.get(page)
        if entry is None or page < 1 or page > page_count or entry.get("error"):
            continue
        outcomes: list[str] = []
        for term in reference_queries[page]:
            try:
                outcomes.append(search_reference_term(lib, doc, page - 1, term))
            except Exception:
                outcomes.append("error")
        pages_out[str(page)] = summarize_reference_outcomes(outcomes)
    return {"pages": pages_out}


# ---------------------------------------------------------------------------
# Page operations
# ---------------------------------------------------------------------------

def new_page_entry(page: int, text_skipped: bool = False) -> dict:
    # Required contract fields come first; the remaining keys are diagnostics.
    return {
        "page": page,
        "render_ms": None,
        "extract_ms": None,
        "search_ms": None,
        "repeat_ms": None,
        "search_hits": None,
        "error": None,
        "text_skipped": bool(text_skipped),
        "search_term": None,
        "search_target_hits": None,
        "render_w": None,
        "render_h": None,
        "render_rc": None,
        "extract_rc": None,
        "search_rc": None,
        "repeat_rc": None,
    }


def fit_render_size(box: BpPageBox):
    """Return (width, height) fitting the rotated page to a 1200 px long edge."""
    raw_w = abs(float(box.x1) - float(box.x0))
    raw_h = abs(float(box.y1) - float(box.y0))
    if not (math.isfinite(raw_w) and math.isfinite(raw_h)):
        return None
    # Mirror the engine's fallback for degenerate boxes before applying rotation.
    if raw_w <= 1e-9:
        raw_w = 612.0
    if raw_h <= 1e-9:
        raw_h = 792.0

    rotation = int(box.rotate) % 360
    if rotation in (90, 270):
        display_w, display_h = raw_h, raw_w
    else:
        display_w, display_h = raw_w, raw_h
    if display_w <= 0.0 or display_h <= 0.0:
        return None

    if display_w >= display_h:
        width = LONG_EDGE
        height = int(round(LONG_EDGE * display_h / display_w))
    else:
        height = LONG_EDGE
        width = int(round(LONG_EDGE * display_w / display_h))
    width = max(1, min(LONG_EDGE, width))
    height = max(1, min(LONG_EDGE, height))
    return width, height


def render_once(lib: ctypes.CDLL, doc, page_idx: int, width: int, height: int,
                opts: BpRenderOpts):
    """Allocate a fresh framebuffer outside the timer, then time one render."""
    rgba = (ctypes.c_uint8 * (width * height * 4))()
    t0 = time.perf_counter_ns()
    rc = lib.bp_render_page(doc, page_idx, width, height, ctypes.byref(opts), rgba)
    t1 = time.perf_counter_ns()
    return int(rc), elapsed_ms(t0, t1), rgba


def extract_span_texts(lib: ctypes.CDLL, doc, page_idx: int):
    """Time bp_extract_text once and return (rc, ms, decoded span texts)."""
    spans_ptr = ctypes.POINTER(BpTextSpan)()
    count = ctypes.c_int(0)
    t0 = time.perf_counter_ns()
    rc = lib.bp_extract_text(doc, page_idx, ctypes.byref(spans_ptr), ctypes.byref(count))
    t1 = time.perf_counter_ns()
    rc = int(rc)
    ms = elapsed_ms(t0, t1)
    n = int(count.value)
    try:
        if rc != 0:
            return rc, ms, []
        if not spans_ptr:
            if n != 0:
                raise RuntimeError(f"text extraction returned {n} spans with a NULL pointer")
            return rc, ms, []
        if n < 0:
            raise RuntimeError(f"text extraction returned negative span count {n}")
        texts: list[str] = []
        for i in range(n):
            raw = spans_ptr[i].text
            texts.append(raw.decode("utf-8", errors="replace") if raw else "")
        return rc, ms, texts
    finally:
        if spans_ptr and n > 0:
            lib.bp_free_text_spans(spans_ptr, n)
        elif spans_ptr:
            lib.bp_free_text_spans(spans_ptr, 0)


def search_page(lib: ctypes.CDLL, doc, page_idx: int, term: str, entry: dict) -> None:
    """Search the document once for term and record total/target-page hits."""
    hits_ptr = ctypes.POINTER(BpSearchHit)()
    count = ctypes.c_int(0)
    query = term.encode("utf-8")
    t0 = time.perf_counter_ns()
    rc = lib.bp_search_text(
        doc,
        query,
        ctypes.byref(hits_ptr),
        ctypes.byref(count),
        MAX_SEARCH_HITS,
    )
    t1 = time.perf_counter_ns()
    rc = int(rc)
    entry["search_rc"] = rc
    try:
        if rc != 0:
            add_error(entry, f"search failed (rc={rc})")
            return
        n = int(count.value)
        if n < 0 or n > MAX_SEARCH_HITS:
            raise RuntimeError(f"search returned invalid hit count {n}")
        target_hits = 0
        if n > 0:
            if not hits_ptr:
                raise RuntimeError(f"search returned {n} hits with a NULL pointer")
            for i in range(n):
                if int(hits_ptr[i].page_idx) == page_idx:
                    target_hits += 1
        entry["search_ms"] = elapsed_ms(t0, t1)
        entry["search_hits"] = n
        entry["search_target_hits"] = target_hits
    finally:
        if hits_ptr:
            lib.bp_free_search_hits(hits_ptr)


def run_first_pass(lib: ctypes.CDLL, doc, entries: list[dict], page_count: int,
                   outdir: str, opts: BpRenderOpts,
                   render_only: bool = False) -> list[tuple[dict, int, int, int]]:
    """Render/extract/search every requested page; return pages to revisit.

    With render_only=True only navigation and rendering happen: extraction,
    the TXT file and search are skipped, so the entry keeps its null
    extract/search fields and reports text_skipped=True.
    """
    revisit: list[tuple[dict, int, int, int]] = []

    for entry in entries:
        page = entry["page"]
        page_idx = page - 1
        if page_idx < 0 or page_idx >= page_count:
            add_error(entry, f"page {page} out of range for document with {page_count} pages")
            continue

        try:
            box = BpPageBox()
            rc = int(lib.bp_page_info(doc, page_idx, ctypes.byref(box)))
            if rc != 0:
                add_error(entry, f"page_info failed (rc={rc})")
                continue
            size = fit_render_size(box)
            if size is None:
                add_error(entry, "page geometry is invalid or non-finite")
                continue
            width, height = size
            entry["render_w"] = width
            entry["render_h"] = height

            # First navigation: render once into a fresh framebuffer.
            rgba = None
            try:
                rc, ms, rgba = render_once(lib, doc, page_idx, width, height, opts)
                entry["render_rc"] = rc
                if rc == 0:
                    entry["render_ms"] = ms
                    revisit.append((entry, page_idx, width, height))
                    try:
                        write_png_rgba(
                            os.path.join(outdir, f"{page}.png"),
                            width,
                            height,
                            rgba,
                        )
                    except Exception as exc:
                        add_error(entry, f"png write failed: {type(exc).__name__}: {exc}")
                else:
                    add_error(entry, f"render failed (rc={rc})")
            finally:
                rgba = None

            if render_only:
                # Copy:no document: the page is already rendered, PNG'd and
                # queued for the second pass above.  Leave bp_extract_text,
                # the TXT file and bp_search_text untouched; the entry's
                # text_skipped flag says so.
                continue

            # Text extraction and TXT output.
            span_texts: list[str] = []
            try:
                rc, ms, span_texts = extract_span_texts(lib, doc, page_idx)
                entry["extract_rc"] = rc
                if rc == 0:
                    entry["extract_ms"] = ms
                    text = join_extracted_text(span_texts)
                    try:
                        atomic_write(
                            os.path.join(outdir, f"{page}.txt"),
                            text.encode("utf-8", errors="replace"),
                        )
                    except Exception as exc:
                        add_error(entry, f"txt write failed: {type(exc).__name__}: {exc}")
                else:
                    add_error(entry, f"text extraction failed (rc={rc})")
            except Exception as exc:
                add_error(entry, f"text extraction error: {type(exc).__name__}: {exc}")

            # Search once, only when extraction produced a searchable token.
            if entry["extract_rc"] == 0:
                term = choose_search_term(span_texts)
                if term is None:
                    entry["search_hits"] = 0
                    entry["search_target_hits"] = 0
                else:
                    entry["search_term"] = term
                    try:
                        search_page(lib, doc, page_idx, term, entry)
                    except Exception as exc:
                        add_error(entry, f"search error: {type(exc).__name__}: {exc}")
        except Exception as exc:
            add_error(entry, f"page processing error: {type(exc).__name__}: {exc}")

    return revisit


def run_second_pass(lib: ctypes.CDLL, doc, revisit: list[tuple[dict, int, int, int]],
                    opts: BpRenderOpts) -> None:
    """Revisit every successfully rendered page and time a fresh render."""
    for entry, page_idx, width, height in revisit:
        try:
            rgba = None
            try:
                rc, ms, rgba = render_once(lib, doc, page_idx, width, height, opts)
                entry["repeat_rc"] = rc
                if rc == 0:
                    entry["repeat_ms"] = ms
                else:
                    add_error(entry, f"repeat render failed (rc={rc})")
            finally:
                rgba = None
        except Exception as exc:
            add_error(entry, f"repeat render error: {type(exc).__name__}: {exc}")


def run_benchmark(lib_path: str, pdf_path: str, pages: list[int], outdir: str,
                  render_only: bool = False) -> dict:
    entries = [new_page_entry(page, text_skipped=render_only) for page in pages]
    result = {
        "open_ms": None,
        "peak_mib": None,
        "text_skipped": bool(render_only),
        "pages": entries,
    }
    # Copy:no documents run render-only: never even read a reference query file.
    reference_queries = None
    reference_load_error = None
    if not render_only:
        try:
            reference_queries = load_reference_queries(outdir)
        except Exception as exc:
            reference_load_error = f"{type(exc).__name__}: {exc}"

    try:
        lib = load_library(lib_path)
    except Exception as exc:
        message = f"library load failed: {type(exc).__name__}: {exc}"
        for entry in entries:
            entry["error"] = message
        return result

    err_buf = ctypes.create_string_buffer(OPEN_ERR_CAP)
    doc = None
    try:
        open_exception = None
        t0 = time.perf_counter_ns()
        try:
            doc = lib.bp_open_file(os.fsencode(pdf_path), err_buf, len(err_buf))
        except Exception as exc:
            open_exception = exc
        t1 = time.perf_counter_ns()
        result["open_ms"] = elapsed_ms(t0, t1)

        if open_exception is not None:
            message = f"open failed: {type(open_exception).__name__}: {open_exception}"
            for entry in entries:
                entry["error"] = message
            return result
        if not doc:
            raw_err = err_buf.value
            detail = raw_err.decode("utf-8", errors="replace").strip() if raw_err else ""
            message = f"open failed: {detail or 'bp_open_file returned NULL'}"
            for entry in entries:
                entry["error"] = message
            return result

        try:
            page_count = int(lib.bp_page_count(doc))
        except Exception as exc:
            message = f"page_count failed: {type(exc).__name__}: {exc}"
            for entry in entries:
                entry["error"] = message
            return result
        if page_count < 0:
            message = f"page_count returned invalid value {page_count}"
            for entry in entries:
                entry["error"] = message
            return result

        # use_viewport=0 fits the full page into the requested size, with the
        # engine honoring /Rotate and /CropBox.  num_threads=0 is API default.
        opts = BpRenderOpts(
            num_threads=0,
            use_viewport=0,
            vx0=0.0,
            vy0=0.0,
            vx1=1.0,
            vy1=1.0,
            bg_rgba=RENDER_BG_RGBA,
            font_dir=None,
        )
        revisit = run_first_pass(lib, doc, entries, page_count, outdir, opts, render_only)
        run_second_pass(lib, doc, revisit, opts)
        # Reference-derived queries are searched last, after every timed phase
        # and the repeated render, so the existing timing/hit fields are not
        # affected by the extra searches.  Render-only runs never search.
        if not render_only and reference_queries is not None:
            try:
                result["reference_search"] = run_reference_search(
                    lib, doc, page_count, entries, reference_queries
                )
            except Exception as exc:
                result["reference_search"] = {
                    "pages": {},
                    "error": f"{type(exc).__name__}: {exc}",
                }
        elif not render_only and reference_load_error is not None:
            result["reference_search"] = {"pages": {}, "error": reference_load_error}
    finally:
        if doc:
            try:
                lib.bp_close(doc)
            except Exception as exc:
                print(f"worker.py: bp_close failed: {exc}", file=sys.stderr)
    return result


def main(argv: list[str]) -> int:
    if len(argv) != 5:
        print("usage: python worker.py LIB PDF PAGES OUTDIR", file=sys.stderr)
        return 2
    lib_path, pdf_path, raw_pages, outdir = argv[1:5]
    try:
        render_only = render_only_requested()
    except ValueError as exc:
        print(f"worker.py: {exc}", file=sys.stderr)
        return 2
    try:
        pages = parse_pages(raw_pages)
    except ValueError as exc:
        print(f"worker.py: {exc}", file=sys.stderr)
        return 2
    try:
        os.makedirs(outdir, exist_ok=True)
    except OSError as exc:
        print(f"worker.py: cannot create output directory {outdir!r}: {exc}", file=sys.stderr)
        return 2

    # Remove stale artifacts for requested pages so a failed page cannot be
    # mistaken for a fresh success from an earlier run.
    for page in set(pages):
        for suffix in (".png", ".txt"):
            try:
                os.unlink(os.path.join(outdir, f"{page}{suffix}"))
            except FileNotFoundError:
                pass
            except OSError:
                pass  # A later write failure is reported in that page's error.

    try:
        result = run_benchmark(lib_path, pdf_path, pages, outdir, render_only)
    except Exception as exc:
        entries = [new_page_entry(page, text_skipped=render_only) for page in pages]
        message = f"worker failed: {type(exc).__name__}: {exc}"
        for entry in entries:
            entry["error"] = message
        result = {
            "open_ms": None,
            "peak_mib": None,
            "text_skipped": bool(render_only),
            "pages": entries,
        }

    result["peak_mib"] = peak_rss_mib()
    try:
        payload = json.dumps(result, indent=2, ensure_ascii=False, allow_nan=False)
        atomic_write(
            os.path.join(outdir, "result.json"),
            (payload + "\n").encode("utf-8", errors="replace"),
        )
    except Exception as exc:
        print(f"worker.py: cannot write result.json: {type(exc).__name__}: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
