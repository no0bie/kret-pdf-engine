#!/usr/bin/env python3
"""Page-level performance attribution for the raw manuals benchmark runs.

WHY
    A candidate run can be slower, or use more RSS, than its baseline for two
    very different reasons, and the gate report mixes them together:

      * pages the baseline rendered blank and the candidate now draws ("newly
        drawn formerly blank pages"). Their candidate render time is real work
        that did not exist in the baseline, so comparing raw means charges the
        whole change to a regression.
      * pages that were already drawn (or already blank) on both sides, where
        the same work is being done and a cost change is like-for-like.

    This tool reads the raw output directories of both runs and separates
    those page classes. The primary metrics stay on ALL measured pages of each
    run, with the same definitions as run.py's summary, so nothing is hidden
    by the split: the like-for-like view is an attribution overlay, never a
    replacement for the gate numbers.

INPUTS
    --baseline DIR   raw run output directory of the baseline run
    --candidate DIR  raw run output directory of the candidate run

    A raw run output directory is what run.py --output produces: report.json
    (schema bestpdf-manuals-bench/v1, with docs[].pages[] per-page records,
    docs[].peak_mib, docs[].relpath/path/sha256) plus the PNG files the page
    records point to (work/<doc>/worker/<page>.png). The path to report.json
    itself is accepted too. Nothing is written into these directories.

    The compact gate summaries (results-*.json, schema
    bestpdf-manuals-gate/v1) and the anonymized arena files are NOT enough:
    they carry no per-page records and no PNGs, and are rejected with exit
    status 2 and an explanation.

    Only raw report.json, the worker PNGs and (optionally) the PDFs are read.
    No network, no git, no state outside an optional --codec-cache file.

PAGE CLASSES (each planned page of either run lands in exactly one)
    like_for_like      Measured in both runs, usable PNGs on both sides, same
                       ink state in both (both drawn, or both blank). Only
                       this class feeds the like-for-like timing deltas.
    newly_drawn        Measured in both runs, baseline PNG has no ink and
                       candidate PNG has ink: a formerly blank page that is
                       now drawn.
    newly_blank        Measured in both runs, baseline PNG has ink and
                       candidate PNG has no ink: content lost, a regression in
                       its own right. Kept out of like_for_like.
    unclassified_ink   Measured in both runs but the ink state cannot be
                       established (PNG path missing from the report, file
                       absent, or unreadable/unsupported PNG). Never guessed
                       into like_for_like; timings still counted as paired.
    unpaired_failed    Planned in both runs, measured in exactly one (the
                       other side failed). No paired delta exists.
    both_failed        Planned in both runs, failed in both.
    only_baseline      Planned in the baseline run only (plans differ).
    only_candidate     Planned in the candidate run only (plans differ).

    "Measured" means the page record status is ok or metrics_error, the same
    MEASURED_STATUSES run.py uses: metrics_error pages keep their timings but
    have no quality values. Worker failures (worker_error, missing_page, ...)
    are not measured.

    Ink test: a PNG has NO ink when every pixel, alpha-composited onto white,
    has 8-bit gray above 200; this is the zero-ink criterion behind metrics.py's
    "candidate PNG contains no ink (blank page)" warning. The PNG decoder is
    built in (8-bit, non-interlaced, gray/RGB/palette/gray+alpha/RGBA, all five
    filters, standard library only). A file that is absent or cannot be decoded
    is missing data, never treated as blank.

WHAT IS COMPUTED
    primary        Per run, over ALL its measured pages and all its measured
                   documents: counts, latency_ms (open, render, extract, search,
                   repeat, repeat_over_render), peak_mib (RSS), quality and
                   search summaries. Identical in definition to the matching
                   fields of the run.py report summary, so the delta between
                   the two sides reproduces the all-pages gate delta.
    counts         Planned/measured/scored pages and documents, the class counts
                   above, paired pages, and the paired-scored count.
    attribution    Per page class: render_ms, extract_ms and repeat_ms per side
                   plus the paired delta (candidate - baseline on the same
                   page), and MAE/CER means over pages scored ok on both sides.
                   contribution_to_paired_mean_delta = bucket sum(delta) divided
                   by the number of pages with a paired value for that metric,
                   so the bucket contributions add up to the paired overall
                   mean delta. (The paired overall view is NOT the primary
                   all-pages metric; it excludes unpaired pages by nature.)
    rss            Worker peak RSS is one number per document process and
                   cannot be split per page. The section reproduces the
                   all-measured-docs distribution per side, the paired document
                   deltas, and groups the paired documents into those with at
                   least one newly drawn page and those without. The document
                   list is sorted by RSS change. This is a group attribution,
                   not proof of what allocated the memory.
    codecs         Optional (--codecs): runs `pdfimages -list` once per document
                   (stdlib subprocess, time-bounded), maps every planned page to
                   the Poppler "enc" codecs of its images (jpeg, jpx, jbig2,
                   ccitt, image, ...; "no_images" when the page has none) and
                   reports per codec: pages, newly drawn / like-for-like /
                   newly blank counts, render and extract paired deltas, and
                   RSS of the documents containing that codec. A page with
                   several codecs is counted under each of them, so codec rows
                   overlap and do not add up to the totals; pages of documents
                   whose pdfimages call failed or whose PDF cannot be found are
                   counted as codec unknown, not as "no_images".
    failures       Per side: pages not ok, split into pages_failed (not
                   measured) and pages_metrics_failed (measured, unscored),
                   by stage and by reason. Mirrors run.py's counts.
    missing_data   Separate counters for every piece of evidence that was
                   absent instead of silently dropping it: PNG missing or
                   unreadable per side, paired pages left unclassified,
                   measured pages without render_ms, measured documents
                   without peak_mib, documents present in only one report, and
                   codec pages/documents unavailable (null when --codecs is off).
    pages          One record per planned page of either run: class, both
                   sides' status/timings/quality/ink state, and codecs.
    warnings, complete, definitions
                   Human-readable findings, the completeness flag that drives
                   the exit status, and the class definitions in machine form.

EXIT STATUS
    0  complete: plans identical, every paired page measured and scored ok on
       both sides, every paired page classified (no unclassified ink, no
       failures), no measured page missing render_ms or RSS, and (when --codecs
       is on) codec data for every document.
    1  the attribution report was produced, but some data is missing, failed
       or unpaired (the warnings and missing_data explain what).
    2  usage or setup error: bad arguments, unreadable report, not a raw run
       report, pdfimages not found, unreadable codec cache, output not writable.

    The output contains no timestamps and no random ordering: the same inputs
    and options produce byte-identical JSON.

USAGE
    # all-pages primary + like-for-like vs newly drawn, text report
    python3 bench/manuals/attribution.py --baseline /runs/base --candidate /runs/cand

    # full machine-readable report (sorted, timestamp-free)
    python3 bench/manuals/attribution.py --baseline /runs/base --candidate /runs/cand \
        --json attribution.json

    # also attribute by image codec; corpus is needed when the document paths
    # recorded in report.json no longer exist on this machine
    python3 bench/manuals/attribution.py --baseline /runs/base --candidate /runs/cand \
        --codecs --corpus /path/to/corpus --codec-cache /runs/codecs.json

    # JSON on stdout instead of text
    python3 bench/manuals/attribution.py --baseline base --candidate cand --json - | jq .counts

    Baseline and candidate are the raw output directories of two runs of
    bench/manuals/run.py (for example --output /runs/base and --output
    /runs/cand). PDFs are only touched when --codecs is given; pdfimages is
    then called with -list (read-only) and a per-call timeout.

TESTS
    python3 bench/manuals/test_attribution.py -v
    python3 -m unittest discover -s bench/manuals -p 'test_attribution.py' -v

    The tests build raw-run fixtures in temporary directories (real PNGs and
    report.json, plus a fake pdfimages) and need no corpus, no network, no
    Pillow and no Poppler. Two optional tests use Pillow and the real
    pdfimages on a generated PDF and are skipped when either is absent.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Mapping, Sequence

SCHEMA = "bestpdf-attribution/v1"
REPORT_SCHEMA = "bestpdf-manuals-bench/v1"
CODEC_CACHE_SCHEMA = "bestpdf-attribution-codecs/v1"

MEASURED_STATUSES = ("ok", "metrics_error")
FAILURE_STAGES = ("doc", "worker", "metrics")
TIMING_METRICS = ("render", "extract", "repeat")
TIMING_ATTRS = {"render": "render_ms", "extract": "extract_ms", "repeat": "repeat_ms"}
PRIMARY_TIMING = ("open", "render", "extract", "search", "repeat", "repeat_over_render")

# Same gray threshold as metrics.INK_FRACTION_LEVEL: gray <= 200 counts as ink.
INK_LEVEL = 200
MAX_PNG_PIXELS = 64 * 1024 * 1024
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
_PNG_CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}

# Every planned page of either run lands in exactly one of these.
BUCKETS = (
    "like_for_like",
    "newly_drawn",
    "newly_blank",
    "unclassified_ink",
    "unpaired_failed",
    "both_failed",
    "only_baseline",
    "only_candidate",
)
# Classes whose pages are measured in both runs (they have paired timings).
PAIRED_BUCKETS = ("like_for_like", "newly_drawn", "newly_blank", "unclassified_ink")

CODEC_ORDER = ("jpeg", "jpx", "jbig2", "ccitt", "image")
NO_IMAGES_CODEC = "no_images"

DEFINITIONS = {
    "measured": "Page record status is ok or metrics_error (run.py MEASURED_STATUSES). metrics_error pages have timings but no quality; worker failures are not measured.",
    "ink": "A PNG has ink when any pixel, alpha-composited onto white, has 8-bit gray <= 200. A missing or undecodable PNG is missing data, never blank.",
    "like_for_like": "Measured in both runs, PNGs usable on both sides, and the same ink state in both (both drawn or both blank).",
    "newly_drawn": "Measured in both runs, baseline PNG has no ink and candidate PNG has ink: a formerly blank page now drawn.",
    "newly_blank": "Measured in both runs, baseline PNG has ink and candidate PNG has no ink: content lost.",
    "unclassified_ink": "Measured in both runs, but PNG ink evidence is missing or unreadable on at least one side.",
    "unpaired_failed": "Planned in both runs, measured in exactly one of them.",
    "both_failed": "Planned in both runs, not measured in either.",
    "only_baseline": "Planned in the baseline run only.",
    "only_candidate": "Planned in the candidate run only.",
    "primary": "All measured pages and documents of each run, with run.py summary definitions. No page is dropped from the primary metrics for being newly drawn.",
    "paired_delta": "candidate minus baseline on the same page. contribution_to_paired_mean_delta = bucket sum(delta) / all pages with a paired value for that metric; contributions add up to the paired overall mean delta.",
    "rss": "MiB peak RSS per worker process (document). It is not split per page: document groups are an attribution, not proof of the allocation.",
    "codecs": "Poppler pdfimages -list enc column per page. A page with several codecs is counted under each; no_images means the document's pdfimages call succeeded and the page had no images; unknown means the call failed or the PDF was not found.",
}

DEFAULT_PDFIMAGES_TIMEOUT_S = 120.0


class AttributionError(Exception):
    """Usage or setup problem: reported on stderr, exit status 2."""


class PngError(ValueError):
    """A PNG file that is not an 8-bit non-interlaced PNG we can decode."""


# ---------------------------------------------------------------------------
# Small numeric helpers (same shapes as run.py's summary)
# ---------------------------------------------------------------------------

def r4(value: float) -> float:
    return round(float(value), 4)


def is_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def as_number(value: Any) -> float | None:
    return float(value) if is_number(value) else None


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


def _paired_delta(pairs: Sequence[tuple[float, float]]) -> dict[str, Any] | None:
    """Paired candidate-minus-baseline summary for (baseline, candidate) values."""
    if not pairs:
        return None
    n = len(pairs)
    base_mean = sum(base for base, _ in pairs) / n
    cand_mean = sum(cand for _, cand in pairs) / n
    deltas = sorted(cand - base for base, cand in pairs)
    return {
        "n": n,
        "baseline_mean": r4(base_mean),
        "candidate_mean": r4(cand_mean),
        "mean_delta": r4(cand_mean - base_mean),
        "median_delta": r4(percentile(deltas, 50)),
        "sum_delta": r4(sum(deltas)),
    }


# ---------------------------------------------------------------------------
# Built-in PNG ink test (standard library only)
# ---------------------------------------------------------------------------

def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def _pixel_is_ink(r: int, g: int, b: int, a: int) -> bool:
    """True when the pixel, composited onto white, is at or below INK_LEVEL gray."""
    if a == 0:
        return False
    if a != 255:
        r = (r * a + 255 * (255 - a) + 127) // 255
        g = (g * a + 255 * (255 - a) + 127) // 255
        b = (b * a + 255 * (255 - a) + 127) // 255
    gray = (299 * r + 587 * g + 114 * b + 500) // 1000
    return gray <= INK_LEVEL


def _row_ink(
    row: bytes | bytearray,
    ctype: int,
    trns_gray: int | None,
    trns_rgb: tuple[int, int, int] | None,
    palette_ink: list[bool] | None,
) -> bool:
    if ctype == 6:  # RGBA
        for i in range(0, len(row), 4):
            a = row[i + 3]
            if a and _pixel_is_ink(row[i], row[i + 1], row[i + 2], a):
                return True
        return False
    if ctype == 2:  # RGB
        for i in range(0, len(row), 3):
            r, g, b = row[i], row[i + 1], row[i + 2]
            if trns_rgb is not None and (r, g, b) == trns_rgb:
                continue
            if _pixel_is_ink(r, g, b, 255):
                return True
        return False
    if ctype == 0:  # grayscale
        for v in row:
            if trns_gray is not None and v == trns_gray:
                continue
            if v <= INK_LEVEL:
                return True
        return False
    if ctype == 4:  # grayscale + alpha
        for i in range(0, len(row), 2):
            g, a = row[i], row[i + 1]
            if a == 0:
                continue
            if a != 255:
                g = (g * a + 255 * (255 - a) + 127) // 255
            if g <= INK_LEVEL:
                return True
        return False
    if ctype == 3:  # palette
        assert palette_ink is not None
        count = len(palette_ink)
        for index in row:
            if index >= count:
                raise PngError("palette PNG uses colour index %d with only %d entries" % (index, count))
            if palette_ink[index]:
                return True
        return False
    raise PngError("unsupported PNG colour type %d" % ctype)


def decode_png_has_ink(data: bytes) -> bool:
    """Return True when the 8-bit non-interlaced PNG has any ink pixel.

    Raises PngError for anything that is not a complete PNG this decoder can
    read: wrong signature, unknown critical structure, 16-bit samples,
    interlacing, corrupt zlib data, bad filter types, truncated rows.
    """
    if len(data) < 8 or data[:8] != PNG_SIGNATURE:
        raise PngError("not a PNG file (bad signature)")
    pos = 8
    size = len(data)
    width = height = ctype = None
    idat = bytearray()
    plte: bytes | None = None
    trns: bytes | None = None
    seen_iend = False
    while pos + 8 <= size:
        length, tag = struct.unpack(">I4s", data[pos:pos + 8])
        pos += 8
        end = pos + length
        if end + 4 > size:
            raise PngError("truncated PNG chunk %s" % tag.decode("latin-1", "replace"))
        payload = data[pos:end]
        pos = end + 4
        if width is None and tag != b"IHDR":
            raise PngError("first PNG chunk is not IHDR")
        if tag == b"IHDR":
            if width is not None:
                raise PngError("duplicate IHDR chunk")
            if length != 13:
                raise PngError("invalid IHDR chunk length %d" % length)
            width, height, depth, ctype, comp, filt, interlace = struct.unpack(">IIBBBBB", payload)
            if width == 0 or height == 0:
                raise PngError("PNG has zero width or height")
            if width * height > MAX_PNG_PIXELS:
                raise PngError("PNG too large (%dx%d pixels)" % (width, height))
            if depth != 8:
                raise PngError("unsupported PNG bit depth %d (only 8-bit PNGs are supported)" % depth)
            if ctype not in _PNG_CHANNELS:
                raise PngError("unsupported PNG colour type %d" % ctype)
            if comp != 0 or filt != 0:
                raise PngError("unsupported PNG compression or filter method")
            if interlace != 0:
                raise PngError("interlaced PNGs are not supported")
        elif tag == b"PLTE":
            plte = bytes(payload)
        elif tag == b"tRNS":
            trns = bytes(payload)
        elif tag == b"IDAT":
            idat.extend(payload)
        elif tag == b"IEND":
            seen_iend = True
            break
        # Ancillary chunks (gAMA, pHYs, tEXt, ...) are irrelevant here.
    if width is None or height is None or ctype is None:
        raise PngError("PNG has no IHDR chunk")
    if not seen_iend:
        raise PngError("PNG has no IEND chunk")
    if not idat:
        raise PngError("PNG has no IDAT chunk")

    channels = _PNG_CHANNELS[ctype]
    stride = width * channels
    expected = height * (1 + stride)
    try:
        raw = zlib.decompressobj().decompress(bytes(idat), expected + 1)
    except zlib.error as exc:
        raise PngError("invalid PNG image data: %s" % exc) from exc
    if len(raw) != expected:
        raise PngError("PNG image data has the wrong length (%d bytes, expected %d)" % (len(raw), expected))

    trns_gray: int | None = None
    trns_rgb: tuple[int, int, int] | None = None
    palette_ink: list[bool] | None = None
    if ctype == 0 and trns is not None and len(trns) == 2:
        trns_gray = struct.unpack(">H", trns)[0]
    elif ctype == 2 and trns is not None and len(trns) == 6:
        trns_rgb = struct.unpack(">HHH", trns)
    elif ctype == 3:
        if plte is None or len(plte) < 3 or len(plte) % 3:
            raise PngError("indexed PNG has no valid PLTE chunk")
        entries = len(plte) // 3
        if entries > 256:
            raise PngError("PLTE chunk has more than 256 entries")
        alphas = trns if trns is not None else b""
        palette_ink = []
        for i in range(entries):
            r, g, b = plte[3 * i], plte[3 * i + 1], plte[3 * i + 2]
            a = alphas[i] if i < len(alphas) else 255
            palette_ink.append(_pixel_is_ink(r, g, b, a))

    bpp = channels
    white_row = b"\xff" * stride
    prev: bytes | bytearray = b""
    offset = 0
    for y in range(height):
        ft = raw[offset]
        offset += 1
        line = raw[offset:offset + stride]
        offset += stride
        if ft == 0:
            row: bytes | bytearray = line
        else:
            row = bytearray(line)
            if ft == 1:
                for i in range(bpp, stride):
                    row[i] = (row[i] + row[i - bpp]) & 0xFF
            elif ft == 2:
                if y:
                    for i in range(stride):
                        row[i] = (row[i] + prev[i]) & 0xFF
            elif ft == 3:
                for i in range(stride):
                    left = row[i - bpp] if i >= bpp else 0
                    up = prev[i] if y else 0
                    row[i] = (row[i] + ((left + up) >> 1)) & 0xFF
            elif ft == 4:
                for i in range(stride):
                    left = row[i - bpp] if i >= bpp else 0
                    up = prev[i] if y else 0
                    upper_left = prev[i - bpp] if (y and i >= bpp) else 0
                    row[i] = (row[i] + _paeth(left, up, upper_left)) & 0xFF
            else:
                raise PngError("unsupported PNG filter type %d on row %d" % (ft, y))
        prev = row
        # Fast paths for the overwhelmingly common blank rows (worker PNGs are
        # written with filter 0): an all-white row, or an RGBA row whose alpha
        # channel is zero everywhere (transparent, so white after compositing).
        if row == white_row:
            continue
        if ctype == 6 and not any(row[3::4]):
            continue
        if _row_ink(row, ctype, trns_gray, trns_rgb, palette_ink):
            return True
    return False


def png_ink_state(path: str | os.PathLike[str]) -> tuple[str, str | None]:
    """Return ("ink"|"blank"|"missing"|"unreadable", detail).

    "missing" is a file that is not there; "unreadable" is a file that exists
    but is not a PNG this decoder can read (detail says why).
    """
    try:
        data = Path(path).read_bytes()
    except FileNotFoundError:
        return "missing", "file not found"
    except OSError as exc:
        return "unreadable", "%s: %s" % (type(exc).__name__, exc)
    try:
        return ("ink" if decode_png_has_ink(data) else "blank"), None
    except PngError as exc:
        return "unreadable", str(exc)


# ---------------------------------------------------------------------------
# Raw run report model
# ---------------------------------------------------------------------------

@dataclass
class PageSide:
    key: tuple[str, int]
    doc_key: str
    page: int
    status: str
    stage: str | None
    reason: str | None
    measured: bool
    scored: bool
    render_ms: float | None
    extract_ms: float | None
    repeat_ms: float | None
    repeat_x: float | None
    search_ms: float | None
    search_hits: float | None
    search_na: bool
    text_skipped: bool
    mae: float | None
    cer: float | None
    missing_glyphs: float | None
    png: str | None


@dataclass
class DocSide:
    key: str
    id: str | None
    relpath: str | None
    sha256: str | None
    path: str | None
    peak_mib: float | None
    open_ms: float | None
    worker_status: str | None
    complete: bool
    warnings_total: int
    measured_pages: int
    pages: dict[int, PageSide]


@dataclass
class Run:
    side: str
    out_dir: Path
    report_path: Path
    report: Mapping[str, Any]
    docs: dict[str, DocSide]
    pages: dict[tuple[str, int], PageSide]


def _run_paths(raw: str | os.PathLike[str]) -> tuple[Path, Path]:
    path = Path(raw).expanduser()
    if path.is_dir():
        return path, path / "report.json"
    return path.parent, path


def _doc_key(doc: Mapping[str, Any], where: str) -> str:
    sha = doc.get("sha256")
    if isinstance(sha, str) and sha.strip():
        return "sha256:" + sha.strip().lower()
    doc_id = doc.get("id")
    if isinstance(doc_id, str) and doc_id.strip():
        return "id:" + doc_id.strip()
    raise AttributionError("%s has neither sha256 nor id" % where)


def load_run(side: str, raw_path: str | os.PathLike[str]) -> Run:
    """Load and validate one raw run output directory (or its report.json)."""
    out_dir, report_path = _run_paths(raw_path)
    try:
        text = report_path.read_text(encoding="utf-8")
    except FileNotFoundError as exc:
        raise AttributionError("%s: report not found: %s" % (side, report_path)) from exc
    except OSError as exc:
        raise AttributionError("%s: cannot read %s: %s" % (side, report_path, exc)) from exc
    try:
        report = json.loads(text)
    except json.JSONDecodeError as exc:
        raise AttributionError("%s: %s is not valid JSON: %s" % (side, report_path, exc)) from exc
    if not isinstance(report, dict):
        raise AttributionError("%s: %s top level is %s, expected an object" % (side, report_path, type(report).__name__))
    schema = report.get("schema")
    if schema != REPORT_SCHEMA:
        message = "%s: %s has schema %r, expected %r" % (side, report_path, schema, REPORT_SCHEMA)
        if isinstance(schema, str) and "gate" in schema.lower():
            message += (
                "; that is a compact gate summary without per-page records. Point --%s at the "
                "raw run output directory (report.json plus work/<doc>/worker/<page>.png)" % side
            )
        raise AttributionError(message)
    raw_docs = report.get("docs")
    if not isinstance(raw_docs, list):
        raise AttributionError("%s: %s has no docs list; it is not a raw run report" % (side, report_path))

    docs: dict[str, DocSide] = {}
    pages: dict[tuple[str, int], PageSide] = {}
    for index, d in enumerate(raw_docs):
        where = "%s docs[%d]" % (side, index)
        if not isinstance(d, dict):
            raise AttributionError("%s is not an object" % where)
        key = _doc_key(d, where)
        if key in docs:
            raise AttributionError("%s: duplicate document %s in %s" % (side, key, report_path))
        raw_pages = d.get("pages")
        if not isinstance(raw_pages, list):
            raise AttributionError(
                "%s has no per-page records list; compact or anonymized reports cannot be attributed" % where
            )
        doc = DocSide(
            key=key,
            id=d.get("id") if isinstance(d.get("id"), str) else None,
            relpath=d.get("relpath") if isinstance(d.get("relpath"), str) else None,
            sha256=d.get("sha256") if isinstance(d.get("sha256"), str) else None,
            path=d.get("path") if isinstance(d.get("path"), str) else None,
            peak_mib=as_number(d.get("peak_mib")),
            open_ms=as_number(d.get("open_ms")),
            worker_status=d.get("worker_status") if isinstance(d.get("worker_status"), str) else None,
            complete=False,
            warnings_total=len(d.get("warnings") or []) if isinstance(d.get("warnings"), list) else 0,
            measured_pages=0,
            pages={},
        )
        for p_index, p in enumerate(raw_pages):
            p_where = "%s pages[%d]" % (where, p_index)
            if not isinstance(p, dict):
                raise AttributionError("%s is not an object" % p_where)
            page_no = p.get("page")
            if not isinstance(page_no, int) or isinstance(page_no, bool):
                raise AttributionError("%s has no integer page number" % p_where)
            if page_no in doc.pages:
                raise AttributionError("%s: duplicate page %d in document %s" % (side, page_no, key))
            status = p.get("status")
            status = status if isinstance(status, str) and status else "unknown"
            measured = status in MEASURED_STATUSES
            render_ms = as_number(p.get("render_ms"))
            repeat_ms = as_number(p.get("repeat_ms"))
            repeat_x = as_number(p.get("repeat_x"))
            if repeat_x is None and render_ms is not None and render_ms > 0 and repeat_ms is not None:
                repeat_x = r4(repeat_ms / render_ms)
            png = p.get("png")
            png = png if isinstance(png, str) and png else None
            page = PageSide(
                key=(key, page_no),
                doc_key=key,
                page=page_no,
                status=status,
                stage=p.get("stage") if isinstance(p.get("stage"), str) else None,
                reason=p.get("reason") if isinstance(p.get("reason"), str) else None,
                measured=measured,
                scored=status == "ok",
                render_ms=render_ms,
                extract_ms=as_number(p.get("extract_ms")),
                repeat_ms=repeat_ms,
                repeat_x=repeat_x,
                search_ms=as_number(p.get("search_ms")),
                search_hits=as_number(p.get("search_hits")),
                search_na=bool(p.get("search_na")),
                text_skipped=bool(p.get("text_skipped")),
                mae=as_number(p.get("mae")),
                cer=as_number(p.get("cer")),
                missing_glyphs=as_number(p.get("missing_glyphs")),
                png=png,
            )
            doc.pages[page_no] = page
            pages[page.key] = page
            if measured:
                doc.measured_pages += 1
        if isinstance(d.get("complete"), bool):
            doc.complete = d["complete"]
        else:
            doc.complete = doc.worker_status == "ok" and all(pg.status == "ok" for pg in doc.pages.values())
        docs[key] = doc
    return Run(side=side, out_dir=out_dir, report_path=report_path, report=report, docs=docs, pages=pages)


def primary_summary(run: Run) -> dict[str, Any]:
    """The all-pages summary of one run, using run.py's definitions.

    Same fields and rounding as run.summarize(report docs, failures)[...]
    (except resume, which is coordinator bookkeeping).
    """
    latency: dict[str, list[float]] = {key: [] for key in PRIMARY_TIMING}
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
    failures_total = 0
    by_stage: dict[str, int] = {stage: 0 for stage in FAILURE_STAGES}
    by_reason: Counter[str] = Counter()

    for doc in run.docs.values():
        measured_here = 0
        for pg in doc.pages.values():
            if pg.status == "ok":
                pages_ok += 1
            elif pg.status == "metrics_error":
                pages_metrics_failed += 1
            else:
                pages_failed += 1
            if pg.status != "ok":
                failures_total += 1
                stage = pg.stage
                if stage is None:
                    stage = "metrics" if pg.status == "metrics_error" else ("doc" if pg.status == "not_run" else "worker")
                by_stage[stage] = by_stage.get(stage, 0) + 1
                by_reason[pg.reason or pg.status] += 1
            if pg.measured:
                measured_here += 1
                if pg.render_ms is not None:
                    latency["render"].append(pg.render_ms)
                if pg.repeat_ms is not None:
                    latency["repeat"].append(pg.repeat_ms)
                # Text phases are null on render-only (copy:no) pages and are
                # left out of the statistics entirely, never counted as zero.
                if pg.extract_ms is not None:
                    latency["extract"].append(pg.extract_ms)
                if pg.search_ms is not None:
                    latency["search"].append(pg.search_ms)
                if pg.repeat_x is not None:
                    latency["repeat_over_render"].append(pg.repeat_x)
                if pg.search_hits is not None:
                    hits.append(pg.search_hits)
                # Blank or image-only pages with no searchable token: search is
                # not applicable, not a zero score.
                if pg.search_na and not pg.text_skipped:
                    search_na_count += 1
            if pg.status == "ok":
                if pg.mae is not None:
                    mae.append(pg.mae)
                if pg.cer is not None:
                    cer.append(pg.cer)
                if pg.missing_glyphs is not None:
                    glyphs.append(pg.missing_glyphs)
        if doc.complete:
            docs_complete += 1
        if doc.worker_status != "ok":
            docs_worker_failed += 1
        if measured_here > 0:
            docs_measured += 1
            if doc.open_ms is not None:
                latency["open"].append(doc.open_ms)
            if doc.peak_mib is not None:
                peaks.append(doc.peak_mib)

    glyph_stats = distribution(glyphs)
    if glyph_stats is not None:
        glyph_stats["sum"] = int(sum(glyphs))
        glyph_stats["pages_with_missing"] = sum(1 for value in glyphs if value > 0)
    return {
        "docs_planned": len(run.docs),
        "docs_complete": docs_complete,
        "docs_incomplete": len(run.docs) - docs_complete,
        "docs_worker_failed": docs_worker_failed,
        "docs_measured": docs_measured,
        "pages_planned": len(run.pages),
        "pages_measured": pages_ok + pages_metrics_failed,
        "pages_ok": pages_ok,
        "pages_metrics_failed": pages_metrics_failed,
        "pages_failed": pages_failed,
        "failures_total": failures_total,
        "failures_by_stage": by_stage,
        "failures_by_reason": dict(sorted(by_reason.items())),
        "warnings_total": sum(doc.warnings_total for doc in run.docs.values()),
        "latency_ms": {key: distribution(latency[key]) for key in PRIMARY_TIMING},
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
    }


def _search_hit_rate(search: Mapping[str, Any]) -> float | None:
    measured = search.get("pages_measured") or 0
    if measured <= 0:
        return None
    return search["pages_with_hits"] / measured


def _stat_delta(base: Mapping[str, Any] | None, cand: Mapping[str, Any] | None, key: str) -> float | None:
    if base is None or cand is None:
        return None
    return r4(cand[key] - base[key])


def primary_delta(base: Mapping[str, Any], cand: Mapping[str, Any]) -> dict[str, float | None]:
    """candidate minus baseline for the headline statistics of the primary view."""
    out: dict[str, float | None] = {}
    for metric in ("render", "extract", "repeat", "open"):
        b = base["latency_ms"].get(metric)
        c = cand["latency_ms"].get(metric)
        for stat in ("mean", "p50", "p95"):
            if metric in ("repeat", "open") and stat == "p50":
                continue
            out["%s_%s_ms" % (metric, stat)] = _stat_delta(b, c, stat)
    out["repeat_over_render_mean"] = _stat_delta(
        base["latency_ms"].get("repeat_over_render"), cand["latency_ms"].get("repeat_over_render"), "mean"
    )
    out["search_mean_ms"] = _stat_delta(base["latency_ms"].get("search"), cand["latency_ms"].get("search"), "mean")
    for stat in ("mean", "p95", "max"):
        out["rss_%s_mib" % stat] = _stat_delta(base["peak_mib"], cand["peak_mib"], stat)
    for metric in ("mae", "cer"):
        for stat in ("mean", "p95"):
            out["%s_%s" % (metric, stat)] = _stat_delta(base["quality"].get(metric), cand["quality"].get(metric), stat)
    b_glyphs = base["quality"].get("missing_glyphs")
    c_glyphs = cand["quality"].get("missing_glyphs")
    out["missing_glyphs_sum"] = (
        None if b_glyphs is None or c_glyphs is None else c_glyphs["sum"] - b_glyphs["sum"]
    )
    b_rate = _search_hit_rate(base["search"])
    c_rate = _search_hit_rate(cand["search"])
    out["search_hit_rate"] = None if b_rate is None or c_rate is None else r4(c_rate - b_rate)
    return out


# ---------------------------------------------------------------------------
# Page classification and paired timing
# ---------------------------------------------------------------------------

def _resolve_png(out_dir: Path, png: str) -> Path:
    candidate = Path(png).expanduser()
    return candidate if candidate.is_absolute() else out_dir / candidate


def _side_ink(pg: PageSide, out_dir: Path) -> tuple[str, str | None]:
    if pg.png is None:
        return "missing", "page record has no png path"
    return png_ink_state(_resolve_png(out_dir, pg.png))


def _page_display(base: Run, cand: Run, doc_key: str) -> tuple[str, str, str | None]:
    b = base.docs.get(doc_key)
    c = cand.docs.get(doc_key)
    ref = b if b is not None else c
    doc_id = (b.id if b is not None and b.id else None) or (c.id if c is not None and c.id else None)
    if doc_id is None:
        doc_id = ref.id if ref is not None and ref.id else doc_key
    relpath = (b.relpath if b is not None and b.relpath else None) or (c.relpath if c is not None and c.relpath else None)
    sha = ref.sha256 if ref is not None else None
    return doc_id, relpath or "", sha


def classify_pages(base: Run, cand: Run) -> list[dict[str, Any]]:
    """Put every planned page of either run into exactly one class."""
    rows: list[dict[str, Any]] = []
    for key in sorted(set(base.pages) | set(cand.pages)):
        b = base.pages.get(key)
        c = cand.pages.get(key)
        row: dict[str, Any] = {
            "key": key,
            "base": b,
            "cand": c,
            "bucket": None,
            "subtype": None,
            "base_ink": "not_checked",
            "cand_ink": "not_checked",
            "base_ink_error": None,
            "cand_ink_error": None,
        }
        if b is None:
            row["bucket"] = "only_candidate"
        elif c is None:
            row["bucket"] = "only_baseline"
        elif b.measured and c.measured:
            base_ink, base_err = _side_ink(b, base.out_dir)
            cand_ink, cand_err = _side_ink(c, cand.out_dir)
            row["base_ink"], row["base_ink_error"] = base_ink, base_err
            row["cand_ink"], row["cand_ink_error"] = cand_ink, cand_err
            if base_ink in ("ink", "blank") and cand_ink in ("ink", "blank"):
                if base_ink == "blank" and cand_ink == "ink":
                    row["bucket"] = "newly_drawn"
                elif base_ink == "ink" and cand_ink == "blank":
                    row["bucket"] = "newly_blank"
                else:
                    row["bucket"] = "like_for_like"
                    row["subtype"] = "both_drawn" if base_ink == "ink" else "both_blank"
            else:
                row["bucket"] = "unclassified_ink"
        elif b.measured != c.measured:
            row["bucket"] = "unpaired_failed"
        else:
            row["bucket"] = "both_failed"
        rows.append(row)
    return rows


def _timing_block(rows: Sequence[Mapping[str, Any]], attr: str) -> dict[str, Any]:
    base_values: list[float] = []
    cand_values: list[float] = []
    pairs: list[tuple[float, float]] = []
    for row in rows:
        b, c = row["base"], row["cand"]
        bv = getattr(b, attr) if b is not None else None
        cv = getattr(c, attr) if c is not None else None
        if bv is not None:
            base_values.append(bv)
        if cv is not None:
            cand_values.append(cv)
        if bv is not None and cv is not None:
            pairs.append((bv, cv))
    return {"baseline": distribution(base_values), "candidate": distribution(cand_values), "paired": _paired_delta(pairs)}


def _quality_block(rows: Sequence[Mapping[str, Any]], attr: str) -> dict[str, Any] | None:
    pairs: list[tuple[float, float]] = []
    for row in rows:
        b, c = row["base"], row["cand"]
        if b is None or c is None or b.status != "ok" or c.status != "ok":
            continue
        bv, cv = getattr(b, attr), getattr(c, attr)
        if bv is not None and cv is not None:
            pairs.append((bv, cv))
    paired = _paired_delta(pairs)
    if paired is None:
        return None
    return {
        "n": paired["n"],
        "baseline_mean": paired["baseline_mean"],
        "candidate_mean": paired["candidate_mean"],
        "mean_delta": paired["mean_delta"],
    }


def _page_view(pg: PageSide | None, ink: str, ink_error: str | None) -> dict[str, Any] | None:
    if pg is None:
        return None
    view: dict[str, Any] = {
        "status": pg.status,
        "stage": pg.stage,
        "reason": pg.reason,
        "measured": pg.measured,
        "scored": pg.scored,
        "render_ms": pg.render_ms,
        "extract_ms": pg.extract_ms,
        "repeat_ms": pg.repeat_ms,
        "search_ms": pg.search_ms,
        "mae": pg.mae,
        "cer": pg.cer,
        "missing_glyphs": pg.missing_glyphs,
        "text_skipped": pg.text_skipped,
        "ink": ink,
    }
    if ink_error is not None:
        view["ink_error"] = ink_error
    return view


# ---------------------------------------------------------------------------
# RSS attribution (per document)
# ---------------------------------------------------------------------------

def _rss_value(doc: DocSide | None) -> float | None:
    """The peak RSS run.py includes: measured docs with a numeric peak_mib."""
    if doc is None or doc.measured_pages <= 0:
        return None
    return doc.peak_mib


def _rss_group(doc_keys: Sequence[str], base: Run, cand: Run, nd_by_doc: Mapping[str, int]) -> dict[str, Any]:
    base_values: list[float] = []
    cand_values: list[float] = []
    pairs: list[tuple[float, float]] = []
    for key in doc_keys:
        bv = _rss_value(base.docs.get(key))
        cv = _rss_value(cand.docs.get(key))
        if bv is not None:
            base_values.append(bv)
        if cv is not None:
            cand_values.append(cv)
        if bv is not None and cv is not None:
            pairs.append((bv, cv))
    return {
        "docs": len(doc_keys),
        "newly_drawn_pages": sum(nd_by_doc.get(key, 0) for key in doc_keys),
        "baseline": distribution(base_values),
        "candidate": distribution(cand_values),
        "paired": _paired_delta(pairs),
    }


def rss_attribution(base: Run, cand: Run, rows: Sequence[Mapping[str, Any]]) -> dict[str, Any]:
    nd_by_doc: Counter[str] = Counter()
    lfl_by_doc: Counter[str] = Counter()
    for row in rows:
        doc_key = row["key"][0]
        if row["bucket"] == "newly_drawn":
            nd_by_doc[doc_key] += 1
        elif row["bucket"] == "like_for_like":
            lfl_by_doc[doc_key] += 1

    shared_docs = sorted(set(base.docs) & set(cand.docs))
    with_new = [key for key in shared_docs if nd_by_doc.get(key, 0) > 0]
    without_new = [key for key in shared_docs if nd_by_doc.get(key, 0) == 0]

    docs_out: list[dict[str, Any]] = []
    all_pairs: list[tuple[float, float]] = []
    for key in shared_docs:
        bv = _rss_value(base.docs.get(key))
        cv = _rss_value(cand.docs.get(key))
        if bv is None or cv is None:
            continue
        all_pairs.append((bv, cv))
        doc_id, relpath, _sha = _page_display(base, cand, key)
        docs_out.append({
            "doc": doc_id,
            "relpath": relpath,
            "newly_drawn_pages": nd_by_doc.get(key, 0),
            "like_for_like_pages": lfl_by_doc.get(key, 0),
            "baseline_peak_mib": bv,
            "candidate_peak_mib": cv,
            "delta_mib": r4(cv - bv),
        })
    docs_out.sort(key=lambda item: (-item["delta_mib"], item["relpath"], item["doc"]))
    return {
        "unit": "MiB peak RSS per worker process (document); not attributable to a single page",
        "paired_docs": _paired_delta(all_pairs),
        "doc_groups": {
            "has_newly_drawn": _rss_group(with_new, base, cand, nd_by_doc),
            "no_newly_drawn": _rss_group(without_new, base, cand, nd_by_doc),
        },
        "docs": docs_out,
    }


# ---------------------------------------------------------------------------
# Optional codec attribution through pdfimages -list
# ---------------------------------------------------------------------------

_PDFIMAGES_HEADER_RE = re.compile(
    r"^\s*page\s+num\s+type\s+width\s+height\s+color\s+comp\s+bpc\s+enc\s+interp\s+"
    r"object ID\s+x-ppi\s+y-ppi\s+size\s+ratio\s*$"
)


def parse_pdfimages(stdout: str) -> dict[int, list[str]]:
    """Parse `pdfimages -list` stdout into {page: sorted unique codecs}.

    The codec is Poppler's "enc" column, lower-cased (jpeg, jpx, jbig2,
    ccitt, image, ...). Raises ValueError when the table header is missing or
    a row cannot be parsed; a table with only a header (no images) is valid
    and returns {}.
    """
    header_seen = False
    pages: dict[int, set[str]] = {}
    unparsed: list[str] = []
    for raw in stdout.splitlines():
        line = raw.rstrip()
        if not header_seen:
            if _PDFIMAGES_HEADER_RE.match(line):
                header_seen = True
            continue
        stripped = line.strip()
        if not stripped or set(stripped) <= {"-", " "}:
            continue
        parts = stripped.split()
        if len(parts) >= 10 and parts[0].isdigit() and parts[1].isdigit():
            pages.setdefault(int(parts[0]), set()).add(parts[8].lower())
        else:
            unparsed.append(stripped)
    if not header_seen:
        raise ValueError("pdfimages -list output has no table header")
    if unparsed:
        raise ValueError("could not parse %d pdfimages row(s); first: %r" % (len(unparsed), unparsed[0][:160]))
    return {page: sorted(codecs) for page, codecs in sorted(pages.items())}


def _resolve_tool(exe: str) -> str:
    if os.sep in exe or (os.altsep and os.altsep in exe):
        path = Path(exe).expanduser()
        if path.is_file() and os.access(path, os.X_OK):
            return str(path)
        raise AttributionError("--codecs: pdfimages executable not found or not executable: %s" % exe)
    found = shutil.which(exe)
    if not found:
        raise AttributionError(
            "--codecs: %r was not found on PATH; install Poppler or pass --pdfimages EXE" % exe
        )
    return found


def probe_codecs(pdfimages_exe: str, pdf_path: str | os.PathLike[str], timeout_s: float) -> dict[str, Any]:
    """Run `pdfimages -list` once on one PDF; return status/pages/error."""
    try:
        proc = subprocess.run(
            [pdfimages_exe, "-list", os.fspath(pdf_path)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            errors="replace",
            timeout=timeout_s,
            check=False,
        )
    except subprocess.TimeoutExpired:
        return {"status": "timeout", "pages": None, "error": "pdfimages -list exceeded %g s" % timeout_s}
    except OSError as exc:
        return {"status": "error", "pages": None, "error": "cannot run pdfimages: %s" % exc}
    if proc.returncode != 0:
        tail = " ".join((proc.stderr or "").split())[:200]
        return {
            "status": "error",
            "pages": None,
            "error": "pdfimages exited %d%s" % (proc.returncode, (": " + tail) if tail else ""),
        }
    try:
        pages = parse_pdfimages(proc.stdout or "")
    except ValueError as exc:
        return {"status": "parse_error", "pages": None, "error": str(exc)}
    return {"status": "ok", "pages": pages, "error": None}


def _resolve_pdf(base_doc: DocSide | None, cand_doc: DocSide | None, corpus_roots: Sequence[Path]) -> Path | None:
    candidates: list[Path] = []
    for doc in (base_doc, cand_doc):
        if doc is not None and doc.path:
            candidates.append(Path(doc.path).expanduser())
    relpaths: list[str] = []
    for doc in (base_doc, cand_doc):
        if doc is not None and doc.relpath:
            rel = doc.relpath.replace("\\", "/").lstrip("/")
            if rel and rel not in relpaths:
                relpaths.append(rel)
            if "/" in rel:
                short = rel.split("/", 1)[1]
                if short and short not in relpaths:
                    relpaths.append(short)
    for root in corpus_roots:
        for rel in relpaths:
            candidates.append(root / rel)
    seen: set[str] = set()
    for path in candidates:
        text = os.fspath(path)
        if text in seen:
            continue
        seen.add(text)
        try:
            if path.is_file():
                return path
        except OSError:
            continue
    return None


def _normalize_cached_pages(entry: Any) -> dict[int, list[str]] | None:
    if not isinstance(entry, dict) or entry.get("status") != "ok" or not isinstance(entry.get("pages"), dict):
        return None
    out: dict[int, list[str]] = {}
    for page_key, codecs in entry["pages"].items():
        try:
            page = int(page_key)
        except (TypeError, ValueError):
            return None
        if page <= 0 or not isinstance(codecs, list) or not all(isinstance(c, str) for c in codecs):
            return None
        out[page] = sorted({c.lower() for c in codecs if c})
    return out


def _load_codec_cache(path: Path) -> dict[str, Any]:
    if not path.exists():
        return {}
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise AttributionError("cannot read --codec-cache %s: %s" % (path, exc)) from exc
    if not isinstance(data, dict) or data.get("schema") != CODEC_CACHE_SCHEMA or not isinstance(data.get("docs"), dict):
        raise AttributionError(
            "--codec-cache %s is not a %s file (delete it or pass another path)" % (path, CODEC_CACHE_SCHEMA)
        )
    return data["docs"]


def _save_codec_cache(path: Path, docs: Mapping[str, Any]) -> None:
    payload = {"schema": CODEC_CACHE_SCHEMA, "docs": {key: docs[key] for key in sorted(docs)}}
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(path.name + ".tmp")
        tmp.write_text(json.dumps(payload, indent=2, sort_keys=True, allow_nan=False) + "\n", encoding="utf-8")
        os.replace(tmp, path)
    except OSError as exc:
        raise AttributionError("cannot write --codec-cache %s: %s" % (path, exc)) from exc


def _codec_sort_key(name: str) -> tuple[int, int, str]:
    if name in CODEC_ORDER:
        return (0, CODEC_ORDER.index(name), name)
    if name == NO_IMAGES_CODEC:
        return (2, 0, name)
    return (1, 0, name)


def _codec_delta_block(rows: Sequence[Mapping[str, Any]], attr: str) -> dict[str, Any] | None:
    pairs: list[tuple[float, float]] = []
    for row in rows:
        b, c = row["base"], row["cand"]
        if b is None or c is None:
            continue
        bv, cv = getattr(b, attr), getattr(c, attr)
        if bv is not None and cv is not None:
            pairs.append((bv, cv))
    paired = _paired_delta(pairs)
    if paired is None:
        return None
    return {
        "n": paired["n"],
        "baseline_mean": paired["baseline_mean"],
        "candidate_mean": paired["candidate_mean"],
        "mean_delta": paired["mean_delta"],
    }


def codec_attribution(
    base: Run,
    cand: Run,
    rows: Sequence[Mapping[str, Any]],
    *,
    corpus_roots: Sequence[Path] = (),
    pdfimages: str = "pdfimages",
    pdfimages_timeout: float = DEFAULT_PDFIMAGES_TIMEOUT_S,
    codec_cache: str | os.PathLike[str] | None = None,
    newly_drawn_by_doc: Mapping[str, int] | None = None,
) -> tuple[dict[str, Any], dict[tuple[str, int], list[str] | None]]:
    """Run (or reuse cached) pdfimages -list and attribute pages by codec.

    newly_drawn_by_doc maps document key -> number of newly drawn pages in it
    (used for the per-codec count of documents with at least one such page).
    Returns the codec section and a mapping page key -> codec list for pages
    whose document codec probe succeeded (None when the codec data is unknown).
    """
    nd_by_doc = newly_drawn_by_doc or {}
    tool = _resolve_tool(pdfimages)
    cache_path = Path(codec_cache).expanduser() if codec_cache else None
    cached_docs: dict[str, Any] = _load_codec_cache(cache_path) if cache_path is not None else {}
    saved_docs: dict[str, Any] = dict(cached_docs)
    cache_dirty = False

    doc_keys = sorted(set(base.docs) | set(cand.docs))
    doc_codecs: dict[str, dict[str, Any]] = {}
    for doc_key in doc_keys:
        bdoc = base.docs.get(doc_key)
        cdoc = cand.docs.get(doc_key)
        ref = bdoc if bdoc is not None else cdoc
        assert ref is not None
        sha = ref.sha256 or (cdoc.sha256 if cdoc is not None else None)
        cache_key = sha.strip().lower() if isinstance(sha, str) and sha.strip() else None
        cached_pages = _normalize_cached_pages(cached_docs.get(cache_key)) if cache_key is not None else None
        if cached_pages is not None:
            doc_codecs[doc_key] = {"status": "ok", "pages": cached_pages, "error": None, "pdf": "cache", "cached": True}
            continue
        pdf_path = _resolve_pdf(bdoc, cdoc, corpus_roots)
        if pdf_path is None:
            doc_codecs[doc_key] = {
                "status": "pdf_missing",
                "pages": None,
                "error": "PDF not found (tried the document path and %d corpus root(s))" % len(corpus_roots),
                "pdf": None,
                "cached": False,
            }
            continue
        result = probe_codecs(tool, pdf_path, pdfimages_timeout)
        doc_codecs[doc_key] = {"status": result["status"], "pages": result["pages"], "error": result["error"],
                               "pdf": str(pdf_path), "cached": False}
        if result["status"] == "ok" and cache_key is not None:
            saved_docs[cache_key] = {
                "status": "ok",
                "pages": {str(page): list(codecs) for page, codecs in result["pages"].items()},
            }
            cache_dirty = True

    if cache_path is not None and cache_dirty:
        _save_codec_cache(cache_path, saved_docs)

    # Per-page codecs and accumulators.
    acc: dict[str, dict[str, Any]] = {}

    def _acc_for(name: str) -> dict[str, Any]:
        return acc.setdefault(name, {
            "planned_keys": set(),
            "paired_rows": [],
            "newly_drawn": 0,
            "like_for_like": 0,
            "newly_blank": 0,
        })

    page_codecs: dict[tuple[str, int], list[str] | None] = {}
    pages_with_data = 0
    pages_unknown = 0
    pages_multi = 0
    for row in rows:
        key = row["key"]
        doc_key, page = key
        info = doc_codecs[doc_key]
        if info["status"] != "ok" or info["pages"] is None:
            page_codecs[key] = None
            pages_unknown += 1
            continue
        codecs = list(info["pages"].get(page) or [])
        page_codecs[key] = codecs
        pages_with_data += 1
        if len(codecs) > 1:
            pages_multi += 1
        names = codecs if codecs else [NO_IMAGES_CODEC]
        paired = row["base"] is not None and row["cand"] is not None and row["base"].measured and row["cand"].measured
        for name in names:
            entry = _acc_for(name)
            entry["planned_keys"].add(key)
            if paired:
                entry["paired_rows"].append(row)
            if row["bucket"] in ("newly_drawn", "like_for_like", "newly_blank"):
                entry[row["bucket"]] += 1

    table: dict[str, Any] = {}
    for name in sorted(acc, key=_codec_sort_key):
        entry = acc[name]
        planned_keys = entry["planned_keys"]
        codec_doc_keys = sorted({key[0] for key in planned_keys})
        docs_with_newly_drawn = len({key[0] for key in planned_keys if nd_by_doc.get(key[0], 0) > 0})
        base_values: list[float] = []
        cand_values: list[float] = []
        rss_pairs: list[tuple[float, float]] = []
        for doc_key in codec_doc_keys:
            bv = _rss_value(base.docs.get(doc_key))
            cv = _rss_value(cand.docs.get(doc_key))
            if bv is not None:
                base_values.append(bv)
            if cv is not None:
                cand_values.append(cv)
            if bv is not None and cv is not None:
                rss_pairs.append((bv, cv))
        table[name] = {
            "pages_planned": len(planned_keys),
            "pages_paired_measured": len(entry["paired_rows"]),
            "newly_drawn": entry["newly_drawn"],
            "like_for_like": entry["like_for_like"],
            "newly_blank": entry["newly_blank"],
            "render": _codec_delta_block(entry["paired_rows"], "render_ms"),
            "extract": _codec_delta_block(entry["paired_rows"], "extract_ms"),
            "docs": len(codec_doc_keys),
            "docs_with_newly_drawn": docs_with_newly_drawn,
            "rss": {
                "baseline": distribution(base_values),
                "candidate": distribution(cand_values),
                "paired": _paired_delta(rss_pairs),
            },
        }

    failures_out: list[dict[str, Any]] = []
    for doc_key in doc_keys:
        info = doc_codecs[doc_key]
        if info["status"] == "ok":
            continue
        doc_id, relpath, _sha = _page_display(base, cand, doc_key)
        failures_out.append({"doc": doc_id, "relpath": relpath, "status": info["status"], "error": info["error"]})
    docs_ok = sum(1 for key in doc_keys if doc_codecs[key]["status"] == "ok")

    section = {
        "enabled": True,
        "tool": tool,
        "pdfimages_timeout_s": pdfimages_timeout,
        "docs_total": len(doc_keys),
        "docs_ok": docs_ok,
        "docs_unavailable": len(doc_keys) - docs_ok,
        "pages_planned": len(rows),
        "pages_with_codec_data": pages_with_data,
        "pages_unknown_codec": pages_unknown,
        "pages_multi_codec": pages_multi,
        "doc_failures": failures_out,
        "codecs": table,
    }
    return section, page_codecs


# ---------------------------------------------------------------------------
# Report assembly
# ---------------------------------------------------------------------------

def _counts(base: Run, cand: Run, rows: Sequence[Mapping[str, Any]], prim_base: Mapping[str, Any],
            prim_cand: Mapping[str, Any]) -> dict[str, Any]:
    bucket_counts = {bucket: 0 for bucket in BUCKETS}
    for row in rows:
        bucket_counts[row["bucket"]] += 1
    paired_keys = [row for row in rows if row["base"] is not None and row["cand"] is not None]
    scored_both = sum(1 for row in paired_keys if row["base"].status == "ok" and row["cand"].status == "ok")
    base_docs = set(base.docs)
    cand_docs = set(cand.docs)
    pages = {
        "planned": {"baseline": prim_base["pages_planned"], "candidate": prim_cand["pages_planned"]},
        "measured": {"baseline": prim_base["pages_measured"], "candidate": prim_cand["pages_measured"]},
        "scored": {"baseline": prim_base["pages_ok"], "candidate": prim_cand["pages_ok"]},
        "paired": len(paired_keys),
        "scored_both": scored_both,
        "union": len(rows),
        "like_for_like": bucket_counts["like_for_like"],
        "like_for_like_both_drawn": sum(1 for row in rows if row["subtype"] == "both_drawn"),
        "like_for_like_both_blank": sum(1 for row in rows if row["subtype"] == "both_blank"),
        "newly_drawn": bucket_counts["newly_drawn"],
        "newly_blank": bucket_counts["newly_blank"],
        "unclassified_ink": bucket_counts["unclassified_ink"],
        "unpaired_failed": bucket_counts["unpaired_failed"],
        "both_failed": bucket_counts["both_failed"],
        "only_baseline": bucket_counts["only_baseline"],
        "only_candidate": bucket_counts["only_candidate"],
    }
    docs = {
        "planned": {"baseline": len(base.docs), "candidate": len(cand.docs)},
        "measured": {"baseline": prim_base["docs_measured"], "candidate": prim_cand["docs_measured"]},
        "paired": len(base_docs & cand_docs),
        "only_baseline": len(base_docs - cand_docs),
        "only_candidate": len(cand_docs - base_docs),
    }
    return {"docs": docs, "pages": pages}


def _attribution_section(rows: Sequence[Mapping[str, Any]], bucket_counts: Mapping[str, int]) -> dict[str, Any]:
    paired_rows = [row for row in rows if row["bucket"] in PAIRED_BUCKETS]
    overall: dict[str, Any] = {}
    overall_n: dict[str, int] = {}
    for metric in TIMING_METRICS:
        block = _timing_block(paired_rows, TIMING_ATTRS[metric])["paired"]
        overall[metric] = block
        overall_n[metric] = block["n"] if block is not None else 0

    buckets: dict[str, Any] = {}
    for bucket in BUCKETS:
        bucket_rows = [row for row in rows if row["bucket"] == bucket]
        out: dict[str, Any] = {"pages": bucket_counts.get(bucket, 0)}
        if bucket == "like_for_like":
            out["both_drawn"] = sum(1 for row in bucket_rows if row["subtype"] == "both_drawn")
            out["both_blank"] = sum(1 for row in bucket_rows if row["subtype"] == "both_blank")
        if bucket in PAIRED_BUCKETS:
            timing: dict[str, Any] = {}
            for metric in TIMING_METRICS:
                block = _timing_block(bucket_rows, TIMING_ATTRS[metric])
                paired = block["paired"]
                if paired is not None:
                    total = overall_n.get(metric, 0)
                    paired["contribution_to_paired_mean_delta"] = (
                        r4(paired["sum_delta"] / total) if total else None
                    )
                timing[metric] = block
            out["timing"] = timing
            out["quality"] = {
                "mae": _quality_block(bucket_rows, "mae"),
                "cer": _quality_block(bucket_rows, "cer"),
            }
        else:
            out["timing"] = None
            out["quality"] = None
        buckets[bucket] = out
    return {
        "units": "milliseconds per page; deltas are candidate minus baseline on the same page",
        "paired": overall,
        "buckets": buckets,
    }


def _page_records(base: Run, cand: Run, rows: Sequence[Mapping[str, Any]],
                  page_codecs: Mapping[tuple[str, int], list[str] | None] | None,
                  codecs_enabled: bool) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    for row in rows:
        key = row["key"]
        doc_key, page = key
        doc_id, relpath, sha = _page_display(base, cand, doc_key)
        if codecs_enabled:
            codecs: list[str] | None = page_codecs.get(key) if page_codecs is not None else None
        else:
            codecs = None
        out.append({
            "doc": doc_id,
            "relpath": relpath,
            "sha256": sha,
            "page": page,
            "bucket": row["bucket"],
            "subtype": row["subtype"],
            "baseline": _page_view(row["base"], row["base_ink"], row["base_ink_error"]),
            "candidate": _page_view(row["cand"], row["cand_ink"], row["cand_ink_error"]),
            "codecs": codecs,
        })
    return out


def _input_info(run: Run) -> dict[str, Any]:
    manifest = run.report.get("manifest") if isinstance(run.report.get("manifest"), dict) else {}
    inputs = manifest.get("inputs") if isinstance(manifest.get("inputs"), dict) else {}
    return {
        "report": str(run.report_path),
        "output_dir": str(run.out_dir),
        "schema": run.report.get("schema"),
        "lib_sha256": inputs.get("lib_sha256"),
        "plan_sha256": manifest.get("plan_sha256"),
        "complete": run.report.get("complete") if isinstance(run.report.get("complete"), bool) else None,
    }


def build_report(
    baseline: str | os.PathLike[str],
    candidate: str | os.PathLike[str],
    *,
    corpus_roots: Sequence[str | os.PathLike[str]] = (),
    codecs: bool = False,
    pdfimages: str = "pdfimages",
    pdfimages_timeout: float = DEFAULT_PDFIMAGES_TIMEOUT_S,
    codec_cache: str | os.PathLike[str] | None = None,
) -> dict[str, Any]:
    """Build the attribution report for two raw run output directories."""
    if not (isinstance(pdfimages_timeout, (int, float)) and math.isfinite(pdfimages_timeout) and pdfimages_timeout > 0):
        raise AttributionError("--pdfimages-timeout must be a positive finite number of seconds")
    base = load_run("baseline", baseline)
    cand = load_run("candidate", candidate)

    prim_base = primary_summary(base)
    prim_cand = primary_summary(cand)
    rows = classify_pages(base, cand)
    counts = _counts(base, cand, rows, prim_base, prim_cand)
    attribution = _attribution_section(rows, {b: counts["pages"][b] for b in BUCKETS})
    rss = rss_attribution(base, cand, rows)
    rss["baseline"] = prim_base["peak_mib"]
    rss["candidate"] = prim_cand["peak_mib"]

    if codecs:
        nd_by_doc = Counter(row["key"][0] for row in rows if row["bucket"] == "newly_drawn")
        codec_section, page_codecs = codec_attribution(
            base, cand, rows,
            corpus_roots=[Path(root).expanduser() for root in corpus_roots],
            pdfimages=pdfimages,
            pdfimages_timeout=pdfimages_timeout,
            codec_cache=codec_cache,
            newly_drawn_by_doc=nd_by_doc,
        )
    else:
        codec_section = {
            "enabled": False,
            "reason": "pass --codecs (and --corpus DIR when the PDF paths in report.json are gone) to run pdfimages -list per document",
        }
        page_codecs = None

    pages = counts["pages"]
    paired = pages["paired"]
    paired_sum_of_buckets = sum(pages[b] for b in PAIRED_BUCKETS) + pages["unpaired_failed"] + pages["both_failed"]
    if paired_sum_of_buckets != paired:
        raise RuntimeError("page classification invariant violated: paired %d != classes %d" % (paired, paired_sum_of_buckets))
    if pages["union"] != paired + pages["only_baseline"] + pages["only_candidate"]:
        raise RuntimeError("page classification invariant violated: union != paired + only_baseline + only_candidate")

    # Missing-data counters (kept separate from failures).
    inspected = [row for row in rows if row["base"] is not None and row["cand"] is not None
                 and row["base"].measured and row["cand"].measured]
    png_missing = {"baseline": sum(1 for row in inspected if row["base_ink"] == "missing"),
                   "candidate": sum(1 for row in inspected if row["cand_ink"] == "missing")}
    png_unreadable = {"baseline": sum(1 for row in inspected if row["base_ink"] == "unreadable"),
                      "candidate": sum(1 for row in inspected if row["cand_ink"] == "unreadable")}
    missing_render = {
        "baseline": sum(1 for pg in base.pages.values() if pg.measured and pg.render_ms is None),
        "candidate": sum(1 for pg in cand.pages.values() if pg.measured and pg.render_ms is None),
    }
    missing_rss = {
        "baseline": sum(1 for doc in base.docs.values() if doc.measured_pages > 0 and doc.peak_mib is None),
        "candidate": sum(1 for doc in cand.docs.values() if doc.measured_pages > 0 and doc.peak_mib is None),
    }
    missing_data = {
        "ink": {
            "paired_measured_pages_inspected": len(inspected),
            "png_missing": png_missing,
            "png_unreadable": png_unreadable,
            "unclassified_pages": pages["unclassified_ink"],
        },
        "measured_pages_without_render_ms": missing_render,
        "measured_docs_without_rss": missing_rss,
        "docs_only_baseline": counts["docs"]["only_baseline"],
        "docs_only_candidate": counts["docs"]["only_candidate"],
        "codec": {
            "pages_unknown": codec_section.get("pages_unknown_codec") if codecs else None,
            "docs_unavailable": codec_section.get("docs_unavailable") if codecs else None,
        },
    }

    failures = {
        "baseline": {
            "pages_failed": prim_base["pages_failed"],
            "pages_metrics_failed": prim_base["pages_metrics_failed"],
            "failures_total": prim_base["failures_total"],
            "by_stage": prim_base["failures_by_stage"],
            "by_reason": prim_base["failures_by_reason"],
        },
        "candidate": {
            "pages_failed": prim_cand["pages_failed"],
            "pages_metrics_failed": prim_cand["pages_metrics_failed"],
            "failures_total": prim_cand["failures_total"],
            "by_stage": prim_cand["failures_by_stage"],
            "by_reason": prim_cand["failures_by_reason"],
        },
        "unpaired_failed": pages["unpaired_failed"],
        "both_failed": pages["both_failed"],
    }

    warnings: list[str] = []
    if pages["only_baseline"] or pages["only_candidate"] or counts["docs"]["only_baseline"] or counts["docs"]["only_candidate"]:
        warnings.append(
            "plans differ: %d page(s) only in baseline, %d only in candidate; %d document(s) only in baseline, %d only in candidate. "
            "Each run's primary metrics still cover all of its own pages."
            % (pages["only_baseline"], pages["only_candidate"], counts["docs"]["only_baseline"], counts["docs"]["only_candidate"])
        )
    if pages["unpaired_failed"] or pages["both_failed"]:
        warnings.append(
            "%d paired page(s) were measured on one side only and %d on neither; they stay in each run's primary metrics but have no paired delta."
            % (pages["unpaired_failed"], pages["both_failed"])
        )
    if pages["unclassified_ink"]:
        warnings.append(
            "%d page(s) measured in both runs have missing or unreadable PNG ink evidence (baseline: %d missing, %d unreadable; candidate: %d missing, %d unreadable); "
            "they are excluded from like-for-like and counted as unclassified_ink."
            % (pages["unclassified_ink"], png_missing["baseline"], png_unreadable["baseline"],
               png_missing["candidate"], png_unreadable["candidate"])
        )
    if prim_base["pages_metrics_failed"] or prim_cand["pages_metrics_failed"]:
        warnings.append(
            "%d baseline and %d candidate page(s) had status metrics_error: timings count, quality does not."
            % (prim_base["pages_metrics_failed"], prim_cand["pages_metrics_failed"])
        )
    if missing_render["baseline"] or missing_render["candidate"]:
        warnings.append(
            "%d baseline and %d candidate measured page(s) have no numeric render_ms; they count as measured but contribute no render delta."
            % (missing_render["baseline"], missing_render["candidate"])
        )
    if missing_rss["baseline"] or missing_rss["candidate"]:
        warnings.append(
            "%d baseline and %d candidate measured document(s) have no numeric peak_mib; RSS statistics leave them out."
            % (missing_rss["baseline"], missing_rss["candidate"])
        )
    if codecs and codec_section["docs_unavailable"]:
        warnings.append(
            "codec data unavailable for %d of %d document(s) (%d planned page(s) counted as codec unknown): %s"
            % (codec_section["docs_unavailable"], codec_section["docs_total"], codec_section["pages_unknown_codec"],
               ", ".join("%s [%s]" % (item["doc"], item["status"]) for item in codec_section["doc_failures"][:8]))
        )

    plans_identical = not (pages["only_baseline"] or pages["only_candidate"]
                           or counts["docs"]["only_baseline"] or counts["docs"]["only_candidate"])
    complete = bool(
        plans_identical
        and pages["paired"] == pages["union"]
        and pages["unpaired_failed"] == 0
        and pages["both_failed"] == 0
        and pages["unclassified_ink"] == 0
        and pages["scored_both"] == pages["paired"]
        and missing_render["baseline"] == 0 and missing_render["candidate"] == 0
        and missing_rss["baseline"] == 0 and missing_rss["candidate"] == 0
        and (not codecs or (codec_section["docs_unavailable"] == 0 and codec_section["pages_unknown_codec"] == 0))
    )

    report: dict[str, Any] = {
        "schema": SCHEMA,
        "complete": complete,
        "inputs": {
            "baseline": _input_info(base),
            "candidate": _input_info(cand),
            "plan": {
                "identical": plans_identical,
                "pages_only_baseline": pages["only_baseline"],
                "pages_only_candidate": pages["only_candidate"],
            },
            "codecs": {
                "enabled": bool(codecs),
                "pdfimages": codec_section.get("tool") if codecs else None,
                "corpus_roots": [str(Path(root).expanduser()) for root in corpus_roots] if codecs else [],
            },
        },
        "counts": counts,
        "primary": {
            "baseline": prim_base,
            "candidate": prim_cand,
            "delta_candidate_minus_baseline": primary_delta(prim_base, prim_cand),
        },
        "attribution": attribution,
        "rss": rss,
        "codecs": codec_section,
        "failures": failures,
        "missing_data": missing_data,
        "warnings": warnings,
        "definitions": DEFINITIONS,
        "pages": _page_records(base, cand, rows, page_codecs, codecs),
    }
    return report


# ---------------------------------------------------------------------------
# Text report
# ---------------------------------------------------------------------------

def _f(value: float | None, nd: int = 2) -> str:
    return "-" if value is None else ("%.*f" % (nd, value))


def _fd(value: float | None, nd: int = 2) -> str:
    return "-" if value is None else ("%+.*f" % (nd, value))


def _cell(d: Mapping[str, Any] | None, with_max: bool = False) -> str:
    if not d:
        return "n=0"
    text = "n=%d mean=%s p50=%s p95=%s" % (d["n"], _f(d["mean"], 3), _f(d["p50"], 2), _f(d["p95"], 2))
    if with_max:
        text += " max=%s" % _f(d["max"], 2)
    return text


def render_text(report: Mapping[str, Any]) -> str:
    """Render the human-readable attribution report."""
    lines: list[str] = []
    add = lines.append
    inp = report["inputs"]
    counts = report["counts"]
    pages = counts["pages"]
    docs = counts["docs"]
    primary = report["primary"]
    delta = primary["delta_candidate_minus_baseline"]
    attr = report["attribution"]
    rss = report["rss"]

    add("Manuals page-level attribution (candidate - baseline)")
    for side in ("baseline", "candidate"):
        info = inp[side]
        add("  %-9s: %s" % (side, info["report"]))
        add("             lib %s, planned %d pages / %d docs, measured %d pages"
            % (info.get("lib_sha256") or "-", pages["planned"][side], docs["planned"][side], pages["measured"][side]))
    add("  plan     : %s (paired pages %d; only baseline %d, only candidate %d; paired docs %d)"
        % ("identical" if inp["plan"]["identical"] else "DIFFERS",
           pages["paired"], pages["only_baseline"], pages["only_candidate"], docs["paired"]))
    add("")

    add("Page classes (every planned page of either run, union = %d)" % pages["union"])
    add("  like-for-like             %5d  ink state unchanged (both drawn %d, both blank %d)"
        % (pages["like_for_like"], pages["like_for_like_both_drawn"], pages["like_for_like_both_blank"]))
    add("  newly drawn               %5d  baseline blank -> candidate ink (formerly blank pages now drawn)" % pages["newly_drawn"])
    add("  newly blank               %5d  baseline ink -> candidate blank (content lost)" % pages["newly_blank"])
    add("  ink unclassified          %5d  measured in both, PNG ink evidence missing or unreadable" % pages["unclassified_ink"])
    add("  unpaired, one side failed %5d" % pages["unpaired_failed"])
    add("  both failed               %5d" % pages["both_failed"])
    add("  only in baseline run      %5d" % pages["only_baseline"])
    add("  only in candidate run     %5d" % pages["only_candidate"])
    add("  scored ok in both runs    %5d of %d paired pages" % (pages["scored_both"], pages["paired"]))
    add("")

    add("Primary metrics: ALL measured pages of each run, nothing dropped (same definitions as run.py summary)")
    for metric in ("render", "extract", "repeat", "open"):
        b = primary["baseline"]["latency_ms"].get(metric)
        c = primary["candidate"]["latency_ms"].get(metric)
        add("  %-8s baseline  %-40s | candidate %-40s | delta mean %s ms"
            % (metric + " ms", _cell(b), _cell(c), _fd(delta.get("%s_mean_ms" % metric))))
    add("  %-8s baseline  %-40s | candidate %-40s | delta mean %s, p95 %s MiB"
        % ("RSS MiB", _cell(primary["baseline"]["peak_mib"], with_max=True),
           _cell(primary["candidate"]["peak_mib"], with_max=True),
           _fd(delta.get("rss_mean_mib")), _fd(delta.get("rss_p95_mib"))))
    pb, pc = primary["baseline"], primary["candidate"]
    add("  quality  MAE mean %s -> %s (%s), CER mean %s -> %s (%s), missing glyphs sum %s -> %s (%s)"
        % (_f((pb["quality"]["mae"] or {}).get("mean"), 4), _f((pc["quality"]["mae"] or {}).get("mean"), 4),
           _fd(delta.get("mae_mean"), 4),
           _f((pb["quality"]["cer"] or {}).get("mean"), 4), _f((pc["quality"]["cer"] or {}).get("mean"), 4),
           _fd(delta.get("cer_mean"), 4),
           ((pb["quality"]["missing_glyphs"] or {}).get("sum", "-")), ((pc["quality"]["missing_glyphs"] or {}).get("sum", "-")),
           _fd(delta.get("missing_glyphs_sum"), 0) if delta.get("missing_glyphs_sum") is not None else "-"))
    add("  search   pages with hits %d/%d -> %d/%d (hit rate delta %s), mean %s -> %s ms"
        % (pb["search"]["pages_with_hits"], pb["search"]["pages_measured"],
           pc["search"]["pages_with_hits"], pc["search"]["pages_measured"],
           _fd(delta.get("search_hit_rate"), 4),
           _f((pb["latency_ms"].get("search") or {}).get("mean"), 3),
           _f((pc["latency_ms"].get("search") or {}).get("mean"), 3)))
    add("  counts   baseline: pages ok %d, metrics_error %d, failed %d | candidate: pages ok %d, metrics_error %d, failed %d"
        % (pb["pages_ok"], pb["pages_metrics_failed"], pb["pages_failed"],
           pc["pages_ok"], pc["pages_metrics_failed"], pc["pages_failed"]))
    add("")

    add("Paired timing by page class (ms, candidate - baseline on the same page)")
    add("  contribution = bucket sum(delta) / all paired pages for that metric; contributions add up to the paired overall delta")
    for bucket in PAIRED_BUCKETS:
        entry = attr["buckets"][bucket]
        timing = entry.get("timing") or {}
        if not any((timing.get(metric) or {}).get("paired") for metric in TIMING_METRICS):
            add("  %s: pages=%d, no page with a paired timing" % (bucket, entry["pages"]))
            continue
        extra = ""
        if bucket == "like_for_like":
            extra = " (both drawn %d, both blank %d)" % (entry["both_drawn"], entry["both_blank"])
        add("  %s: pages=%d%s" % (bucket, entry["pages"], extra))
        for metric in TIMING_METRICS:
            block = timing.get(metric) or {}
            paired = block.get("paired")
            if not paired:
                add("      %-7s no page measured in both runs with a numeric value" % metric)
                continue
            add("      %-7s pairs=%4d  base %10s -> cand %10s  delta %10s  contribution %10s"
                % (metric, paired["n"], _f(paired["baseline_mean"], 3), _f(paired["candidate_mean"], 3),
                   _fd(paired["mean_delta"], 3), _fd(paired.get("contribution_to_paired_mean_delta"), 3)))
        quality = entry.get("quality") or {}
        for metric in ("mae", "cer"):
            q = quality.get(metric)
            if q:
                add("      %-7s pairs=%4d  base %10s -> cand %10s  delta %10s  (pages scored ok on both sides)"
                    % (metric, q["n"], _f(q["baseline_mean"], 4), _f(q["candidate_mean"], 4), _fd(q["mean_delta"], 4)))
    add("  paired overall (all pages measured in both runs):")
    for metric in TIMING_METRICS:
        paired = attr["paired"].get(metric)
        if not paired:
            add("      %-7s no paired values" % metric)
            continue
        add("      %-7s pairs=%4d  base %10s -> cand %10s  delta %10s  median delta %10s"
            % (metric, paired["n"], _f(paired["baseline_mean"], 3), _f(paired["candidate_mean"], 3),
               _fd(paired["mean_delta"], 3), _fd(paired["median_delta"], 3)))
    add("  note: the paired overall view excludes pages that failed on one side and is not the primary all-pages metric above")
    add("")

    add("RSS peak per document (MiB; a worker process peak, not split per page)")
    add("  all measured docs: baseline %s | candidate %s" % (_cell(rss["baseline"], with_max=True), _cell(rss["candidate"], with_max=True)))
    add("  delta: mean %s, p95 %s, max %s MiB"
        % (_fd(delta.get("rss_mean_mib")), _fd(delta.get("rss_p95_mib")), _fd(delta.get("rss_max_mib"))))
    paired_rss = rss.get("paired_docs")
    if paired_rss:
        add("  paired docs: n=%d, mean %s -> %s, delta mean %s, median %s, sum %s MiB"
            % (paired_rss["n"], _f(paired_rss["baseline_mean"], 3), _f(paired_rss["candidate_mean"], 3),
               _fd(paired_rss["mean_delta"], 3), _fd(paired_rss["median_delta"], 3), _fd(paired_rss["sum_delta"], 3)))
    for group, label in (("has_newly_drawn", "with newly drawn pages   "), ("no_newly_drawn", "without newly drawn pages")):
        g = rss["doc_groups"][group]
        paired = g.get("paired")
        add("  docs %s docs=%-4d newly drawn pages=%-4d baseline %s | candidate %s | paired mean delta %s"
            % (label, g["docs"], g["newly_drawn_pages"], _cell(g["baseline"], with_max=False),
               _cell(g["candidate"], with_max=False), _fd((paired or {}).get("mean_delta"), 3)))
    if rss["docs"]:
        add("  largest paired document RSS changes:")
        for item in rss["docs"][:5]:
            add("    %-6s %-44s %8s -> %8s (%s MiB)  newly drawn %d, like-for-like %d"
                % (item["doc"], _short(item["relpath"], 44), _f(item["baseline_peak_mib"]), _f(item["candidate_peak_mib"]),
                   _fd(item["delta_mib"]), item["newly_drawn_pages"], item["like_for_like_pages"]))
    add("")

    codecs = report["codecs"]
    if not codecs.get("enabled"):
        add("Codec attribution: disabled (pass --codecs with --corpus DIR to run pdfimages -list per document)")
    else:
        add("Codec attribution by page (pdfimages -list; a page with several codecs is counted under each; RSS is per document)")
        add("  tool %s; codec data for %d/%d docs and %d/%d planned pages; %d pages unknown (pdfimages failed or PDF missing); %d page(s) with several codecs"
            % (codecs["tool"], codecs["docs_ok"], codecs["docs_total"], codecs["pages_with_codec_data"],
               codecs["pages_planned"], codecs["pages_unknown_codec"], codecs["pages_multi_codec"]))
        add("  %-11s %5s %5s %4s %4s | %-27s | %-20s | %4s | %s"
            % ("codec", "pages", "pair", "new", "like", "render base -> cand (delta)", "extract delta", "docs", "RSS base -> cand (delta)"))
        for name, row in codecs["codecs"].items():
            render = row.get("render") or {}
            extract = row.get("extract") or {}
            rs = row["rss"]
            rbd = rs.get("baseline") or {}
            rcd = rs.get("candidate") or {}
            rpd = rs.get("paired") or {}
            add("  %-11s %5d %5d %4d %4d | %7s -> %7s (%8s) | %8s (%7s)      | %4d | %7s -> %7s (%8s)"
                % (name, row["pages_planned"], row["pages_paired_measured"], row["newly_drawn"], row["like_for_like"],
                   _f(render.get("baseline_mean"), 2), _f(render.get("candidate_mean"), 2), _fd(render.get("mean_delta"), 2),
                   _fd(extract.get("mean_delta"), 3), extract.get("n", "-"),
                   row["docs"], _f(rbd.get("mean"), 1), _f(rcd.get("mean"), 1), _fd(rpd.get("mean_delta"), 2)))
        if codecs["doc_failures"]:
            add("  codec data unavailable for %d document(s):" % codecs["docs_unavailable"])
            for item in codecs["doc_failures"][:10]:
                add("    %-6s %-40s %-11s %s" % (item["doc"], _short(item["relpath"], 40), item["status"], _short(item["error"] or "", 90)))
            if len(codecs["doc_failures"]) > 10:
                add("    ... and %d more (see codecs.doc_failures in the JSON report)" % (len(codecs["doc_failures"]) - 10))
    add("")

    failures = report["failures"]
    add("Failures (pages not ok; metrics_error pages keep timings but have no quality)")
    for side in ("baseline", "candidate"):
        item = failures[side]
        reasons = ", ".join("%s=%d" % (k, v) for k, v in item["by_reason"].items()) or "none"
        add("  %-9s pages failed (not measured) %d, metrics_error %d, failures total %d; by reason: %s"
            % (side, item["pages_failed"], item["pages_metrics_failed"], item["failures_total"], reasons))
    add("  paired pages measured on one side only %d, failed on both %d"
        % (failures["unpaired_failed"], failures["both_failed"]))
    add("")
    md = report["missing_data"]
    ink = md["ink"]
    add("Missing data")
    add("  ink evidence: %d paired measured pages inspected; PNG missing baseline %d, candidate %d; PNG unreadable baseline %d, candidate %d; unclassified %d"
        % (ink["paired_measured_pages_inspected"], ink["png_missing"]["baseline"], ink["png_missing"]["candidate"],
           ink["png_unreadable"]["baseline"], ink["png_unreadable"]["candidate"], ink["unclassified_pages"]))
    add("  measured pages without render_ms: baseline %d, candidate %d; measured docs without RSS: baseline %d, candidate %d"
        % (md["measured_pages_without_render_ms"]["baseline"], md["measured_pages_without_render_ms"]["candidate"],
           md["measured_docs_without_rss"]["baseline"], md["measured_docs_without_rss"]["candidate"]))
    add("  documents only in baseline %d, only in candidate %d; codec pages unknown %s, codec docs unavailable %s"
        % (md["docs_only_baseline"], md["docs_only_candidate"],
           "-" if md["codec"]["pages_unknown"] is None else md["codec"]["pages_unknown"],
           "-" if md["codec"]["docs_unavailable"] is None else md["codec"]["docs_unavailable"]))
    add("")
    add("Warnings")
    if report["warnings"]:
        for warning in report["warnings"]:
            add("  - %s" % warning)
    else:
        add("  none")
    add("")
    if report["complete"]:
        add("Result: COMPLETE (plans identical; every paired page measured, scored ok and classified on both sides)")
    else:
        add("Result: INCOMPLETE (see failures and missing data above; the exit status is 1)")
    return "\n".join(lines) + "\n"


def _short(text: str, width: int) -> str:
    return text if len(text) <= width else text[: width - 3] + "..."


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Repeatable page-level performance attribution for raw manuals benchmark runs: "
            "separates newly drawn formerly blank pages from like-for-like render/extraction, "
            "and attributes RSS per document and (optionally) per image codec. "
            "Primary metrics always keep every measured page."
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Inputs are the raw run output directories of bench/manuals/run.py (report.json plus\n"
            "work/<doc>/worker/<page>.png), baseline and candidate. Compact gate summaries\n"
            "(results-*.json) are rejected: they have no per-page records.\n"
            "\n"
            "Exit status: 0 complete, 1 report written but data missing/failed/unpaired, 2 usage or setup error.\n"
            "Output has no timestamps: same inputs and options give byte-identical JSON.\n"
            "\n"
            "Examples:\n"
            "  attribution.py --baseline /runs/base --candidate /runs/cand\n"
            "  attribution.py --baseline /runs/base --candidate /runs/cand --json attribution.json\n"
            "  attribution.py --baseline base --candidate cand --codecs --corpus /path/to/corpus --codec-cache /runs/codecs.json\n"
            "  attribution.py --baseline base --candidate cand --json - | jq .counts\n"
            "\n"
            "Tests: python3 bench/manuals/test_attribution.py -v\n"
        ),
    )
    parser.add_argument("--baseline", required=True, metavar="DIR",
                        help="baseline raw run output directory (contains report.json and work/), or its report.json")
    parser.add_argument("--candidate", required=True, metavar="DIR",
                        help="candidate raw run output directory (contains report.json and work/), or its report.json")
    parser.add_argument("--json", metavar="PATH",
                        help="write the full JSON report to PATH; '-' prints JSON instead of the text report")
    parser.add_argument("--corpus", action="append", default=[], metavar="DIR",
                        help="corpus root used to locate PDFs for --codecs when the document paths in report.json are gone; repeatable")
    parser.add_argument("--codecs", action="store_true",
                        help="attribute pages and document RSS by image codec with pdfimages -list (optional, slow on large scans)")
    parser.add_argument("--pdfimages", default="pdfimages", metavar="EXE",
                        help="pdfimages executable used with --codecs (default: pdfimages on PATH)")
    parser.add_argument("--pdfimages-timeout", type=float, default=DEFAULT_PDFIMAGES_TIMEOUT_S, metavar="S",
                        help="seconds allowed for each pdfimages call (default: %(default)g)")
    parser.add_argument("--codec-cache", metavar="PATH",
                        help="with --codecs: JSON cache of successful pdfimages page->codec results keyed by document sha256, reused by later runs (failed probes are retried)")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if not (math.isfinite(args.pdfimages_timeout) and args.pdfimages_timeout > 0):
        parser.error("--pdfimages-timeout must be a positive finite number of seconds")
    if args.codec_cache and not args.codecs:
        parser.error("--codec-cache requires --codecs")
    try:
        report = build_report(
            args.baseline,
            args.candidate,
            corpus_roots=args.corpus,
            codecs=args.codecs,
            pdfimages=args.pdfimages,
            pdfimages_timeout=args.pdfimages_timeout,
            codec_cache=args.codec_cache,
        )
    except AttributionError as exc:
        print("attribution.py: error: %s" % exc, file=sys.stderr)
        return 2
    if args.json == "-":
        output = json.dumps(report, indent=2, ensure_ascii=False, allow_nan=False) + "\n"
    else:
        if args.json:
            text = json.dumps(report, indent=2, ensure_ascii=False, allow_nan=False) + "\n"
            try:
                target = Path(args.json).expanduser()
                tmp = target.with_name(target.name + ".tmp")
                tmp.write_text(text, encoding="utf-8")
                os.replace(tmp, target)
            except OSError as exc:
                print("attribution.py: error: cannot write JSON report to %s: %s" % (args.json, exc), file=sys.stderr)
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
    return 0 if report["complete"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
