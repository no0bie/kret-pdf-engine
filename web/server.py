#!/usr/bin/env python3
"""
BestPDF Interactive Reader Backend Server.

Pure Python standard library HTTP server (ThreadingHTTPServer) + ctypes binding
to ../engine/build/libbestpdf.so + PIL.Image for fast RGBA -> PNG encoding.
"""

from __future__ import annotations

import argparse
import ctypes
import io
import json
import math
import os
import re
import select
import socket
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from collections import Counter, OrderedDict
from contextlib import contextmanager
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Dict, Iterator, List, Optional, Tuple

from PIL import Image


WEB_DIR = Path(__file__).resolve().parent
PROJECT_ROOT = WEB_DIR.parent
_DEFAULT_LIB_NAME = "libbestpdf.dll" if sys.platform == "win32" else ("libbestpdf.dylib" if sys.platform == "darwin" else "libbestpdf.so")
DEFAULT_LIB_PATH = Path(os.environ.get("BESTPDF_LIB", PROJECT_ROOT / "engine" / "build" / _DEFAULT_LIB_NAME))
SAMPLES_DIR = WEB_DIR / "samples"
ARENA_OUT_DIR = PROJECT_ROOT / "arena" / "out"
DATA_DIR = WEB_DIR / "data"
ANNOTATIONS_FILE = DATA_DIR / "annotations.json"

def _detect_low_ram_server() -> bool:
    if os.environ.get("BESTPDF_LOW_RAM", "").strip().lower() in ("1", "true", "yes"):
        return True
    try:
        raw = Path("/sys/fs/cgroup/memory.max").read_text().strip()
        if raw.isdigit() and int(raw) <= 512 * 1024 * 1024:
            return True
    except Exception:
        pass
    return False


LOW_RAM_MODE = _detect_low_ram_server()
MAX_OPEN_DOCS = int(os.environ.get("BESTPDF_MAX_OPEN_DOCS", "1" if LOW_RAM_MODE else "2"))
MAX_TILE_CACHE_BYTES = int(os.environ.get("BESTPDF_TILE_CACHE_MB", "2")) * 1024 * 1024
MAX_BM25_CACHE_DOCS = int(os.environ.get("BESTPDF_MAX_BM25_DOCS", "1" if LOW_RAM_MODE else "2"))
MAX_BM25_PAGES = 120 if LOW_RAM_MODE else 200
MAX_OUTLINES = 500
MAX_UPLOAD_BYTES = 512 * 1024 * 1024  # 512 MB

STATIC_FILES: Dict[str, Tuple[str, str]] = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/index.html": ("index.html", "text/html; charset=utf-8"),
    "/app.js": ("app.js", "application/javascript; charset=utf-8"),
    "/style.css": ("style.css", "text/css; charset=utf-8"),
}

STOPWORDS = frozenset({
    "a", "an", "and", "are", "as", "at", "be", "been", "being", "by", "can",
    "could", "did", "do", "does", "for", "from", "had", "has", "have", "he",
    "her", "here", "his", "how", "i", "if", "in", "into", "is", "it", "its",
    "may", "me", "more", "most", "my", "no", "not", "of", "on", "or", "our",
    "out", "over", "page", "please", "section", "she", "should", "so", "some",
    "such", "summarize", "explain", "describe", "tell", "than", "that", "the",
    "their", "them", "then", "there", "these", "they", "this", "those", "to",
    "up", "us", "was", "we", "were", "what", "when", "where", "which", "who",
    "why", "will", "with", "would", "you", "your", "about", "pdf", "document",
    "talk", "talks", "talking", "somewhere", "anywhere", "mention", "mentions",
    "mentioned", "say", "says", "said", "find", "know",
})


# ---------------------------------------------------------------------------
# ctypes bindings to libbestpdf.so (matching engine/include/bestpdf.h)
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


class BpOutlineItem(ctypes.Structure):
    _fields_ = [
        ("title", ctypes.c_char_p),
        ("page_idx", ctypes.c_int),
        ("level", ctypes.c_int),
    ]


class BpAnnot(ctypes.Structure):
    _fields_ = [
        ("subtype", ctypes.c_char_p),
        ("author", ctypes.c_char_p),
        ("contents", ctypes.c_char_p),
        ("x0", ctypes.c_double),
        ("y0", ctypes.c_double),
        ("x1", ctypes.c_double),
        ("y1", ctypes.c_double),
        ("color", ctypes.c_float * 3),
    ]


class BestPDFLib:
    """Thread-safe lazy loader and ctypes wrapper for libbestpdf.so."""

    def __init__(self, lib_path: Path) -> None:
        self.lib_path = lib_path
        self._lock = threading.Lock()
        self._lib: Optional[ctypes.CDLL] = None

    def _ensure_loaded(self) -> ctypes.CDLL:
        if self._lib is not None:
            return self._lib
        with self._lock:
            if self._lib is not None:
                return self._lib
            if not self.lib_path.exists():
                raise RuntimeError(f"BestPDF shared library not found at {self.lib_path}")
            lib = ctypes.CDLL(str(self.lib_path))

            lib.bp_version.argtypes = []
            lib.bp_version.restype = ctypes.c_char_p

            lib.bp_open_file.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
            lib.bp_open_file.restype = ctypes.c_void_p

            lib.bp_close.argtypes = [ctypes.c_void_p]
            lib.bp_close.restype = None

            if hasattr(lib, "bp_trim_caches"):
                lib.bp_trim_caches.argtypes = [ctypes.c_void_p]
                lib.bp_trim_caches.restype = None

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

            lib.bp_extract_text.argtypes = [
                ctypes.c_void_p,
                ctypes.c_int,
                ctypes.POINTER(ctypes.POINTER(BpTextSpan)),
                ctypes.POINTER(ctypes.c_int),
            ]
            lib.bp_extract_text.restype = ctypes.c_int

            lib.bp_free_text_spans.argtypes = [ctypes.POINTER(BpTextSpan), ctypes.c_int]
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

            lib.bp_get_outlines.argtypes = [
                ctypes.c_void_p,
                ctypes.POINTER(ctypes.POINTER(BpOutlineItem)),
                ctypes.POINTER(ctypes.c_int),
                ctypes.c_int,
            ]
            lib.bp_get_outlines.restype = ctypes.c_int

            lib.bp_free_outlines.argtypes = [ctypes.POINTER(BpOutlineItem), ctypes.c_int]
            lib.bp_free_outlines.restype = None

            lib.bp_get_annotations.argtypes = [
                ctypes.c_void_p,
                ctypes.c_int,
                ctypes.POINTER(ctypes.POINTER(BpAnnot)),
                ctypes.POINTER(ctypes.c_int),
            ]
            lib.bp_get_annotations.restype = ctypes.c_int

            lib.bp_free_annotations.argtypes = [ctypes.POINTER(BpAnnot), ctypes.c_int]
            lib.bp_free_annotations.restype = None

            self._lib = lib
            return lib

    def version(self) -> str:
        lib = self._ensure_loaded()
        raw = lib.bp_version()
        return raw.decode("utf-8", errors="replace") if raw else "0.0.0"

    def open_file(self, path: Path) -> ctypes.c_void_p:
        lib = self._ensure_loaded()
        err_buf = ctypes.create_string_buffer(512)
        doc = lib.bp_open_file(os.fsencode(str(path)), err_buf, len(err_buf))
        if not doc:
            msg = err_buf.value.decode("utf-8", errors="replace").strip() or "bp_open_file failed"
            raise RuntimeError(msg)
        return ctypes.c_void_p(doc)

    def close(self, doc: ctypes.c_void_p) -> None:
        if doc:
            self._ensure_loaded().bp_close(doc)

    def page_count(self, doc: ctypes.c_void_p) -> int:
        return int(self._ensure_loaded().bp_page_count(doc))

    def page_info(self, doc: ctypes.c_void_p, page_idx: int) -> Dict[str, Any]:
        box = BpPageBox()
        rc = self._ensure_loaded().bp_page_info(doc, page_idx, ctypes.byref(box))
        if rc != 0:
            raise RuntimeError(f"bp_page_info failed for page {page_idx} (rc={rc})")
        return {
            "page": page_idx,
            "x0": float(box.x0),
            "y0": float(box.y0),
            "x1": float(box.x1),
            "y1": float(box.y1),
            "userUnit": float(box.user_unit) if box.user_unit > 0 else 1.0,
            "rotate": int(box.rotate),
        }

    def render_page_rgba(
        self,
        doc: ctypes.c_void_p,
        page_idx: int,
        wpx: int,
        hpx: int,
        use_viewport: bool = False,
        vx0: float = 0.0,
        vy0: float = 0.0,
        vx1: float = 1.0,
        vy1: float = 1.0,
    ) -> bytearray:
        lib = self._ensure_loaded()
        opts = BpRenderOpts(
            num_threads=0,
            use_viewport=1 if use_viewport else 0,
            vx0=vx0,
            vy0=vy0,
            vx1=vx1,
            vy1=vy1,
            bg_rgba=0xFFFFFFFF,
            font_dir=None,
        )
        rgba = bytearray(wpx * hpx * 4)
        c_buf = (ctypes.c_uint8 * len(rgba)).from_buffer(rgba)
        try:
            rc = lib.bp_render_page(doc, page_idx, wpx, hpx, ctypes.byref(opts), c_buf)
        finally:
            del c_buf
        if rc != 0:
            raise RuntimeError(f"bp_render_page failed for page {page_idx} (rc={rc})")
        return rgba

    @staticmethod
    def encode_rgba_jpeg(rgba: bytearray, wpx: int, hpx: int) -> bytes:
        img = Image.frombuffer("RGB", (wpx, hpx), rgba, "raw", "RGBX", 0, 1)
        out = io.BytesIO()
        img.save(out, format="JPEG", quality=92, subsampling=0)
        return out.getvalue()

    def render_page_png(
        self,
        doc: ctypes.c_void_p,
        page_idx: int,
        wpx: int,
        hpx: int,
        use_viewport: bool = False,
        vx0: float = 0.0,
        vy0: float = 0.0,
        vx1: float = 1.0,
        vy1: float = 1.0,
    ) -> bytes:
        rgba = self.render_page_rgba(doc, page_idx, wpx, hpx, use_viewport, vx0, vy0, vx1, vy1)
        return self.encode_rgba_jpeg(rgba, wpx, hpx)

    def extract_text(self, doc: ctypes.c_void_p, page_idx: int) -> List[Dict[str, Any]]:
        lib = self._ensure_loaded()
        spans_ptr = ctypes.POINTER(BpTextSpan)()
        count = ctypes.c_int(0)
        rc = lib.bp_extract_text(doc, page_idx, ctypes.byref(spans_ptr), ctypes.byref(count))
        if rc != 0:
            raise RuntimeError(f"bp_extract_text failed for page {page_idx} (rc={rc})")
        n = int(count.value)
        result: List[Dict[str, Any]] = []
        try:
            for i in range(n):
                sp = spans_ptr[i]
                txt = sp.text.decode("utf-8", errors="replace") if sp.text else ""
                result.append({
                    "text": txt,
                    "x0": float(sp.x0),
                    "y0": float(sp.y0),
                    "x1": float(sp.x1),
                    "y1": float(sp.y1),
                    "fontSize": float(sp.font_size),
                })
        finally:
            if spans_ptr:
                lib.bp_free_text_spans(spans_ptr, n)
        return result

    def search_text(self, doc: ctypes.c_void_p, query: str, max_hits: int) -> List[Dict[str, Any]]:
        lib = self._ensure_loaded()
        hits_ptr = ctypes.POINTER(BpSearchHit)()
        count = ctypes.c_int(0)
        rc = lib.bp_search_text(
            doc, query.encode("utf-8"), ctypes.byref(hits_ptr), ctypes.byref(count), max_hits
        )
        if rc != 0:
            raise RuntimeError(f"bp_search_text failed (rc={rc})")
        n = int(count.value)
        result: List[Dict[str, Any]] = []
        try:
            for i in range(n):
                h = hits_ptr[i]
                snip = bytes(h.snippet).split(b"\x00", 1)[0].decode("utf-8", errors="replace")
                result.append({
                    "page": int(h.page_idx),
                    "page_idx": int(h.page_idx),
                    "snippet": snip,
                    "x0": float(h.x0),
                    "y0": float(h.y0),
                    "x1": float(h.x1),
                    "y1": float(h.y1),
                })
        finally:
            if hits_ptr:
                lib.bp_free_search_hits(hits_ptr)
        return result

    def get_outlines(self, doc: ctypes.c_void_p, max_items: int = MAX_OUTLINES) -> List[Dict[str, Any]]:
        lib = self._ensure_loaded()
        items_ptr = ctypes.POINTER(BpOutlineItem)()
        count = ctypes.c_int(0)
        rc = lib.bp_get_outlines(doc, ctypes.byref(items_ptr), ctypes.byref(count), max_items)
        if rc != 0:
            return []
        n = int(count.value)
        result: List[Dict[str, Any]] = []
        try:
            for i in range(n):
                it = items_ptr[i]
                title = it.title.decode("utf-8", errors="replace") if it.title else ""
                result.append({
                    "title": title,
                    "page": int(it.page_idx),
                    "page_idx": int(it.page_idx),
                    "level": int(it.level),
                })
        finally:
            if items_ptr:
                lib.bp_free_outlines(items_ptr, n)
        return result

    def get_annotations(self, doc: ctypes.c_void_p, page_idx: int) -> List[Dict[str, Any]]:
        lib = self._ensure_loaded()
        ann_ptr = ctypes.POINTER(BpAnnot)()
        count = ctypes.c_int(0)
        rc = lib.bp_get_annotations(doc, page_idx, ctypes.byref(ann_ptr), ctypes.byref(count))
        if rc != 0:
            return []
        n = int(count.value)
        result: List[Dict[str, Any]] = []
        try:
            for i in range(n):
                a = ann_ptr[i]
                result.append({
                    "id": f"pdf-{page_idx}-{i}",
                    "source": "pdf",
                    "subtype": a.subtype.decode("utf-8", errors="replace") if a.subtype else "Text",
                    "author": a.author.decode("utf-8", errors="replace") if a.author else "",
                    "contents": a.contents.decode("utf-8", errors="replace") if a.contents else "",
                    "x0": float(a.x0),
                    "y0": float(a.y0),
                    "x1": float(a.x1),
                    "y1": float(a.y1),
                    "color": [float(a.color[0]), float(a.color[1]), float(a.color[2])],
                })
        finally:
            if ann_ptr:
                lib.bp_free_annotations(ann_ptr, n)
        return result


# ---------------------------------------------------------------------------
# Caches: Open Document Handles (LRU <= 4, per-doc lock) & Rendered Tiles (<= 64 MB)
# ---------------------------------------------------------------------------

class DocEntry:
    def __init__(
        self,
        file_id: str,
        mtime_ns: int,
        size: int,
        doc_ptr: ctypes.c_void_p,
        page_count: int,
        open_ms: float,
    ) -> None:
        self.file_id = file_id
        self.mtime_ns = mtime_ns
        self.size = size
        self.doc_ptr = doc_ptr
        self.page_count = page_count
        self.open_ms = open_ms
        self.lock = threading.Lock()
        self.refcount = 0
        self.evicted = False


class DocCache:
    """Thread-safe LRU cache of open bp_doc* handles with refcounted safe eviction."""

    def __init__(self, engine: BestPDFLib, max_docs: int = MAX_OPEN_DOCS) -> None:
        self.engine = engine
        self.max_docs = max_docs
        self._lock = threading.Lock()
        self._entries: OrderedDict[str, DocEntry] = OrderedDict()

    @contextmanager
    def acquire(self, file_id: str, path: Path) -> Iterator[DocEntry]:
        st = path.stat()
        sig = (st.st_mtime_ns, st.st_size)
        to_close: Optional[DocEntry] = None
        entry: Optional[DocEntry] = None

        with self._lock:
            existing = self._entries.get(file_id)
            if existing is not None:
                if (existing.mtime_ns, existing.size) == sig:
                    self._entries.move_to_end(file_id)
                    existing.refcount += 1
                    entry = existing
                else:
                    self._entries.pop(file_id)
                    existing.evicted = True
                    to_close = existing if existing.refcount == 0 else None

        if to_close is not None:
            self.engine.close(to_close.doc_ptr)

        if entry is None:
            t0 = time.perf_counter()
            doc_ptr = self.engine.open_file(path)
            open_ms = (time.perf_counter() - t0) * 1000.0
            try:
                pcount = self.engine.page_count(doc_ptr)
            except Exception:
                self.engine.close(doc_ptr)
                raise

            new_entry = DocEntry(file_id, st.st_mtime_ns, st.st_size, doc_ptr, pcount, open_ms)
            close_list: List[DocEntry] = []

            with self._lock:
                raced = self._entries.get(file_id)
                if raced is not None and (raced.mtime_ns, raced.size) == sig:
                    self._entries.move_to_end(file_id)
                    raced.refcount += 1
                    entry = raced
                    close_list.append(new_entry)
                else:
                    if raced is not None:
                        self._entries.pop(file_id)
                        raced.evicted = True
                        if raced.refcount == 0:
                            close_list.append(raced)
                    while len(self._entries) >= self.max_docs:
                        _, old = self._entries.popitem(last=False)
                        old.evicted = True
                        if old.refcount == 0:
                            close_list.append(old)
                    new_entry.refcount = 1
                    self._entries[file_id] = new_entry
                    entry = new_entry

            for dead in close_list:
                self.engine.close(dead.doc_ptr)

        try:
            yield entry
        finally:
            should_close = False
            with self._lock:
                entry.refcount -= 1
                if entry.evicted and entry.refcount == 0:
                    should_close = True
            if should_close:
                self.engine.close(entry.doc_ptr)

    def invalidate(self, file_id: str) -> None:
        to_close: Optional[DocEntry] = None
        with self._lock:
            entry = self._entries.pop(file_id, None)
            if entry is not None:
                entry.evicted = True
                if entry.refcount == 0:
                    to_close = entry
        if to_close is not None:
            self.engine.close(to_close.doc_ptr)


TileKey = Tuple[str, int, int, int, int, bool, float, float, float, float]


class TileCache:
    """Thread-safe byte-bounded LRU cache for rendered PNG tiles (max 64 MB)."""

    def __init__(self, max_bytes: int = MAX_TILE_CACHE_BYTES) -> None:
        self.max_bytes = max_bytes
        self._lock = threading.Lock()
        self._entries: OrderedDict[TileKey, Tuple[bytes, float]] = OrderedDict()
        self._total_bytes = 0

    def get(self, key: TileKey) -> Optional[Tuple[bytes, float]]:
        with self._lock:
            val = self._entries.get(key)
            if val is not None:
                self._entries.move_to_end(key)
            return val

    def put(self, key: TileKey, png_bytes: bytes, render_ms: float) -> None:
        sz = len(png_bytes)
        if sz > self.max_bytes:
            return
        with self._lock:
            old = self._entries.pop(key, None)
            if old is not None:
                self._total_bytes -= len(old[0])
            while self._total_bytes + sz > self.max_bytes and self._entries:
                _, evicted = self._entries.popitem(last=False)
                self._total_bytes -= len(evicted[0])
            self._entries[key] = (png_bytes, render_ms)
            self._total_bytes += sz

    def invalidate_file(self, file_id: str) -> None:
        with self._lock:
            keys = [k for k in self._entries if k[0] == file_id]
            for k in keys:
                val = self._entries.pop(k)
                self._total_bytes -= len(val[0])


# ---------------------------------------------------------------------------
# Annotation Persistence (web/data/annotations.json)
# ---------------------------------------------------------------------------

class AnnotationStore:
    def __init__(self, path: Path) -> None:
        self.path = path
        self._lock = threading.Lock()
        self.path.parent.mkdir(parents=True, exist_ok=True)

    def _read_unlocked(self) -> Dict[str, Any]:
        if not self.path.exists():
            return {}
        try:
            data = json.loads(self.path.read_text(encoding="utf-8"))
            return data if isinstance(data, dict) else {}
        except Exception:
            return {}

    def _write_unlocked(self, data: Dict[str, Any]) -> None:
        tmp = self.path.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(data, indent=2, ensure_ascii=False), encoding="utf-8")
        os.replace(tmp, self.path)

    def get_for_page(self, file_id: str, page_idx: int) -> List[Dict[str, Any]]:
        with self._lock:
            data = self._read_unlocked()
            doc_map = data.get(file_id, {})
            items = doc_map.get(str(page_idx), [])
            return [dict(it) for it in items] if isinstance(items, list) else []

    def add(self, file_id: str, page_idx: int, annot: Dict[str, Any]) -> Dict[str, Any]:
        with self._lock:
            data = self._read_unlocked()
            doc_map = data.setdefault(file_id, {})
            page_list = doc_map.setdefault(str(page_idx), [])
            record = {
                "id": annot.get("id") or f"user-{uuid.uuid4().hex[:10]}",
                "source": "user",
                "subtype": str(annot.get("subtype") or "Text"),
                "author": str(annot.get("author") or "Reader"),
                "contents": str(annot.get("contents") or ""),
                "x0": float(annot.get("x0", 0.1)),
                "y0": float(annot.get("y0", 0.1)),
                "x1": float(annot.get("x1", 0.15)),
                "y1": float(annot.get("y1", 0.15)),
                "color": [float(c) for c in (annot.get("color") or [1.0, 0.88, 0.22])[:3]],
            }
            page_list.append(record)
            self._write_unlocked(data)
            return record

    def delete(self, file_id: str, page_idx: int, annot_id: str) -> bool:
        with self._lock:
            data = self._read_unlocked()
            doc_map = data.get(file_id)
            if not isinstance(doc_map, dict):
                return False
            page_list = doc_map.get(str(page_idx))
            if not isinstance(page_list, list):
                return False
            before = len(page_list)
            page_list = [it for it in page_list if it.get("id") != annot_id]
            if len(page_list) == before:
                return False
            doc_map[str(page_idx)] = page_list
            self._write_unlocked(data)
            return True


# ---------------------------------------------------------------------------
# Smart Assistant: Per-Document BM25 Index & Grounded Synthesis / BYOK LLM
# ---------------------------------------------------------------------------

_TOKEN_RE = re.compile(r"[a-z0-9]+", re.IGNORECASE)


def tokenize(text: str) -> List[str]:
    out: List[str] = []
    for m in _TOKEN_RE.finditer(text):
        w = m.group(0).lower()
        if len(w) > 4 and w.endswith("s") and not w.endswith(("ss", "us", "is")):
            w = w[:-1]
        out.append(w)
    return out


def extract_keywords(text: str) -> List[str]:
    seen = set()
    kws: List[str] = []
    for tok in tokenize(text):
        if len(tok) > 1 and tok not in STOPWORDS and tok not in seen:
            seen.add(tok)
            kws.append(tok)
    return kws


def spans_to_lines(spans: List[Dict[str, Any]], strip_chrome: bool = False) -> List[str]:
    """Reconstruct readable lines from normalized top-down text spans."""
    if not spans:
        return []
    filtered = spans
    if strip_chrome:
        # Exclude running headers (y < 0.095) and page number footers (y > 0.91)
        filtered = [sp for sp in spans if 0.092 <= sp["y0"] and sp["y1"] <= 0.915]
        if not filtered:
            filtered = spans
    ordered = sorted(filtered, key=lambda s: (round(s["y0"], 3), s["x0"]))
    lines: List[List[Dict[str, Any]]] = []
    cur_line: List[Dict[str, Any]] = []
    cur_y: Optional[float] = None
    for sp in ordered:
        txt = sp["text"]
        if not txt or not txt.strip():
            continue
        yc = 0.5 * (sp["y0"] + sp["y1"])
        h = max(0.008, sp["y1"] - sp["y0"])
        if cur_y is None or abs(yc - cur_y) <= max(0.012, 0.65 * h):
            cur_line.append(sp)
            cur_y = yc if cur_y is None else 0.5 * (cur_y + yc)
        else:
            lines.append(cur_line)
            cur_line = [sp]
            cur_y = yc
    if cur_line:
        lines.append(cur_line)

    out_lines: List[str] = []
    for ln in lines:
        ln.sort(key=lambda s: s["x0"])
        parts: List[str] = []
        prev_x1: Optional[float] = None
        for sp in ln:
            t = sp["text"].strip()
            if not t:
                continue
            if prev_x1 is not None and sp["x0"] - prev_x1 > 0.003:
                parts.append(" ")
            elif parts and not parts[-1].endswith((" ", "-", "/")) and not t.startswith((",", ".", ";", ":", ")", "]")):
                parts.append(" ")
            parts.append(t)
            prev_x1 = sp["x1"]
        joined = "".join(parts).strip()
        if strip_chrome and re.fullmatch(r"\d+\s*(/\s*\d+)?", joined):
            continue
        if joined:
            out_lines.append(joined)
    return out_lines


def chunk_page_lines(page_idx: int, lines: List[str], target_chars: int = 460) -> List[Dict[str, Any]]:
    """Split a page's lines into overlapping passages for BM25 retrieval."""
    if not lines:
        return []
    chunks: List[Dict[str, Any]] = []
    buf: List[str] = []
    cur_len = 0
    for ln in lines:
        if cur_len + len(ln) > target_chars and buf:
            text = " ".join(buf)
            chunks.append({"page_idx": page_idx, "text": text, "tokens": tokenize(text)})
            overlap = buf[-1:] if len(buf[-1]) < 160 else []
            buf = list(overlap)
            cur_len = sum(len(x) for x in buf)
        buf.append(ln)
        cur_len += len(ln) + 1
    if buf:
        text = " ".join(buf)
        chunks.append({"page_idx": page_idx, "text": text, "tokens": tokenize(text)})
    return chunks


class BM25Index:
    """Okapi BM25 index over document passages."""

    def __init__(self, file_sig: Tuple[str, int, int], chunks: List[Dict[str, Any]], indexed_pages: int) -> None:
        self.file_sig = file_sig
        self.chunks = chunks
        self.indexed_pages = indexed_pages
        self.num_docs = len(chunks)
        self.doc_freqs: Counter[str] = Counter()
        self.tf_list: List[Counter[str]] = []
        self.doc_lens: List[int] = []
        for ch in chunks:
            toks = ch["tokens"]
            tf = Counter(toks)
            self.tf_list.append(tf)
            self.doc_lens.append(len(toks))
            for term in tf:
                self.doc_freqs[term] += 1
        self.avgdl = (sum(self.doc_lens) / self.num_docs) if self.num_docs else 1.0

    def search(
        self,
        query_tokens: List[str],
        top_k: int = 5,
        current_page: Optional[int] = None,
        local_boost: float = 1.25,
    ) -> List[Tuple[float, Dict[str, Any]]]:
        if not self.chunks:
            return []
        k1 = 1.5
        b = 0.75
        scored: List[Tuple[float, Dict[str, Any]]] = []
        q_terms = list(dict.fromkeys(query_tokens))
        for idx, ch in enumerate(self.chunks):
            tf = self.tf_list[idx]
            dl = self.doc_lens[idx]
            score = 0.0
            for term in q_terms:
                f = tf.get(term, 0)
                if f == 0:
                    continue
                df = self.doc_freqs.get(term, 0)
                idf = math.log(1.0 + (self.num_docs - df + 0.5) / (df + 0.5))
                denom = f + k1 * (1.0 - b + b * (dl / self.avgdl))
                score += idf * ((f * (k1 + 1.0)) / denom)
            if current_page is not None and ch["page_idx"] == current_page:
                score = (score + 0.25) * local_boost
            if score > 0.0:
                scored.append((score, ch))
        scored.sort(key=lambda x: x[0], reverse=True)
        return scored[:top_k]


class BM25Cache:
    """Thread-safe LRU cache of per-document BM25 indices."""

    def __init__(self, doc_cache: DocCache, engine: BestPDFLib, max_docs: int = MAX_BM25_CACHE_DOCS) -> None:
        self.doc_cache = doc_cache
        self.engine = engine
        self.max_docs = max_docs
        self._lock = threading.Lock()
        self._indices: OrderedDict[str, BM25Index] = OrderedDict()

    def get_or_build(self, file_id: str, path: Path, current_page: int) -> Tuple[BM25Index, Dict[int, List[Dict[str, Any]]]]:
        st = path.stat()
        sig = (file_id, st.st_mtime_ns, st.st_size)
        with self._lock:
            cached = self._indices.get(file_id)
            if cached is not None and cached.file_sig == sig:
                self._indices.move_to_end(file_id)
                # Ensure current_page is covered if >= MAX_BM25_PAGES
                if current_page < cached.indexed_pages or any(c["page_idx"] == current_page for c in cached.chunks):
                    return cached, {}

        page_spans_cache: Dict[int, List[Dict[str, Any]]] = {}
        chunks: List[Dict[str, Any]] = []
        with self.doc_cache.acquire(file_id, path) as entry:
            with entry.lock:
                total_pages = entry.page_count
                limit = min(total_pages, MAX_BM25_PAGES)
                pages_to_index = list(range(limit))
                if 0 <= current_page < total_pages and current_page >= limit:
                    pages_to_index.append(current_page)
                for p in pages_to_index:
                    spans = self.engine.extract_text(entry.doc_ptr, p)
                    if p == current_page:
                        page_spans_cache[p] = spans
                    lines = spans_to_lines(spans, strip_chrome=True)
                    chunks.extend(chunk_page_lines(p, lines))

        index = BM25Index(sig, chunks, len(pages_to_index))
        with self._lock:
            while len(self._indices) >= self.max_docs:
                self._indices.popitem(last=False)
            self._indices[file_id] = index
        return index, page_spans_cache

    def invalidate(self, file_id: str) -> None:
        with self._lock:
            self._indices.pop(file_id, None)


_SENTENCE_SPLIT_RE = re.compile(r"(?<=[.!?])\s+")
_HEADING_PREFIX_RE = re.compile(r"^(?:Chapter\s+\d+[:.]?\s+[^\n.!?]{2,55}?|(?:\d+\.\d+\s+[A-Z][^\n.!?]{2,48}?))\s+(?=[A-Z][a-z])")
_TOC_LINE_RE = re.compile(r"^\d+\.\d+\s+.*\s+\d{1,3}$")


def _polish_passage_text(text: str) -> str:
    s = re.sub(r"\s+", " ", text).strip()
    # Remove duplicated leading chapter/section headings concatenated onto prose
    for _ in range(2):
        m = _HEADING_PREFIX_RE.match(s)
        if m and len(s) - m.end() > 45:
            s = s[m.end():].strip()
        else:
            break
    # Clean common ASCII math tokens for editorial legibility
    s = re.sub(r"\bdelta\b", "δ", s)
    s = re.sub(r"\blambda\b", "λ", s)
    s = re.sub(r"\btheta\b", "θ", s)
    s = s.replace(" ~ ", " ≈ ").replace(" * ", " · ")
    return s


def synthesize_local_answer(
    question: str,
    keywords: List[str],
    current_page: int,
    region_text: str,
    current_page_text: str,
    top_passages: List[Tuple[float, Dict[str, Any]]],
) -> Tuple[str, List[int], List[Dict[str, Any]]]:
    """Build a clean, editorial local RAG response with inline [p. N] citations and previews."""
    q_set = set(keywords)
    cited_pages: List[int] = []
    previews: Dict[int, str] = {}

    def cite_page(p_zero: int, snippet: str = "") -> int:
        p1 = p_zero + 1
        if p1 not in cited_pages:
            cited_pages.append(p1)
        if snippet and p1 not in previews:
            previews[p1] = snippet[:180] + ("…" if len(snippet) > 180 else "")
        return p1

    sections: List[str] = []

    if region_text.strip():
        clean_reg = _polish_passage_text(region_text)
        if len(clean_reg) > 360:
            clean_reg = clean_reg[:357].rsplit(" ", 1)[0] + "…"
        p1 = cite_page(current_page, clean_reg)
        sections.append(f"> **Selected excerpt** [p. {p1}]\n> {clean_reg}")

    candidates: List[Tuple[float, int, str]] = []
    seen_norm = set()

    source_items: List[Tuple[float, int, str]] = [
        (score, ch["page_idx"], ch["text"]) for score, ch in top_passages
    ]
    if not source_items and current_page_text.strip():
        source_items.append((1.0, current_page, current_page_text))

    for base_score, p_idx, txt in source_items:
        sents = _SENTENCE_SPLIT_RE.split(re.sub(r"\s+", " ", txt).strip())
        for s in sents:
            s_clean = _polish_passage_text(s)
            if len(s_clean) < 28:
                continue
            # Demote Table-of-Contents entries (multiple numbered sub-sections or trailing page digits)
            toc_hits = len(re.findall(r"\b\d+\.\d+\s+[A-Z]", s_clean))
            is_toc = bool(
                toc_hits >= 2
                or _TOC_LINE_RE.match(s_clean)
                or re.search(r"\bContents\b", s_clean)
                or re.search(r"\s+\d{1,3}\s+\d+\.\d+\b", s_clean)
                or (len(s_clean) < 110 and re.search(r"\s+\d{1,3}$", s_clean))
            )
            norm = re.sub(r"[^a-z0-9]+", "", s_clean.lower())[:72]
            if not norm or norm in seen_norm:
                continue
            seen_norm.add(norm)
            toks = set(tokenize(s_clean))
            overlap = len(toks & q_set)
            bonus = 0.25 if (p_idx == current_page and not is_toc) else 0.0
            toc_penalty = -6.0 if is_toc else 0.0
            sent_score = base_score * 0.35 + overlap * 2.5 + bonus + toc_penalty
            candidates.append((sent_score, overlap, is_toc, p_idx, s_clean))

    # Prefer non-TOC sentences that actually match query terms whenever available
    non_toc_matching = [c for c in candidates if not c[2] and c[1] > 0]
    if non_toc_matching:
        pool = non_toc_matching
    else:
        non_toc = [c for c in candidates if not c[2]]
        pool = non_toc if non_toc else candidates

    pool.sort(key=lambda x: x[0], reverse=True)
    picked = [(c[0], c[3], c[4]) for c in pool[:4]]

    if picked:
        # Order picked sentences cleanly by page number for natural reading flow
        picked_pages = sorted({p_idx + 1 for _, p_idx, _ in picked})
        q_low = question.strip().lower()
        is_yn = q_low.startswith(("does ", "is ", "are ", "can ", "do ", "did ", "has ", "have "))
        if len(picked_pages) == 1:
            pg_phrase = f"**page {picked_pages[0]}**"
        elif len(picked_pages) == 2:
            pg_phrase = f"**pages {picked_pages[0]} and {picked_pages[1]}**"
        else:
            pg_phrase = "**pages " + ", ".join(str(x) for x in picked_pages[:-1]) + f", and {picked_pages[-1]}**"

        if region_text.strip():
            lead = f"Here is what the selected passage and related context on {pg_phrase} establish:"
        elif is_yn:
            lead = f"Yes, the document covers this directly on {pg_phrase}."
        elif any(w in q_low for w in ("explain", "summarize", "summary", "overview")):
            lead = f"Key ideas from {pg_phrase}:"
        else:
            lead = f"Relevant findings across {pg_phrase}:"

        bullets: List[str] = []
        for _, p_idx, sent in picked:
            p1 = cite_page(p_idx, sent)
            bullets.append(f"- {sent} [p. {p1}]")
        sections.append(lead + "\n\n" + "\n".join(bullets))
    elif not sections:
        return (
            "No extractable text passages matched your query in this document. It may be composed primarily of vector graphics or raster imagery.",
            [],
            [],
        )

    passage_list = [{"page": p, "snippet": previews.get(p, "")} for p in cited_pages]
    return "\n\n".join(sections), cited_pages, passage_list


def call_byok_llm(
    api_key: str,
    api_base: str,
    model: str,
    question: str,
    current_page: int,
    region_text: str,
    top_passages: List[Tuple[float, Dict[str, Any]]],
) -> Tuple[str, List[int]]:
    """Call an OpenAI-compatible chat completions endpoint with retrieved passages."""
    base = (api_base or "https://api.openai.com/v1").strip().rstrip("/")
    url = f"{base}/chat/completions"
    chosen_model = (model or "gpt-4o-mini").strip()

    context_blocks: List[str] = []
    if region_text.strip():
        context_blocks.append(f"[Selected region on p. {current_page + 1}]\n{region_text.strip()}")
    for _, ch in top_passages:
        context_blocks.append(f"[p. {ch['page_idx'] + 1}]\n{ch['text']}")

    system_prompt = (
        "You are BestPDF Smart Assistant. Answer the user's question strictly using the provided PDF passages. "
        "Be concise, accurate, and cite every factual claim inline using [p. N] where N is the 1-based page number. "
        "If the passages do not contain enough information, say so plainly."
    )
    user_prompt = (
        f"Current page: p. {current_page + 1}\n"
        f"Question: {question}\n\n"
        f"Retrieved Passages:\n" + "\n\n".join(context_blocks)
    )

    payload = json.dumps({
        "model": chosen_model,
        "messages": [
            {"role": "system", "content": system_prompt},
            {"role": "user", "content": user_prompt},
        ],
        "temperature": 0.2,
    }).encode("utf-8")

    req = urllib.request.Request(
        url,
        data=payload,
        method="POST",
        headers={
            "Content-Type": "application/json",
            "Authorization": f"Bearer {api_key.strip()}",
        },
    )
    with urllib.request.urlopen(req, timeout=30) as resp:
        body = json.loads(resp.read().decode("utf-8"))

    answer = body["choices"][0]["message"]["content"].strip()
    cited = sorted({int(m.group(1)) for m in re.finditer(r"\[p\.\s*(\d+)\]", answer)})
    if not cited and top_passages:
        cited = sorted({ch["page_idx"] + 1 for _, ch in top_passages})
    return answer, cited


# ---------------------------------------------------------------------------
# File Listing & Safe Resolution
# ---------------------------------------------------------------------------

def list_available_pdfs() -> List[Dict[str, Any]]:
    items: List[Dict[str, Any]] = []
    if SAMPLES_DIR.is_dir():
        for f in sorted(SAMPLES_DIR.iterdir(), key=lambda p: p.name.lower()):
            if f.is_file() and f.suffix.lower() == ".pdf":
                items.append({
                    "id": f"samples/{f.name}",
                    "path": f"samples/{f.name}",
                    "name": f.name,
                    "size": f.stat().st_size,
                    "category": "Sample",
                })
    if ARENA_OUT_DIR.is_dir():
        for f in sorted(ARENA_OUT_DIR.iterdir(), key=lambda p: p.name.lower()):
            if f.is_file() and f.suffix.lower() == ".pdf":
                items.append({
                    "id": f"arena/{f.name}",
                    "path": f"arena/{f.name}",
                    "name": f.name,
                    "size": f.stat().st_size,
                    "category": "Arena Monster",
                })
    return items


def resolve_pdf_file(raw_id: str) -> Tuple[str, Path]:
    """Resolve a file ID safely into (canonical_id, absolute_path)."""
    if not raw_id or "\x00" in raw_id:
        raise FileNotFoundError("Missing file parameter")
    cleaned = raw_id.strip().replace("\\", "/")
    if cleaned.startswith("/") or ".." in Path(cleaned).parts:
        raise PermissionError("Invalid file path")

    candidates: List[Tuple[str, Path, Path]] = []
    if cleaned.startswith("samples/"):
        rel = cleaned[len("samples/"):]
        candidates.append((f"samples/{rel}", SAMPLES_DIR, SAMPLES_DIR / rel))
    elif cleaned.startswith("arena/"):
        rel = cleaned[len("arena/"):]
        candidates.append((f"arena/{rel}", ARENA_OUT_DIR, ARENA_OUT_DIR / rel))
    else:
        candidates.append((f"samples/{cleaned}", SAMPLES_DIR, SAMPLES_DIR / cleaned))
        candidates.append((f"arena/{cleaned}", ARENA_OUT_DIR, ARENA_OUT_DIR / cleaned))

    for cid, base_dir, target in candidates:
        base_resolved = base_dir.resolve()
        try:
            target_resolved = target.resolve()
        except OSError:
            continue
        if target_resolved.parent != base_resolved:
            continue
        if target_resolved.is_file() and target_resolved.suffix.lower() == ".pdf":
            return cid, target_resolved

    raise FileNotFoundError(f"PDF not found: {raw_id}")


def sanitize_upload_name(name: str) -> str:
    base = os.path.basename(name.strip())
    base = re.sub(r"[^A-Za-z0-9._-]+", "_", base).strip("._")
    if not base:
        base = f"upload_{uuid.uuid4().hex[:8]}"
    if not base.lower().endswith(".pdf"):
        base += ".pdf"
    return base


# ---------------------------------------------------------------------------
# HTTP Request Handler & Server State
# ---------------------------------------------------------------------------

class AppState:
    def __init__(self, lib_path: Path = DEFAULT_LIB_PATH) -> None:
        SAMPLES_DIR.mkdir(parents=True, exist_ok=True)
        DATA_DIR.mkdir(parents=True, exist_ok=True)
        self.engine = BestPDFLib(lib_path)
        self.doc_cache = DocCache(self.engine, max_docs=MAX_OPEN_DOCS)
        self.tile_cache = TileCache(max_bytes=MAX_TILE_CACHE_BYTES)
        self.bm25_cache = BM25Cache(self.doc_cache, self.engine, max_docs=MAX_BM25_CACHE_DOCS)
        self.annotations = AnnotationStore(ANNOTATIONS_FILE)


class BestPDFHandler(BaseHTTPRequestHandler):
    server_version = "BestPDF/0.1"
    protocol_version = "HTTP/1.1"

    @property
    def state(self) -> AppState:
        return self.server.app_state  # type: ignore[attr-defined]

    def log_message(self, format: str, *args: Any) -> None:
        # Compact stderr logging
        sys_msg = format % args
        print(f"[{self.log_date_time_string()}] {self.address_string()} {sys_msg}", flush=True)

    def _send_bytes(
        self,
        status: int,
        body: bytes,
        content_type: str,
        extra_headers: Optional[Dict[str, str]] = None,
    ) -> None:
        try:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.end_headers()
            if body and self.command != "HEAD":
                self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _client_disconnected(self) -> bool:
        try:
            sock = self.connection
            r, _, _ = select.select([sock], [], [], 0)
            if r:
                peek = sock.recv(1, socket.MSG_PEEK)
                return len(peek) == 0
        except Exception:
            return False
        return False

    def _send_json(
        self,
        status: int,
        payload: Any,
        extra_headers: Optional[Dict[str, str]] = None,
    ) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self._send_bytes(status, body, "application/json; charset=utf-8", extra_headers)

    def _send_error_json(self, status: int, message: str) -> None:
        self._send_json(status, {"error": message})

    def _read_body(self, max_bytes: int = MAX_UPLOAD_BYTES) -> bytes:
        cl_raw = self.headers.get("Content-Length")
        if cl_raw is None:
            raise ValueError("Missing Content-Length header")
        try:
            length = int(cl_raw)
        except ValueError as exc:
            raise ValueError("Invalid Content-Length header") from exc
        if length < 0 or length > max_bytes:
            raise ValueError(f"Payload size {length} out of allowed bounds")
        data = self.rfile.read(length)
        if len(data) != length:
            raise ValueError("Incomplete request body")
        return data

    def _read_json_body(self) -> Dict[str, Any]:
        raw = self._read_body(max_bytes=2 * 1024 * 1024)
        try:
            obj = json.loads(raw.decode("utf-8"))
        except Exception as exc:
            raise ValueError("Invalid JSON body") from exc
        if not isinstance(obj, dict):
            raise ValueError("JSON body must be an object")
        return obj

    def do_HEAD(self) -> None:
        self.do_GET()

    def do_GET(self) -> None:
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        qs = urllib.parse.parse_qs(parsed.query, keep_blank_values=True)

        if path == "/favicon.ico":
            self._send_bytes(HTTPStatus.NO_CONTENT, b"", "image/x-icon")
            return

        if path in STATIC_FILES:
            fname, ctype = STATIC_FILES[path]
            fpath = WEB_DIR / fname
            if not fpath.is_file():
                self._send_error_json(HTTPStatus.NOT_FOUND, f"Static file not found: {fname}")
                return
            self._send_bytes(HTTPStatus.OK, fpath.read_bytes(), ctype, {"Cache-Control": "no-cache"})
            return

        try:
            if path == "/api/files":
                self._handle_files()
            elif path == "/api/stats":
                self._handle_stats()
            elif path == "/api/doc/info":
                self._handle_doc_info(qs)
            elif path == "/api/doc/page_info":
                self._handle_page_info(qs)
            elif path == "/api/doc/tile":
                self._handle_tile(qs)
            elif path == "/api/doc/text":
                self._handle_text(qs)
            elif path == "/api/doc/search":
                self._handle_search(qs)
            elif path == "/api/doc/annotations":
                self._handle_get_annotations(qs)
            else:
                self._send_error_json(HTTPStatus.NOT_FOUND, f"Unknown endpoint: {path}")
        except FileNotFoundError as exc:
            self._send_error_json(HTTPStatus.NOT_FOUND, str(exc))
        except PermissionError as exc:
            self._send_error_json(HTTPStatus.FORBIDDEN, str(exc))
        except ValueError as exc:
            self._send_error_json(HTTPStatus.BAD_REQUEST, str(exc))
        except Exception as exc:
            self._send_error_json(HTTPStatus.INTERNAL_SERVER_ERROR, str(exc))

    def do_POST(self) -> None:
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        qs = urllib.parse.parse_qs(parsed.query, keep_blank_values=True)

        try:
            if path == "/api/upload":
                self._handle_upload(qs)
            elif path == "/api/doc/annotations":
                self._handle_post_annotations()
            elif path == "/api/smart/ask":
                self._handle_smart_ask()
            else:
                self._send_error_json(HTTPStatus.NOT_FOUND, f"Unknown endpoint: {path}")
        except FileNotFoundError as exc:
            self._send_error_json(HTTPStatus.NOT_FOUND, str(exc))
        except PermissionError as exc:
            self._send_error_json(HTTPStatus.FORBIDDEN, str(exc))
        except ValueError as exc:
            self._send_error_json(HTTPStatus.BAD_REQUEST, str(exc))
        except urllib.error.URLError as exc:
            self._send_error_json(HTTPStatus.BAD_GATEWAY, f"Upstream LLM request failed: {exc}")
        except Exception as exc:
            self._send_error_json(HTTPStatus.INTERNAL_SERVER_ERROR, str(exc))

    def do_DELETE(self) -> None:
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        qs = urllib.parse.parse_qs(parsed.query, keep_blank_values=True)
        try:
            if path == "/api/doc/annotations":
                file_id, file_path = resolve_pdf_file(self._qparam(qs, "file", "") or "")
                page = self._qint(qs, "page", 0)
                annot_id = (self._qparam(qs, "id", "") or "").strip()
                if not annot_id:
                    raise ValueError("Missing 'id' query parameter for DELETE")
                with self.state.doc_cache.acquire(file_id, file_path) as entry:
                    if page < 0 or page >= entry.page_count:
                        raise ValueError(f"Page {page} out of range [0, {entry.page_count - 1}]")
                deleted = self.state.annotations.delete(file_id, page, annot_id)
                merged = self._merged_annotations(file_id, file_path, page)
                self._send_json(HTTPStatus.OK, {"ok": deleted, "annotations": merged})
            else:
                self._send_error_json(HTTPStatus.NOT_FOUND, f"Unknown endpoint: {path}")
        except FileNotFoundError as exc:
            self._send_error_json(HTTPStatus.NOT_FOUND, str(exc))
        except PermissionError as exc:
            self._send_error_json(HTTPStatus.FORBIDDEN, str(exc))
        except ValueError as exc:
            self._send_error_json(HTTPStatus.BAD_REQUEST, str(exc))
        except Exception as exc:
            self._send_error_json(HTTPStatus.INTERNAL_SERVER_ERROR, str(exc))

    def _qparam(self, qs: Dict[str, List[str]], key: str, default: Optional[str] = None) -> Optional[str]:
        vals = qs.get(key)
        if not vals:
            return default
        return vals[0]

    def _qint(self, qs: Dict[str, List[str]], key: str, default: Optional[int] = None) -> int:
        raw = self._qparam(qs, key)
        if raw is None or raw == "":
            if default is None:
                raise ValueError(f"Missing integer parameter '{key}'")
            return default
        try:
            return int(raw)
        except ValueError as exc:
            raise ValueError(f"Invalid integer parameter '{key}': {raw}") from exc

    def _handle_stats(self) -> None:
        rss_bytes = 0
        try:
            if sys.platform == "win32":
                class PMC(ctypes.Structure):
                    _fields_ = [
                        ("cb", ctypes.c_uint32), ("PageFaultCount", ctypes.c_uint32),
                        ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
                        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t), ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                        ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t),
                    ]
                pmc = PMC()
                pmc.cb = ctypes.sizeof(PMC)
                h = ctypes.windll.kernel32.GetCurrentProcess()
                if ctypes.windll.psapi.GetProcessMemoryInfo(h, ctypes.byref(pmc), pmc.cb):
                    rss_bytes = int(pmc.WorkingSetSize)
            else:
                for line in Path("/proc/self/status").read_text().splitlines():
                    if line.startswith("VmRSS:"):
                        rss_bytes = int(line.split()[1]) * 1024
                        break
        except Exception:
            pass
        with self.state.tile_cache._lock:
            tile_bytes = self.state.tile_cache._total_bytes
            tile_entries = len(self.state.tile_cache._entries)
        with self.state.doc_cache._lock:
            open_docs = len(self.state.doc_cache._entries)
        with self.state.bm25_cache._lock:
            bm25_docs = len(self.state.bm25_cache._indices)
        self._send_json(HTTPStatus.OK, {
            "lowRamMode": LOW_RAM_MODE,
            "serverTileCacheBytes": tile_bytes,
            "serverTileCacheMaxBytes": self.state.tile_cache.max_bytes,
            "tileEntries": tile_entries,
            "openDocs": open_docs,
            "maxOpenDocs": MAX_OPEN_DOCS,
            "bm25Docs": bm25_docs,
            "maxBm25Docs": MAX_BM25_CACHE_DOCS,
            "processRssBytes": rss_bytes,
        })

    def _handle_files(self) -> None:
        self._send_json(HTTPStatus.OK, {"files": list_available_pdfs()})

    def _handle_upload(self, qs: Dict[str, List[str]]) -> None:
        raw_name = self._qparam(qs, "name", "")
        if not raw_name:
            raise ValueError("Missing ?name=<filename.pdf> query parameter")
        data = self._read_body(MAX_UPLOAD_BYTES)
        if not data:
            raise ValueError("Uploaded file is empty")
        if b"%PDF-" not in data[:1024]:
            raise ValueError("Uploaded file does not appear to be a valid PDF (%PDF- header missing)")

        safe_name = sanitize_upload_name(raw_name)
        dest = SAMPLES_DIR / safe_name
        tmp = SAMPLES_DIR / f".{safe_name}.{uuid.uuid4().hex[:8]}.tmp"
        tmp.write_bytes(data)
        os.replace(tmp, dest)

        file_id = f"samples/{safe_name}"
        self.state.doc_cache.invalidate(file_id)
        self.state.tile_cache.invalidate_file(file_id)
        self.state.bm25_cache.invalidate(file_id)

        self._send_json(
            HTTPStatus.OK,
            {
                "ok": True,
                "file": file_id,
                "id": file_id,
                "path": file_id,
                "name": safe_name,
                "size": len(data),
                "category": "Sample",
            },
        )

    def _handle_doc_info(self, qs: Dict[str, List[str]]) -> None:
        file_id, path = resolve_pdf_file(self._qparam(qs, "file", "") or "")
        version = self.state.engine.version()
        with self.state.doc_cache.acquire(file_id, path) as entry:
            with entry.lock:
                page_count = entry.page_count
                sample_n = min(page_count, 16)
                pages_sample = [self.state.engine.page_info(entry.doc_ptr, i) for i in range(sample_n)]
                outlines = self.state.engine.get_outlines(entry.doc_ptr, MAX_OUTLINES)
                open_ms = entry.open_ms

        self._send_json(
            HTTPStatus.OK,
            {
                "version": version,
                "file": file_id,
                "pageCount": page_count,
                "page_count": page_count,
                "page_base": 0,
                "pages_sample": pages_sample,
                "outlines": outlines,
                "openMs": round(open_ms, 2),
            },
        )

    def _handle_page_info(self, qs: Dict[str, List[str]]) -> None:
        file_id, path = resolve_pdf_file(self._qparam(qs, "file", "") or "")
        page = self._qint(qs, "page", 0)
        with self.state.doc_cache.acquire(file_id, path) as entry:
            with entry.lock:
                if page < 0 or page >= entry.page_count:
                    raise ValueError(f"Page {page} out of range [0, {entry.page_count - 1}]")
                info = self.state.engine.page_info(entry.doc_ptr, page)
        self._send_json(HTTPStatus.OK, info)

    def _handle_tile(self, qs: Dict[str, List[str]]) -> None:
        file_id, path = resolve_pdf_file(self._qparam(qs, "file", "") or "")
        page = self._qint(qs, "page", 0)
        w = max(1, min(4096, self._qint(qs, "w", 800)))
        h = max(1, min(4096, self._qint(qs, "h", 1000)))

        v_raw = [self._qparam(qs, k, "") for k in ("vx0", "vy0", "vx1", "vy1")]
        use_viewport = all(v is not None and v != "" for v in v_raw)
        if use_viewport:
            try:
                vx0, vy0, vx1, vy1 = (float(v) for v in v_raw)  # type: ignore[arg-type]
            except ValueError as exc:
                raise ValueError("Invalid viewport coordinates") from exc
            if not (math.isfinite(vx0) and math.isfinite(vy0) and math.isfinite(vx1) and math.isfinite(vy1)):
                raise ValueError("Non-finite viewport coordinates")
            if vx1 <= vx0 or vy1 <= vy0:
                raise ValueError("Viewport requires vx1 > vx0 and vy1 > vy0")
        else:
            vx0, vy0, vx1, vy1 = 0.0, 0.0, 1.0, 1.0

        st = path.stat()
        key: TileKey = (
            file_id,
            st.st_mtime_ns,
            page,
            w,
            h,
            use_viewport,
            vx0,
            vy0,
            vx1,
            vy1,
        )
        version = self.state.engine.version()

        cached = self.state.tile_cache.get(key)
        if cached is not None:
            img_bytes, _ = cached
            self._send_bytes(
                HTTPStatus.OK,
                img_bytes,
                "image/jpeg",
                {
                    "X-Render-Ms": "0.00",
                    "X-Engine-Version": version,
                    "X-Cache": "HIT",
                    "Cache-Control": "no-store",
                },
            )
            return

        t0 = time.perf_counter()
        with self.state.doc_cache.acquire(file_id, path) as entry:
            with entry.lock:
                if self._client_disconnected():
                    return
                if page < 0 or page >= entry.page_count:
                    raise ValueError(f"Page {page} out of range [0, {entry.page_count - 1}]")
                rgba = self.state.engine.render_page_rgba(
                    entry.doc_ptr, page, w, h, use_viewport, vx0, vy0, vx1, vy1
                )
        # Encode JPEG outside entry.lock so multi-page requests run in parallel
        img_bytes = self.state.engine.encode_rgba_jpeg(rgba, w, h)
        render_ms = (time.perf_counter() - t0) * 1000.0
        # Only cache genuinely expensive tiles (>= 35 ms); fast pages render live with 0 cache
        if render_ms >= 35.0:
            self.state.tile_cache.put(key, img_bytes, render_ms)

        self._send_bytes(
            HTTPStatus.OK,
            img_bytes,
            "image/jpeg",
            {
                "X-Render-Ms": f"{render_ms:.2f}",
                "X-Engine-Version": version,
                "X-Cache": "MISS",
                "Cache-Control": "no-store",
            },
        )

    def _handle_text(self, qs: Dict[str, List[str]]) -> None:
        file_id, path = resolve_pdf_file(self._qparam(qs, "file", "") or "")
        page = self._qint(qs, "page", 0)
        with self.state.doc_cache.acquire(file_id, path) as entry:
            with entry.lock:
                if page < 0 or page >= entry.page_count:
                    raise ValueError(f"Page {page} out of range [0, {entry.page_count - 1}]")
                spans = self.state.engine.extract_text(entry.doc_ptr, page)
        self._send_json(HTTPStatus.OK, spans)

    def _handle_search(self, qs: Dict[str, List[str]]) -> None:
        file_id, path = resolve_pdf_file(self._qparam(qs, "file", "") or "")
        query = (self._qparam(qs, "q", "") or "").strip()
        max_hits = max(1, min(500, self._qint(qs, "max", 50)))
        if not query:
            self._send_json(HTTPStatus.OK, {"hits": [], "elapsedMs": 0.0})
            return

        t0 = time.perf_counter()
        with self.state.doc_cache.acquire(file_id, path) as entry:
            with entry.lock:
                hits = self.state.engine.search_text(entry.doc_ptr, query, max_hits)
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        self._send_json(HTTPStatus.OK, {"hits": hits, "elapsedMs": round(elapsed_ms, 2)})

    def _merged_annotations(self, file_id: str, path: Path, page: int) -> List[Dict[str, Any]]:
        with self.state.doc_cache.acquire(file_id, path) as entry:
            with entry.lock:
                if page < 0 or page >= entry.page_count:
                    raise ValueError(f"Page {page} out of range [0, {entry.page_count - 1}]")
                native = self.state.engine.get_annotations(entry.doc_ptr, page)
        user = self.state.annotations.get_for_page(file_id, page)
        return native + user

    def _handle_get_annotations(self, qs: Dict[str, List[str]]) -> None:
        file_id, path = resolve_pdf_file(self._qparam(qs, "file", "") or "")
        page = self._qint(qs, "page", 0)
        merged = self._merged_annotations(file_id, path, page)
        self._send_json(HTTPStatus.OK, {"file": file_id, "page": page, "annotations": merged})

    def _handle_post_annotations(self) -> None:
        body = self._read_json_body()
        file_id, path = resolve_pdf_file(str(body.get("file") or ""))
        try:
            page = int(body.get("page", 0))
        except (TypeError, ValueError) as exc:
            raise ValueError("Invalid page number") from exc

        with self.state.doc_cache.acquire(file_id, path) as entry:
            if page < 0 or page >= entry.page_count:
                raise ValueError(f"Page {page} out of range [0, {entry.page_count - 1}]")

        action = str(body.get("action") or "add").lower()
        if action == "delete":
            annot_id = str(body.get("id") or "")
            if not annot_id:
                raise ValueError("Missing annotation 'id' for delete")
            deleted = self.state.annotations.delete(file_id, page, annot_id)
            merged = self._merged_annotations(file_id, path, page)
            self._send_json(HTTPStatus.OK, {"ok": deleted, "annotations": merged})
            return

        created = self.state.annotations.add(file_id, page, body)
        merged = self._merged_annotations(file_id, path, page)
        self._send_json(
            HTTPStatus.OK,
            {"ok": True, "id": created["id"], "annotation": created, "annotations": merged},
        )

    def _handle_smart_ask(self) -> None:
        t0 = time.perf_counter()
        body = self._read_json_body()
        file_id, path = resolve_pdf_file(str(body.get("file") or ""))
        try:
            page = int(body.get("page", 0))
        except (TypeError, ValueError) as exc:
            raise ValueError("Invalid page number") from exc
        question = str(body.get("question") or "").strip()
        if not question:
            raise ValueError("Question cannot be empty")

        region = body.get("region")
        api_key = str(body.get("apiKey") or "").strip()
        api_base = str(body.get("apiBase") or "").strip()
        byok_model = str(body.get("model") or "").strip()

        activity: List[str] = []

        with self.state.doc_cache.acquire(file_id, path) as entry:
            total_pages = entry.page_count
            if page < 0 or page >= total_pages:
                raise ValueError(f"Page {page} out of range [0, {total_pages - 1}]")

        index, cached_spans = self.state.bm25_cache.get_or_build(file_id, path, page)
        cur_spans = cached_spans.get(page)
        if cur_spans is None:
            with self.state.doc_cache.acquire(file_id, path) as entry:
                with entry.lock:
                    cur_spans = self.state.engine.extract_text(entry.doc_ptr, page)

        region_text = str(body.get("selectedText") or "").strip()
        has_region = bool(region_text)
        if has_region:
            activity.append(f"Attached selected passage on p. {page + 1}")
        elif isinstance(region, dict):
            rx0 = ry0 = rx1 = ry1 = 0.0
            got_box = False
            if all(k in region for k in ("x0", "y0", "x1", "y1")):
                rx0, ry0, rx1, ry1 = float(region["x0"]), float(region["y0"]), float(region["x1"]), float(region["y1"])
                got_box = True
            elif all(k in region for k in ("vx0", "vy0", "vx1", "vy1")):
                rx0, ry0, rx1, ry1 = float(region["vx0"]), float(region["vy0"]), float(region["vx1"]), float(region["vy1"])
                got_box = True
            if got_box and rx1 > rx0 and ry1 > ry0:
                has_region = True
                reg_spans = [
                    sp for sp in cur_spans
                    if sp["x1"] >= rx0 and sp["x0"] <= rx1 and sp["y1"] >= ry0 and sp["y0"] <= ry1
                ]
                region_text = " ".join(spans_to_lines(reg_spans))
                activity.append(f"Extracted selected region on p. {page + 1} ({len(reg_spans)} spans)")

        if not has_region:
            activity.append(f"Extracting current page context (p. {page + 1})")

        current_page_text = " ".join(spans_to_lines(cur_spans))
        keywords = extract_keywords(question)
        if region_text:
            reg_kws = extract_keywords(region_text)[:6]
            search_tokens = keywords + [k for k in reg_kws if k not in keywords]
        else:
            search_tokens = keywords if keywords else tokenize(question)

        kw_display = ", ".join(search_tokens[:5]) if search_tokens else question[:40]
        activity.append(f'Searching document for "{kw_display}"')

        top_passages = index.search(
            search_tokens,
            top_k=5,
            current_page=page,
            local_boost=1.35 if has_region else 1.25,
        )
        activity.append(f"Ranked top {len(top_passages)} passages across {index.indexed_pages} pages")

        passages_meta: List[Dict[str, Any]] = []
        if api_key:
            model_name = byok_model or "gpt-4o-mini"
            answer, citations = call_byok_llm(
                api_key, api_base, model_name, question, page, region_text, top_passages
            )
            passages_meta = [
                {"page": ch["page_idx"] + 1, "snippet": _polish_passage_text(ch["text"])[:180]}
                for _, ch in top_passages
            ]
        else:
            model_name = "BestPDF Local RAG"
            answer, citations, passages_meta = synthesize_local_answer(
                question, search_tokens, page, region_text, current_page_text, top_passages
            )

        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        self._send_json(
            HTTPStatus.OK,
            {
                "answer": answer,
                "citations": citations,
                "passages": passages_meta,
                "activity": activity,
                "steps": activity,
                "model": model_name,
                "elapsedMs": round(elapsed_ms, 2),
                "latency_ms": round(elapsed_ms, 2),
            },
        )


class BestPDFHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, server_address: Tuple[str, int], app_state: AppState) -> None:
        self.app_state = app_state
        super().__init__(server_address, BestPDFHandler)


def main() -> None:
    parser = argparse.ArgumentParser(description="BestPDF Interactive Reader Server")
    parser.add_argument("--host", default=os.environ.get("HOST", "0.0.0.0"), help="Bind host (default 0.0.0.0)")
    parser.add_argument("--port", type=int, default=int(os.environ.get("PORT", "8080")), help="Bind port (default 8080)")
    parser.add_argument("--lib", default=str(DEFAULT_LIB_PATH), help="Path to libbestpdf.so")
    args = parser.parse_args()

    state = AppState(Path(args.lib))
    try:
        ver = state.engine.version()
        print(f"Loaded BestPDF engine v{ver} from {state.engine.lib_path}", flush=True)
    except Exception as exc:
        print(f"Warning: libbestpdf.so not loaded at startup ({exc}); will retry on first engine call.", flush=True)

    server = BestPDFHTTPServer((args.host, args.port), state)
    print(f"BestPDF server listening on http://{args.host}:{args.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down BestPDF server...", flush=True)
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
