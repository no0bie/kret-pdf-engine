#!/usr/bin/env python3
"""Regression test: native Type 3 (CharProcs) font rendering in the C renderer.

Builds a generated Type 3 bar-chart PDF and an independent reference PDF that
draws the very same glyph artwork as plain Form XObjects placed with matrices
computed here in Python (no Type 3 fonts at all).  The engine must render both
identically through every content-stream path (serial buffer, content reader,
parallel replay and banded), and its chart render is also compared with
Ghostscript and Poppler when those tools are installed.

Focused cases then cover the FontMatrix, Encoding variants (/Differences,
BaseEncoding, WinAnsi/MacRoman/Symbol/Standard names), resource inheritance
(font /Resources vs Tf context vs form /Resources), inherited and glyph-local
clipping, graphics-state inheritance/override, text-state operators, text
rendering modes 0-7 (only mode 3 affects Type 3 text), d0/d1 width fallback,
recursion bounding and the unsupported-font fallback.

Usage: python3 tests/type3.py /path/to/libkret_pdf_engine.so [--dump DIR]
"""
import ctypes as C
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

# ----------------------------------------------------------------------------
# PDF writer (uncompressed unless asked)
# ----------------------------------------------------------------------------


class PDF:
    def __init__(self):
        self.objs = [b""]

    def reserve(self):
        self.objs.append(b"")
        return len(self.objs) - 1

    def set(self, num, body):
        self.objs[num] = body if isinstance(body, bytes) else body.encode("latin-1")

    def add(self, body):
        self.objs.append(body if isinstance(body, bytes) else body.encode("latin-1"))
        return len(self.objs) - 1

    def add_stream(self, data, extra="", flate_level=None):
        raw = data if isinstance(data, bytes) else data.encode("latin-1")
        extra = extra.strip()
        if flate_level is not None:
            raw = zlib.compress(raw, flate_level)
            extra = "/Filter /FlateDecode " + extra
        head = f"<< /Length {len(raw)} {extra} >>\nstream\n".encode("latin-1")
        return self.add(head + raw + b"\nendstream")

    def build(self, root_id):
        out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
        offsets = [0] * len(self.objs)
        for i in range(1, len(self.objs)):
            offsets[i] = len(out)
            out += f"{i} 0 obj\n".encode("latin-1") + self.objs[i] + b"\nendobj\n"
        xref = len(out)
        out += f"xref\n0 {len(self.objs)}\n".encode("latin-1") + b"0000000000 65535 f \n"
        for i in range(1, len(self.objs)):
            out += f"{offsets[i]:010d} 00000 n \n".encode("latin-1")
        out += (f"trailer\n<< /Size {len(self.objs)} /Root {root_id} 0 R >>\n"
                f"startxref\n{xref}\n%%EOF\n").encode("latin-1")
        return bytes(out)


def fnum(x):
    x = float(x)
    if x.is_integer():
        return str(int(x))
    return f"{x:.8g}"


def farr(vals):
    return "[" + " ".join(fnum(v) for v in vals) + "]"


def fmt_mat(m):
    return " ".join(f"{v:.8g}" for v in m)


def finish_doc(pdf, w, h, resources_id, content_id):
    pages = pdf.reserve()
    page = pdf.reserve()
    cat = pdf.add(f"<< /Type /Catalog /Pages {pages} 0 R >>")
    pdf.set(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    pdf.set(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 {fnum(w)} {fnum(h)}] "
                   f"/Resources {resources_id} 0 R /Contents {content_id} 0 R >>")
    return pdf.build(cat)


# ----------------------------------------------------------------------------
# Independent 2D matrices and text-positioning model for the reference PDF
# ----------------------------------------------------------------------------

IDENT = (1.0, 0.0, 0.0, 1.0, 0.0, 0.0)


def mat_mul(m1, m2):
    """Composite that applies m1 first, then m2: p -> (p*m1)*m2."""
    a1, b1, c1, d1, e1, f1 = m1
    a2, b2, c2, d2, e2, f2 = m2
    return (a1 * a2 + b1 * c2, a1 * b2 + b1 * d2,
            c1 * a2 + d1 * c2, c1 * b2 + d1 * d2,
            e1 * a2 + f1 * c2 + e2, e1 * b2 + f1 * d2 + f2)


def chain(*ms):
    out = ms[0]
    for m in ms[1:]:
        out = mat_mul(out, m)
    return out


def tr(x, y=0.0):
    return (1.0, 0.0, 0.0, 1.0, float(x), float(y))


class TextSim:
    """Independent re-implementation of PDF text positioning (ISO 32000 9.4) used
    only to place glyph artwork in the no-Type3 reference PDF:

        glyph->device = FontMatrix . [Tfs 0; 0 Tfs] . T(pen,0)
                        . [Th 0; 0 1; 0 Trise] . Tm . CTM
        pen += w0*Tfs + Tc + Tw[code==32];  Tj/TJ numbers move Tm by -n/1000*Tfs*Th
        T* / ' / " advance the line by -TL; Tz = Th*100; Ts = Trise

    fonts: name -> {fm, w0: {code: glyph_w*fm.a}, forms: {code: XObject name}}.
    """

    def __init__(self, out, fonts):
        self.out = out
        self.fonts = fonts
        self.tm = IDENT
        self.tlm = IDENT
        self.font = None
        self.size = 0.0
        self.tc = 0.0
        self.tw = 0.0
        self.th = 1.0
        self.rise = 0.0
        self.leading = 0.0

    def BT(self):
        self.tm = IDENT
        self.tlm = IDENT

    def Tf(self, name, size):
        self.font = self.fonts[name]
        self.size = float(size)

    def Td(self, tx, ty):
        self.tlm = mat_mul(tr(tx, ty), self.tlm)
        self.tm = self.tlm

    def TD(self, tx, ty):
        self.leading = -ty
        self.Td(tx, ty)

    def Tstar(self):
        self.Td(0.0, -self.leading)

    def Tm(self, m):
        self.tm = tuple(float(v) for v in m)
        self.tlm = self.tm

    def Tc(self, v):
        self.tc = float(v)

    def Tw(self, v):
        self.tw = float(v)

    def Tz(self, v):
        self.th = float(v) / 100.0

    def TL(self, v):
        self.leading = float(v)

    def Ts(self, v):
        self.rise = float(v)

    def _codes(self, codes):
        f = self.font
        fs = self.size
        pen = 0.0
        for code in bytes(codes):
            form = f["forms"].get(code)
            if fs != 0.0 and form:
                fs_m = (fs, 0.0, 0.0, fs, 0.0, 0.0)
                local = (self.th, 0.0, 0.0, 1.0, 0.0, self.rise)
                g = chain(f["fm"], fs_m, tr(pen, 0.0), local, self.tm, IDENT)
                self.out.append(f"q {fmt_mat(g)} cm /{form} Do Q")
            pen += f["w0"].get(code, 0.0) * fs + self.tc + (self.tw if code == 32 else 0.0)
        self.tm = mat_mul(tr(pen * self.th), self.tm)

    def Tj(self, codes):
        self._codes(codes)

    def TJ(self, items):
        for it in items:
            if isinstance(it, (bytes, bytearray)):
                self._codes(it)
            else:
                self.tm = mat_mul(tr(-(float(it) / 1000.0) * self.size * self.th), self.tm)

    def quote(self, codes):
        self.Tstar()
        self._codes(codes)

    def dquote(self, aw, ac, codes):
        self.tw = float(aw)
        self.tc = float(ac)
        self.Tstar()
        self._codes(codes)


def circle_art(cx, cy, r):
    k = 0.5522847498307936
    return (f"{cx + r:.4f} {cy:.4f} m "
            f"{cx + r:.4f} {cy + k * r:.4f} {cx + k * r:.4f} {cy + r:.4f} {cx:.4f} {cy + r:.4f} c "
            f"{cx - k * r:.4f} {cy + r:.4f} {cx - r:.4f} {cy + k * r:.4f} {cx - r:.4f} {cy:.4f} c "
            f"{cx - r:.4f} {cy - k * r:.4f} {cx - k * r:.4f} {cy - r:.4f} {cx:.4f} {cy - r:.4f} c "
            f"{cx + k * r:.4f} {cy - r:.4f} {cx + r:.4f} {cy - k * r:.4f} {cx + r:.4f} {cy:.4f} c")


def add_t3_font(pdf, glyphs, fm=None, widths=None, first=0, encoding=None, bbox=(0, 0, 1000, 1000),
                extra=""):
    """glyphs: list of (name, width_decl, art).  width_decl like '500 0 d0'."""
    cp = []
    for gname, wdecl, art in glyphs:
        body = (wdecl + "\n" + art) if wdecl else art
        sid = pdf.add_stream(body)
        cp.append(f"/{gname} {sid} 0 R")
    parts = ["/Type /Font", "/Subtype /Type3", f"/FontBBox {farr(bbox)}"]
    if fm is not None:
        parts.append(f"/FontMatrix {farr(fm)}")
    parts.append("/CharProcs << " + " ".join(cp) + " >>")
    if encoding is not None:
        parts.append(encoding if encoding.lstrip().startswith("/Encoding") else "/Encoding " + encoding)
    if widths is not None:
        parts.append(f"/FirstChar {first} /LastChar {first + len(widths) - 1} /Widths {farr(widths)}")
    if extra:
        parts.append(extra)
    return pdf.add("<< " + " ".join(p for p in parts if p) + " >>")


def add_ref_form(pdf, art, bbox, res_id=None):
    extra = f"/Type /XObject /Subtype /Form /FormType 1 /BBox {farr(bbox)}"
    if res_id is not None:
        extra += f" /Resources {res_id} 0 R"
    return pdf.add_stream(art, extra)


# ----------------------------------------------------------------------------
# Engine (public C API) and comparison helpers
# ----------------------------------------------------------------------------


class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double),
                ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


def load_api(lib_path):
    lib = C.CDLL(os.path.abspath(lib_path))
    lib.bp_version.argtypes, lib.bp_version.restype = [], C.c_char_p
    lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.bp_open_memory.restype = C.c_void_p
    lib.bp_close.argtypes, lib.bp_close.restype = [C.c_void_p], None
    lib.bp_page_count.argtypes, lib.bp_page_count.restype = [C.c_void_p], C.c_int
    lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int,
                                   C.POINTER(RenderOpts), C.POINTER(C.c_uint8)]
    lib.bp_render_page.restype = C.c_int
    return lib


ENV_KEYS = ("KRET_PDF_THREADS", "KRET_PDF_MEM_MB")


def engine_render(lib, pdf_bytes, w, h, env=None):
    saved = {k: os.environ.get(k) for k in ENV_KEYS}
    try:
        for k in ENV_KEYS:
            os.environ.pop(k, None)
        for k, v in (env or {}).items():
            os.environ[k] = str(v)
        err = C.create_string_buffer(512)
        doc = lib.bp_open_memory(pdf_bytes, len(pdf_bytes), err, len(err))
        if not doc:
            raise AssertionError("bp_open_memory failed: " + err.value.decode("utf-8", "replace"))
        try:
            assert lib.bp_page_count(doc) == 1
            opts = RenderOpts()
            opts.num_threads = 0
            opts.bg_rgba = 0
            buf = (C.c_uint8 * (w * h * 4))()
            t0 = time.monotonic()
            rc = lib.bp_render_page(doc, 0, w, h, C.byref(opts), buf)
            elapsed = time.monotonic() - t0
            assert rc == 0, f"bp_render_page returned {rc}"
            return bytes(buf), elapsed
        finally:
            lib.bp_close(doc)
    finally:
        for k, v in saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v


def rgba_stats(a, b):
    """(mean abs channel diff, max channel diff, fraction of pixels with a channel diff > 32, same)."""
    if a == b:
        return 0.0, 0, 0.0, True
    total = 0
    mx = 0
    big = 0
    npx = len(a) // 4
    for i in range(0, len(a), 4):
        d0 = a[i] - b[i]
        d1 = a[i + 1] - b[i + 1]
        d2 = a[i + 2] - b[i + 2]
        d3 = a[i + 3] - b[i + 3]
        d0 = d0 if d0 >= 0 else -d0
        d1 = d1 if d1 >= 0 else -d1
        d2 = d2 if d2 >= 0 else -d2
        d3 = d3 if d3 >= 0 else -d3
        d = d0 if d0 >= d1 else d1
        if d2 > d:
            d = d2
        if d3 > d:
            d = d3
        total += d
        if d > mx:
            mx = d
        if d > 32:
            big += 1
    return total / npx, mx, big / npx, False


def rgb_stats(rgba, rgb):
    """Compare engine RGBA bytes against RGB bytes (255 alpha)."""
    total = 0
    mx = 0
    big = 0
    npx = len(rgba) // 4
    for i in range(0, len(rgba), 4):
        j = (i // 4) * 3
        d0 = rgba[i] - rgb[j]
        d1 = rgba[i + 1] - rgb[j + 1]
        d2 = rgba[i + 2] - rgb[j + 2]
        d0 = d0 if d0 >= 0 else -d0
        d1 = d1 if d1 >= 0 else -d1
        d2 = d2 if d2 >= 0 else -d2
        d = d0 if d0 >= d1 else d1
        if d2 > d:
            d = d2
        total += d
        if d > mx:
            mx = d
        if d > 48:
            big += 1
    return total / npx, mx, big / npx


# Tolerances engine(Type3) vs engine(reference PDF).  The reference places glyph artwork as
# Form XObjects, which this engine rasterizes through its offscreen form cache, so antialiased
# edges pick up a sub-pixel resampling fringe (measured: mean ~0.32, ~0.24% of pixels > 32 levels,
# max ~93).  Wrong glyphs, colours, matrices or widths are orders of magnitude larger (the
# black-instead-of-inherited-colour bar measured mean 2.86 and 1.8% of pixels > 32).
REF_MEAN = 0.5
REF_BIG_FRAC = 0.004
REF_MAX = 110
# Tolerances engine vs external renderers (different antialiasing and edge coverage rules).
EXT_MEAN = 0.9
EXT_BIG_FRAC = 0.006


def check_pair(name, lib, pdf, refpdf, w, h, env=None, exact=False):
    got, elapsed = engine_render(lib, pdf, w, h, env)
    ref, _ = engine_render(lib, refpdf, w, h, None)
    mean, mx, big, same = rgba_stats(got, ref)
    info = f"{name}: engine vs independent reference mean={mean:.4f} max={mx} big={big:.5f} ({elapsed:.3f}s)"
    if exact:
        assert same, info + "  [expected pixel-identical]"
    else:
        assert mean <= REF_MEAN and big <= REF_BIG_FRAC and mx <= REF_MAX, info
    print("  ok  " + info)
    return got


def read_ppm(path):
    data = Path(path).read_bytes()
    pos = 0
    toks = []
    while len(toks) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while data[pos:pos + 1] not in (b"\n", b"\r", b""):
                pos += 1
            continue
        start = pos
        while not data[pos:pos + 1].isspace():
            pos += 1
        toks.append(data[start:pos])
    pos += 1
    assert toks[0] == b"P6", f"not a binary PPM: {toks[0]!r}"
    w, h, mxv = int(toks[1]), int(toks[2]), int(toks[3])
    assert mxv == 255
    pix = data[pos:pos + w * h * 3]
    assert len(pix) == w * h * 3, "truncated PPM"
    return w, h, pix


# ----------------------------------------------------------------------------
# The generated Type 3 chart
# ----------------------------------------------------------------------------

CHART_W, CHART_H = 420.0, 300.0
CHART_SCALE = 2
CHART_PX_W, CHART_PX_H = int(CHART_W * CHART_SCALE), int(CHART_H * CHART_SCALE)

FM_BAR = (0.001, 0.0, 0.0, 0.001, 0.0, 0.0)
FM_LABEL = (0.02, 0.0, 0.0, 0.02, 0.0, 0.0)

# glyph artwork shared by the Type 3 CharProcs and by the reference XObjects
MARK_ART = ("0.98 0.98 0.95 rg " + circle_art(200, 200, 170) +
            " f 0.45 0.2 0.6 rg 200 330 m 345 75 l 55 75 l f")
BAR_ART = {
    "bar1": "15 w 0 0 800 500 re B",  # inherits fill + stroke colours (line width also set in page state)
    "bar2": "0.96 0.56 0.12 rg 0 0 800 1000 re f /GA50 gs 1 1 1 rg 0 650 800 350 re f",
    "bar3": ("0 0 800 1357 re W n 1 0.78 0.1 rg " + circle_art(400, 540, 640) +
             " f 0.12 0.32 0.62 rg " + circle_art(400, 330, 230) + " f"),
    "bar4": ("0.16 0.55 0.34 rg 0 0 800 1857 re f "
             "q 0.85 0 0 0.85 40 1350 cm /FmMark Do Q"),
}
BAR_CODES = {"bar1": 1, "bar2": 2, "bar3": 3, "bar4": 4}
BAR_WIDTHS = [1000, 1000, 1000, 1000]

SEGMENTS = {
    "A": (40, 500, 320, 60), "B": (320, 290, 60, 230), "C": (320, 40, 60, 230),
    "D": (40, 0, 320, 60), "E": (40, 40, 60, 230), "F": (40, 290, 60, 230),
    "G": (40, 260, 320, 60),
}
DIGIT_SEGS = {
    "zero": "ABCDEF", "one": "BC", "two": "ABGED", "three": "ABGCD", "four": "FGBC",
    "five": "AFGCD", "six": "AFGECD", "seven": "ABC", "eight": "ABCDEFG", "nine": "ABCDFG",
}
DIGITS = ["zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine"]


def digit_art(segs):
    return " ".join(f"{SEGMENTS[s][0]} {SEGMENTS[s][1]} {SEGMENTS[s][2]} {SEGMENTS[s][3]} re"
                    for s in segs) + " f"


LABEL_GLYPHS = [("space", "600 0 d0", ""), ("hyphen", "600 0 d0", "60 240 360 80 re f"),
                ("period", "600 0 d0", "60 0 140 80 re f")]
for _i, _nm in enumerate(DIGITS):
    # "zero" uses d1 (with a glyph bbox) so both d0 and d1 are exercised.
    _wd = "600 0 0 0 380 560 d1" if _nm == "zero" else "600 0 d0"
    LABEL_GLYPHS.append((_nm, _wd, digit_art(DIGIT_SEGS[_nm])))
LABEL_NAMES = {32: "space", 45: "hyphen", 46: "period"}
for _i, _nm in enumerate(DIGITS):
    LABEL_NAMES[48 + _i] = _nm


def chart_decor():
    """Shared background, plot clip, grid and axes (ordinary graphics operators)."""
    ops = ["0.97 0.97 0.95 rg", "0 0 420 300 re f",
           "q", "45 45 305 128 re W n",
           "0.82 0.82 0.82 RG", "1 w"]
    for y in (50, 80.5, 111, 141.5, 172):
        ops.append(f"55 {fnum(y)} m 350 {fnum(y)} l S")
    ops += ["0.25 0.25 0.25 RG", "1.5 w", "55 50 m 350 50 l S", "54 50 m 54 172 l S"]
    return ops


# chart layout (pen positions derived from the spec's advance rules)
BAR_TM = (1.0, 0.0, 0.0, 1.0, 55.0, 50.0)
BAR_TJ = [b"\x01\x02", -100, b"\x03\x04"]        # +7pt kerning after glyph 2
LABEL_SHOWS = [("3138", 63.0, 22.0), ("3432", 133.0, 22.0),
               ("3637", 210.0, 22.0), ("3935", 280.0, 22.0)]
TITLE_TM = (1.0, 0.0, 0.0, 1.0, 60.0, 260.0)
ROT_TM = (0.0, -1.0, 1.0, 0.0, 30.0, 170.0)
CHART_FONTS = {
    "FBar": {"fm": FM_BAR, "forms": {BAR_CODES[n]: f"R_{n}" for n in BAR_ART},
             "w0": {c: 1000 * FM_BAR[0] for c in (1, 2, 3, 4)}},
    "FLabel": {"fm": FM_LABEL, "forms": {c: f"R_lbl_{c}" for c in LABEL_NAMES},
               "w0": {c: 600 * FM_LABEL[0] for c in range(256)}},
}


def chart_t3_content():
    """Real Type 3 chart content: the text shows use the CharProcs."""
    t3 = chart_decor()
    t3.append("0.85 0.2 0.1 RG 0.05 0.2 0.5 rg")
    t3.append("BT /FBar 70 Tf 15 w 1 0 0 1 55 50 Tm [<0102> -100 <0304>] TJ ET")
    t3.append("Q")
    t3.append("0.1 0.1 0.1 rg")
    for hexs, x, y in LABEL_SHOWS:
        t3.append(f"BT /FLabel 2 Tf 1 0 0 1 {fnum(x)} {fnum(y)} Tm <{hexs}> Tj ET")
    t3.append("BT /FLabel 2.5 Tf 140 Tz 3 Tc 40 Tw 1 0 0 1 60 260 Tm <3230203234> Tj ET")
    t3.append("BT /FLabel 2 Tf 0 -1 1 0 30 170 Tm <313030> Tj ET")
    return "\n".join(t3)


def chart_ref_content():
    """Reference content: identical graphics, glyphs placed as plain Form XObjects."""
    sim = TextSim([], CHART_FONTS)
    out = []

    def flush():
        out.extend(sim.out)
        sim.out = []

    out.extend(chart_decor())
    out.append("0.85 0.2 0.1 RG 0.05 0.2 0.5 rg")
    sim.BT()
    sim.Tf("FBar", 70)
    sim.Tm(BAR_TM)
    sim.TJ(BAR_TJ)
    flush()
    out.append("Q")
    out.append("0.1 0.1 0.1 rg")
    for hexs, x, y in LABEL_SHOWS:
        sim.BT()
        sim.Tf("FLabel", 2)
        sim.Tm((1.0, 0.0, 0.0, 1.0, x, y))
        sim.Tj(bytes.fromhex(hexs))
        flush()
    sim.BT()
    sim.Tf("FLabel", 2.5)
    sim.Tz(140)
    sim.Tc(3)
    sim.Tw(40)
    sim.Tm(TITLE_TM)
    sim.Tj(b"20 24")
    flush()
    sim.BT()
    sim.Tf("FLabel", 2)
    sim.Tm(ROT_TM)
    sim.Tj(b"100")
    flush()
    return "\n".join(out)


def build_chart(padding=None, flate_level=None, reference=False, pad_seed=7):
    """Build the Type 3 chart PDF or its no-Type3 reference PDF.

    padding: extra comment bytes prepended to the content stream.
    flate_level: if not None, compress the content stream with zlib at this level.
    """
    pdf = PDF()
    res = pdf.reserve()
    ga = pdf.add("<< /Type /ExtGState /ca 0.5 /CA 0.5 >>")
    mark = add_ref_form(pdf, MARK_ART, (0, 0, 400, 400))
    if not reference:
        fbar = add_t3_font(
            pdf, [(nm, "1000 0 d0", BAR_ART[nm]) for nm in ("bar1", "bar2", "bar3", "bar4")],
            fm=FM_BAR, widths=BAR_WIDTHS, first=1,
            encoding="<< /Type /Encoding /Differences [1 /bar1 /bar2 /bar3 /bar4] >>",
            bbox=(0, 0, 1000, 2000))
        flabel = add_t3_font(
            pdf, LABEL_GLYPHS, fm=FM_LABEL, widths=[600] * 26, first=32,
            encoding="/StandardEncoding", bbox=(0, -20, 600, 600))
        pdf.set(res, f"<< /Font << /FBar {fbar} 0 R /FLabel {flabel} 0 R >> "
                      f"/ExtGState << /GA50 {ga} 0 R >> /XObject << /FmMark {mark} 0 R >> >>")
        content = chart_t3_content()
    else:
        ref_forms = {}
        # The reference draws glyphs as ordinary Form XObjects (which are isolated groups in
        # this engine), so the graphics state the CharProc would inherit is written explicitly.
        bar_prefix = {"bar1": "0.05 0.2 0.5 rg 0.85 0.2 0.1 RG 15 w "}
        for nm, art in BAR_ART.items():
            # glyph forms see the page asset resources (GA50 inside bar2, FmMark inside bar4)
            ref_forms[f"R_{nm}"] = add_ref_form(pdf, bar_prefix.get(nm, "") + art,
                                                (-500, -500, 1500, 2200), res)
        for code, nm in LABEL_NAMES.items():
            art = next(a for (g, _w, a) in LABEL_GLYPHS if g == nm)
            ref_forms[f"R_lbl_{code}"] = add_ref_form(pdf, "0.1 0.1 0.1 rg " + art,
                                                      (-100, -100, 1000, 1000))
        content = chart_ref_content()
        xobjs = " ".join(f"/{k} {v} 0 R" for k, v in ref_forms.items())
        xobjs += f" /FmMark {mark} 0 R"
        pdf.set(res, f"<< /ExtGState << /GA50 {ga} 0 R >> /XObject << {xobjs} >> >>")
    if padding:
        rng = random.Random(pad_seed)
        alphabet = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
        content = "%" + "".join(rng.choice(alphabet) for _ in range(padding)) + "\n" + content
    cstream = pdf.add_stream(content, flate_level=flate_level)
    return finish_doc(pdf, CHART_W, CHART_H, res, cstream)


# ----------------------------------------------------------------------------
# Test: chart on all render paths, versus reference PDF and external renderers
# ----------------------------------------------------------------------------


def test_chart(lib, dump_dir=None):
    print("chart: generated Type 3 bar chart vs independent no-Type3 reference")
    ref_pdf = build_chart(reference=True)
    base_pdf = build_chart()
    assert b"/Subtype /Type3" not in ref_pdf

    # 1. default environment: serial full-buffer path (small content stream)
    base = check_pair("chart default (serial buffer)", lib, base_pdf, ref_pdf,
                      CHART_PX_W, CHART_PX_H)

    # 2. serial content-reader path: >512 KiB raw content
    stream_pdf = build_chart(padding=600 * 1024)
    check_pair("chart content-reader (>512 KiB raw)", lib, stream_pdf, ref_pdf,
               CHART_PX_W, CHART_PX_H)

    # 3. banded low-memory path: <=40 MiB budget, height >= 512 px
    banded = check_pair("chart banded (KRET_PDF_MEM_MB=32, 4 bands)", lib, base_pdf, ref_pdf,
                        CHART_PX_W, CHART_PX_H, env={"KRET_PDF_MEM_MB": 32, "KRET_PDF_THREADS": 4})
    assert banded == base

    # 4. parallel pbin replay path: Flate stream with compressed size >= 4 MiB, >=4 threads
    par_pdf = build_chart(padding=int(4.4 * 1024 * 1024), flate_level=1)
    par = check_pair("chart parallel replay (Flate >=4 MiB, 4 threads)", lib, par_pdf, ref_pdf,
                     CHART_PX_W, CHART_PX_H, env={"KRET_PDF_MEM_MB": 512, "KRET_PDF_THREADS": 4})
    assert par == base, "parallel replay differs from serial buffer"
    # the same padded stream through the serial content-reader path (no budget held)
    par_serial = engine_render(lib, par_pdf, CHART_PX_W, CHART_PX_H, None)[0]
    assert par_serial == base, "parallel replay differs from serial content-reader on padded stream"

    # 5. independent external renderers on the Type 3 chart itself
    check_external(lib, base, base_pdf, dump_dir)


def check_external(lib, engine_rgba, pdf_bytes, dump_dir=None):
    tools = {"gs": shutil.which("gs"), "pdftoppm": shutil.which("pdftoppm")}
    if not any(tools.values()):
        print("  skip external renderers (gs/pdftoppm not installed)")
        return
    tmp = Path(tempfile.mkdtemp(prefix="bp_type3_"))
    try:
        pdf_path = tmp / "chart.pdf"
        pdf_path.write_bytes(pdf_bytes)
        if dump_dir:
            Path(dump_dir).mkdir(parents=True, exist_ok=True)
            (Path(dump_dir) / "chart.pdf").write_bytes(pdf_bytes)
        for tool, exe in tools.items():
            try:
                if tool == "gs":
                    out_ppm = tmp / "gs.ppm"
                    subprocess.run([exe, "-q", "-dSAFER", "-dBATCH", "-dNOPAUSE",
                                    "-sDEVICE=ppmraw", f"-r{72 * CHART_SCALE}", "-g840x600",
                                    "-dFIXEDMEDIA", "-dTextAlphaBits=4", "-dGraphicsAlphaBits=4",
                                    f"-sOutputFile={out_ppm}", str(pdf_path)],
                                   check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   timeout=120)
                    ppm_path = out_ppm
                else:
                    prefix = tmp / "pop"
                    subprocess.run([exe, "-r", str(72 * CHART_SCALE), "-f", "1", "-l", "1",
                                    str(pdf_path), str(prefix)],
                                   check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   timeout=120)
                    hits = sorted(tmp.glob("pop-*.ppm"))
                    assert hits, "pdftoppm produced no PPM"
                    ppm_path = hits[0]
                w, h, rgb = read_ppm(ppm_path)
                assert (w, h) == (CHART_PX_W, CHART_PX_H), f"{tool} size {w}x{h} != expected"
                mean, mx, big = rgb_stats(engine_rgba, rgb)
                info = f"chart vs {tool}: mean={mean:.4f} max={mx} big={big:.5f}"
                assert mean <= EXT_MEAN and big <= EXT_BIG_FRAC, info
                print("  ok  " + info)
            except FileNotFoundError:
                print(f"  skip {tool} (not installed)")
            except subprocess.CalledProcessError as e:
                err = (e.stderr or b"").decode("utf-8", "replace").strip().splitlines()
                raise AssertionError(f"{tool} failed to render the Type3 chart: {err[-1:] or e}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


# ----------------------------------------------------------------------------
# Focused cases
# ----------------------------------------------------------------------------


def test_font_matrix(lib):
    """Non-uniform FontMatrix with offset, composed with plain and rotated Tm."""
    print("case: FontMatrix (non-uniform + offset) with plain and rotated Tm")
    fm = (0.01, 0.0, 0.0, 0.02, 0.1, 0.05)
    glyphs = [("a", "500 0 d0", "0 0 300 300 re f 0 0 300 100 re f"),
              ("b", "500 0 d0", circle_art(250, 250, 200) + " f")]
    art = {g: a for g, _w, a in glyphs}
    enc = "<< /Type /Encoding /Differences [65 /a /b] >>"
    W, H, S = 160.0, 100.0, 2
    blue, pink = "0.1 0.4 0.7 rg ", "0.7 0.2 0.3 rg "
    fonts = {
        "FM1": {"fm": fm, "forms": {65: "R_a_blue", 66: "R_b_blue"}, "w0": {65: 5.0, 66: 5.0}},
        "FM2": {"fm": fm, "forms": {65: "R_a_pink", 66: "R_b_pink"}, "w0": {65: 5.0, 66: 5.0}},
    }

    pdf = PDF()
    res = pdf.reserve()
    font = add_t3_font(pdf, glyphs, fm=fm, widths=[500, 500], first=65, encoding=enc,
                       bbox=(0, 0, 500, 500))
    content = "\n".join([
        "0.1 0.4 0.7 rg",
        "BT /FM 4 Tf 1 0 0 1 20 30 Tm <41424142> Tj ET",
        "0.7 0.2 0.3 rg",
        "BT /FM 3 Tf 0.6 0.8 -0.8 0.6 100 40 Tm <4241> Tj ET",
    ])
    cid = pdf.add_stream(content)
    pdf.set(res, f"<< /Font << /FM {font} 0 R >> >>")
    t3_pdf = finish_doc(pdf, W, H, res, cid)

    rpdf = PDF()
    rres = rpdf.reserve()
    forms = {
        "R_a_blue": add_ref_form(rpdf, blue + art["a"], (-100, -100, 700, 700)),
        "R_b_blue": add_ref_form(rpdf, blue + art["b"], (-100, -100, 700, 700)),
        "R_a_pink": add_ref_form(rpdf, pink + art["a"], (-100, -100, 700, 700)),
        "R_b_pink": add_ref_form(rpdf, pink + art["b"], (-100, -100, 700, 700)),
    }
    sim = TextSim([], fonts)
    out = ["0.1 0.4 0.7 rg"]
    sim.BT()
    sim.Tf("FM1", 4)
    sim.Tm((1, 0, 0, 1, 20, 30))
    sim.Tj(b"ABAB")
    out += sim.out
    sim.out = []
    out.append("0.7 0.2 0.3 rg")
    sim.BT()
    sim.Tf("FM2", 3)
    sim.Tm((0.6, 0.8, -0.8, 0.6, 100, 40))
    sim.Tj(b"BA")
    out += sim.out
    rcid = rpdf.add_stream("\n".join(out))
    rpdf.set(rres, "<< /XObject << " + " ".join(f"/{k} {v} 0 R" for k, v in forms.items()) + " >> >>")
    ref_pdf = finish_doc(rpdf, W, H, rres, rcid)
    check_pair("font matrix", lib, t3_pdf, ref_pdf, int(W * S), int(H * S))


def test_encodings(lib):
    """Encoding names: WinAnsi / MacRoman / Symbol / standard(default) / named / Differences."""
    print("case: Encoding branches (WinAnsi, MacRoman, Symbol, Standard, Differences + BaseEncoding)")
    names = ["eacute", "Oslash", "Egrave", "bracketlefttp", "dieresis", "customE9", "customC8"]
    palette = [(0.85, 0.1, 0.1), (0.1, 0.7, 0.1), (0.1, 0.2, 0.9), (0.9, 0.8, 0.1),
               (0.7, 0.1, 0.8), (0.1, 0.8, 0.8), (0.9, 0.5, 0.1)]
    arts = {n: f"{r} {g} {b} rg 0 0 400 400 re f 0 0 400 60 re f" for n, (r, g, b) in zip(names, palette)}
    glyphs = [(n, "600 0 d0", arts[n]) for n in names]
    encs = {
        "FWin": "/WinAnsiEncoding",
        "FMac": "/MacRomanEncoding",
        "FSym": "/SymbolEncoding",
        "FStd": None,
        "FDiffBase": "<< /Type /Encoding /BaseEncoding /WinAnsiEncoding /Differences [233 /customE9] >>",
        "FDiffStd": "<< /Type /Encoding /Differences [200 /customC8] >>",
    }
    expected = {  # code -> glyph name, from the Adobe encoding vectors
        "FWin": {233: "eacute"}, "FMac": {233: "Egrave"}, "FSym": {233: "bracketlefttp"},
        "FStd": {233: "Oslash"}, "FDiffBase": {233: "customE9"},
        "FDiffStd": {233: "Oslash", 200: "customC8"},
    }
    shows = [  # font, code bytes, x, y
        ("FWin", b"\xe9", 20, 48), ("FMac", b"\xe9", 75, 48), ("FSym", b"\xe9", 130, 48),
        ("FStd", b"\xe9", 20, 14), ("FDiffBase", b"\xe9", 75, 14), ("FDiffStd", b"\xe9\xc8", 112, 14),
    ]
    W, H, S = 200.0, 80.0, 3
    pdf = PDF()
    res = pdf.reserve()
    font_ids = {}
    for fname, encspec in encs.items():
        font_ids[fname] = add_t3_font(pdf, glyphs, widths=[600] * 34, first=200, encoding=encspec)
    t3 = []
    for fname, codes, x, y in shows:
        t3.append(f"BT /{fname} 30 Tf 1 0 0 1 {x} {y} Tm <{codes.hex().upper()}> Tj ET")
    cid = pdf.add_stream("\n".join(t3))
    pdf.set(res, "<< /Font << " + " ".join(f"/{k} {v} 0 R" for k, v in font_ids.items()) + " >> >>")
    t3_pdf = finish_doc(pdf, W, H, res, cid)

    rpdf = PDF()
    rres = rpdf.reserve()
    forms = {f"R_{n}": add_ref_form(rpdf, arts[n], (0, 0, 400, 400)) for n in names}
    fonts = {}
    for fname, exp in expected.items():
        fonts[fname] = {"fm": (0.001, 0, 0, 0.001, 0, 0),
                        "forms": {c: f"R_{exp[c]}" for c in exp},
                        "w0": {c: 0.6 for c in range(256)}}
    sim = TextSim([], fonts)
    out = []
    for fname, codes, x, y in shows:
        sim.BT()
        sim.Tf(fname, 30)
        sim.Tm((1, 0, 0, 1, x, y))
        sim.Tj(codes)
        out += sim.out
        sim.out = []
    rcid = rpdf.add_stream("\n".join(out))
    rpdf.set(rres, "<< /XObject << " + " ".join(f"/{k} {v} 0 R" for k, v in forms.items()) + " >> >>")
    ref_pdf = finish_doc(rpdf, W, H, rres, rcid)
    check_pair("encodings", lib, t3_pdf, ref_pdf, int(W * S), int(H * S))


def test_resources(lib):
    """Font /Resources win over page resources; without them the Tf context (page or form) wins."""
    print("case: resource inheritance (font /Resources, page context, form context)")
    glyph_uses_mark = "/Mark Do 0.05 0.05 0.05 rg 40 40 320 120 re f"
    glyph_uses_gs = "/GS gs 0.1 0.1 0.8 rg 0 0 400 400 re f"
    glyph_form = "/FormMark Do 0.05 0.05 0.05 rg 100 40 200 120 re f"
    W, H, S = 200.0, 100.0, 3
    pdf = PDF()
    res = pdf.reserve()
    font_mark = add_ref_form(pdf, "0.9 0.1 0.9 rg 0 0 400 400 re f", (0, 0, 400, 400))
    page_mark = add_ref_form(pdf, "0.1 0.8 0.9 rg 0 0 400 400 re f", (0, 0, 400, 400))
    form_mark = add_ref_form(pdf, "0.95 0.85 0.1 rg 0 0 400 400 re f", (0, 0, 400, 400))
    font_gs = pdf.add("<< /Type /ExtGState /ca 0.3 /CA 0.3 >>")
    page_gs = pdf.add("<< /Type /ExtGState /ca 1 /CA 1 >>")
    f_t3 = add_t3_font(pdf, [("g", "500 0 d0", glyph_uses_mark),
                             ("h", "500 0 d0", glyph_uses_gs)],
                       widths=[500, 500], first=103,
                       encoding="<< /Type /Encoding /Differences [103 /g 104 /h] >>",
                       extra=f"/Resources << /XObject << /Mark {font_mark} 0 R >> "
                             f"/ExtGState << /GS {font_gs} 0 R >> >>")
    f_page = add_t3_font(pdf, [("g", "500 0 d0", glyph_uses_mark)],
                         widths=[500], first=103,
                         encoding="<< /Type /Encoding /Differences [103 /g] >>")
    f_form = add_t3_font(pdf, [("f", "500 0 d0", glyph_form)],
                         widths=[500], first=102,
                         encoding="<< /Type /Encoding /Differences [102 /f] >>")
    form_res = pdf.add(f"<< /Font << /FForm {f_form} 0 R >> "
                       f"/XObject << /FormMark {form_mark} 0 R >> >>")
    show_form = pdf.add_stream("BT /FForm 40 Tf 1 0 0 1 150 50 Tm <66> Tj ET",
                               f"/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 200 100] "
                               f"/Resources {form_res} 0 R")
    pdf.set(res, f"<< /Font << /FT3 {f_t3} 0 R /FT3Page {f_page} 0 R >> "
                  f"/ExtGState << /GS {page_gs} 0 R >> "
                  f"/XObject << /Mark {page_mark} 0 R /FmMark {page_mark} 0 R /FmShow {show_form} 0 R >> >>")
    cid = pdf.add_stream("\n".join([
        "0.5 0.5 0.5 rg",
        "BT /FT3 60 Tf 1 0 0 1 20 50 Tm <6768> Tj ET",
        "BT /FT3Page 60 Tf 1 0 0 1 100 50 Tm <67> Tj ET",
        "q /FmShow Do Q",
    ]))
    t3_pdf = finish_doc(pdf, W, H, res, cid)

    # reference: same artwork as XObjects, each with the resource mapping it must observe
    rpdf = PDF()
    rres = rpdf.reserve()
    r_font_mark = add_ref_form(rpdf, "0.9 0.1 0.9 rg 0 0 400 400 re f", (0, 0, 400, 400))
    r_page_mark = add_ref_form(rpdf, "0.1 0.8 0.9 rg 0 0 400 400 re f", (0, 0, 400, 400))
    r_form_mark = add_ref_form(rpdf, "0.95 0.85 0.1 rg 0 0 400 400 re f", (0, 0, 400, 400))
    r_font_gs = rpdf.add("<< /Type /ExtGState /ca 0.3 /CA 0.3 >>")
    r_page_gs = rpdf.add("<< /Type /ExtGState /ca 1 /CA 1 >>")
    res_font_mark = rpdf.add(f"<< /XObject << /Mark {r_font_mark} 0 R >> >>")
    res_page_mark = rpdf.add(f"<< /XObject << /Mark {r_page_mark} 0 R >> >>")
    res_font_gs = rpdf.add(f"<< /ExtGState << /GS {r_font_gs} 0 R >> >>")
    res_form_mark = rpdf.add(f"<< /XObject << /FormMark {r_form_mark} 0 R >> >>")
    ref_g = add_ref_form(rpdf, glyph_uses_mark, (0, 0, 400, 400), res_font_mark)
    ref_h = add_ref_form(rpdf, glyph_uses_gs, (0, 0, 400, 400), res_font_gs)
    ref_g_page = add_ref_form(rpdf, glyph_uses_mark, (0, 0, 400, 400), res_page_mark)
    ref_f = add_ref_form(rpdf, glyph_form, (0, 0, 400, 400), res_form_mark)
    fm = (0.001, 0, 0, 0.001, 0, 0)
    sim = TextSim([], {
        "FT3": {"fm": fm, "forms": {103: "R_g", 104: "R_h"}, "w0": {103: 0.5, 104: 0.5}},
        "FT3Page": {"fm": fm, "forms": {103: "R_g_page"}, "w0": {103: 0.5}},
        "FForm": {"fm": fm, "forms": {102: "R_f"}, "w0": {102: 0.5}},
    })
    out = ["0.5 0.5 0.5 rg"]
    sim.BT(); sim.Tf("FT3", 60); sim.Tm((1, 0, 0, 1, 20, 50)); sim.Tj(b"gh"); out += sim.out; sim.out = []
    sim.BT(); sim.Tf("FT3Page", 60); sim.Tm((1, 0, 0, 1, 100, 50)); sim.Tj(b"g"); out += sim.out; sim.out = []
    sim.BT(); sim.Tf("FForm", 40); sim.Tm((1, 0, 0, 1, 150, 50)); sim.Tj(b"f"); out += sim.out; sim.out = []
    rcid = rpdf.add_stream("\n".join(out))
    xo = {"R_g": ref_g, "R_h": ref_h, "R_g_page": ref_g_page, "R_f": ref_f}
    rpdf.set(rres, f"<< /ExtGState << /GS {r_page_gs} 0 R >> /XObject << "
                    + " ".join(f"/{k} {v} 0 R" for k, v in xo.items()) + " >> >>")
    ref_pdf = finish_doc(rpdf, W, H, rres, rcid)
    check_pair("resources", lib, t3_pdf, ref_pdf, int(W * S), int(H * S))


def test_text_state_clip(lib):
    """Inherited clip, q/Q clip restore, TL/T*/Td, ' and ", TJ, Tz, Tc, Tw, Ts, rotated Tm and Tr 3."""
    print("case: text state operators + inherited clipping around Type 3 glyphs")
    fm = (0.001, 0.0, 0.0, 0.001, 0.0, 0.0)
    glyphs = [("A", "500 0 d0", "0 0 400 500 re f"),
              ("B", "500 0 d0", circle_art(250, 250, 200) + " f"),
              ("space", "500 0 d0", "")]
    W, H, S = 220.0, 160.0, 2
    pdf = PDF()
    res = pdf.reserve()
    # no /Encoding -> StandardEncoding: 32 space, 65 A, 66 B
    font = add_t3_font(pdf, glyphs, fm=fm, widths=[500] * 35, first=32, bbox=(0, 0, 600, 600))
    t3_ops = [
        "q", "30 30 120 70 re W n",
        "0.1 0.3 0.7 rg",
        "BT /FT 20 Tf 12 TL 1 0 0 1 24 80 Tm <41414141> Tj <41414141> ' 0.5 2 <4141> \" ET",
        "Q",
        "0.7 0.1 0.1 rg", "0.8 0.1 0.1 RG",
        "BT /FT 14 Tf 2 Tc 0.8 0.6 -0.6 0.8 120 40 Tm [<4142> -250 <4241> 120 <41>] TJ ET",
        "BT /FT 16 Tf 80 Tz 1.5 Tc 6 Ts 1 0 0 1 30 20 Tm <42414241> Tj ET",
        "BT /FT 14 Tf 5 Tw 1 0 0 1 30 140 Tm <412042> Tj ET",
        # invisible text (Tr 3): glyph descriptions must not be painted; nothing follows
        "BT /FT 20 Tf 3 Tr 1 0 0 1 130 118 Tm <4142> Tj ET",
    ]
    cid = pdf.add_stream("\n".join(t3_ops))
    pdf.set(res, f"<< /Font << /FT {font} 0 R >> >>")
    t3_pdf = finish_doc(pdf, W, H, res, cid)

    rpdf = PDF()
    rres = rpdf.reserve()
    blue, red = "0.1 0.3 0.7 rg ", "0.7 0.1 0.1 rg "
    forms = {}
    for tag, pref in (("blue", blue), ("red", red)):
        forms[f"R_A_{tag}"] = add_ref_form(rpdf, pref + glyphs[0][2], (-100, -100, 900, 900))
        forms[f"R_B_{tag}"] = add_ref_form(rpdf, pref + glyphs[1][2], (-100, -100, 900, 900))
    sim = TextSim([], {"FT": {"fm": fm, "forms": {65: "R_A_blue", 66: "R_B_blue"},
                              "w0": {c: 0.5 for c in range(256)}}})
    out = ["q", "30 30 120 70 re W n", "0.1 0.3 0.7 rg"]
    sim.BT(); sim.Tf("FT", 20); sim.TL(12); sim.Tm((1, 0, 0, 1, 24, 80))
    sim.Tj(b"AAAA"); sim.quote(b"AAAA"); sim.dquote(0.5, 2.0, b"AA")
    out += sim.out; sim.out = []
    out += ["Q", "0.7 0.1 0.1 rg", "0.8 0.1 0.1 RG"]
    sim.fonts["FT"]["forms"] = {65: "R_A_red", 66: "R_B_red"}
    sim.BT(); sim.Tf("FT", 14); sim.Tc(2); sim.Tm((0.8, 0.6, -0.6, 0.8, 120, 40))
    sim.TJ([b"AB", -250, b"BA", 120, b"A"])
    out += sim.out; sim.out = []
    sim.BT(); sim.Tf("FT", 16); sim.Tz(80); sim.Tc(1.5); sim.Ts(6)
    sim.Tm((1, 0, 0, 1, 30, 20)); sim.Tj(b"BABA")
    out += sim.out; sim.out = []
    # Text state (Tz, Tc, Ts) persists into this last text object; only Tm resets with BT.
    sim.BT(); sim.Tf("FT", 14); sim.Tw(5); sim.Tm((1, 0, 0, 1, 30, 140)); sim.Tj(b"A B")
    out += sim.out
    rcid = rpdf.add_stream("\n".join(out))
    rpdf.set(rres, "<< /XObject << " + " ".join(f"/{k} {v} 0 R" for k, v in forms.items()) + " >> >>")
    ref_pdf = finish_doc(rpdf, W, H, rres, rcid)
    check_pair("text state + clip", lib, t3_pdf, ref_pdf, int(W * S), int(H * S))


def test_render_modes(lib):
    """Text rendering modes 0-7 on Type 3 text.

    ISO 32000-1 9.3.6: only mode 3 affects text displayed in a Type 3 font. Modes
    1, 2 and 4-7 execute the CharProc exactly like mode 0; modes 4-7 add nothing
    to the caller's text clip and do not clip later page content. Mode 3 does not
    execute the CharProc, while the pen advances to the next glyph.
    """
    print("case: text rendering modes 0-7 on Type 3 text (only mode 3 has an effect)")
    fm = (0.001, 0.0, 0.0, 0.001, 0.0, 0.0)
    W, H, S = 480.0, 140.0, 2
    CW = 60.0
    fs = 30.0
    gs = 800.0 * fm[0] * fs
    top_y = 96.0
    bot_y = 22.0
    red, blue, bg = "0.85 0.1 0.1 rg", "0.1 0.25 0.85 rg", "0.93 0.93 0.93 rg"

    pdf = PDF()
    res = pdf.reserve()
    # Glyph artwork inherits the current fill colour from the text-showing state.
    font = add_t3_font(pdf, [("g", "800 0 d0", "0 0 800 800 re f")], fm=fm, widths=[800],
                       first=1, encoding="<< /Type /Encoding /Differences [1 /g] >>",
                       bbox=(0, 0, 800, 800))
    ops = [bg, f"0 0 {fnum(W)} {fnum(H)} re f"]
    # Top row: glyph artwork only. Every mode except 3 must show the red square.
    # Mode 3 is followed in the same text object by mode 0: the invisible glyph
    # must not paint, yet it must advance the pen to the second square's position.
    for mode in range(8):
        x = mode * CW + 8.0
        if mode == 3:
            ops += [red, f"BT /FT {fnum(fs)} Tf 3 Tr 1 0 0 1 {fnum(x)} {fnum(top_y)} Tm "
                         f"<01> Tj 0 Tr <01> Tj ET"]
        else:
            ops += [red, f"BT /FT {fnum(fs)} Tf {mode} Tr 1 0 0 1 {fnum(x)} {fnum(top_y)} Tm <01> Tj ET"]
    # Bottom row: a blue fill covers the whole cell after ET. Modes 4-7 must not
    # have accumulated a Type 3 text clip that clips this fill (or later cells).
    for mode in range(8):
        x = mode * CW + 8.0
        ops += [red, f"BT /FT {fnum(fs)} Tf {mode} Tr 1 0 0 1 {fnum(x)} {fnum(bot_y)} Tm <01> Tj ET",
                blue, f"{fnum(mode * CW + 2.0)} 12 56 48 re f"]
    cid = pdf.add_stream("\n".join(ops))
    pdf.set(res, f"<< /Font << /FT {font} 0 R >> >>")
    t3_pdf = finish_doc(pdf, W, H, res, cid)

    # Independent reference: plain rectangles at the positions the glyphs map to.
    rops = [bg, f"0 0 {fnum(W)} {fnum(H)} re f", red]
    for mode in range(8):
        x = mode * CW + 8.0
        if mode == 3:
            x += gs
        rops.append(f"{fnum(x)} {fnum(top_y)} {fnum(gs)} {fnum(gs)} re f")
    rops.append(blue)
    for mode in range(8):
        rops.append(f"{fnum(mode * CW + 2.0)} 12 56 48 re f")
    rcid = pdf.add_stream("\n".join(rops))
    ref_pdf = finish_doc(pdf, W, H, res, rcid)
    check_pair("render modes 0-7", lib, t3_pdf, ref_pdf, int(W * S), int(H * S))


def test_widths_fallback(lib):
    """d0 width fallback when /Widths is absent, /Widths precedence, and .notdef fallback."""
    print("case: widths (d0 fallback, /Widths priority, .notdef fallback)")
    W, H, S = 140.0, 80.0, 3
    art_one = "0.1 0.6 0.2 rg 0 0 500 300 re f"
    art_two = "0.8 0.5 0.1 rg 0 0 400 500 re f"
    art_notdef = "0.6 0.1 0.6 rg 0 0 300 400 re f"
    art_one_w2 = "0.8 0.1 0.5 rg 0 0 500 300 re f"
    art_two_w2 = "0.1 0.5 0.8 rg 0 0 400 500 re f"
    pdf = PDF()
    res = pdf.reserve()
    w1 = add_t3_font(pdf, [("one", "800 0 d0", art_one), ("two", "200 0 d0", art_two),
                           (".notdef", "300 0 d0", art_notdef)],
                     bbox=(0, 0, 500, 500))  # no /Widths, no /Encoding -> StandardEncoding names
    w2 = add_t3_font(pdf, [("one", "900 0 d0", art_one_w2), ("two", "100 0 d0", art_two_w2)],
                     widths=[1000, 600], first=49, bbox=(0, 0, 500, 500))
    cid = pdf.add_stream("\n".join([
        "0.2 0.2 0.2 rg",
        "BT /W1 30 Tf 1 0 0 1 15 20 Tm <313200> Tj ET",
        "BT /W2 12 Tf 1 0 0 1 100 25 Tm <3132> Tj ET",
    ]))
    pdf.set(res, f"<< /Font << /W1 {w1} 0 R /W2 {w2} 0 R >> >>")
    t3_pdf = finish_doc(pdf, W, H, res, cid)

    rpdf = PDF()
    rres = rpdf.reserve()
    forms = {
        "R_one": add_ref_form(rpdf, art_one, (-100, -100, 700, 700)),
        "R_two": add_ref_form(rpdf, art_two, (-100, -100, 700, 700)),
        "R_notdef": add_ref_form(rpdf, art_notdef, (-100, -100, 700, 700)),
        "R_one2": add_ref_form(rpdf, art_one_w2, (-100, -100, 700, 700)),
        "R_two2": add_ref_form(rpdf, art_two_w2, (-100, -100, 700, 700)),
    }
    fm = (0.001, 0, 0, 0.001, 0, 0)
    sim = TextSim([], {
        "W1": {"fm": fm, "forms": {49: "R_one", 50: "R_two", 0: "R_notdef"},
               "w0": {49: 0.8, 50: 0.2, 0: 0.3}},
        "W2": {"fm": fm, "forms": {49: "R_one2", 50: "R_two2"}, "w0": {49: 1.0, 50: 0.6}},
    })
    out = ["0.2 0.2 0.2 rg"]
    sim.BT(); sim.Tf("W1", 30); sim.Tm((1, 0, 0, 1, 15, 20)); sim.Tj(b"12\x00"); out += sim.out; sim.out = []
    sim.BT(); sim.Tf("W2", 12); sim.Tm((1, 0, 0, 1, 100, 25)); sim.Tj(b"12"); out += sim.out
    rcid = rpdf.add_stream("\n".join(out))
    rpdf.set(rres, "<< /XObject << " + " ".join(f"/{k} {v} 0 R" for k, v in forms.items()) + " >> >>")
    ref_pdf = finish_doc(rpdf, W, H, rres, rcid)
    check_pair("widths/d0/.notdef", lib, t3_pdf, ref_pdf, int(W * S), int(H * S))


def test_recursion_bound(lib):
    """A CharProc that shows its own font must stop at BP_TYPE3_MAX_NESTING (8 levels)."""
    print("case: recursive CharProc is bounded (8 painted levels, 9th not painted)")
    W, H, S = 460.0, 70.0, 2
    art = "0 0 20 20 re f BT /FSelf 1000 Tf 50 0 Td <41> Tj ET"
    pdf = PDF()
    res = pdf.reserve()
    font = add_t3_font(pdf, [("A", "1000 0 d0", art)], fm=(0.001, 0, 0, 0.001, 0, 0),
                       widths=[1000], first=65, bbox=(0, 0, 1000, 1000))
    cid = pdf.add_stream("0.85 0.1 0.1 rg BT /FSelf 1000 Tf 1 0 0 1 20 20 Tm <41> Tj ET")
    pdf.set(res, f"<< /Font << /FSelf {font} 0 R >> >>")
    t3_pdf = finish_doc(pdf, W, H, res, cid)

    rpdf = PDF()
    rres = rpdf.reserve()
    ops = ["0.85 0.1 0.1 rg"]
    for k in range(8):
        ops.append(f"{20 + 50 * k} 20 20 20 re f")
    rcid = rpdf.add_stream("\n".join(ops))
    rpdf.set(rres, "<< >>")
    ref_pdf = finish_doc(rpdf, W, H, rres, rcid)
    check_pair("recursion bound", lib, t3_pdf, ref_pdf, int(W * S), int(H * S), exact=True)


def test_fallback(lib):
    """Unsupported Type 3 (missing/empty CharProcs) keeps the old fallback and must not crash;
    a CharProc dictionary with only non-stream entries paints nothing but still advances."""
    print("case: fallback for unsupported Type 3 fonts and non-stream CharProcs entries")
    W, H, S = 160.0, 80.0, 2
    # (a) pixel-checked: CharProcs entry is not a stream -> native path paints no glyph
    pdf = PDF()
    res = pdf.reserve()
    junk = pdf.add("<< /Type /Font /Subtype /Type3 /Name /FJunk /FontBBox [0 0 1000 1000] "
                   "/FontMatrix [0.001 0 0 0.001 0 0] /CharProcs << /A 42 >> "
                   "/Encoding /StandardEncoding /FirstChar 65 /LastChar 65 /Widths [500] >>")
    cid = pdf.add_stream("0.95 0.95 0.9 rg 0 0 160 80 re f "
                         "0.1 0.1 0.1 rg BT /FJunk 24 Tf 1 0 0 1 10 20 Tm <4141> Tj ET")
    pdf.set(res, f"<< /Font << /FJunk {junk} 0 R >> >>")
    junk_pdf = finish_doc(pdf, W, H, res, cid)
    rpdf = PDF()
    rres = rpdf.reserve()
    rcid = rpdf.add_stream("0.95 0.95 0.9 rg 0 0 160 80 re f")
    rpdf.set(rres, "<< >>")
    ref_pdf = finish_doc(rpdf, W, H, rres, rcid)
    check_pair("non-stream CharProcs", lib, junk_pdf, ref_pdf, int(W * S), int(H * S), exact=True)

    # (b) missing CharProcs and empty CharProcs: legacy fallback path, must render cleanly
    for tag, cp_entry in (("missing", ""), ("empty", "/CharProcs << >> ")):
        pdf = PDF()
        res = pdf.reserve()
        bad = pdf.add("<< /Type /Font /Subtype /Type3 /Name /FBad /FontBBox [0 0 1000 1000] "
                      "/FontMatrix [0.001 0 0 0.001 0 0] " + cp_entry +
                      "/Encoding /StandardEncoding /FirstChar 72 /LastChar 105 /Widths [500 500] >>")
        cid = pdf.add_stream("0.9 0.9 1 rg 0 0 160 80 re f "
                             "BT /FBad 24 Tf 1 0 0 1 10 20 Tm <4869> Tj ET")
        pdf.set(res, f"<< /Font << /FBad {bad} 0 R >> >>")
        bad_pdf = finish_doc(pdf, W, H, res, cid)
        got, elapsed = engine_render(lib, bad_pdf, int(W * S), int(H * S), None)
        assert len(got) == int(W * S) * int(H * S) * 4
        print(f"  ok  fallback ({tag} CharProcs): rendered without error ({elapsed:.3f}s)")


# ----------------------------------------------------------------------------
# entry point
# ----------------------------------------------------------------------------


def main():
    args = list(sys.argv[1:])
    dump_dir = None
    if "--dump" in args:
        i = args.index("--dump")
        dump_dir = args[i + 1]
        del args[i:i + 2]
    if len(args) != 1:
        raise SystemExit("usage: type3.py /path/to/libkret_pdf_engine.so [--dump DIR]")
    lib = load_api(args[0])
    print("engine:", lib.bp_version().decode("utf-8", "replace"))

    test_chart(lib, dump_dir)
    test_font_matrix(lib)
    test_encodings(lib)
    test_resources(lib)
    test_text_state_clip(lib)
    test_render_modes(lib)
    test_widths_fallback(lib)
    test_recursion_bound(lib)
    test_fallback(lib)
    print("OK: Type 3 CharProcs rendering matches the independent reference on all cases and paths")


if __name__ == "__main__":
    main()
