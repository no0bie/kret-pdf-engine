#!/usr/bin/env python3
"""Geometry regression tests for the thin-triangle fill fast path.

Usage:
    python3 tests/thin_fill.py /path/to/libkret_pdf_engine.so
    KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/thin_fill.py

Both fixtures are generated here from their geometry alone; no engine output is
used as a reference.

  bridged_chains_thin_grid
    Two 20-triangle bridged chains (80-vertex subpaths, one subpath each) and
    128 hairline triangles (base 0.08 px, length 20 px) on a 256x256 page, so
    the thin-fill gate sees a thin average.  The expected coverage per pixel
    is the exact area of the drawn triangles clipped to that pixel, clamped
    to 1.  Before the per-triangle bound in the thin fill, fan triangulation
    of the bridged subpath added the bridges' signed area as if it were
    solid, filling the chain with spurious ink.

  mixed_wide_and_long_thin
    Thirty-two long bridged thin chains, thirty-two genuinely wide triangles
    (8 px base, 8 to 14 px tall) and sixty-four hairlines on a 400x240 page.
    The chains dominate the perimeter-weighted gate, so the whole path is
    offered to the thin fill; a wide triangle in such a path must still come
    out as ordinary antialiased geometry (clamped exact pixel coverage).  A
    slice-per-column thin rasterizer cannot distribute a wide triangle and
    left it heavily corrupted instead of declining the path.

  resolved_strips_solid_and_striped
    One path whose first subpaths are sub-pixel hairlines (so the gate sends
    the whole path to the thin fill) followed by 80 one-pixel-wide strips
    that touch column by column and 20 one-pixel strips every other column,
    all pixel-aligned on a 160x128 page.  The touching strips must come out
    solid and the striped ones at half coverage: cross-section-resolved
    slices add their exact area and saturate at 1, while only the centreline
    hairlines use the probabilistic 1 - exp(-area) model.  Applying that
    model to the resolved slices gave 0.63 and 0.32 instead of 1 and 0.5.

Exit status is 0 only when every check passes.
"""
import ctypes as C
import math
import os
import sys
import zlib

W_PAGE, H_PAGE = 256, 256
INK = (0.1, 0.1, 0.4)
TOL = 6  # max per-channel difference against the analytical coverage models


# ----------------------------------------------------------------------------
# Engine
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
            if int(self.lib.bp_page_count(doc)) != 1:
                raise AssertionError("expected a one-page fixture")
            opts = RenderOpts()
            opts.num_threads = int(num_threads)
            opts.use_viewport = 0
            opts.bg_rgba = 0xFFFFFFFF
            opts.font_dir = None
            buf = (C.c_uint8 * (w * h * 4))()
            rc = int(self.lib.bp_render_page(doc, 0, w, h, C.byref(opts), buf))
            if rc != 0:
                raise AssertionError("bp_render_page(%dx%d, threads=%d) returned %d"
                                     % (w, h, num_threads, rc))
            return bytes(buf)
        finally:
            self.lib.bp_close(doc)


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
        print("  %s %s%s" % ("ok  " if ok else "FAIL", label, (": " + detail) if detail else ""))
        return ok


# ----------------------------------------------------------------------------
# Fixture geometry and PDF writer
# ----------------------------------------------------------------------------

def make_pdf(content, w, h):
    comp = zlib.compress(content.encode("ascii"))
    objs = [b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << >> /Contents 4 0 R >>"
             % (w, h)).encode("ascii"),
            ("<< /Length %d /Filter /FlateDecode >>\nstream\n" % len(comp)).encode("ascii")
            + comp + b"\nendstream"]
    pdf = bytearray(b"%PDF-1.7\n")
    offs = []
    for i, o in enumerate(objs, 1):
        offs.append(len(pdf))
        pdf += ("%d 0 obj\n" % i).encode("ascii") + o + b"\nendobj\n"
    xref = len(pdf)
    pdf += ("xref\n0 %d\n" % (len(objs) + 1)).encode("ascii") + b"0000000000 65535 f \n"
    for off in offs:
        pdf += ("%010d 00000 n \n" % off).encode("ascii")
    pdf += ("trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, xref)).encode("ascii")
    return bytes(pdf)


def tri(cx, cy, length, halfw, ang=0.0):
    """Isosceles triangle: base centred at (cx, cy) across the normal, tip at
    (cx, cy) + length * (cos ang, sin ang); base width is 2 * halfw."""
    dx, dy = math.cos(ang), math.sin(ang)
    nx, ny = -dy, dx
    return ((cx - nx * halfw, cy - ny * halfw),
            (cx + dx * length, cy + dy * length),
            (cx + nx * halfw, cy + ny * halfw))


def path_tri(t):
    return "%.4f %.4f m %.4f %.4f l %.4f %.4f l h\n" % (
        t[0][0], t[0][1], t[1][0], t[1][1], t[2][0], t[2][1])


def bridged(tris):
    """One subpath: triangles chained by forward base bridges and closed back
    along the bases.  The bridges are degenerate (zero area)."""
    out = ["%.4f %.4f m " % tris[0][0]]
    for t in tris:
        out.append("%.4f %.4f l %.4f %.4f l %.4f %.4f l " % (t[1][0], t[1][1], t[2][0], t[2][1],
                                                             t[0][0], t[0][1]))
    for t in reversed(tris[:-1]):
        out.append("%.4f %.4f l " % (t[0][0], t[0][1]))
    return "".join(out) + "h\n"


def chain(cx, cy, n=20):
    """Twenty hairline triangles (base 0.08 px, length 2 px, 3 px pitch)."""
    return [tri(cx + 3.0 * k, cy, 2.0, 0.04, 0.0) for k in range(n)]


# ----------------------------------------------------------------------------
# Exact pixel coverage: clip a polygon to the unit pixel square
# ----------------------------------------------------------------------------

def _clip_edge(poly, axis, bound, keep_greater):
    out = []
    n = len(poly)
    for i in range(n):
        a = poly[i]
        b = poly[(i + 1) % n]
        ia = a[axis] >= bound if keep_greater else a[axis] <= bound
        ib = b[axis] >= bound if keep_greater else b[axis] <= bound
        if ia:
            out.append(a)
        if ia != ib:
            t = (bound - a[axis]) / (b[axis] - a[axis])
            out.append((a[0] + t * (b[0] - a[0]), a[1] + t * (b[1] - a[1])))
    return out


def pixel_area(poly, px, py):
    """Area of polygon (image coordinates) inside [px,px+1] x [py,py+1]."""
    p = poly
    for axis, bound, keep in ((0, px, True), (0, px + 1.0, False),
                              (1, py, True), (1, py + 1.0, False)):
        if not p:
            return 0.0
        p = _clip_edge(p, axis, bound, keep)
    a2 = 0.0
    for i in range(len(p)):
        x1, y1 = p[i]
        x2, y2 = p[(i + 1) % len(p)]
        a2 += x1 * y2 - x2 * y1
    return abs(a2) * 0.5


def to_image(pts, page_h):
    return [(x, page_h - y) for x, y in pts]


def bbox(pts):
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    return min(xs), min(ys), max(xs), max(ys)


def u8(v):
    return 0 if v < 0.0 else (255 if v > 255.0 else int(round(v)))


def expected_color(cov, ink):
    return [u8(255.0 - (255.0 - c * 255.0) * cov) for c in ink]


def compare(raw, w, h, expected, tol):
    """expected: list of rgb tuples per pixel; raw: RGBA bytes."""
    maxd = 0
    bad = 0
    worst = None
    for i, exp in enumerate(expected):
        o = i * 4
        d = max(abs(raw[o] - exp[0]), abs(raw[o + 1] - exp[1]), abs(raw[o + 2] - exp[2]))
        if d > maxd:
            maxd = d
            worst = (i % w, i // w, tuple(raw[o:o + 3]), tuple(exp))
        if d > tol:
            bad += 1
    return maxd, bad, worst


# ----------------------------------------------------------------------------
# Case 1: bridged thin chains and hairlines against the 1 - exp(-area) model
# ----------------------------------------------------------------------------

def build_bridged_case():
    w = h = W_PAGE
    chains = [chain(24.5, 208.5), chain(100.5, 224.5)]
    needles = []
    for r in range(16):
        for c in range(8):
            needles.append(tri(20.5 + c * 27.0, 10.5 + r * 4.0, 20.0, 0.04, 0.0))  # horizontal
    for r in range(16):
        needles.append(tri(240.5, 96.5 + r * 8.0, 12.0, 0.04, math.pi / 2.0))      # vertical
    content = "%.3f %.3f %.3f rg\n" % INK
    content += "".join(bridged(ch) for ch in chains)
    content += "".join(path_tri(t) for t in needles)
    content += "f\n"
    pdf = make_pdf(content, w, h)

    # Bridges are zero-area, so every dashed line in the chains and every
    # needle contributes its triangle area; nothing overlaps.
    img_tris = []
    for ch in chains:
        img_tris.extend(to_image(t, h) for t in ch)
    img_tris.extend(to_image(t, h) for t in needles)
    boxes = [(bbox(t), t) for t in img_tris]
    expected = [(255, 255, 255)] * (w * h)
    for py in range(h):
        for px in range(w):
            area = 0.0
            for (bx0, by0, bx1, by1), t in boxes:
                if px + 1 <= bx0 or px >= bx1 or py + 1 <= by0 or py >= by1:
                    continue
                area += pixel_area(t, px, py)
            if area > 1e-9:
                cov = 1.0 if area > 1.0 else area
                expected[py * w + px] = tuple(expected_color(cov, INK))
    return pdf, w, h, expected


# ----------------------------------------------------------------------------
# Case 2: wide triangles sharing a path with long, gate-dominating thin chains
# ----------------------------------------------------------------------------

def build_mixed_case():
    w, h = 400, 240
    chains = [chain(10.0 + (i % 8) * 30.0, 20.0 + (i // 8) * 12.0) for i in range(32)]
    wide = [tri(20.0 + (i % 8) * 36.0, 100.0 + (i // 8) * 40.0, 8.0 + (i % 7), 4.0, 0.0)
            for i in range(32)]
    needles = [tri(296.0 + c * 11.0, 20.0 + r * 20.0, 8.0, 0.04, 0.0)
               for r in range(8) for c in range(8)]
    content = "%.3f %.3f %.3f rg\n" % INK
    content += "".join(bridged(ch) for ch in chains)
    content += "".join(path_tri(t) for t in wide)
    content += "".join(path_tri(t) for t in needles)
    content += "f\n"
    pdf = make_pdf(content, w, h)

    # Only the wide band (image rows 94..228, columns 0..300) is compared, and
    # only against the wide triangles: ordinary coverage clamped to 1.
    img_wide = [to_image(t, h) for t in wide]
    boxes = [(bbox(t), t) for t in img_wide]
    expected = [(255, 255, 255)] * (w * h)
    for py in range(94, 229):
        for px in range(0, 301):
            area = 0.0
            for (bx0, by0, bx1, by1), t in boxes:
                if px + 1 <= bx0 or px >= bx1 or py + 1 <= by0 or py >= by1:
                    continue
                area += pixel_area(t, px, py)
            cov = 1.0 if area > 1.0 else area
            if cov > 1e-9:
                expected[py * w + px] = tuple(expected_color(cov, INK))
    return pdf, w, h, expected


# ----------------------------------------------------------------------------
# Case 3: resolved one-pixel strips beside gate-dominating hairlines
# ----------------------------------------------------------------------------

STRIP_REGION = (6, 14, 146, 112)


def build_resolved_strips_case():
    w, h = 160, 128
    # Hairlines first so the gate samples them and accepts the path as thin.
    hairs = [tri(6.0 + (i % 24) * 5.0, 118.5 + (i // 24) * 3.0, 3.0, 0.02, 0.0)
             for i in range(96)]
    solid = [((x, 18.0), (x + 1.0, 18.0), (x + 1.0, 98.0), (x, 98.0)) for x in range(10, 90)]
    striped = [((x, 18.0), (x + 1.0, 18.0), (x + 1.0, 98.0), (x, 98.0))
               for x in range(100, 140, 2)]
    content = "%.3f %.3f %.3f rg\n" % INK
    content += "".join(path_tri(t) for t in hairs)
    for quad in solid + striped:
        content += "%.3f %.3f m %.3f %.3f l %.3f %.3f l %.3f %.3f l h\n" % (
            quad[0][0], quad[0][1], quad[1][0], quad[1][1],
            quad[2][0], quad[2][1], quad[3][0], quad[3][1])
    content += "f\n"
    pdf = make_pdf(content, w, h)

    img_quads = [to_image(quad, h) for quad in solid + striped]
    boxes = [(bbox(q), q) for q in img_quads]
    x0, y0, x1, y1 = STRIP_REGION
    expected = [(255, 255, 255)] * (w * h)
    for py in range(y0, y1):
        for px in range(x0, x1):
            area = 0.0
            for (bx0, by0, bx1, by1), q in boxes:
                if px + 1 <= bx0 or px >= bx1 or py + 1 <= by0 or py >= by1:
                    continue
                area += pixel_area(q, px, py)
            cov = 1.0 if area > 1.0 else area
            if cov > 1e-9:
                expected[py * w + px] = tuple(expected_color(cov, INK))
    return pdf, w, h, expected


# ----------------------------------------------------------------------------
# Runner
# ----------------------------------------------------------------------------

def run_full_page(engine, rep, name, pdf, w, h, expected):
    for nt, tag in ((1, "serial"), (4, "threads=4")):
        raw = engine.render_memory(pdf, w, h, num_threads=nt)
        maxd, bad, worst = compare(raw, w, h, expected, TOL)
        rep.check(maxd <= TOL, "%s [%s]" % (name, tag),
                  "max channel diff %d > %d (%d px over tolerance; worst %s)"
                  % (maxd, TOL, bad, worst) if maxd > TOL else "max channel diff %d" % maxd)


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) > 1:
        print("usage: thin_fill.py [LIB]", file=sys.stderr)
        return 2
    lib_path = argv[0] if argv else os.environ.get("KRET_PDF_LIB")
    if not lib_path or not os.path.isfile(lib_path):
        print("a built libkret_pdf_engine shared library is required", file=sys.stderr)
        return 2
    engine = Engine(lib_path)
    rep = Report()
    print("thin fill regression tests: %s (version %s)" % (engine.path, engine.version()))

    pdf, w, h, expected = build_bridged_case()
    run_full_page(engine, rep, "bridged_chains_thin_grid", pdf, w, h, expected)

    pdf, w, h, expected = build_mixed_case()
    run_mixed(engine, rep, "mixed_wide_and_long_thin", pdf, w, h, expected)

    pdf, w, h, expected = build_resolved_strips_case()
    run_region(engine, rep, "resolved_strips_solid_and_striped", pdf, w, h, expected,
               STRIP_REGION)

    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    return 1 if rep.failed else 0


def run_mixed(engine, rep, name, pdf, w, h, expected):
    run_region(engine, rep, name, pdf, w, h, expected, (0, 94, 301, 229))


def run_region(engine, rep, name, pdf, w, h, expected, region):
    x0, y0, x1, y1 = region
    for nt, tag in ((1, "serial"), (4, "threads=4")):
        raw = bytearray(engine.render_memory(pdf, w, h, num_threads=nt))
        exp = list(expected)
        # Ignore pixels outside the wide band.
        for py in range(h):
            for px in range(w):
                if not (x0 <= px < x1 and y0 <= py < y1):
                    o = (py * w + px) * 4
                    exp[py * w + px] = (raw[o], raw[o + 1], raw[o + 2])
        maxd, bad, worst = compare(raw, w, h, exp, TOL)
        rep.check(maxd <= TOL, "%s [%s]" % (name, tag),
                  "max channel diff %d > %d (%d px over tolerance; worst %s)"
                  % (maxd, TOL, bad, worst) if maxd > TOL else "max channel diff %d" % maxd)


if __name__ == "__main__":
    sys.exit(main())
