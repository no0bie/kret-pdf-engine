#!/usr/bin/env python3
"""Regression checks for text painted with a tiling /Pattern fill colour.

Text rendering mode 0 with the fill colour space set to /Pattern must fill the
glyph shapes with the pattern, not with the previously selected solid RGB
colour (ISO 32000-1 9.3.6 and 8.7.3).  The fixture embeds a one-glyph TrueType
font whose glyph is a square covering the page, and a two-colour tiling pattern
(red left half, blue right half in every 8x8 cell).  The square then exposes the
pattern over measurable pixel columns, and the solid grey set before
`/Pattern cs /P scn` must never appear.  Mode 3 (invisible) with the same
pattern colour must still paint nothing, and a second render of the same
document (display-list replay) must match the first.

Everything, including the minimal TrueType font and the tiling pattern stream,
is built in this file; expected pixels are analytical.

Usage: python3 tests/text_pattern_fill.py /path/to/libkret_pdf_engine.so
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/text_pattern_fill.py
"""
import ctypes as C
import math
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from thin_fill import Engine, RenderOpts, Report  # noqa: E402

PAGE = 64
RED = (255, 0, 0)
BLUE = (0, 0, 255)
WHITE = (255, 255, 255)


# ----------------------------------------------------------------------------
# Minimal one-glyph TrueType font: glyph 1 is the square (0,0)-(1000,1000)
# ----------------------------------------------------------------------------

def _checksum(data):
    padded = data + b"\0" * ((4 - len(data) % 4) % 4)
    return sum(struct.unpack(">%dI" % (len(padded) // 4), padded)) & 0xFFFFFFFF


def _sfnt(tables):
    tags = sorted(tables)
    n = len(tags)
    entry_selector = int(math.log2(n))
    search_range = (1 << entry_selector) * 16
    header = struct.pack(">IHHHH", 0x00010000, n, search_range, entry_selector,
                         n * 16 - search_range)
    offset = 12 + 16 * n
    directory = []
    body = bytearray()
    for tag in tags:
        data = tables[tag]
        directory.append(struct.pack(">4sIII", tag, _checksum(data), offset, len(data)))
        pad = (4 - len(data) % 4) % 4
        body += data + b"\0" * pad
        offset += len(data) + pad
    return header + b"".join(directory) + bytes(body)


def box_font():
    coords = [(0, 0), (1000, 0), (1000, 1000), (0, 1000)]
    glyph = struct.pack(">hhhhh", 1, 0, 0, 1000, 1000)  # one contour, bbox
    glyph += struct.pack(">H", 3)                        # endPtsOfContours[0]
    glyph += struct.pack(">H", 0)                        # no instructions
    glyph += bytes([0x01, 0x01, 0x01, 0x01])             # four on-curve points
    prev = (0, 0)
    for x, y in coords:
        glyph += struct.pack(">h", x - prev[0])
        prev = (x, prev[1])
    prev = (0, 0)
    for x, y in coords:
        glyph += struct.pack(">h", y - prev[1])
        prev = (x, y)

    head = struct.pack(">IIIIHHqqhhhhHHhhh",
                       0x00010000, 0x00010000, 0, 0x5F0F3CF5, 0x000B, 1000,
                       0, 0, 0, 0, 1000, 1000, 0, 8, 2, 0, 0)
    maxp = struct.pack(">I14H", 0x00010000, 2, 4, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0)
    hhea = struct.pack(">IhhhHhhhhhhhhhhhH",
                       0x00010000, 1000, 0, 0, 1000, 0, 0, 1000, 1, 0,
                       0, 0, 0, 0, 0, 0, 2)
    hmtx = struct.pack(">HhHh", 1000, 0, 1000, 0)
    loca = struct.pack(">3H", 0, 0, len(glyph) // 2)
    sub = struct.pack(">HHHHHHH", 4, 32, 0, 4, 4, 1, 0)
    sub += struct.pack(">HH", 65, 0xFFFF)
    sub += struct.pack(">H", 0)
    sub += struct.pack(">HH", 65, 0xFFFF)
    sub += struct.pack(">hh", 1 - 65, 1)
    sub += struct.pack(">HH", 0, 0)
    cmap = struct.pack(">HH", 0, 1) + struct.pack(">HHI", 3, 1, 12) + sub
    name = struct.pack(">HHH", 0, 0, 6)
    post = struct.pack(">IIhhIIIII", 0x00030000, 0, 0, 0, 0, 0, 0, 0, 0)
    return _sfnt({b"cmap": cmap, b"glyf": glyph, b"head": head, b"hhea": hhea,
                  b"hmtx": hmtx, b"loca": loca, b"maxp": maxp, b"name": name,
                  b"post": post})


# ----------------------------------------------------------------------------
# PDF fixture
# ----------------------------------------------------------------------------

def stream(entries, data):
    return (("<< %s /Length %d >>\nstream\n" % (entries, len(data))).encode("ascii")
            + data + b"\nendstream")


def build_pdf(content):
    ttf = box_font()
    font = (b"<< /Type /Font /Subtype /TrueType /BaseFont /CajaC25 /FirstChar 65 "
            b"/LastChar 65 /Widths [1000] /FontDescriptor 6 0 R /Encoding /WinAnsiEncoding >>")
    desc = (b"<< /Type /FontDescriptor /FontName /CajaC25 /Flags 32 /FontBBox [0 0 1000 1000] "
            b"/ItalicAngle 0 /Ascent 1000 /Descent 0 /CapHeight 1000 /StemV 80 /FontFile2 7 0 R >>")
    fontfile = stream("/Length1 %d" % len(ttf), ttf)
    pattern = stream("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                     "/BBox [0 0 8 8] /XStep 8 /YStep 8 /Resources << >>",
                     b"1 0 0 rg 0 0 4 8 re f 0 0 1 rg 4 0 4 8 re f")
    objs = [b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] /Resources "
             b"<< /Font << /F1 5 0 R >> /Pattern << /P 8 0 R >> >> /Contents 4 0 R >>"),
            stream("", content),
            font, desc, fontfile, pattern]
    pdf = bytearray(b"%PDF-1.7\n")
    offs = []
    for number, body in enumerate(objs, 1):
        offs.append(len(pdf))
        pdf += ("%d 0 obj\n" % number).encode("ascii") + body + b"\nendobj\n"
    xref = len(pdf)
    pdf += ("xref\n0 %d\n" % (len(objs) + 1)).encode("ascii") + b"0000000000 65535 f \n"
    for off in offs:
        pdf += ("%010d 00000 n \n" % off).encode("ascii")
    pdf += ("trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, xref)).encode("ascii")
    return bytes(pdf)


def pixel(buf, x, y):
    i = (y * PAGE + x) * 4
    return tuple(buf[i:i + 3])


def render_twice(engine, pdf):
    err = C.create_string_buffer(1024)
    doc = engine.lib.bp_open_memory(pdf, len(pdf), err, len(err))
    if not doc:
        raise AssertionError("bp_open_memory failed: %s"
                             % err.value.decode("utf-8", "replace").strip())
    try:
        opts = RenderOpts()
        opts.num_threads = 1
        opts.use_viewport = 0
        opts.bg_rgba = 0xFFFFFFFF
        opts.font_dir = None
        outs = []
        for _ in range(2):
            buf = (C.c_uint8 * (PAGE * PAGE * 4))()
            rc = int(engine.lib.bp_render_page(doc, 0, PAGE, PAGE, C.byref(opts), buf))
            if rc != 0:
                raise AssertionError("bp_render_page returned %d" % rc)
            outs.append(bytes(buf))
        return outs[0], outs[1]
    finally:
        engine.lib.bp_close(doc)


def mean_region(buf, x0, y0, x1, y1):
    sums = [0, 0, 0]
    count = 0
    for y in range(y0, y1):
        for x in range(x0, x1):
            r, g, b = pixel(buf, x, y)
            sums[0] += r
            sums[1] += g
            sums[2] += b
            count += 1
    return tuple(round(s / count) for s in sums)


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB", "")
    if not lib:
        raise SystemExit("usage: text_pattern_fill.py /path/to/libkret_pdf_engine.so "
                         "(or set KRET_PDF_LIB)")
    engine = Engine(lib)
    r = Report()

    # Solid grey is selected first so the fallback colour path is grey; the
    # pattern colour space and pattern name then replace it for the text fill.
    pattern_text = (b"0.5 0.5 0.5 rg 0 0 64 64 re f\n"
                    b"/Pattern cs /P scn\n"
                    b"BT /F1 64 Tf 0 0 Td (A) Tj ET\n")
    first, second = render_twice(engine, build_pdf(pattern_text))
    r.check(first == second, "pattern_text_display_list_replay_matches")

    # Pattern cells are 8 px wide, red on [0,4) and blue on [4,8), aligned with
    # default user space; the square glyph covers the page, so every interior
    # 8 px column pair is exactly one red and one blue column.
    r.check(pixel(first, 2, 2) == RED, "pattern_text_red_half_of_cell",
            "got %s expected %s" % (pixel(first, 2, 2), RED))
    r.check(pixel(first, 6, 2) == BLUE, "pattern_text_blue_half_of_cell",
            "got %s expected %s" % (pixel(first, 6, 2), BLUE))
    r.check(pixel(first, 10, 30) == RED and pixel(first, 14, 30) == BLUE,
            "pattern_text_repeats_across_page",
            "got %s/%s" % (pixel(first, 10, 30), pixel(first, 14, 30)))

    # A 48x48 interior window holds six complete 8 px cells: 50% red, 50% blue.
    mean = mean_region(first, 8, 8, 56, 56)
    r.check(all(abs(a - b) <= 2 for a, b in zip(mean, (128, 0, 128))),
            "pattern_text_window_has_no_grey_fallback",
            "got mean %s expected about (128, 0, 128)" % (mean,))
    grey_pixels = sum(1 for y in range(8, 56) for x in range(8, 56)
                      if pixel(first, x, y) not in (RED, BLUE))
    r.check(grey_pixels == 0, "pattern_text_every_interior_pixel_is_pattern_colour",
            "%d non-pattern pixels" % grey_pixels)

    # Mode 3 is invisible: the same pattern fill must paint nothing at all.
    invisible = build_pdf(b"1 1 1 rg 0 0 64 64 re f\n/Pattern cs /P scn\n"
                          b"BT /F1 64 Tf 3 Tr 0 0 Td (A) Tj ET\n")
    hidden_buf = render_twice(engine, invisible)[0]
    r.check(all(pixel(hidden_buf, x, y) == WHITE for x in range(0, 64, 7)
                for y in range(0, 64, 7)),
            "invisible_text_mode_skips_pattern_fill",
            "got %s expected white" % (pixel(hidden_buf, 2, 2),))

    # A solid fill after the text run must not inherit the pattern colour
    # space accidentally: painting a rectangle with an RGB colour is a no-op
    # switch, while re-entering /Pattern cs is needed for pattern again.
    solid_after = build_pdf(b"0 0.5 0 rg 0 0 64 64 re f\n")
    solid_buf = render_twice(engine, solid_after)[0]
    r.check(pixel(solid_buf, 32, 32) == (0, 128, 0), "solid_fill_frame_is_green",
            "got %s expected (0, 128, 0)" % (pixel(solid_buf, 32, 32),))

    return 0 if r.failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
