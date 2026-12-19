#!/usr/bin/env python3
"""Generated-PDF integration tests for explicit image masking through the
public kret-pdf-engine C API: /Mask stencil streams, colour-key /Mask arrays
and /SMask soft masks.

Usage:
    python3 tests/image_masks.py /path/to/libkret_pdf_engine.so [--dump DIR]
    KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/image_masks.py

Fixtures are single-page PDFs written by this file from raw sample arrays; no
external PDF, image or engine helper is involved. Each page is MediaBox
[0 0 W H] with the image covering the whole page, and is rendered at W x H
pixels through bp_open_memory (or bp_open_file for the file API case) and
bp_render_page on an opaque white background. With that 1:1 mapping the
expected RGBA output is computed in Python directly from the samples:

  * an explicit /Mask stencil stream (ImageMask true, 1 bit) masks the base
    sample where the decoded mask sample is 1; /Decode [1 0] on the mask
    reverses that. A mask whose dimensions differ from the base is scaled to
    the base sample grid and sampled at each base sample centre.
  * a /SMask soft mask (DeviceGray, 1 bit or 8 bit) supplies opacity per
    sample: 0 is transparent, 1 is opaque, mapped through /Decode (default
    [0 1], inverted [1 0], or a non-unit range). The result is composited over
    white.
  * a colour-key /Mask array [lo hi ...] makes a sample transparent when every
    raw component lies inside its inclusive range. The comparison uses raw
    source samples before /Decode; surviving samples are then decoded.

Coverage: 1-bit stencil masks, 8-bit and 1-bit soft masks, default and
inverted /Decode, non-unit /Decode range, masks smaller and larger than the
base image (integer and non-integer ratios), gray and RGB bases, exact and
ranged colour keys, raw-domain colour key versus /Decode, Flate-compressed
images, a 256x256 four-thread render cross-checked against one thread, and
bp_open_file / bp_page_count / bp_page_info.

When Ghostscript (gs) is installed, every fixture is also rendered with it and
its pixels are compared with the same analytical expectation (--no-gs skips
this), which keeps the expected values honest independently of the library.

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

# A 6x4 RGB palette with varied hues, black, white and channel-distinct values,
# so row/column swaps and channel swaps show up as pixel differences.
RGB_PALETTE_6x4 = [
    (200, 0, 255), (10, 128, 250), (250, 240, 10), (0, 0, 0), (255, 255, 255), (77, 33, 199),
    (180, 60, 20), (20, 200, 120), (90, 90, 90), (240, 10, 140), (30, 140, 220), (160, 160, 40),
    (12, 34, 56), (78, 90, 123), (145, 167, 189), (200, 100, 50), (5, 250, 125), (225, 35, 135),
    (60, 60, 60), (130, 130, 130), (255, 128, 0), (0, 128, 255), (128, 0, 64), (64, 192, 128),
]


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


class PdfDoc:
    """Single-page document: catalog, pages, page and content stream first."""

    def __init__(self):
        self.pdf = PDF()
        self.cat = self.pdf.reserve()
        self.pages = self.pdf.reserve()
        self.page = self.pdf.reserve()
        self.content = self.pdf.reserve()

    def stream(self, data, extra=""):
        return self.pdf.add_stream(data, extra)

    def finish(self, page_w, page_h, xobjects, content):
        content = content.encode("latin-1") if isinstance(content, str) else content
        self.pdf.set(self.content,
                     b"<< /Length %d >>\nstream\n" % len(content) + content + b"\nendstream")
        self.pdf.set(self.cat, "<< /Type /Catalog /Pages %d 0 R >>" % self.pages)
        self.pdf.set(self.pages, "<< /Type /Pages /Kids [%d 0 R] /Count 1 >>" % self.page)
        refs = " ".join("/%s %d 0 R" % (name, num) for name, num in xobjects.items())
        self.pdf.set(self.page,
                     "<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %g %g] "
                     "/Resources << /XObject << %s >> >> /Contents %d 0 R >>"
                     % (self.pages, page_w, page_h, refs, self.content))
        return self.pdf.build(self.cat)


def plain_image_pdf(W, H, data, img_dict):
    """One image XObject filling the whole W x H page at 1:1 sample size."""
    d = PdfDoc()
    img = d.stream(data, "/Subtype /Image /Width %d /Height %d %s" % (W, H, img_dict))
    return d.finish(W, H, {"Im0": img}, "q %d 0 0 %d 0 0 cm /Im0 Do Q\n" % (W, H))


def masked_image_pdf(W, H, base_data, base_dict, mask_data, mask_dict, mask_key="Mask",
                     flate_base=False, flate_mask=False):
    """One image XObject whose dictionary references a separate mask stream.

    mask_key is "Mask" for a 1-bit stencil /Mask stream or "SMask" for a soft
    mask. base_dict holds the base entries that follow /Width and /Height;
    mask_dict is the complete mask tail, starting with /Width. Both may carry
    a /Decode and (with flate_*) a /Filter added here. The mask object is
    written before the base image and referenced indirectly.
    """
    d = PdfDoc()
    if flate_mask:
        mask_data = zlib.compress(mask_data, 9)
        mask_dict += " /Filter /FlateDecode"
    mid = d.stream(mask_data, "/Subtype /Image " + mask_dict)
    if flate_base:
        base_data = zlib.compress(base_data, 9)
        base_dict += " /Filter /FlateDecode"
    base_dict += " /%s %d 0 R" % (mask_key, mid)
    img = d.stream(base_data, "/Subtype /Image /Width %d /Height %d %s" % (W, H, base_dict))
    return d.finish(W, H, {"Im0": img}, "q %d 0 0 %d 0 0 cm /Im0 Do Q\n" % (W, H))


def gray8_dict(extra=""):
    return ("/ColorSpace /DeviceGray /BitsPerComponent 8 " + extra).strip()


def rgb8_dict(extra=""):
    return ("/ColorSpace /DeviceRGB /BitsPerComponent 8 " + extra).strip()


def stencil_dict(mw, mh, inverted=False):
    """Dictionary tail of a 1-bit ImageMask true stencil (no ColorSpace/BitsPerComponent)."""
    return "/Width %d /Height %d /ImageMask true%s" % (
        mw, mh, " /Decode [1 0]" if inverted else "")


def smask_gray_dict(mw, mh, decode=None):
    extra = ""
    if decode is not None:
        extra = " /Decode [%s]" % " ".join("%g" % v for v in decode)
    return "/Width %d /Height %d /ColorSpace /DeviceGray /BitsPerComponent 8%s" % (mw, mh, extra)


def smask_1bit_dict(mw, mh, inverted=False):
    return "/Width %d /Height %d /ColorSpace /DeviceGray /BitsPerComponent 1%s" % (
        mw, mh, " /Decode [1 0]" if inverted else "")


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


def flatten(rows):
    out = []
    for row in rows:
        out.extend(row)
    return out


def gray_values(W, H, seed=0):
    """8-bit gray samples in [16, 238]: distinct, never black and never near white."""
    return [16 + ((y * W + x) * 37 + x * 5 + seed * 53) % 223 for y in range(H) for x in range(W)]


def rgb_flat(pixels):
    return [c for p in pixels for c in p]


# ----------------------------------------------------------------------------
# Analytical expectations (independent of the library under test)
# ----------------------------------------------------------------------------


def src_index(i, main, mask):
    """Mask sample selected for base sample i when `mask` samples span `main`.

    The mask is scaled onto the base sample grid and point-sampled: base sample
    i uses the mask cell that contains its centre, floor((i + 0.5) * mask / main).
    """
    j = int(math.floor((i + 0.5) * mask / float(main)))
    if j < 0:
        return 0
    if j >= mask:
        return mask - 1
    return j


def over_white(rgb, alpha):
    """Normal-blend an rgb colour (0..1 per channel) at `alpha` over opaque white."""
    if alpha <= 0.0:
        return WHITE
    ch = []
    for c in rgb:
        v = c if alpha >= 1.0 else alpha * c + (1.0 - alpha)
        ch.append(int(round(255.0 * min(1.0, max(0.0, v)))))
    return (ch[0], ch[1], ch[2], 255)


def decode_unit(sample, max_sample, decode):
    """Map a raw sample 0..max_sample through an optional (dmin, dmax) Decode pair, clamped to [0, 1]."""
    if decode is None:
        return sample / float(max_sample)
    dmin, dmax = decode
    v = dmin + (sample / float(max_sample)) * (dmax - dmin)
    return min(1.0, max(0.0, v))


def base_rgb01(base, comps, p, decode=None):
    """Decoded colour (0..1 per channel) of 8-bit base sample p."""
    if comps == 1:
        v = decode_unit(base[p], 255, decode[0] if decode else None)
        return (v, v, v)
    return tuple(decode_unit(base[p * comps + c], 255, decode[c] if decode else None)
                 for c in range(3))


def expect_stencil_mask(W, H, base, comps, bits, inverted=False, base_decode=None):
    """Base image with an explicit 1-bit /Mask stencil stream.

    A raw mask sample of 0 leaves the base sample visible and 1 masks it out
    (page white) under the default Decode [0 1]; `inverted` (mask Decode
    [1 0]) swaps the two. The mask is scaled to the base sample grid.
    """
    mh, mw = len(bits), len(bits[0])
    out = []
    for y in range(H):
        mrow = bits[src_index(y, H, mh)]
        for x in range(W):
            bit = mrow[src_index(x, W, mw)]
            visible = (bit == 1) if inverted else (bit == 0)
            if not visible:
                out.append(WHITE)
                continue
            rgb = base_rgb01(base, comps, y * W + x, base_decode)
            out.append(tuple(int(round(255.0 * c)) for c in rgb) + (255,))
    return out


def expect_soft_mask(W, H, base, comps, alpha_rows):
    """Base image with a soft mask.

    alpha_rows[my][mx] is the opacity (0 transparent .. 1 opaque) that mask
    sample (mx, my) decodes to; the mask is scaled to the base sample grid.
    """
    mh, mw = len(alpha_rows), len(alpha_rows[0])
    out = []
    for y in range(H):
        arow = alpha_rows[src_index(y, H, mh)]
        for x in range(W):
            a = min(1.0, max(0.0, arow[src_index(x, W, mw)]))
            out.append(over_white(base_rgb01(base, comps, y * W + x), a))
    return out


def expect_colour_key(W, H, samples, comps, ranges, decode=None):
    """Base image with a colour-key /Mask array.

    A sample is masked (page white) when every raw component lies inside its
    inclusive (lo, hi) range. The test is made on raw source samples, before
    /Decode; surviving samples are then displayed through the optional Decode
    array (one (dmin, dmax) pair per component, or None).
    """
    out = []
    for p in range(W * H):
        raw = samples[p * comps:(p + 1) * comps]
        if all(lo <= raw[c] <= hi for c, (lo, hi) in enumerate(ranges)):
            out.append(WHITE)
            continue
        rgb = base_rgb01(samples, comps, p, decode)
        out.append(tuple(int(round(255.0 * c)) for c in rgb) + (255,))
    return out


class Case:
    """One generated PDF fixture and its analytically expected RGBA pixels."""

    def __init__(self, name, pdf, w, h, expected, threads=1, open_mode="memory",
                 compare_serial=False):
        if len(expected) != w * h:
            raise ValueError("%s: %d expected pixels for %dx%d" % (name, len(expected), w, h))
        self.name = name
        self.pdf = pdf
        self.w = w
        self.h = h
        self.expected = expected
        self.threads = threads
        self.open_mode = open_mode
        self.compare_serial = compare_serial


# ----------------------------------------------------------------------------
# Case groups
# ----------------------------------------------------------------------------


def mask_stream_cases():
    """/Mask referencing a 1-bit stencil stream (ImageMask true)."""
    cases = []

    # Same-size mask, 11 columns: rows are padded to two bytes, exercising bit
    # order and row padding. Default Decode [0 1]: 0 shows the base, 1 hides it.
    W, H = 11, 5
    bits = pattern_bits([
        "01101001011",
        "10010110100",
        "00001111001",
        "11110000110",
        "01010101010",
    ])
    base = gray_values(W, H, seed=1)
    exp_default = expect_stencil_mask(W, H, base, 1, bits)
    exp_inverted = expect_stencil_mask(W, H, base, 1, bits, inverted=True)
    assert exp_default != exp_inverted
    for name, inv, exp in (("mask_stream_gray_default_decode", False, exp_default),
                           ("mask_stream_gray_decode_inverted", True, exp_inverted)):
        pdf = masked_image_pdf(W, H, bytes(base), gray8_dict(), pack_bits(bits),
                               stencil_dict(W, H, inverted=inv), mask_key="Mask")
        cases.append(Case(name, pdf, W, H, exp))

    # RGB base: colour is preserved wherever the stencil lets it through.
    W, H = 6, 4
    bits = pattern_bits(["101100", "011010", "110011", "001101"])
    base = rgb_flat(RGB_PALETTE_6x4)
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), pack_bits(bits),
                           stencil_dict(W, H), mask_key="Mask")
    cases.append(Case("mask_stream_rgb_base", pdf, W, H, expect_stencil_mask(W, H, base, 3, bits)))

    # /Decode [1 0] on the base image inverts base samples; the stencil is unaffected.
    W, H = 5, 3
    bits = pattern_bits(["10110", "01001", "11100"])
    base = gray_values(W, H, seed=2)
    pdf = masked_image_pdf(W, H, bytes(base), gray8_dict("/Decode [1 0]"), pack_bits(bits),
                           stencil_dict(W, H), mask_key="Mask")
    cases.append(Case("mask_stream_base_decode_inverted", pdf, W, H,
                      expect_stencil_mask(W, H, base, 1, bits, base_decode=((1.0, 0.0),))))

    # Mask smaller than the base image (6x4 over 12x8): each mask sample covers 2x2 base samples.
    W, H, mw, mh = 12, 8, 6, 4
    bits = pattern_bits(["101010", "010101", "110011", "001100"])
    base = gray_values(W, H, seed=3)
    pdf = masked_image_pdf(W, H, bytes(base), gray8_dict(), pack_bits(bits),
                           stencil_dict(mw, mh), mask_key="Mask")
    cases.append(Case("mask_stream_smaller_mask", pdf, W, H, expect_stencil_mask(W, H, base, 1, bits)))

    # Smaller mask (5x3 over 10x6) with /Decode [1 0] on the mask.
    W, H, mw, mh = 10, 6, 5, 3
    bits = pattern_bits(["10110", "01100", "11001"])
    base = gray_values(W, H, seed=4)
    pdf = masked_image_pdf(W, H, bytes(base), gray8_dict(), pack_bits(bits),
                           stencil_dict(mw, mh, inverted=True), mask_key="Mask")
    cases.append(Case("mask_stream_smaller_mask_decode_inverted", pdf, W, H,
                      expect_stencil_mask(W, H, base, 1, bits, inverted=True)))

    # Mask larger than the base image (8x5 over 5x3): non-integer ratio, so each
    # base sample picks the mask cell containing its centre instead of a fixed block.
    W, H, mw, mh = 5, 3, 8, 5
    bits = pattern_bits(["10110010", "01101100", "11001010", "00110101", "10011001"])
    base = [30 + 11 * i for i in range(W * H)]
    pdf = masked_image_pdf(W, H, bytes(base), gray8_dict(), pack_bits(bits),
                           stencil_dict(mw, mh), mask_key="Mask")
    cases.append(Case("mask_stream_larger_mask", pdf, W, H, expect_stencil_mask(W, H, base, 1, bits)))

    # Flate-compressed base and mask streams with /Decode [1 0] on the mask.
    W, H = 8, 4
    bits = pattern_bits(["11001010", "00110101", "10101010", "01010101"])
    base = gray_values(W, H, seed=5)
    pdf = masked_image_pdf(W, H, bytes(base), gray8_dict(), pack_bits(bits),
                           stencil_dict(W, H, inverted=True), mask_key="Mask",
                           flate_base=True, flate_mask=True)
    cases.append(Case("mask_stream_flate_decode_inverted", pdf, W, H,
                      expect_stencil_mask(W, H, base, 1, bits, inverted=True)))
    return cases


def smask_cases():
    """/SMask soft masks: 8-bit and 1-bit gray, default/inverted/ranged Decode, scaling."""
    cases = []

    # 8-bit gray soft mask, same dimensions, alphas over the full range
    # including 0, 1, 254 and 255.
    W, H = 6, 4
    base = rgb_flat(RGB_PALETTE_6x4)
    mask = [[0, 255, 128, 64, 192, 1],
            [17, 51, 102, 153, 204, 254],
            [32, 96, 160, 224, 16, 240],
            [100, 150, 200, 250, 25, 75]]
    mask_bytes = bytes(flatten(mask))
    exp_default = expect_soft_mask(W, H, base, 3, [[s / 255.0 for s in row] for row in mask])
    exp_inverted = expect_soft_mask(W, H, base, 3, [[1.0 - s / 255.0 for s in row] for row in mask])
    assert exp_default != exp_inverted
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), mask_bytes,
                           smask_gray_dict(W, H), mask_key="SMask")
    cases.append(Case("smask_gray_default_decode", pdf, W, H, exp_default))
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), mask_bytes,
                           smask_gray_dict(W, H, (1.0, 0.0)), mask_key="SMask")
    cases.append(Case("smask_gray_decode_inverted", pdf, W, H, exp_inverted))

    # 8-bit gray soft mask with a non-unit Decode range [0.25 0.75]:
    # opacity = 0.25 + 0.5 * sample / 255.
    W, H = 4, 2
    base = rgb_flat([(0, 0, 0), (255, 255, 255), (200, 100, 50), (40, 80, 120),
                     (10, 20, 30), (240, 230, 220), (128, 64, 32), (0, 128, 255)])
    mask = [[0, 64, 128, 255], [32, 96, 160, 224]]
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), bytes(flatten(mask)),
                           smask_gray_dict(W, H, (0.25, 0.75)), mask_key="SMask")
    exp = expect_soft_mask(W, H, base, 3,
                           [[0.25 + 0.5 * s / 255.0 for s in row] for row in mask])
    cases.append(Case("smask_gray_decode_range", pdf, W, H, exp))

    # Soft mask smaller than the RGB base (4x3 over 8x6): each mask sample covers 2x2 base samples.
    W, H, mw, mh = 8, 6, 4, 3
    base = rgb_flat([((17 * x + 53 * y) % 256, (97 * x + 29 * y + 40) % 256,
                      (43 * x * y + 61 * x + 7 * y + 90) % 256)
                     for y in range(H) for x in range(W)])
    mask = [[0, 64, 128, 255], [32, 96, 160, 224], [16, 80, 144, 208]]
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), bytes(flatten(mask)),
                           smask_gray_dict(mw, mh), mask_key="SMask")
    exp = expect_soft_mask(W, H, base, 3, [[s / 255.0 for s in row] for row in mask])
    cases.append(Case("smask_gray_smaller_mask", pdf, W, H, exp))

    # Soft mask larger than the RGB base (10x7 over 4x3): non-integer ratio,
    # sampled at the base sample centres.
    W, H, mw, mh = 4, 3, 10, 7
    base = rgb_flat([(0, 0, 0), (255, 255, 255), (200, 100, 50), (40, 80, 120),
                     (10, 20, 30), (240, 230, 220), (128, 64, 32), (0, 128, 255),
                     (70, 140, 210), (210, 140, 70), (90, 180, 30), (30, 90, 180)])
    mask = [[(11 + 13 * (y * mw + x)) & 255 for x in range(mw)] for y in range(mh)]
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), bytes(flatten(mask)),
                           smask_gray_dict(mw, mh), mask_key="SMask")
    exp = expect_soft_mask(W, H, base, 3, [[s / 255.0 for s in row] for row in mask])
    cases.append(Case("smask_gray_larger_mask", pdf, W, H, exp))

    # Flate-compressed base and soft mask, mask /Decode [1 0].
    W, H = 4, 2
    base = rgb_flat([(250, 20, 60), (30, 210, 90), (60, 40, 230), (220, 220, 30),
                     (15, 115, 215), (235, 135, 35), (125, 125, 125), (200, 0, 128)])
    mask = [[0, 85, 170, 255], [20, 110, 200, 240]]
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), bytes(flatten(mask)),
                           smask_gray_dict(W, H, (1.0, 0.0)), mask_key="SMask",
                           flate_base=True, flate_mask=True)
    exp = expect_soft_mask(W, H, base, 3, [[1.0 - s / 255.0 for s in row] for row in mask])
    cases.append(Case("smask_gray_flate_decode_inverted", pdf, W, H, exp))

    # 1-bit gray soft mask, same dimensions, default Decode: raw 0 = transparent, raw 1 = opaque.
    W, H = 8, 3
    base = rgb_flat([((29 * x + 71 * y + 13) % 256, (113 * x + 17 * y + 90) % 256,
                      (7 * x * y + 191 * x + 43 * y + 5) % 256)
                     for y in range(H) for x in range(W)])
    bits = pattern_bits(["10110010", "01101100", "11001011"])
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), pack_bits(bits),
                           smask_1bit_dict(W, H), mask_key="SMask")
    exp = expect_soft_mask(W, H, base, 3, [[float(b) for b in row] for row in bits])
    cases.append(Case("smask_1bit_default_decode", pdf, W, H, exp))

    # 1-bit gray soft mask with /Decode [1 0]: raw 0 = opaque, raw 1 = transparent; gray base.
    W, H = 8, 3
    base = gray_values(W, H, seed=6)
    bits = pattern_bits(["01101001", "10010110", "00111100"])
    pdf = masked_image_pdf(W, H, bytes(base), gray8_dict(), pack_bits(bits),
                           smask_1bit_dict(W, H, inverted=True), mask_key="SMask")
    exp = expect_soft_mask(W, H, base, 1, [[1.0 - b for b in row] for row in bits])
    cases.append(Case("smask_1bit_decode_inverted", pdf, W, H, exp))

    # 1-bit soft mask smaller than the RGB base (6x4 over 12x8).
    W, H, mw, mh = 12, 8, 6, 4
    base = rgb_flat([((17 * x + 53 * y + 9) % 256, (97 * x + 29 * y + 40) % 256,
                      (43 * x * y + 61 * x + 7 * y + 90) % 256)
                     for y in range(H) for x in range(W)])
    bits = pattern_bits(["101010", "010101", "110011", "001100"])
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), pack_bits(bits),
                           smask_1bit_dict(mw, mh), mask_key="SMask")
    exp = expect_soft_mask(W, H, base, 3, [[float(b) for b in row] for row in bits])
    cases.append(Case("smask_1bit_smaller_mask", pdf, W, H, exp))

    # 1-bit soft mask larger than the gray base (8x5 over 5x3): non-integer ratio.
    W, H, mw, mh = 5, 3, 8, 5
    base = [30 + 11 * i for i in range(W * H)]
    bits = pattern_bits(["10110010", "01101100", "11001010", "00110101", "10011001"])
    pdf = masked_image_pdf(W, H, bytes(base), gray8_dict(), pack_bits(bits),
                           smask_1bit_dict(mw, mh), mask_key="SMask")
    exp = expect_soft_mask(W, H, base, 1, [[float(b) for b in row] for row in bits])
    cases.append(Case("smask_1bit_larger_mask", pdf, W, H, exp))

    # 1-bit soft mask smaller (5x3 over 10x6) with /Decode [1 0].
    W, H, mw, mh = 10, 6, 5, 3
    base = rgb_flat([((31 * x + 67 * y + 21) % 256, (89 * x + 41 * y + 70) % 256,
                      (13 * x * y + 173 * x + 59 * y + 110) % 256)
                     for y in range(H) for x in range(W)])
    bits = pattern_bits(["10110", "01100", "11001"])
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), pack_bits(bits),
                           smask_1bit_dict(mw, mh, inverted=True), mask_key="SMask")
    exp = expect_soft_mask(W, H, base, 3, [[1.0 - b for b in row] for row in bits])
    cases.append(Case("smask_1bit_smaller_mask_decode_inverted", pdf, W, H, exp))

    # 256x256 RGB base with a 128x128 gray soft mask (2x2 blocks, varied
    # colours), large enough for the renderer to split rows across four
    # threads; the same fixture is rendered again on one thread in the runner.
    W = H = 256
    mw = mh = 128
    base = rgb_flat([((3 * x + 5 * y) & 255, (7 * x + 11 * y + 40) & 255,
                      (x * y + 13 * x + 17 * y + 80) & 255)
                     for y in range(H) for x in range(W)])
    mask = [[(2 * x + 3 * y + ((x * y) >> 3)) & 255 for x in range(mw)] for y in range(mh)]
    pdf = masked_image_pdf(W, H, bytes(base), rgb8_dict(), bytes(flatten(mask)),
                           smask_gray_dict(mw, mh), mask_key="SMask")
    exp = expect_soft_mask(W, H, base, 3, [[s / 255.0 for s in row] for row in mask])
    cases.append(Case("smask_gray_256x256_threads", pdf, W, H, exp, threads=4, compare_serial=True))
    return cases


def colour_key_cases():
    """Colour-key /Mask arrays on 8-bit gray and RGB images."""
    cases = []

    # Exact gray key [128 128]: only raw sample 128 is masked, its neighbours are not.
    W, H = 8, 2
    base = flatten([[0, 127, 128, 129, 254, 255, 128, 64],
                    [128, 128, 120, 136, 1, 128, 200, 128]])
    ranges = [(128, 128)]
    pdf = plain_image_pdf(W, H, bytes(base), "%s /Mask [128 128]" % gray8_dict())
    cases.append(Case("colorkey_gray_exact", pdf, W, H, expect_colour_key(W, H, base, 1, ranges)))

    # Gray key range [10 20]: both endpoints are inclusive, 9 and 21 are not masked.
    W, H = 8, 2
    base = [0, 9, 10, 11, 15, 19, 20, 21,
            30, 31, 255, 5, 13, 20, 10, 21]
    ranges = [(10, 20)]
    pdf = plain_image_pdf(W, H, bytes(base), "%s /Mask [10 20]" % gray8_dict())
    cases.append(Case("colorkey_gray_range", pdf, W, H, expect_colour_key(W, H, base, 1, ranges)))

    # Gray colour key with base /Decode [1 0]: the key is compared with the raw
    # source sample, so raw 127 (displayed as 128) stays visible while raw 128,
    # 150 and 200 (inside [128 200] before decoding) are masked.
    W, H = 8, 1
    base = [127, 128, 150, 200, 201, 100, 220, 0]
    ranges = [(128, 200)]
    decode = ((1.0, 0.0),)
    pdf = plain_image_pdf(W, H, bytes(base), "%s /Decode [1 0] /Mask [128 200]" % gray8_dict())
    cases.append(Case("colorkey_gray_decode_inverted", pdf, W, H,
                      expect_colour_key(W, H, base, 1, ranges, decode)))

    # Exact RGB key (10, 20, 30): masked only when all three raw components match.
    W, H = 8, 2
    pixels = [(10, 20, 30), (11, 20, 30), (10, 21, 30), (10, 20, 31),
              (9, 20, 30), (10, 19, 30), (10, 20, 29), (200, 100, 50),
              (10, 20, 30), (0, 0, 0), (255, 255, 255), (10, 20, 30),
              (30, 20, 10), (10, 30, 20), (20, 10, 30), (128, 128, 128)]
    base = rgb_flat(pixels)
    ranges = [(10, 10), (20, 20), (30, 30)]
    pdf = plain_image_pdf(W, H, bytes(base), "%s /Mask [10 10 20 20 30 30]" % rgb8_dict())
    cases.append(Case("colorkey_rgb_exact", pdf, W, H, expect_colour_key(W, H, base, 3, ranges)))

    # RGB key ranges [10 40 100 140 200 240]: all-in pixels are masked, pixels
    # with a single channel just outside a range stay visible.
    W, H = 8, 2
    pixels = [(10, 100, 200), (40, 140, 240), (25, 120, 220), (10, 140, 200),
              (40, 100, 240), (25, 120, 200), (9, 120, 220), (41, 120, 220),
              (25, 99, 220), (25, 141, 220), (25, 120, 199), (25, 120, 241),
              (0, 0, 0), (255, 255, 255), (40, 141, 240), (9, 99, 199)]
    base = rgb_flat(pixels)
    ranges = [(10, 40), (100, 140), (200, 240)]
    pdf = plain_image_pdf(W, H, bytes(base), "%s /Mask [10 40 100 140 200 240]" % rgb8_dict())
    cases.append(Case("colorkey_rgb_ranges", pdf, W, H, expect_colour_key(W, H, base, 3, ranges)))

    # RGB key with base /Decode [1 0 1 0 1 0] and key (245, 235, 225): the key
    # matches raw samples. Raw (245, 235, 225) is masked; raw (10, 20, 30),
    # which decodes to exactly the key colour (245, 235, 225), stays visible.
    W, H = 5, 1
    pixels = [(10, 20, 30), (20, 30, 40), (240, 20, 30), (245, 235, 225), (100, 110, 120)]
    base = rgb_flat(pixels)
    ranges = [(245, 245), (235, 235), (225, 225)]
    decode = ((1.0, 0.0), (1.0, 0.0), (1.0, 0.0))
    pdf = plain_image_pdf(W, H, bytes(base),
                          "%s /Decode [1 0 1 0 1 0] /Mask [245 245 235 235 225 225]" % rgb8_dict())
    cases.append(Case("colorkey_rgb_decode_inverted", pdf, W, H,
                      expect_colour_key(W, H, base, 3, ranges, decode)))
    return cases


def build_cases():
    cases = mask_stream_cases() + smask_cases() + colour_key_cases()
    # The same gray soft-mask fixture, opened this time from disk with bp_open_file.
    base = next(c for c in cases if c.name == "smask_gray_default_decode")
    cases.append(Case("api_open_file_page_info", base.pdf, base.w, base.h, base.expected,
                      open_mode="file"))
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


class BpPageBox(C.Structure):
    _fields_ = [("x0", C.c_double), ("y0", C.c_double), ("x1", C.c_double), ("y1", C.c_double),
                ("user_unit", C.c_double), ("rotate", C.c_int)]


class Engine:
    """Public C API of one built kret-pdf-engine shared library."""

    def __init__(self, path):
        self.path = os.path.abspath(path)
        self.lib = C.CDLL(self.path)
        lib = self.lib
        lib.bp_version.argtypes, lib.bp_version.restype = [], C.c_char_p
        lib.bp_open_file.argtypes = [C.c_char_p, C.c_char_p, C.c_size_t]
        lib.bp_open_file.restype = C.c_void_p
        lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
        lib.bp_open_memory.restype = C.c_void_p
        lib.bp_close.argtypes, lib.bp_close.restype = [C.c_void_p], None
        lib.bp_page_count.argtypes, lib.bp_page_count.restype = [C.c_void_p], C.c_int
        lib.bp_page_info.argtypes = [C.c_void_p, C.c_int, C.POINTER(BpPageBox)]
        lib.bp_page_info.restype = C.c_int
        lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int,
                                       C.POINTER(RenderOpts), C.POINTER(C.c_uint8)]
        lib.bp_render_page.restype = C.c_int

    def version(self):
        try:
            return self.lib.bp_version().decode("utf-8", "replace")
        except Exception:
            return "unknown"

    def _render_doc(self, doc, w, h, num_threads):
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

    def render_memory(self, pdf_bytes, w, h, num_threads=1):
        """bp_open_memory + bp_page_count + bp_render_page; returns RGBA bytes."""
        err = C.create_string_buffer(1024)
        doc = self.lib.bp_open_memory(pdf_bytes, len(pdf_bytes), err, len(err))
        if not doc:
            raise AssertionError("bp_open_memory failed: %s"
                                 % err.value.decode("utf-8", "replace").strip())
        try:
            pages = int(self.lib.bp_page_count(doc))
            if pages != 1:
                raise AssertionError("bp_page_count returned %d for a one-page fixture" % pages)
            return self._render_doc(doc, w, h, num_threads)
        finally:
            self.lib.bp_close(doc)

    def render_file(self, path, w, h, num_threads=1):
        """bp_open_file + bp_page_count + bp_page_info + bp_render_page; returns (rgba, box, pages)."""
        err = C.create_string_buffer(1024)
        doc = self.lib.bp_open_file(os.fsencode(str(path)), err, len(err))
        if not doc:
            raise AssertionError("bp_open_file failed: %s"
                                 % err.value.decode("utf-8", "replace").strip())
        try:
            pages = int(self.lib.bp_page_count(doc))
            box = BpPageBox()
            rc = int(self.lib.bp_page_info(doc, 0, C.byref(box)))
            if rc != 0:
                raise AssertionError("bp_page_info(page 0) returned %d" % rc)
            return self._render_doc(doc, w, h, num_threads), box, pages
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
            diff = got[c] - exp[c]
            if diff < 0:
                diff = -diff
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
    parts = []
    for x, y, got, exp in samples[:4]:
        parts.append("(%d,%d) got %s expected %s"
                     % (x, y, tuple(got[:comps]), tuple(exp[:comps])))
    return "; ".join(parts)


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
    pos += 1                      # the single whitespace byte that ends the header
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
        raise AssertionError("gs exited %d%s" % (proc.returncode, (": " + err[-1][:200]) if err else ""))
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
    """Run every check for one fixture; returns a short note for the status line."""
    path = workdir / (case.name + ".pdf")
    path.write_bytes(case.pdf)
    try:
        if case.open_mode == "file":
            raw, box, pages = engine.render_file(path, case.w, case.h, num_threads=case.threads)
        else:
            raw = engine.render_memory(case.pdf, case.w, case.h, num_threads=case.threads)
            box = pages = None
    except AssertionError as exc:
        rep.check(False, case.name, str(exc))
        return "render failed"

    label = case.name + (" [bp_open_file]" if case.open_mode == "file" else "")
    nbad, maxd, samples = compare_pixels(raw, case.w, case.h, case.expected, TOL, 4)
    if nbad:
        rep.check(False, label, "%d of %d pixels differ by more than %d (max |d|=%d): %s"
                  % (nbad, len(case.expected), TOL, maxd, describe_mismatch(samples, 4)))
    else:
        rep.check(True, label)
    note = "max|d|=%d" % maxd

    if box is not None:
        ok = (pages == 1 and int(box.rotate) == 0
              and abs(box.x0) <= 1e-6 and abs(box.y0) <= 1e-6
              and abs(box.x1 - case.w) <= 1e-6 and abs(box.y1 - case.h) <= 1e-6)
        rep.check(ok, label + " page info",
                  "" if ok else "bp_page_count=%d, page box=(%g,%g,%g,%g) rotate=%d"
                  % (pages, box.x0, box.y0, box.x1, box.y1, box.rotate))

    if case.compare_serial:
        try:
            serial = engine.render_memory(case.pdf, case.w, case.h, num_threads=1)
            ok = serial == raw
            detail = "" if ok else "one-thread and %d-thread renders differ" % case.threads
        except AssertionError as exc:
            ok, detail = False, str(exc)
        rep.check(ok, label + " threads 1 vs %d identical" % case.threads, detail)

    if gs is not None:
        try:
            gs_rgb = gs_render(gs, path, case.w, case.h)
            gnbad, gmaxd, gsamples = compare_pixels(gs_rgb, case.w, case.h, case.expected, TOL, 3)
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
        description="Generated-PDF integration tests for /Mask and /SMask image masking.",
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
            tmp = tempfile.TemporaryDirectory(prefix="bp_image_masks_")
            work = Path(tmp.name)
        print("image mask integration tests: %s (library version %s)" % (engine.path, engine.version()))
        print("  %d cases, fixtures in %s; gs cross-check: %s" % (len(cases), work, gs_desc))
        rep = Report()
        for case in cases:
            failed_before = rep.failed
            note = run_case(case, engine, work, gs, rep)
            status = "ok  " if rep.failed == failed_before else "FAIL"
            extra = " threads=%d" % case.threads if case.threads != 1 else ""
            print("  %s %-46s %dx%d%s  %s" % (status, case.name, case.w, case.h, extra, note))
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
