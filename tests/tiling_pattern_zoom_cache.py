#!/usr/bin/env python3
"""Regression checks for the exact unit-square cache in zoomed tiling patterns.

The fixtures nest rotated patterns with integer-aligned rectangles and scales
of 0.1.  At different root scales a pattern either has all children replaced
by their mean colour (the cached case), resolves them normally (the cache must
stay off), or sits just below the cutoff threshold.  Expected pixels come from
the pattern matrices and the same 16x16 sub-pixel grid used by the renderer,
not from engine output.

Usage: python3 tests/tiling_pattern_zoom_cache.py [LIB]
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/tiling_pattern_zoom_cache.py
"""
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from thin_fill import Engine, Report  # noqa: E402

W = H = 36
PAGE = 36.0
TOL = 1
CELL = 100.0
CUTOFF = 6.0 * CELL
ANGLES = (17.0, 23.0, -31.0, 11.0, 5.0)

# (root scale, number of patterns, label).  At 36 px over 36 pt the root
# pstep is 1 / root_scale and grows by 10 at every child.
FIXTURES = (
    (1.0, 4, "cached children at pstep 100"),
    (0.6, 4, "cached children at pstep 167"),
    (0.3, 4, "cached children below parent threshold"),
    (2.0, 4, "leaf cache without mean cutoff"),
    (1.7, 5, "parent just below child cutoff threshold"),
)

# Topmost solid rectangles at each non-leaf level; the child pattern fills the
# whole cell underneath them.
SOLIDS = (
    ((10, 10, 22, 26, (1.0, 0.0, 0.0)),
     (55, 58, 24, 30, (0.0, 0.75, 0.25)),
     (20, 65, 40, 12, (0.25, 0.25, 1.0))),
    ((0, 0, 30, 18, (0.0, 1.0, 0.5)),
     (70, 0, 30, 40, (0.75, 0.0, 0.75)),
     (32, 30, 36, 22, (0.0, 0.0, 1.0))),
    ((5, 45, 25, 35, (1.0, 0.5, 0.0)),
     (40, 8, 18, 80, (0.0, 0.5, 1.0)),
     (66, 62, 28, 24, (0.5, 0.75, 0.0))),
)
# Leaf cell: two halves plus one top rectangle that overlaps the red half.
LEAF = ((0, 0, 50, 100, (1.0, 0.0, 0.0)),
        (50, 0, 50, 100, (0.0, 0.0, 1.0)),
        (20, 30, 30, 20, (0.0, 1.0, 0.0)))
LEAF_MEAN = (0.44, 0.06, 0.5)


def mat_inv(m):
    a, b, c, d, e, f = m
    det = a * d - b * c
    ia, ib, ic, id_ = d / det, -b / det, -c / det, a / det
    return (ia, ib, ic, id_, -(ia * e + ic * f), -(ib * e + id_ * f))


def rot_scale(deg, s, tx=0.0, ty=0.0):
    r = math.radians(deg)
    c, sn = math.cos(r) * s, math.sin(r) * s
    return (c, sn, -sn, c, tx, ty)


def apply(m, x, y):
    a, b, c, d, e, f = m
    return a * x + c * y + e, b * x + d * y + f


def root_matrix(scale):
    c, sn = math.cos(math.radians(ANGLES[0])), math.sin(math.radians(ANGLES[0]))
    a, b, cc, d = c * scale, sn * scale, -sn * scale, c * scale
    # Put the pattern cell centre at the page centre.
    e = PAGE / 2 - (a * CELL / 2 + cc * CELL / 2)
    f = PAGE / 2 - (b * CELL / 2 + d * CELL / 2)
    return (a, b, cc, d, e, f)


def pattern_matrices(scale, count):
    mats = [root_matrix(scale)]
    for i in range(1, count):
        mats.append(rot_scale(ANGLES[i], 0.1))
    return mats


def solids_at(level, count):
    return LEAF if level == count - 1 else SOLIDS[level % len(SOLIDS)]


def pattern_stream(d, data):
    return d + b"\nstream\n" + data + b"\nendstream"


def build_pdf(matrices):
    n = len(matrices)
    content = b"/Pattern cs /P0 scn 0 0 36 36 re f\n"

    def pat(matrix, resources, data):
        d = ("<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 2 "
             "/BBox [0 0 100 100] /XStep 100 /YStep 100 /Matrix [%s] "
             "/Resources << %s >> /Length %d >>"
             % (" ".join("%.17g" % v for v in matrix), resources, len(data))).encode("ascii")
        return pattern_stream(d, data)

    first_pattern_obj = 5
    pat_objs = []
    for i in range(n):
        parts = []
        if i < n - 1:
            resources = "/Pattern << /C %d 0 R >>" % (first_pattern_obj + i + 1)
            parts.append("/Pattern cs /C scn 0 0 100 100 re f")
        else:
            resources = ""
        for x, y, w, h, (r, g, b) in solids_at(i, n):
            parts.append("%.17g %.17g %.17g rg %d %d %d %d re f" % (r, g, b, x, y, w, h))
        pat_objs.append(pat(matrices[i], resources, "\n".join(parts).encode("ascii")))

    objs = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 36 36] "
         b"/Resources << /Pattern << /P0 5 0 R >> >> /Contents 4 0 R >>"),
        pattern_stream(("<< /Length %d >>" % len(content)).encode("ascii"), content),
    ] + pat_objs
    pdf = bytearray(b"%PDF-1.7\n")
    offsets = []
    for number, body in enumerate(objs, 1):
        offsets.append(len(pdf))
        pdf += ("%d 0 obj\n" % number).encode("ascii") + body + b"\nendobj\n"
    xref = len(pdf)
    pdf += ("xref\n0 %d\n" % (len(objs) + 1)).encode("ascii") + b"0000000000 65535 f \n"
    for off in offsets:
        pdf += ("%010d 00000 n \n" % off).encode("ascii")
    pdf += ("trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, xref)).encode("ascii")
    return bytes(pdf)


def expected_pixels(matrices):
    inverses = [mat_inv(m) for m in matrices]
    n = len(matrices)
    inv0 = inverses[0]
    # Pattern-space movement of one screen pixel step at the root.
    dux, duy = inv0[0] * PAGE / W, inv0[1] * PAGE / W
    dvx, dvy = -inv0[2] * PAGE / H, -inv0[3] * PAGE / H
    pstep0 = 0.5 * (math.hypot(dux, duy) + math.hypot(dvx, dvy))
    out = []
    for py in range(H):
        for px in range(W):
            sums = [0.0, 0.0, 0.0]
            for sj in range(16):
                y = PAGE - (py + (sj + 0.5) / 16.0) * PAGE / H
                for si in range(16):
                    x = (px + (si + 0.5) / 16.0) * PAGE / W
                    u, v = apply(inverses[0], x, y)
                    pstep = pstep0
                    level = 0
                    while True:
                        if pstep >= CUTOFF:
                            if level != n - 1:
                                raise AssertionError("fixture cuts off a non-leaf pattern %d/%d"
                                                     % (level, n))
                            rgb = LEAF_MEAN
                            break
                        u %= CELL
                        v %= CELL
                        rgb = None
                        for x0, y0, w, h, col in reversed(solids_at(level, n)):
                            if x0 <= u <= x0 + w and y0 <= v <= y0 + h:
                                rgb = col
                                break
                        if rgb is not None:
                            break
                        if level == n - 1:
                            raise AssertionError("leaf pattern does not cover its cell")
                        u, v = apply(inverses[level + 1], u, v)
                        pstep *= 10.0
                        level += 1
                    for c in range(3):
                        sums[c] += rgb[c]
            out.append(tuple(round(s / 256.0 * 255.0) for s in sums) + (255,))
    return out


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build",
                           "libkret_pdf_engine.so")
    if not os.path.exists(lib):
        print("usage: tiling_pattern_zoom_cache.py [LIB]", file=sys.stderr)
        return 2
    engine = Engine(lib)
    rep = Report()
    print("tiling_pattern_zoom_cache: %s" % lib)
    for scale, count, label in FIXTURES:
        matrices = pattern_matrices(scale, count)
        want = expected_pixels(matrices)
        raw = engine.render_memory(build_pdf(matrices), W, H, num_threads=8)
        bad = 0
        worst = 0
        first = None
        for i, wp in enumerate(want):
            got = raw[i * 4:i * 4 + 4]
            err = max(abs(got[c] - wp[c]) for c in range(4))
            if err > TOL:
                bad += 1
                if first is None:
                    first = (i % W, i // W, tuple(got), wp)
            worst = max(worst, err)
        rep.check(bad == 0, "zoomed tiling cache, root scale %g, %d levels (%s)"
                  % (scale, count, label),
                  "%d/%d pixels differ by more than %d, worst %d, first %r"
                  % (bad, W * H, TOL, worst, first))
    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    return 1 if rep.failed else 0


if __name__ == "__main__":
    sys.exit(main())
