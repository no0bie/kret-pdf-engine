#!/usr/bin/env python3
"""Generated-PDF integration tests for native inline images (BI ... ID ... EI).

Usage:
    python3 tests/inline.py /path/to/libkret_pdf_engine.so [--dump DIR]
    KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/inline.py

Every fixture is a single-page PDF written by this file; no external PDF or
engine helper is involved.  A page of W x H points is rendered at W x H pixels
through bp_open_memory / bp_render_page on an opaque white background.  The
expected RGBA output is computed in Python from the image samples, the CTM and
the graphics state (Canvas below).

What the cases cover:

  * dictionary syntax: abbreviated keys (W H BPC CS F DP D IM), full key names,
    nested DecodeParms dictionaries, arrays, hex/literal strings, comments and
    tokens that contain "ID" / "EI" inside values.
  * filters: none, FlateDecode, Flate with a PNG Up predictor, ASCII85,
    ASCIIHex, RunLength and DCT (JPEG).  A JPEG carrying " EI " in a COM
    segment must be decoded to its EOI marker, not truncated at that text.
  * colour: DeviceRGB, DeviceGray, an Indexed palette array, a /D decode
    inversion, a 1-bit stencil /IM image painted in the fill colour, and a
    raw payload that embeds " EI " with an inline /L length hint.
  * graphics state: CTM scale and 180 degree flip, ExtGState /ca, a clip path
    (temporary-surface path), and paint order with pending rectangle batches
    and several inline images in one stream.
  * parity: the same pixels as an inline image and as an Image XObject shown
    with Do must render identically; an inline image inside a Form XObject
    must paint at the form's CTM.
  * parser paths: a 1.1 MB raw content stream whose inline dictionary and
    payload cross the content reader's first refill boundary; a 4.4 MB
    Flate-compressed, four-stream page (threads=4, parallel pbin path) with
    many inline images spread through incompressible comment padding, also
    rendered serially (threads=1) and required to match byte for byte; text
    extraction after an inline image; a truncated inline image without EI;
    and an over-cap dictionary that must be skipped without losing sync.
  * robustness: a malformed inline image paints nothing and never crashes.

When Ghostscript (gs) is installed, fixtures marked for it are also rendered
with it and compared against the same analytical expectation (--no-gs skips
this).  Cases using non-standard length hints or deliberately malformed input
opt out, as do the multi-megabyte ones.

Exit codes: 0 all checks passed, 1 one or more checks failed, 2 setup error.
"""
import argparse
import base64
import ctypes as C
import os
import random
import shutil
import subprocess
import sys
import tempfile
import zlib
from dataclasses import dataclass, field
from pathlib import Path

TOL = 2                       # allowed 8-bit channel error, engine vs expectation
WHITE = (255, 255, 255, 255)
RED = (255, 0, 0, 255)
GREEN = (0, 255, 0, 255)
BLUE = (0, 0, 255, 255)
ORANGE = (255, 128, 0, 255)
YELLOW = (255, 255, 0, 255)

# 8x8 solid-colour JPEG (decodes to (254, 0, 0)), generated once with Pillow.
JPEG_RED = base64.b64decode(
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgICAgMCAgIDAwMDBAYEBAQEBAgGBgUGCQgKCgkICQkKDA8MCgsOCwkJDRENDg8QEBEQCgwSExIQEw8QEBD/"
    "2wBDAQMDAwQDBAgEBAgQCwkLEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBD/wAARCAAIAAgDAREAAhEBAxEB/"
    "8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2Jy"
    "ggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLD"
    "xMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3"
    "AAECAxEEBSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6"
    "goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwD50r8M"
    "P9Uz/9k=")


# ----------------------------------------------------------------------------
# Engine wrapper (public C API of one built libkret_pdf_engine shared library)
# ----------------------------------------------------------------------------


class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double),
                ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


class TextSpan(C.Structure):
    _fields_ = [("text", C.c_char_p), ("x0", C.c_double), ("y0", C.c_double),
                ("x1", C.c_double), ("y1", C.c_double), ("font_size", C.c_double)]


class Engine:
    def __init__(self, path):
        self.path = os.path.abspath(path)
        self.lib = C.CDLL(self.path)
        lib = self.lib
        lib.bp_version.argtypes, lib.bp_version.restype = [], C.c_char_p
        lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
        lib.bp_open_memory.restype = C.c_void_p
        lib.bp_close.argtypes, lib.bp_close.restype = [C.c_void_p], None
        lib.bp_page_count.argtypes, lib.bp_page_count.restype = [C.c_void_p], C.c_int
        lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int,
                                       C.POINTER(RenderOpts), C.POINTER(C.c_uint8)]
        lib.bp_render_page.restype = C.c_int
        lib.bp_extract_text.argtypes = [C.c_void_p, C.c_int, C.POINTER(C.POINTER(TextSpan)),
                                        C.POINTER(C.c_int)]
        lib.bp_extract_text.restype = C.c_int
        lib.bp_free_text_spans.argtypes = [C.POINTER(TextSpan), C.c_int]
        lib.bp_free_text_spans.restype = None

    def version(self):
        try:
            return self.lib.bp_version().decode("utf-8", "replace")
        except Exception:
            return "unknown"

    def _open(self, pdf_bytes):
        err = C.create_string_buffer(1024)
        doc = self.lib.bp_open_memory(pdf_bytes, len(pdf_bytes), err, len(err))
        if not doc:
            raise AssertionError("bp_open_memory failed: %s"
                                 % err.value.decode("utf-8", "replace").strip())
        return doc

    def render_memory(self, pdf_bytes, w, h, num_threads=1):
        doc = self._open(pdf_bytes)
        try:
            pages = int(self.lib.bp_page_count(doc))
            if pages != 1:
                raise AssertionError("bp_page_count returned %d for a one-page fixture" % pages)
            opts = RenderOpts()
            opts.num_threads = int(num_threads)
            opts.use_viewport = 0
            opts.vx0 = opts.vy0 = opts.vx1 = opts.vy1 = 0.0
            opts.bg_rgba = 0xFFFFFFFF
            opts.font_dir = None
            buf = (C.c_uint8 * (w * h * 4))()
            rc = int(self.lib.bp_render_page(doc, 0, w, h, C.byref(opts), buf))
            if rc != 0:
                raise AssertionError("bp_render_page(%dx%d, num_threads=%d) returned %d"
                                     % (w, h, num_threads, rc))
            return bytes(buf)
        finally:
            self.lib.bp_close(doc)

    def extract_text(self, pdf_bytes):
        doc = self._open(pdf_bytes)
        try:
            spans = C.POINTER(TextSpan)()
            count = C.c_int(0)
            rc = int(self.lib.bp_extract_text(doc, 0, C.byref(spans), C.byref(count)))
            if rc != 0:
                raise AssertionError("bp_extract_text returned %d" % rc)
            parts = []
            for i in range(count.value):
                t = spans[i].text
                if t:
                    parts.append(t.decode("utf-8", "replace"))
            self.lib.bp_free_text_spans(spans, count)
            return "".join(parts)
        finally:
            self.lib.bp_close(doc)


# ----------------------------------------------------------------------------
# Minimal PDF writer
# ----------------------------------------------------------------------------


def assemble(objs):
    out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offs = []
    for i, body in enumerate(objs, 1):
        offs.append(len(out))
        out += b"%d 0 obj\n" % i + body + b"\nendobj\n"
    xref = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
    for o in offs:
        out += b"%010d 00000 n \n" % o
    out += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objs) + 1, xref)
    return bytes(out)


def stream_obj(data, compress=True, extra_dict=b""):
    if compress:
        body = zlib.compress(data, 6)
        filt = b"/Filter /FlateDecode "
    else:
        body = data
        filt = b""
    head = b"<< /Length %d %s" % (len(body), filt)
    if extra_dict:
        head += extra_dict + b" "
    return head + b">>\nstream\n" + body + b"\nendstream"


def page_pdf(w, h, contents, resources=b"", compress=True, extra_objs=()):
    """One-page PDF; contents is a list of content streams.  Object numbers:
    1 catalog, 2 pages, 3 page, 4..(3+len(contents)) content streams, then
    extra_objs in order starting at 4+len(contents)."""
    if isinstance(compress, bool):
        comp = [compress] * len(contents)
    else:
        comp = list(compress)
    n = len(contents)
    refs = b" ".join(b"%d 0 R" % (4 + i) for i in range(n))
    if n > 1:
        refs = b"[" + refs + b"]"
    objs = [b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << %s >> /Contents %s >>"
            % (w, h, resources, refs)]
    for data, c in zip(contents, comp):
        objs.append(stream_obj(data, compress=c))
    objs.extend(extra_objs)
    return assemble(objs)


# ----------------------------------------------------------------------------
# Expected-image canvas (1 pixel per PDF point, origin bottom-left)
# ----------------------------------------------------------------------------


class Canvas:
    def __init__(self, w, h, bg=WHITE):
        self.w, self.h = w, h
        self.rows = [[bg for _ in range(w)] for _ in range(h)]

    def _blend(self, x, y, color, alpha):
        if not (0 <= x < self.w and 0 <= y < self.h):
            return
        d = self.rows[y][x]
        out = []
        for i in range(4):
            v = color[i] * alpha + d[i] * (1.0 - alpha)
            out.append(max(0, min(255, int(round(v)))))
        self.rows[y][x] = tuple(out)

    def rect(self, x, y_pdf, rw, rh, color, alpha=1.0):
        """Axis-aligned fill; x, y_pdf, rw, rh in whole PDF units."""
        for row in range(self.h - (y_pdf + rh), self.h - y_pdf):
            for col in range(x, x + rw):
                self._blend(col, row, color, alpha)

    def image(self, x, y_pdf, px, alpha=1.0):
        """Image pixel grid (px[0] = top row, RGBA tuples) placed upright at
        (x, y_pdf) with one image pixel per point."""
        ih, iw = len(px), len(px[0])
        top = self.h - (y_pdf + ih)
        for i, row in enumerate(px):
            for j, color in enumerate(row):
                self._blend(x + j, top + i, color, alpha)

    def rgba(self):
        return bytes(c for row in self.rows for p in row for c in p)


def solid_px(w, h, color):
    return [[color for _ in range(w)] for _ in range(h)]


def pack_rgb(px):
    return bytes(c for row in px for (r, g, b, _a) in row for c in (r, g, b))


def rgb_data_solid(w, h, color):
    return bytes((color[0], color[1], color[2])) * (w * h)


def inline_op(entries, data, ctm=None):
    """BI <entries> ID<ws><data><ws>EI wrapped in q/cm ... Q when ctm given."""
    parts = []
    if ctm is not None:
        parts.append(b"q " + ctm + b" cm ")
    parts += [b"BI ", entries, b" ID ", data, b" EI"]
    if ctm is not None:
        parts.append(b" Q\n")
    return b"".join(parts)


def png_up_predictor(px):
    """PNG 'Up' filtered rows for 8-bit RGB (Predictor 12, Colors 3)."""
    out = bytearray()
    prev = bytes(3 * len(px[0]))
    for row in px:
        cur = bytes(c for (r, g, b, _a) in row for c in (r, g, b))
        out.append(2)
        out.extend((a - b) & 0xFF for a, b in zip(cur, prev))
        prev = cur
    return bytes(out)


def rle_encode(data):
    out = bytearray()
    i = 0
    while i < len(data):
        k = min(128, len(data) - i)
        out.append(k - 1)
        out += data[i:i + k]
        i += k
    out.append(128)
    return bytes(out)


def jpeg_with_com_ei():
    com = b"x EI y"
    seg = b"\xff\xfe" + (len(com) + 2).to_bytes(2, "big") + com
    return JPEG_RED[:2] + seg + JPEG_RED[2:]


# ----------------------------------------------------------------------------
# Cases
# ----------------------------------------------------------------------------


@dataclass
class Case:
    name: str
    pdf: bytes
    w: int
    h: int
    expected: bytes = None
    threads: int = 1
    tol: int = TOL
    compare_serial: bool = False
    parity_pdf: bytes = None
    gs: bool = True
    check: object = None
    note: str = ""


def gradient_px(w, h):
    return [[((x * 32 + 7) % 256, (y * 36 + 11) % 256, (x * 17 + y * 29) % 256, 255)
             for x in range(w)] for y in range(h)]


def case_raw_rgb_full():
    px = gradient_px(8, 8)
    data = pack_rgb(px)
    content = b"q 8 0 0 8 0 0 cm BI /W 8 /H 8 /CS /RGB /BPC 8 ID " + data + b"\nEI Q\n"
    cv = Canvas(8, 8)
    cv.image(0, 0, px)
    return Case("raw_rgb_full", page_pdf(8, 8, [content]), 8, 8, cv.rgba())


def case_raw_gray_scaled():
    # A 5x3 gray image stretched over the 10x6 page.  The samples are uniform
    # so the check does not depend on how a renderer resamples when scaling.
    data = bytes([120]) * (5 * 3)
    # CR LF after ID counts as a single separator.
    content = b"q 10 0 0 6 0 0 cm BI /W 5 /H 3 /CS /G /BPC 8 ID\r\n" + data + b" EI Q\n"
    cv = Canvas(10, 6)
    cv.rect(0, 0, 10, 6, (120, 120, 120, 255))
    # gs cross-check off: Ghostscript does not count CR LF after ID as one
    # separator here and reads the LF as the first data byte.
    return Case("raw_gray_scaled", page_pdf(10, 6, [content]), 10, 6, cv.rgba(), gs=False,
                note="CR LF after ID counts as one")


def case_full_names_flate():
    px = gradient_px(4, 4)
    flate = zlib.compress(pack_rgb(px))
    entries = (b"/Width 4 /Height 4 /BitsPerComponent 8 /ColorSpace /RGB "
               b"/Filter /FlateDecode")
    content = inline_op(entries, flate, b"4 0 0 4 0 0")
    cv = Canvas(4, 4)
    cv.image(0, 0, px)
    return Case("full_names_flate", page_pdf(4, 4, [content]), 4, 4, cv.rgba())


def case_flate_png_up_predictor():
    px = gradient_px(4, 4)
    flate = zlib.compress(png_up_predictor(px))
    entries = (b"/W 4 /H 4 /CS /RGB /BPC 8 /F /Fl "
               b"/DP << /Predictor 12 /Colors 3 /BitsPerComponent 8 /Columns 4 >>")
    content = inline_op(entries, flate, b"4 0 0 4 0 0")
    cv = Canvas(4, 4)
    cv.image(0, 0, px)
    return Case("flate_png_up_predictor", page_pdf(4, 4, [content]), 4, 4, cv.rgba())


def case_a85_filter():
    px = gradient_px(4, 4)
    enc = base64.a85encode(pack_rgb(px), adobe=False) + b"~>"
    content = inline_op(b"/W 4 /H 4 /CS /RGB /BPC 8 /F /A85", enc, b"4 0 0 4 0 0")
    cv = Canvas(4, 4)
    cv.image(0, 0, px)
    return Case("a85_filter", page_pdf(4, 4, [content]), 4, 4, cv.rgba())


def case_asciihex_filter():
    px = gradient_px(4, 4)
    enc = pack_rgb(px).hex().encode() + b">"
    content = inline_op(b"/W 4 /H 4 /CS /RGB /BPC 8 /F /AHx", enc, b"4 0 0 4 0 0")
    cv = Canvas(4, 4)
    cv.image(0, 0, px)
    return Case("asciihex_filter", page_pdf(4, 4, [content]), 4, 4, cv.rgba())


def case_runlength_filter():
    px = [[(10 + 60 * x, 20 + 50 * y, 30 + 40 * ((x + y) % 6), 255) for x in range(4)] for y in range(4)]
    enc = rle_encode(pack_rgb(px))
    content = inline_op(b"/W 4 /H 4 /CS /RGB /BPC 8 /F /RL", enc, b"4 0 0 4 0 0")
    cv = Canvas(4, 4)
    cv.image(0, 0, px)
    return Case("runlength_filter", page_pdf(4, 4, [content]), 4, 4, cv.rgba())


def case_indexed_2bit():
    data = bytes([0x1B, 0xE4])  # 0,1,2,3 then 3,2,1,0
    pal = [RED, GREEN, BLUE, WHITE]
    px = [[pal[i] for i in (0, 1, 2, 3)], [pal[i] for i in (3, 2, 1, 0)]]
    entries = b"/W 4 /H 2 /BPC 2 /CS [/I /RGB 3 <FF0000 00FF00 0000FF FFFFFF>]"
    content = inline_op(entries, data, b"4 0 0 2 0 0")
    cv = Canvas(4, 2)
    cv.image(0, 0, px)
    return Case("indexed_2bit", page_pdf(4, 2, [content]), 4, 2, cv.rgba())


def case_imagemask_stencil():
    rows = [0b10101010, 0b01010101, 0x00, 0xFF, 0xF0, 0x0F, 0xAA, 0x55]
    data = bytes(rows)
    fill = (0.8, 0.2, 0.1)
    exp = (int(round(0.8 * 255)), int(round(0.2 * 255)), int(round(0.1 * 255)), 255)
    px = [[(exp if ((rows[y] >> (7 - x)) & 1) == 0 else WHITE) for x in range(8)] for y in range(8)]
    content = (b"0.8 0.2 0.1 rg " +
               inline_op(b"/IM true /W 8 /H 8 /D [0 1]", data, b"8 0 0 8 0 0"))
    cv = Canvas(8, 8)
    cv.image(0, 0, px)
    return Case("imagemask_stencil", page_pdf(8, 8, [content]), 8, 8, cv.rgba())


def case_decode_array_invert():
    data = bytes([0, 85, 170, 255])
    px = [[(255 - v, 255 - v, 255 - v, 255) for v in data]]
    content = inline_op(b"/W 4 /H 1 /CS /G /BPC 8 /D [1 0]", data, b"4 0 0 1 0 0")
    cv = Canvas(4, 1)
    cv.image(0, 0, px)
    return Case("decode_array_invert", page_pdf(4, 1, [content]), 4, 1, cv.rgba(), tol=3)


def case_alpha_ca():
    data = rgb_data_solid(4, 4, RED)
    res = b"/ExtGState << /GS1 << /ca 0.5 >> >>"
    content = (b"q /GS1 gs " +
               inline_op(b"/W 4 /H 4 /CS /RGB /BPC 8", data, b"8 0 0 8 0 0"))
    cv = Canvas(8, 8)
    cv.rect(0, 0, 8, 8, RED, alpha=0.5)
    return Case("alpha_ca", page_pdf(8, 8, [content], resources=res), 8, 8, cv.rgba(), tol=3)


def case_clip_path():
    data = rgb_data_solid(4, 4, BLUE)
    content = (b"q 0 0 4 4 re W n " +
               inline_op(b"/W 4 /H 4 /CS /RGB /BPC 8", data, b"8 0 0 8 0 0"))
    cv = Canvas(8, 8)
    cv.rect(0, 0, 4, 4, BLUE)
    return Case("clip_path", page_pdf(8, 8, [content]), 8, 8, cv.rgba())


def case_dct_jpeg():
    content = inline_op(b"/W 8 /H 8 /F /DCT /CS /RGB /BPC 8", JPEG_RED, b"8 0 0 8 0 0")
    cv = Canvas(8, 8)
    cv.rect(0, 0, 8, 8, (254, 0, 0, 255))
    return Case("dct_jpeg", page_pdf(8, 8, [content]), 8, 8, cv.rgba(), tol=3)


def case_dct_ei_in_comment():
    # The COM segment contains " EI "; only JPEG-EOI-aware scanning survives.
    content = inline_op(b"/W 8 /H 8 /F /DCT /CS /RGB /BPC 8", jpeg_with_com_ei(), b"8 0 0 8 0 0")
    cv = Canvas(8, 8)
    cv.rect(0, 0, 8, 8, (254, 0, 0, 255))
    return Case("dct_ei_in_comment", page_pdf(8, 8, [content]), 8, 8, cv.rgba(), tol=3,
                note="EOI before EI")


def case_length_hint_embedded_ei():
    data = bytearray(pack_rgb(gradient_px(8, 8)))
    for off in (30, 90, 150):
        data[off:off + 4] = b" EI "
    data = bytes(data)
    px = [[tuple(data[(y * 8 + x) * 3:(y * 8 + x) * 3 + 3]) + (255,) for x in range(8)] for y in range(8)]
    entries = b"/W 8 /H 8 /CS /RGB /BPC 8 /L 192"
    content = inline_op(entries, data, b"8 0 0 8 0 0")
    cv = Canvas(8, 8)
    cv.image(0, 0, px)
    return Case("length_hint_embedded_ei", page_pdf(8, 8, [content]), 8, 8, cv.rgba(), gs=False,
                note="/L skips embedded EI")


def case_dict_values_with_id():
    px = gradient_px(4, 4)
    data = pack_rgb(px)
    entries = (b"/Foo (a\\) ID EI) /Bar <49442045> /Baz [1 2 (ID) << /K 1 >>] "
               b"% comment ID EI\n /W 4 /H 4 /CS /RGB /BPC 8")
    content = inline_op(entries, data, b"4 0 0 4 0 0")
    cv = Canvas(4, 4)
    cv.image(0, 0, px)
    return Case("dict_values_with_id", page_pdf(4, 4, [content]), 4, 4, cv.rgba())


def case_order_rects_two_images():
    blue = rgb_data_solid(4, 4, BLUE)
    yellow = rgb_data_solid(4, 4, YELLOW)
    content = b"".join([
        b"1 0 0 rg 0 0 16 8 re f\n",
        b"q 8 0 0 8 0 0 cm BI /W 4 /H 4 /CS /RGB /BPC 8 ID\n", blue, b"\nEI Q\n",
        b"0 1 0 rg 8 0 8 8 re f\n",
        b"q 4 0 0 4 10 2 cm BI /W 4 /H 4 /CS /RGB /BPC 8 ID\n", yellow, b"\nEI Q\n",
    ])
    cv = Canvas(16, 8)
    cv.rect(0, 0, 16, 8, RED)
    cv.image(0, 0, solid_px(8, 8, BLUE))
    cv.rect(8, 0, 8, 8, GREEN)
    cv.image(10, 2, solid_px(4, 4, YELLOW))
    return Case("order_rects_two_images", page_pdf(16, 8, [content]), 16, 8, cv.rgba())


def case_ctm_flip_rot180():
    # 8x8 image drawn through a 180-degree CTM at 1:1 scale, so the expected
    # page is the exact rotation with no resampling involved.
    sub = [[(30 * x, 30 * y, 20 * (x ^ y) + 10, 255) for x in range(8)] for y in range(8)]
    px = [[sub[7 - y][7 - x] for x in range(8)] for y in range(8)]
    content = inline_op(b"/W 8 /H 8 /CS /RGB /BPC 8", pack_rgb(sub), b"-8 0 0 -8 8 8")
    cv = Canvas(8, 8)
    cv.image(0, 0, px)
    return Case("ctm_flip_rot180", page_pdf(8, 8, [content]), 8, 8, cv.rgba())


def case_inline_vs_xobject():
    px = gradient_px(8, 8)
    flate = zlib.compress(pack_rgb(px))
    inline_content = inline_op(b"/W 8 /H 8 /CS /RGB /BPC 8 /F /Fl", flate, b"8 0 0 8 0 0")
    inline_pdf = page_pdf(8, 8, [inline_content])
    # Objects: 1 catalog, 2 pages, 3 page, 4 content stream, 5 first extra.
    res = b"/XObject << /Im0 5 0 R >>"
    xobj = stream_obj(flate, compress=False, extra_dict=(
        b"/Type /XObject /Subtype /Image /Width 8 /Height 8 /ColorSpace /DeviceRGB "
        b"/BitsPerComponent 8 /Filter /FlateDecode"))
    xobject_pdf = page_pdf(8, 8, [b"q 8 0 0 8 0 0 cm /Im0 Do Q\n"], resources=res, extra_objs=(xobj,))
    cv = Canvas(8, 8)
    cv.image(0, 0, px)
    return Case("inline_vs_xobject", inline_pdf, 8, 8, cv.rgba(), parity_pdf=xobject_pdf)


def case_form_xobject_inline():
    data = rgb_data_solid(4, 4, ORANGE)
    form_content = inline_op(b"/W 4 /H 4 /CS /RGB /BPC 8", data, b"8 0 0 8 0 0")
    form = (b"<< /Type /XObject /Subtype /Form /BBox [0 0 8 8] /Resources << >> /Length %d >>\nstream\n"
            % len(form_content)) + form_content + b"\nendstream"
    res = b"/XObject << /Fm1 5 0 R >>"          # extras start after content object 4
    pdf = page_pdf(16, 16, [b"q 1 0 0 1 2 3 cm /Fm1 Do Q\n"], resources=res, extra_objs=(form,))
    cv = Canvas(16, 16)
    cv.image(2, 3, solid_px(8, 8, ORANGE))
    return Case("form_xobject_inline", pdf, 16, 16, cv.rgba())


def case_refill_reader():
    # The content reader's first buffer holds BP_CR_BUF_SIZE = 1 MiB + 64 KiB for
    # a raw stream.  Start BI 14 bytes before that boundary so BI, the dictionary,
    # ID and the payload all cross the first refill.
    boundary = (1024 + 64) * 1024
    data = rgb_data_solid(4, 4, ORANGE)
    image = (b"BI /W 4 /H 4 /CS /RGB /BPC 8 ID\n" + data + b"\nEI Q\n")
    lead = len(b"q 8 0 0 8 0 0 cm ")
    k = boundary - 14 - 1 - 1 - lead          # '%' + k bytes + '\n' + lead
    prefix = b"%" + b"A" * k + b"\n" + b"q 8 0 0 8 0 0 cm "
    assert len(prefix) == boundary - 14
    tail = b"0 0 1 rg 12 12 4 4 re f\n%" + b"B" * 4000 + b"\n"
    content = prefix + image + tail
    pdf = page_pdf(16, 16, [content], compress=False)
    cv = Canvas(16, 16)
    cv.image(0, 0, solid_px(8, 8, ORANGE))
    cv.rect(12, 12, 4, 4, BLUE)
    return Case("refill_reader", pdf, 16, 16, cv.rgba(), gs=False, note="dict/payload cross 1 MiB refill")


def case_pbin_parallel():
    # Four plain Flate content streams, each with compressed size >= 512 KiB and
    # total >= 4 MiB, so threads>=4 takes bp_try_exec_content_streams_parallel.
    # Incompressible digit comments keep compressed bytes large; inline images
    # are spread through the padding so several cross parser chunk boundaries.
    w, h = 68, 64
    tbl = bytes((0x30 + (i % 10)) for i in range(256))
    rnd = random.Random(0x1A11CE)
    cell_colors = [(30 + 45 * k, 20 + 50 * s, 200 - 20 * (k + s), 255) for s in range(4) for k in range(4)]
    streams = []
    for s in range(4):
        parts = []
        if s == 0:
            parts.append(b"1 0 0 rg 0 0 68 64 re f\n")
        total_digits = 0
        for it in range(20):
            k = it % 4
            col = cell_colors[s * 4 + k]
            x = 16 * k
            y_pdf = 48 - 16 * s
            data = rgb_data_solid(2, 2, col)
            parts.append(b"q 16 0 0 16 %d %d cm BI /W 2 /H 2 /CS /RGB /BPC 8 ID\n" % (x, y_pdf)
                         + data + b"\nEI Q\n")
            n = 118000 + rnd.randrange(0, 9000)
            parts.append(b"%" + rnd.randbytes(n).translate(tbl) + b"\n")
            total_digits += n
        if s == 3:
            parts.append(b"0 0 1 rg 64 0 4 4 re f\n")
        streams.append(b"".join(parts))
    contents = [zlib.compress(sd, 6) for sd in streams]
    for c in contents:
        assert len(c) >= 512 * 1024, "compressed stream too small: %d" % len(c)
    assert sum(len(c) for c in contents) >= 4 * 1024 * 1024
    # page_pdf would compress again; pass already-compressed bodies directly.
    refs = b"[" + b" ".join(b"%d 0 R" % (4 + i) for i in range(4)) + b"]"
    objs = [b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << >> /Contents %s >>"
            % (w, h, refs)]
    for body in contents:
        objs.append(b"<< /Length %d /Filter /FlateDecode >>\nstream\n" % len(body) + body + b"\nendstream")
    pdf = assemble(objs)
    cv = Canvas(w, h)
    cv.rect(0, 0, w, h, RED)
    for s in range(4):
        for k in range(4):
            x, y_pdf = 16 * k, 48 - 16 * s
            cv.rect(x, y_pdf, 16, 16, cell_colors[s * 4 + k])
    cv.rect(64, 0, 4, 4, BLUE)
    return Case("pbin_parallel", pdf, w, h, cv.rgba(), threads=4, compare_serial=True, gs=False,
                note="4x%.1f MB flate streams, inline images in raw slices" % (sum(len(c) for c in contents) / 1048576.0))


def case_extract_text_after_inline():
    data = bytes([0, 255, 128, 64])
    content = (b"q 4 0 0 4 0 0 cm BI /W 2 /H 2 /CS /G /BPC 8 ID\n" + data + b"\nEI Q\n"
               b"BT /F1 12 Tf 20 8 Td (Hello inline) Tj ET\n")
    font = b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"
    pdf = page_pdf(72, 24, [content], resources=b"/Font << /F1 5 0 R >>", extra_objs=(font,))

    def check(engine, _pdf, _work):
        text = engine.extract_text(pdf)
        return [("Hello inline" in text, "extract_text_after_inline", "got %r" % text)]
    return Case("extract_text_after_inline", pdf, 72, 24, expected=None, gs=False, check=check)


def case_truncated_no_ei():
    data = rgb_data_solid(4, 4, RED)
    content = b"q 8 0 0 8 0 0 cm BI /W 8 /H 8 /CS /RGB /BPC 8 ID\n" + data  # no EI, EOF
    cv = Canvas(8, 8)
    return Case("truncated_no_ei", page_pdf(8, 8, [content]), 8, 8, cv.rgba(), gs=False,
                note="no EI: paints nothing")


def case_dict_over_cap():
    big = b"/W 1 /H 1 /X" + b"A" * 70000 + b" 1"
    data = bytes(range(12))
    content = (b"BI " + big + b" ID\n" + data + b" EI\n" + b"0 1 0 rg 0 0 8 8 re f\n")
    cv = Canvas(8, 8)
    cv.rect(0, 0, 8, 8, GREEN)
    return Case("dict_over_cap", page_pdf(8, 8, [content]), 8, 8, cv.rgba(), gs=False,
                note="70 KB dict skipped, stream stays in sync")


def build_cases():
    return [
        case_raw_rgb_full(), case_raw_gray_scaled(), case_full_names_flate(),
        case_flate_png_up_predictor(), case_a85_filter(), case_asciihex_filter(),
        case_runlength_filter(), case_indexed_2bit(), case_imagemask_stencil(),
        case_decode_array_invert(), case_alpha_ca(), case_clip_path(), case_dct_jpeg(),
        case_dct_ei_in_comment(), case_length_hint_embedded_ei(), case_dict_values_with_id(),
        case_order_rects_two_images(), case_ctm_flip_rot180(), case_inline_vs_xobject(),
        case_form_xobject_inline(), case_refill_reader(), case_pbin_parallel(),
        case_extract_text_after_inline(), case_truncated_no_ei(), case_dict_over_cap(),
    ]


# ----------------------------------------------------------------------------
# Comparison, optional Ghostscript reference, and runner
# ----------------------------------------------------------------------------


def compare_pixels(raw, expected, tol):
    nbad = 0
    maxd = 0
    samples = []
    n = len(expected) // 4
    for i in range(n):
        o = i * 4
        d = max(abs(raw[o + c] - expected[o + c]) for c in range(4))
        if d > maxd:
            maxd = d
        if d > tol:
            nbad += 1
            if len(samples) < 6:
                samples.append((i, tuple(raw[o:o + 4]), tuple(expected[o:o + 4])))
    return nbad, maxd, samples


def read_ppm(path):
    data = path.read_bytes()
    pos = 0
    toks = []
    while len(toks) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while data[pos:pos + 1] != b"\n":
                pos += 1
            continue
        start = pos
        while not data[pos:pos + 1].isspace():
            pos += 1
        toks.append(data[start:pos])
    assert toks[0] == b"P6" and toks[3] == b"255", toks
    w, h = int(toks[1]), int(toks[2])
    pos += 1
    return w, h, data[pos:pos + w * h * 3]


def gs_render(gs, pdf_path, w, h, expect_rgba=True):
    out = pdf_path.with_suffix(".gs.ppm")
    cmd = [str(gs), "-q", "-dNOPAUSE", "-dBATCH", "-dSAFER", "-sDEVICE=ppmraw", "-r72",
           "-dGraphicsAlphaBits=1", "-dTextAlphaBits=1", "-sOutputFile=%s" % out, str(pdf_path)]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=180)
    if proc.returncode != 0 or not out.is_file():
        err = proc.stderr.decode("utf-8", "replace").strip().splitlines()
        raise AssertionError("gs exited %d%s" % (proc.returncode, (": " + err[-1][:200]) if err else ""))
    gw, gh, rgb = read_ppm(out)
    if (gw, gh) != (w, h):
        raise AssertionError("gs rendered %dx%d pixels for a %dx%d page" % (gw, gh, w, h))
    if not expect_rgba:
        return rgb
    out_rgba = bytearray(w * h * 4)
    out_rgba[0::4] = rgb[0::3]
    out_rgba[1::4] = rgb[1::3]
    out_rgba[2::4] = rgb[2::3]
    out_rgba[3::4] = b"\xff" * (w * h)
    return bytes(out_rgba)


class Report:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.failures = []

    def check(self, ok, label, detail=""):
        if ok:
            self.passed += 1
        else:
            self.failed += 1
            self.failures.append((label, detail))
        return ok


def describe(samples):
    return ", ".join("px%d got%s want%s" % s for s in samples)


def run_case(case, engine, work, gs, rep):
    path = work / (case.name + ".pdf")
    path.write_bytes(case.pdf)
    notes = [case.note] if case.note else []
    try:
        raw = engine.render_memory(case.pdf, case.w, case.h, num_threads=case.threads)
    except AssertionError as exc:
        rep.check(False, case.name, str(exc))
        return "render failed"

    if case.expected is not None:
        nbad, maxd, samples = compare_pixels(raw, case.expected, case.tol)
        if nbad:
            rep.check(False, case.name, "%d pixels differ by more than %d (max |d|=%d): %s"
                      % (nbad, case.tol, maxd, describe(samples)))
        else:
            rep.check(True, case.name)
        notes.append("max|d|=%d" % maxd)

    if case.compare_serial:
        try:
            serial = engine.render_memory(case.pdf, case.w, case.h, num_threads=1)
            ok = serial == raw
            detail = "" if ok else "threads=1 and threads=%d renders differ" % case.threads
        except AssertionError as exc:
            ok, detail = False, str(exc)
        rep.check(ok, case.name + "/serial-equals-parallel", detail)

    if case.parity_pdf is not None:
        ppath = work / (case.name + ".xobject.pdf")
        ppath.write_bytes(case.parity_pdf)
        try:
            other = engine.render_memory(case.parity_pdf, case.w, case.h, num_threads=case.threads)
            ok = other == raw
            detail = "" if ok else "inline render differs from Image XObject Do render"
        except AssertionError as exc:
            ok, detail = False, str(exc)
        rep.check(ok, case.name + "/parity-with-Do", detail)

    if case.check is not None:
        try:
            results = case.check(engine, case.pdf, work)
        except AssertionError as exc:
            results = [(False, case.name + "/check", str(exc))]
        for ok, label, detail in results:
            rep.check(ok, label, detail)

    if gs and case.gs and case.expected is not None:
        try:
            ref = gs_render(gs, path, case.w, case.h)
            nbad, maxd, samples = compare_pixels(ref, case.expected, max(case.tol, 3))
            if nbad:
                rep.check(False, case.name + "/gs", "gs: %d pixels differ from expectation (max |d|=%d): %s"
                          % (nbad, maxd, describe(samples)))
            else:
                rep.check(True, case.name + "/gs")
            notes.append("gs max|d|=%d" % maxd)
        except AssertionError as exc:
            rep.check(False, case.name + "/gs", str(exc))
    return ", ".join(notes)


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Generated-PDF integration tests for native inline images (BI ID EI).",
        epilog="Without a library argument, the KRET_PDF_LIB environment variable is used.")
    ap.add_argument("library", nargs="?", help="built libkret_pdf_engine shared library to test")
    ap.add_argument("--dump", metavar="DIR", help="keep fixture PDFs and gs PPMs in DIR")
    ap.add_argument("--no-gs", action="store_true",
                    help="skip the Ghostscript cross-check of the analytical expectations")
    ap.add_argument("--filter", metavar="TEXT", help="run only cases whose name contains TEXT")
    args = ap.parse_args(argv)

    lib_path = args.library or os.environ.get("KRET_PDF_LIB")
    if not lib_path:
        ap.error("a shared library path is required (positional argument or KRET_PDF_LIB)")
    if not os.path.isfile(lib_path):
        print("library not found: %s" % lib_path)
        return 2
    try:
        engine = Engine(lib_path)
    except OSError as exc:
        print("cannot load %s: %s" % (lib_path, exc))
        return 2

    cases = build_cases()
    if args.filter:
        cases = [c for c in cases if args.filter in c.name]
        if not cases:
            print("no case name contains %r" % args.filter)
            return 2
    gs = None if args.no_gs else shutil.which("gs")
    if args.no_gs:
        gs_desc = "disabled"
    elif gs:
        gs_desc = "%s (expectations re-checked against it)" % gs
    else:
        gs_desc = "gs not found, skipped"

    tmp = None
    try:
        if args.dump:
            work = Path(args.dump)
            work.mkdir(parents=True, exist_ok=True)
        else:
            tmp = tempfile.TemporaryDirectory(prefix="bp_inline_")
            work = Path(tmp.name)
        print("inline image integration tests: %s (library version %s)" % (engine.path, engine.version()))
        print("  %d cases, fixtures in %s; gs cross-check: %s" % (len(cases), work, gs_desc))
        rep = Report()
        for case in cases:
            failed_before = rep.failed
            note = run_case(case, engine, work, gs, rep)
            status = "ok  " if rep.failed == failed_before else "FAIL"
            extra = " threads=%d" % case.threads if case.threads != 1 else ""
            print("  %s %-28s %dx%d%s  %s" % (status, case.name, case.w, case.h, extra, note))
        print("%d checks passed, %d failed" % (rep.passed, rep.failed))
        if rep.failed:
            print("%d failure(s):" % rep.failed)
            for label, detail in rep.failures[:40]:
                print("  %s%s" % (label, (": " + detail) if detail else ""))
            if len(rep.failures) > 40:
                print("  ... and %d more" % (len(rep.failures) - 40))
        return 1 if rep.failed else 0
    finally:
        if tmp is not None:
            tmp.cleanup()


if __name__ == "__main__":
    sys.exit(main())
