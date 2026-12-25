#!/usr/bin/env python3
"""Independent checks for the deferred clip-run anti-aliasing fast path.

The fast path lives in bp_pbin_exec_raw_slice() and bp_pbin_replay_slot()
(src/bp_render.c): between a `W n` clip and the next full-page opaque paint
the renderer keeps 16 sub-samples per pixel (4x4, at offsets .125/.375/.625/
.875) and retires clipped samples with the colour that was current when they
died.  Full-page paints simply swap that colour; anything else ends the run.

Oracle 1 (analytic, no reference renderer): a 16-sample model written here
from the PDF semantics, compared pixel by pixel for clip shapes that have at
most one span per sub-scanline.
Oracle 2: shapes the span walker cannot express (even-odd holes, four
crossings per row) must fall back to the old binary clip cascade, so the
display-list replay has to equal the freshly rendered page byte for byte.
Oracle 3: the same 16-sample model on the parallel Flate path (a stream big
enough to be handed to the worker chunks, so the clip run crosses raw slices).

Usage: python3 tests/clip_fast_aa.py [LIB]
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/clip_fast_aa.py
"""
import ctypes as C
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from thin_fill import Engine, RenderOpts, Report, make_pdf  # noqa: E402

PAGE = 64          # page is 64x64 pt and rendered 1:1 at 64x64 px
WARM = 72          # warm-up size: only its side effect (page seen once) matters
TOL = 1            # colour channels are float-blended then rounded to 8 bits
OFFS = (0.125, 0.375, 0.625, 0.875)


# ----------------------------------------------------------------------------
# Engine helpers
# ----------------------------------------------------------------------------

def render_fresh(engine, pdf, w=PAGE, h=PAGE, threads=1):
    return engine.render_memory(pdf, w, h, num_threads=threads)


def render_replay(engine, pdf, w=PAGE, h=PAGE, threads=1):
    """One document, two sizes: the first render only marks the page as seen
    (normal streaming path); the second admits it into the display list and
    replays it, which is where the clip-run fast path runs."""
    lib = engine.lib
    err = C.create_string_buffer(1024)
    doc = lib.bp_open_memory(pdf, len(pdf), err, len(err))
    if not doc:
        raise AssertionError("bp_open_memory failed: %s"
                             % err.value.decode("utf-8", "replace").strip())
    try:
        out = None
        for rw, rh in ((WARM, WARM), (w, h)):
            opts = RenderOpts()
            opts.num_threads = int(threads)
            opts.use_viewport = 0
            opts.bg_rgba = 0xFFFFFFFF
            opts.font_dir = None
            buf = (C.c_uint8 * (rw * rh * 4))()
            rc = int(lib.bp_render_page(doc, 0, rw, rh, C.byref(opts), buf))
            if rc != 0:
                raise AssertionError("bp_render_page(%dx%d, threads=%d) returned %d"
                                     % (rw, rh, threads, rc))
            out = bytes(buf)
        return out
    finally:
        lib.bp_close(doc)


def pixel(raw, w, x, y):
    o = (y * w + x) * 4
    return raw[o], raw[o + 1], raw[o + 2]


def compare_to_model(raw, model, w=PAGE, h=PAGE):
    """Return (max channel diff, pixels over TOL, worst (x, y, got, want))."""
    maxd = 0
    bad = 0
    worst = None
    for y in range(h):
        for x in range(w):
            o = (y * w + x) * 4
            m = (y * w + x) * 3
            d = 0
            for c in range(3):
                dc = abs(raw[o + c] - model[m + c])
                if dc > d:
                    d = dc
            if d > maxd:
                maxd = d
                worst = (x, y, (raw[o], raw[o + 1], raw[o + 2]),
                         (model[m], model[m + 1], model[m + 2]))
            if d > TOL:
                bad += 1
    return maxd, bad, worst


# ----------------------------------------------------------------------------
# Oracle 1/3: 16-sample supersampling model
# ----------------------------------------------------------------------------

def subpaths_bbox(polys):
    xs = [p[0] for sp in polys for p in sp]
    ys = [p[1] for sp in polys for p in sp]
    return min(xs), min(ys), max(xs), max(ys)


def winding_at(polys, x, y):
    wn = 0
    for sp in polys:
        n = len(sp)
        for i in range(n):
            x0, y0 = sp[i]
            x1, y1 = sp[(i + 1) % n]
            side = (x1 - x0) * (y - y0) - (x - x0) * (y1 - y0)
            if y0 <= y:
                if y1 > y and side > 0:
                    wn += 1
            elif y1 <= y and side < 0:
                wn -= 1
    return wn


def model_render(ops, w=PAGE, h=PAGE, bg=(255, 255, 255)):
    """ops: ('clip', polygons, even_odd) and ('fill', (r, g, b)) where 'fill'
    is a full-page opaque paint.  Coordinates are PDF user space (y up)."""
    live = [[0xFFFF] * w for _ in range(h)]
    cols = [[[bg] * 16 for _ in range(w)] for _ in range(h)]
    color = None
    for op in ops:
        if op[0] == "fill":
            color = op[1]
            for py in range(h):
                lrow = live[py]
                crow = cols[py]
                for px in range(w):
                    bits = lrow[px]
                    if not bits:
                        continue
                    cc = crow[px]
                    for s in range(16):
                        if bits & (1 << s):
                            cc[s] = color
        elif op[0] == "clip":
            polys, evenodd = op[1], op[2]
            bx0, by0, bx1, by1 = subpaths_bbox(polys)
            for py in range(h):
                for px in range(w):
                    bits = live[py][px]
                    if not bits:
                        continue
                    keep = 0
                    if px + 1 > bx0 and px < bx1 and py + 1 > by0 and py < by1:
                        for k in range(4):
                            for j in range(4):
                                b = 1 << (k * 4 + j)
                                if not (bits & b):
                                    continue
                                wn = winding_at(polys, px + OFFS[j], py + OFFS[k])
                                if ((wn & 1) == 1) if evenodd else (wn != 0):
                                    keep |= b
                    if keep != bits:
                        cc = cols[py][px]
                        for s in range(16):
                            if (bits & ~keep) & (1 << s):
                                cc[s] = color if color is not None else bg
                        live[py][px] = keep
        else:
            raise ValueError(op)
    out = bytearray(w * h * 3)
    for py in range(h):
        oy = h - 1 - py          # model rows are y-up, image rows are y-down
        for px in range(w):
            cc = cols[py][px]
            o = (oy * w + px) * 3
            out[o] = (sum(c[0] for c in cc) + 8) // 16
            out[o + 1] = (sum(c[1] for c in cc) + 8) // 16
            out[o + 2] = (sum(c[2] for c in cc) + 8) // 16
    return out


# ----------------------------------------------------------------------------
# Content stream helpers (PDF user space, y up)
# ----------------------------------------------------------------------------

def rgb255(c):
    return "%.4f %.4f %.4f rg\n" % (c[0] / 255.0, c[1] / 255.0, c[2] / 255.0)


def clip_path(polys, evenodd=False):
    s = ""
    for sp in polys:
        s += "%.5f %.5f m\n" % sp[0]
        for p in sp[1:]:
            s += "%.5f %.5f l\n" % p
        s += "h\n"
    return s + ("W* n\n" if evenodd else "W n\n")


def page_quad_fill(w=PAGE, h=PAGE):
    """Full-page paint as a closed 4-point path (polygon / staged path)."""
    return "0 0 m\n%.3f 0 l\n%.3f %.3f l\n0 %.3f l\nh\nf\n" % (w, w, h, h)


def page_rect_fill(w=PAGE, h=PAGE):
    """Full-page paint as a rect (rect batch fast path)."""
    return "0 0 %d %d re\nf\n" % (w, h)


TRI = [(24.0, 6.0), (44.0, 42.0), (5.0, 36.0)]
TRI2 = [(30.0, 2.0), (46.0, 30.0), (14.0, 40.0)]
QUAD = [(10.3, 10.7), (38.2, 9.9), (37.6, 39.1), (11.4, 37.4)]
CORNER = [(0.0, 0.0), (3.0, 0.0), (0.0, 3.0)]
OUTER = [(8.3, 8.3), (40.2, 8.3), (40.2, 40.2), (8.3, 40.2)]
INNER = [(18.6, 18.6), (30.1, 18.6), (30.1, 30.1), (18.6, 30.1)]
OUTER_CW = [(8.3, 8.3), (8.3, 40.2), (40.2, 40.2), (40.2, 8.3)]


# ----------------------------------------------------------------------------
# Checks
# ----------------------------------------------------------------------------

def aa_cases():
    """name -> (content, ops, threads list).  Every clip is row-simple:
    a single convex, single-subpath, non-zero-winding polygon."""
    return [
        ("triangle clip then red page fill",
         rgb255((255, 0, 0)) + clip_path([TRI]) + page_quad_fill(),
         [("clip", [TRI], False), ("fill", (255, 0, 0))], (1, 4)),
        ("triangle clip then red page fill (rect form)",
         rgb255((255, 0, 0)) + clip_path([TRI]) + page_rect_fill(),
         [("clip", [TRI], False), ("fill", (255, 0, 0))], (1,)),
        ("red page, quad clip, blue page",
         rgb255((255, 0, 0)) + page_quad_fill() + rgb255((0, 0, 255))
         + clip_path([QUAD]) + page_quad_fill(),
         [("fill", (255, 0, 0)), ("clip", [QUAD], False), ("fill", (0, 0, 255))], (1,)),
        ("red page, clip tri, clip tri2, blue page, clip quad, green page",
         rgb255((255, 0, 0)) + page_quad_fill() + rgb255((0, 0, 255))
         + clip_path([TRI]) + clip_path([TRI2]) + page_quad_fill()
         + rgb255((0, 128, 0)) + clip_path([QUAD]) + page_quad_fill(),
         [("fill", (255, 0, 0)), ("clip", [TRI], False), ("clip", [TRI2], False),
          ("fill", (0, 0, 255)), ("clip", [QUAD], False), ("fill", (0, 128, 0))], (1, 4)),
        ("red page, clip tri, blue page, clip empty corner, green page",
         rgb255((255, 0, 0)) + page_quad_fill() + rgb255((0, 0, 255))
         + clip_path([TRI]) + page_quad_fill()
         + rgb255((0, 128, 0)) + clip_path([CORNER]) + page_quad_fill(),
         [("fill", (255, 0, 0)), ("clip", [TRI], False), ("fill", (0, 0, 255)),
          ("clip", [CORNER], False), ("fill", (0, 128, 0))], (1,)),
        ("clip tri then page paint, without colour change",
         rgb255((255, 0, 0)) + page_quad_fill() + clip_path([TRI]) + page_quad_fill(),
         [("fill", (255, 0, 0)), ("clip", [TRI], False), ("fill", (255, 0, 0))], (1,)),
        # A black paint retires samples whose colour sum is exactly zero.
        # That must not be read as "nothing retired": outside the three-segment
        # clip the frozen black stays opaque, and boundary pixels average black
        # with the new colour instead of turning translucent.
        ("black page, triangle clip, red page fill",
         rgb255((0, 0, 0)) + page_quad_fill() + rgb255((255, 0, 0))
         + clip_path([TRI]) + page_quad_fill(),
         [("fill", (0, 0, 0)), ("clip", [TRI], False), ("fill", (255, 0, 0))], (1, 4)),
        ("black page, triangle clip, white page fill",
         rgb255((0, 0, 0)) + page_quad_fill() + rgb255((255, 255, 255))
         + clip_path([TRI]) + page_quad_fill(),
         [("fill", (0, 0, 0)), ("clip", [TRI], False), ("fill", (255, 255, 255))], (1,)),
    ]


def test_aa_matches_supersampling(engine, rep):
    for name, content, ops, thread_list in aa_cases():
        pdf = make_pdf(content, PAGE, PAGE)
        model = model_render(ops)
        for threads in thread_list:
            tag = "%s [threads=%d]" % (name, threads)
            raw = render_replay(engine, pdf, threads=threads)
            maxd, bad, worst = compare_to_model(raw, model)
            rep.check(maxd <= TOL and bad == 0, "AA model: " + tag,
                      "max diff %d > %d (%d px over TOL, worst %s)" % (maxd, TOL, bad, worst)
                      if bad else "max channel diff %d" % maxd)


def test_complex_clips_fall_back_to_binary(engine, rep):
    cases = [
        ("even-odd square with hole",
         rgb255((240, 200, 10)) + clip_path([OUTER, INNER], evenodd=True) + page_quad_fill()),
        ("non-zero hole (opposite winding)",
         rgb255((80, 20, 200)) + clip_path([OUTER_CW, INNER]) + page_quad_fill()),
        ("non-zero nested squares (same winding)",
         rgb255((0, 150, 150))
         + clip_path([OUTER_CW, [(18.6, 18.6), (18.6, 30.1), (30.1, 30.1), (30.1, 18.6)]])
         + page_quad_fill()),
    ]
    for name, content in cases:
        pdf = make_pdf(content, PAGE, PAGE)
        fresh = render_fresh(engine, pdf)
        replay = render_replay(engine, pdf)
        ndiff = sum(1 for a, b in zip(fresh, replay) if a != b)
        rep.check(fresh == replay, "binary fallback: " + name,
                  "replay differs from fresh render in %d bytes" % ndiff if ndiff else
                  "byte-identical to fresh render")


def test_clip_survives_after_aa_run(engine, rep):
    # A non-full paint ends the clip run; the clip itself must still be in
    # force for every later operator, and the pixels it excludes must not be
    # touched by the rectangle fill.
    content = (rgb255((255, 0, 0)) + clip_path([TRI]) + page_quad_fill()
               + rgb255((0, 0, 255)) + "30 56 10 8 re\nf\n"
               + rgb255((0, 128, 0)) + page_rect_fill())
    pdf = make_pdf(content, PAGE, PAGE)
    raw = render_replay(engine, pdf)
    got = pixel(raw, PAGE, 33, 4)          # in the blue rect, outside the triangle
    rep.check(got == (255, 255, 255),
              "paint after clip run stays clipped (rect outside clip)",
              "pixel (33,4) = %s, want white" % (got,))
    got = pixel(raw, PAGE, 24, 25)         # well inside the triangle
    rep.check(got == (0, 128, 0),
              "page fill after clip run stays clipped (inside triangle)",
              "pixel (24,25) = %s, want (0,128,0)" % (got,))
    # Nothing outside the triangle's device bounding box may be coloured by
    # any of the three paints (the box is 39x36 px; a leak paints thousands).
    stray = [(x, y) for y in range(PAGE) for x in range(PAGE)
             if pixel(raw, PAGE, x, y) != (255, 255, 255)
             and not (4 <= x <= 45 and 20 <= y <= 58)]
    rep.check(not stray, "no colour outside the triangle after clip run",
              "%d stray pixels, first %s" % (len(stray), stray[0]) if stray else
              "all coloured pixels inside the clip's device box")


def test_parallel_flate_raw_slice(engine, rep):
    """A Flate stream of several MB is handed to the parallel worker chunks;
    the clip run at its head and tail is executed through raw slices, so this
    exercises bp_pbin_exec_raw_slice()'s anti-aliasing state across chunks."""
    rng = random.Random(5)
    pad = "".join("%.4f %.4f %.4f rg\n" % (rng.random(), rng.random(), rng.random())
                  for _ in range(640000))
    head = rgb255((0, 0, 255)) + clip_path([TRI]) + page_quad_fill()
    tail = rgb255((10, 200, 30)) + clip_path([QUAD]) + page_quad_fill()
    pdf = make_pdf(head + pad + tail, PAGE, PAGE)
    ops = [("clip", [TRI], False), ("fill", (0, 0, 255)),
           ("clip", [QUAD], False), ("fill", (10, 200, 30))]
    model = model_render(ops)
    raw4 = render_fresh(engine, pdf, threads=4)
    maxd, bad, worst = compare_to_model(raw4, model)
    rep.check(maxd <= TOL and bad == 0, "parallel Flate clip run matches AA model [threads=4]",
              "max diff %d > %d (%d px over TOL, worst %s)" % (maxd, TOL, bad, worst)
              if bad else "max channel diff %d" % maxd)
    raw1 = render_fresh(engine, pdf, threads=1)
    maxd1, _, _ = compare_to_model(raw1, model)
    rep.check(maxd1 > 32, "single-threaded render is the binary path (control)",
              "max diff %d vs model, expected > 32" % maxd1)


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build",
                           "libkret_pdf_engine.so")
    if not os.path.exists(lib):
        print("usage: clip_fast_aa.py [LIB]  (or set KRET_PDF_LIB)", file=sys.stderr)
        return 2
    engine = Engine(lib)
    rep = Report()
    print("clip_fast_aa: %s" % lib)
    test_aa_matches_supersampling(engine, rep)
    test_complex_clips_fall_back_to_binary(engine, rep)
    test_clip_survives_after_aa_run(engine, rep)
    test_parallel_flate_raw_slice(engine, rep)
    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    return 1 if rep.failed else 0


if __name__ == "__main__":
    sys.exit(main())
