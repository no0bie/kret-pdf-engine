#!/usr/bin/env python3
"""Correctness and speed tests for the embedded CID-keyed CFF/OTF renderer.

Covers src/bp_embedded.c and src/bp_embedded.h:
  * CID-keyed CFF/OTF faces (raw CIDFontType0C or OpenType-wrapped): the gid
    argument of bp_embedded_draw() is a CID and must be mapped to the glyph
    through FreeType, independently of whether CID == glyph index.
  * TrueType and name-keyed CFF keep plain glyph-index semantics; code/Unicode
    lookup paths and out-of-range arguments are unchanged.
  * The bounded, reusable glyph outline cache: hits, tolerance refines on
    zoom-in, reuse on zoom-out, LRU/byte eviction, oversize rejection, blank
    glyph caching, stats invariants, and pixel equality under every path.

The reference is an isolated build of the pinned 4bdb5cc sources when they are
available from git (extracted read-only with `git archive` / `git show`, no git
mutations): all files come from 4bdb5cc except bp_embedded.c / bp_embedded.h.
That historical reference is run on the true glyph indices computed here through
FreeType, the candidate on CIDs (or glyph indices for non-CID faces), and their
rendered surfaces must match byte for byte.

In a gitless archive (no git checkout at the test root, or commit 4bdb5cc not
available) the historical 4bdb5cc comparison is explicitly labelled unavailable:
the reference is then built from this archive's own src/include/third_party plus a
local uncached raw-glyph-index bp_embedded.c, every correctness and cache check
still runs against that local reference, and the lost historical pin is reported
as a skip rather than silently dropped or counted as a pass.

Run:  python3 tests/embedded_cff.py [--keep] [--no-bench] [--quick] [--reps N]
      [--e2e-lib PATH]   # optional public-API check against a full engine build
"""

from __future__ import annotations

import argparse
import ctypes
import ctypes.util
import io
import math
import os
import random
import shutil
import string
import struct
import subprocess
import sys
import tarfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Name used in check labels for the reference engine that renders glyph indices
# without a cache or CID remapping. Set by main() once the build mode is known:
# "4bdb5cc" when the pinned historical baseline is available, otherwise "local
# raw-glyph reference" (historical 4bdb5cc comparison explicitly unavailable).
REF_NAME = "4bdb5cc"

JP_TEXT = (
    "埋め込みフォントのテストです。PDFの描画速度を計測します。"
    "The quick brown fox jumps over the lazy dog 0123456789."
)
EN_TEXT = (
    "The quick brown fox jumps over the lazy dog. "
    "Embedded TrueType text rendering benchmark 0123456789."
)

# ----------------------------------------------------------------------------
# Font discovery
# ----------------------------------------------------------------------------

FONT_CANDIDATES = {
    "cid_cff": [
        "/opt/bambustudio-bin/resources/fonts/SourceHanSansJP-Normal.otf",
        "/opt/bambustudio-bin/resources/fonts/SourceHanSansJP-Bold.otf",
        "/usr/share/fonts/opentype/source-han-sans/SourceHanSansJP-Regular.otf",
        "/usr/share/fonts/source-han-sans/SourceHanSansJP-Regular.otf",
        "/usr/share/fonts/opentype/adobe-source-han-sans/SourceHanSansJP-Regular.otf",
        "/usr/share/fonts/opentype/source-han-serif/SourceHanSerifJP-Regular.otf",
    ],
    "cid_identity": [
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSerifCJK-Regular.ttc",
    ],
    "ttf": [
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    ],
    "cff": [
        "/usr/share/fonts/gsfonts/NimbusSans-Regular.otf",
        "/usr/share/fonts/opentype/urw-base35/NimbusSans-Regular.otf",
        "/usr/share/fonts/urw-base35/NimbusSans-Regular.otf",
    ],
}
FONT_KIND_EXPECT = {
    "cid_cff": "cid_non_identity",
    "cid_identity": "cid_identity",
    "ttf": "non_cid",
    "cff": "non_cid",
}

# ----------------------------------------------------------------------------
# Small helpers
# ----------------------------------------------------------------------------


class Suite:
    def __init__(self) -> None:
        self.passed = 0
        self.failed: list[str] = []
        self.skipped: list[tuple[str, str]] = []

    def section(self, title: str) -> None:
        print(f"\n== {title}")

    def check(self, cond, name: str, detail: str = "") -> bool:
        ok = bool(cond)
        if ok:
            self.passed += 1
            print(f"  ok   {name}" + (f"  [{detail}]" if detail else ""))
        else:
            self.failed.append(name)
            print(f"  FAIL {name}" + (f"  [{detail}]" if detail else ""))
        return ok

    def info(self, name: str, detail: str = "") -> None:
        print(f"  info {name}" + (f"  [{detail}]" if detail else ""))

    def skip(self, name: str, why: str) -> None:
        self.skipped.append((name, why))
        print(f"  skip {name}: {why}")


def diff_stats(a: bytes, b: bytes) -> tuple[int, int, int]:
    """(differing pixels, differing channels, max channel delta) for RGBA8."""
    if a == b:
        return 0, 0, 0
    pixels = channels = maxd = 0
    n = min(len(a), len(b))
    for i in range(0, n, 4):
        if a[i : i + 4] != b[i : i + 4]:
            pixels += 1
            for k in range(4):
                d = abs(a[i + k] - b[i + k])
                if d:
                    channels += 1
                    if d > maxd:
                        maxd = d
    return pixels, channels, maxd


def rss_kb() -> int:
    try:
        with open("/proc/self/status", "r", encoding="ascii") as fh:
            for line in fh:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


# ----------------------------------------------------------------------------
# FreeType reference binding (independent of the engine)
# ----------------------------------------------------------------------------


class _FaceHead(ctypes.Structure):
    _fields_ = [
        ("num_faces", ctypes.c_long),
        ("face_index", ctypes.c_long),
        ("face_flags", ctypes.c_long),
        ("style_flags", ctypes.c_long),
        ("num_glyphs", ctypes.c_long),
        ("family_name", ctypes.c_char_p),
    ]


class FreeTypeFace:
    """Face 0 of a font image opened straight through libfreetype.

    Supplies the reference CID map: FreeType only exposes glyph index -> CID
    (FT_Get_CID_From_Glyph_Index), so the inverse is collected here by walking
    every glyph index.
    """

    def __init__(self, path: Path) -> None:
        self.path = Path(path)
        self._load(self.path.read_bytes())

    @classmethod
    def from_bytes(cls, data: bytes, label: str = "<memory>") -> "FreeTypeFace":
        obj = cls.__new__(cls)
        obj.path = None
        obj._label = label
        obj._load(data)
        return obj

    def _load(self, data: bytes) -> None:
        self._data = data
        self._buf = ctypes.create_string_buffer(data, len(data))
        name = ctypes.util.find_library("freetype") or "libfreetype.so.6"
        ft = ctypes.CDLL(name)
        self.ft = ft
        ft.FT_Init_FreeType.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
        ft.FT_Init_FreeType.restype = ctypes.c_int
        ft.FT_New_Memory_Face.argtypes = [
            ctypes.c_void_p, ctypes.c_void_p, ctypes.c_long, ctypes.c_long,
            ctypes.POINTER(ctypes.c_void_p),
        ]
        ft.FT_New_Memory_Face.restype = ctypes.c_int
        ft.FT_Done_Face.argtypes = [ctypes.c_void_p]
        ft.FT_Done_Face.restype = ctypes.c_int
        ft.FT_Done_FreeType.argtypes = [ctypes.c_void_p]
        ft.FT_Done_FreeType.restype = ctypes.c_int
        ft.FT_Select_Charmap.argtypes = [ctypes.c_void_p, ctypes.c_uint]
        ft.FT_Select_Charmap.restype = ctypes.c_int
        ft.FT_Get_Char_Index.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        ft.FT_Get_Char_Index.restype = ctypes.c_uint
        ft.FT_Get_CID_Is_Internally_CID_Keyed.argtypes = [
            ctypes.c_void_p, ctypes.POINTER(ctypes.c_ubyte),
        ]
        ft.FT_Get_CID_Is_Internally_CID_Keyed.restype = ctypes.c_int
        ft.FT_Get_CID_From_Glyph_Index.argtypes = [
            ctypes.c_void_p, ctypes.c_uint, ctypes.POINTER(ctypes.c_uint),
        ]
        ft.FT_Get_CID_From_Glyph_Index.restype = ctypes.c_int

        self.lib = ctypes.c_void_p()
        self.face = ctypes.c_void_p()
        if ft.FT_Init_FreeType(ctypes.byref(self.lib)) != 0:
            raise RuntimeError("FT_Init_FreeType failed")
        err = ft.FT_New_Memory_Face(
            self.lib, ctypes.cast(self._buf, ctypes.c_void_p), len(data), 0,
            ctypes.byref(self.face),
        )
        if err != 0:
            ft.FT_Done_FreeType(self.lib)
            raise RuntimeError(f"FT_New_Memory_Face failed ({err}) for {self.path or getattr(self, '_label', '<memory>')}")
        # 'unic': selects the best Unicode charmap when one exists (deprecated
        # since 2.13 but still exported; failure is fine for CID fonts).
        ft.FT_Select_Charmap(self.face, 0x756E6963)
        head = ctypes.cast(self.face, ctypes.POINTER(_FaceHead)).contents
        self.num_glyphs = int(head.num_glyphs)
        self.family = (head.family_name or b"").decode("utf-8", "replace")
        is_cid = ctypes.c_ubyte(0)
        rc = ft.FT_Get_CID_Is_Internally_CID_Keyed(self.face, ctypes.byref(is_cid))
        self.is_cid = rc == 0 and is_cid.value != 0
        self.cid_of_gid: list[int] | None = None
        self.cid_to_gid: dict[int, int] = {}
        self.identity = False
        if self.is_cid:
            cids: list[int] = []
            ok = True
            for g in range(self.num_glyphs):
                c = ctypes.c_uint(0)
                if ft.FT_Get_CID_From_Glyph_Index(self.face, g, ctypes.byref(c)) != 0:
                    ok = False
                    break
                cids.append(int(c.value))
            if ok:
                self.cid_of_gid = cids
                for g, cid in enumerate(cids):
                    self.cid_to_gid.setdefault(cid, g)
                self.identity = all(cid == g for g, cid in enumerate(cids))
            else:
                self.is_cid = False
        self.non_identity = sum(1 for cid, g in self.cid_to_gid.items() if cid != g)

    def char_gid(self, cp: int) -> int:
        return int(self.ft.FT_Get_Char_Index(self.face, cp))

    def cid_for_char(self, ch: str) -> int | None:
        g = self.char_gid(ord(ch))
        if not g or not self.is_cid or self.cid_of_gid is None:
            return None
        return self.cid_of_gid[g]

    def gid_for_char(self, ch: str) -> int | None:
        g = self.char_gid(ord(ch))
        return g or None

    def close(self) -> None:
        if getattr(self, "face", None):
            self.ft.FT_Done_Face(self.face)
            self.face = None
        if getattr(self, "lib", None):
            self.ft.FT_Done_FreeType(self.lib)
            self.lib = None


def locate_fonts(suite: Suite, explicit: dict[str, str | None]):
    fonts: dict[str, Path] = {}
    ft_fonts: dict[str, FreeTypeFace] = {}
    for kind in ("cid_cff", "cid_identity", "ttf", "cff"):
        paths = []
        if explicit.get(kind):
            paths.append(explicit[kind])
        paths += FONT_CANDIDATES[kind]
        expect = FONT_KIND_EXPECT[kind]
        chosen = None
        ft = None
        seen = set()
        for p in paths:
            if not p or p in seen:
                continue
            seen.add(p)
            path = Path(p)
            if not path.is_file():
                continue
            try:
                cand = FreeTypeFace(path)
            except Exception:  # noqa: BLE001 - just try the next candidate
                continue
            if expect == "cid_non_identity":
                ok = cand.is_cid and not cand.identity and cand.non_identity > 100
            elif expect == "cid_identity":
                ok = cand.is_cid and cand.identity
            else:
                ok = not cand.is_cid
            if ok:
                chosen, ft = path, cand
                break
            cand.close()
        if chosen is None:
            suite.skip(f"fonts[{kind}]", f"no usable {expect} font found")
            continue
        fonts[kind] = chosen
        ft_fonts[kind] = ft
        extra = ""
        if ft.is_cid:
            extra = f" CID-keyed, identity={ft.identity}, non-identity CIDs={ft.non_identity}"
        suite.info(f"font {kind}: {chosen.name}", f"{ft.family}, {ft.num_glyphs} glyphs{extra}")
    return fonts, ft_fonts


# ----------------------------------------------------------------------------
# Isolated build: reference tree + candidate bp_embedded.c/h vs reference bp_embedded.c
# (reference = pinned 4bdb5cc via git when available, else local raw-glyph renderer)
# ----------------------------------------------------------------------------

# Used only when the pinned 4bdb5cc baseline cannot be extracted from git
# (gitless archive or a checkout without commit 4bdb5cc). It is independent of
# the candidate's CID mapping and cache code: an uncached renderer that treats
# gid >= 0 as a raw glyph index, compiled from this archive's own headers and
# common objects. It deliberately exports no CID/stats API symbols.
LOCAL_RAW_REF_C = r'''
/* Local uncached raw-glyph-index reference renderer for gitless archives.
 * Mirrors the historical 4bdb5cc bp_embedded.c contract: gid >= 0 is a raw
 * glyph index (no CID remap), no outline cache, no stats/CID API symbols. */
#include "bp_embedded.h"

#ifdef BP_HAVE_FREETYPE

#include <limits.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H

struct bp_embedded {
    FT_Library lib;
    FT_Face face;
    FT_CharMap unicode_cmap; /* Best Unicode charmap, or NULL if the face has none */
    FT_CharMap symbol_cmap;  /* Microsoft Symbol charmap, or NULL */
};

bp_embedded *bp_embedded_open(const uint8_t *data, size_t len) {
    if (!data || len == 0 || len > (size_t)LONG_MAX) return NULL;
    bp_embedded *f = (bp_embedded *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    if (FT_Init_FreeType(&f->lib) != 0) {
        free(f);
        return NULL;
    }
    if (FT_New_Memory_Face(f->lib, (const FT_Byte *)data, (FT_Long)len, 0, &f->face) != 0) {
        FT_Done_FreeType(f->lib);
        free(f);
        return NULL;
    }
    /* Prefer the Unicode charmap; otherwise keep FreeType's default choice. */
    if (FT_Select_Charmap(f->face, FT_ENCODING_UNICODE) == 0) f->unicode_cmap = f->face->charmap;
    for (FT_Int i = 0; i < f->face->num_charmaps; i++) {
        FT_CharMap cm = f->face->charmaps[i];
        if (cm && cm->encoding == FT_ENCODING_MS_SYMBOL) {
            f->symbol_cmap = cm;
            break;
        }
    }
    return f;
}

void bp_embedded_close(bp_embedded *f) {
    if (!f) return;
    if (f->face) FT_Done_Face(f->face);
    if (f->lib) FT_Done_FreeType(f->lib);
    free(f);
}

/* Simple-font code lookup: Unicode, then raw code, then symbolic (0xF000 + code). */
static FT_UInt embedded_lookup(bp_embedded *f, uint32_t unicode, unsigned code) {
    FT_Face face = f->face;
    FT_UInt gi = 0;
    if (f->unicode_cmap && unicode != 0 && unicode <= 0x10FFFFu) {
        if (face->charmap != f->unicode_cmap) FT_Set_Charmap(face, f->unicode_cmap);
        gi = FT_Get_Char_Index(face, (FT_ULong)unicode);
        if (gi) return gi;
    }
    if (code != 0) {
        gi = FT_Get_Char_Index(face, (FT_ULong)code);
        if (gi) return gi;
    }
    if (f->symbol_cmap && code <= 0xFFu) {
        if (face->charmap != f->symbol_cmap) FT_Set_Charmap(face, f->symbol_cmap);
        gi = FT_Get_Char_Index(face, 0xF000ul + (FT_ULong)code);
    }
    return gi;
}

typedef struct emb_outline_ctx {
    bp_path *path;
    double flat; /* cubic flatness tolerance in font units */
} emb_outline_ctx;

static int emb_move_to(const FT_Vector *to, void *user) {
    const emb_outline_ctx *c = (const emb_outline_ctx *)user;
    bp_path_move(c->path, (double)to->x, (double)to->y);
    return 0;
}

static int emb_line_to(const FT_Vector *to, void *user) {
    const emb_outline_ctx *c = (const emb_outline_ctx *)user;
    bp_path_line(c->path, (double)to->x, (double)to->y);
    return 0;
}

static int emb_conic_to(const FT_Vector *control, const FT_Vector *to, void *user) {
    const emb_outline_ctx *c = (const emb_outline_ctx *)user;
    bp_path *p = c->path;
    double tx = (double)to->x, ty = (double)to->y;
    if (!p->has_cur || p->sub_len == 0) {
        bp_path_move(p, tx, ty);
        return 0;
    }
    /* Exact quadratic -> cubic elevation, as in the stb_truetype giant-glyph path. */
    double cx = (double)control->x, cy = (double)control->y;
    double x0 = p->cur_x, y0 = p->cur_y;
    bp_path_cubic(p,
                  x0 + (2.0 / 3.0) * (cx - x0), y0 + (2.0 / 3.0) * (cy - y0),
                  tx + (2.0 / 3.0) * (cx - tx), ty + (2.0 / 3.0) * (cy - ty),
                  tx, ty, c->flat);
    return 0;
}

static int emb_cubic_to(const FT_Vector *c1, const FT_Vector *c2, const FT_Vector *to, void *user) {
    const emb_outline_ctx *c = (const emb_outline_ctx *)user;
    bp_path *p = c->path;
    double tx = (double)to->x, ty = (double)to->y;
    if (!p->has_cur || p->sub_len == 0) {
        bp_path_move(p, tx, ty);
        return 0;
    }
    bp_path_cubic(p, (double)c1->x, (double)c1->y,
                  (double)c2->x, (double)c2->y, tx, ty, c->flat);
    return 0;
}

bool bp_embedded_draw(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                      bp_mat em_to_dev, float r, float g, float b, float a,
                      bp_blend_mode bm, const uint8_t *clip, bp_surface *surf) {
    if (!f || !f->face || !surf || surf->w <= 0 || surf->h <= 0) return false;
    FT_Face face = f->face;

    FT_UInt gi;
    if (gid < 0) {
        gi = embedded_lookup(f, unicode, code);
        if (gi == 0) return false;
    } else {
        if ((FT_UInt)gid >= (FT_UInt)face->num_glyphs) return false;
        gi = (FT_UInt)gid;
    }

    /* Unscaled, unhinted outline in integer font units; the matrix does all scaling. */
    if (FT_Load_Glyph(face, gi, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) != 0)
        return false;
    if (face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) return false;
    FT_Outline *ol = &face->glyph->outline;
    if (ol->n_contours <= 0 || ol->n_points <= 0) return true; /* blank glyph, e.g. space */

    double upem = face->units_per_EM ? (double)face->units_per_EM : 1000.0;
    /* Font units -> em -> device. Vertices stay unscaled for the rasterizer. */
    bp_mat ctm = bp_mat_mul((bp_mat){1.0 / upem, 0.0, 0.0, 1.0 / upem, 0.0, 0.0}, em_to_dev);
    double dev_scale = bp_mat_scale(ctm); /* device units per font unit */
    double flat = (dev_scale > 1e-9) ? 0.25 / dev_scale : 0.25; /* ~0.25 px in font units */
    if (flat < 1e-3) flat = 1e-3;

    bp_path path;
    bp_path_init(&path);
    emb_outline_ctx ctx = {&path, flat};
    FT_Outline_Funcs funcs;
    funcs.move_to = emb_move_to;
    funcs.line_to = emb_line_to;
    funcs.conic_to = emb_conic_to;
    funcs.cubic_to = emb_cubic_to;
    funcs.shift = 0;
    funcs.delta = 0;
    int err = FT_Outline_Decompose(ol, &funcs, &ctx);
    bool ok = (err == 0);
    if (ok && path.sub_len > 0 && path.pt_len > 0)
        bp_rast_fill_path(&path, ctm, false, r, g, b, a, bm, clip, surf, 1);
    bp_path_free(&path);
    return ok;
}

#else /* !BP_HAVE_FREETYPE */

bp_embedded *bp_embedded_open(const uint8_t *data, size_t len) {
    (void)data;
    (void)len;
    return NULL;
}

void bp_embedded_close(bp_embedded *f) {
    (void)f;
}

bool bp_embedded_draw(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                      bp_mat em_to_dev, float r, float g, float b, float a,
                      bp_blend_mode bm, const uint8_t *clip, bp_surface *surf) {
    (void)f; (void)gid; (void)unicode; (void)code; (void)em_to_dev;
    (void)r; (void)g; (void)b; (void)a; (void)bm; (void)clip; (void)surf;
    return false;
}

#endif /* BP_HAVE_FREETYPE */
'''


def pkg_flag(args: list[str], fallback: list[str]) -> list[str]:
    try:
        out = subprocess.run(
            ["pkg-config", *args, "freetype2"], capture_output=True, text=True, check=True,
        ).stdout.strip()
        return out.split() if out else list(fallback)
    except Exception:  # noqa: BLE001
        return list(fallback)


class IsolatedBuild:
    def __init__(self, root: Path, work: Path) -> None:
        self.root = root
        self.work = work
        self.tree = work / "tree"
        self.obj = work / "obj"
        self.libs = work / "libs"
        self.ft_cflags = pkg_flag(["--cflags"], ["-I/usr/include/freetype2"])
        self.ft_libs = pkg_flag(["--libs"], ["-lfreetype"])
        # True when the reference really is the pinned 4bdb5cc baseline from git;
        # False in a gitless archive, where the local raw-glyph reference is used
        # and the historical comparison is explicitly labelled unavailable.
        self.historical = False
        self.fallback_reason = ""

    def _inc(self) -> list[str]:
        return [
            "-I", str(self.tree / "include"),
            "-I", str(self.tree / "src"),
            "-I", str(self.tree / "third_party"),
        ]

    def _run(self, cmd: list[str], what: str) -> subprocess.CompletedProcess:
        proc = subprocess.run(cmd, capture_output=True, text=True)
        if proc.returncode != 0:
            raise RuntimeError(
                f"{what} failed ({proc.returncode}):\n  {' '.join(cmd)}\n{proc.stderr.strip()}"
            )
        return proc

    def _compile_cmd(self, src: Path, out: Path, extra: list[str]) -> list[str]:
        return [
            os.environ.get("CC", "cc"), "-std=c11", "-O3", "-march=native",
            "-ffast-math", "-fno-finite-math-only", "-fPIC", "-Wall", "-Wextra",
            *self._inc(), *self.ft_cflags, *extra, "-c", str(src), "-o", str(out),
        ]

    def _historical_sources(self) -> tuple[bytes, bytes] | None:
        """Pinned 4bdb5cc baseline from git, or None when it is unavailable.

        Uses read-only git calls only (`rev-parse`, `cat-file`, `archive`,
        `show`); never mutates a repository. A directory that merely sits inside
        some parent repository is not treated as a checkout of this tree, so an
        archive unpacked under a git working tree still takes the local path.
        """
        root = self.root.resolve()
        try:
            top = subprocess.run(
                ["git", "-C", str(self.root), "rev-parse", "--show-toplevel"],
                capture_output=True, text=True,
            )
            if top.returncode != 0 or not top.stdout.strip() or Path(top.stdout.strip()).resolve() != root:
                self.fallback_reason = "not a git checkout root"
                return None
            probe = subprocess.run(
                ["git", "-C", str(self.root), "cat-file", "-e", "4bdb5cc^{commit}"],
                capture_output=True, text=True,
            )
            if probe.returncode != 0:
                self.fallback_reason = "git checkout has no commit 4bdb5cc"
                return None
            arch = subprocess.run(
                ["git", "-C", str(self.root), "archive", "4bdb5cc", "src", "include", "third_party"],
                capture_output=True, check=True,
            ).stdout
            head_src = subprocess.run(
                ["git", "-C", str(self.root), "show", "4bdb5cc:src/bp_embedded.c"],
                capture_output=True, check=True,
            ).stdout
        except (OSError, subprocess.CalledProcessError) as exc:
            self.fallback_reason = f"git baseline extraction failed: {exc}"
            return None
        return arch, head_src

    def prepare_tree(self) -> None:
        """Reference tree with the candidate bp_embedded.{c,h} laid over it.

        Historical mode: 4bdb5cc src/include/third_party, its own bp_embedded.c
        saved as head_bp_embedded.c, then the candidate files copied in. Gitless
        fallback: this archive's own src/include/third_party and candidate files,
        with LOCAL_RAW_REF_C as head_bp_embedded.c instead of the historical one.
        """
        hist = self._historical_sources()
        if hist is not None:
            arch, head_src = hist
            self.tree.mkdir(parents=True)
            with tarfile.open(fileobj=io.BytesIO(arch)) as tf:
                if hasattr(tarfile, "data_filter"):
                    tf.extractall(self.tree, filter="data")
                else:
                    tf.extractall(self.tree)
            self.historical = True
            self.fallback_reason = ""
        else:
            self.historical = False
            self.tree.mkdir(parents=True)
            for sub in ("src", "include", "third_party"):
                src_dir = self.root / sub
                if not src_dir.is_dir():
                    raise RuntimeError(
                        f"gitless archive is missing {sub}/; cannot build the local raw-glyph reference"
                    )
                shutil.copytree(src_dir, self.tree / sub)
            head_src = LOCAL_RAW_REF_C.encode("utf-8")
        (self.tree / "src" / "head_bp_embedded.c").write_bytes(head_src)
        shutil.copyfile(self.root / "src" / "bp_embedded.h", self.tree / "src" / "bp_embedded.h")
        shutil.copyfile(self.root / "src" / "bp_embedded.c", self.tree / "src" / "bp_embedded.c")

    def build(self, jobs: int) -> dict:
        self.prepare_tree()
        for d in ("common", "base", "new", "slots", "tiny", "stub"):
            (self.obj / d).mkdir(parents=True, exist_ok=True)
        self.libs.mkdir(parents=True, exist_ok=True)

        tasks: list[tuple[str, list[str]]] = []
        if self.historical:
            # Historical mode keeps the original full 4bdb5cc tree build.
            common_srcs = sorted(
                p for p in (self.tree / "src").glob("*.c")
                if p.name not in ("bp_embedded.c", "head_bp_embedded.c")
            )
        else:
            # Candidate and local reference only call bp_path_* and
            # bp_rast_fill_path from bp_rast.c, which dispatches its raster
            # tasks through the worker pool in bp_pool.c. Building just those
            # archive sources keeps a gitless run independent of unrelated
            # modules in the same archive (whose files may be work in progress).
            raster = self.tree / "src" / "bp_rast.c"
            if not raster.is_file():
                raise RuntimeError("gitless archive is missing src/bp_rast.c; cannot build the local reference")
            common_srcs = [raster]
            pool = self.tree / "src" / "bp_pool.c"
            if pool.is_file():
                common_srcs.append(pool)
        for src in common_srcs:
            out = self.obj / "common" / (src.stem + ".o")
            tasks.append((src.stem, self._compile_cmd(src, out, ["-DBP_HAVE_FREETYPE"])))
        emb_c = self.tree / "src" / "bp_embedded.c"
        tasks.append(("embedded-new", self._compile_cmd(
            emb_c, self.obj / "new" / "bp_embedded.o", ["-DBP_HAVE_FREETYPE"])))
        tasks.append(("embedded-head", self._compile_cmd(
            self.tree / "src" / "head_bp_embedded.c", self.obj / "base" / "bp_embedded.o",
            ["-DBP_HAVE_FREETYPE"])))
        # Small-cache variants for eviction / oversize tests (entry-cap bound:
        # 2 sets x 2 ways = 4 entries; byte bounds 16 KiB and 4 KiB).
        tasks.append(("embedded-slots", self._compile_cmd(
            emb_c, self.obj / "slots" / "bp_embedded.o",
            ["-DBP_HAVE_FREETYPE", "-DBP_EMBEDDED_CACHE_SETS=2",
             "-DBP_EMBEDDED_CACHE_WAYS=2", "-DBP_EMBEDDED_CACHE_MAX_BYTES=16384"])))
        tasks.append(("embedded-tiny", self._compile_cmd(
            emb_c, self.obj / "tiny" / "bp_embedded.o",
            ["-DBP_HAVE_FREETYPE", "-DBP_EMBEDDED_CACHE_SETS=2",
             "-DBP_EMBEDDED_CACHE_WAYS=2", "-DBP_EMBEDDED_CACHE_MAX_BYTES=4096"])))
        # Stub build: same source without BP_HAVE_FREETYPE.
        tasks.append(("embedded-stub", self._compile_cmd(
            self.root / "src" / "bp_embedded.c", self.obj / "stub" / "bp_embedded.o", [])))

        results: dict[str, subprocess.CompletedProcess | Exception] = {}
        with ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
            futs = [(name, pool.submit(self._run, cmd, name)) for name, cmd in tasks]
            for name, fut in futs:
                try:
                    results[name] = fut.result()
                except Exception as exc:  # noqa: BLE001
                    results[name] = exc
        errors = [f"{n}: {r}" for n, r in results.items() if isinstance(r, Exception)]
        if errors:
            raise RuntimeError("compilation failed:\n" + "\n".join(errors))

        warnings = {}
        for name in ("embedded-new", "embedded-head", "embedded-slots", "embedded-tiny", "embedded-stub"):
            res = results.get(name)
            warnings[name] = res.stderr.strip() if isinstance(res, subprocess.CompletedProcess) else ""

        common_objs = sorted(str(p) for p in (self.obj / "common").glob("*.o"))
        link_libs = [*self.ft_libs, "-lz", "-lm", "-lpthread"]

        def link(obj_dir: str, out_name: str, extra_objs: list[str] | None = None) -> str:
            out = self.libs / out_name
            objs = common_objs + (extra_objs if extra_objs is not None else
                                  [str(self.obj / obj_dir / "bp_embedded.o")])
            self._run(
                [os.environ.get("CC", "cc"), "-shared", "-Wl,-Bsymbolic", *objs, "-o", str(out), *link_libs],
                f"link {out_name}",
            )
            return str(out)

        libs = {
            "base": link("base", "libkret_base.so"),
            "new": link("new", "libkret_new.so"),
            "slots": link("slots", "libkret_slots.so"),
            "tiny": link("tiny", "libkret_tiny.so"),
        }
        # Stub shared library: only bp_embedded.o, no FreeType dependency.
        stub_out = str(self.libs / "libkret_stub.so")
        self._run(
            [os.environ.get("CC", "cc"), "-shared", str(self.obj / "stub" / "bp_embedded.o"),
             "-o", stub_out, "-lm"],
            "link stub",
        )
        libs["stub"] = stub_out

        bench_src = self.work / "bench.c"
        bench_src.write_text(BENCH_C, encoding="utf-8")
        bench_out = self.work / "bench"
        self._run(
            [os.environ.get("CC", "cc"), "-std=c11", "-O2", *self._inc(), *self.ft_cflags,
             str(bench_src), "-o", str(bench_out), *self.ft_libs, "-ldl", "-lm"],
            "compile bench",
        )
        libs["bench"] = str(bench_out)
        libs["warnings"] = warnings
        return libs


# ----------------------------------------------------------------------------
# Engine binding (ctypes) for correctness tests
# ----------------------------------------------------------------------------


class Mat(ctypes.Structure):
    _fields_ = [(n, ctypes.c_double) for n in "abcdef"]


class Surface(ctypes.Structure):
    _fields_ = [
        ("w", ctypes.c_int),
        ("h", ctypes.c_int),
        ("rgba", ctypes.c_void_p),
        ("premul", ctypes.c_bool),
        ("rgba8_direct", ctypes.POINTER(ctypes.c_uint8)),
        ("rgba16", ctypes.c_void_p),
        ("translucent_strokes", ctypes.c_int),
        ("all_opaque", ctypes.c_bool),
        ("sbatch", ctypes.c_void_p),
        ("sbatch_threads", ctypes.c_int),
        ("pending_bg_px", ctypes.c_uint32),
        ("pending_bg_threads", ctypes.c_int),
        ("pending_bg", ctypes.c_bool),
    ]


class CacheStats(ctypes.Structure):
    _fields_ = [
        ("hits", ctypes.c_uint64),
        ("misses", ctypes.c_uint64),
        ("refines", ctypes.c_uint64),
        ("evictions", ctypes.c_uint64),
        ("entries", ctypes.c_size_t),
        ("bytes", ctypes.c_size_t),
        ("max_entries", ctypes.c_size_t),
        ("max_bytes", ctypes.c_size_t),
    ]


class Canvas:
    def __init__(self, w: int, h: int, fill: int = 255) -> None:
        self.w, self.h = int(w), int(h)
        self.size = self.w * self.h * 4
        self.buf = (ctypes.c_uint8 * self.size)()
        self.surf = Surface()
        self.surf.w = self.w
        self.surf.h = self.h
        self.surf.rgba = None
        self.surf.premul = False
        self.surf.rgba8_direct = ctypes.cast(self.buf, ctypes.POINTER(ctypes.c_uint8))
        self.surf.rgba16 = None
        self.surf.translucent_strokes = 0
        self.surf.all_opaque = False
        self.surf.sbatch = None
        self.surf.sbatch_threads = 0
        self.surf.pending_bg_px = 0
        self.surf.pending_bg_threads = 0
        self.surf.pending_bg = False
        self.clear(fill)

    def clear(self, value: int = 255) -> None:
        ctypes.memset(self.buf, value, self.size)

    def data(self) -> bytes:
        return ctypes.string_at(self.buf, self.size)

    def is_white(self) -> bool:
        return self.data() == b"\xff" * self.size


class Engine:
    def __init__(self, path: str) -> None:
        self.path = str(path)
        self.lib = ctypes.CDLL(self.path, mode=getattr(ctypes, "RTLD_LOCAL", 0))
        self.lib.bp_embedded_open.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        self.lib.bp_embedded_open.restype = ctypes.c_void_p
        self.lib.bp_embedded_close.argtypes = [ctypes.c_void_p]
        self.lib.bp_embedded_close.restype = None
        self.lib.bp_embedded_draw.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_uint32, ctypes.c_uint, Mat,
            ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float,
            ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(Surface),
        ]
        self.lib.bp_embedded_draw.restype = ctypes.c_bool
        self.has_cid_api = hasattr(self.lib, "bp_embedded_is_cid_keyed")
        if self.has_cid_api:
            self.lib.bp_embedded_is_cid_keyed.argtypes = [ctypes.c_void_p]
            self.lib.bp_embedded_is_cid_keyed.restype = ctypes.c_bool
            self.lib.bp_embedded_cid_to_gid.argtypes = [
                ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32),
            ]
            self.lib.bp_embedded_cid_to_gid.restype = ctypes.c_bool
            self.lib.bp_embedded_get_stats.argtypes = [ctypes.c_void_p, ctypes.POINTER(CacheStats)]
            self.lib.bp_embedded_get_stats.restype = ctypes.c_bool

    def open(self, data: bytes) -> "Emb":
        return Emb(self, data)


_FONT_BUFS: dict[int, tuple] = {}


def _font_buf(data: bytes):
    """One alive ctypes buffer per font byte string; the engine reads it directly."""
    ent = _FONT_BUFS.get(id(data))
    if ent is not None and ent[0] is data:
        return ent[1]
    buf = ctypes.create_string_buffer(data, len(data))
    _FONT_BUFS[id(data)] = (data, buf)
    return buf


class Emb:
    def __init__(self, engine: Engine, data: bytes) -> None:
        self.engine = engine
        self._data = data
        self._buf = _font_buf(data)
        self.ptr = engine.lib.bp_embedded_open(ctypes.cast(self._buf, ctypes.c_void_p), len(data))

    def close(self) -> None:
        if self.ptr is not None:
            self.engine.lib.bp_embedded_close(self.ptr)
            self.ptr = None

    def draw(self, gid: int, canvas: Canvas, mat, unicode: int = 0, code: int = 0,
             color=(0.0, 0.0, 0.0, 1.0), bm: int = 0, clip: bytes | None = None) -> bool:
        r, g, b, a = color
        cb = ctypes.create_string_buffer(clip, len(clip)) if clip is not None else None
        clip_ptr = ctypes.cast(cb, ctypes.c_void_p) if cb is not None else None
        ok = self.engine.lib.bp_embedded_draw(
            self.ptr, int(gid), int(unicode), int(code), Mat(*[float(v) for v in mat]),
            float(r), float(g), float(b), float(a), int(bm), clip_ptr,
            ctypes.byref(canvas.surf),
        )
        return bool(ok)

    def stats(self) -> tuple[bool, CacheStats]:
        st = CacheStats()
        ok = bool(self.engine.lib.bp_embedded_get_stats(self.ptr, ctypes.byref(st)))
        return ok, st


def cid_to_gid(engine: Engine, ptr, cid: int) -> tuple[bool, int]:
    out = ctypes.c_uint32(0xFFFFFFFF)
    ok = bool(engine.lib.bp_embedded_cid_to_gid(ptr, int(cid), ctypes.byref(out)))
    return ok, int(out.value)


def is_cid_keyed(engine: Engine, ptr) -> bool:
    return bool(engine.lib.bp_embedded_is_cid_keyed(ptr))


def emb_set_of(gid: int, sets: int) -> int:
    """Mirror of emb_set_of() in bp_embedded.c (multiplicative hash, XOR fold)."""
    h = (int(gid) * 2654435761) & 0xFFFFFFFF
    h ^= h >> 15
    return h & (sets - 1)


def simulate_cache(keys, sets: int = 256, ways: int = 4) -> tuple[int, int, int, int]:
    """Python model of the C cache's set-associative LRU (miss/hit/evict/entries).

    Valid while every draw is a plain miss or tolerance hit (no refines) and the
    byte budget does not bind. Blank glyphs occupy a slot like any other entry.
    """
    from collections import deque
    lru = [deque() for _ in range(sets)]
    hits = misses = evictions = 0
    for k in keys:
        d = lru[emb_set_of(k, sets)]
        if k in d:
            d.remove(k)
            d.append(k)
            hits += 1
        else:
            misses += 1
            if len(d) >= ways:
                d.popleft()
                evictions += 1
            d.append(k)
    return hits, misses, evictions, sum(len(d) for d in lru)


def plain(size: float, x: float = 30.0, y: float | None = None):
    if y is None:
        y = 30.0 + size
    return (size, 0.0, 0.0, size, x, y)


def rot(size: float, deg: float = 27.0, x: float = 130.0, y: float = 70.0, shear: float = 0.0):
    th = math.radians(deg)
    ca, sa = math.cos(th), math.sin(th)
    return (
        size * ca, size * sa,
        size * (shear * ca - sa), size * (shear * sa + ca),
        x, y,
    )


# Glyph geometry cases: (name, canvas w, canvas h, em_to_dev).  Each case gets a
# fresh candidate instance so the first pass is uncached and the second pass is
# served from the cache at the identical tolerance.
GLYPH_CASES = [
    ("plain-32", 220, 180, plain(32.0, 40.0, 110.0)),
    ("fractional-13.7", 170, 130, plain(13.7, 24.3, 68.2)),
    ("rotated-24", 260, 240, rot(24.0, 27.0, 130.0, 70.0)),
    ("sheared-22", 300, 280, rot(22.0, 18.0, 130.0, 60.0, shear=0.35)),
    ("huge-300", 720, 480, plain(300.0, 70.0, 370.0)),
    ("tiny-4", 70, 50, plain(4.0, 12.5, 22.0)),
]


def em_px_of(mat) -> float:
    """Device size of one em, in pixels, for an em_to_dev matrix."""
    return 0.5 * (math.hypot(mat[0], mat[1]) + math.hypot(mat[2], mat[3]))


def legacy_flat_matches(mat) -> bool:
    """True when the candidate's flattening tolerance equals 4bdb5cc's fixed
    0.25 px.  Below an 8 px em the candidate tightens it to 1/32 em (see
    emb_flat_tol in bp_embedded.c) so tiny glyph curves keep their ink; only
    those tiny cases may legitimately differ from the 4bdb5cc baseline."""
    return em_px_of(mat) >= 8.0


def check_stats_invariants(suite: Suite, st: CacheStats, label: str,
                           resolved: int | None = None) -> None:
    suite.check(st.entries <= st.max_entries, f"cache entries within bound [{label}]",
                f"{st.entries} <= {st.max_entries}")
    suite.check(st.bytes <= st.max_bytes, f"cache bytes within bound [{label}]",
                f"{st.bytes} <= {st.max_bytes}")
    if resolved is not None:
        suite.check(st.hits + st.misses == resolved,
                    f"hits+misses equals resolved draws [{label}]",
                    f"{st.hits}+{st.misses} == {resolved}")
    suite.check(st.refines <= st.misses, f"refines <= misses [{label}]",
                f"{st.refines} <= {st.misses}")


# ----------------------------------------------------------------------------
# Sections
# ----------------------------------------------------------------------------


def sfnt_cff_table(data: bytes, face_index: int = 0) -> bytes:
    """Returns the raw 'CFF ' table bytes of an OpenType font or collection face.

    Feeding those bytes to bp_embedded_open() is the bare CIDFontType0C case
    (a CFF font program without an SFNT wrapper).
    """
    off0 = 0
    if data[:4] == b"ttcf":
        nfonts = struct.unpack(">I", data[8:12])[0]
        if face_index >= nfonts:
            raise ValueError("face index out of range")
        off0 = struct.unpack(">I", data[12 + 4 * face_index : 16 + 4 * face_index])[0]
    if data[off0 : off0 + 4] not in (b"OTTO", b"\x00\x01\x00\x00", b"true"):
        raise ValueError("not an SFNT font")
    num = struct.unpack(">H", data[off0 + 4 : off0 + 6])[0]
    for i in range(num):
        rec = data[off0 + 12 + 16 * i : off0 + 28 + 16 * i]
        tag, _chk, off, ln = struct.unpack(">4sIII", rec)
        if tag == b"CFF ":
            return data[off : off + ln]
    raise ValueError("no CFF table in the font")


def test_raw_cid_cff(s, fonts, ft, raw, new: Engine, base: Engine):
    s.section("Raw CIDFontType0C: bare CID-keyed CFF table (no SFNT wrapper)")
    if "cid_identity" not in raw:
        s.skip("raw CID CFF", "no CID font to extract a CFF table from")
        return
    try:
        cff = sfnt_cff_table(raw["cid_identity"])
        ft_raw = FreeTypeFace.from_bytes(cff, label="extracted CFF table")
    except Exception as exc:  # noqa: BLE001
        s.skip("raw CID CFF", f"cannot extract or open the CFF table: {exc}")
        return
    s.check(ft_raw.is_cid and ft_raw.identity and ft_raw.num_glyphs == ft["cid_identity"].num_glyphs,
            "bare CFF table is CID-keyed in FreeType with the same glyph count as the collection face",
            f"glyphs={ft_raw.num_glyphs} identity={ft_raw.identity}")
    emb = Emb(new, cff)
    base_emb = Emb(base, cff)
    s.check(bool(emb.ptr) and bool(base_emb.ptr), "bp_embedded_open accepts a bare CFF font program")
    if not (emb.ptr and base_emb.ptr):
        emb.close()
        base_emb.close()
        ft_raw.close()
        return
    s.check(bool(new.lib.bp_embedded_is_cid_keyed(emb.ptr)), "bare CID-keyed CFF: bp_embedded_is_cid_keyed() is true")
    n = ft_raw.num_glyphs
    bad = []
    for cid in (0, 1, 17, 1000, 12345, n - 1):
        out = ctypes.c_uint32(0)
        if not new.lib.bp_embedded_cid_to_gid(emb.ptr, cid, ctypes.byref(out)) or out.value != cid:
            bad.append(cid)
    if n < 0xFFFFFFFF and new.lib.bp_embedded_cid_to_gid(emb.ptr, n, None):
        bad.append(n)
    s.check(not bad, "bare CID-keyed CFF: cid_to_gid follows the identity charset and rejects CID == num_glyphs", f"bad={bad}")
    emb.close()
    base_emb.close()
    # draw by CID through the raw CFF equals 4bdb5cc drawing the glyph index
    sample = sorted({1, 10, 100, 500, 1000, 5000, 12345, max(1, n - 2)})
    for name, W, H, mat in (("plain-32", 220, 180, (32.0, 0.0, 0.0, 32.0, 40.0, 110.0)),
                            ("rotated-24", 260, 240, rot(24.0, 27.0, 130.0, 70.0))):
        cvn = Canvas(W, H)
        cvb = Canvas(W, H)
        e_emb = Emb(new, cff)
        b_emb = Emb(base, cff)
        mism = []
        for _pass in (1, 2):
            for gid in sample:
                cvn.clear(255)
                cvb.clear(255)
                okn = e_emb.draw(gid, cvn, mat)
                okb = b_emb.draw(gid, cvb, mat)
                if not (okn and okb and cvn.data() == cvb.data()):
                    mism.append(gid)
        exp = simulate_cache(sample * 2)
        ok, st = e_emb.stats()
        s.check(not mism and ok and (st.hits, st.misses, st.entries) == (exp[0], exp[1], exp[3]),
                f"bare CID CFF: draw(cid) matches {REF_NAME} draw(glyph index) and cache model [{name}]",
                f"{len(sample)} CIDs x2 passes; hits={st.hits if ok else '?'} misses={st.misses if ok else '?'}"
                + (f" bad={mism[:5]}" if mism else ""))
        e_emb.close()
        b_emb.close()
    ft_raw.close()


def test_cid_mapping(s, fonts, ft, libs, raw):
    s.section("CID-keyed CFF/OTF: FreeType reference and mapping API")
    if "cid_cff" not in fonts:
        s.skip("cid mapping", "no non-identity CID-keyed CFF font")
        return None, None
    ref = ft["cid_cff"]
    s.check(ref.is_cid and not ref.identity and ref.non_identity > 100,
            "reference font is CID-keyed with a non-identity charset",
            f"{ref.num_glyphs} glyphs, {len(ref.cid_to_gid)} CIDs, {ref.non_identity} with CID != gid")

    new = Engine(libs["new"])
    base = Engine(libs["base"])
    s.check(not hasattr(base.lib, "bp_embedded_is_cid_keyed"),
            f"{REF_NAME} baseline exposes no CID API (it treats gid as glyph index)")
    emb = Emb(new, raw["cid_cff"])
    if not s.check(emb.ptr is not None, "open CID CFF font with candidate"):
        return new, None
    s.check(is_cid_keyed(new, emb.ptr) is True,
            "bp_embedded_is_cid_keyed() is true for OpenType-wrapped CID-keyed CFF")

    # Every FreeType (gid -> cid) pair must come back as cid -> gid.
    bad = []
    for cid, gid in ref.cid_to_gid.items():
        ok, got = cid_to_gid(new, emb.ptr, cid)
        if not ok or got != gid:
            bad.append((cid, gid, ok, got))
    s.check(len(ref.cid_to_gid) > 1000 and not bad,
            "bp_embedded_cid_to_gid() matches the FreeType-derived charset for every CID",
            f"{len(ref.cid_to_gid)} CIDs" + (f", first bad {bad[:3]}" if bad else ""))

    ex_cid, ex_gid = next((c, g) for c, g in sorted(ref.cid_to_gid.items()) if c != g and g > 0)
    ok, got = cid_to_gid(new, emb.ptr, ex_cid)
    s.check(ok and got == ex_gid, "sample non-identity CID maps to its own glyph",
            f"CID {ex_cid} -> gid {ex_gid}")
    s.check(ex_cid != ex_gid and bool(new.lib.bp_embedded_cid_to_gid(emb.ptr, ex_cid, None)),
            "cid_to_gid existence check accepts NULL output pointer")
    s.check(cid_to_gid(new, emb.ptr, 0)[0] and cid_to_gid(new, emb.ptr, 0)[1] == 0,
            "CID 0 maps to glyph 0 (.notdef)")

    maxcid = max(ref.cid_to_gid)
    invalids = [c for c in (0xFFFF, 0x10000, maxcid + 1, 0x7FFFFFFF, 0xFFFFFFFF)
                if c not in ref.cid_to_gid]
    bad = [c for c in invalids if cid_to_gid(new, emb.ptr, c)[0]]
    s.check(invalids and not bad, "CIDs absent from the charset are rejected",
            f"tested {invalids}")

    # A glyph index that is not a CID must be rejected (proves CID semantics).
    gid_set = set(ref.cid_to_gid.values())
    missing_cid = next((g for g in range(1, ref.num_glyphs) if g not in gid_set), None)
    if missing_cid is not None:
        cv = Canvas(80, 80)
        ok = emb.draw(missing_cid, cv, plain(20.0, 10.0, 40.0))
        s.check(not ok and cv.is_white(),
                "gid argument is a CID: an existing glyph index absent from the charset is rejected",
                f"arg {missing_cid} (valid glyph index, not a CID)")
    emb.close()

    for kind in ("ttf", "cff"):
        if kind not in fonts:
            continue
        emb2 = Emb(new, raw[kind])
        s.check(emb2.ptr is not None and not is_cid_keyed(new, emb2.ptr),
                f"is_cid_keyed() is false for {kind} ({fonts[kind].name})")
        if emb2.ptr is not None:
            bad = [c for c in (0, 1, 34, 100, 65535) if cid_to_gid(new, emb2.ptr, c)[0]]
            s.check(not bad, f"cid_to_gid() rejects every CID on {kind}")
            emb2.close()
    return new, base


def test_cid_draw_equivalence(s, fonts, ft, libs, raw, new: Engine, base: Engine):
    s.section(f"CID-keyed CFF: draw(gid=CID) equals {REF_NAME} draw(gid=real glyph index)")
    if new is None or "cid_cff" not in fonts:
        s.skip("cid draw equivalence", "no non-identity CID-keyed CFF font")
        return
    ref = ft["cid_cff"]
    rng = random.Random(20261218)

    sample: dict[int, int] = {}
    for ch in JP_TEXT + string.ascii_letters + string.digits + " .,;:!?()[]{}<>+-=%&@#":
        cid = ref.cid_for_char(ch)
        if cid is not None:
            sample.setdefault(cid, ref.cid_to_gid[cid])
    text_count = len(sample)
    nonid = sorted(c for c, g in ref.cid_to_gid.items() if c != g and g > 0)
    for cid in rng.sample(nonid, min(20, len(nonid))):
        sample[cid] = ref.cid_to_gid[cid]
    ident = sorted(c for c, g in ref.cid_to_gid.items() if c == g and g > 0)
    for cid in rng.sample(ident, min(4, len(ident))):
        sample[cid] = ref.cid_to_gid[cid]
    sample[0] = ref.cid_to_gid.get(0, 0)
    pairs = sorted(sample.items())
    s.info("CID sample", f"{len(pairs)} distinct CIDs ({text_count} from text, {len(pairs)} incl. random/identity/0)")

    base_emb = Emb(base, raw["cid_cff"])
    ok_base = base_emb.ptr is not None
    for name, w, h, mat in GLYPH_CASES:
        emb = Emb(new, raw["cid_cff"])
        if not s.check(ok_base and emb.ptr is not None, f"open fonts [{name}]"):
            return
        ca, cb = Canvas(w, h), Canvas(w, h)
        total_mismatch = []
        both_ok = True
        with_base = legacy_flat_matches(mat)
        first_pass = {}
        for pas in (1, 2):
            mism = []
            for cid, gid in pairs:
                ca.clear()
                cb.clear()
                a = base_emb.draw(gid, ca, mat)
                b = emb.draw(cid, cb, mat)
                if not (a and b):
                    both_ok = False
                    mism.append((cid, gid, "bool", a, b))
                elif with_base:
                    if ca.data() != cb.data():
                        mism.append((cid, gid, "pixels"))
                elif pas == 1:
                    first_pass[cid] = cb.data()
                elif first_pass.get(cid) != cb.data():
                    mism.append((cid, gid, "uncached!=cached"))
            total_mismatch += [(pas, m) for m in mism]
        label = (f"CID outlines match {REF_NAME} glyph-index outlines exactly [{name}] (pass 1 uncached, pass 2 cached)"
                 if with_base else
                 f"CID tiny outlines: uncached and cached passes agree, tighter than {REF_NAME} by design [{name}]")
        s.check(both_ok and not total_mismatch, label,
                f"{len(pairs)} CIDs x 2 passes, {w}x{h}" +
                (f", mismatches {total_mismatch[:4]}" if total_mismatch else ""))
        ok, st = emb.stats()
        exp = simulate_cache([g for _c, g in pairs] * 2)
        if ok:
            s.check((st.hits, st.misses, st.evictions, st.entries) == exp,
                    f"cache hits/misses/evictions/entries match the LRU model over both passes [{name}]",
                    f"hits={st.hits} misses={st.misses} evictions={st.evictions} entries={st.entries} "
                    f"(model {exp[0]}/{exp[1]}/{exp[2]}/{exp[3]}, {len(pairs)} CIDs)")
            check_stats_invariants(s, st, f"cid {name}", 2 * len(pairs))
        emb.close()

    # Differential check: the CID really selects a different glyph than 4bdb5cc's
    # raw index interpretation would, so the equality above is meaningful.
    pairs_ni = [(c, g) for c, g in pairs if c != g and 0 < c < ref.num_glyphs and g > 0]
    chosen = None
    ca, cb, cc = Canvas(220, 180), Canvas(220, 180), Canvas(220, 180)
    mat = plain(32.0, 40.0, 110.0)
    for cid, gid in pairs_ni:
        ca.clear(); cb.clear()
        base_emb.draw(gid, ca, mat)
        base_emb.draw(cid, cb, mat)
        if ca.data() != cb.data() and not ca.is_white() and not cb.is_white():
            chosen = (cid, gid)
            break
    s.check(chosen is not None, "found a CID whose glyph differs from the glyph at index == CID")
    if chosen:
        cid, gid = chosen
        ca.clear(); cc.clear()
        oka = base_emb.draw(gid, ca, mat)
        okc = base_emb.draw(cid, cc, mat)
        emb = Emb(new, raw["cid_cff"])
        cd = Canvas(220, 180)
        okd = emb.draw(cid, cd, mat)
        s.check(oka and okc and okd and cd.data() == ca.data() and cd.data() != cc.data(),
                "candidate draws the CID's glyph, not the glyph at index == CID",
                f"CID {cid}: candidate == {REF_NAME}(gid {gid}), candidate != {REF_NAME}(gid {cid})")
        emb.close()

    # Sequential draws with colour, alpha and changing positions on one canvas.
    emb = Emb(new, raw["cid_cff"])
    ca, cb = Canvas(900, 620), Canvas(900, 620)
    order = pairs + pairs[:20]
    mism = 0
    for i, (cid, gid) in enumerate(order):
        sx = 24.0 + (i % 11) * 78.0
        sy = 50.0 + (i // 11) * 78.0
        m = (26.0, 0.0, 0.0, 26.0, sx, sy)
        col = (((i * 37) % 200) / 255.0, ((i * 71) % 200) / 255.0, ((i * 113) % 200) / 255.0,
               0.55 if i % 3 == 0 else 1.0)
        ok_a = base_emb.draw(gid, ca, m, color=col)
        ok_b = emb.draw(cid, cb, m, color=col)
        if not (ok_a and ok_b) or ca.data() != cb.data():
            mism += 1
    s.check(mism == 0 and ca.data() == cb.data(),
            "mixed document: %d sequential CID draws with colours/alpha match %s byte for byte" % (len(order), REF_NAME),
            f"mismatches={mism}")
    ok, st = emb.stats()
    exp = simulate_cache([g for _c, g in order])
    if ok:
        s.check((st.hits, st.misses, st.evictions, st.entries) == exp,
                "mixed document: cache accounting matches the LRU model",
                f"hits={st.hits} misses={st.misses} evictions={st.evictions} entries={st.entries} "
                f"(model {exp[0]}/{exp[1]}/{exp[2]}/{exp[3]}, {len(order)} draws, {len(pairs)} glyphs)")
        check_stats_invariants(s, st, "cid mixed", len(order))
    emb.close()

    # Unmapped CIDs: false, canvas untouched.
    emb = Emb(new, raw["cid_cff"])
    cv = Canvas(120, 100)
    maxcid = max(ref.cid_to_gid)
    bad_cids = [c for c in (0xFFFF, maxcid + 1, 0x7FFFFFFF, 0xFFFFFFFF) if c not in ref.cid_to_gid]
    results = [emb.draw(c, cv, plain(24.0, 10.0, 50.0)) for c in bad_cids]
    s.check(not any(results) and cv.is_white(),
            "unmapped CIDs return false and leave the surface untouched", f"CIDs {bad_cids}")
    some_cid = next(iter(ref.cid_to_gid))
    emb.draw(some_cid, cv, plain(24.0, 10.0, 50.0))
    s.check(not cv.is_white(), "draw after rejected CIDs still renders")

    base_emb.close()
    emb.close()


def test_cache_tolerance(s, fonts, ft, libs, raw, new: Engine, base: Engine):
    s.section("Cache: hits, zoom-in refines, zoom-out reuse, rotation, blank glyphs")
    if new is None or "cid_cff" not in fonts:
        s.skip("cache tolerance", "no CID CFF font")
        return
    ref = ft["cid_cff"]
    ch = next((c for c in "あのeA" if ref.cid_for_char(c) is not None), None)
    if ch is None:
        s.skip("cache tolerance", "no reference character")
        return
    cid, gid = ref.cid_for_char(ch), ref.gid_for_char(ch)
    base_emb = Emb(base, raw["cid_cff"])
    emb = Emb(new, raw["cid_cff"])
    W, H = 380, 300
    ca, cb = Canvas(W, H), Canvas(W, H)

    def at(size: float, rotated: bool = False):
        if rotated:
            return rot(size, 25.0, 130.0, 60.0 + size)
        return plain(size, 40.0, 50.0 + size)

    def draw_both(mat):
        ca.clear(); cb.clear()
        a = base_emb.draw(gid, ca, mat)
        b = emb.draw(cid, cb, mat)
        return a, b, ca.data(), cb.data()

    # 1. first draw at 10 px: miss
    a, b, da, db = draw_both(at(10.0))
    ok, st = emb.stats()
    s.check(a and b and da == db, f"first draw at 10 px equals {REF_NAME} exactly")
    s.check(ok and (st.hits, st.misses, st.entries) == (0, 1, 1),
            "first draw is a miss and inserts one entry",
            f"hits={st.hits} misses={st.misses} entries={st.entries} bytes={st.bytes}")

    # 2. same size again: hit, identical geometry
    a, b, da, db = draw_both(at(10.0))
    ok, st = emb.stats()
    s.check(a and b and da == db and (st.hits, st.misses) == (1, 1),
            "same-size redraw is a cache hit with byte-identical output",
            f"hits={st.hits} misses={st.misses}")

    # 3. zoom in 10 -> 30 px: refine, rebuilt at the exact new tolerance
    a, b, da, db = draw_both(at(30.0))
    ok, st = emb.stats()
    s.check(a and b and da == db, f"zoom-in 10 -> 30 px equals {REF_NAME}'s 30 px flattening exactly")
    s.check(ok and (st.hits, st.misses, st.refines) == (1, 2, 1),
            "zoom-in is a refine (counted as miss + refine, not hit)",
            f"hits={st.hits} misses={st.misses} refines={st.refines} bytes={st.bytes}")

    # 4. same 30 px again: hit
    a, b, da, db = draw_both(at(30.0))
    ok, st = emb.stats()
    s.check(a and b and da == db and (st.hits, st.misses, st.refines) == (2, 2, 1),
            "redraw at 30 px is a hit", f"hits={st.hits} misses={st.misses}")

    # 5. pure rotation at the same em size: same flatness -> hit, exact geometry
    a, b, da, db = draw_both(at(30.0, rotated=True))
    ok, st = emb.stats()
    s.check(a and b and da == db, f"rotated 30 px draw (same flatness) equals {REF_NAME} exactly")
    s.check(ok and (st.hits, st.misses, st.refines) == (3, 2, 1),
            "pure rotation at equal scale reuses the cached outline (hit)",
            f"hits={st.hits} misses={st.misses} refines={st.refines}")

    # 6. sheared 30 px: the mean scale is larger, so this needs a finer tolerance
    a, b, da, db = draw_both(rot(30.0, 18.0, 130.0, 70.0, shear=0.4))
    ok, st = emb.stats()
    s.check(a and b and da == db and (st.hits, st.misses, st.refines) == (3, 3, 2),
            f"shear changes bp_mat_scale: draw refines and equals {REF_NAME} exactly",
            f"hits={st.hits} misses={st.misses} refines={st.refines}")

    # 7. zoom in 30 -> 80 px: refine, exact
    a, b, da, db = draw_both(at(80.0))
    ok, st = emb.stats()
    s.check(a and b and da == db and (st.hits, st.misses, st.refines) == (3, 4, 3),
            f"zoom-in 30 -> 80 px refines and equals {REF_NAME}'s 80 px flattening exactly",
            f"hits={st.hits} misses={st.misses} refines={st.refines} bytes={st.bytes}")
    bytes_at_80 = st.bytes

    # 8. zoom out 80 -> 5 px: reuse the finer cached outline (tolerance hit)
    a, b, da, db = draw_both(at(5.0))
    ok, st = emb.stats()
    s.check(ok and (st.hits, st.misses) == (4, 4),
            "zoom-out 80 -> 5 px is served from the finer cached outline",
            f"hits={st.hits} misses={st.misses} refines={st.refines} bytes={st.bytes}")
    px, chd, maxd = diff_stats(da, db)
    s.info(f"zoom-out reuse vs {REF_NAME} 5 px flattening", f"{px} pixels differ, max channel delta {maxd}/255")
    s.check(a and b and maxd <= 24 and px <= (W * H) // 40,
            f"zoom-out reuse stays visually identical to {REF_NAME} (differences limited to curve sampling)",
            f"{px}/{W * H} pixels differ, max delta {maxd}/255")

    # 9. back to 5 px: now a plain hit with the cached outline, identical to step 8
    a, b_d, da2, db2 = draw_both(at(5.0))
    ok, st = emb.stats()
    s.check(ok and (st.hits, st.misses) == (5, 4) and db2 == db,
            "second 5 px draw is a hit reproducing the same pixels",
            f"hits={st.hits} misses={st.misses}")
    s.check(st.bytes == bytes_at_80, "entry bounds did not grow from zoom-out reuse",
            f"bytes={st.bytes}")

    # 10. zoom far in: refine, exact, byte growth within the bound
    a, b, da, db = draw_both(at(200.0))
    ok, st = emb.stats()
    s.check(a and b and da == db and st.refines == 4 and st.misses == 5,
            f"zoom-in 5 -> 200 px refines once and equals {REF_NAME}'s 200 px flattening exactly",
            f"hits={st.hits} misses={st.misses} refines={st.refines} bytes={st.bytes}")
    check_stats_invariants(s, st, "tolerance sequence", 10)  # 10 plain + rotated draws so far

    # 11. zoom back out to 10 px: hit (finer cached outline)
    a, b, da, db = draw_both(at(10.0))
    ok, st = emb.stats()
    px, chd, maxd = diff_stats(da, db)
    s.check(ok and (st.hits, st.misses) == (6, 5) and maxd <= 64 and px <= (W * H) // 40,
            f"zoom-out 200 -> 10 px hits the finer cached outline (much finer than {REF_NAME}'s 10 px flattening)",
            f"hits={st.hits} misses={st.misses}; {px}/{W * H} px differ from {REF_NAME}, max delta {maxd}/255")

    # 12. blank glyph (space): cached as blank, no bytes, true + untouched surface
    space_cid = ref.cid_for_char(" ")
    if space_cid is not None:
        ok, st0 = emb.stats()
        ca.clear(); cb.clear()
        a = base_emb.draw(ref.cid_to_gid.get(space_cid, 3), ca, at(12.0))
        b1 = emb.draw(space_cid, cb, at(12.0))
        ok, st1 = emb.stats()
        b2 = emb.draw(space_cid, cb, at(12.0))
        ok, st2 = emb.stats()
        s.check(a and b1 and b2 and ca.is_white() and cb.is_white(),
                "blank glyph (space) returns true and draws nothing")
        s.check((st1.hits, st1.misses) == (st0.hits, st0.misses + 1)
                and (st2.hits, st2.misses) == (st1.hits + 1, st1.misses),
                "blank glyph is cached: second draw is a hit",
                f"after first: hits={st1.hits} misses={st1.misses}; after second: hits={st2.hits}")
        s.check(st1.bytes == st0.bytes and st2.bytes == st1.bytes and st2.entries == st1.entries,
                "blank glyph entry holds no point bytes and does not add entries twice",
                f"bytes {st0.bytes} -> {st1.bytes} -> {st2.bytes}, entries {st1.entries} -> {st2.entries}")
        check_stats_invariants(s, st2, "tolerance+blank", 13)  # 11 glyph draws + 2 blank draws
    else:
        s.skip("blank glyph caching", "no space glyph in font")

    emb.close()
    base_emb.close()


def test_zoomout_quality(s, fonts, ft, raw, new: Engine, base: Engine):
    s.section(f"Cache quality: zoom-out reuse vs {REF_NAME} vs a 16x supersampled reference")
    if new is None or "cid_cff" not in fonts:
        s.skip("zoom-out quality", "no CID CFF font")
        return
    ref = ft["cid_cff"]
    ch = next((c for c in "あの語eA" if ref.cid_for_char(c) is not None), None)
    if ch is None:
        s.skip("zoom-out quality", "no reference glyph")
        return
    cid, gid = ref.cid_for_char(ch), ref.gid_for_char(ch)
    W, H, K = 120, 100, 16
    base_emb = Emb(base, raw["cid_cff"])
    emb = Emb(new, raw["cid_cff"])
    m10 = plain(10.0, 30.0, 70.0)

    # Warm the cache at 10 px (coarse tolerance), then refine it at 200 px (fine).
    emb.draw(cid, Canvas(W, H), m10)
    emb.draw(cid, Canvas(W, H), plain(200.0, 30.0, 70.0))
    ok, st0 = emb.stats()
    s.check(ok and (st0.hits, st0.misses, st0.refines) == (0, 2, 1),
            "prepared cache: 10 px miss, then 200 px refine",
            f"hits={st0.hits} misses={st0.misses} refines={st0.refines}")
    # The 10 px draw now reuses the 200 px outline (tolerance hit).
    c_reuse = Canvas(W, H)
    r_ok = emb.draw(cid, c_reuse, m10)
    ok, st1 = emb.stats()
    s.check(r_ok and (st1.hits, st1.misses) == (1, 2) and st1.entries == 1,
            "10 px redraw after the 200 px refine is a hit on the finer cached outline",
            f"hits={st1.hits} misses={st1.misses} entries={st1.entries} bytes={st1.bytes}")

    # 4bdb5cc's own 10 px rendering.
    c_head = Canvas(W, H)
    h_ok = base_emb.draw(gid, c_head, m10)
    # Reference: 4bdb5cc drawn at 16x device scale, box-filtered back down to 1x.
    big = Canvas(W * K, H * K)
    t_ok = base_emb.draw(gid, big, plain(10.0 * K, 30.0 * K, 70.0 * K))
    bb = big.data()
    stride = W * K * 4
    truth = [0.0] * (W * H)
    inv = 1.0 / (255.0 * K * K)
    for y in range(H):
        row_acc = [0.0] * W
        for ky in range(K):
            off = (y * K + ky) * stride
            row = bb[off : off + stride]
            for x in range(W):
                row_acc[x] += 255.0 * K - sum(row[x * K * 4 : (x + 1) * K * 4 : 4])
        base_i = y * W
        for x in range(W):
            truth[base_i + x] = row_acc[x] * inv
    ink = sum(truth)
    s.check(h_ok and t_ok and ink > 1.0,
            "reference renders (16x supersampled coverage has ink)", f"coverage sum {ink:.1f} px")

    def errors(canvas: Canvas):
        d = canvas.data()
        l1 = 0.0
        mx = 0.0
        for i in range(W * H):
            cov = (255 - d[i * 4]) / 255.0
            e = abs(cov - truth[i])
            l1 += e
            if e > mx:
                mx = e
        return l1 / (W * H), mx

    e_head, m_head = errors(c_head)
    e_reuse, m_reuse = errors(c_reuse)
    s.info("coverage error vs 16x reference (mean, max)",
           f"{REF_NAME} 10 px: {e_head:.5f}, {m_head:.4f}; reused 200 px outline: {e_reuse:.5f}, {m_reuse:.4f}")
    s.check(e_reuse <= e_head + 1e-4 and e_head > 0.0,
            f"zoom-out reuse is at least as close to the supersampled reference as {REF_NAME}'s own 10 px flattening",
            f"reuse mean error {e_reuse:.5f} <= {REF_NAME} {e_head:.5f}")
    emb.close()
    base_emb.close()


def test_non_cid_fonts(s, fonts, ft, libs, raw, new: Engine, base: Engine):
    s.section("TrueType, name-keyed CFF and identity CID faces: semantics preserved")
    if new is None or base is None:
        s.skip("non-CID fonts", "engines unavailable")
        return
    rng = random.Random(4711)

    # ---- TrueType -----------------------------------------------------------
    if "ttf" in fonts:
        ref = ft["ttf"]
        chars = "AéΩÅçñ—€Wg@&"
        gids = {0}
        gids.update(g for g in range(1, 60))
        for ch in chars:
            g = ref.gid_for_char(ch)
            if g:
                gids.add(g)
        gids.update(rng.sample(range(1, ref.num_glyphs), 40))
        base_emb = Emb(base, raw["ttf"])
        probe = Emb(new, raw["ttf"])
        s.check(is_cid_keyed(new, probe.ptr) is False, "is_cid_keyed() false for TrueType (DejaVu)")
        probe.close()
        gid_list = sorted(gids)
        exp_ttf = simulate_cache(gid_list * 2)
        for name, w, h, mat in GLYPH_CASES:
            emb = Emb(new, raw["ttf"])
            ca, cb = Canvas(w, h), Canvas(w, h)
            mism = 0
            with_base = legacy_flat_matches(mat)
            first_pass = {}
            for pas in (1, 2):
                for g in gid_list:
                    ca.clear(); cb.clear()
                    a = base_emb.draw(g, ca, mat)
                    b = emb.draw(g, cb, mat)
                    if a != b or not a:
                        mism += 1
                    elif with_base:
                        if ca.data() != cb.data():
                            mism += 1
                    elif pas == 1:
                        first_pass[g] = cb.data()
                    elif first_pass.get(g) != cb.data():
                        mism += 1
            ok, st = emb.stats()
            label = (f"TrueType glyph index draws match {REF_NAME} exactly [{name}]" if with_base else
                     f"TrueType tiny draws: uncached and cached passes agree, tighter than {REF_NAME} by design [{name}]")
            s.check(mism == 0, label, f"{len(gids)} gids x 2 passes, uncached then cached")
            s.check(ok and (st.hits, st.misses, st.evictions, st.entries) == exp_ttf,
                    f"TrueType cache accounting matches the LRU model [{name}]",
                    f"hits={st.hits} misses={st.misses} evictions={st.evictions} entries={st.entries} "
                    f"(model {exp_ttf[0]}/{exp_ttf[1]}/{exp_ttf[2]}/{exp_ttf[3]})")
            check_stats_invariants(s, st, f"ttf {name}", 2 * len(gids))
            emb.close()

        # Unicode / code lookup paths (gid < 0) and composite glyphs.
        emb = Emb(new, raw["ttf"])
        ca, cb = Canvas(420, 140), Canvas(420, 140)
        mism = 0
        checked = 0
        for i, ch in enumerate(chars):
            for pas in (1, 2):
                ca.clear(); cb.clear()
                m = (30.0, 0.0, 0.0, 30.0, 24.0 + (i % 6) * 62.0, 60.0 + (i // 6) * 50.0)
                a = base_emb.draw(-1, ca, m, unicode=ord(ch))
                b = emb.draw(-1, cb, m, unicode=ord(ch))
                if not a or not b or ca.data() != cb.data():
                    mism += 1
                checked += 1
        s.check(mism == 0 and checked == 2 * len(chars),
                f"TrueType Unicode lookup (gid < 0) matches {REF_NAME} for composites/accents/symbols",
                f"{len(chars)} chars x 2 passes")
        # Raw code path and not-found handling.
        ok_b = base_emb.draw(-1, ca, plain(24.0, 20.0, 60.0), unicode=0, code=ord("A"))
        ok_n = emb.draw(-1, cb, plain(24.0, 20.0, 60.0), unicode=0, code=ord("A"))
        s.check(ok_b and ok_n, "raw code lookup (unicode=0, code='A') resolves on TrueType")
        nf_b = base_emb.draw(-1, ca, plain(24.0, 20.0, 60.0), unicode=0x10FFFF, code=0)
        nf_n = emb.draw(-1, cb, plain(24.0, 20.0, 60.0), unicode=0x10FFFF, code=0)
        s.check(nf_b is False and nf_n is False, "unmapped Unicode with code 0 returns false on TrueType")
        # Out-of-range glyph index.
        oor_b = base_emb.draw(ref.num_glyphs, ca, plain(24.0, 20.0, 60.0))
        oor_n = emb.draw(ref.num_glyphs, cb, plain(24.0, 20.0, 60.0))
        s.check(oor_b is False and oor_n is False, "out-of-range glyph index returns false on TrueType",
                f"gid={ref.num_glyphs}")
        # Clip mask + alpha + repeated hit.
        emb2 = Emb(new, raw["ttf"])
        g = ref.gid_for_char("é") or 1
        W, H = 200, 160
        ca, cb = Canvas(W, H, 200), Canvas(W, H, 200)
        clip = bytes(((x * 13 + y * 7) & 0xFF) for y in range(H) for x in range(W))
        allok = True
        for i in range(3):
            m = plain(48.0, 30.0 + i, 100.0)
            a = base_emb.draw(g, ca, m, color=(0.1, 0.3, 0.7, 0.8), clip=clip)
            b = emb2.draw(g, cb, m, color=(0.1, 0.3, 0.7, 0.8), clip=clip)
            allok = allok and a and b and ca.data() == cb.data()
        ok, st = emb2.stats()
        s.check(allok and ok and st.hits == 2 and st.misses == 1,
                f"TrueType clipped/alpha repeated draws match {REF_NAME}; repeats are cache hits",
                f"hits={st.hits} misses={st.misses}")
        emb2.close()
        emb.close()
        base_emb.close()

    # ---- Name-keyed CFF -----------------------------------------------------
    if "cff" in fonts:
        ref = ft["cff"]
        gids = {0}
        gids.update(range(1, 50))
        for ch in "AéΩÅçñ—€Wg@&":
            g = ref.gid_for_char(ch)
            if g:
                gids.add(g)
        gids.update(rng.sample(range(1, ref.num_glyphs), 25))
        base_emb = Emb(base, raw["cff"])
        emb0 = Emb(new, raw["cff"])
        s.check(is_cid_keyed(new, emb0.ptr) is False, "is_cid_keyed() false for name-keyed CFF (Nimbus)")
        emb0.close()
        cff_gids = sorted(gids)
        exp_cff = simulate_cache(cff_gids * 2)
        for name, w, h, mat in [GLYPH_CASES[0], GLYPH_CASES[2], GLYPH_CASES[1]]:
            emb = Emb(new, raw["cff"])
            ca, cb = Canvas(w, h), Canvas(w, h)
            mism = 0
            for pas in (1, 2):
                for g in cff_gids:
                    ca.clear(); cb.clear()
                    a = base_emb.draw(g, ca, mat)
                    b = emb.draw(g, cb, mat)
                    if a != b or (a and ca.data() != cb.data()):
                        mism += 1
            ok, st = emb.stats()
            s.check(mism == 0, f"name-keyed CFF glyph index draws match {REF_NAME} exactly [{name}]",
                    f"{len(gids)} gids x 2 passes, uncached then cached")
            s.check(ok and (st.hits, st.misses, st.evictions, st.entries) == exp_cff,
                    f"name-keyed CFF cache accounting matches the LRU model [{name}]",
                    f"hits={st.hits} misses={st.misses} evictions={st.evictions} entries={st.entries} "
                    f"(model {exp_cff[0]}/{exp_cff[1]}/{exp_cff[2]}/{exp_cff[3]})")
            emb.close()
        emb = Emb(new, raw["cff"])
        ca, cb = Canvas(360, 120), Canvas(360, 120)
        mism = 0
        for i, ch in enumerate("AéΩ—€Wg"):
            ca.clear(); cb.clear()
            m = plain(28.0, 20.0 + i * 44.0, 70.0)
            a = base_emb.draw(-1, ca, m, unicode=ord(ch))
            b = emb.draw(-1, cb, m, unicode=ord(ch))
            if a != b or (a and ca.data() != cb.data()):
                mism += 1
        s.check(mism == 0, f"name-keyed CFF Unicode lookup (gid < 0) matches {REF_NAME}")
        emb.close()
        base_emb.close()

    # ---- Identity CID-keyed CFF (Noto CJK collection) -----------------------
    if "cid_identity" in fonts:
        ref = ft["cid_identity"]
        base_emb = Emb(base, raw["cid_identity"])
        emb = Emb(new, raw["cid_identity"])
        s.check(is_cid_keyed(new, emb.ptr) is True,
                "is_cid_keyed() true for Noto CJK OpenType collection (identity CIDs)")
        s.check(ref.identity, "reference: every CID equals its glyph index in this font")
        samples = [0, 1, 2, 100, 1000, 5000, ref.num_glyphs // 2, ref.num_glyphs - 1]
        bad = []
        for c in samples:
            ok, got = cid_to_gid(new, emb.ptr, c)
            if not ok or got != c:
                bad.append((c, ok, got))
        s.check(not bad and not cid_to_gid(new, emb.ptr, ref.num_glyphs)[0],
                "identity CID map returns cid -> cid and rejects cid == num_glyphs",
                f"samples {samples}")
        chars = "あテストPDF漢字A"
        cids = [ref.cid_for_char(ch) for ch in chars]
        cids = [c for c in cids if c is not None] + samples[3:6]
        ca, cb = Canvas(420, 220), Canvas(420, 220)
        mism = 0
        for pas in (1, 2):
            for i, c in enumerate(cids):
                ca.clear(); cb.clear()
                m = plain(24.0, 20.0 + (i % 7) * 54.0, 70.0 + (i // 7) * 70.0)
                a = base_emb.draw(c, ca, m)
                b = emb.draw(c, cb, m)
                if not a or not b or ca.data() != cb.data():
                    mism += 1
        ok, st = emb.stats()
        s.check(mism == 0 and ok and st.hits == len(cids) and st.misses == len(cids),
                f"identity CID CFF: draw(gid=CID) matches {REF_NAME}, second pass cached",
                f"{len(cids)} CIDs x 2 passes, hits={st.hits} misses={st.misses}")
        # Unicode path still works through the glyph index, not the CID map.
        ca.clear(); cb.clear()
        a = base_emb.draw(-1, ca, plain(30.0, 20.0, 70.0), unicode=ord("漢"))
        b = emb.draw(-1, cb, plain(30.0, 20.0, 70.0), unicode=ord("漢"))
        s.check(a and b and ca.data() == cb.data(), f"identity CID CFF: Unicode lookup (gid < 0) matches {REF_NAME}")
        emb.close()
        base_emb.close()


def test_cache_contract(s, fonts, ft, libs, raw, new: Engine, base: Engine):
    s.section("Cache contract: bounds, reuse, NULL robustness, repeated glyphs")
    if new is None or "cid_cff" not in fonts:
        s.skip("cache contract", "no CID CFF font / engine")
        return
    ref = ft["cid_cff"]
    ch = next((c for c in "のe" if ref.cid_for_char(c) is not None), "A")
    cid, gid = ref.cid_for_char(ch), ref.gid_for_char(ch)
    base_emb = Emb(base, raw["cid_cff"])

    # Envelope before any draw.
    emb = Emb(new, raw["cid_cff"])
    ok, st = emb.stats()
    s.check(ok and (st.hits, st.misses, st.refines, st.evictions) == (0, 0, 0, 0)
            and (st.entries, st.bytes) == (0, 0),
            "fresh instance reports zero counters and an empty cache")
    s.check((st.max_entries, st.max_bytes) == (1024, 4 * 1024 * 1024),
            "default bounds are 1024 entries and 4 MiB of point data",
            f"max_entries={st.max_entries} max_bytes={st.max_bytes}")

    # NULL argument robustness of the new API.
    zero = CacheStats()
    zero.hits = 123
    r1 = bool(new.lib.bp_embedded_get_stats(None, ctypes.byref(zero)))
    s.check(r1 is False and zero.hits == 0, "get_stats(NULL, out) returns false and zeroes out")
    s.check(not new.lib.bp_embedded_get_stats(emb.ptr, None), "get_stats(f, NULL) returns false")
    s.check(new.lib.bp_embedded_is_cid_keyed(None) is False, "is_cid_keyed(NULL) is false")
    s.check(new.lib.bp_embedded_cid_to_gid(None, 1, None) is False, "cid_to_gid(NULL) is false")
    cv = Canvas(64, 64)
    m = plain(20.0, 8.0, 40.0)
    r = new.lib.bp_embedded_draw(None, 1, 0, 0, Mat(*m), 0.0, 0.0, 0.0, 1.0, 0, None, ctypes.byref(cv.surf))
    s.check(bool(r) is False, "draw(NULL handle) returns false")
    new.lib.bp_embedded_close(None)  # must not crash
    bad_surf = Canvas(64, 64)
    bad_surf.surf.w = 0
    s.check(not emb.draw(cid, bad_surf, m), "draw with zero-width surface returns false")
    emb.close()

    # Single glyph repeated 25 times on fresh canvases: first miss, 24 hits, all identical.
    emb = Emb(new, raw["cid_cff"])
    import hashlib
    digests = []
    ok_all = True
    ca = Canvas(220, 180)
    for i in range(25):
        cb = Canvas(220, 180)
        a = base_emb.draw(gid, ca, plain(32.0, 40.0, 110.0))
        b = emb.draw(cid, cb, plain(32.0, 40.0, 110.0))
        ca.clear()
        ok_all = ok_all and a and b
        digests.append(hashlib.blake2b(cb.data(), digest_size=16).digest())
    ok, st = emb.stats()
    s.check(ok_all and len(set(digests)) == 1, "25 repeated draws of one glyph render identical pixels")
    s.check(ok and (st.hits, st.misses, st.entries) == (24, 1, 1),
            "repeated glyph: first draw is the only miss, 24 hits, one entry",
            f"hits={st.hits} misses={st.misses} entries={st.entries} bytes={st.bytes}")
    s.check(st.bytes > 0 and st.bytes <= st.max_bytes, "outline entry holds bounded point bytes",
            f"bytes={st.bytes}")
    ent_after_glyph = st.entries
    ch2 = next((c for c in "あ漢" if ref.cid_for_char(c) is not None), None)
    if ch2:
        cid2, gid2 = ref.cid_for_char(ch2), ref.gid_for_char(ch2)
        ca.clear(); cb.clear()
        a = base_emb.draw(gid2, ca, plain(28.0, 30.0, 100.0))
        b = emb.draw(cid2, cb, plain(28.0, 30.0, 100.0))
        ok, st = emb.stats()
        s.check(a and b and ca.data() == cb.data() and st.entries == ent_after_glyph + 1,
                f"second distinct glyph adds exactly one entry and matches {REF_NAME}",
                f"entries {ent_after_glyph} -> {st.entries}, bytes={st.bytes}")
    # A different matrix/colour/clip on hits still matches 4bdb5cc.
    W, H = 160, 140
    ca2, cb2 = Canvas(W, H, 220), Canvas(W, H, 220)
    clip = bytes(((x * 5 + y * 11) & 0xFF) for y in range(H) for x in range(W))
    ok_all = True
    for i in range(4):
        # pure rotations keep bp_mat_scale (and so the flattening tolerance) at 32 px
        mm = rot(32.0, (0.0, 15.0, 30.0, 45.0)[i], 20.0 + 9.0 * i, 95.0)
        col = (0.2 + 0.1 * i, 0.5, 0.8 - 0.1 * i, 0.7)
        a = base_emb.draw(gid, ca2, mm, color=col, clip=clip)
        b = emb.draw(cid, cb2, mm, color=col, clip=clip)
        ok_all = ok_all and a and b and ca2.data() == cb2.data()
    ok, st = emb.stats()
    expect_misses = 2 if ch2 else 1
    s.check(ok_all and st.hits == 24 + 4 and st.misses == expect_misses,
            f"hit path honours new matrix/colour/alpha/clip mask exactly as {REF_NAME}",
            f"hits={st.hits} misses={st.misses} refines={st.refines}")
    check_stats_invariants(s, st, "contract", st.hits + st.misses)
    emb.close()
    base_emb.close()


def test_cache_default_stress(s, fonts, ft, libs, raw, new: Engine, base: Engine, quick: bool):
    s.section("Cache boundedness: whole-charset stress on the default build")
    if quick:
        s.skip("cache default stress", "--quick")
        return
    if new is None or "cid_cff" not in fonts:
        s.skip("cache default stress", "no CID CFF font / engine")
        return
    ref = ft["cid_cff"]
    emb = Emb(new, raw["cid_cff"])
    px = (ctypes.c_uint8 * (32 * 32 * 4))()
    surf = Surface()
    surf.w = surf.h = 32
    surf.rgba8_direct = ctypes.cast(px, ctypes.POINTER(ctypes.c_uint8))
    surf.premul = False
    surf.all_opaque = False
    mat = Mat(20.0, 0.0, 0.0, 20.0, -4000.0, -4000.0)  # fully off-surface: cheap raster
    pairs = sorted(ref.cid_to_gid.items())
    for i, (cid, _gid) in enumerate(pairs):
        emb.engine.lib.bp_embedded_draw(
            emb.ptr, cid, 0, 0, mat, 0.0, 0.0, 0.0, 1.0, 0, None, ctypes.byref(surf))
    ok, st = emb.stats()
    s.check(ok and st.hits + st.misses == len(pairs) and st.misses == len(pairs),
            "every CID of the charset drawn once (all misses)",
            f"{len(pairs)} CIDs, hits={st.hits} misses={st.misses}")
    s.check(st.entries <= st.max_entries and st.bytes <= st.max_bytes and st.entries <= 1024,
            "cache stays within entry and byte bounds across the whole charset",
            f"entries={st.entries} <= {st.max_entries}, bytes={st.bytes} <= {st.max_bytes}")
    s.check(st.evictions > 0, "whole-charset stress forces LRU evictions", f"evictions={st.evictions}")
    s.check(st.entries > 0 and st.bytes > 0, "cache remains populated after evictions",
            f"entries={st.entries} bytes={st.bytes}")

    # The last drawn CID is still resident: a redraw is a hit.
    last_cid = pairs[-1][0]
    hits0, misses0 = st.hits, st.misses
    emb.engine.lib.bp_embedded_draw(
        emb.ptr, last_cid, 0, 0, mat, 0.0, 0.0, 0.0, 1.0, 0, None, ctypes.byref(surf))
    ok, st = emb.stats()
    s.check((st.hits, st.misses) == (hits0 + 1, misses0),
            "most recently used CID is still cached after the stress",
            f"hits={st.hits} misses={st.misses}")

    # Correctness after heavy eviction: common glyphs still match 4bdb5cc exactly.
    ca, cb = Canvas(480, 400), Canvas(480, 400)
    base_emb = Emb(base, raw["cid_cff"])
    mism = 0
    for i, c in enumerate("あ埋め語AのテPDF漢"):
        c_id = ref.cid_for_char(c)
        if c_id is None:
            continue
        g_id = ref.cid_to_gid[c_id]
        ca.clear(); cb.clear()
        m = plain(44.0, 30.0 + (i % 4) * 110.0, 70.0 + (i // 4) * 110.0)
        a = base_emb.draw(g_id, ca, m)
        b = emb.draw(c_id, cb, m)
        if not a or not b or ca.data() != cb.data():
            mism += 1
    s.check(mism == 0, f"draws after heavy eviction still match {REF_NAME} byte for byte")
    check_stats_invariants(s, st, "default stress", st.hits + st.misses)
    base_emb.close()
    emb.close()


def test_cache_small_variants(s, fonts, ft, libs, raw, new: Engine, base: Engine):
    s.section("Cache boundedness: 4-entry variants (way eviction, byte eviction, oversize)")
    if new is None or "cid_cff" not in fonts:
        s.skip("cache small variants", "no CID CFF font / engine")
        return
    ref = ft["cid_cff"]

    def cg(ch: str):
        c = ref.cid_for_char(ch)
        return (c, ref.cid_to_gid[c]) if c is not None else (None, None)

    base_emb = Emb(base, raw["cid_cff"])
    mat24 = plain(24.0, 30.0, 70.0)
    mat20 = plain(20.0, 30.0, 70.0)
    W, H = 200, 160

    # ---- "slots" variant: 4 entries, 16 KiB -> LRU replacement by entry count ----
    slots = Engine(libs["slots"])
    emb = Emb(slots, raw["cid_cff"])
    ok, st = emb.stats()
    s.check((st.max_entries, st.max_bytes) == (4, 16384),
            "slots variant reports its compiled bounds (4 entries, 16 KiB)",
            f"max_entries={st.max_entries} max_bytes={st.max_bytes}")
    # Pick glyphs that cover both sets (2 ways each): 2 per set fills all 4 ways.
    # The C hash has only 2 sets here, so emb_set_of() tells which slot each
    # glyph lands in without guessing.
    chosen: list[str] = []
    spread = {0: 0, 1: 0}
    for ch in "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz":
        cid, gid = cg(ch)
        if cid is None:
            continue
        slot_set = emb_set_of(gid, 2)
        if spread[slot_set] < 2:
            spread[slot_set] += 1
            chosen.append(ch)
        if spread[0] >= 2 and spread[1] >= 2:
            break
    chars = chosen
    slot_sets = [emb_set_of(cg(c)[1], 2) for c in chars]
    s.check(len(chars) >= 4 and all(v >= 2 for v in spread.values()),
            "slots variant: selected glyphs fill both cache sets",
            f"chars={''.join(chars)} gids={[cg(c)[1] for c in chars]} sets={slot_sets}")
    ca, cb = Canvas(W, H), Canvas(W, H)
    mism = 0
    total = 0
    ins_ok = True
    for rep in range(2):
        for ch in chars:
            cid, gid = cg(ch)
            ca.clear(); cb.clear()
            a = base_emb.draw(gid, ca, mat24)
            b = emb.draw(cid, cb, mat24)
            total += 1
            if not a or not b or ca.data() != cb.data():
                mism += 1
            ok, st = emb.stats()
            if not (st.entries <= 4 and st.bytes <= 16384 and st.hits + st.misses == total):
                ins_ok = False
    keys_slots = [cg(c)[1] for c in chars] * 2
    exp_slots = simulate_cache(keys_slots, sets=2, ways=2)
    s.check(mism == 0 and ins_ok, f"slots variant: every draw matches {REF_NAME} and invariants hold after each draw",
            f"{total} draws, {len(chars)} distinct glyphs x 2 passes")
    s.check(ok and (st.hits, st.misses, st.evictions, st.entries) == exp_slots,
            "slots variant: 4-entry LRU accounting matches the model (all ways used, pass 2 hits)",
            f"hits={st.hits} misses={st.misses} evictions={st.evictions} entries={st.entries} "
            f"(model {exp_slots[0]}/{exp_slots[1]}/{exp_slots[2]}/{exp_slots[3]}), 4 entries capped at 4")
    s.check(st.entries == 4, "entry-count bound is reached (all 4 ways used)", f"entries={st.entries}")
    # A 5th glyph in the same set must evict the least recently used way.
    set_of_first = emb_set_of(cg(chars[0])[1], 2)
    extra = next((c for c in "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                  if c not in chars and cg(c)[0] is not None and emb_set_of(cg(c)[1], 2) == set_of_first), None)
    ex_ok = False
    if extra is not None:
        ecid, egid = cg(extra)
        ca.clear(); cb.clear()
        a = base_emb.draw(egid, ca, mat24)
        b = emb.draw(ecid, cb, mat24)
        keys_slots = keys_slots + [egid]
        exp_slots = simulate_cache(keys_slots, sets=2, ways=2)
        ok, st = emb.stats()
        ex_ok = (a and b and ca.data() == cb.data()
                 and (st.hits, st.misses, st.evictions, st.entries) == exp_slots
                 and exp_slots[2] > 0 and st.entries == 4)
    s.check(ex_ok, f"5th glyph in a full set evicts exactly the LRU way, stays within 4 entries, matches {REF_NAME}",
            f"extra='{extra}', evictions={st.evictions}, entries={st.entries}, hits={st.hits}, misses={st.misses}")
    # Now hammer one glyph: it stays resident -> every later draw is a hit.
    cid, gid = cg(chars[0])
    h0, m0 = st.hits, st.misses
    dig_ok = True
    for i in range(8):
        ca.clear(); cb.clear()
        a = base_emb.draw(gid, ca, mat24)
        b = emb.draw(cid, cb, mat24)
        dig_ok = dig_ok and a and b and ca.data() == cb.data()
    exp_hot = simulate_cache(keys_slots + [gid] * 8, sets=2, ways=2)
    ok, st = emb.stats()
    s.check(dig_ok and (st.hits, st.misses, st.evictions, st.entries) == exp_hot
            and st.hits >= h0 + 7 and st.misses - m0 <= 1,
            "repeated hot glyph: at most 1 miss, then 7+ hits even with a 4-entry cache",
            f"hits {h0}->{st.hits}, misses {m0}->{st.misses}, entries={st.entries} "
            f"(model {exp_hot[0]}/{exp_hot[1]}/{exp_hot[2]}/{exp_hot[3]})")
    check_stats_invariants(s, st, "slots", st.hits + st.misses)
    emb.close()

    # ---- "tiny" variant: 4 entries, 4 KiB -> byte budget and oversize rejection ----
    tiny = Engine(libs["tiny"])
    emb = Emb(tiny, raw["cid_cff"])
    ok, st = emb.stats()
    s.check((st.max_entries, st.max_bytes) == (4, 4096),
            "tiny variant reports its compiled bounds (4 entries, 4 KiB)",
            f"max_entries={st.max_entries} max_bytes={st.max_bytes}")
    # Measure single-glyph sizes at 24 px for candidate characters.
    sizes = {}
    for ch in "あ語A":
        cid, gid = cg(ch)
        if cid is None:
            continue
        e2 = Emb(tiny, raw["cid_cff"])
        c2 = Canvas(W, H)
        e2.draw(cid, c2, mat24)
        _, st2 = e2.stats()
        sizes[ch] = st2.bytes
        e2.close()
    s.info("tiny-variant entry bytes at 24 px", ", ".join(f"{k}={v}" for k, v in sizes.items()))
    big = [c for c in "あ語" if sizes.get(c, 0) > 2048]
    if len(big) == 2:
        # Each entry > half the budget: two of them cannot coexist.
        ca, cb = Canvas(W, H), Canvas(W, H)
        c1, g1 = cg(big[0])
        c2, g2 = cg(big[1])
        ok1 = emb.draw(c1, ca, mat24)
        ok, st1 = emb.stats()
        ok2 = emb.draw(c2, cb, mat24)
        ok, st2 = emb.stats()
        s.check(ok1 and ok2 and st1.bytes > 2048 and st2.bytes <= 4096 and st2.entries == 1
                and st2.evictions >= 1,
                "byte budget evicts the older entry when two outlines cannot coexist",
                f"entry1={st1.bytes} B, then entries={st2.entries} bytes={st2.bytes} evictions={st2.evictions}")
        # The older glyph was evicted -> drawing it again is a miss, not a hit.
        h_before, m_before = st2.hits, st2.misses
        ca.clear(); cb.clear()
        a = base_emb.draw(g1, ca, mat24)
        b = emb.draw(c1, cb, mat24)
        ok, st3 = emb.stats()
        s.check(a and b and ca.data() == cb.data() and (st3.hits, st3.misses) == (h_before, m_before + 1),
                f"byte-evicted glyph is a miss on redraw and still matches {REF_NAME} exactly",
                f"hits={st3.hits} misses={st3.misses} entries={st3.entries} bytes={st3.bytes}")
        check_stats_invariants(s, st3, "tiny byte cap", st3.hits + st3.misses)
    else:
        s.info("byte-cap coexistence case skipped", f"sizes {sizes}")

    # Oversize rejection: a complex glyph whose flattened outline exceeds the
    # whole 4 KiB budget must be drawn (matching 4bdb5cc) but never retained.
    emb2 = Emb(tiny, raw["cid_cff"])
    over_ch = next((c for c in "鬱語あ" if cg(c)[0] is not None), None)
    found = None
    if over_ch:
        probe_gid = cg(over_ch)[1]
        for size in (20.0, 80.0, 400.0):
            e = Emb(tiny, raw["cid_cff"])
            cv = Canvas(16, 16)
            e.draw(cg(over_ch)[0], cv, (size, 0.0, 0.0, size, -9000.0, -9000.0))
            _, s1 = e.stats()
            if s1.entries == 0 and s1.bytes == 0:
                found = (over_ch, size)
                e.close()
                break
            e.close()
    if found:
        och, osize = found
        ocid, ogid = cg(och)
        h0, m0, e0, b0, v0 = st.hits, st.misses, st.entries, st.bytes, st.evictions
        # An existing small entry must survive untouched by the oversize draw.
        keep_cid, keep_gid = cg("A")
        cvk = Canvas(W, H)
        emb2.draw(keep_cid, cvk, mat20)
        _, stk = emb2.stats()
        # Draw the oversize glyph twice at a moderate size where its flattened
        # path exceeds 4 KiB, and compare it with 4bdb5cc on-canvas.
        big_size = max(osize, 40.0)
        Wb, Hb = 520, 480
        ca_big, cb_big = Canvas(Wb, Hb), Canvas(Wb, Hb)
        mbig = plain(big_size, 60.0, 80.0 + big_size)
        ok_b = base_emb.draw(ogid, ca_big, mbig)
        first = emb2.draw(ocid, cb_big, mbig)
        _, st_after1 = emb2.stats()
        cb_big.clear()
        second = emb2.draw(ocid, cb_big, mbig)
        _, st_after2 = emb2.stats()
        s.check(first and second and ca_big.data() == cb_big.data(),
                f"oversize outline (larger than the cache budget) draws correctly and matches {REF_NAME}",
                f"'{och}' at {big_size} px, {Wb}x{Hb}")
        s.check(st_after1.entries == stk.entries and st_after1.bytes == stk.bytes
                and st_after2.entries == stk.entries and st_after2.bytes == stk.bytes,
                "oversize outline is not retained and does not evict existing entries",
                f"entries={st_after1.entries} bytes={st_after1.bytes} before={stk.entries}/{stk.bytes}")
        s.check((st_after1.misses, st_after2.misses) == (stk.misses + 1, stk.misses + 2)
                and (st_after1.hits, st_after2.hits) == (stk.hits, stk.hits),
                "oversize glyph is reloaded through FreeType on every draw (miss, miss)",
                f"reads: misses {stk.misses}->{st_after1.misses}->{st_after2.misses}")
        # After its bytes are known to be > 4 KiB, confirm via the probe results.
        s.info("oversize glyph chosen", f"'{och}', probe size {osize} px, probe stats entries=0")
        check_stats_invariants(s, st_after2, "tiny oversize", st_after2.hits + st_after2.misses)
    else:
        s.skip("oversize rejection", "no glyph larger than the 4 KiB budget found")
    emb2.close()
    emb.close()
    base_emb.close()


def test_stub_build(s, libs):
    s.section("Build without FreeType: API stubs")
    stub = Engine(libs["stub"])
    emb = stub.open(b"not a font")
    s.check(emb.ptr is None, "stub open() returns NULL")
    s.check(new_stub_call(stub, emb) is False, "stub draw(NULL handle) returns false")
    s.check(stub.lib.bp_embedded_is_cid_keyed(None) is False, "stub is_cid_keyed() is false")
    out = ctypes.c_uint32(7)
    s.check(stub.lib.bp_embedded_cid_to_gid(None, 5, ctypes.byref(out)) is False
            and out.value == 7, "stub cid_to_gid() returns false without writing out")
    st = CacheStats()
    st.hits = 99
    ok = stub.lib.bp_embedded_get_stats(None, ctypes.byref(st))
    s.check(ok is False and st.hits == 0 and st.max_entries == 0,
            "stub get_stats(NULL, out) returns false and zeroes out")
    stub.lib.bp_embedded_close(None)
    s.check(True, "stub close(NULL) is a no-op")
    s.check(not has_cid_dep(libs["stub"]), "stub library has no FreeType dependency")


def new_stub_call(stub: Engine, emb: "Emb") -> bool:
    cv = Canvas(16, 16)
    m = plain(10.0, 2.0, 12.0)
    return bool(stub.lib.bp_embedded_draw(None, 1, 0, 0, Mat(*m), 0.0, 0.0, 0.0, 1.0, 0, None,
                                           ctypes.byref(cv.surf)))


def has_cid_dep(path: str) -> bool:
    try:
        out = subprocess.run(["ldd", path], capture_output=True, text=True, check=True).stdout
        return "freetype" in out.lower()
    except Exception:  # noqa: BLE001
        return False


def test_leak_loop(s, fonts, ft, libs, raw, new: Engine, base: Engine, quick: bool):
    s.section("Lifecycle: repeated open/draw/close does not accumulate memory")
    if quick:
        s.skip("leak loop", "--quick")
        return
    if new is None or "cid_cff" not in fonts or not Path("/proc/self/status").exists():
        s.skip("leak loop", "insufficient environment")
        return
    ref = ft["cid_cff"]
    pairs = []
    for ch in JP_TEXT:
        cid = ref.cid_for_char(ch)
        if cid is not None and len(pairs) < 28:
            pairs.append((cid, ref.cid_to_gid[cid]))
    mat = plain(18.0, 20.0, 60.0)
    cv = Canvas(200, 160)
    rss_start = 0
    baseline_ok = True
    for it in range(60):
        emb = Emb(new, raw["cid_cff"])
        for cid, _gid in pairs:
            cv.clear()
            if not emb.draw(cid, cv, mat):
                baseline_ok = False
        emb.close()
        if it == 11:
            rss_start = rss_kb()
    rss_end = rss_kb()
    s.check(baseline_ok, "60 open/draw/close cycles succeed")
    s.check(rss_start > 0 and rss_end - rss_start < 1024,
            "RSS growth over 48 further cycles stays bounded (cache and CID map freed)",
            f"RSS {rss_start} kB -> {rss_end} kB after cycle 12 (delta {rss_end - rss_start} kB)")


# ----------------------------------------------------------------------------
# Timing benchmark
# ----------------------------------------------------------------------------

BENCH_C = r'''
#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_CID_H
#include "bp_internal.h"
#include "bp_embedded.h"

typedef struct { uint64_t hits, misses, refines, evictions; size_t entries, bytes, max_entries, max_bytes; } stats_t;
typedef bp_embedded *(*open_fn)(const uint8_t *, size_t);
typedef void (*close_fn)(bp_embedded *);
typedef bool (*draw_fn)(bp_embedded *, int, uint32_t, unsigned, bp_mat, float, float, float, float,
                        bp_blend_mode, const uint8_t *, bp_surface *);
typedef bool (*stats_fn)(const bp_embedded *, stats_t *);

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static uint32_t utf8_next(const unsigned char **pp) {
    const unsigned char *p = *pp;
    uint32_t c = *p++;
    if (c < 0x80) { }
    else if ((c & 0xE0) == 0xC0) { c = ((c & 0x1F) << 6) | (*p++ & 0x3F); }
    else if ((c & 0xF0) == 0xE0) { c = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2; }
    else if ((c & 0xF8) == 0xF0) { c = ((c & 0x07) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3; }
    *pp = p;
    return c;
}

typedef struct { int arg; double adv; } glyph;
typedef struct { int arg; double x, y; } item;

int main(int argc, char **argv) {
    if (argc < 9) { fprintf(stderr, "usage: bench LIB FONT TEXT SIZE FRAMES W H MODE\n"); return 2; }
    const char *libpath = argv[1], *fontpath = argv[2], *text = argv[3];
    double size = atof(argv[4]);
    int frames = atoi(argv[5]), W = atoi(argv[6]), H = atoi(argv[7]);
    int mode_gid = strcmp(argv[8], "gid") == 0;
    if (frames < 1 || W < 16 || H < 16 || size <= 0) return 2;

    FILE *fp = fopen(fontpath, "rb");
    if (!fp) { perror("font"); return 2; }
    fseek(fp, 0, SEEK_END); long flen = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint8_t *fdata = (uint8_t *)malloc((size_t)flen);
    if (!fdata || fread(fdata, 1, (size_t)flen, fp) != (size_t)flen) { fprintf(stderr, "read font failed\n"); return 2; }
    fclose(fp);

    FT_Library libft; FT_Face face;
    if (FT_Init_FreeType(&libft) != 0) return 2;
    if (FT_New_Memory_Face(libft, fdata, (FT_Long)flen, 0, &face) != 0) return 2;
    FT_Select_Charmap(face, FT_ENCODING_UNICODE);
    FT_Bool is_cid = 0;
    FT_Get_CID_Is_Internally_CID_Keyed(face, &is_cid);
    double upem = face->units_per_EM ? (double)face->units_per_EM : 1000.0;

    glyph glyphs[2048];
    int ng = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p && ng < (int)(sizeof(glyphs) / sizeof(glyphs[0]))) {
        uint32_t cp = utf8_next(&p);
        FT_UInt gid = FT_Get_Char_Index(face, (FT_ULong)cp);
        if (!gid) continue;
        FT_UInt cid = gid;
        if (is_cid && FT_Get_CID_From_Glyph_Index(face, gid, &cid) != 0) {
            fprintf(stderr, "FT_Get_CID_From_Glyph_Index failed at gid %u\n", (unsigned)gid);
            return 2;
        }
        if (FT_Load_Glyph(face, gid, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) != 0) continue;
        double adv = (double)face->glyph->metrics.horiAdvance * size / upem;
        if (!(adv > 0.0)) continue;
        glyphs[ng].arg = (int)(mode_gid ? gid : (is_cid ? cid : gid));
        glyphs[ng].adv = adv;
        ng++;
    }
    if (!ng) { fprintf(stderr, "no drawable glyphs in text\n"); return 2; }

    item *items = NULL;
    size_t nitems = 0, cap = 0;
    double margin = 24.0, x = margin, y = margin + size, line_h = size * 1.32;
    int done = 0;
    while (y < H - margin * 0.5 && !done) {
        for (int k = 0; k < ng; k++) {
            double adv = glyphs[k].adv;
            if (x + adv > W - margin) {
                x = margin;
                y += line_h;
                if (y >= H - margin * 0.5) { done = 1; break; }
            }
            if (nitems == cap) {
                cap = cap ? cap * 2 : 8192;
                items = (item *)realloc(items, cap * sizeof(*items));
                if (!items) return 2;
            }
            items[nitems].arg = glyphs[k].arg;
            items[nitems].x = x;
            items[nitems].y = y;
            nitems++;
            x += adv;
        }
    }
    if (!nitems) { fprintf(stderr, "layout produced no glyphs\n"); return 2; }

    void *dl = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (!dl) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }
    open_fn f_open = (open_fn)dlsym(dl, "bp_embedded_open");
    close_fn f_close = (close_fn)dlsym(dl, "bp_embedded_close");
    draw_fn f_draw = (draw_fn)dlsym(dl, "bp_embedded_draw");
    stats_fn f_stats = (stats_fn)dlsym(dl, "bp_embedded_get_stats");
    if (!f_open || !f_close || !f_draw) { fprintf(stderr, "dlsym failed\n"); return 2; }
    bp_embedded *emb = f_open(fdata, (size_t)flen);
    if (!emb) { fprintf(stderr, "bp_embedded_open failed\n"); return 210; }

    uint8_t *buf = (uint8_t *)malloc((size_t)W * (size_t)H * 4);
    if (!buf) return 2;
    bp_surface surf;
    memset(&surf, 0, sizeof(surf));
    surf.w = W; surf.h = H; surf.rgba8_direct = buf;

    double cold = 0.0, best = 1e30, sum = 0.0;
    for (int f = 0; f <= frames; f++) { /* f == 0 fills the cache and is reported as cold */
        memset(buf, 255, (size_t)W * (size_t)H * 4);
        double t0 = now_ms();
        for (size_t i = 0; i < nitems; i++) {
            bp_mat m = { size, 0.0, 0.0, size, items[i].x, items[i].y };
            f_draw(emb, items[i].arg, 0, 0, m, 0.0f, 0.0f, 0.0f, 1.0f, BP_BM_NORMAL, NULL, &surf);
        }
        double dt = now_ms() - t0;
        if (f == 0) cold = dt;
        else { sum += dt; if (dt < best) best = dt; }
    }
    uint64_t hash = 1469598103934665603ull;
    size_t total = (size_t)W * (size_t)H * 4;
    for (size_t i = 0; i < total; i++) { hash ^= buf[i]; hash *= 1099511628211ull; }

    printf("per_frame=%zu frames=%d cold_ms=%.3f best_ms=%.3f mean_ms=%.3f us_per_glyph=%.3f hash=%016llx",
           nitems, frames, cold, best, sum / frames, best * 1000.0 / ((double)nitems * frames),
           (unsigned long long)hash);
    stats_t st;
    if (f_stats && f_stats(emb, &st)) {
        printf(" hits=%llu misses=%llu refines=%llu evictions=%llu entries=%llu bytes=%llu max_entries=%llu max_bytes=%llu",
               (unsigned long long)st.hits, (unsigned long long)st.misses, (unsigned long long)st.refines,
               (unsigned long long)st.evictions, (unsigned long long)st.entries, (unsigned long long)st.bytes,
               (unsigned long long)st.max_entries, (unsigned long long)st.max_bytes);
    }
    printf("\n");
    f_close(emb);
    return 0;
}
'''


def parse_bench_line(line: str) -> dict:
    out: dict = {}
    for tok in line.split():
        if "=" not in tok:
            continue
        k, v = tok.split("=", 1)
        if k == "hash":
            out[k] = int(v, 16)
        else:
            try:
                out[k] = float(v) if "." in v else int(v)
            except ValueError:
                out[k] = v
    return out


class _PdfE2E:
    """Minimal PDF 1.7 writer: one page with a Type0 / CIDFontType0 font whose
    program is FontFile3 /OpenType."""

    def __init__(self) -> None:
        self.objs: list[bytes] = []

    def add(self, body: str, stream: bytes | None = None) -> int:
        if stream is None:
            self.objs.append(body.encode("latin-1"))
        else:
            self.objs.append(b"<<" + body.encode("latin-1") + b" /Length " + str(len(stream)).encode()
                             + b">>\nstream\n" + stream + b"\nendstream")
        return len(self.objs)

    def bytes(self, root: int) -> bytes:
        out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
        offs = []
        for i, body in enumerate(self.objs, 1):
            offs.append(len(out))
            out += f"{i} 0 obj\n".encode() + body + b"\nendobj\n"
        xref = len(out)
        out += f"xref\n0 {len(self.objs) + 1}\n0000000000 65535 f \n".encode()
        for off in offs:
            out += f"{off:010d} 00000 n \n".encode()
        out += (f"trailer\n<< /Size {len(self.objs) + 1} /Root {root} 0 R >>\nstartxref\n{xref}\n%%EOF\n").encode()
        return bytes(out)


def e2e_cid_pdf(font_otf: bytes, cid: int, font_name: str = "SourceHanSansJP-Normal") -> bytes:
    p = _PdfE2E()
    content = f"BT /F1 120 Tf 18 24 Td <{cid:04X}> Tj ET".encode()
    assert p.add("", content) == 1
    assert p.add(f"<< /Type /Font /Subtype /Type0 /BaseFont /{font_name} /Encoding /Identity-H /DescendantFonts [5 0 R] >>") == 2
    assert p.add("<< /Type /Pages /Kids [4 0 R] /Count 1 >>") == 3
    assert p.add("<< /Type /Page /Parent 3 0 R /MediaBox [0 0 200 160] /Resources << /Font << /F1 2 0 R >> >> /Contents 1 0 R >>") == 4
    assert p.add(f"<< /Type /Font /Subtype /CIDFontType0 /BaseFont /{font_name} /CIDSystemInfo << /Registry (Adobe) /Ordering (Japan1) /Supplement 6 >> /FontDescriptor 6 0 R /DW 1000 >>") == 5
    assert p.add(f"<< /Type /FontDescriptor /FontName /{font_name} /Flags 4 /FontBBox [-1000 -1000 3000 2000] /ItalicAngle 0 /Ascent 880 /Descent -120 /CapHeight 700 /StemV 80 /FontFile3 7 0 R >>") == 6
    assert p.add("<< /Subtype /OpenType >>", font_otf) == 7
    assert p.add("<< /Type /Catalog /Pages 3 0 R >>") == 8
    return p.bytes(8)


class _RenderOpts(ctypes.Structure):
    _fields_ = [("num_threads", ctypes.c_int), ("use_viewport", ctypes.c_int),
                ("vx0", ctypes.c_double), ("vy0", ctypes.c_double),
                ("vx1", ctypes.c_double), ("vy1", ctypes.c_double),
                ("bg_rgba", ctypes.c_uint32), ("font_dir", ctypes.c_char_p)]


def test_e2e_public_api(s, libpath, fonts, raw, ft):
    """Optional: renders a CIDFontType0 PDF through a full engine build."""
    s.section("Optional end-to-end: CIDFontType0 + FontFile3/OpenType through the public API")
    if "cid_cff" not in raw:
        s.skip("e2e public API", "no CID CFF font")
        return
    try:
        lib = ctypes.CDLL(str(libpath))
        lib.bp_open_memory.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t]
        lib.bp_open_memory.restype = ctypes.c_void_p
        lib.bp_close.argtypes = [ctypes.c_void_p]
        lib.bp_close.restype = None
        lib.bp_render_page.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                        ctypes.POINTER(_RenderOpts), ctypes.c_void_p]
        lib.bp_render_page.restype = ctypes.c_int
    except (OSError, AttributeError) as exc:
        s.check(False, "load public engine library and its entry points", str(exc))
        return
    W, H = 400, 320
    fname = Path(fonts["cid_cff"]).stem
    ref = ft["cid_cff"]

    def render(cid: int) -> bytes:
        data = e2e_cid_pdf(raw["cid_cff"], cid, fname)
        buf = ctypes.create_string_buffer(data, len(data))
        err = ctypes.create_string_buffer(256)
        doc = lib.bp_open_memory(ctypes.cast(buf, ctypes.c_void_p), len(data), err, 256)
        if not doc:
            raise RuntimeError(f"bp_open_memory failed: {err.value!r}")
        out = (ctypes.c_uint8 * (W * H * 4))()
        opts = _RenderOpts(1, 0, 0, 0, 0, 0, 0xFFFFFFFF, None)
        rc = lib.bp_render_page(doc, 0, W, H, ctypes.byref(opts), out)
        lib.bp_close(doc)
        if rc != 0:
            raise RuntimeError(f"bp_render_page rc={rc}")
        return ctypes.string_at(out, W * H * 4)

    def ink_bbox(img: bytes):
        xs: list[int] = []
        ys: list[int] = []
        for y in range(H):
            row = img[y * W * 4:(y + 1) * W * 4]
            if min(row[0::4]) < 128:
                for x in range(W):
                    if row[x * 4] < 128:
                        xs.append(x)
                        ys.append(y)
        return (min(xs), min(ys), max(xs), max(ys)) if xs else None

    try:
        ch = next((c for c in "日あ語の漢" if ref.cid_for_char(c) is not None
                   and ref.cid_for_char(c) != ref.gid_for_char(c)), None)
        if ch is None:
            s.skip("e2e public API", "no character with CID != glyph index in this font")
            return
        cid, gid = ref.cid_for_char(ch), ref.gid_for_char(ch)
        img_cid = render(cid)
        img_gid_as_cid = render(gid)
        bb = ink_bbox(img_cid)
        s.check(img_cid != img_gid_as_cid,
                "CIDFontType0 page draws the glyph for the CID, not for that number used as a glyph index",
                f"{ch!r}: CID {cid} vs glyph index {gid}; ink boxes {bb} vs {ink_bbox(img_gid_as_cid)}")
        s.check(bb is not None and 24 <= bb[0] < 140 and 250 <= bb[3] <= 295 and 120 <= bb[2] - bb[0] <= 260,
                "CID glyph lands in the expected text box (120 pt at 2 px/pt, baseline y=272 px)",
                f"ink bbox {bb}")
        a_cid = ref.cid_for_char("A")
        if a_cid is not None:
            bb_a = ink_bbox(render(a_cid))
            ok_a = (bb_a is not None and 30 <= bb_a[0] <= 48 and 264 <= bb_a[3] <= 276
                    and 160 <= bb_a[3] - bb_a[1] <= 190)
            s.check(ok_a, "Latin CID renders as 'A' (cap height about 0.73 em above the baseline)", f"ink bbox {bb_a}")
    except Exception as exc:  # noqa: BLE001
        s.check(False, "public-API CIDFontType0 rendering", str(exc))


def test_benchmark(s, fonts, libs, reps: int):
    s.section(f"Speed vs {REF_NAME} isolated build (same compiler flags, same text layout)")
    bench = libs["bench"]
    pin: list[str] = []
    if shutil.which("taskset") and hasattr(os, "sched_getaffinity"):
        cpus = sorted(os.sched_getaffinity(0))
        if cpus:
            cand = ["taskset", "-c", str(cpus[min(len(cpus) - 1, 4)])]
            try:
                if subprocess.run([*cand, "true"], capture_output=True).returncode == 0:
                    pin = cand
            except Exception:  # noqa: BLE001
                pin = []

    def run_one(lib: str, kind: str, text: str, size: int, frames: int, w: int, h: int, mode: str):
        cmd = [*pin, bench, lib, str(fonts[kind]), text, str(size), str(frames), str(w), str(h), mode]
        proc = subprocess.run(cmd, capture_output=True, text=True)
        if proc.returncode != 0:
            raise RuntimeError(f"bench failed ({proc.returncode}): {proc.stderr.strip()}")
        return parse_bench_line(proc.stdout.strip().splitlines()[-1])

    workloads = [
        # name, font kind, text, size px, frames, W, H
        ("cid_cff Page 18px", "cid_cff", JP_TEXT, 18, 8, 1000, 1400),
        ("cid_cff Page 10px (dense)", "cid_cff", JP_TEXT, 10, 8, 1000, 1400),
        ("cid_identity Page 18px", "cid_identity", JP_TEXT, 18, 8, 1000, 1400),
        ("truetype Page 18px", "ttf", EN_TEXT, 18, 8, 1000, 1400),
        ("cff_named Page 18px", "cff", EN_TEXT, 18, 8, 1000, 1400),
    ]
    s.info("bench pinning", " ".join(pin) if pin else "none")
    ref_ms = f"{REF_NAME} ms"
    cold_hdr = f"cold {REF_NAME}/new"
    us_hdr = f"us/glyph {REF_NAME}/new"
    print(f"  {'workload':28s} {ref_ms:>12s} {'new ms':>9s} {'speedup':>8s} {cold_hdr:>18s} "
          f"{us_hdr:>22s} {'hits':>7s} {'misses':>7s} {'refines':>7s} {'entries':>7s} {'bytes':>8s}")
    for name, kind, text, size, frames, w, h in workloads:
        if kind not in fonts:
            s.skip(f"bench {name}", f"font {kind} unavailable")
            continue
        runs_b, runs_n = [], []
        try:
            for _ in range(reps):
                # 4bdb5cc renders real glyph indices; candidate renders CIDs for
                # CID-keyed faces (mode picks those) - same layout and glyphs.
                runs_b.append(run_one(libs["base"], kind, text, size, frames, w, h, "gid"))
                runs_n.append(run_one(libs["new"], kind, text, size, frames, w, h, "cid"))
        except Exception as exc:  # noqa: BLE001
            s.check(False, f"benchmark {name} ran", str(exc))
            continue
        bb = min(r["best_ms"] for r in runs_b)
        nb = min(r["best_ms"] for r in runs_n)
        cold_b = min(r["cold_ms"] for r in runs_b)
        cold_n = min(r["cold_ms"] for r in runs_n)
        speedup = bb / nb if nb > 0 else 0.0
        rn = runs_n[0]
        hashes_ok = all(r["hash"] == runs_b[0]["hash"] for r in runs_b + runs_n)
        print(f"  {name:28s} {bb:9.3f} {nb:9.3f} {speedup:7.2f}x {cold_b:7.2f}/{cold_n:7.2f} "
              f"{bb * 1000.0 / (rn['per_frame'] * frames):9.2f}/{rn['us_per_glyph']:8.2f} "
              f"{rn.get('hits', -1):7d} {rn.get('misses', -1):7d} {rn.get('refines', -1):7d} "
              f"{rn.get('entries', -1):7d} {rn.get('bytes', -1):8d}")
        s.check(hashes_ok, f"benchmark {name}: pixel hash identical between {REF_NAME} ({libs['base'].rsplit('/', 1)[-1]}) and candidate",
                f"hash={rn['hash']:016x}, {rn['per_frame']} glyphs/frame x {frames} frames")
        s.check(rn.get("hits", 0) > 0, f"benchmark {name}: candidate serves repeated glyphs from the cache",
                f"hits={rn.get('hits', 0)} misses={rn.get('misses', 0)} refines={rn.get('refines', 0)}")
        s.check(rn.get("hits", 0) + rn.get("misses", 0) == rn["per_frame"] * (frames + 1),
                f"benchmark {name}: hits+misses covers every draw (warm-up + timed frames)",
                f"{rn.get('hits', 0)}+{rn.get('misses', 0)} == {rn['per_frame']} x {frames + 1}")
        if "max_bytes" in rn:
            s.check(rn["entries"] <= rn["max_entries"] and rn["bytes"] <= rn["max_bytes"],
                    f"benchmark {name}: cache within bounds", f"entries={rn['entries']} bytes={rn['bytes']}")
        s.check(nb <= bb * 1.02, f"benchmark {name}: candidate is not slower than {REF_NAME}",
                f"{REF_NAME} {bb:.3f} ms, candidate {nb:.3f} ms ({speedup:.2f}x)")
        if kind == "cid_cff" and size == 18:
            s.check(speedup >= 1.15, f"benchmark {name}: repeated CID-CFF text is clearly faster than {REF_NAME}",
                    f"{speedup:.2f}x")
        s.info(f"cold frame (cache filling) {name}", f"{REF_NAME} {cold_b:.2f} ms, candidate {cold_n:.2f} ms")


# ----------------------------------------------------------------------------
# Main
# ----------------------------------------------------------------------------


def main() -> int:
    global REF_NAME
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--keep", action="store_true", help="keep the scratch build directory")
    ap.add_argument("--workdir", default=str(ROOT / ".tmp" / "embedded_cff_test"))
    ap.add_argument("--no-bench", action="store_true", help="skip the timing benchmark")
    ap.add_argument("--quick", action="store_true", help="skip whole-charset stress and leak loop")
    ap.add_argument("--reps", type=int, default=3, help="timing repetitions per workload")
    ap.add_argument("--jobs", type=int, default=min(16, os.cpu_count() or 4))
    ap.add_argument("--font-cid-cff", default=None)
    ap.add_argument("--font-cid-identity", default=None)
    ap.add_argument("--font-ttf", default=None)
    ap.add_argument("--font-cff", default=None)
    ap.add_argument("--e2e-lib", default=None,
                    help="optional full engine shared library (e.g. build/libkret_pdf_engine.so) "
                         "for an end-to-end CIDFontType0 PDF check through the public API")
    args = ap.parse_args()

    suite = Suite()
    work = Path(args.workdir)
    libs = None
    ft_fonts: dict[str, FreeTypeFace] = {}
    try:
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True)
        explicit = {
            "cid_cff": args.font_cid_cff, "cid_identity": args.font_cid_identity,
            "ttf": args.font_ttf, "cff": args.font_cff,
        }
        suite.section("Fonts and isolated reference build")
        fonts, ft_fonts = locate_fonts(suite, explicit)
        ib = IsolatedBuild(ROOT, work)
        libs = ib.build(args.jobs)
        w = libs["warnings"]
        suite.info("build dir", str(work))
        if ib.historical:
            REF_NAME = "4bdb5cc"
            suite.info("historical comparison",
                       "available: reference is the pinned 4bdb5cc baseline from read-only git archive/git show")
        else:
            REF_NAME = "local raw-glyph reference"
            suite.skip("historical 4bdb5cc comparison",
                       f"unavailable ({ib.fallback_reason}); every check runs against the archive's own "
                       "uncached raw-glyph-index reference instead")
            suite.info("reference baseline",
                       "local uncached raw-glyph-index reference; historical 4bdb5cc comparison UNAVAILABLE")
        suite.check(w.get("embedded-new", "") == "" and w.get("embedded-slots", "") == ""
                    and w.get("embedded-tiny", "") == "" and w.get("embedded-stub", "") == "",
                    "candidate bp_embedded.c compiles warning-free with -Wall -Wextra",
                    "no warnings" if not any(w.get(k) for k in ("embedded-new", "embedded-slots", "embedded-tiny", "embedded-stub"))
                    else w.get("embedded-new", "")[:300])
        if w.get("embedded-head", ""):
            suite.info(f"{REF_NAME} bp_embedded.c compile warnings (baseline, informational)",
                       w["embedded-head"].splitlines()[0][:160])

        raw = {k: Path(p).read_bytes() for k, p in fonts.items()}

        new_engine, base_engine = test_cid_mapping(suite, fonts, ft_fonts, libs, raw)
        test_cid_draw_equivalence(suite, fonts, ft_fonts, libs, raw, new_engine, base_engine)
        test_cache_tolerance(suite, fonts, ft_fonts, libs, raw, new_engine, base_engine)
        test_zoomout_quality(suite, fonts, ft_fonts, raw, new_engine, base_engine)
        test_non_cid_fonts(suite, fonts, ft_fonts, libs, raw, new_engine, base_engine)
        test_raw_cid_cff(suite, fonts, ft_fonts, raw, new_engine, base_engine)
        test_cache_contract(suite, fonts, ft_fonts, libs, raw, new_engine, base_engine)
        test_cache_small_variants(suite, fonts, ft_fonts, libs, raw, new_engine, base_engine)
        test_cache_default_stress(suite, fonts, ft_fonts, libs, raw, new_engine, base_engine, args.quick)
        test_stub_build(suite, libs)
        test_leak_loop(suite, fonts, ft_fonts, libs, raw, new_engine, base_engine, args.quick)
        if not args.no_bench:
            test_benchmark(suite, fonts, libs, max(1, args.reps))
        else:
            suite.skip("benchmark", "--no-bench")
        if args.e2e_lib:
            test_e2e_public_api(suite, Path(args.e2e_lib), fonts, raw, ft_fonts)
        else:
            suite.skip("e2e public API", "pass --e2e-lib PATH to a built libkret_pdf_engine to run it")
    finally:
        if libs is not None and not args.keep:
            # keep the build dir only if failures happened or --keep was given
            if not suite.failed and work.exists():
                shutil.rmtree(work, ignore_errors=True)
        elif args.keep:
            print(f"\nkept scratch build directory: {work}")

    print("\n== Summary")
    print(f"  passed={suite.passed} failed={len(suite.failed)} skipped={len(suite.skipped)}")
    for name, why in suite.skipped:
        print(f"  skipped: {name} ({why})")
    for name in suite.failed:
        print(f"  failed:  {name}")
    print("\nCaller contract (src/bp_font.c, outside this component):")
    print("  - CIDFontType0: load FontFile3 (CIDFontType0C or OpenType CFF) and pass the CID as")
    print("    bp_embedded_draw()'s gid; do not route it through CIDToGIDMap.")
    print("  - CIDFontType2: keep the CIDToGIDMap / Identity glyph-index path (TrueType).")
    print("  - --e2e-lib PATH runs the optional public-API check of that wiring.")
    return 1 if suite.failed else 0


if __name__ == "__main__":
    sys.exit(main())
