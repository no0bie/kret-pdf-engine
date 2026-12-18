#!/usr/bin/env python3
"""Text rendering modes 1, 2, 4, 5, 6, 7 (stroke and text clipping) vs Poppler.

Glyphs are DejaVuSans outlines (CIDFontType2, Identity UCS). Text is expected to
become ordinary stroke/clip paths: stroked with the current line state, clipped
after the text object's ET (accumulated per BT, one nonzero-winding union per
text object), under text matrices, CTMs, existing clips and soft masks. A
combined page also runs through the serial buffer, content reader, banded and
parallel replay paths and must match pixel for pixel.

Usage: python3 tests/text_modes.py [build/libkret_pdf_engine.so]
"""
import ctypes as C
import os
import random
import struct
import subprocess
import sys
import tempfile
import time
import zlib

# ----------------------------------------------------------------------------
# Embedded DejaVuSans TrueType font
# ----------------------------------------------------------------------------

def find_font():
    env = os.environ.get("DEJAVU_SANS_TTF")
    if env and os.path.isfile(env):
        return env
    for p in ("/usr/share/fonts/TTF/DejaVuSans.ttf",
              "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
              "/usr/share/fonts/dejavu/DejaVuSans.ttf",
              "/usr/local/share/fonts/DejaVuSans.ttf",
              "/Library/Fonts/DejaVuSans.ttf"):
        if os.path.isfile(p):
            return p
    for root in ("/usr/share/fonts", "/usr/local/share/fonts", os.path.expanduser("~/.fonts")):
        if os.path.isdir(root):
            hits = sorted(__import__("pathlib").Path(root).rglob("DejaVuSans.ttf"))
            if hits:
                return str(hits[0])
    raise SystemExit("DejaVuSans.ttf not found; set DEJAVU_SANS_TTF")


class TTF:
    def __init__(self, path):
        self.data = open(path, "rb").read()
        d = self.data
        n = struct.unpack_from(">H", d, 4)[0]
        self.tables = {}
        for i in range(n):
            b = 12 + 16 * i
            tag = d[b:b + 4].decode("latin-1")
            off, ln = struct.unpack_from(">II", d, b + 8)
            self.tables[tag] = (off, ln)
        head = self.tables["head"][0]
        hhea = self.tables["hhea"][0]
        self.upem = self._u16(head + 18)
        self.bbox = struct.unpack_from(">hhhh", d, head + 36)
        self.ascent = self._u16(hhea + 4) if False else struct.unpack_from(">h", d, hhea + 4)[0]
        self.descent = struct.unpack_from(">h", d, hhea + 6)[0]
        self.num_hmetrics = self._u16(hhea + 34)
        self.cmap = self._read_cmap()

    def _u16(self, o):
        return struct.unpack_from(">H", self.data, o)[0]

    def _u32(self, o):
        return struct.unpack_from(">I", self.data, o)[0]

    def _read_cmap(self):
        d = self.data
        coff = self.tables["cmap"][0]
        subs = []
        for i in range(self._u16(coff + 2)):
            pid, eid, sub = struct.unpack_from(">HHI", d, coff + 4 + 8 * i)
            off = coff + sub
            subs.append((self._u16(off), pid, eid, off))
        order = {(3, 10, 12): 0, (0, 4, 12): 1, (0, 6, 12): 2, (3, 1, 4): 3, (0, 3, 4): 4}
        subs.sort(key=lambda s: order.get((s[1], s[2], s[0]), 99))
        for fmt, pid, eid, off in subs:
            if fmt == 12:
                cmap = {}
                for i in range(self._u32(off + 12)):
                    s, e, g = struct.unpack_from(">III", d, off + 16 + 12 * i)
                    for cp in range(s, min(e, 0x10FFFF) + 1):
                        cmap[cp] = g + (cp - s)
                return cmap
            if fmt == 4:
                cmap = {}
                seg = self._u16(off + 6) // 2
                ends = off + 14
                starts = ends + 2 * seg + 2
                deltas = starts + 2 * seg
                ranges = deltas + 2 * seg
                for i in range(seg):
                    s = self._u16(starts + 2 * i)
                    e = self._u16(ends + 2 * i)
                    delta = struct.unpack_from(">h", d, deltas + 2 * i)[0]
                    ro = self._u16(ranges + 2 * i)
                    rp = ranges + 2 * i
                    for cp in range(s, e + 1):
                        if cp == 0xFFFF:
                            continue
                        if ro == 0:
                            g = (cp + delta) & 0xFFFF
                        else:
                            g = self._u16(rp + ro + 2 * (cp - s))
                            if g:
                                g = (g + delta) & 0xFFFF
                        if g:
                            cmap[cp] = g
                return cmap
        raise SystemExit("DejaVuSans.ttf has no usable cmap format 4/12")

    def advance(self, gid):
        hm = self.tables["hmtx"][0]
        idx = gid if gid < self.num_hmetrics else self.num_hmetrics - 1
        return self._u16(hm + 4 * idx)


# ----------------------------------------------------------------------------
# Minimal PDF writer: one page, a page resource dict and a content stream
# ----------------------------------------------------------------------------

class PDF:
    def __init__(self):
        self.objs = [b""]

    def reserve(self):
        self.objs.append(b"")
        return len(self.objs) - 1

    def set(self, n, body):
        self.objs[n] = body if isinstance(body, bytes) else body.encode("latin-1")

    def add(self, body):
        self.objs.append(body if isinstance(body, bytes) else body.encode("latin-1"))
        return len(self.objs) - 1

    def add_stream(self, data, extra="", flate_level=None):
        raw = data if isinstance(data, bytes) else data.encode("latin-1")
        if flate_level is not None:
            raw = zlib.compress(raw, flate_level)
            extra = (extra + " /Filter /FlateDecode").strip()
        head = f"<< /Length {len(raw)} {extra} >>\nstream\n".encode("latin-1")
        return self.add(head + raw + b"\nendstream")

    def build(self, root_id):
        out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
        offs = [0] * len(self.objs)
        for i in range(1, len(self.objs)):
            offs[i] = len(out)
            out += f"{i} 0 obj\n".encode() + self.objs[i] + b"\nendobj\n"
        xref = len(out)
        out += f"xref\n0 {len(self.objs)}\n".encode() + b"0000000000 65535 f \n"
        for i in range(1, len(self.objs)):
            out += f"{offs[i]:010d} 00000 n \n".encode()
        out += (f"trailer\n<< /Size {len(self.objs)} /Root {root_id} 0 R >>\n"
                f"startxref\n{xref}\n%%EOF\n").encode()
        return bytes(out)


def add_font(pdf, ttf, used_chars):
    """CIDFontType2, Identity-H with CID == GID, widths from hmtx."""
    gids = {ch: ttf.cmap.get(ord(ch), 0) for ch in used_chars}
    for ch, g in gids.items():
        assert g, f"DejaVuSans has no glyph for {ch!r}"
    s = 1000.0 / ttf.upem
    fb = [round(v * s) for v in ttf.bbox]
    widths = {}
    for ch, g in gids.items():
        widths[g] = round(ttf.advance(g) * s)
    wstr = " ".join(f"{g} [{w}]" for g, w in sorted(widths.items()))
    ff = pdf.add_stream(ttf.data, f"/Length1 {len(ttf.data)}")
    fd = pdf.add(f"<< /Type /FontDescriptor /FontName /DejaVuSans /Flags 32 "
                 f"/FontBBox [{' '.join(map(str, fb))}] /ItalicAngle 0 "
                 f"/Ascent {round(ttf.ascent * s)} /Descent {round(ttf.descent * s)} "
                 f"/CapHeight 729 /StemV 80 /FontFile2 {ff} 0 R >>")
    cid = pdf.add(f"<< /Type /Font /Subtype /CIDFontType2 /BaseFont /DejaVuSans "
                  f"/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
                  f"/FontDescriptor {fd} 0 R /DW 1000 /W [{wstr}] /CIDToGIDMap /Identity >>")
    return pdf.add(f"<< /Type /Font /Subtype /Type0 /BaseFont /DejaVuSans "
                   f"/Encoding /Identity-H /DescendantFonts [{cid} 0 R] >>"), gids


def build_page(ttf, content, w, h, used="ABg", extgstate="", xobjects="",
               padding=0, flate_level=None, softmask=None):
    """Builds a one-page PDF; `content` may use <...> hex strings of `used` chars."""
    pdf = PDF()
    res = pdf.reserve()
    f1, gids = add_font(pdf, ttf, used)
    rsrc = f"/Font << /F1 {f1} 0 R >>"
    if extgstate or softmask is not None:
        rsrc += f" /ExtGState << {extgstate} >>"
    if xobjects:
        rsrc += f" /XObject << {xobjects} >>"
    pdf.set(res, f"<< {rsrc} >>")
    body = content
    if padding:
        rng = random.Random(7)
        alphabet = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
        body = "%" + "".join(rng.choice(alphabet) for _ in range(padding)) + "\n" + body
    cs = pdf.add_stream(body, flate_level=flate_level)
    pages = pdf.add("<< /Type /Pages /Kids [] /Count 0 >>")
    page = pdf.add(f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 {w} {h}] "
                   f"/Resources {res} 0 R /Contents {cs} 0 R >>")
    pdf.set(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    root = pdf.add(f"<< /Type /Catalog /Pages {pages} 0 R >>")
    return pdf.build(root)


# ----------------------------------------------------------------------------
# Engine (public C API) and Poppler helpers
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
            rc = lib.bp_render_page(doc, 0, w, h, C.byref(opts), buf)
            assert rc == 0, f"bp_render_page returned {rc}"
            return bytes(buf)
        finally:
            lib.bp_close(doc)
    finally:
        for k, v in saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v


def poppler_render(pdf_bytes, w, h):
    with tempfile.TemporaryDirectory(prefix="bp_textmodes_") as td:
        pdf = os.path.join(td, "in.pdf")
        with open(pdf, "wb") as f:
            f.write(pdf_bytes)
        base = os.path.join(td, "out")
        r = subprocess.run(["pdftoppm", "-r", "72", "-scale-to-x", str(w), "-scale-to-y", str(h),
                            "-png", "-singlefile", pdf, base],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError("pdftoppm failed: " + r.stderr[-400:])
        from PIL import Image
        im = Image.open(base + ".png").convert("RGBA")
        assert im.size == (w, h), f"poppler size {im.size} != {(w, h)}"
        return im.tobytes()


def stats(a, b):
    """(mean abs channel diff, fraction of pixels with a channel diff > 32, max diff)."""
    if a == b:
        return 0.0, 0.0, 0
    total = 0
    big = 0
    mx = 0
    npx = len(a) // 4
    ai = memoryview(a)
    bi = memoryview(b)
    for i in range(0, len(a), 4):
        dmax = 0
        for c in range(4):
            d = abs(ai[i + c] - bi[i + c])
            total += d
            if d > dmax:
                dmax = d
        if dmax > mx:
            mx = dmax
        if dmax > 32:
            big += 1
    return total / float(len(a)), big / float(npx), mx


# ----------------------------------------------------------------------------
# Test documents
# ----------------------------------------------------------------------------

W, H = 220, 180
BG = "0.93 0.93 0.93 rg 0 0 220 180 re f\n"
BLUE = "0.1 0.3 0.85 rg 0 0 220 180 re f\n"

# ExtGState: separate fill/stroke alpha.
GS_ALPHA = "<< /Type /ExtGState /ca 0.5 /CA 0.75 >>"
# Soft mask: a constant 50% grey form used as luminance/alpha mask.
SM_FORM = "0.5 0.5 0.5 rg 0 0 220 180 re f"
SM_GS = "<< /Type /ExtGState /SMask << /S /Luminosity /G 7 0 R >> >>"


def cases():
    """(name, content, builder kwargs). All pages share W x H and font F1."""
    out = []
    A = "<0041>"

    def add(name, body, **kw):
        out.append((name, BG + body, kw))

    # --- outline stroke (mode 1) and fill+stroke (mode 2) ---
    add("mode1 stroke round join/cap",
        "0.1 0.2 0.8 rg 0.9 0.1 0.1 RG 3.5 w 1 j 1 J\n"
        f"BT /F1 78 Tf 1 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n")
    add("mode1 stroke miter dash",
        "0.05 0.4 0.2 RG 3 w 0 j 8 M [7 4] 0 d\n"
        f"BT /F1 78 Tf 1 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n")
    add("mode2 fill then stroke",
        "0.95 0.75 0.1 rg 0.75 0.05 0.1 RG 2.5 w 1 j 1 J\n"
        f"BT /F1 78 Tf 2 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n")
    add("mode2 fill+stroke alpha",
        "0 0.35 0.55 rg 0.85 0.2 0.1 RG 4 w 1 j 1 J /GA gs\n"
        f"BT /F1 84 Tf 2 Tr 1 0 0 1 24 50 Tm {A} Tj ET\n",
        extgstate="alpha")
    add("mode1 tiny font keeps thick stroke",
        "0.1 0.1 0.7 RG 3 w 1 j 1 J\n"
        f"BT /F1 0.15 Tf 1 Tr 1 0 0 1 80 90 Tm {A} Tj ET\n")

    # --- text clipping modes 4, 5, 6, 7 ---
    add("mode4 fill text then clip fill",
        "0 0.55 0.2 rg\n"
        f"BT /F1 78 Tf 4 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n" + BLUE)
    add("mode5 stroke text then clip fill",
        "0.85 0.1 0.1 RG 5 w 1 j 1 J\n"
        f"BT /F1 78 Tf 5 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n" + BLUE)
    add("mode6 fill+stroke text then clip fill",
        "0.95 0.8 0.1 rg 0.75 0.05 0.1 RG 4 w 1 j 1 J\n"
        f"BT /F1 78 Tf 6 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n" + BLUE)
    add("mode7 invisible text then clip fill",
        "0.9 0.1 0.1 rg 0.1 0.7 0.1 RG 5 w\n"
        f"BT /F1 78 Tf 7 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n" + BLUE)

    # --- accumulation per text object, applied on ET ---
    add("mode4 two Tj with different Tm accumulate",
        "0 0.5 0.3 rg\n"
        f"BT /F1 78 Tf 4 Tr 1 0 0 1 15 50 Tm {A} Tj 1 0 0 1 105 30 Tm <0042> Tj ET\n"
        + "0.1 0.25 0.85 rg 0 0 220 180 re f\n")
    add("mode4 TJ and Td accumulate",
        "0 0.55 0.3 rg\n"
        f"BT /F1 64 Tf 4 Tr 1 0 0 1 20 70 Tm {A} Tj 25 -15 Td [<0042> -500 {A}] TJ ET\n"
        + "0.1 0.25 0.85 rg 0 0 220 180 re f\n")
    add("mode4 clip applies on ET not before",
        "0 0.55 0.3 rg\n"
        f"BT /F1 78 Tf 4 Tr 1 0 0 1 25 55 Tm {A} Tj "
        "0.8 0.1 0.1 rg 0 0 220 180 re f ET\n"
        "0.1 0.2 0.9 rg 0 0 220 180 re f\n")
    add("two text objects intersect their clips",
        "0 0.55 0.3 rg\n"
        f"BT /F1 78 Tf 4 Tr 1 0 0 1 20 55 Tm {A} Tj ET\n"
        f"BT /F1 78 Tf 4 Tr 1 0 0 1 48 55 Tm {A} Tj ET\n"
        + BLUE)

    # --- transforms ---
    add("mode4 rotated text matrix",
        "0 0.5 0.3 rg\n"
        f"BT /F1 70 Tf 4 Tr 0.819 0.574 -0.574 0.819 40 30 Tm {A} Tj ET\n"
        "0.1 0.25 0.85 rg 0 0 220 180 re f\n")
    add("mode5 rotated scaled CTM",
        "0.85 0.1 0.1 RG 4 w 1 j 1 J\n"
        "q 0.8 0.35 -0.35 0.8 45 25 cm\n"
        f"BT /F1 70 Tf 5 Tr 1 0 0 1 10 40 Tm {A} Tj ET\n"
        "0.1 0.25 0.85 rg -300 -300 600 600 re f Q\n")
    add("mode4 Tz rise and shear",
        "0 0.5 0.3 rg\n"
        f"BT /F1 55 Tf 4 Tr 1.4 22 Tz 8 Ts 1 0.28 0.15 1 28 65 Tm {A} Tj ET\n"
        "0.1 0.25 0.85 rg 0 0 220 180 re f\n")
    add("mode4 clip survives q/Q inside text",
        "0 0.5 0.3 rg\n"
        f"BT /F1 78 Tf 4 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n"
        "q 1 0 0 1 30 20 cm 0 0 60 60 re f Q\n"
        + BLUE)

    # --- existing clip mask and q/Q around the text object ---
    add("mode4 clip intersects existing clip mask",
        "q 20 25 110 120 re W n\n"
        "0 0.5 0.3 rg\n"
        f"BT /F1 78 Tf 4 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n"
        "0.1 0.25 0.85 rg 0 0 220 180 re f Q\n")
    add("mode4 clip inside q restored by Q",
        "q\n"
        "0 0.5 0.3 rg 0 0 0 RG\n"
        f"BT /F1 78 Tf 4 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n"
        "Q\n" + "0.1 0.25 0.85 rg 0 0 220 180 re f\n")

    # --- soft mask ---
    add("mode2 fill+stroke under soft mask",
        "/SM1 gs 0.1 0.4 0.8 rg 0.85 0.15 0.1 RG 3 w 1 j 1 J\n"
        f"BT /F1 84 Tf 2 Tr 1 0 0 1 24 50 Tm {A} Tj ET\n", softmask=True)
    add("mode4 clip fill under soft mask",
        "/SM1 gs 0 0.55 0.2 rg\n"
        f"BT /F1 78 Tf 4 Tr 1 0 0 1 28 55 Tm {A} Tj ET\n" + BLUE, softmask=True)
    return out


def build_case(ttf, content, extgstate=None, softmask=False, **kw):
    """Builds a case PDF with optional alpha ExtGState (/GA) and soft mask (/SM1)."""
    if not extgstate and not softmask:
        return build_page(ttf, content, W, H, **kw)
    pdf = PDF()
    res = pdf.reserve()
    f1, gids = add_font(pdf, ttf, "ABg")
    eg = ""
    if extgstate == "alpha":
        ga = pdf.add("<< /Type /ExtGState /ca 0.5 /CA 0.75 >>")
        eg += f"/GA {ga} 0 R "
    if softmask:
        sm_obj = pdf.add_stream(SM_FORM, "/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 220 180] "
                                          "/Group << /S /Transparency /CS /DeviceGray >>")
        gs_obj = pdf.add(f"<< /Type /ExtGState /SMask << /S /Luminosity /G {sm_obj} 0 R >> >>")
        eg += f"/SM1 {gs_obj} 0 R "
    pdf.set(res, f"<< /Font << /F1 {f1} 0 R >> /ExtGState << {eg} >> >>")
    cs = pdf.add_stream(content)
    pages = pdf.add("<< /Type /Pages /Kids [] /Count 0 >>")
    page = pdf.add(f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 {W} {H}] "
                   f"/Resources {res} 0 R /Contents {cs} 0 R >>")
    pdf.set(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    root = pdf.add(f"<< /Type /Catalog /Pages {pages} 0 R >>")
    return pdf.build(root)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    lib_path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "..", "build", "libkret_pdf_engine.so")
    if not os.path.exists(lib_path):
        raise SystemExit(f"engine library not found: {lib_path}")
    lib = load_api(lib_path)
    ttf = TTF(find_font())
    print("engine version", lib.bp_version().decode())
    rc = subprocess.run(["pdftoppm", "-v"], capture_output=True, text=True)
    if rc.returncode != 0:
        raise SystemExit("pdftoppm (Poppler) is required for the reference renders")
    failures = 0
    for name, content, kw in cases():
        pdf = build_case(ttf, content, **kw)
        eng = engine_render(lib, pdf, W, H)
        ref = poppler_render(pdf, W, H)
        mean, big, mx = stats(eng, ref)
        ok = mean <= 0.6 and big <= 0.006
        failures += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name:46s} mean={mean:.3f} big={big:.4f} max={mx}")
        if not ok:
            outdir = os.environ.get("KRET_TEXTMODES_OUT")
            if outdir:
                os.makedirs(outdir, exist_ok=True)
                open(os.path.join(outdir, name.replace(" ", "_").replace("/", "_") + ".pdf"), "wb").write(pdf)

    # ---- combined page through every content-stream execution path ----
    combined = BG + (
        "0.1 0.2 0.8 rg 0.9 0.1 0.1 RG 3 w 1 j 1 J\n"
        "BT /F1 70 Tf 1 Tr 1 0 0 1 12 120 Tm <0041> Tj ET\n"
        "0.95 0.8 0.1 rg 0.75 0.05 0.1 RG 2.5 w\n"
        "BT /F1 70 Tf 2 Tr 1 0 0 1 105 120 Tm <0042> Tj ET\n"
        "0 0.55 0.2 rg\n"
        "BT /F1 70 Tf 4 Tr 1 0 0 1 12 35 Tm <0041> Tj 1 0 0 1 96 28 Tm <0042> Tj ET\n"
        "0.85 0.1 0.1 RG 4 w\n"
        "BT /F1 46 Tf 5 Tr 0.866 0.5 -0.5 0.866 28 128 Tm <0041> Tj ET\n"
        "0.1 0.25 0.85 rg 0 0 260 300 re f\n")
    cw, ch = 260, 300
    px_w, px_h = 390, 600
    base_pdf = build_page(ttf, combined, cw, ch, used="AB")
    base = engine_render(lib, base_pdf, px_w, px_h)
    ref_pdf = base_pdf
    ref = poppler_render(ref_pdf, px_w, px_h)
    mean, big, mx = stats(base, ref)
    ok = mean <= 0.6 and big <= 0.006
    failures += not ok
    print(f"{'ok  ' if ok else 'FAIL'} {'combined page vs Poppler (390x600)':46s} mean={mean:.3f} big={big:.4f} max={mx}")

    def same(label, data, env=None):
        nonlocal failures
        got = engine_render(lib, data, px_w, px_h, env)
        good = got == base
        failures += not good
        print(f"{'ok  ' if good else 'FAIL'} {label:46s} {'identical to serial buffer' if good else 'DIFFERS'}")

    same("content reader (>512 KiB raw)", build_page(ttf, combined, cw, ch, used="AB", padding=600 * 1024))
    same("banded (32 MiB, 4 threads)", base_pdf, {"KRET_PDF_MEM_MB": 32, "KRET_PDF_THREADS": 4})
    par = build_page(ttf, combined, cw, ch, used="AB", padding=int(4.4 * 1024 * 1024), flate_level=1)
    same("parallel replay (Flate >=4 MiB, 4 threads)", par, {"KRET_PDF_MEM_MB": 512, "KRET_PDF_THREADS": 4})
    same("serial reader on padded Flate stream", par)
    if failures:
        raise SystemExit(f"{failures} text-mode check(s) failed")
    print("all text-mode checks passed")


if __name__ == "__main__":
    main()
