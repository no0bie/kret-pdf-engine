#!/usr/bin/env python3
"""RP2040 datasheet p523 render regression (embedded subset fonts, >128 font dicts).

Usage:
    python3 tests/rp2040.py [LIB] [--corpus DIR] [--work-dir DIR] [--json REPORT]

LIB is the kret-pdf-engine shared library.  When omitted, KRET_PDF_LIB is used.
The corpus defaults to KRET_PDF_CORPUS, then to DEFAULT_CORPUS.

What is checked:

  * source: corpus/electronics/raspberry-pi_rp2040_datasheet.pdf matches the
    manifest SHA-256; pdffonts on page 523 lists the embedded subset fonts the
    page needs (RobotoMono-Regular and Roboto Regular/Bold/Italic/SemiBold, all
    CID TrueType, embedded and subset); pdftotext on page 523 yields the
    expected page text ("0x40058000", "WATCHDOG_BASE").
  * pixels: the page is rendered through the public C API (bp_open_file,
    bp_page_info, bp_render_page) at a 1200 px long edge in several fresh
    interpreter processes.  Each process heap-grooms with a fixed seed before
    the first engine call, reproducing the heap layouts under which the font
    lookup bug surfaced: the page has 133 font objects, more than the 128-entry
    walk limit in bp_pdf_font_get(), so later font dicts fell through to the
    generic text path and painted tofu boxes and wrong glyphs.
  * pass criteria: every seeded layout renders, every candidate agrees with
    every other candidate pixel for pixel (rendering must not depend on heap
    layout), whole-page MAE against pdftoppm -cropbox <= 12.0, and MAE in the
    register-listing band (the region that broke) <= 7.0.  A broken layout
    differs from the clean image by 7090 pixels in that band and raises the
    band MAE from about 4.2 to 9.3.

Exit codes: 0 pass, 1 regression, 2 incomplete preflight (missing library,
corpus, manifest hash mismatch, Poppler, Pillow, or failed API call).
No files in the project tree are modified; --work-dir keeps the reference and
candidate raw frames for inspection, otherwise a temporary directory is used.
"""

from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import math
import os
import random
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

try:
    from PIL import Image
except Exception as exc:  # pragma: no cover - only without Pillow
    Image = None
    _PIL_ERROR = exc

DEFAULT_CORPUS = (
    "/tmp/kret-no0bie/-home-no0bie-.kret-projects-bestpdf/"
    "e70fea9b-71ae-40d8-b0d5-a6090342252a/corpus"
)
PDF_REL = Path("electronics/raspberry-pi_rp2040_datasheet.pdf")
PDF_SHA256 = "a4c31537d6052d2b83a12c0d550b1e0a172ca12a342d3dee40d8d03416028b4d"
PAGE = 523                    # 1-based
PAGE_IDX = PAGE - 1
LONG_EDGE = 1200
MAE_LIMIT = 12.0
BAND_MAE_LIMIT = 7.0
# Text band in rotated top-down normalized page coordinates (left, top, right,
# bottom).  On the 848x1200 render this is x 86..800, y 379..588, the register
# listing and code listing that showed the missing glyphs.
BAND = (86.0 / 848.0, 379.0 / 1200.0, 800.0 / 848.0, 588.0 / 1200.0)
SEEDS = (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12)
CHILD_TIMEOUT = 120
OPEN_ERR_CAP = 1024
REQUIRED_FONTS = (
    "Roboto-Regular",
    "RobotoMono-Regular",
    "Roboto-Bold",
    "Roboto-Italic",
    "Roboto-SemiBold",
)
REQUIRED_TEXT = ("0x40058000", "WATCHDOG_BASE")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def mae(cand: "Image.Image", ref: "Image.Image") -> float:
    if cand.size != ref.size:
        ref = ref.resize(cand.size, Image.BICUBIC)
    a = cand.convert("L").tobytes()
    b = ref.convert("L").tobytes()
    return sum(abs(x - y) for x, y in zip(a, b)) / float(len(a))


def band_mae(cand: "Image.Image", ref: "Image.Image") -> float:
    if cand.size != ref.size:
        ref = ref.resize(cand.size, Image.BICUBIC)
    w, h = cand.size
    box = (
        max(0, int(round(BAND[0] * w))),
        max(0, int(round(BAND[1] * h))),
        min(w, int(round(BAND[2] * w))),
        min(h, int(round(BAND[3] * h))),
    )
    a = cand.convert("L").crop(box).tobytes()
    b = ref.convert("L").crop(box).tobytes()
    return sum(abs(x - y) for x, y in zip(a, b)) / float(len(a))


def reference_render(pdf: Path, out_png: Path, work: Path, long_edge: int) -> str | None:
    prefix = work / "ref"
    cmd = [
        "pdftoppm", "-f", str(PAGE), "-l", str(PAGE), "-singlefile",
        "-cropbox", "-scale-to", str(long_edge), "-png", str(pdf), str(prefix),
    ]
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=CHILD_TIMEOUT)
    except Exception as exc:
        return f"pdftoppm could not run: {type(exc).__name__}: {exc}"
    if res.returncode != 0:
        return f"pdftoppm rc={res.returncode}: {res.stderr.strip()[:300]}"
    produced = prefix.with_suffix(".png")
    if not produced.is_file():
        return "pdftoppm produced no PNG"
    shutil.move(str(produced), str(out_png))
    return None


def check_fonts_and_text(pdf: Path) -> tuple[str | None, list[str], list[str]]:
    errors: list[str] = []
    notes: list[str] = []
    fonts: list[str] = []
    try:
        res = subprocess.run(
            ["pdffonts", "-f", str(PAGE), "-l", str(PAGE), str(pdf)],
            capture_output=True, text=True, timeout=CHILD_TIMEOUT,
        )
    except Exception as exc:
        return f"pdffonts could not run: {type(exc).__name__}: {exc}", fonts, notes
    if res.returncode != 0:
        return f"pdffonts rc={res.returncode}: {res.stderr.strip()[:300]}", fonts, notes
    for line in res.stdout.splitlines()[2:]:
        if not line.strip():
            continue
        cols = line.split()
        name = cols[0]
        fonts.append(name)
        # name type... encoding emb sub uni object ID
        if "Identity-H" not in line or "CID TrueType" not in line:
            errors.append(f"pdffonts: {name} is not a CID TrueType Identity-H font: {line.strip()}")
        if line.split()[-5:-2] != ["yes", "yes", "yes"]:
            errors.append(f"pdffonts: {name} is not embedded/subset/with ToUnicode: {line.strip()}")
    names = " ".join(fonts)
    for want in REQUIRED_FONTS:
        if want not in names:
            errors.append(f"pdffonts page {PAGE}: expected embedded subset font {want!r}, got {names!r}")
    try:
        res = subprocess.run(
            ["pdftotext", "-f", str(PAGE), "-l", str(PAGE), "-layout", str(pdf), "-"],
            capture_output=True, text=True, timeout=CHILD_TIMEOUT,
        )
    except Exception as exc:
        errors.append(f"pdftotext could not run: {type(exc).__name__}: {exc}")
        return ("; ".join(errors) if errors else None), fonts, notes
    if res.returncode != 0:
        errors.append(f"pdftotext rc={res.returncode}: {res.stderr.strip()[:300]}")
        return "; ".join(errors), fonts, notes
    text = res.stdout
    for want in REQUIRED_TEXT:
        if want not in text:
            errors.append(f"pdftotext page {PAGE}: expected text {want!r} not found")
    if "The watchdog registers start at a base address" not in text:
        errors.append("pdftotext page 523: expected watchdog register sentence not found")
    if len(fonts) < len(REQUIRED_FONTS):
        errors.append(f"pdffonts page {PAGE}: only {len(fonts)} fonts listed, expected >= {len(REQUIRED_FONTS)}")
    notes.append(f"pdffonts: {len(fonts)} embedded subset CID TrueType fonts: {names}")
    notes.append(f"pdftotext: {len(text)} chars, contains {', '.join(REQUIRED_TEXT)}")
    return ("; ".join(errors) if errors else None), fonts, notes


# ---------------------------------------------------------------------------
# Child: one seeded heap-groomed layout rendered through the public C API.
# Kept free of Pillow so the grooming happens in a predictable interpreter.
# ---------------------------------------------------------------------------

class _BpPageBox(ctypes.Structure):
    _fields_ = [
        ("x0", ctypes.c_double), ("y0", ctypes.c_double),
        ("x1", ctypes.c_double), ("y1", ctypes.c_double),
        ("user_unit", ctypes.c_double),
        ("rotate", ctypes.c_int),
    ]


class _BpRenderOpts(ctypes.Structure):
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


def _fit_size(box: _BpPageBox, long_edge: int) -> tuple[int, int]:
    raw_w = abs(float(box.x1) - float(box.x0))
    raw_h = abs(float(box.y1) - float(box.y0))
    if not (math.isfinite(raw_w) and math.isfinite(raw_h)):
        raise RuntimeError(f"non-finite page box {raw_w}x{raw_h}")
    if raw_w <= 1e-9:
        raw_w = 612.0
    if raw_h <= 1e-9:
        raw_h = 792.0
    if int(box.rotate) % 360 in (90, 270):
        display_w, display_h = raw_h, raw_w
    else:
        display_w, display_h = raw_w, raw_h
    if display_w >= display_h:
        width = long_edge
        height = int(round(long_edge * display_h / display_w))
    else:
        height = long_edge
        width = int(round(long_edge * display_w / display_h))
    return max(1, min(long_edge, width)), max(1, min(long_edge, height))


def child_render(seed: int, lib_path: str, pdf_path: str, out_raw: str, long_edge: int) -> int:
    lib = ctypes.CDLL(lib_path)
    lib.bp_open_file.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_open_file.restype = ctypes.c_void_p
    lib.bp_close.argtypes = [ctypes.c_void_p]
    lib.bp_close.restype = None
    lib.bp_page_info.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(_BpPageBox)]
    lib.bp_page_info.restype = ctypes.c_int
    lib.bp_render_page.argtypes = [
        ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
        ctypes.POINTER(_BpRenderOpts), ctypes.POINTER(ctypes.c_uint8),
    ]
    lib.bp_render_page.restype = ctypes.c_int

    # Deterministic heap grooming before the first engine call.  The seed picks
    # how many differently sized buffers are held live, shifting the allocator
    # state the engine starts from without changing the document or options.
    rng = random.Random(seed)
    keep: list[bytearray] = []
    for _ in range(rng.randrange(5, 400)):
        n = rng.randrange(1, 5000)
        keep.append(bytearray(bytes([rng.randrange(256)]) * n))

    err = ctypes.create_string_buffer(OPEN_ERR_CAP)
    doc = lib.bp_open_file(os.fsencode(pdf_path), err, OPEN_ERR_CAP)
    if not doc:
        print(json.dumps({"error": f"bp_open_file failed: {err.value.decode('utf-8', 'replace')}"}))
        return 3
    try:
        box = _BpPageBox()
        rc = int(lib.bp_page_info(doc, PAGE_IDX, ctypes.byref(box)))
        if rc != 0:
            print(json.dumps({"error": f"bp_page_info rc={rc}"}))
            return 3
        width, height = _fit_size(box, long_edge)
        opts = _BpRenderOpts(0, 0, 0.0, 0.0, 1.0, 1.0, 0xFFFFFFFF, None)
        rgba = (ctypes.c_uint8 * (width * height * 4))()
        rc = int(lib.bp_render_page(doc, PAGE_IDX, width, height, ctypes.byref(opts), rgba))
        if rc != 0:
            print(json.dumps({"error": f"bp_render_page rc={rc}"}))
            return 3
        blob = bytes(rgba)
        if len(blob) != width * height * 4:
            print(json.dumps({"error": f"short framebuffer {len(blob)} != {width * height * 4}"}))
            return 3
        with open(out_raw, "wb") as fh:
            fh.write(blob)
        print(json.dumps({"width": width, "height": height, "raw": out_raw,
                          "sha256": hashlib.sha256(blob).hexdigest(),
                          "groom_buffers": len(keep)}))
        return 0
    finally:
        lib.bp_close(doc)


def run_child(seed: int, lib_path: Path, pdf: Path, out_raw: Path,
              long_edge: int) -> tuple[dict | None, str | None]:
    env = dict(os.environ)
    env["PYTHONHASHSEED"] = "0"
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    cmd = [
        sys.executable, str(Path(__file__).resolve()), "--child", str(seed),
        str(lib_path), str(pdf), str(out_raw), str(long_edge),
    ]
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=CHILD_TIMEOUT, env=env)
    except Exception as exc:
        return None, f"seed {seed}: child could not run: {type(exc).__name__}: {exc}"
    if res.returncode not in (0, 2):
        return None, (f"seed {seed}: child exited {res.returncode}: "
                      f"stderr={res.stderr.strip()[:400]}")
    line = ""
    for candidate in reversed(res.stdout.splitlines()):
        if candidate.strip().startswith("{"):
            line = candidate.strip()
            break
    if not line:
        return None, (f"seed {seed}: child produced no result: "
                      f"stdout={res.stdout.strip()[:200]} stderr={res.stderr.strip()[:400]}")
    try:
        info = json.loads(line)
    except Exception as exc:
        return None, f"seed {seed}: bad child JSON: {exc}: {line[:200]}"
    if "error" in info:
        return None, f"seed {seed}: {info['error']}"
    if not out_raw.is_file():
        return None, f"seed {seed}: child reported success but wrote no framebuffer"
    return info, None


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="RP2040 p523 embedded-font render regression")
    parser.add_argument("lib", nargs="?", help="shared library (default: KRET_PDF_LIB)")
    parser.add_argument("--corpus", default=os.environ.get("KRET_PDF_CORPUS", DEFAULT_CORPUS))
    parser.add_argument("--json", dest="json_path", default=os.environ.get("KRET_RP2040_JSON"))
    parser.add_argument("--work-dir", help="keep reference and candidate frames in this directory")
    parser.add_argument("--long-edge", type=int, default=LONG_EDGE)
    parser.add_argument("--seeds", default=",".join(str(s) for s in SEEDS),
                        help="comma separated heap-groom seeds (default: 1..12)")
    parser.add_argument("--child", nargs=5, metavar=("SEED", "LIB", "PDF", "OUTRAW", "LONG_EDGE"))
    args = parser.parse_args(argv)

    if args.child:
        seed_s, lib_s, pdf_s, out_s, edge_s = args.child
        return child_render(int(seed_s), lib_s, pdf_s, out_s, int(edge_s))

    lib_path = args.lib or os.environ.get("KRET_PDF_LIB")
    if not lib_path:
        print("rp2040: no shared library given (positional LIB or KRET_PDF_LIB)", file=sys.stderr)
        return 2
    if Image is None:
        print(f"rp2040: Pillow is required: {_PIL_ERROR}", file=sys.stderr)
        return 2
    for tool in ("pdftoppm", "pdffonts", "pdftotext"):
        if shutil.which(tool) is None:
            print(f"rp2040: required Poppler tool not on PATH: {tool}", file=sys.stderr)
            return 2
    corpus = Path(args.corpus)
    if not corpus.is_dir():
        print(f"rp2040: corpus directory does not exist: {corpus}", file=sys.stderr)
        return 2
    pdf = corpus / PDF_REL
    if not pdf.is_file():
        print(f"rp2040: missing corpus PDF: {pdf}", file=sys.stderr)
        return 2
    actual_sha = sha256_file(pdf)
    if actual_sha != PDF_SHA256:
        print(f"rp2040: corpus PDF sha256 mismatch: {actual_sha} != {PDF_SHA256}", file=sys.stderr)
        return 2
    if not Path(lib_path).is_file():
        print(f"rp2040: shared library does not exist: {lib_path}", file=sys.stderr)
        return 2
    if args.long_edge < 16:
        print("rp2040: --long-edge must be at least 16", file=sys.stderr)
        return 2
    try:
        seeds = [int(s) for s in args.seeds.split(",") if s.strip() != ""]
    except ValueError:
        print(f"rp2040: bad --seeds: {args.seeds!r}", file=sys.stderr)
        return 2
    if not seeds:
        print("rp2040: --seeds is empty", file=sys.stderr)
        return 2

    work = Path(args.work_dir) if args.work_dir else Path(tempfile.mkdtemp(prefix="rp2040-"))
    work.mkdir(parents=True, exist_ok=True)
    lines: list[str] = []

    # 1. Actual font and text checks on the real manual page.
    preflight_err, fonts, notes = check_fonts_and_text(pdf)
    if preflight_err:
        print(f"INCOMPLETE: {preflight_err}", file=sys.stderr)
        return 2
    lines.extend(notes)

    # 2. Reference render and seeded candidate renders.
    ref_png = work / "ref523.png"
    errors: list[str] = []
    err = reference_render(pdf, ref_png, work, args.long_edge)
    if err:
        print(f"rp2040: {err}", file=sys.stderr)
        return 2
    ref = Image.open(ref_png)
    ref.load()
    if ref.size[0] * ref.size[1] < 16:
        print("rp2040: reference render is degenerate", file=sys.stderr)
        return 2
    ink = sum(1 for v in ref.convert("L").tobytes() if v < 200) / float(ref.size[0] * ref.size[1])
    if ink < 0.005:
        print(f"rp2040: reference render is nearly blank (ink={ink:.4f})", file=sys.stderr)
        return 2

    first_rgb: tuple[bytes, tuple[int, int]] | None = None
    first_seed: int | None = None
    rows: list[dict] = []
    for seed in seeds:
        raw_path = work / f"seed{seed}.rgba"
        info, err = run_child(seed, Path(lib_path), pdf, raw_path, args.long_edge)
        if err:
            errors.append(err)
            rows.append({"seed": seed, "ok": False, "error": err})
            continue
        width, height = int(info["width"]), int(info["height"])
        raw = raw_path.read_bytes()
        if len(raw) != width * height * 4:
            errors.append(f"seed {seed}: raw framebuffer is {len(raw)} bytes, expected {width * height * 4}")
            rows.append({"seed": seed, "ok": False, "error": "short framebuffer"})
            continue
        cand = Image.frombytes("RGBA", (width, height), raw)
        whole = mae(cand, ref)
        band = band_mae(cand, ref)
        rgb = cand.convert("RGB").tobytes()
        row = {
            "seed": seed, "ok": True, "width": width, "height": height,
            "rgba_sha256": info.get("sha256"), "mae": round(whole, 3),
            "band_mae": round(band, 3), "groom_buffers": info.get("groom_buffers"),
        }
        if first_rgb is None:
            first_rgb, first_seed = (rgb, (width, height)), seed
            row["same_as_first"] = True
            row["first_seed"] = seed
        elif rgb == first_rgb[0] and (width, height) == first_rgb[1]:
            row["same_as_first"] = True
            row["first_seed"] = first_seed
        else:
            row["same_as_first"] = False
            row["first_seed"] = first_seed
            # Count pixels that differ from the first seed's layout.
            a = Image.frombytes("RGB", (width, height), rgb)
            b = Image.frombytes("RGB", first_rgb[1], first_rgb[0])
            if a.size != b.size:
                errors.append(
                    f"seed {seed}: size {width}x{height} differs from seed {first_seed} "
                    f"size {first_rgb[1][0]}x{first_rgb[1][1]} (layout-dependent render)"
                )
            else:
                diff = sum(1 for p, q in zip(a.convert("L").tobytes(), b.convert("L").tobytes())
                           if abs(p - q) > 8)
                row["diff_pixels_vs_first"] = diff
                errors.append(
                    f"seed {seed}: output differs from seed {first_seed} in {diff} pixels "
                    f"(>8 gray levels); rendering depends on heap layout "
                    f"(band MAE vs reference {band:.2f})"
                )
        if whole > MAE_LIMIT:
            errors.append(f"seed {seed}: whole-page MAE {whole:.2f} > {MAE_LIMIT} against pdftoppm reference")
        if band > BAND_MAE_LIMIT:
            errors.append(
                f"seed {seed}: register-listing band MAE {band:.2f} > {BAND_MAE_LIMIT} "
                f"(missing/wrong embedded glyphs; clean layouts measure about 4.2)"
            )
        rows.append(row)
        lines.append(
            f"seed {seed:2d}: {width}x{height} whole_mae={whole:.2f} band_mae={band:.2f} "
            f"same_as_seed{first_seed}={row['same_as_first']} groom={info.get('groom_buffers')}"
        )

    ok = not errors and len(rows) == len(seeds) and all(r.get("ok") for r in rows)
    if ok:
        lines.append(
            f"PASS: {len(seeds)} heap-groomed layouts all identical to each other and within "
            f"MAE limits (whole <= {MAE_LIMIT}, band <= {BAND_MAE_LIMIT}) on RP2040 p{PAGE}; "
            f"{len(fonts)} embedded subset fonts, text checks ok"
        )
    else:
        lines.append(f"FAIL: RP2040 p{PAGE}: {len(errors)} error(s)")
        for e in errors[:40]:
            lines.append(f"  {e}")
        if len(errors) > 40:
            lines.append(f"  ... and {len(errors) - 40} more")
    if args.json_path:
        Path(args.json_path).write_text(json.dumps({
            "ok": ok, "page": PAGE, "lib": lib_path, "pdf": str(pdf),
            "fonts": fonts, "errors": errors, "seeds": rows,
        }, indent=2) + "\n")
    for line in lines:
        print(line, flush=True)
    if not args.work_dir:
        shutil.rmtree(work, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
