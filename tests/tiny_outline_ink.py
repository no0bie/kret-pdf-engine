#!/usr/bin/env python3
"""Ink-density regression test for tiny glyph outlines.

A glyph whose em is only a pixel or two tall must keep its ink when the
embedded outline is flattened for the rasterizer. With a fixed 0.25 px
flattening tolerance a thin curved stroke (both edges curved, one em tall)
loses its curvature completely: the contour collapses onto its chord and
the glyph draws nothing, or only one edge is split and the shape balloons.
The outline backends now tighten the tolerance below an 8 px em, so the
flattened polygon follows the curve at every size.

Two synthetic TrueType crescents (a quadratic top edge and a quadratic
bottom edge, so the exact area is base * (H_top - H_bottom) / 3) are tiled
like normal text inside a clipped cell, rendered through the public API,
and the measured ink density is compared with the exact outline area:

  tiny_em_1px    em 1.0 px: density ratio must stay within [0.5, 2.0]
                 (before the fix the glyph collapsed and drew no ink)
  tiny_em_1_2px  em 1.2 px, steeper curves: same window; before the fix
                 it also collapsed and drew no ink

A control at em 12 px (above the 8 px gate) must stay within [0.8, 1.2].

Run:  python3 tests/tiny_outline_ink.py [LIB]
      KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/tiny_outline_ink.py
"""

import ctypes as C
import os
import struct
import sys
import zlib

PAGE = 1000            # page side in pt, rendered at 1 px/pt
CELL = (400, 400, 40)  # clip cell (x, y, side) in page pt
INK = (20, 40, 120)    # RGB of the text
EDGE = 4               # measured margin inside the cell, px
LO, HI = 0.5, 2.0      # accepted ink density / exact density


# --------------------------------------------------------------- TrueType

def _checksum(data):
    data += b"\0" * (-len(data) % 4)
    return sum(struct.unpack(">%dI" % (len(data) // 4), data)) & 0xFFFFFFFF


def _sfnt(tables):
    tags = sorted(tables)
    n = len(tags)
    e = max(k for k in range(n + 1) if 2 ** k <= n)
    head = struct.pack(">IHHHH", 0x00010000, n, 16 * 2 ** e, e, 16 * n - 16 * 2 ** e)
    off = 12 + 16 * n
    dirs, datas = b"", b""
    for tag in tags:
        t = tables[tag]
        dirs += struct.pack(">4sIII", tag, _checksum(t), off + len(datas), len(t))
        datas += t + b"\0" * (-len(t) % 4)
    f = bytearray(head + dirs + datas)
    p = 12 + 16 * tags.index(b"head")
    ho = struct.unpack(">I", f[p + 8:p + 12])[0]
    f[ho + 8:ho + 12] = struct.pack(">I", (0xB1B0AFBA - _checksum(bytes(f))) & 0xFFFFFFFF)
    return bytes(f)


def build_font(ctrl_outer, ctrl_inner, adv=650, upem=1000):
    """One-glyph TrueType font ('A'): P0(50,0) -P1(325,ctrl_outer)-> P2(600,0)
    -P3(325,ctrl_inner)-> P0, a crescent between two quadratic curves."""
    p = [(50, 0, 1), (325, ctrl_outer, 0), (600, 0, 1), (325, ctrl_inner, 0)]
    xmin, xmax, ymax = 50, 600, ctrl_outer // 2
    g = struct.pack(">hhhhh", 1, xmin, 0, xmax, ymax)       # 1 contour, bbox
    g += struct.pack(">HH", len(p) - 1, 0)                   # endPts, no hints
    g += bytes(q[2] for q in p)                              # flags: on/off curve
    px = py = 0
    for q in p:
        g += struct.pack(">h", q[0] - px)
        px = q[0]
    for q in p:
        g += struct.pack(">h", q[1] - py)
        py = q[1]
    glyf = g
    loca = struct.pack(">III", 0, 0, len(g))                 # long format; gid 0 empty
    head = struct.pack(">IIIIHHQQhhhhHHhhh", 0x00010000, 0x00010000, 0, 0x5F0F3CF5,
                       0, upem, 0, 0, xmin, 0, xmax, ymax, 0, 8, 2, 1, 0)
    head = bytearray(head)
    head[8:12] = b"\0\0\0\0"
    hhea = (struct.pack(">I", 0x00010000) + struct.pack(">hhh", 800, -200, 0)
            + struct.pack(">H", adv) + struct.pack(">hhh", 0, 0, adv)
            + struct.pack(">hhh", 1, 0, 0) + struct.pack(">hhhh", 0, 0, 0, 0)
            + struct.pack(">hH", 0, 2))
    hmtx = struct.pack(">Hh", 500, 0) + struct.pack(">Hh", adv, xmin)
    maxp = struct.pack(">IHHHHHHHHHHHHHH", 0x00010000, 2, 4, 1, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0)
    # cmap format 4: 'A' (65) -> glyph 1, plus the mandatory 0xFFFF segment.
    seg = struct.pack(">HHHHHHH", 4, 0, 0, 4, 4, 1, 0)
    seg += struct.pack(">HH", 65, 0xFFFF) + struct.pack(">H", 0)
    seg += struct.pack(">HH", 65, 0xFFFF)
    seg += struct.pack(">HH", (1 - 65) & 0xFFFF, 1) + struct.pack(">HH", 0, 0)
    seg = seg[:2] + struct.pack(">H", len(seg)) + seg[4:]
    cmap = struct.pack(">HH", 0, 1) + struct.pack(">HHI", 3, 1, 12) + seg
    name = struct.pack(">HHH", 0, 0, 6)
    post = struct.pack(">IihhIIIII", 0x00030000, 0, 0, 0, 0, 0, 0, 0, 0)
    return _sfnt({b"cmap": cmap, b"glyf": glyf, b"head": bytes(head), b"hhea": hhea,
                  b"hmtx": hmtx, b"loca": loca, b"maxp": maxp, b"name": name, b"post": post})


def area_exact(ctrl_outer, ctrl_inner, base=550.0):
    """Area between the two quadratic edges: integral of 2t(1-t)H is H/3."""
    return base * (ctrl_outer - ctrl_inner) / 3.0


# -------------------------------------------------------------------- PDF

def build_pdf(font, em, ctrl_outer, ctrl_inner, adv=650):
    """Page with the crescent tiled in rows inside a clipped 40 pt cell,
    stepping 1.05 glyph boxes per line (the arena's tiny-text layout)."""
    objs = []

    def add(body):
        objs.append(body)
        return len(objs)

    def add_stream(dic, data):
        objs.append((dic, data))
        return len(objs)

    cat = add(None)
    pages = add(None)
    page = add(None)
    ff = zlib.compress(font, 9)
    ffid = add_stream("/Length %d /Filter /FlateDecode /Length1 %d" % (len(ff), len(font)), ff)
    fd = add("<< /Type /FontDescriptor /FontName /TinyArc /Flags 4 /FontBBox [50 0 600 700] "
             "/ItalicAngle 0 /Ascent 800 /Descent -200 /CapHeight 700 /StemV 80 "
             "/FontFile2 %d 0 R >>" % ffid)
    fontid = add("<< /Type /Font /Subtype /TrueType /BaseFont /TinyArc /FirstChar 65 /LastChar 65 "
                 "/Widths [%d] /Encoding /WinAnsiEncoding /FontDescriptor %d 0 R >>" % (adv, fd))
    cx, cy, cs = CELL
    bh = ctrl_outer // 2
    step = bh * 1.05 * em / 1000.0
    y0 = cy + cs - bh * em / 1000.0
    rows = int(cs / step) + 2
    span = adv * em / 1000.0
    nrep = max(24, int(cs / span) + 2)
    txt = "<" + "41" * nrep + ">"
    ops = ["q 1 1 1 rg 0 0 %d %d re f Q\n" % (PAGE, PAGE)]
    ops.append("q %d %d %d %d re W n %.3f %.3f %.3f rg\n"
               % (cx, cy, cs, cs, INK[0] / 255.0, INK[1] / 255.0, INK[2] / 255.0))
    ops.append("BT /F1 %.4f Tf %.4f TL %.4f %.4f Td\n" % (em, step, cx, y0))
    ops += ["%s Tj T*\n" % txt] * rows
    ops.append("ET Q\n")
    content = zlib.compress("".join(ops).encode("latin-1"), 6)
    cid = add_stream("/Length %d /Filter /FlateDecode" % len(content), content)
    objs[page - 1] = ("<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %d %d] "
                      "/Resources << /Font << /F1 %d 0 R >> >> /Contents %d 0 R >>"
                      % (pages, PAGE, PAGE, fontid, cid))
    objs[pages - 1] = "<< /Type /Pages /Kids [%d 0 R] /Count 1 >>" % page
    objs[cat - 1] = "<< /Type /Catalog /Pages %d 0 R >>" % pages
    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offs = []
    for i, o in enumerate(objs, 1):
        offs.append(len(out))
        if isinstance(o, tuple):
            dic, data = o
            out += b"%d 0 obj\n<< %s >>\nstream\n" % (i, dic.encode("latin-1"))
            out += data + b"\nendstream\nendobj\n"
        else:
            out += b"%d 0 obj\n%s\nendobj\n" % (i, o.encode("latin-1"))
    xref = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
    for o in offs:
        out += b"%010d 00000 n \n" % o
    out += (b"trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, cat, xref))
    return bytes(out)


# ----------------------------------------------------------------- engine

class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double), ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


class Engine:
    def __init__(self, path):
        self.lib = C.CDLL(os.path.abspath(path))
        lib = self.lib
        lib.bp_version.argtypes, lib.bp_version.restype = [], C.c_char_p
        lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
        lib.bp_open_memory.restype = C.c_void_p
        lib.bp_close.argtypes, lib.bp_close.restype = [C.c_void_p], None
        lib.bp_page_count.argtypes, lib.bp_page_count.restype = [C.c_void_p], C.c_int
        lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int,
                                       C.POINTER(RenderOpts), C.POINTER(C.c_uint8)]
        lib.bp_render_page.restype = C.c_int

    def render(self, pdf, w, h):
        err = C.create_string_buffer(1024)
        doc = self.lib.bp_open_memory(pdf, len(pdf), err, len(err))
        if not doc:
            raise AssertionError("bp_open_memory failed: %s"
                                 % err.value.decode("utf-8", "replace").strip())
        try:
            if int(self.lib.bp_page_count(doc)) != 1:
                raise AssertionError("expected a one-page fixture")
            opts = RenderOpts()
            opts.num_threads = 1
            opts.bg_rgba = 0xFFFFFFFF
            buf = (C.c_uint8 * (w * h * 4))()
            rc = int(self.lib.bp_render_page(doc, 0, w, h, C.byref(opts), buf))
            if rc != 0:
                raise AssertionError("bp_render_page(%dx%d) returned %d" % (w, h, rc))
            return bytes(buf)
        finally:
            self.lib.bp_close(doc)


def density(engine, pdf, em, ctrl_outer, ctrl_inner, adv=650):
    """Mean ink fraction inside the cell and the exact-area expectation."""
    rgba = engine.render(pdf, PAGE, PAGE)
    cx, cy, cs = CELL
    acc, n = 0.0, 0
    for py in range(PAGE - (cy + cs) + EDGE, PAGE - cy - EDGE):
        for px in range(cx + EDGE, cx + cs - EDGE):
            i = (py * PAGE + px) * 4
            acc += sum((255 - rgba[i + k]) / (255.0 - INK[k]) for k in range(3)) / 3.0
            n += 1
    measured = acc / n
    dh = ctrl_outer - ctrl_inner
    expected = (area_exact(ctrl_outer, ctrl_inner) / (adv * (ctrl_outer // 2) * 1.05))
    return measured, expected


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build",
                           "libkret_pdf_engine.so")
    if not os.path.exists(lib):
        print("usage: tiny_outline_ink.py [LIB]  (or set KRET_PDF_LIB)", file=sys.stderr)
        return 2
    engine = Engine(lib)
    print("tiny_outline_ink: %s (%s)" % (lib, engine.lib.bp_version().decode("utf-8", "replace")))
    passed = failed = 0
    for label, em, co, ci in (("tiny_em_1px", 1.0, 360, 280),
                              ("tiny_em_1_2px", 1.2, 300, 220)):
        font = build_font(co, ci)
        pdf = build_pdf(font, em, co, ci)
        dm, de = density(engine, pdf, em, co, ci)
        ratio = dm / de
        ok = LO <= ratio <= HI
        passed += ok
        failed += not ok
        print("  %-14s em=%.1f px  ink=%.4f exact=%.4f ratio=%.3f (want %.1f..%.1f) %s"
              % (label, em, dm, de, ratio, LO, HI, "ok" if ok else "FAIL"))
    co, ci, em = 360, 280, 12.0
    font = build_font(co, ci)
    pdf = build_pdf(font, em, co, ci)
    dm, de = density(engine, pdf, em, co, ci)
    ratio = dm / de
    ok = 0.8 <= ratio <= 1.2
    passed += ok
    failed += not ok
    print("  %-14s em=%.0f px  ink=%.4f exact=%.4f ratio=%.3f (want 0.8..1.2) %s"
          % ("normal_em_12px", em, dm, de, ratio, "ok" if ok else "FAIL"))
    print("%d checks passed, %d failed" % (passed, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
