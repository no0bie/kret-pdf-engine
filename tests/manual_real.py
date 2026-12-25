#!/usr/bin/env python3
"""Focused real-manual render regression against Poppler.

Usage:
    python3 tests/manual_real.py [LIB] [--corpus DIR] [--corpus-version {v1,v2}]
                                 [--json REPORT]

LIB is the kret-pdf-engine shared library.  When omitted, KRET_PDF_LIB is used;
manual_matrix.py passes LIB on the command line.  The corpus defaults to
KRET_PDF_CORPUS, then to the local verified copy given in DEFAULT_CORPUS for
v1 or bench/manuals/corpus for v2.  --corpus-version defaults to v1.

  * v2 uses the explicit overlay bench/manuals/v2/overlay.json on top of the
    pinned v1 manifests.  The overlay schema, its pinned SHA-256 values for the
    v1 manifests, and every supersedes/entry pair are verified first; every
    effective v2 manifest entry is then checked against the local PDF exactly
    like v1 (existence and SHA-256).  Any inconsistency is an incomplete
    preflight and exits 2 before any MAE is reported.

What is checked:

  * manifests: bench/manuals/{electronics,equipment,technical}.json are loaded
    from this checkout (plus the v2 overlay when selected) and every listed
    local PDF is checked for existence and SHA-256.  A missing file or hash
    mismatch is an incomplete preflight and exits 2 before any MAE is reported.
  * cases: 13 deliberately small, real-manual cases:
      - 6 historical scans, one content page each (JBIG2 and JPX scans)
      - 2 CID Type 0C examples (ESP32-C3 datasheet, DYMO user guide)
      - 2 Type 3 examples (NE555 and ADS1115 datasheets)
      - 3 CropBox examples (Fluke 87V Ex, Panasonic DC-S5, Hioki RM3545)
    Each page was selected because it is an actual content page; the test also
    rejects a reference render that is nearly blank.  CID Type 0C, Type 3 and
    CropBox pages are checked with pdffonts/pdfinfo before rendering, so a case
    cannot silently stop exercising the feature named in its kind.
  * render: the candidate comes from the public C API of LIB (bp_open_file,
    bp_page_info, bp_render_page) at a 1200 px long edge.  The reference is
    pdftoppm -cropbox at the same long edge for the selected 1-based page.
    Every error names the case, page and tool/API result.  MAE is the mean
    absolute grayscale error over 0..255 (candidate resized to the reference
    frame only when the sizes differ by a pixel of rounding).
  * pass criteria: no tool/API/feature error, a non-blank reference, candidate
    not nearly blank and not nearly solid dark when the reference is not, and
    MAE <= 12.0 gray levels.

Exit codes: 0 all cases passed, 1 one or more cases failed, 2 incomplete
preflight (bad corpus/manifests, missing library or Poppler, missing Pillow).
No files in the project tree are modified; --work-dir keeps the reference and
candidate PNGs for inspection, otherwise a temporary directory is used.
"""

from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

try:
    from PIL import Image, ImageChops, ImageStat
except Exception as exc:  # pragma: no cover - only without Pillow
    Image = None
    _PIL_ERROR = exc
else:
    _PIL_ERROR = None


ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CORPUS = (
    "/tmp/kret-no0bie/-home-no0bie-.kret-projects-bestpdf/"
    "e70fea9b-71ae-40d8-b0d5-a6090342252a/corpus"
)
V2_DEFAULT_CORPUS = str(ROOT / "bench" / "manuals" / "corpus")
V2_OVERLAY = ROOT / "bench" / "manuals" / "v2" / "overlay.json"
V2_OVERLAY_SCHEMA = "bestpdf-manuals-manifest-overlay/v2"
V2_OVERLAY_VERSION = 2
CORPUS_VERSIONS = ("v1", "v2")
DEFAULT_CORPUS_VERSION = "v1"
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
MANIFESTS = ("electronics", "equipment", "technical")
MANIFEST_KEYS = ("filename", "url", "sha256", "pages", "title")
DEFAULT_LONG_EDGE = 1200
MAE_LIMIT = 12.0
MIN_REF_INK = 0.01          # content-page guard on the reference render
NEAR_BLANK_RATIO = 0.25     # candidate ink below this fraction of reference ink
NEAR_DARK_INK = 0.90        # candidate nearly solid dark ...
NEAR_DARK_REF_MAX = 0.80    # ... while the reference is not
INK_LEVEL = 200
TOOL_TIMEOUT = 120
OPEN_ERR_CAP = 1024

# Every case names its manifest (None for the historical scans, which sit next
# to the technical manifest files in the corpus but are not listed in it).
CASES = (
    {
        "name": "hist_1865_bourne_p15",
        "kind": "historical",
        "manifest": None,
        "filename": "historical_1865_bourne_handbook_of_the_steam_engine.pdf",
        "page": 15,
        "note": "JBIG2 scan, preface/content page",
    },
    {
        "name": "hist_1898_reid_p30",
        "kind": "historical",
        "manifest": None,
        "filename": "historical_1898_reid_course_in_mechanical_drawing.pdf",
        "page": 30,
        "note": "JPX scan, mechanical drawing instruction page",
    },
    {
        "name": "hist_1901_wiener_p80",
        "kind": "historical",
        "manifest": None,
        "filename": "historical_1901_wiener_practical_calculation_dynamo_electric_machines.pdf",
        "page": 80,
        "note": "JPX scan, series dynamo text page",
    },
    {
        "name": "hist_1905_railway_p30",
        "kind": "historical",
        "manifest": None,
        "filename": "historical_1905_railway_engineering_recommended_practice.pdf",
        "page": 30,
        "note": "JPX scan, roadway text page",
    },
    {
        "name": "hist_1907_military_p60",
        "kind": "historical",
        "manifest": None,
        "filename": "historical_1907_military_field_engineering.pdf",
        "page": 60,
        "note": "JPX scan, field works illustrated page",
    },
    {
        "name": "hist_1908_schon_p60",
        "kind": "historical",
        "manifest": None,
        "filename": "historical_1908_schon_hydro_electric_practice.pdf",
        "page": 60,
        "note": "JPX scan, evaporation table page",
    },
    {
        "name": "cid_esp32c3_overview_p2",
        "kind": "cid_type0c",
        "manifest": "electronics",
        "filename": "espressif_esp32-c3_series_datasheet.pdf",
        "page": 2,
        "expect_font": "CID Type 0C",
        "note": "CIDFontType0C MaisonNeue, product overview page",
    },
    {
        "name": "cid_dymo_labels_p10",
        "kind": "cid_type0c",
        "manifest": "equipment",
        "filename": "dymo-labelwriter-550-series-user-guide.pdf",
        "page": 10,
        "expect_font": "CID Type 0C",
        "note": "CIDFontType0C ProximaNova, label loading page",
    },
    {
        "name": "type3_ne555_timing_p10",
        "kind": "type3",
        "manifest": "electronics",
        "filename": "texas-instruments_ne555_datasheet.pdf",
        "page": 10,
        "expect_font": "Type 3",
        "note": "Type 3 glyphs, detailed description page",
    },
    {
        "name": "type3_ads1115_overview_p12",
        "kind": "type3",
        "manifest": "electronics",
        "filename": "texas-instruments_ads1115_datasheet.pdf",
        "page": 12,
        "expect_font": "Type 3",
        "note": "Type 3 glyphs, detailed description page",
    },
    {
        "name": "cropbox_fluke_safety_p10",
        "kind": "cropbox",
        "manifest": "equipment",
        "filename": "fluke-87v-ex-users-manual.pdf",
        "page": 10,
        "note": "CropBox inset from all four MediaBox sides, safety page",
    },
    {
        "name": "cropbox_lumix_cautions_p10",
        "kind": "cropbox",
        "manifest": "equipment",
        "filename": "panasonic-lumix-dc-s5-owners-manual-basic.pdf",
        "page": 10,
        "note": "CropBox much smaller than MediaBox, cautions page",
    },
    {
        "name": "cropbox_hioki_options_p10",
        "kind": "cropbox",
        "manifest": "equipment",
        "filename": "hioki-rm3545-instruction-manual.pdf",
        "page": 10,
        "note": "CropBox inset from MediaBox, options page",
    },
)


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


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def first_line(text: str, limit: int = 240) -> str:
    for line in (text or "").splitlines():
        line = line.strip()
        if line:
            return line[:limit]
    return ""


def run_tool(cmd: list[str], timeout: int = TOOL_TIMEOUT) -> subprocess.CompletedProcess:
    return subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        errors="replace",
        timeout=timeout,
    )


def parse_pdfinfo_encrypted(stdout: str) -> tuple[bool | None, str | None]:
    """Read pdfinfo's ``Encrypted:`` line: (True/False/None, raw value or None)."""
    for line in (stdout or "").splitlines():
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


def probe_pdf_encryption(pdf: Path) -> dict:
    """Poppler pdfinfo encryption metadata (reporting only, never a gate)."""
    info = {"encrypted": None, "encryption": None, "error": None}
    try:
        res = run_tool(["pdfinfo", str(pdf)])
    except Exception as exc:
        info["error"] = f"{type(exc).__name__}: {exc}"
        return info
    enc, raw = parse_pdfinfo_encrypted(res.stdout)
    info["encrypted"], info["encryption"] = enc, raw
    if res.returncode != 0:
        info["error"] = f"pdfinfo rc={res.returncode}: {first_line(res.stderr)}"
    return info


def resolve_corpus(corpus: str | os.PathLike | None = None,
                   corpus_version: str = DEFAULT_CORPUS_VERSION) -> Path:
    """Corpus root for a corpus version; explicit path and env win."""
    if corpus:
        return Path(corpus)
    env = os.environ.get("KRET_PDF_CORPUS")
    if env:
        return Path(env)
    if corpus_version == "v2":
        return Path(V2_DEFAULT_CORPUS)
    return Path(DEFAULT_CORPUS)


class OverlayError(Exception):
    """Invalid v2 overlay or inconsistent pinned v1 manifests."""


def _safe_basename(name: object) -> bool:
    if not isinstance(name, str) or not name or name != os.path.basename(name):
        return False
    if name in (".", "..") or any(ch in name for ch in ("/", "\\", "\x00")):
        return False
    return name.lower().endswith(".pdf")


def _validate_manifest_entry(where: str, item: object) -> None:
    if not isinstance(item, dict):
        raise OverlayError(f"{where}: not an object")
    missing = [k for k in MANIFEST_KEYS if k not in item]
    if missing:
        raise OverlayError(f"{where}: missing keys {', '.join(missing)}")
    if not _safe_basename(item["filename"]):
        raise OverlayError(f"{where}: filename must be a plain .pdf basename")
    if not isinstance(item["url"], str) or not item["url"].startswith(("https://", "http://")):
        raise OverlayError(f"{where}: url is not http(s)")
    if not isinstance(item["sha256"], str) or not SHA256_RE.match(item["sha256"]):
        raise OverlayError(f"{where}: sha256 is not 64 lowercase hex chars")
    pages = item["pages"]
    if isinstance(pages, bool) or not isinstance(pages, int) or pages < 1:
        raise OverlayError(f"{where}: pages must be a positive integer")
    if not isinstance(item["title"], str):
        raise OverlayError(f"{where}: title must be a string")


def _load_v2_effective_manifests() -> tuple[dict[str, dict[str, dict]], dict]:
    """Load the v2 overlay strictly and return effective tables + metadata."""
    path = V2_OVERLAY
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise OverlayError(f"{path}: cannot read overlay: {exc}") from exc
    if not isinstance(data, dict):
        raise OverlayError(f"{path}: overlay is not a JSON object")
    if data.get("schema") != V2_OVERLAY_SCHEMA:
        raise OverlayError(
            f"{path}: schema is {data.get('schema')!r}, expected {V2_OVERLAY_SCHEMA!r}"
        )
    if data.get("version") != V2_OVERLAY_VERSION or isinstance(data.get("version"), bool):
        raise OverlayError(
            f"{path}: version is {data.get('version')!r}, expected {V2_OVERLAY_VERSION}"
        )
    base = data.get("base")
    if not isinstance(base, dict) or base.get("version") != 1:
        raise OverlayError(f"{path}: base.version must be 1")
    pins = base.get("manifests")
    if not isinstance(pins, list) or not pins:
        raise OverlayError(f"{path}: base.manifests must be a non-empty list")
    pin_by_cat: dict[str, dict] = {}
    for i, pin in enumerate(pins):
        where = f"{path}: base.manifests[{i}]"
        if not isinstance(pin, dict) or not all(
            isinstance(pin.get(k), str) for k in ("category", "path", "sha256")
        ):
            raise OverlayError(f"{where}: needs string category, path and sha256")
        if not SHA256_RE.match(pin["sha256"]):
            raise OverlayError(f"{where}: sha256 is not 64 lowercase hex chars")
        if pin["category"] in pin_by_cat:
            raise OverlayError(f"{where}: duplicate category {pin['category']!r}")
        pin_by_cat[pin["category"]] = pin
    if set(pin_by_cat) != set(MANIFESTS):
        raise OverlayError(
            f"{path}: base.manifests categories {sorted(pin_by_cat)} do not match {list(MANIFESTS)}"
        )

    overrides = data.get("overrides")
    if not isinstance(overrides, list) or not overrides:
        raise OverlayError(f"{path}: overrides must be a non-empty list")
    seen_overrides: set[tuple[str, str]] = set()
    for i, ov in enumerate(overrides):
        where = f"{path}: overrides[{i}]"
        if not isinstance(ov, dict):
            raise OverlayError(f"{where}: not an object")
        category, filename = ov.get("category"), ov.get("filename")
        if not isinstance(category, str) or not isinstance(filename, str):
            raise OverlayError(f"{where}: category and filename must be strings")
        if (category, filename) in seen_overrides:
            raise OverlayError(f"{where}: duplicate override {category}/{filename}")
        seen_overrides.add((category, filename))
        sup = ov.get("supersedes")
        if not isinstance(sup, dict) or not all(k in sup for k in ("url", "sha256", "pages")):
            raise OverlayError(f"{where}: supersedes needs url, sha256 and pages")
        entry = ov.get("entry")
        if not isinstance(entry, dict):
            raise OverlayError(f"{where}: entry is not an object")
        missing = [k for k in MANIFEST_KEYS if k not in entry]
        if missing:
            raise OverlayError(f"{where}: entry missing keys {', '.join(missing)}")
        if entry["filename"] != filename:
            raise OverlayError(f"{where}: entry.filename does not match override filename")
        _validate_manifest_entry(f"{where}: entry", entry)
        if not isinstance(entry["url"], str) or not entry["url"].startswith(("https://", "http://")):
            raise OverlayError(f"{where}: entry.url is not http(s)")
        if entry["sha256"] == sup["sha256"]:
            raise OverlayError(f"{where}: entry.sha256 equals supersedes.sha256")

    effective: dict[str, dict[str, dict]] = {}
    base_info: list[dict] = []
    for category in MANIFESTS:
        pin = pin_by_cat[category]
        expected_rel = f"bench/manuals/{category}.json"
        manifest_path = ROOT / expected_rel
        if pin["path"] != expected_rel:
            raise OverlayError(
                f"{path}: base pin {pin['path']!r} is not {expected_rel!r}"
            )
        if not manifest_path.is_file():
            raise OverlayError(f"base manifest missing: {manifest_path}")
        actual = sha256_file(manifest_path)
        if actual != pin["sha256"]:
            raise OverlayError(
                f"base manifest {expected_rel} changed (sha256 {actual[:16]}..., pinned "
                f"{pin['sha256'][:16]}...); v1 manifests must not be edited"
            )
        try:
            raw_entries = json.loads(manifest_path.read_text(encoding="utf-8"))
        except Exception as exc:
            raise OverlayError(
                f"manifest {category}: cannot read {manifest_path}: {type(exc).__name__}: {exc}"
            ) from exc
        if not isinstance(raw_entries, list) or not raw_entries:
            raise OverlayError(f"manifest {category}: expected a non-empty JSON list")
        table: dict[str, dict] = {}
        for n, item in enumerate(raw_entries):
            _validate_manifest_entry(f"manifest {category}[{n}]", item)
            table[item["filename"]] = item
        effective[category] = table
        base_info.append({
            "category": category,
            "path": expected_rel,
            "sha256": pin["sha256"],
        })

    applied: list[dict] = []
    for i, ov in enumerate(overrides):
        where = f"{path}: overrides[{i}]"
        category, filename = ov["category"], ov["filename"]
        if category not in effective:
            raise OverlayError(f"{where}: category {category!r} is not in base.manifests")
        if filename not in effective[category]:
            raise OverlayError(f"{where}: {category}/{filename} is not in the v1 manifest")
        old = effective[category][filename]
        sup = ov["supersedes"]
        if old["sha256"] != sup["sha256"] or old["url"] != sup["url"] or old["pages"] != sup["pages"]:
            raise OverlayError(
                f"{where}: {category}/{filename} in the v1 manifest does not match "
                "the overlay's supersedes fields (url, sha256, pages)"
            )
        raw = ov["entry"]
        effective[category][filename] = dict(raw)
        applied.append({
            "category": category,
            "filename": filename,
            "v1_sha256": old["sha256"],
            "v2_sha256": raw["sha256"],
            "v1_pages": old["pages"],
            "v2_pages": raw["pages"],
        })

    total = sum(len(v) for v in effective.values())
    expected_documents = data.get("expected_documents")
    if isinstance(expected_documents, int) and total != expected_documents:
        raise OverlayError(
            f"{path}: effective v2 manifest has {total} documents, overlay expects {expected_documents}"
        )
    hashes = [e["sha256"] for v in effective.values() for e in v.values()]
    if len(set(hashes)) != len(hashes):
        raise OverlayError("effective v2 manifest declares duplicate sha256 values")
    meta = {
        "path": str(path),
        "sha256": sha256_file(path),
        "schema": data["schema"],
        "version": data["version"],
        "name": data.get("name"),
        "base_manifests": base_info,
        "overrides_applied": applied,
    }
    return effective, meta


def _verify_local_manifests(corpus: Path, manifests: dict[str, dict[str, dict]]):
    errors: list[str] = []
    total = 0
    verified = 0
    for name in MANIFESTS:
        table = manifests.get(name, {})
        for filename, item in table.items():
            total += 1
            want = str(item.get("sha256", "")).lower()
            local = corpus / name / filename
            if not local.is_file():
                errors.append(f"manifest {name}: missing local PDF {name}/{filename}")
                continue
            try:
                got = sha256_file(local)
            except OSError as exc:
                errors.append(f"manifest {name}: cannot hash {name}/{filename}: {exc}")
                continue
            if got != want:
                errors.append(
                    f"manifest {name}: sha256 mismatch for {filename} "
                    f"(got {got[:16]}..., want {want[:16]}...)"
                )
                continue
            verified += 1
    return total, verified, errors


def _load_v1_manifests(corpus: Path):
    """Verify every local file listed in the three bench/manuals manifests."""
    manifests: dict[str, dict[str, dict]] = {}
    errors: list[str] = []
    total = 0
    verified = 0
    for name in MANIFESTS:
        path = ROOT / "bench" / "manuals" / f"{name}.json"
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except Exception as exc:
            errors.append(f"manifest {name}: cannot read {path}: {type(exc).__name__}: {exc}")
            manifests[name] = {}
            continue
        if not isinstance(data, list) or not data:
            errors.append(f"manifest {name}: expected a non-empty JSON list")
            manifests[name] = {}
            continue
        table: dict[str, dict] = {}
        for item in data:
            if not isinstance(item, dict):
                errors.append(f"manifest {name}: entry is not an object")
                continue
            filename = item.get("filename")
            want = str(item.get("sha256", "")).lower()
            if not filename or not want:
                errors.append(f"manifest {name}: entry lacks filename or sha256")
                continue
            total += 1
            table[filename] = item
            local = corpus / name / filename
            if not local.is_file():
                errors.append(f"manifest {name}: missing local PDF {name}/{filename}")
                continue
            try:
                got = sha256_file(local)
            except OSError as exc:
                errors.append(f"manifest {name}: cannot hash {name}/{filename}: {exc}")
                continue
            if got != want:
                errors.append(
                    f"manifest {name}: sha256 mismatch for {filename} "
                    f"(got {got[:16]}..., want {want[:16]}...)"
                )
                continue
            verified += 1
        manifests[name] = table
    check = {
        "manifests": list(MANIFESTS),
        "entries": total,
        "verified": verified,
        "errors": errors,
    }
    return manifests, check


def load_manifests(corpus: Path, corpus_version: str = DEFAULT_CORPUS_VERSION):
    """Verify local PDFs against the v1 manifests or the strict v2 overlay."""
    if corpus_version == "v1":
        manifests, check = _load_v1_manifests(corpus)
        check["corpus_version"] = "v1"
        return manifests, check
    if corpus_version != "v2":
        raise ValueError(f"unknown corpus version: {corpus_version!r}")
    errors: list[str] = []
    overlay_meta: dict | None = None
    manifests: dict[str, dict[str, dict]] = {}
    try:
        manifests, overlay_meta = _load_v2_effective_manifests()
    except OverlayError as exc:
        errors.append(f"v2 overlay: {exc}")
    except OSError as exc:
        errors.append(f"v2 overlay: cannot verify: {exc}")
    if overlay_meta is not None:
        total, verified, local_errors = _verify_local_manifests(corpus, manifests)
        errors.extend(local_errors)
    else:
        total, verified = 0, 0
    check = {
        "corpus_version": "v2",
        "manifests": list(MANIFESTS),
        "entries": total,
        "verified": verified,
        "errors": errors,
    }
    if overlay_meta is not None:
        check["overlay"] = overlay_meta
    return manifests, check

def load_library(path: str) -> ctypes.CDLL:
    load_path = os.path.abspath(path) if os.path.exists(path) else path
    lib = ctypes.CDLL(load_path)
    lib.bp_open_file.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_open_file.restype = ctypes.c_void_p
    lib.bp_close.argtypes = [ctypes.c_void_p]
    lib.bp_close.restype = None
    lib.bp_page_count.argtypes = [ctypes.c_void_p]
    lib.bp_page_count.restype = ctypes.c_int
    lib.bp_page_info.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(BpPageBox)]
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
    return lib


def fit_render_size(box: BpPageBox, long_edge: int):
    """Fit the rotated page box to long_edge, mirroring bench/manuals/worker.py."""
    raw_w = abs(float(box.x1) - float(box.x0))
    raw_h = abs(float(box.y1) - float(box.y0))
    if raw_w <= 1e-9:
        raw_w = 612.0
    if raw_h <= 1e-9:
        raw_h = 792.0
    if int(box.rotate) % 360 in (90, 270):
        display_w, display_h = raw_h, raw_w
    else:
        display_w, display_h = raw_w, raw_h
    if display_w <= 0.0 or display_h <= 0.0:
        return None
    if display_w >= display_h:
        width = long_edge
        height = int(round(long_edge * display_h / display_w))
    else:
        height = long_edge
        width = int(round(long_edge * display_w / display_h))
    width = max(1, min(long_edge, width))
    height = max(1, min(long_edge, height))
    return width, height


def to_gray_on_white(image):
    if "A" in image.getbands() or (
        image.mode == "P" and "transparency" in image.info
    ):
        rgba = image.convert("RGBA")
        canvas = Image.new("RGB", rgba.size, (255, 255, 255))
        canvas.paste(rgba, mask=rgba.getchannel("A"))
        return canvas.convert("L")
    return image.convert("L")


def ink_fraction(gray) -> float:
    hist = gray.histogram()
    total = sum(hist)
    if total <= 0:
        return 0.0
    return sum(hist[: INK_LEVEL + 1]) / total


def check_feature(page_case: dict, pdf: Path, page: int, errors: list[str], extra: dict) -> None:
    """Prove the selected page still exercises the feature the case names."""
    kind = page_case["kind"]
    if kind == "cid_type0c":
        want = page_case["expect_font"]
        pattern = r"\s" + re.escape(want) + r"\s"
        try:
            res = run_tool(["pdffonts", "-f", str(page), "-l", str(page), str(pdf)])
        except Exception as exc:
            errors.append(f"pdffonts failed: {type(exc).__name__}: {exc}")
            return
        if res.returncode != 0:
            errors.append(f"pdffonts rc={res.returncode}: {first_line(res.stderr)}")
            return
        if not re.search(pattern, res.stdout):
            errors.append(f"page {page} does not list a {want} font in pdffonts output")
        else:
            extra["font_feature"] = want
    elif kind == "type3":
        want = page_case["expect_font"]
        pattern = r"\s" + re.escape(want) + r"\s"
        try:
            res = run_tool(["pdffonts", "-f", str(page), "-l", str(page), str(pdf)])
        except Exception as exc:
            errors.append(f"pdffonts failed: {type(exc).__name__}: {exc}")
            return
        if res.returncode != 0:
            errors.append(f"pdffonts rc={res.returncode}: {first_line(res.stderr)}")
            return
        if not re.search(pattern, res.stdout):
            errors.append(f"page {page} does not list a {want} font in pdffonts output")
        else:
            extra["font_feature"] = want
    elif kind == "cropbox":
        try:
            res = run_tool(["pdfinfo", "-box", "-f", str(page), "-l", str(page), str(pdf)])
        except Exception as exc:
            errors.append(f"pdfinfo failed: {type(exc).__name__}: {exc}")
            return
        if res.returncode != 0:
            errors.append(f"pdfinfo rc={res.returncode}: {first_line(res.stderr)}")
            return
        boxes: dict[str, list[float]] = {}
        for line in res.stdout.splitlines():
            m = re.match(r"Page\s+(\d+)\s+(MediaBox|CropBox):\s+(.*)$", line.strip())
            if not m or int(m.group(1)) != page:
                continue
            try:
                boxes[m.group(2)] = [float(x) for x in m.group(3).split()]
            except ValueError:
                pass
        if "MediaBox" not in boxes or "CropBox" not in boxes:
            errors.append(f"pdfinfo did not report both MediaBox and CropBox for page {page}")
            return
        extra["cropbox"] = boxes
        delta = max(abs(a - b) for a, b in zip(boxes["MediaBox"], boxes["CropBox"]))
        if delta <= 0.5:
            errors.append(
                f"page {page} CropBox matches MediaBox (delta {delta:.3f} pt); "
                "the case no longer exercises CropBox"
            )


def render_reference(pdf: Path, page: int, prefix: Path, long_edge: int,
                     errors: list[str]):
    ref_path = Path(str(prefix) + ".png")
    ref_path.unlink(missing_ok=True)
    cmd = [
        "pdftoppm",
        "-cropbox",
        "-f", str(page),
        "-l", str(page),
        "-singlefile",
        "-scale-to", str(long_edge),
        "-png",
        str(pdf),
        str(prefix),
    ]
    try:
        res = run_tool(cmd)
    except subprocess.TimeoutExpired:
        errors.append(f"pdftoppm -cropbox timed out after {TOOL_TIMEOUT}s for page {page}")
        return None
    except Exception as exc:
        errors.append(f"pdftoppm -cropbox could not run: {type(exc).__name__}: {exc}")
        return None
    if res.returncode != 0:
        errors.append(
            f"pdftoppm -cropbox rc={res.returncode} on page {page}: "
            f"{first_line(res.stderr)}"
        )
    if not ref_path.is_file():
        errors.append(f"pdftoppm -cropbox produced no PNG for page {page}")
        return None
    try:
        with Image.open(ref_path) as im:
            return to_gray_on_white(im).copy()
    except Exception as exc:
        errors.append(f"cannot decode pdftoppm -cropbox PNG for page {page}: {exc}")
        return None


def render_candidate(lib: ctypes.CDLL, pdf: Path, name: str, page: int, long_edge: int,
                     work_dir: Path | None, errors: list[str], info: dict):
    """Render one 1-based page through the public C API; return (gray, box)."""
    err_buf = ctypes.create_string_buffer(OPEN_ERR_CAP)
    doc = lib.bp_open_file(str(pdf).encode("utf-8"), err_buf, OPEN_ERR_CAP)
    if not doc:
        message = err_buf.value.decode("utf-8", errors="replace").strip()
        errors.append(f"bp_open_file failed: {message or 'no error message'}")
        return None
    try:
        count = int(lib.bp_page_count(doc))
        info["page_count"] = count
        if page < 1 or page > count:
            errors.append(f"page {page} is outside bp_page_count={count}")
            return None
        box = BpPageBox()
        rc = int(lib.bp_page_info(doc, page - 1, ctypes.byref(box)))
        info["box"] = {
            "x0": box.x0, "y0": box.y0, "x1": box.x1, "y1": box.y1,
            "user_unit": box.user_unit, "rotate": int(box.rotate),
        }
        if rc != 0:
            errors.append(f"bp_page_info(page_idx={page - 1}) returned rc={rc}")
            return None
        size = fit_render_size(box, long_edge)
        if size is None:
            errors.append(f"bp_page_info returned an invalid box for page {page}")
            return None
        width, height = size
        buf = (ctypes.c_uint8 * (width * height * 4))()
        opts = BpRenderOpts(0, 0, 0.0, 0.0, 0.0, 0.0, 0xFFFFFFFF, None)
        rc = int(lib.bp_render_page(doc, page - 1, width, height, ctypes.byref(opts), buf))
        if rc != 0:
            errors.append(
                f"bp_render_page(page_idx={page - 1}, {width}x{height}) returned rc={rc}"
            )
        rgba = Image.frombuffer("RGBA", (width, height), bytes(buf), "raw", "RGBA", 0, 1)
        gray = to_gray_on_white(rgba).copy()
        if work_dir is not None:
            gray.save(work_dir / f"{name}_cand.png")
        return gray
    finally:
        lib.bp_close(doc)


def evaluate_case(lib: ctypes.CDLL, corpus: Path, manifests: dict, case: dict,
                  long_edge: int, work_dir: Path | None) -> dict:
    t0 = time.monotonic()
    errors: list[str] = []
    info: dict = {
        "name": case["name"],
        "kind": case["kind"],
        "page": case["page"],
        "manifest": case["manifest"],
        "filename": case["filename"],
        "note": case["note"],
    }
    if case["manifest"] is None:
        rel = f"technical/{case['filename']}"
    else:
        rel = f"{case['manifest']}/{case['filename']}"
    info["pdf"] = rel
    pdf = corpus / rel
    info["encrypted"] = None
    info["encryption"] = None
    if not pdf.is_file():
        errors.append(f"local PDF is missing: {rel}")
        info["errors"] = errors
        info["passed"] = False
        info["elapsed_s"] = round(time.monotonic() - t0, 3)
        return info
    if case["manifest"] is not None:
        item = manifests.get(case["manifest"], {}).get(case["filename"])
        if item is None:
            errors.append(
                f"PDF is not listed in bench/manuals/{case['manifest']}.json: {case['filename']}"
            )
        else:
            info["manifest_pages"] = item.get("pages")
            info["pdf_sha256"] = item.get("sha256")
    else:
        try:
            info["pdf_sha256"] = sha256_file(pdf)
        except OSError as exc:
            errors.append(f"cannot hash local historical scan: {exc}")
    enc = probe_pdf_encryption(pdf)
    info["encrypted"] = enc["encrypted"]
    info["encryption"] = enc["encryption"]
    if enc["error"]:
        info["encryption_probe_error"] = enc["error"]

    page = int(case["page"])
    check_feature(case, pdf, page, errors, info)

    ref_prefix = None
    if work_dir is not None:
        ref_prefix = work_dir / f"{case['name']}_ref"
    else:
        ref_prefix = Path(tempfile.mkdtemp(prefix="manual_real_")) / f"{case['name']}_ref"
    try:
        ref_gray = render_reference(pdf, page, ref_prefix, long_edge, errors)
    finally:
        if work_dir is None:
            shutil.rmtree(ref_prefix.parent, ignore_errors=True)

    cand_gray = render_candidate(lib, pdf, case["name"], page, long_edge,
                                 work_dir, errors, info)
    info["errors"] = errors
    info["mae_limit"] = MAE_LIMIT

    ref_ink = cand_ink = None
    if ref_gray is not None:
        ref_ink = round(ink_fraction(ref_gray), 4)
        info["ref_size"] = [ref_gray.size[0], ref_gray.size[1]]
        info["ref_ink_fraction"] = ref_ink
        if ref_ink < MIN_REF_INK:
            errors.append(
                f"reference render is nearly blank (ink fraction {ref_ink:.4f} < "
                f"{MIN_REF_INK}); page {page} is not an actual content page"
            )
    if cand_gray is not None:
        cand_ink = round(ink_fraction(cand_gray), 4)
        info["cand_size"] = [cand_gray.size[0], cand_gray.size[1]]
        info["cand_ink_fraction"] = cand_ink
    else:
        info["cand_size"] = None
        info["cand_ink_fraction"] = None
    info["mae"] = None
    info["candidate_resized"] = False

    if ref_gray is not None and cand_gray is not None:
        if cand_gray.size != ref_gray.size:
            cand_gray = cand_gray.resize(ref_gray.size, Image.Resampling.LANCZOS)
            info["candidate_resized"] = True
        diff = ImageChops.difference(ref_gray, cand_gray)
        mae = round(float(ImageStat.Stat(diff).mean[0]), 3)
        info["mae"] = mae
        if mae > MAE_LIMIT:
            errors.append(f"mae {mae:.3f} exceeds limit {MAE_LIMIT:.3f}")
    if ref_ink is not None and cand_ink is not None:
        if ref_ink >= MIN_REF_INK and cand_ink < NEAR_BLANK_RATIO * ref_ink:
            errors.append(
                f"candidate is nearly blank (ink {cand_ink:.4f} vs reference {ref_ink:.4f})"
            )
        elif cand_ink >= NEAR_DARK_INK and ref_ink < NEAR_DARK_REF_MAX:
            errors.append(
                f"candidate is nearly solid dark (ink {cand_ink:.4f} vs reference {ref_ink:.4f})"
            )

    info["errors"] = errors
    info["passed"] = not errors
    info["elapsed_s"] = round(time.monotonic() - t0, 3)
    return info


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Focused real-manual regression against pdftoppm -cropbox"
    )
    parser.add_argument("lib", nargs="?", help="shared library (default: KRET_PDF_LIB)")
    parser.add_argument("--corpus", default=None,
                        help="corpus root (default: KRET_PDF_CORPUS, else the verified "
                             "v1 cache or bench/manuals/corpus for v2)")
    parser.add_argument("--corpus-version", choices=CORPUS_VERSIONS,
                        default=DEFAULT_CORPUS_VERSION,
                        help="manuals corpus definition: v1 manifests (default) or the "
                             "v2 overlay in bench/manuals/v2")
    parser.add_argument("--json", dest="json_path", default=os.environ.get("KRET_MANUAL_REAL_JSON"))
    parser.add_argument("--work-dir", help="keep reference/candidate PNGs in this directory")
    parser.add_argument("--long-edge", type=int, default=DEFAULT_LONG_EDGE)
    parser.add_argument("--only", action="append", default=[],
                        help="run only cases whose name or kind contains this text")
    parser.add_argument("--list", action="store_true", help="list cases and exit")
    args = parser.parse_args(argv)

    selected = [
        c for c in CASES
        if not args.only or any(t in c["name"] or t == c["kind"] for t in args.only)
    ]
    if args.list:
        for c in selected:
            print(f"{c['kind']:11s} {c['name']:31s} page {c['page']:3d}  {c['note']}")
        return 0
    if not selected:
        print("manual_real: --only matched no cases", file=sys.stderr)
        return 2
    if args.long_edge < 16:
        print("manual_real: --long-edge must be at least 16", file=sys.stderr)
        return 2

    lib_path = args.lib or os.environ.get("KRET_PDF_LIB")
    if not lib_path:
        print("manual_real: no shared library given (positional LIB or KRET_PDF_LIB)", file=sys.stderr)
        return 2
    if Image is None:
        print(f"manual_real: Pillow is required: {_PIL_ERROR}", file=sys.stderr)
        return 2
    for tool in ("pdftoppm", "pdffonts", "pdfinfo"):
        if shutil.which(tool) is None:
            print(f"manual_real: required Poppler tool not on PATH: {tool}", file=sys.stderr)
            return 2

    corpus = resolve_corpus(args.corpus, args.corpus_version)
    if not corpus.is_dir():
        print(f"manual_real: corpus directory does not exist: {corpus}", file=sys.stderr)
        return 2
    if not Path(lib_path).is_file():
        print(f"manual_real: shared library does not exist: {lib_path}", file=sys.stderr)
        return 2

    manifests, manifest_check = load_manifests(corpus, args.corpus_version)
    if manifest_check["errors"]:
        print(
            f"INCOMPLETE: bench/manuals corpus {args.corpus_version} manifest verification failed",
            flush=True,
        )
        for err in manifest_check["errors"][:20]:
            print(f"  manifest error: {err}")
        if len(manifest_check["errors"]) > 20:
            print(f"  ... and {len(manifest_check['errors']) - 20} more manifest errors")
        print(
            f"manifest files verified: {manifest_check['verified']}/"
            f"{manifest_check['entries']}"
        )
        if args.json_path:
            payload = {
                "suite": "manual_real",
                "library": str(lib_path),
                "corpus": str(corpus),
                "corpus_version": args.corpus_version,
                "manifest_check": manifest_check,
                "cases": [],
                "summary": {"total": 0, "passed": 0, "failed": 0},
            }
            write_report(args.json_path, payload)
        return 2

    try:
        lib = load_library(lib_path)
    except Exception as exc:
        print(f"manual_real: cannot load shared library {lib_path}: {exc}", file=sys.stderr)
        return 2

    work_dir = None
    if args.work_dir:
        work_dir = Path(args.work_dir)
        work_dir.mkdir(parents=True, exist_ok=True)

    print(
        f"manual_real: lib={lib_path} corpus={corpus} corpus_version={args.corpus_version} "
        f"long_edge={args.long_edge} mae_limit={MAE_LIMIT:.1f}",
        flush=True,
    )
    if args.corpus_version == "v2":
        ov = manifest_check.get("overlay") or {}
        print(
            f"manifests verified: {manifest_check['verified']}/{manifest_check['entries']} "
            f"local PDFs match bench/manuals/v2 overlay {ov.get('path')} "
            f"(sha256 {str(ov.get('sha256', ''))[:16]}..., "
            f"{len(ov.get('overrides_applied', []))} override(s) over pinned v1 manifests)",
            flush=True,
        )
    else:
        print(
            f"manifests verified: {manifest_check['verified']}/{manifest_check['entries']} "
            "local PDFs match bench/manuals/{electronics,equipment,technical}.json",
            flush=True,
        )

    results = []
    for case in selected:
        info = evaluate_case(lib, corpus, manifests, case, args.long_edge, work_dir)
        results.append(info)
        mae = info.get("mae")
        mae_text = f"{mae:7.3f}" if isinstance(mae, (int, float)) else "   n/a "
        status = "PASS" if info["passed"] else "FAIL"
        ref_ink = info.get("ref_ink_fraction")
        cand_ink = info.get("cand_ink_fraction")
        ink_text = (
            f"ref_ink={ref_ink:.4f} cand_ink={cand_ink:.4f}"
            if ref_ink is not None and cand_ink is not None
            else "ink=n/a"
        )
        ref_size = info.get("ref_size")
        cand_size = info.get("cand_size")
        size_text = (
            f"ref={ref_size[0]}x{ref_size[1]} cand={cand_size[0]}x{cand_size[1]}"
            if ref_size and cand_size
            else "size=n/a"
        )
        print(
            f"[{status}] {info['name']:31s} {info['kind']:11s} page={info['page']:3d} "
            f"mae={mae_text} (limit {MAE_LIMIT:.1f}) {ink_text} {size_text} "
            f"({info['elapsed_s']:.2f}s)",
            flush=True,
        )
        for err in info["errors"]:
            print(f"         error: {err}", flush=True)

    passed = sum(1 for r in results if r["passed"])
    failed = [r for r in results if not r["passed"]]
    by_kind: dict[str, dict[str, int]] = {}
    for r in results:
        bucket = by_kind.setdefault(r["kind"], {"total": 0, "passed": 0, "failed": 0})
        bucket["total"] += 1
        bucket["passed" if r["passed"] else "failed"] += 1
    unencrypted = {"total": 0, "passed": 0, "failed": 0}
    unsupported_encrypted = {"total": 0, "passed": 0, "failed": 0}
    unknown_encryption = {"total": 0, "passed": 0, "failed": 0}
    for r in results:
        if r.get("encrypted") is False:
            bucket = unencrypted
        elif r.get("encrypted") is True:
            bucket = unsupported_encrypted
        else:
            bucket = unknown_encryption
        bucket["total"] += 1
        bucket["passed" if r["passed"] else "failed"] += 1
    summary = {
        "total": len(results),
        "passed": passed,
        "failed": len(failed),
        "by_kind": by_kind,
        "unencrypted": unencrypted,
        "unsupported_encrypted": unsupported_encrypted,
        "unknown_encryption": unknown_encryption,
    }
    print(
        "summary: "
        + ", ".join(
            f"{k} {v['passed']}/{v['total']}" for k, v in by_kind.items()
        )
        + f"; total {passed}/{len(results)} passed",
        flush=True,
    )
    print(
        "unencrypted summary (pdfinfo Encrypted: no, reported separately from total): "
        f"{unencrypted['passed']}/{unencrypted['total']} passed, "
        f"{unencrypted['failed']} failed; "
        f"unsupported-encrypted {unsupported_encrypted['passed']}/{unsupported_encrypted['total']} "
        f"passed in total gate, {unsupported_encrypted['failed']} failed; "
        f"unknown {unknown_encryption['total']} case(s); "
        f"total (all cases, unchanged gate) {passed}/{len(results)} passed",
        flush=True,
    )
    if failed:
        print(
            "cases needing fixes: "
            + ", ".join(r["name"] for r in failed),
            flush=True,
        )

    if args.json_path:
        payload = {
            "suite": "manual_real",
            "library": os.path.abspath(lib_path),
            "corpus": str(corpus),
            "corpus_version": args.corpus_version,
            "long_edge": args.long_edge,
            "mae_limit": MAE_LIMIT,
            "manifest_check": manifest_check,
            "cases": results,
            "summary": summary,
        }
        write_report(args.json_path, payload)
    return 0 if not failed else 1


def write_report(path: str, payload: dict) -> None:
    out = Path(path)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
