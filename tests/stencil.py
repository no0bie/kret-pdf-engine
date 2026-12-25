#!/usr/bin/env python3
"""Generated-PDF integration tests for 1-bit stencil image XObjects
(/ImageMask true) painting with the current nonstroking fill colour.

Usage:
    python3 tests/stencil.py /path/to/libkret_pdf_engine.so [--dump DIR]
    KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/stencil.py

Fixtures are single-page PDFs written by this file from raw 1-bit sample
grids; no external PDF, image or engine helper is involved. Each page is
MediaBox [0 0 W H] and is rendered at W x H pixels through bp_open_memory and
bp_render_page on an opaque white background. The expected RGBA output is
computed in Python from the bit grid, the fill colour and the graphics state:

  * polarity: a stencil /ImageMask XObject paints the current fill colour on
    the samples that decode to 0. With the default /Decode [0 1] the raw
    sample 0 paints and 1 leaves the page untouched; /Decode [1 0] swaps the
    two, so raw sample 1 paints.
  * colour: the paint colour is the nonstroking fill colour at the time of
    the Do operator, set by rg or g (and sc under an explicit colour space),
    including the CMYK k operator and explicit /Decode [0 1]. The stroking
    colour RG never affects it, and q/Q restores it.
  * alpha: ExtGState /ca multiplies the stencil alpha over the backdrop; an
    ExtGState /SMask (S /Luminosity) soft mask scales the fill per pixel.
  * clipping and soft masks take the temporary-surface path in the renderer
    (the stencil is painted into its own surface, then masked through the
    clip / soft-mask luminance), so those cases check the same colour and
    polarity on that second path as well as on the direct path.
  * placement: a non-trivial CTM scales and offsets the stencil; samples are
    point sampled at each device pixel centre.
  * Flate-compressed stencil streams, 13-column rows with 1-bit padding, and
    a 256x256 stencil rendered with four threads (serial result identical).

When Ghostscript (gs) is installed, every fixture is also rendered with it
and its pixels are compared with the same analytical expectation (--no-gs
skips this), which keeps the expected values honest independently of the
library.

Exit codes: 0 all checks passed, 1 one or more checks failed, 2 setup error.
"""
import argparse
import ctypes as C
import math
import os
import shutil
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

TOL = 1                      # allowed 8-bit channel error for comparisons
WHITE = (255, 255, 255, 255)
PAGE_MATRIX = None           # sentinel: image covers the whole page [0 0 W H]


# ----------------------------------------------------------------------------
# Minimal PDF writer and fixture builders
# ----------------------------------------------------------------------------


class PDF:
    """Tiny PDF 1.7 writer: raw object bodies, classic xref, binary streams."""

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

    def add_stream(self, data, extra=""):
        raw = data if isinstance(data, bytes) else data.encode("latin-1")
        head = ("<< /Length %d %s >>\nstream\n" % (len(raw), extra.strip())).encode("latin-1")
        return self.add(head + raw + b"\nendstream")

    def build(self, root_id):
        out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
        offsets = [0] * len(self.objs)
        for i in range(1, len(self.objs)):
            offsets[i] = len(out)
            out += ("%d 0 obj\n" % i).encode("latin-1") + self.objs[i] + b"\nendobj\n"
        xref = len(out)
        out += ("xref\n0 %d\n" % len(self.objs)).encode("latin-1") + b"0000000000 65535 f \n"
        for i in range(1, len(self.objs)):
            out += ("%010d 00000 n \n" % offsets[i]).encode("latin-1")
        out += ("trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n"
                % (len(self.objs), root_id, xref)).encode("latin-1")
        return bytes(out)


class StencilPage:
    """Single-page document with a W x H MediaBox, XObjects and ExtGStates."""

    def __init__(self, w, h):
        self.w = w
        self.h = h
        self.pdf = PDF()
        self.cat = self.pdf.reserve()
        self.pages = self.pdf.reserve()
        self.page = self.pdf.reserve()
        self.content = self.pdf.reserve()
        self.xobjects = {}
        self.extgstates = {}

    def stream(self, data, extra=""):
        return self.pdf.add_stream(data, extra)

    def xobject(self, name, data, extra=""):
        num = self.stream(data, extra)
        self.xobjects[name] = num
        return num

    def extgstate(self, name, body):
        self.extgstates[name] = body

    def finish(self, content):
        content = content.encode("latin-1") if isinstance(content, str) else content
        self.pdf.set(self.content,
                     b"<< /Length %d >>\nstream\n" % len(content) + content + b"\nendstream")
        self.pdf.set(self.cat, "<< /Type /Catalog /Pages %d 0 R >>" % self.pages)
        self.pdf.set(self.pages, "<< /Type /Pages /Kids [%d 0 R] /Count 1 >>" % self.page)
        refs = " ".join("/%s %d 0 R" % (name, num) for name, num in self.xobjects.items())
        res = "/Resources << /XObject << %s >>" % refs
        if self.extgstates:
            egs = " ".join("/%s %s" % (name, body) for name, body in self.extgstates.items())
            res += " /ExtGState << %s >>" % egs
        res += " >>"
        self.pdf.set(self.page,
                     "<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %g %g] %s /Contents %d 0 R >>"
                     % (self.pages, self.w, self.h, res, self.content))
        return self.pdf.build(self.cat)


# ----------------------------------------------------------------------------
# Sample and bit packing helpers
# ----------------------------------------------------------------------------


def pattern_bits(rows):
    """['0110', ...] -> list of [0, 1, ...] rows, top row first."""
    out = []
    for i, row in enumerate(rows):
        if any(c not in "01" for c in row):
            raise ValueError("mask row %d is not binary: %r" % (i, row))
        out.append([int(c) for c in row])
    width = len(out[0])
    if any(len(r) != width for r in out):
        raise ValueError("mask rows differ in length")
    return out


def pack_bits(rows):
    """Pack 0/1 rows MSB first; each row is padded to a byte boundary."""
    out = bytearray()
    for row in rows:
        acc = n = 0
        for bit in row:
            acc = (acc << 1) | (bit & 1)
            n += 1
            if n == 8:
                out.append(acc)
                acc = n = 0
        if n:
            out.append(acc << (8 - n))
    return bytes(out)


def stencil_dict(w, h, decode=None, flate=False):
    """Dictionary tail of a 1-bit ImageMask true stencil XObject.

    decode is None (omit /Decode, i.e. the default [0 1]), 'default' (explicit
    [0 1]) or 'inverted' ([1 0]).
    """
    extra = "/Subtype /Image /Width %d /Height %d /ImageMask true" % (w, h)
    if decode == "default":
        extra += " /Decode [0 1]"
    elif decode == "inverted":
        extra += " /Decode [1 0]"
    elif decode is not None:
        raise ValueError("unknown decode %r" % (decode,))
    if flate:
        extra += " /Filter /FlateDecode"
    return extra


def stencil_stream_data(bits, flate=False):
    raw = pack_bits(bits)
    return zlib.compress(raw, 9) if flate else raw


def fill_u8(rgb):
    return tuple(int(round(255.0 * min(1.0, max(0.0, c)))) for c in rgb)


def rgb_op(rgb):
    return "%g %g %g rg" % tuple(rgb)


# ----------------------------------------------------------------------------
# Analytical expectation (independent of the library under test)
# ----------------------------------------------------------------------------


def mat_invert(m):
    a, b, c, d, e, f = m
    det = a * d - b * c
    if abs(det) < 1e-12:
        raise ValueError("singular matrix %r" % (m,))
    return (d / det, -b / det, -c / det, a / det,
            (c * f - d * e) / det, (b * e - a * f) / det)


def layer_pixel(layer, W, H, x, y):
    """Paint colour/alpha a stencil layer contributes at device pixel (x, y).

    Returns (colour 0..1 tuple, alpha 0..1), or None when the layer does not
    touch this pixel. Device pixels are indexed top-down; PDF user space is
    y-up, so the pixel centre is (x + 0.5, H - (y + 0.5)).
    """
    ux = x + 0.5
    uy = H - (y + 0.5)
    clip = layer.get("clip")
    if clip is not None:
        cx, cy, cw, ch = clip
        if not (cx <= ux < cx + cw and cy <= uy < cy + ch):
            return None
    m = layer.get("ctm") or (W, 0, 0, H, 0, 0)
    inv = mat_invert(m)
    u = inv[0] * (ux - m[4]) + inv[2] * (uy - m[5])
    v = inv[1] * (ux - m[4]) + inv[3] * (uy - m[5])
    if not (0.0 <= u < 1.0 and 0.0 <= v < 1.0):
        return None
    bits = layer["bits"]
    ih, iw = len(bits), len(bits[0])
    ix = int(math.floor(u * iw))
    iy = int(math.floor((1.0 - v) * ih))
    if ix < 0 or ix >= iw or iy < 0 or iy >= ih:
        return None
    if bits[iy][ix] != layer["paint_bit"]:
        return None
    alpha = layer.get("alpha")
    if callable(alpha):
        alpha = alpha(x, y)
    if alpha is None:
        alpha = 1.0
    return layer["rgb"], min(1.0, max(0.0, alpha))


def expect_pixels(W, H, layers):
    """Composite stencil layers in order over an opaque white page."""
    out = []
    for y in range(H):
        for x in range(W):
            cur = WHITE
            for layer in layers:
                hit = layer_pixel(layer, W, H, x, y)
                if hit is None:
                    continue
                rgb, a = hit
                col = fill_u8(rgb)
                if a >= 1.0:
                    cur = (col[0], col[1], col[2], 255)
                elif a > 0.0:
                    cur = tuple(int(round(a * col[k] + (1.0 - a) * cur[k]))
                                for k in range(3)) + (255,)
            out.append(cur)
    return out


def simple_pdf(W, H, bits, fill=None, decode=None, flate=False, content=None,
               extgstates=None):
    """Page with one full-page stencil image; default content fills the page."""
    page = StencilPage(W, H)
    page.xobject("Im0", stencil_stream_data(bits, flate),
                 stencil_dict(len(bits[0]), len(bits), decode=decode, flate=flate))
    for name, body in (extgstates or {}).items():
        page.extgstate(name, body)
    if content is None:
        content = "q %s %d 0 0 %d 0 0 cm /Im0 Do Q\n" % (fill or "0 g", W, H)
    return page.finish(content)


class Case:
    """One generated PDF fixture and its analytically expected RGBA pixels."""

    def __init__(self, name, pdf, w, h, expected, threads=1, compare_serial=False,
                 gs_tol=TOL, skip_gs=None):
        if len(expected) != w * h:
            raise ValueError("%s: %d expected pixels for %dx%d" % (name, len(expected), w, h))
        self.name = name
        self.pdf = pdf
        self.w = w
        self.h = h
        self.expected = expected
        self.threads = threads
        self.compare_serial = compare_serial
        self.gs_tol = gs_tol
        self.skip_gs = skip_gs


# ----------------------------------------------------------------------------
# Case groups
# ----------------------------------------------------------------------------


def colour_cases():
    """Fill colour sources and polarity on the direct (unclipped) path."""
    cases = []

    # 13 columns: rows are padded to two bytes, exercising bit order and
    # padding. Default /Decode is [0 1]: raw 0 paints, raw 1 stays white.
    W, H = 13, 5
    bits = pattern_bits([
        "0100110101011",
        "1001011010010",
        "0000111100111",
        "1111000011000",
        "0101010101010",
    ])
    cases.append(Case("rgb_red_default_decode",
                      simple_pdf(W, H, bits, "1 0 0 rg"), W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=(1, 0, 0))])))

    W, H = 6, 4
    bits = pattern_bits(["010110", "101001", "001100", "110011"])
    cases.append(Case("rgb_green_explicit_default_decode",
                      simple_pdf(W, H, bits, "0 1 0 rg", decode="default"), W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=(0, 1, 0))])))

    # Inverted mask /Decode [1 0]: raw sample 1 paints the fill colour.
    W, H = 7, 3
    bits = pattern_bits(["0100110", "1011001", "0010110"])
    cases.append(Case("rgb_blue_inverted_decode",
                      simple_pdf(W, H, bits, "0 0 1 rg", decode="inverted"), W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=1, rgb=(0, 0, 1))])))
    assert expect_pixels(W, H, [dict(bits=bits, paint_bit=1, rgb=(0, 0, 1))]) != \
        expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=(0, 0, 1))])

    W, H = 9, 4
    bits = pattern_bits(["011010011", "100101100", "001111000", "110000111"])
    cases.append(Case("gray_fill_g_operator",
                      simple_pdf(W, H, bits, "0.2 g"), W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=(0.2, 0.2, 0.2))])))

    # Explicit colour space with sc instead of the rg shortcut.
    W, H = 5, 4
    bits = pattern_bits(["01010", "10101", "00110", "11001"])
    fill = (0.8, 0.4, 0.2)
    cases.append(Case("device_rgb_cs_sc_fill",
                      simple_pdf(W, H, bits, "/DeviceRGB cs 0.8 0.4 0.2 sc"), W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=fill)])))

    # Black fill proves the paint colour is the fill itself (not a default).
    W, H = 4, 3
    bits = pattern_bits(["0101", "1010", "0110"])
    cases.append(Case("black_fill_zero_g",
                      simple_pdf(W, H, bits, "0 g", decode="inverted"), W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=1, rgb=(0, 0, 0))])))

    # DeviceCMYK fill: r=(1-c)(1-k), g=(1-m)(1-k), b=(1-y)(1-k).
    W, H = 6, 4
    bits = pattern_bits(["011010", "100101", "000111", "111000"])
    c, m, y, k = 0.1, 0.2, 0.3, 0.4
    rgb = ((1 - c) * (1 - k), (1 - m) * (1 - k), (1 - y) * (1 - k))
    cases.append(Case("cmyk_fill_k_operator",
                      simple_pdf(W, H, bits, "0.1 0.2 0.3 0.4 k"), W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=rgb)]),
                      skip_gs="Ghostscript maps DeviceCMYK fills through its own profile, "
                              "not the (1-c)(1-k) formula"))

    # Stroking colour must not leak into the stencil: RG is blue, rg purple.
    W, H = 6, 4
    bits = pattern_bits(["101100", "010011", "111000", "000111"])
    content = "q 0 0 1 RG 0.5 0 0.5 rg 6 0 0 4 0 0 cm /Im0 Do Q\n"
    cases.append(Case("stroke_colour_ignored_uses_fill",
                      simple_pdf(W, H, bits, content=content), W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=(0.5, 0, 0.5))])))

    # Flate-compressed 1-bit stencil with a non-byte-aligned width.
    W, H = 13, 9
    bits = [[((x * 7 + y * 5) // 3 + x * y) & 1 for x in range(W)] for y in range(H)]
    cases.append(Case("flate_stencil_stream",
                      simple_pdf(W, H, bits, "0.3 0.7 0.1 rg", flate=True), W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=(0.3, 0.7, 0.1))])))
    return cases


def placement_cases():
    """Scaled and offset stencil: point sampling through the image CTM."""
    cases = []
    W, H = 12, 8
    bits = pattern_bits(["1010", "0110"])
    ctm = (6.0, 0.0, 0.0, 4.0, 2.0, 2.0)
    fill = (0.9, 0.5, 0.1)
    content = "q 0.9 0.5 0.1 rg 6 0 0 4 2 2 cm /Im0 Do Q\n"
    page = StencilPage(W, H)
    page.xobject("Im0", stencil_stream_data(bits),
                 stencil_dict(4, 2, decode="inverted"))
    pdf = page.finish(content)
    exp = expect_pixels(W, H, [dict(bits=bits, paint_bit=1, rgb=fill, ctm=ctm)])
    # The stencil covers x in [2, 8), y in [2, 6); everything else stays white.
    painted = sum(1 for p in exp if p != WHITE)
    assert 0 < painted < len(exp)
    cases.append(Case("scaled_offset_inverted_decode", pdf, W, H, exp))
    return cases


def clipped_cases():
    """Clip and soft-mask paths: the renderer paints the stencil into a
    temporary surface, then masks it through the clip or soft-mask luminance.
    These cases check the fill colour and polarity on that second path."""
    cases = []

    # Three clipped draws of the same stencil in one page: red, then gray
    # inside a nested q/Q, then red again after the state is restored; the
    # last draw also sets a blue stroking colour that must be ignored.
    W, H = 12, 6
    bits = pattern_bits([
        "010011010011",
        "101100101100",
        "001101110010",
        "110010001101",
        "011011010110",
        "100100101001",
    ])
    page = StencilPage(W, H)
    page.xobject("Im0", stencil_stream_data(bits), stencil_dict(W, H))
    content = (
        "1 0 0 rg\n"
        "q 0 0 4 6 re W n 12 0 0 6 0 0 cm /Im0 Do Q\n"
        "q 4 0 4 6 re W n q 0.2 g 12 0 0 6 0 0 cm /Im0 Do Q Q\n"
        "q 8 0 4 6 re W n 0 0 1 RG 12 0 0 6 0 0 cm /Im0 Do Q\n"
    )
    pdf = page.finish(content)
    exp = expect_pixels(W, H, [
        dict(bits=bits, paint_bit=0, rgb=(1, 0, 0), clip=(0, 0, 4, 6)),
        dict(bits=bits, paint_bit=0, rgb=(0.2, 0.2, 0.2), clip=(4, 0, 4, 6)),
        dict(bits=bits, paint_bit=0, rgb=(1, 0, 0), clip=(8, 0, 4, 6)),
    ])
    cols = {exp[x][:3] for x in range(W)}
    assert cols == {(255, 0, 0), (51, 51, 51), (255, 255, 255)}
    cases.append(Case("clipped_three_draws_state_and_stroke", pdf, W, H, exp))

    # Clipped inverted mask: decoded polarity must hold on the temp path too.
    W, H = 10, 6
    bits = pattern_bits([
        "1010101010",
        "0101010101",
        "1100110011",
        "0011001100",
        "0110100101",
        "1001011010",
    ])
    fill = (0.2, 0.6, 0.9)
    clip = (2, 1, 6, 4)
    page = StencilPage(W, H)
    page.xobject("Im0", stencil_stream_data(bits),
                 stencil_dict(W, H, decode="inverted"))
    content = ("q 0.2 0.6 0.9 rg 2 1 6 4 re W n 10 0 0 6 0 0 cm /Im0 Do Q\n")
    pdf = page.finish(content)
    exp = expect_pixels(W, H, [dict(bits=bits, paint_bit=1, rgb=fill, clip=clip)])
    cases.append(Case("clipped_inverted_decode", pdf, W, H, exp))

    # ExtGState /SMask (S /Luminosity) on a stencil: the temporary surface
    # path with alpha 1 and normal blend, then composited through the soft
    # mask luminance (the gray group image is 0 on the left, 1 on the right).
    W, H = 8, 6
    bits = pattern_bits([
        "01001010",
        "10110010",
        "00011100",
        "11000110",
        "01101001",
        "10010110",
    ])
    fill = (0.8, 0.1, 0.1)
    gray = bytes(0 if x < W // 2 else 255 for _y in range(H) for x in range(W))
    page = StencilPage(W, H)
    page.xobject("Im0", stencil_stream_data(bits), stencil_dict(W, H))
    mid = page.stream(gray, "/Subtype /Image /Width %d /Height %d "
                            "/ColorSpace /DeviceGray /BitsPerComponent 8" % (W, H))
    form = page.stream("q %d 0 0 %d 0 0 cm /M Do Q\n" % (W, H),
                       "/Type /XObject /Subtype /Form /BBox [0 0 %d %d] "
                       "/Group << /S /Transparency /CS /DeviceGray >> "
                       "/Resources << /XObject << /M %d 0 R >> >>" % (W, H, mid))
    page.extgstate("GS0", "<< /Type /ExtGState /SMask << /S /Luminosity /G %d 0 R >> >>" % form)
    content = "q %s /GS0 gs %d 0 0 %d 0 0 cm /Im0 Do Q\n" % (rgb_op(fill), W, H)
    pdf = page.finish(content)
    exp = expect_pixels(W, H, [
        dict(bits=bits, paint_bit=0, rgb=fill, alpha=lambda x, _y: 0.0 if x < W // 2 else 1.0),
    ])
    # Left half is fully transparent, right half is the fill wherever bit 0.
    assert all(exp[y * W + x] == WHITE for y in range(H) for x in range(W // 2))
    assert any(exp[y * W + x][:3] == fill_u8(fill) for y in range(H)
               for x in range(W // 2, W))
    cases.append(Case("softmask_stencil_fill_colour", pdf, W, H, exp))

    # ExtGState /ca on the direct path: fill alpha 0.5 over white.
    W, H = 6, 4
    bits = pattern_bits(["010110", "101001", "001011", "110100"])
    fill = (0.4, 0.2, 0.8)
    page = StencilPage(W, H)
    page.xobject("Im0", stencil_stream_data(bits), stencil_dict(W, H))
    page.extgstate("GS0", "<< /Type /ExtGState /ca 0.5 >>")
    content = "q %s /GS0 gs %d 0 0 %d 0 0 cm /Im0 Do Q\n" % (rgb_op(fill), W, H)
    pdf = page.finish(content)
    exp = expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=fill, alpha=0.5)])
    cases.append(Case("fill_alpha_ca_direct_path", pdf, W, H, exp))
    return cases


def large_cases():
    """256x256 stencils cross the renderer's multi-row worker threshold."""
    W = H = 256
    bits = [[((x * 37 + y * 17) // 5 + (x ^ y)) & 1 for x in range(W)] for y in range(H)]
    cases = []

    fill = (0.2, 0.8, 0.4)
    page = StencilPage(W, H)
    page.xobject("Im0", stencil_stream_data(bits, flate=True),
                 stencil_dict(W, H, flate=True))
    pdf = page.finish("q %s %d 0 0 %d 0 0 cm /Im0 Do Q\n" % (rgb_op(fill), W, H))
    cases.append(Case("multithread_direct_256", pdf, W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=0, rgb=fill)]),
                      threads=4, compare_serial=True))

    # Clipped 256x256: temporary-surface path, multi-row workers.
    fill = (0.85, 0.35, 0.1)
    clip = (17, 33, 200, 150)
    page = StencilPage(W, H)
    page.xobject("Im0", stencil_stream_data(bits, flate=True),
                 stencil_dict(W, H, decode="inverted", flate=True))
    content = ("q %s 17 33 200 150 re W n %d 0 0 %d 0 0 cm /Im0 Do Q\n"
               % (rgb_op(fill), W, H))
    pdf = page.finish(content)
    cases.append(Case("multithread_clipped_256", pdf, W, H,
                      expect_pixels(W, H, [dict(bits=bits, paint_bit=1, rgb=fill, clip=clip)]),
                      threads=4, compare_serial=True))
    return cases


def build_cases():
    cases = colour_cases() + placement_cases() + clipped_cases() + large_cases()
    names = [c.name for c in cases]
    if len(names) != len(set(names)):
        raise ValueError("duplicate case names")
    return cases


# ----------------------------------------------------------------------------
# Public C API wrapper
# ----------------------------------------------------------------------------


class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double),
                ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


class Engine:
    """Public C API of one built kret-pdf-engine shared library."""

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

    def version(self):
        try:
            return self.lib.bp_version().decode("utf-8", "replace")
        except Exception:
            return "unknown"

    def render_memory(self, pdf_bytes, w, h, num_threads=1):
        err = C.create_string_buffer(1024)
        doc = self.lib.bp_open_memory(pdf_bytes, len(pdf_bytes), err, len(err))
        if not doc:
            raise AssertionError("bp_open_memory failed: %s"
                                 % err.value.decode("utf-8", "replace").strip())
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


# ----------------------------------------------------------------------------
# Pixel comparison and the optional Ghostscript reference
# ----------------------------------------------------------------------------


def compare_pixels(raw, w, h, expected, tol, comps=4):
    """Compare flat raw pixels (comps channels) against expected RGBA tuples.

    Returns (bad_count, max_abs_diff, samples) where samples holds up to eight
    (x, y, got_tuple, expected_tuple) mismatches for reporting.
    """
    nbad = 0
    maxd = 0
    samples = []
    for i, exp in enumerate(expected):
        o = i * comps
        got = tuple(raw[o:o + comps])
        d = 0
        for c in range(comps):
            diff = abs(got[c] - exp[c])
            if diff > d:
                d = diff
        if d > maxd:
            maxd = d
        if d > tol:
            nbad += 1
            if len(samples) < 8:
                samples.append((i % w, i // w, got, exp))
    return nbad, maxd, samples


def describe_mismatch(samples, comps):
    return "; ".join("(%d,%d) got %s expected %s" % (x, y, tuple(got[:comps]), tuple(exp[:comps]))
                     for x, y, got, exp in samples[:4])


def read_ppm(path):
    """Read a binary 8-bit PGM/PPM (P5/P6) with optional '#' comments; return (w, h, rgb_bytes)."""
    data = Path(path).read_bytes()
    toks = []
    pos = 0
    while len(toks) < 4:
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while pos < len(data) and data[pos:pos + 1] not in (b"\n", b"\r"):
                pos += 1
            continue
        start = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        toks.append(data[start:pos])
    if toks[0] not in (b"P5", b"P6"):
        raise AssertionError("unsupported PPM magic %r in %s" % (toks[0], path))
    w, h, maxval = int(toks[1]), int(toks[2]), int(toks[3])
    if maxval != 255:
        raise AssertionError("unsupported PPM maxval %d in %s" % (maxval, path))
    pos += 1
    pix = data[pos:]
    n = 3 if toks[0] == b"P6" else 1
    if len(pix) != w * h * n:
        raise AssertionError("PPM %s has %d pixel bytes for %dx%d" % (path, len(pix), w, h))
    if n == 1:
        pix = bytes(b for v in pix for b in (v, v, v))
    return w, h, pix


def gs_render(gs, pdf_path, w, h):
    """Render page 1 with Ghostscript at 72 dpi (1 px per PDF unit) and return RGB bytes."""
    out = pdf_path.with_suffix(".gs.ppm")
    cmd = [str(gs), "-q", "-dNOPAUSE", "-dBATCH", "-dSAFER", "-sDEVICE=ppmraw", "-r72",
           "-dGraphicsAlphaBits=1", "-dTextAlphaBits=1",
           "-sOutputFile=%s" % out, str(pdf_path)]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
    if proc.returncode != 0 or not out.is_file():
        err = proc.stderr.decode("utf-8", "replace").strip().splitlines()
        raise AssertionError("gs exited %d%s" % (proc.returncode,
                                                 (": " + err[-1][:200]) if err else ""))
    gw, gh, rgb = read_ppm(out)
    if (gw, gh) != (w, h):
        raise AssertionError("gs rendered %dx%d pixels for a %dx%d page" % (gw, gh, w, h))
    return rgb


# ----------------------------------------------------------------------------
# Runner
# ----------------------------------------------------------------------------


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


def run_case(case, engine, workdir, gs, rep):
    path = workdir / (case.name + ".pdf")
    path.write_bytes(case.pdf)
    try:
        raw = engine.render_memory(case.pdf, case.w, case.h, num_threads=case.threads)
    except AssertionError as exc:
        rep.check(False, case.name, str(exc))
        return "render failed"

    nbad, maxd, samples = compare_pixels(raw, case.w, case.h, case.expected, TOL, 4)
    if nbad:
        rep.check(False, case.name, "%d of %d pixels differ by more than %d (max |d|=%d): %s"
                  % (nbad, len(case.expected), TOL, maxd, describe_mismatch(samples, 4)))
    else:
        rep.check(True, case.name)
    note = "max|d|=%d" % maxd

    if case.compare_serial:
        try:
            serial = engine.render_memory(case.pdf, case.w, case.h, num_threads=1)
            ok = serial == raw
            detail = "" if ok else "one-thread and %d-thread renders differ" % case.threads
        except AssertionError as exc:
            ok, detail = False, str(exc)
        rep.check(ok, case.name + " threads 1 vs %d identical" % case.threads, detail)

    if gs is not None and case.skip_gs:
        note += "; gs skipped"
    elif gs is not None:
        try:
            gs_rgb = gs_render(gs, path, case.w, case.h)
            gnbad, gmaxd, gsamples = compare_pixels(gs_rgb, case.w, case.h, case.expected,
                                                     case.gs_tol, 3)
            if gnbad:
                rep.check(False, case.name + " [gs cross-check]",
                          "Ghostscript disagrees with the analytical expectation on %d of %d "
                          "pixels (max |d|=%d): %s"
                          % (gnbad, len(case.expected), gmaxd, describe_mismatch(gsamples, 3)))
                note += "; gs MISMATCH"
            else:
                rep.check(True, case.name + " [gs cross-check]")
                note += "; gs ok"
        except Exception as exc:
            rep.check(False, case.name + " [gs cross-check]", str(exc))
            note += "; gs error"
    return note


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Generated-PDF integration tests for stencil image XObjects "
                    "painted with the current fill colour.",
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
            tmp = tempfile.TemporaryDirectory(prefix="bp_stencil_")
            work = Path(tmp.name)
        print("stencil integration tests: %s (library version %s)" % (engine.path, engine.version()))
        print("  %d cases, fixtures in %s; gs cross-check: %s" % (len(cases), work, gs_desc))
        rep = Report()
        for case in cases:
            failed_before = rep.failed
            note = run_case(case, engine, work, gs, rep)
            status = "ok  " if rep.failed == failed_before else "FAIL"
            extra = " threads=%d" % case.threads if case.threads != 1 else ""
            print("  %s %-42s %dx%d%s  %s" % (status, case.name, case.w, case.h, extra, note))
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
