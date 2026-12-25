#!/usr/bin/env python3
"""Tests for bench/manuals/attribution.py (page-level performance attribution).

Run from the project root:

    python3 bench/manuals/test_attribution.py -v
    python3 -m unittest discover -s bench/manuals -p 'test_attribution.py' -v

Every test builds its own raw-run fixtures inside a temporary directory:
real PNGs written by a small stdlib encoder plus report.json documents whose
summaries are computed by run.summarize itself, so the primary-metric parity
test compares attribution.py against the real coordinator code. No corpus,
no network and no Pillow are required. Two optional tests use Pillow (gray
conversion cross-check, PDF generation) and the real pdfimages binary; they
are skipped with a clear reason when those are absent.

What the main fixture contains (baseline -> candidate):
  doc_a  p1 like-for-like drawn (10.0 -> 9.5 ms)     p2 newly drawn (5.0 -> 80.0 ms)
         p3 like-for-like blank (2.0 -> 2.0 ms)
  doc_b  p1 like-for-like drawn (20.0 -> 19.0 ms)    p2 newly blank (30.0 -> 3.0 ms)
         p3 like-for-like drawn, candidate metrics_error (40.0 -> 39.0 ms)
  doc_c  p1 PNG file missing in baseline -> unclassified_ink (15.0 -> 16.0 ms)
         p2 baseline worker_error -> unpaired_failed (candidate 11.0 ms)
         p3 worker_error in both -> both_failed
         p4 planned only in candidate (9.0 ms)
  doc_d  copy-restricted render-only pages (extract_ms null on both sides)
  doc_e  planned only in the baseline run
  doc_f  planned only in the candidate run (70.0 ms, 100 MiB RSS)
"""

from __future__ import annotations

import io
import json
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import attribution  # noqa: E402
import run as coordinator  # noqa: E402

try:
    from PIL import Image
except Exception:  # pragma: no cover - Pillow missing
    Image = None

try:
    import metrics as reference_metrics
except Exception:  # pragma: no cover - Pillow missing
    reference_metrics = None

REAL_PDFIMAGES = shutil.which("pdfimages")


# ---------------------------------------------------------------------------
# PNG encoding helpers (stdlib only)
# ---------------------------------------------------------------------------

def png_chunk(tag: bytes, payload: bytes) -> bytes:
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)


def encode_png(
    width: int,
    height: int,
    rows: list[bytes],
    color_type: int = 6,
    *,
    bit_depth: int = 8,
    plte: bytes | None = None,
    trns: bytes | None = None,
    interlace: int = 0,
    filters: list[int] | None = None,
) -> bytes:
    """Encode unfiltered scanlines as an 8-bit PNG, optionally with filters 0-4."""
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}.get(color_type, 1)
    bpp = max(1, channels * bit_depth // 8)
    stride = len(rows[0])
    out = bytearray()
    prev = bytes(stride)
    for y, row in enumerate(rows):
        ft = filters[y % len(filters)] if filters else 0
        if ft == 0:
            out.append(0)
            out += row
        else:
            out.append(ft)
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                up = prev[i] if y else 0
                upper_left = prev[i - bpp] if (y and i >= bpp) else 0
                if ft == 1:
                    pred = left
                elif ft == 2:
                    pred = up
                elif ft == 3:
                    pred = (left + up) // 2
                elif ft == 4:
                    pred = attribution._paeth(left, up, upper_left)
                else:
                    pred = 0
                out.append((row[i] - pred) & 0xFF)
        prev = row
    ihdr = struct.pack(">IIBBBBB", width, height, bit_depth, color_type, 0, 0, interlace)
    chunks = [png_chunk(b"IHDR", ihdr)]
    if plte is not None:
        chunks.append(png_chunk(b"PLTE", plte))
    if trns is not None:
        chunks.append(png_chunk(b"tRNS", trns))
    chunks.append(png_chunk(b"IDAT", zlib.compress(bytes(out), 6)))
    chunks.append(png_chunk(b"IEND", b""))
    return attribution.PNG_SIGNATURE + b"".join(chunks)


def rgba_rows(width: int, height: int, rgba: tuple[int, int, int, int] = (255, 255, 255, 255)) -> list[bytes]:
    return [bytes(rgba) * width for _ in range(height)]


def white_png(width: int = 24, height: int = 16) -> bytes:
    return encode_png(width, height, rgba_rows(width, height), 6)


def inked_png(width: int = 24, height: int = 16, at: tuple[int, int] = (5, 5),
              color: tuple[int, int, int, int] = (0, 0, 0, 255)) -> bytes:
    rows = [bytearray(bytes((255, 255, 255, 255)) * width) for _ in range(height)]
    x, y = at
    rows[y][4 * x:4 * x + 4] = bytes(color)
    return encode_png(width, height, [bytes(row) for row in rows], 6)


# ---------------------------------------------------------------------------
# Raw-run fixture builders
# ---------------------------------------------------------------------------

PNG_INK = inked_png()
PNG_WHITE = white_png()


def png_rel(doc_id: str, page: int) -> str:
    return "work/%s/worker/%d.png" % (doc_id, page)


def record_page(
    page: int,
    *,
    status: str = "ok",
    render: float | None = 10.0,
    extract: float | None = 0.5,
    repeat: float | None = 0.4,
    search: float | None = 20.0,
    hits: float | None = None,
    text_skipped: bool = False,
    search_na: bool = False,
    mae: float | None = 1.0,
    cer: float | None = 0.05,
    glyphs: float | None = 0.0,
    png: str | None = None,
    stage: str | None = None,
    reason: str | None = None,
    error: str | None = None,
    quality_error: str | None = None,
    repeat_x: float | None = None,
) -> dict:
    """A page record in the shape run.py writes (see README raw data)."""
    measured = status in ("ok", "metrics_error")
    scored = status == "ok"
    if measured and repeat_x is None and render and repeat is not None:
        repeat_x = round(repeat / render, 4)
    if status == "ok":
        stage_value, reason_value = stage, reason
    elif status == "metrics_error":
        stage_value = stage if stage is not None else "metrics"
        reason_value = reason if reason is not None else "compare_error"
    else:
        stage_value = stage if stage is not None else "worker"
        reason_value = reason if reason is not None else "worker_error"
    return {
        "page": page,
        "status": status,
        "stage": stage_value,
        "reason": reason_value,
        "error": error,
        "text_skipped": bool(text_skipped),
        "render_ms": render if measured else None,
        "extract_ms": (extract if not text_skipped else None) if measured else None,
        "search_ms": (search if not text_skipped and not search_na else None) if measured else None,
        "search_hits": (hits if not text_skipped and not search_na else None) if measured else None,
        "repeat_ms": repeat if measured else None,
        "repeat_x": repeat_x if measured else None,
        "search_na": bool(search_na),
        "mae": mae if scored else None,
        "cer": cer if scored else None,
        "missing_glyphs": glyphs if scored else None,
        "quality_error": quality_error if scored else None,
        "png": png,
        "txt": None,
    }


def make_doc(
    doc_id: str,
    relpath: str,
    sha: str,
    pages: list[dict],
    *,
    peak_mib: float | None,
    open_ms: float = 0.30,
    worker_status: str = "ok",
    copy_restricted: bool = False,
    encrypted: bool = False,
    path: str | None = None,
    warnings: list[str] | None = None,
) -> dict:
    measured = any(p["status"] in ("ok", "metrics_error") for p in pages)
    return {
        "id": doc_id,
        "relpath": relpath,
        "sha256": sha,
        "path": path if path is not None else "/old/machine/corpus/" + relpath,
        "size_bytes": 12345,
        "page_count": max([p["page"] for p in pages] + [len(pages)]),
        "encrypted": encrypted,
        "encryption": None,
        "copy_restricted": copy_restricted,
        "worker_env": {},
        "pages_planned": [p["page"] for p in pages],
        "worker_status": worker_status,
        "complete": worker_status == "ok" and all(p["status"] == "ok" for p in pages),
        "returncode": 0,
        "timed_out": False,
        "timeout_s": 300.0,
        "duration_ms": 1.0,
        "open_ms": open_ms if measured else None,
        "peak_mib": peak_mib if measured else None,
        "error": None,
        "stderr_tail": "",
        "warnings": list(warnings or []),
        "cache": {
            "worker_reused": False,
            "failure_record_reused": False,
            "quality_entries_computed": 0,
            "quality_entries_reused": 0,
        },
        "pages": pages,
    }


def write_run(root: Path, docs: list[dict], png_files: dict[tuple[str, int], bytes], *,
              lib_sha: str, plan_sha: str) -> Path:
    """Write report.json (summary computed by run.summarize) and the PNG files."""
    root.mkdir(parents=True, exist_ok=True)
    for doc in docs:
        for page in doc["pages"]:
            rel = page.get("png")
            data = png_files.get((doc["id"], page["page"]))
            if rel and data is not None:
                target = root / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
    failures = coordinator.collect_failures(docs)
    summary = coordinator.summarize(docs, failures)
    report = {
        "schema": "bestpdf-manuals-bench/v1",
        "complete": summary["pages_ok"] == summary["pages_planned"],
        "generated_at": "2026-01-01T00:00:00Z",
        "started_at": "2026-01-01T00:00:00Z",
        "duration_s": 1.0,
        "manifest": {
            "inputs": {"lib_sha256": lib_sha, "plan_sha256": plan_sha},
            "corpus_sha256": "0" * 64,
            "state_schema": 1,
        },
        "config": {},
        "environment": {},
        "corpus": {},
        "plan": {"complete": True},
        "summary": summary,
        "failures": failures,
        "docs": docs,
    }
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return root


SHAS = {
    "da": "a" * 64,
    "db": "b" * 64,
    "dc": "c" * 64,
    "dd": "d" * 64,
    "de": "e" * 64,
    "df": "f" * 64,
    "clean": "1" * 64,
}


def main_fixture_docs() -> tuple[list[dict], list[dict], dict[tuple[str, int], bytes], dict[tuple[str, int], bytes]]:
    """Return (baseline docs, candidate docs, baseline PNG files, candidate PNG files)."""
    # ---- doc_a: newly drawn page plus like-for-like drawn/blank pages --------
    da_b = make_doc("da", "cat/doc_a.pdf", SHAS["da"], [
        record_page(1, render=10.0, extract=1.0, repeat=8.5, search=30.0, hits=2.0, mae=5.0, cer=0.2, png=png_rel("da", 1)),
        record_page(2, render=5.0, extract=0.5, repeat=4.5, search=15.0, hits=1.0, mae=60.0, cer=0.9, png=png_rel("da", 2)),
        record_page(3, render=2.0, extract=0.2, repeat=1.9, search=None, hits=None, search_na=True, mae=0.0, cer=None, png=png_rel("da", 3)),
    ], peak_mib=30.0, open_ms=0.30)
    da_c = make_doc("da", "cat/doc_a.pdf", SHAS["da"], [
        record_page(1, render=9.5, extract=1.2, repeat=0.3, search=22.0, hits=2.0, mae=4.0, cer=0.1, png=png_rel("da", 1)),
        record_page(2, render=80.0, extract=0.6, repeat=0.4, search=25.0, hits=1.0, mae=6.0, cer=0.2, png=png_rel("da", 2)),
        record_page(3, render=2.0, extract=0.25, repeat=0.2, search=None, hits=None, search_na=True, mae=0.0, cer=None, png=png_rel("da", 3)),
    ], peak_mib=90.0, open_ms=0.32)

    # ---- doc_b: newly blank page and a candidate metrics_error page ---------
    db_b = make_doc("db", "cat/doc_b.pdf", SHAS["db"], [
        record_page(1, render=20.0, extract=0.8, repeat=18.0, search=40.0, hits=3.0, mae=8.0, cer=0.3, png=png_rel("db", 1)),
        record_page(2, render=30.0, extract=0.9, repeat=28.0, search=42.0, hits=4.0, mae=6.0, cer=0.1, png=png_rel("db", 2)),
        record_page(3, render=40.0, extract=0.9, repeat=38.0, search=44.0, hits=2.0, mae=7.0, cer=0.2, png=png_rel("db", 3)),
    ], peak_mib=40.0, open_ms=0.31)
    db_c = make_doc("db", "cat/doc_b.pdf", SHAS["db"], [
        record_page(1, render=19.0, extract=0.7, repeat=0.3, search=38.0, hits=3.0, mae=7.0, cer=0.2, png=png_rel("db", 1)),
        record_page(2, render=3.0, extract=0.3, repeat=0.2, search=10.0, hits=1.0, mae=55.0, cer=0.8, png=png_rel("db", 2)),
        record_page(3, status="metrics_error", render=39.0, extract=1.0, repeat=0.5, search=45.0, hits=2.0,
                    png=png_rel("db", 3), reason="mae_failed", error="MAE failed on reference", quality_error="MAE failed"),
    ], peak_mib=60.0, open_ms=0.33)

    # ---- doc_c: missing PNG, failures on one/both sides, candidate-only page -
    dc_b = make_doc("dc", "cat/doc_c.pdf", SHAS["dc"], [
        record_page(1, render=15.0, extract=0.6, repeat=14.0, search=20.0, hits=1.0, mae=9.0, cer=0.3, png=png_rel("dc", 1)),
        record_page(2, status="worker_error", reason="worker_timeout", error="timed out after 300 s"),
        record_page(3, status="worker_error", reason="worker_crash", error="exit status 139"),
    ], peak_mib=20.0, open_ms=0.40, worker_status="failed")
    dc_c = make_doc("dc", "cat/doc_c.pdf", SHAS["dc"], [
        record_page(1, render=16.0, extract=0.65, repeat=0.25, search=21.0, hits=1.0, mae=8.0, cer=0.2, png=png_rel("dc", 1)),
        record_page(2, render=11.0, extract=0.4, repeat=0.3, search=12.0, hits=1.0, mae=4.0, cer=0.1, png=png_rel("dc", 2)),
        record_page(3, status="worker_error", reason="worker_crash", error="exit status 139"),
        record_page(4, render=9.0, extract=0.3, repeat=0.2, search=9.0, hits=1.0, mae=3.0, cer=0.1, png=png_rel("dc", 4)),
    ], peak_mib=25.0, open_ms=0.35)

    # ---- doc_d: copy-restricted render-only pages (no text phases) ----------
    dd_b = make_doc("dd", "cat/doc_d.pdf", SHAS["dd"], [
        record_page(1, render=25.0, repeat=24.0, text_skipped=True, search=None, hits=None, mae=None, cer=None, glyphs=None, png=png_rel("dd", 1)),
        record_page(2, render=35.0, repeat=34.0, text_skipped=True, search=None, hits=None, mae=None, cer=None, glyphs=None, png=png_rel("dd", 2)),
    ], peak_mib=25.0, open_ms=0.50, copy_restricted=True, encrypted=True)
    dd_c = make_doc("dd", "cat/doc_d.pdf", SHAS["dd"], [
        record_page(1, render=24.0, repeat=0.3, text_skipped=True, search=None, hits=None, mae=None, cer=None, glyphs=None, png=png_rel("dd", 1)),
        record_page(2, render=33.0, repeat=0.3, text_skipped=True, search=None, hits=None, mae=None, cer=None, glyphs=None, png=png_rel("dd", 2)),
    ], peak_mib=26.0, open_ms=0.52, copy_restricted=True, encrypted=True)

    # ---- doc_e only in baseline, doc_f only in candidate --------------------
    de_b = make_doc("de", "cat/doc_e.pdf", SHAS["de"], [
        record_page(1, render=7.0, extract=0.4, repeat=6.8, search=8.0, hits=0.0, mae=2.0, cer=0.0, png=png_rel("de", 1)),
    ], peak_mib=15.0, open_ms=0.20)
    df_c = make_doc("df", "cat/doc_f.pdf", SHAS["df"], [
        record_page(1, render=70.0, extract=0.7, repeat=0.5, search=30.0, hits=1.0, mae=5.0, cer=0.1, png=png_rel("df", 1)),
    ], peak_mib=100.0, open_ms=0.60)

    base_png = {
        ("da", 1): PNG_INK, ("da", 2): PNG_WHITE, ("da", 3): PNG_WHITE,
        ("db", 1): PNG_INK, ("db", 2): PNG_INK, ("db", 3): PNG_INK,
        # ("dc", 1) is deliberately absent: baseline PNG file missing
        ("dd", 1): PNG_INK, ("dd", 2): PNG_INK,
        ("de", 1): PNG_INK,
    }
    cand_png = {
        ("da", 1): PNG_INK, ("da", 2): PNG_INK, ("da", 3): PNG_WHITE,
        ("db", 1): PNG_INK, ("db", 2): PNG_WHITE, ("db", 3): PNG_INK,
        ("dc", 1): PNG_INK, ("dc", 2): PNG_INK, ("dc", 4): PNG_INK,
        ("dd", 1): PNG_INK, ("dd", 2): PNG_INK,
        ("df", 1): PNG_INK,
    }
    return [da_b, db_b, dc_b, dd_b, de_b], [da_c, db_c, dc_c, dd_c, df_c], base_png, cand_png


def clean_fixture_docs(pdf_path: str | None = None) -> tuple[list[dict], list[dict], dict[tuple[str, int], bytes]]:
    """A fully complete two-page run (one drawn page, one blank page)."""
    def pages(first_render: float) -> list[dict]:
        return [
            record_page(1, render=first_render, extract=0.5, repeat=0.4, search=20.0, hits=2.0,
                        mae=2.0, cer=0.0, png=png_rel("clean", 1)),
            record_page(2, render=2.0, extract=0.2, repeat=0.2, search=None, hits=None, search_na=True,
                        mae=0.0, cer=None, png=png_rel("clean", 2)),
        ]
    base = [make_doc("clean", "cat/clean.pdf", SHAS["clean"], pages(10.0), peak_mib=20.0, open_ms=0.30, path=pdf_path)]
    cand = [make_doc("clean", "cat/clean.pdf", SHAS["clean"], pages(9.0), peak_mib=20.0, open_ms=0.30, path=pdf_path)]
    return base, cand, {("clean", 1): PNG_INK, ("clean", 2): PNG_WHITE}


def build_main_fixture(root: Path) -> tuple[Path, Path]:
    base_docs, cand_docs, base_png, cand_png = main_fixture_docs()
    base = write_run(root / "baseline", base_docs, base_png, lib_sha="base-lib-sha", plan_sha="plan-1")
    cand = write_run(root / "candidate", cand_docs, cand_png, lib_sha="cand-lib-sha", plan_sha="plan-1")
    return base, cand


def build_clean_fixture(root: Path, pdf_path: str | None = None) -> tuple[Path, Path]:
    base_docs, cand_docs, pngs = clean_fixture_docs(pdf_path)
    base = write_run(root / "baseline", base_docs, pngs, lib_sha="base-lib-sha", plan_sha="plan-clean")
    cand = write_run(root / "candidate", cand_docs, pngs, lib_sha="cand-lib-sha", plan_sha="plan-clean")
    return base, cand


# ---------------------------------------------------------------------------
# Fake pdfimages executable
# ---------------------------------------------------------------------------

PDFIMAGES_HEADER = (
    "page   num  type   width height color comp bpc  enc interp  object ID x-ppi y-ppi size ratio\n"
    + "-" * 92 + "\n"
)


def pdfimages_table(rows: list[tuple[int, str]]) -> str:
    lines = [PDFIMAGES_HEADER]
    for page, codec in rows:
        lines.append("%4d %5d image %6d %5d  gray    1   8  %-5s  no %8d 0   150   150 12.3K 0.5%%\n"
                     % (page, 0, 1200, 1697, codec, 10 + page))
    return "".join(lines)


def make_fake_pdfimages(directory: Path, pdfs: dict[str, dict]) -> Path:
    """Create an executable fake pdfimages in directory; returns its path."""
    directory.mkdir(parents=True, exist_ok=True)
    script = directory / "pdfimages"
    script.write_text(
        "#!/usr/bin/env python3\n"
        "import json, os, sys, time\n"
        "here = os.path.dirname(os.path.abspath(__file__))\n"
        "with open(os.path.join(here, 'pdfimages_config.json'), encoding='utf-8') as fh:\n"
        "    config = json.load(fh)\n"
        "with open(os.path.join(here, 'pdfimages_calls.txt'), 'a', encoding='utf-8') as fh:\n"
        "    fh.write(os.path.basename(sys.argv[-1]) + '\\n')\n"
        "if len(sys.argv) < 3 or sys.argv[1] != '-list':\n"
        "    sys.stderr.write('expected -list PDF\\n'); sys.exit(64)\n"
        "entry = config['pdfs'].get(os.path.basename(sys.argv[-1]))\n"
        "if entry is None:\n"
        "    sys.stderr.write('unknown pdf ' + os.path.basename(sys.argv[-1]) + '\\n'); sys.exit(3)\n"
        "if entry.get('sleep'):\n"
        "    time.sleep(entry['sleep'])\n"
        "if entry.get('exit_code'):\n"
        "    sys.stderr.write(entry.get('stderr', 'boom') + '\\n'); sys.exit(entry['exit_code'])\n"
        "sys.stdout.write(entry['stdout'])\n",
        encoding="utf-8",
    )
    script.chmod(0o755)
    set_fake_pdfimages_config(directory, pdfs)
    return script


def set_fake_pdfimages_config(directory: Path, pdfs: dict[str, dict]) -> None:
    (directory / "pdfimages_config.json").write_text(json.dumps({"pdfs": pdfs}), encoding="utf-8")


def fake_calls(directory: Path) -> list[str]:
    path = directory / "pdfimages_calls.txt"
    if not path.exists():
        return []
    return [line for line in path.read_text(encoding="utf-8").splitlines() if line]


MAIN_PDFS = {
    "doc_a.pdf": {"stdout": pdfimages_table([(1, "jbig2"), (2, "jbig2"), (2, "jpeg")])},
    "doc_b.pdf": {"stdout": pdfimages_table([(1, "jpeg"), (2, "jpeg"), (3, "jpeg")])},
    "doc_c.pdf": {"exit_code": 1, "stderr": "boom: cannot read page tree"},
    "doc_d.pdf": {"stdout": pdfimages_table([(1, "ccitt"), (2, "ccitt")])},
    "doc_e.pdf": {"stdout": pdfimages_table([(1, "image")])},
    "doc_f.pdf": {"stdout": pdfimages_table([(1, "jpx")])},
}


def make_corpus(root: Path, names: list[str]) -> Path:
    """Create dummy PDF files under root/cat/<name> (never opened by the fake tool)."""
    for name in names:
        target = root / "cat" / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(b"%PDF-1.4\n% fixture\n")
    return root


# ---------------------------------------------------------------------------
# PNG decoder tests
# ---------------------------------------------------------------------------

class PngDecoderTests(unittest.TestCase):
    def test_white_rgba_has_no_ink(self):
        self.assertFalse(attribution.decode_png_has_ink(white_png()))

    def test_single_black_pixel_is_ink(self):
        self.assertTrue(attribution.decode_png_has_ink(inked_png()))

    def test_transparent_pixels_are_not_ink(self):
        png = encode_png(8, 4, rgba_rows(8, 4, (0, 0, 0, 0)), 6)
        self.assertFalse(attribution.decode_png_has_ink(png))
        # transparent black plus opaque white stays blank
        rows = [bytearray(bytes((0, 0, 0, 0)) * 8) for _ in range(4)]
        rows[0][:4] = bytes((255, 255, 255, 255))
        self.assertFalse(attribution.decode_png_has_ink(encode_png(8, 4, [bytes(r) for r in rows], 6)))

    def test_alpha_is_composited_onto_white(self):
        # black at alpha 20 composites to gray ~235 (not ink), alpha 60 to ~195 (ink)
        light = encode_png(8, 4, rgba_rows(8, 4, (0, 0, 0, 20)), 6)
        dark = encode_png(8, 4, rgba_rows(8, 4, (0, 0, 0, 60)), 6)
        self.assertFalse(attribution.decode_png_has_ink(light))
        self.assertTrue(attribution.decode_png_has_ink(dark))

    def test_gray_threshold_matches_metrics_level(self):
        blank_rows = [bytes([201]) * 10 for _ in range(4)]
        ink_rows = [bytes([200]) * 10 for _ in range(4)]
        self.assertFalse(attribution.decode_png_has_ink(encode_png(10, 4, blank_rows, 0)))
        self.assertTrue(attribution.decode_png_has_ink(encode_png(10, 4, ink_rows, 0)))

    def test_all_five_filters_reconstruct_rgb_and_rgba(self):
        width, height = 7, 6
        rgb_rows = []
        rgba_rows_ = []
        for y in range(height):
            row = bytearray()
            row_a = bytearray()
            for x in range(width):
                if (x, y) == (4, 3):
                    row += bytes((0, 0, 0))
                    row_a += bytes((0, 0, 0, 255))
                else:
                    row += bytes((250, 248, 240))
                    row_a += bytes((20, 30, 40, 0))  # transparent dark pixels: no ink
            rgb_rows.append(bytes(row))
            rgba_rows_.append(bytes(row_a))
        for filters in ([0], [1], [2], [3], [4], [0, 1, 2, 3, 4]):
            self.assertTrue(attribution.decode_png_has_ink(encode_png(width, height, rgb_rows, 2, filters=filters)),
                            "RGB filters %r" % (filters,))
            self.assertTrue(attribution.decode_png_has_ink(encode_png(width, height, rgba_rows_, 6, filters=filters)),
                            "RGBA filters %r" % (filters,))
        blank_rows = [bytes((250, 248, 240)) * width for _ in range(height)]
        for filters in ([0, 1, 2, 3, 4],):
            self.assertFalse(attribution.decode_png_has_ink(encode_png(width, height, blank_rows, 2, filters=filters)))

    def test_palette_png_with_transparency(self):
        plte = bytes((255, 255, 255, 120, 120, 120, 0, 0, 0))
        rows = [bytes([0]) * 8 for _ in range(4)]
        self.assertFalse(attribution.decode_png_has_ink(encode_png(8, 4, rows, 3, plte=plte)))
        inked = [bytes([0, 0, 1, 0, 0, 0, 0, 0]) for _ in range(4)]
        self.assertTrue(attribution.decode_png_has_ink(encode_png(8, 4, inked, 3, plte=plte)))
        # index 2 is black but transparent through tRNS with alpha 0
        transparent = [bytes([0, 0, 2, 0, 0, 0, 0, 0]) for _ in range(4)]
        self.assertFalse(attribution.decode_png_has_ink(encode_png(8, 4, transparent, 3, plte=plte, trns=bytes((255, 255, 0)))))

    def test_gray_alpha_png(self):
        rows = [bytes((255, 255)) * 6 for _ in range(3)]
        self.assertFalse(attribution.decode_png_has_ink(encode_png(6, 3, rows, 4)))
        rows[1] = bytes((8, 255)) + bytes((255, 255)) * 5
        self.assertTrue(attribution.decode_png_has_ink(encode_png(6, 3, rows, 4)))

    def test_corrupt_or_unsupported_pngs_raise_pngerror(self):
        good = white_png()
        cases = {
            "bad signature": b"not a png at all",
            "truncated": good[: len(good) - 20],
            "no IEND": good[: good.rindex(b"IEND") - 4],
            "16-bit": attribution.PNG_SIGNATURE + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 16, 2, 0, 0, 0))
                       + png_chunk(b"IDAT", zlib.compress(b"\x00" * 32)) + png_chunk(b"IEND", b""),
            "interlaced": attribution.PNG_SIGNATURE + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 2, 0, 0, 1))
                          + png_chunk(b"IDAT", zlib.compress(b"\x00" * 16)) + png_chunk(b"IEND", b""),
            "bad zlib": attribution.PNG_SIGNATURE + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 2, 0, 0, 0))
                        + png_chunk(b"IDAT", b"not zlib") + png_chunk(b"IEND", b""),
            "wrong data length": attribution.PNG_SIGNATURE + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 2, 0, 0, 0))
                                 + png_chunk(b"IDAT", zlib.compress(b"\x00" * 3)) + png_chunk(b"IEND", b""),
        }
        for label, data in cases.items():
            with self.subTest(label=label):
                with self.assertRaises(attribution.PngError):
                    attribution.decode_png_has_ink(data)
        # bad filter type is rejected while decoding rows
        raw = b"\x07" + bytes((255, 255, 255)) * 2
        png = (attribution.PNG_SIGNATURE + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 1, 8, 2, 0, 0, 0))
               + png_chunk(b"IDAT", zlib.compress(raw)) + png_chunk(b"IEND", b""))
        with self.assertRaises(attribution.PngError) as ctx:
            attribution.decode_png_has_ink(png)
        self.assertIn("filter type 7", str(ctx.exception))

    def test_png_ink_state_missing_and_unreadable(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            state, detail = attribution.png_ink_state(root / "absent.png")
            self.assertEqual(state, "missing")
            self.assertIn("not found", detail)
            (root / "junk.png").write_bytes(b"not a png")
            state, detail = attribution.png_ink_state(root / "junk.png")
            self.assertEqual(state, "unreadable")
            self.assertIn("signature", detail)
            (root / "blank.png").write_bytes(white_png())
            self.assertEqual(attribution.png_ink_state(root / "blank.png"), ("blank", None))
            (root / "ink.png").write_bytes(inked_png())
            self.assertEqual(attribution.png_ink_state(root / "ink.png"), ("ink", None))

    @unittest.skipUnless(Image is not None and reference_metrics is not None, "Pillow is required")
    def test_agrees_with_metrics_ink_fraction_on_palette_colours(self):
        rng = random.Random(20261220)
        palette = [
            (255, 255, 255), (0, 0, 0), (200, 200, 200), (201, 201, 201), (100, 100, 100),
            (250, 250, 250), (255, 0, 0), (0, 255, 0), (0, 0, 255), (240, 240, 240),
        ]
        for mode, ctype in (("RGB", 2), ("RGBA", 6)):
            for trial in range(25):
                width, height = 12, 9
                rows = []
                for _ in range(height):
                    row = bytearray()
                    for _ in range(width):
                        r, g, b = rng.choice(palette)
                        if mode == "RGBA":
                            row += bytes((r, g, b, rng.choice((0, 255))))
                        else:
                            row += bytes((r, g, b))
                    rows.append(bytes(row))
                png = encode_png(width, height, rows, ctype)
                with Image.open(io.BytesIO(png)) as image:
                    gray = reference_metrics._to_gray(image)
                expected = reference_metrics._ink_fraction(gray) != 0.0
                self.assertEqual(attribution.decode_png_has_ink(png), expected,
                                 "mode %s trial %d" % (mode, trial))


# ---------------------------------------------------------------------------
# Numeric helper parity with run.py
# ---------------------------------------------------------------------------

class StatHelperTests(unittest.TestCase):
    def test_percentile_and_distribution_match_run(self):
        samples = [
            [5.0],
            [1.0, 2.0],
            [3.0, 1.0, 2.0],
            [10.0, 20.0, 30.0, 40.0, 50.0, 60.0, 70.0, 80.0, 90.0, 100.0],
            [0.1, 0.1, 0.1, 7.7],
        ]
        for values in samples:
            ordered = sorted(values)
            for pct in (1, 10, 50, 90, 95, 99):
                self.assertEqual(attribution.percentile(ordered, pct), coordinator.percentile(ordered, pct))
            self.assertEqual(attribution.distribution(values), coordinator.distribution(values))
        self.assertIsNone(attribution.distribution([]))
        self.assertEqual(attribution.r4(1.23456), 1.2346)
        self.assertTrue(attribution.is_number(3))
        self.assertFalse(attribution.is_number(True))
        self.assertFalse(attribution.is_number(float("nan")))
        self.assertFalse(attribution.is_number("3"))
        self.assertIsNone(attribution.as_number(None))


# ---------------------------------------------------------------------------
# Main fixture: classification, primary metrics, attribution
# ---------------------------------------------------------------------------

class MainFixtureTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="attribution-test-")
        cls.tmp = Path(cls._tmp.name)
        cls.base_dir, cls.cand_dir = build_main_fixture(cls.tmp / "main")
        cls.report = attribution.build_report(cls.base_dir, cls.cand_dir)
        cls.base_raw = json.loads((cls.base_dir / "report.json").read_text())
        cls.cand_raw = json.loads((cls.cand_dir / "report.json").read_text())
        cls.pages = {(p["doc"], p["page"]): p for p in cls.report["pages"]}

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    # -- primary metrics ----------------------------------------------------

    def test_primary_counts_and_stats_match_run_summary(self):
        keys = (
            "docs_planned", "docs_complete", "docs_incomplete", "docs_worker_failed", "docs_measured",
            "pages_planned", "pages_measured", "pages_ok", "pages_metrics_failed", "pages_failed",
            "failures_total", "failures_by_stage", "failures_by_reason", "warnings_total",
            "latency_ms", "peak_mib", "quality", "search",
        )
        self.assertEqual(self.report["primary"]["baseline"], {k: self.base_raw["summary"][k] for k in keys})
        self.assertEqual(self.report["primary"]["candidate"], {k: self.cand_raw["summary"][k] for k in keys})

    def test_primary_keeps_every_measured_page_including_newly_drawn(self):
        pages = self.report["counts"]["pages"]
        self.assertEqual(pages["planned"], {"baseline": 12, "candidate": 13})
        self.assertEqual(pages["measured"], {"baseline": 10, "candidate": 12})
        self.assertEqual(pages["scored"], {"baseline": 10, "candidate": 11})
        # Independent recomputation from the page records, nothing excluded.
        for side in ("baseline", "candidate"):
            measured = [p for p in self.report["pages"] if p[side] and p[side]["measured"]]
            self.assertEqual(len(measured), pages["measured"][side])
            renders = [p[side]["render_ms"] for p in measured]
            self.assertTrue(all(v is not None for v in renders))
            expected = round(sum(renders) / len(renders), 4)
            self.assertEqual(self.report["primary"][side]["latency_ms"]["render"]["n"], len(measured))
            self.assertEqual(self.report["primary"][side]["latency_ms"]["render"]["mean"], expected)
        base_mean = self.report["primary"]["baseline"]["latency_ms"]["render"]["mean"]
        cand_mean = self.report["primary"]["candidate"]["latency_ms"]["render"]["mean"]
        self.assertEqual(base_mean, 18.9)
        self.assertEqual(cand_mean, round(315.5 / 12, 4))  # includes the 80 ms newly drawn page and doc_f
        self.assertEqual(self.report["primary"]["delta_candidate_minus_baseline"]["render_mean_ms"],
                         round(cand_mean - base_mean, 4))
        # The primary render count follows measured pages (10 -> 12), not paired pages (9).
        self.assertEqual(self.report["primary"]["baseline"]["latency_ms"]["render"]["n"], 10)
        self.assertEqual(self.report["primary"]["candidate"]["latency_ms"]["render"]["n"], 12)
        self.assertEqual(self.report["attribution"]["paired"]["render"]["n"], 9)

    def test_primary_extract_leaves_out_render_only_pages(self):
        base_extract = self.report["primary"]["baseline"]["latency_ms"]["extract"]
        cand_extract = self.report["primary"]["candidate"]["latency_ms"]["extract"]
        self.assertEqual(base_extract["n"], 8)   # doc_d (2 pages) and failed pages have no extract
        self.assertEqual(cand_extract["n"], 10)  # doc_d (2 pages) and failed dc p3 excluded
        self.assertEqual(self.report["primary"]["baseline"]["search"]["pages_not_applicable"], 1)
        self.assertEqual(self.report["primary"]["baseline"]["search"]["pages_measured"], 7)
        self.assertEqual(self.report["primary"]["baseline"]["search"]["pages_with_hits"], 6)
        self.assertEqual(self.report["primary"]["baseline"]["search"]["total_hits"], 13)
        self.assertEqual(self.report["primary"]["baseline"]["peak_mib"]["n"], 5)
        self.assertEqual(self.report["primary"]["candidate"]["peak_mib"]["n"], 5)

    # -- classification -----------------------------------------------------

    def test_page_class_counts(self):
        pages = self.report["counts"]["pages"]
        self.assertEqual(pages["like_for_like"], 6)
        self.assertEqual(pages["like_for_like_both_drawn"], 5)
        self.assertEqual(pages["like_for_like_both_blank"], 1)
        self.assertEqual(pages["newly_drawn"], 1)
        self.assertEqual(pages["newly_blank"], 1)
        self.assertEqual(pages["unclassified_ink"], 1)
        self.assertEqual(pages["unpaired_failed"], 1)
        self.assertEqual(pages["both_failed"], 1)
        self.assertEqual(pages["only_baseline"], 1)
        self.assertEqual(pages["only_candidate"], 2)
        self.assertEqual(pages["paired"], 11)
        # paired and scored ok on both sides: 5 like-for-like (db p3 is metrics_error in candidate),
        # 1 newly drawn, 1 newly blank, 1 unclassified_ink
        self.assertEqual(pages["scored_both"], 8)
        self.assertEqual(pages["union"], 14)
        classes = sum(pages[b] for b in attribution.BUCKETS)
        self.assertEqual(classes, pages["union"])
        with_both_sides = sum(pages[b] for b in attribution.PAIRED_BUCKETS) + pages["unpaired_failed"] + pages["both_failed"]
        self.assertEqual(with_both_sides, pages["paired"])
        self.assertEqual(sum(pages[b] for b in attribution.PAIRED_BUCKETS), 9)
        counts = self.report["counts"]["docs"]
        self.assertEqual(counts["planned"], {"baseline": 5, "candidate": 5})
        self.assertEqual(counts["paired"], 4)
        self.assertEqual(counts["only_baseline"], 1)
        self.assertEqual(counts["only_candidate"], 1)

    def test_specific_page_classes(self):
        expected = {
            ("da", 1): ("like_for_like", "both_drawn"),
            ("da", 2): ("newly_drawn", None),
            ("da", 3): ("like_for_like", "both_blank"),
            ("db", 1): ("like_for_like", "both_drawn"),
            ("db", 2): ("newly_blank", None),
            ("db", 3): ("like_for_like", "both_drawn"),
            ("dc", 1): ("unclassified_ink", None),
            ("dc", 2): ("unpaired_failed", None),
            ("dc", 3): ("both_failed", None),
            ("dc", 4): ("only_candidate", None),
            ("dd", 1): ("like_for_like", "both_drawn"),
            ("dd", 2): ("like_for_like", "both_drawn"),
            ("de", 1): ("only_baseline", None),
            ("df", 1): ("only_candidate", None),
        }
        self.assertEqual(set(self.pages), set(expected))
        for key, (bucket, subtype) in expected.items():
            page = self.pages[key]
            self.assertEqual((page["bucket"], page["subtype"]), (bucket, subtype), key)

    def test_ink_evidence_is_distinguished_from_missing_data(self):
        self.assertEqual((self.pages[("da", 2)]["baseline"]["ink"], self.pages[("da", 2)]["candidate"]["ink"]), ("blank", "ink"))
        self.assertEqual((self.pages[("db", 2)]["baseline"]["ink"], self.pages[("db", 2)]["candidate"]["ink"]), ("ink", "blank"))
        self.assertEqual((self.pages[("da", 3)]["baseline"]["ink"], self.pages[("da", 3)]["candidate"]["ink"]), ("blank", "blank"))
        missing = self.pages[("dc", 1)]
        self.assertEqual(missing["bucket"], "unclassified_ink")
        self.assertEqual(missing["baseline"]["ink"], "missing")
        self.assertEqual(missing["baseline"]["ink_error"], "file not found")
        self.assertEqual(missing["candidate"]["ink"], "ink")
        self.assertEqual(missing["baseline"]["status"], "ok")
        # failed or unpaired pages never pretend to have an ink reading
        self.assertEqual(self.pages[("dc", 2)]["candidate"]["ink"], "not_checked")
        self.assertEqual(self.pages[("dc", 2)]["baseline"]["ink"], "not_checked")
        self.assertEqual(self.pages[("dc", 2)]["baseline"]["status"], "worker_error")
        self.assertIsNone(self.pages[("dc", 4)]["baseline"])
        self.assertIsNone(self.pages[("de", 1)]["candidate"])
        self.assertEqual(self.pages[("de", 1)]["baseline"]["status"], "ok")
        ink = self.report["missing_data"]["ink"]
        self.assertEqual(ink["paired_measured_pages_inspected"], 9)  # pages measured in both runs (incl. unclassified_ink)
        self.assertEqual(ink["png_missing"], {"baseline": 1, "candidate": 0})
        self.assertEqual(ink["png_unreadable"], {"baseline": 0, "candidate": 0})
        self.assertEqual(ink["unclassified_pages"], 1)

    def test_unreadable_png_is_unclassified_not_blank_or_failing(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            docs_b, docs_c, pngs_b, pngs_c = [], [], {}, {}
            pages_b = [record_page(1, render=10.0, png=png_rel("doc", 1))]
            pages_c = [record_page(1, render=11.0, png=png_rel("doc", 1))]
            docs_b.append(make_doc("doc", "cat/doc.pdf", "9" * 64, pages_b, peak_mib=10.0))
            docs_c.append(make_doc("doc", "cat/doc.pdf", "9" * 64, pages_c, peak_mib=11.0))
            base = write_run(root / "base", docs_b, pngs_b, lib_sha="b", plan_sha="p")
            cand = write_run(root / "cand", docs_c, pngs_c, lib_sha="c", plan_sha="p")
            # baseline PNG exists but is garbage, candidate PNG has ink
            base_png = base / png_rel("doc", 1)
            base_png.parent.mkdir(parents=True, exist_ok=True)
            base_png.write_bytes(b"\x89PNG\r\n\x1a\nthis is not a png")
            cand_png = cand / png_rel("doc", 1)
            cand_png.parent.mkdir(parents=True, exist_ok=True)
            cand_png.write_bytes(PNG_INK)
            report = attribution.build_report(base, cand)
            page = report["pages"][0]
            self.assertEqual(page["bucket"], "unclassified_ink")
            self.assertEqual(page["baseline"]["ink"], "unreadable")
            self.assertIn("PNG", page["baseline"]["ink_error"])
            self.assertEqual(report["counts"]["pages"]["newly_drawn"], 0)
            self.assertEqual(report["missing_data"]["ink"]["png_unreadable"], {"baseline": 1, "candidate": 0})
            self.assertFalse(report["complete"])

    # -- attribution deltas -------------------------------------------------

    def test_render_deltas_and_contributions_by_class(self):
        buckets = self.report["attribution"]["buckets"]
        render = {name: buckets[name]["timing"]["render"]["paired"] for name in attribution.PAIRED_BUCKETS}
        lfl = render["like_for_like"]
        self.assertEqual(lfl["n"], 6)
        self.assertEqual(lfl["baseline_mean"], 22.0)
        self.assertEqual(lfl["candidate_mean"], round(126.5 / 6, 4))
        self.assertEqual(lfl["mean_delta"], -0.9167)
        self.assertEqual(lfl["sum_delta"], -5.5)
        self.assertEqual(lfl["contribution_to_paired_mean_delta"], -0.6111)
        self.assertEqual((render["newly_drawn"]["n"], render["newly_drawn"]["mean_delta"]), (1, 75.0))
        self.assertEqual(render["newly_drawn"]["contribution_to_paired_mean_delta"], 8.3333)
        self.assertEqual((render["newly_blank"]["n"], render["newly_blank"]["mean_delta"]), (1, -27.0))
        self.assertEqual(render["newly_blank"]["contribution_to_paired_mean_delta"], -3.0)
        self.assertEqual((render["unclassified_ink"]["n"], render["unclassified_ink"]["mean_delta"]), (1, 1.0))
        self.assertEqual(render["unclassified_ink"]["contribution_to_paired_mean_delta"], 0.1111)
        overall = self.report["attribution"]["paired"]["render"]
        self.assertEqual(overall["n"], 9)
        self.assertEqual(overall["mean_delta"], 4.8333)
        # per-page render deltas sorted: -27, -2, -1, -1, -1, -0.5, 0, 1, 75 -> median -1.0
        self.assertEqual(overall["median_delta"], -1.0)
        total = sum(render[name]["contribution_to_paired_mean_delta"] for name in attribution.PAIRED_BUCKETS)
        self.assertAlmostEqual(total, overall["mean_delta"], places=3)

    def test_extract_and_repeat_paired_blocks(self):
        buckets = self.report["attribution"]["buckets"]
        lfl_x = buckets["like_for_like"]["timing"]["extract"]["paired"]
        self.assertEqual(lfl_x["n"], 4)  # doc_d render-only pages and db p3 metrics? no: db p3 has extract; da p3 and db p1/db p3/da p1
        self.assertEqual(lfl_x["sum_delta"], 0.25)
        self.assertEqual(lfl_x["mean_delta"], 0.0625)
        self.assertEqual(lfl_x["contribution_to_paired_mean_delta"], 0.0357)
        overall_x = self.report["attribution"]["paired"]["extract"]
        self.assertEqual(overall_x["n"], 7)
        self.assertEqual(overall_x["mean_delta"], -0.0286)
        total = sum(buckets[name]["timing"]["extract"]["paired"]["contribution_to_paired_mean_delta"]
                    for name in attribution.PAIRED_BUCKETS)
        self.assertAlmostEqual(total, overall_x["mean_delta"], places=3)
        # Render-only pages still pair on render and repeat; only extract is absent.
        self.assertEqual(buckets["like_for_like"]["timing"]["render"]["paired"]["n"], 6)
        self.assertEqual(buckets["like_for_like"]["timing"]["repeat"]["paired"]["n"], 6)
        overall_r = self.report["attribution"]["paired"]["repeat"]
        self.assertEqual(overall_r["n"], 9)
        self.assertEqual(overall_r["sum_delta"], -168.15)
        self.assertEqual(overall_r["mean_delta"], -18.6833)
        self.assertEqual(buckets["like_for_like"]["timing"]["repeat"]["paired"]["mean_delta"], -20.4167)

    def test_buckets_without_pairs_have_no_timing(self):
        buckets = self.report["attribution"]["buckets"]
        for name in ("unpaired_failed", "both_failed", "only_baseline", "only_candidate"):
            self.assertEqual(buckets[name]["pages"], 1 if name != "only_candidate" else 2)
            self.assertIsNone(buckets[name]["timing"])
            self.assertIsNone(buckets[name]["quality"])

    def test_quality_blocks_use_pages_scored_ok_on_both_sides(self):
        buckets = self.report["attribution"]["buckets"]
        mae = buckets["like_for_like"]["quality"]["mae"]
        self.assertEqual(mae["n"], 3)  # da p1, da p3, db p1; db p3 candidate is metrics_error, doc_d has no MAE
        self.assertEqual(mae["baseline_mean"], 4.3333)
        self.assertEqual(mae["candidate_mean"], 3.6667)
        self.assertEqual(mae["mean_delta"], -0.6667)
        self.assertEqual(buckets["newly_drawn"]["quality"]["mae"]["n"], 1)
        self.assertEqual(buckets["newly_drawn"]["quality"]["mae"]["baseline_mean"], 60.0)
        self.assertEqual(buckets["newly_drawn"]["quality"]["mae"]["candidate_mean"], 6.0)
        self.assertEqual(buckets["newly_drawn"]["quality"]["cer"]["mean_delta"], -0.7)
        self.assertEqual(buckets["newly_blank"]["quality"]["mae"]["mean_delta"], 49.0)
        self.assertEqual(buckets["unclassified_ink"]["quality"]["mae"]["mean_delta"], -1.0)
        # db p3 is excluded from the quality pairs (candidate metrics_error) but still pairs on render/extract
        self.assertEqual(buckets["like_for_like"]["timing"]["render"]["paired"]["n"], 6)
        self.assertEqual(buckets["like_for_like"]["timing"]["extract"]["paired"]["n"], 4)
        db3 = self.pages[("db", 3)]
        self.assertEqual(db3["bucket"], "like_for_like")
        self.assertEqual(db3["candidate"]["status"], "metrics_error")
        self.assertIsNone(db3["candidate"]["mae"])
        self.assertEqual(db3["candidate"]["render_ms"], 39.0)

    def test_primary_delta_matches_compact_gate_key_names(self):
        delta = self.report["primary"]["delta_candidate_minus_baseline"]
        for key in ("render_mean_ms", "extract_mean_ms", "rerender_ratio_mean", "rss_p95_mib", "mae_mean", "mae_p95",
                    "cer_mean", "cer_p95", "missing_glyphs_sum", "search_hit_rate"):
            # rerender_ratio_mean is named repeat_over_render_mean in this report
            lookup = "repeat_over_render_mean" if key == "rerender_ratio_mean" else key
            self.assertIn(lookup, delta)
        self.assertEqual(delta["render_mean_ms"], round(315.5 / 12 - 18.9, 4))
        self.assertEqual(delta["extract_mean_ms"], round(
            self.report["primary"]["candidate"]["latency_ms"]["extract"]["mean"]
            - self.report["primary"]["baseline"]["latency_ms"]["extract"]["mean"], 4))
        self.assertEqual(delta["missing_glyphs_sum"], 0)
        self.assertEqual(delta["search_hit_rate"], round(9 / 9 - 6 / 7, 4))

    # -- RSS ----------------------------------------------------------------

    def test_rss_attribution(self):
        rss = self.report["rss"]
        self.assertEqual(rss["baseline"]["n"], 5)
        self.assertEqual(rss["baseline"]["mean"], 26.0)
        self.assertEqual(rss["candidate"]["n"], 5)
        self.assertEqual(rss["candidate"]["mean"], round((90 + 60 + 25 + 26 + 100) / 5, 4))
        paired = rss["paired_docs"]
        self.assertEqual(paired["n"], 4)
        self.assertEqual(paired["sum_delta"], 86.0)
        self.assertEqual(paired["mean_delta"], 21.5)
        self.assertEqual(paired["median_delta"], 12.5)
        with_new = rss["doc_groups"]["has_newly_drawn"]
        self.assertEqual(with_new["docs"], 1)
        self.assertEqual(with_new["newly_drawn_pages"], 1)
        self.assertEqual(with_new["baseline"]["mean"], 30.0)
        self.assertEqual(with_new["candidate"]["mean"], 90.0)
        self.assertEqual(with_new["paired"]["mean_delta"], 60.0)
        without_new = rss["doc_groups"]["no_newly_drawn"]
        self.assertEqual(without_new["docs"], 3)
        self.assertEqual(without_new["newly_drawn_pages"], 0)
        self.assertEqual(without_new["baseline"]["mean"], 28.3333)
        self.assertEqual(without_new["candidate"]["mean"], 37.0)
        self.assertEqual(without_new["paired"]["mean_delta"], 8.6667)
        self.assertEqual([d["doc"] for d in rss["docs"]], ["da", "db", "dc", "dd"])
        self.assertEqual([d["delta_mib"] for d in rss["docs"]], [60.0, 20.0, 5.0, 1.0])
        self.assertEqual(rss["docs"][0]["newly_drawn_pages"], 1)
        self.assertEqual(rss["docs"][1]["newly_drawn_pages"], 0)
        self.assertEqual(rss["docs"][1]["like_for_like_pages"], 2)

    # -- failures, missing data, completeness --------------------------------

    def test_failures_and_missing_data(self):
        failures = self.report["failures"]
        self.assertEqual(failures["baseline"]["pages_failed"], 2)
        self.assertEqual(failures["baseline"]["pages_metrics_failed"], 0)
        self.assertEqual(failures["baseline"]["failures_total"], 2)
        self.assertEqual(failures["candidate"]["pages_failed"], 1)
        self.assertEqual(failures["candidate"]["pages_metrics_failed"], 1)
        self.assertEqual(failures["candidate"]["failures_total"], 2)
        self.assertEqual(failures["candidate"]["by_stage"], {"doc": 0, "worker": 1, "metrics": 1})
        self.assertEqual(failures["candidate"]["by_reason"], {"mae_failed": 1, "worker_crash": 1})
        self.assertEqual(failures["unpaired_failed"], 1)
        self.assertEqual(failures["both_failed"], 1)
        md = self.report["missing_data"]
        self.assertEqual(md["measured_pages_without_render_ms"], {"baseline": 0, "candidate": 0})
        self.assertEqual(md["measured_docs_without_rss"], {"baseline": 0, "candidate": 0})
        self.assertEqual(md["docs_only_baseline"], 1)
        self.assertEqual(md["docs_only_candidate"], 1)
        self.assertEqual(md["codec"], {"pages_unknown": None, "docs_unavailable": None})
        self.assertFalse(self.report["codecs"]["enabled"])
        self.assertFalse(self.report["complete"])
        self.assertTrue(self.report["inputs"]["plan"]["identical"] is False)
        joined = " ".join(self.report["warnings"])
        self.assertIn("plans differ", joined)
        self.assertIn("measured on one side only", joined)
        self.assertIn("PNG ink evidence", joined)
        self.assertIn("metrics_error", joined)
        for page in self.report["pages"]:
            self.assertIsNone(page["codecs"])

    def test_page_records_carry_both_sides(self):
        page = self.pages[("da", 2)]
        self.assertEqual(page["relpath"], "cat/doc_a.pdf")
        self.assertEqual(page["sha256"], SHAS["da"])
        self.assertEqual(page["baseline"]["render_ms"], 5.0)
        self.assertEqual(page["candidate"]["render_ms"], 80.0)
        self.assertEqual(page["baseline"]["mae"], 60.0)
        self.assertEqual(page["candidate"]["cer"], 0.2)
        err = self.pages[("db", 3)]["candidate"]
        self.assertEqual(err["status"], "metrics_error")
        self.assertTrue(err["measured"])
        self.assertFalse(err["scored"])
        self.assertEqual(err["render_ms"], 39.0)
        self.assertIsNone(err["mae"])
        self.assertEqual(err["stage"], "metrics")
        self.assertEqual(err["reason"], "mae_failed")
        self.assertTrue(self.pages[("dd", 1)]["baseline"]["text_skipped"])
        self.assertIsNone(self.pages[("dd", 1)]["baseline"]["extract_ms"])

    def test_build_report_accepts_report_json_paths(self):
        report = attribution.build_report(self.base_dir / "report.json", self.cand_dir / "report.json")
        self.assertEqual(json.dumps(report, sort_keys=True), json.dumps(self.report, sort_keys=True))

    def test_json_output_is_repeatable(self):
        first = json.dumps(attribution.build_report(self.base_dir, self.cand_dir), indent=2, ensure_ascii=False, allow_nan=False)
        second = json.dumps(attribution.build_report(self.base_dir, self.cand_dir), indent=2, ensure_ascii=False, allow_nan=False)
        self.assertEqual(first, second)
        self.assertNotIn("generated_at", first)
        parsed = json.loads(first)
        self.assertEqual(parsed["schema"], "bestpdf-attribution/v1")
        self.assertEqual(len(parsed["pages"]), 14)

    # -- text and CLI --------------------------------------------------------

    def test_text_report_sections(self):
        text = attribution.render_text(self.report)
        for needle in (
            "Manuals page-level attribution",
            "Primary metrics: ALL measured pages of each run",
            "Page classes",
            "newly drawn",
            "like-for-like",
            "Paired timing by page class",
            "contribution",
            "RSS peak per document",
            "with newly drawn pages",
            "Codec attribution: disabled",
            "Failures",
            "Missing data",
            "Warnings",
            "Result: INCOMPLETE",
            "cat/doc_a.pdf",
        ):
            self.assertIn(needle, text)
        self.assertNotIn("None", text)
        self.assertNotIn("nan", text)

    def test_cli_text_and_json(self):
        out_json = self.tmp / "main-attribution.json"
        proc = subprocess.run(
            [sys.executable, str(HERE / "attribution.py"), "--baseline", str(self.base_dir),
             "--candidate", str(self.cand_dir), "--json", str(out_json)],
            capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 1, proc.stderr)  # report produced, fixture is incomplete
        self.assertEqual(proc.stderr, "")
        self.assertIn("Result: INCOMPLETE", proc.stdout)
        data = json.loads(out_json.read_text(encoding="utf-8"))
        self.assertEqual(data["counts"]["pages"]["newly_drawn"], 1)
        self.assertEqual(data["counts"]["pages"]["measured"], {"baseline": 10, "candidate": 12})
        proc2 = subprocess.run(
            [sys.executable, str(HERE / "attribution.py"), "--baseline", str(self.base_dir),
             "--candidate", str(self.cand_dir), "--json", "-"],
            capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc2.returncode, 1, proc2.stderr)
        self.assertEqual(json.loads(proc2.stdout), data)


# ---------------------------------------------------------------------------
# Clean fixture, exit status 0, rejected inputs
# ---------------------------------------------------------------------------

class CleanFixtureAndErrorsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="attribution-clean-")
        cls.tmp = Path(cls._tmp.name)
        cls.base_dir, cls.cand_dir = build_clean_fixture(cls.tmp / "clean")

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_clean_run_is_complete(self):
        report = attribution.build_report(self.base_dir, self.cand_dir)
        self.assertTrue(report["complete"])
        self.assertEqual(report["warnings"], [])
        pages = report["counts"]["pages"]
        self.assertEqual((pages["like_for_like"], pages["like_for_like_both_drawn"], pages["like_for_like_both_blank"]), (2, 1, 1))
        self.assertEqual((pages["newly_drawn"], pages["newly_blank"], pages["union"]), (0, 0, 2))
        # page 1: 10 -> 9 ms, page 2: 2 -> 2 ms, so the paired mean delta and the primary delta are both -0.5 ms
        self.assertEqual(report["attribution"]["buckets"]["like_for_like"]["timing"]["render"]["paired"]["mean_delta"], -0.5)
        self.assertEqual(report["attribution"]["buckets"]["like_for_like"]["timing"]["render"]["paired"]["sum_delta"], -1.0)
        self.assertEqual(report["primary"]["delta_candidate_minus_baseline"]["render_mean_ms"], -0.5)
        self.assertIn("Result: COMPLETE", attribution.render_text(report))

    def test_cli_exit_zero_on_complete_run(self):
        proc = subprocess.run(
            [sys.executable, str(HERE / "attribution.py"), "--baseline", str(self.base_dir),
             "--candidate", str(self.cand_dir)],
            capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("Result: COMPLETE", proc.stdout)
        self.assertIn("scored ok in both runs", proc.stdout)
        self.assertIn("2 of 2 paired pages", proc.stdout)

    def test_compact_gate_report_is_rejected_with_explanation(self):
        compact_dir = self.tmp / "compact"
        compact_dir.mkdir(exist_ok=True)
        compact = {
            "schema": "bestpdf-manuals-gate/v1",
            "baseline": {"run_label": "base", "counts": {"pages_ok": 10}},
            "candidate": {"run_label": "cand", "counts": {"pages_ok": 10}},
            "delta_candidate_minus_baseline": {"render_mean_ms": 1.0},
        }
        (compact_dir / "results-test.json").write_text(json.dumps(compact), encoding="utf-8")
        proc = subprocess.run(
            [sys.executable, str(HERE / "attribution.py"), "--baseline", str(compact_dir / "results-test.json"),
             "--candidate", str(self.cand_dir)],
            capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 2)
        self.assertEqual(proc.stdout, "")
        self.assertIn("compact gate summary", proc.stderr)
        self.assertIn("raw run output directory", proc.stderr)
        self.assertIn("bestpdf-manuals-gate/v1", proc.stderr)

    def test_usage_and_setup_errors_exit_two(self):
        # missing report
        with tempfile.TemporaryDirectory() as tmp:
            proc = subprocess.run(
                [sys.executable, str(HERE / "attribution.py"), "--baseline", str(Path(tmp) / "nope"),
                 "--candidate", str(self.cand_dir)],
                capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(proc.returncode, 2)
            self.assertIn("report not found", proc.stderr)
            # invalid JSON
            bad = Path(tmp) / "bad"
            bad.mkdir()
            (bad / "report.json").write_text("{not json", encoding="utf-8")
            with self.assertRaises(attribution.AttributionError) as ctx:
                attribution.load_run("baseline", bad)
            self.assertIn("not valid JSON", str(ctx.exception))
            # raw schema but no per-page records
            nopages = Path(tmp) / "nopages"
            nopages.mkdir()
            (nopages / "report.json").write_text(json.dumps({
                "schema": "bestpdf-manuals-bench/v1",
                "docs": [{"id": "da", "sha256": "a" * 64, "pages": 3}],
            }), encoding="utf-8")
            with self.assertRaises(attribution.AttributionError) as ctx:
                attribution.load_run("baseline", nopages)
            self.assertIn("no per-page records", str(ctx.exception))
            # duplicate page inside a document
            dup = Path(tmp) / "dup"
            dup.mkdir()
            (dup / "report.json").write_text(json.dumps({
                "schema": "bestpdf-manuals-bench/v1",
                "docs": [{"id": "da", "sha256": "a" * 64, "pages": [{"page": 1, "status": "ok"}, {"page": 1, "status": "ok"}]}],
            }), encoding="utf-8")
            with self.assertRaises(attribution.AttributionError) as ctx:
                attribution.load_run("baseline", dup)
            self.assertIn("duplicate page 1", str(ctx.exception))
        # bad timeout value exits 2 through argparse
        proc = subprocess.run(
            [sys.executable, str(HERE / "attribution.py"), "--baseline", str(self.base_dir),
             "--candidate", str(self.cand_dir), "--pdfimages-timeout", "0"],
            capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 2)
        self.assertIn("--pdfimages-timeout", proc.stderr)
        # cache option is meaningless without --codecs and is refused, not silently ignored
        proc = subprocess.run(
            [sys.executable, str(HERE / "attribution.py"), "--baseline", str(self.base_dir),
             "--candidate", str(self.cand_dir), "--codec-cache", str(Path(tmp) / "cache.json")],
            capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 2)
        self.assertIn("--codec-cache requires --codecs", proc.stderr)

    def test_unwritable_json_target_exits_two(self):
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / "missing-dir" / "out.json"
            proc = subprocess.run(
                [sys.executable, str(HERE / "attribution.py"), "--baseline", str(self.base_dir),
                 "--candidate", str(self.cand_dir), "--json", str(target)],
                capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(proc.returncode, 2)
            self.assertIn("cannot write JSON report", proc.stderr)


# ---------------------------------------------------------------------------
# Codec attribution
# ---------------------------------------------------------------------------

class CodecTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="attribution-codec-")
        cls.tmp = Path(cls._tmp.name)
        cls.base_dir, cls.cand_dir = build_main_fixture(cls.tmp / "main")
        cls.corpus = make_corpus(cls.tmp / "corpus", ["doc_a.pdf", "doc_b.pdf", "doc_c.pdf", "doc_d.pdf", "doc_e.pdf", "doc_f.pdf"])
        cls.tool_dir = cls.tmp / "fake-tool"
        cls.fake = make_fake_pdfimages(cls.tool_dir, MAIN_PDFS)
        cls.codec_report = attribution.build_report(
            cls.base_dir, cls.cand_dir, codecs=True, corpus_roots=[cls.corpus], pdfimages=str(cls.fake),
        )
        cls.clean_dir = cls.tmp / "clean"
        cls.clean_pdf = cls.clean_dir / "corpus" / "cat" / "clean.pdf"
        cls.clean_pdf.parent.mkdir(parents=True, exist_ok=True)
        cls.clean_pdf.write_bytes(b"%PDF-1.4\n% fixture\n")
        cls.clean_base, cls.clean_cand = build_clean_fixture(cls.clean_dir, pdf_path=str(cls.clean_pdf))
        cls.clean_tool_dir = cls.tmp / "clean-tool"
        cls.clean_fake = make_fake_pdfimages(cls.clean_tool_dir, {"clean.pdf": {"stdout": pdfimages_table([(1, "jbig2")])}})

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    # -- parser --------------------------------------------------------------

    def test_parse_pdfimages_rows(self):
        text = pdfimages_table([(1, "jbig2"), (2, "jbig2"), (2, "jpeg"), (10, "JPX")])
        parsed = attribution.parse_pdfimages(text)
        self.assertEqual(parsed, {1: ["jbig2"], 2: ["jbig2", "jpeg"], 10: ["jpx"]})
        # a table with only the header (document without images) is valid
        self.assertEqual(attribution.parse_pdfimages(PDFIMAGES_HEADER), {})
        # real Poppler adds smask rows and can print non-image types; all count by page and enc
        extra = (
            PDFIMAGES_HEADER
            + "   3     0 image    800   1000  gray    1   8  jpeg   no        21 0   150   150  50K 0.5%\n"
            + "   3     1 smask    800   1000  gray    1   8  image  no        22 0   150   150   2K 0.0%\n"
        )
        self.assertEqual(attribution.parse_pdfimages(extra), {3: ["image", "jpeg"]})

    def test_parse_pdfimages_rejects_missing_header_and_bad_rows(self):
        with self.assertRaises(ValueError) as ctx:
            attribution.parse_pdfimages("")
        self.assertIn("no table header", str(ctx.exception))
        with self.assertRaises(ValueError) as ctx:
            attribution.parse_pdfimages(PDFIMAGES_HEADER + "garbage here\n")
        self.assertIn("could not parse 1", str(ctx.exception))

    # -- attribution ---------------------------------------------------------

    def test_codec_section_counts(self):
        codecs = self.codec_report["codecs"]
        self.assertTrue(codecs["enabled"])
        self.assertEqual(codecs["docs_total"], 6)
        self.assertEqual(codecs["docs_ok"], 5)
        self.assertEqual(codecs["docs_unavailable"], 1)
        self.assertEqual(codecs["pages_planned"], 14)
        self.assertEqual(codecs["pages_with_codec_data"], 10)
        self.assertEqual(codecs["pages_unknown_codec"], 4)
        self.assertEqual(codecs["pages_multi_codec"], 1)
        self.assertEqual(list(codecs["codecs"]), ["jpeg", "jpx", "jbig2", "ccitt", "image", "no_images"])
        self.assertEqual(len(codecs["doc_failures"]), 1)
        failure = codecs["doc_failures"][0]
        self.assertEqual((failure["doc"], failure["status"]), ("dc", "error"))
        self.assertIn("exited 1", failure["error"])
        self.assertIn("boom", failure["error"])
        calls = fake_calls(self.tool_dir)
        self.assertEqual(len(calls), 6)  # one pdfimages -list call per document (tolerates reruns by other tests)
        self.assertEqual(set(calls), {"doc_a.pdf", "doc_b.pdf", "doc_c.pdf", "doc_d.pdf", "doc_e.pdf", "doc_f.pdf"})

    def test_codec_table_values(self):
        table = self.codec_report["codecs"]["codecs"]
        jbig2 = table["jbig2"]
        self.assertEqual((jbig2["pages_planned"], jbig2["pages_paired_measured"], jbig2["newly_drawn"], jbig2["like_for_like"]), (2, 2, 1, 1))
        self.assertEqual(jbig2["render"], {"n": 2, "baseline_mean": 7.5, "candidate_mean": 44.75, "mean_delta": 37.25})
        self.assertEqual(jbig2["extract"], {"n": 2, "baseline_mean": 0.75, "candidate_mean": 0.9, "mean_delta": 0.15})
        self.assertEqual((jbig2["docs"], jbig2["docs_with_newly_drawn"]), (1, 1))
        self.assertEqual(jbig2["rss"]["baseline"]["mean"], 30.0)
        self.assertEqual(jbig2["rss"]["candidate"]["mean"], 90.0)
        self.assertEqual(jbig2["rss"]["paired"]["mean_delta"], 60.0)

        jpeg = table["jpeg"]
        self.assertEqual((jpeg["pages_planned"], jpeg["pages_paired_measured"], jpeg["newly_drawn"], jpeg["like_for_like"], jpeg["newly_blank"]), (4, 4, 1, 2, 1))
        self.assertEqual(jpeg["render"], {"n": 4, "baseline_mean": 23.75, "candidate_mean": 35.25, "mean_delta": 11.5})
        self.assertEqual(jpeg["extract"], {"n": 4, "baseline_mean": 0.775, "candidate_mean": 0.65, "mean_delta": -0.125})
        self.assertEqual((jpeg["docs"], jpeg["docs_with_newly_drawn"]), (2, 1))
        self.assertEqual(jpeg["rss"]["baseline"]["mean"], 35.0)
        self.assertEqual(jpeg["rss"]["candidate"]["mean"], 75.0)
        self.assertEqual(jpeg["rss"]["paired"]["mean_delta"], 40.0)

        ccitt = table["ccitt"]
        self.assertEqual((ccitt["pages_planned"], ccitt["pages_paired_measured"], ccitt["like_for_like"]), (2, 2, 2))
        self.assertEqual(ccitt["render"]["mean_delta"], -1.5)
        self.assertIsNone(ccitt["extract"])  # render-only pages have no extract_ms
        self.assertEqual(ccitt["rss"]["paired"]["mean_delta"], 1.0)

        image = table["image"]
        self.assertEqual((image["pages_planned"], image["pages_paired_measured"]), (1, 0))
        self.assertIsNone(image["render"])
        self.assertEqual(image["rss"]["baseline"]["n"], 1)
        self.assertIsNone(image["rss"]["candidate"])
        self.assertIsNone(image["rss"]["paired"])
        self.assertEqual((image["docs"], image["docs_with_newly_drawn"]), (1, 0))

        jpx = table["jpx"]
        self.assertEqual((jpx["pages_planned"], jpx["pages_paired_measured"]), (1, 0))
        self.assertEqual(jpx["rss"]["candidate"]["n"], 1)
        self.assertEqual(jpx["rss"]["candidate"]["mean"], 100.0)
        self.assertIsNone(jpx["rss"]["baseline"])

        none = table["no_images"]
        self.assertEqual((none["pages_planned"], none["pages_paired_measured"], none["like_for_like"], none["newly_drawn"]), (1, 1, 1, 0))
        self.assertEqual(none["render"], {"n": 1, "baseline_mean": 2.0, "candidate_mean": 2.0, "mean_delta": 0.0})
        self.assertEqual((none["docs"], none["docs_with_newly_drawn"]), (1, 1))
        self.assertEqual(none["rss"]["paired"]["mean_delta"], 60.0)

    def test_page_records_codecs_and_missing_counters(self):
        pages = {(p["doc"], p["page"]): p for p in self.codec_report["pages"]}
        self.assertEqual(pages[("da", 2)]["codecs"], ["jbig2", "jpeg"])
        self.assertEqual(pages[("da", 3)]["codecs"], [])  # pdfimages succeeded, page has no images
        self.assertIsNone(pages[("dc", 1)]["codecs"])     # document probe failed: unknown, not "no images"
        self.assertEqual(pages[("dd", 1)]["codecs"], ["ccitt"])
        self.assertEqual(pages[("df", 1)]["codecs"], ["jpx"])
        md = self.codec_report["missing_data"]["codec"]
        self.assertEqual(md, {"pages_unknown": 4, "docs_unavailable": 1})
        self.assertFalse(self.codec_report["complete"])
        self.assertTrue(any("codec data unavailable for 1 of 6" in w for w in self.codec_report["warnings"]))
        text = attribution.render_text(self.codec_report)
        self.assertIn("Codec attribution by page", text)
        self.assertIn("jbig2", text)
        self.assertIn("no_images", text)
        self.assertIn("codec data unavailable for 1 document(s)", text)
        # JSON stays serialisable and deterministic with codecs on
        again = attribution.build_report(self.base_dir, self.cand_dir, codecs=True, corpus_roots=[self.corpus], pdfimages=str(self.fake))
        self.assertEqual(json.dumps(again, ensure_ascii=False), json.dumps(self.codec_report, ensure_ascii=False))

    def test_clean_run_with_codecs_exits_zero(self):
        report = attribution.build_report(self.clean_base, self.clean_cand, codecs=True, pdfimages=str(self.clean_fake))
        self.assertTrue(report["complete"])
        codecs = report["codecs"]
        self.assertEqual((codecs["docs_ok"], codecs["docs_total"], codecs["pages_with_codec_data"], codecs["pages_unknown_codec"]), (1, 1, 2, 0))
        self.assertEqual(codecs["codecs"]["jbig2"]["pages_planned"], 1)
        self.assertEqual(codecs["codecs"]["no_images"]["pages_planned"], 1)
        proc = subprocess.run(
            [sys.executable, str(HERE / "attribution.py"), "--baseline", str(self.clean_base),
             "--candidate", str(self.clean_cand), "--codecs", "--pdfimages", str(self.clean_fake)],
            capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("Codec attribution by page", proc.stdout)
        self.assertIn("Result: COMPLETE", proc.stdout)

    def test_pdf_paths_resolved_from_document_path_or_corpus(self):
        # the main fixture docs carry stale /old/machine paths; --corpus found them.
        # Without --corpus every document must be reported as pdf_missing, not silently skipped.
        report = attribution.build_report(self.base_dir, self.cand_dir, codecs=True,
                                          corpus_roots=[self.tmp / "empty-corpus"], pdfimages=str(self.fake))
        codecs = report["codecs"]
        self.assertEqual((codecs["docs_ok"], codecs["docs_unavailable"], codecs["pages_unknown_codec"]), (0, 6, 14))
        self.assertEqual({item["status"] for item in codecs["doc_failures"]}, {"pdf_missing"})
        self.assertEqual(codecs["codecs"], {})
        self.assertFalse(report["complete"])
        self.assertTrue(any("codec data unavailable for 6 of 6" in w for w in report["warnings"]))
        self.assertIn("codec data unavailable for 6 document(s)", attribution.render_text(report))

    # -- cache ---------------------------------------------------------------

    def test_codec_cache_is_reused_written_and_corruption_is_an_error(self):
        tool_dir = self.tmp / "cache-tool"
        fake = make_fake_pdfimages(tool_dir, MAIN_PDFS)
        cache = self.tmp / "cache" / "codecs.json"
        first = attribution.build_report(self.base_dir, self.cand_dir, codecs=True, corpus_roots=[self.corpus],
                                         pdfimages=str(fake), codec_cache=str(cache))
        calls_after_first = fake_calls(tool_dir)
        self.assertEqual(len(calls_after_first), 6)
        self.assertTrue(cache.exists())
        cached = json.loads(cache.read_text(encoding="utf-8"))
        self.assertEqual(cached["schema"], "bestpdf-attribution-codecs/v1")
        self.assertEqual(set(cached["docs"]), {SHAS["da"], SHAS["db"], SHAS["dd"], SHAS["de"], SHAS["df"]})  # dc failed, not cached
        self.assertEqual(cached["docs"][SHAS["da"]]["pages"], {"1": ["jbig2"], "2": ["jbig2", "jpeg"]})
        # Second run reuses the five cached successes: none of them calls pdfimages again, even though the
        # tool would now fail for them. The one failed document (doc_c) was not cached and is retried, with
        # the same failure as before, so the report is still identical.
        second_config = {name: {"exit_code": 9, "stderr": "tool should not be called"} for name in MAIN_PDFS}
        second_config["doc_c.pdf"] = MAIN_PDFS["doc_c.pdf"]
        set_fake_pdfimages_config(tool_dir, second_config)
        second = attribution.build_report(self.base_dir, self.cand_dir, codecs=True, corpus_roots=[self.corpus],
                                          pdfimages=str(fake), codec_cache=str(cache))
        self.assertEqual(fake_calls(tool_dir), calls_after_first + ["doc_c.pdf"])
        self.assertEqual(json.dumps(second, ensure_ascii=False), json.dumps(first, ensure_ascii=False))
        self.assertEqual(second["codecs"]["codecs"]["jbig2"]["render"]["mean_delta"], 37.25)
        # A corrupt cache file is a setup error, not silently ignored.
        bad_cache = self.tmp / "cache" / "bad.json"
        bad_cache.write_text("{oops", encoding="utf-8")
        with self.assertRaises(attribution.AttributionError) as ctx:
            attribution.build_report(self.clean_base, self.clean_cand, codecs=True, pdfimages=str(self.clean_fake),
                                     codec_cache=str(bad_cache))
        self.assertIn("cannot read --codec-cache", str(ctx.exception))
        wrong_schema = self.tmp / "cache" / "wrong.json"
        wrong_schema.write_text(json.dumps({"schema": "something-else", "docs": {}}), encoding="utf-8")
        with self.assertRaises(attribution.AttributionError) as ctx:
            attribution.build_report(self.clean_base, self.clean_cand, codecs=True, pdfimages=str(self.clean_fake),
                                     codec_cache=str(wrong_schema))
        self.assertIn("is not a bestpdf-attribution-codecs/v1 file", str(ctx.exception))

    def test_malformed_cache_entry_is_reprobed(self):
        tool_dir = self.tmp / "probe-tool"
        fake = make_fake_pdfimages(tool_dir, {"clean.pdf": {"stdout": pdfimages_table([(1, "jpeg")])}})
        cache = self.tmp / "probe-cache.json"
        cache.write_text(json.dumps({
            "schema": "bestpdf-attribution-codecs/v1",
            "docs": {SHAS["clean"]: {"status": "ok", "pages": {"1": "not-a-list"}}},
        }), encoding="utf-8")
        report = attribution.build_report(self.clean_base, self.clean_cand, codecs=True, pdfimages=str(fake),
                                          codec_cache=str(cache))
        self.assertEqual(fake_calls(tool_dir), ["clean.pdf"])
        self.assertEqual(report["codecs"]["codecs"]["jpeg"]["pages_planned"], 1)
        self.assertEqual(json.loads(cache.read_text(encoding="utf-8"))["docs"][SHAS["clean"]]["pages"], {"1": ["jpeg"]})

    # -- failure modes of the tool ------------------------------------------

    def test_pdfimages_timeout_is_reported(self):
        tool_dir = self.tmp / "timeout-tool"
        fake = make_fake_pdfimages(tool_dir, {"clean.pdf": {"sleep": 30, "stdout": pdfimages_table([(1, "jpeg")])}})
        started = time.monotonic()
        report = attribution.build_report(self.clean_base, self.clean_cand, codecs=True, pdfimages=str(fake),
                                          pdfimages_timeout=0.3)
        elapsed = time.monotonic() - started
        self.assertLess(elapsed, 10.0)
        codecs = report["codecs"]
        self.assertEqual((codecs["docs_ok"], codecs["docs_unavailable"], codecs["pages_unknown_codec"]), (0, 1, 2))
        self.assertEqual(codecs["doc_failures"][0]["status"], "timeout")
        self.assertIn("exceeded", codecs["doc_failures"][0]["error"])
        self.assertFalse(report["complete"])
        self.assertTrue(any("codec data unavailable" in w for w in report["warnings"]))

    def test_missing_pdfimages_executable_is_a_setup_error(self):
        with self.assertRaises(attribution.AttributionError) as ctx:
            attribution.build_report(self.clean_base, self.clean_cand, codecs=True,
                                     pdfimages=str(self.tmp / "no-such-dir" / "pdfimages"))
        self.assertIn("pdfimages executable not found", str(ctx.exception))
        # via the CLI this is exit status 2 with a clear stderr line
        proc = subprocess.run(
            [sys.executable, str(HERE / "attribution.py"), "--baseline", str(self.clean_base),
             "--candidate", str(self.clean_cand), "--codecs", "--pdfimages", str(self.tmp / "no-such-dir" / "pdfimages")],
            capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 2)
        self.assertIn("pdfimages executable not found", proc.stderr)

    def test_codec_tool_errors_distinguish_parse_and_exit_failures(self):
        tool_dir = self.tmp / "badout-tool"
        fake = make_fake_pdfimages(tool_dir, {
            "clean.pdf": {"stdout": "no header at all\n"},
        })
        report = attribution.build_report(self.clean_base, self.clean_cand, codecs=True, pdfimages=str(fake))
        failure = report["codecs"]["doc_failures"][0]
        self.assertEqual(failure["status"], "parse_error")
        self.assertIn("no table header", failure["error"])
        self.assertEqual(report["codecs"]["pages_unknown_codec"], 2)
        set_fake_pdfimages_config(tool_dir, {"clean.pdf": {"exit_code": 2, "stderr": "Syntax Error: broken xref"}})
        report = attribution.build_report(self.clean_base, self.clean_cand, codecs=True, pdfimages=str(fake))
        failure = report["codecs"]["doc_failures"][0]
        self.assertEqual(failure["status"], "error")
        self.assertIn("exited 2", failure["error"])
        self.assertIn("broken xref", failure["error"])

    @unittest.skipUnless(REAL_PDFIMAGES and Image is not None, "needs Pillow and the real pdfimages")
    def test_real_pdfimages_on_generated_pdf(self):
        work = self.tmp / "real-pdf"
        work.mkdir(parents=True, exist_ok=True)
        pdf_path = work / "picture.pdf"
        image = Image.new("RGB", (80, 60), (255, 255, 255))
        for x in range(10, 70):
            for y in range(10, 50):
                image.putpixel((x, y), (20, 40, 200))
        image.save(pdf_path, "PDF")
        self.assertTrue(pdf_path.is_file())

        result = attribution.probe_codecs(REAL_PDFIMAGES, pdf_path, 30.0)
        self.assertEqual(result["status"], "ok", result["error"])
        self.assertIn(1, result["pages"])
        self.assertTrue(result["pages"][1])
        self.assertTrue(all(isinstance(codec, str) and codec for codec in result["pages"][1]))

        pages_b = [record_page(1, render=9.0, png=png_rel("real", 1))]
        pages_c = [record_page(1, render=8.0, png=png_rel("real", 1))]
        docs_b = [make_doc("real", "cat/picture.pdf", "7" * 64, pages_b, peak_mib=12.0, path=str(pdf_path))]
        docs_c = [make_doc("real", "cat/picture.pdf", "7" * 64, pages_c, peak_mib=11.0, path=str(pdf_path))]
        base = write_run(work / "base", docs_b, {("real", 1): PNG_INK}, lib_sha="b", plan_sha="p")
        cand = write_run(work / "cand", docs_c, {("real", 1): PNG_INK}, lib_sha="c", plan_sha="p")
        report = attribution.build_report(base, cand, codecs=True)
        self.assertTrue(report["complete"])
        codecs = report["codecs"]
        self.assertEqual((codecs["docs_ok"], codecs["pages_with_codec_data"], codecs["pages_unknown_codec"]), (1, 1, 0))
        total_pages = sum(row["pages_planned"] for row in codecs["codecs"].values())
        self.assertEqual(total_pages, 1)  # a page with several codecs is counted under each; here the image is one codec
        for row in codecs["codecs"].values():
            self.assertEqual(row["like_for_like"], 1)
            self.assertEqual(row["render"]["mean_delta"], -1.0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
