#!/usr/bin/env python3
"""Regression checks for sampling nested tiling patterns (PatternType 1).

A screen pixel is integrated with a 16x16 sub-pixel grid until it spans at
least six pattern periods; only then may a pattern cell be replaced by its
analytical mean colour.  The fixtures below nest rotated patterns in chains of
scale 0.1 and 0.125.  At 120 dpi the innermost cells are one pixel and 0.195
pixels wide, so both the sub-pixel grid and the six-period cutoff matter.
Replacing a cell by its mean too early paints every pixel with the same 50/50
blend, while the 16x16 grid resolves the red/blue halves at their actual
sub-pixel phase.  Expected pixels are computed here from the pattern matrices
and the 16x16 grid, not taken from engine output.

Usage: python3 tests/tiling_pattern_supersampling.py [LIB]
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/tiling_pattern_supersampling.py
"""
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from thin_fill import Engine, Report  # noqa: E402

W = H = 60
PAGE = 36.0
TOL = 1

# Each chain is (first scale, later scales).  The first pattern is translated
# to the page centre; every nested pattern is rotated by a different angle.
CHAINS = ((0.6, 0.1, 0.1), (0.6, 0.125, 0.125, 0.125))
ANGLES = (17, 23, -31, 11, 5)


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


def chain_matrices(scales):
    mats = [rot_scale(ANGLES[0], scales[0], PAGE / 2, PAGE / 2)]
    for i, s in enumerate(scales[1:], 1):
        mats.append(rot_scale(ANGLES[i], s))
    return mats


def pattern_stream(d, data):
    return (d + b"\nstream\n" + data + b"\nendstream")


def build_pdf(matrices):
    n = len(matrices)
    content = b"/Pattern cs /P0 scn 0 0 36 36 re f\n"
    leaf = b"1 0 0 rg 0 0 50 100 re f 0 0 1 rg 50 0 50 100 re f"

    def pat(matrix, resources, data):
        d = ("<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 2 "
             "/BBox [0 0 100 100] /XStep 100 /YStep 100 /Matrix [%s] "
             "/Resources << %s >> /Length %d >>"
             % (" ".join("%.17g" % v for v in matrix), resources, len(data))).encode("ascii")
        return pattern_stream(d, data)

    first_pattern_obj = 5
    pat_objs = []
    for i in range(n):
        if i == n - 1:
            resources, data = "", leaf
        else:
            resources = "/Pattern << /P%d %d 0 R >>" % (i + 1, first_pattern_obj + i + 1)
            data = ("/Pattern cs /P%d scn 0 0 100 100 re f" % (i + 1)).encode("ascii")
        pat_objs.append(pat(matrices[i], resources, data))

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


def expected_blue_counts(inverses):
    counts = []
    for py in range(H):
        for px in range(W):
            blue = 0
            for sj in range(16):
                y = PAGE - (py + (sj + 0.5) / 16.0) * PAGE / H
                for si in range(16):
                    x = (px + (si + 0.5) / 16.0) * PAGE / W
                    u, v = x, y
                    for inv in inverses:
                        u, v = apply(inv, u, v)
                        u %= 100.0
                        v %= 100.0
                    if u >= 50.0:
                        blue += 1
            counts.append(blue)
    return counts


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build",
                           "libkret_pdf_engine.so")
    if not os.path.exists(lib):
        print("usage: tiling_pattern_supersampling.py [LIB]", file=sys.stderr)
        return 2
    engine = Engine(lib)
    rep = Report()
    print("tiling_pattern_supersampling: %s" % lib)
    for scales in CHAINS:
        matrices = chain_matrices(scales)
        inverses = [mat_inv(m) for m in matrices]
        raw = engine.render_memory(build_pdf(matrices), W, H, num_threads=8)
        counts = expected_blue_counts(inverses)
        bad = 0
        worst = 0
        first = None
        for i, blue in enumerate(counts):
            got = raw[i * 4:i * 4 + 4]
            want_r = round((256 - blue) / 256.0 * 255)
            want_b = round(blue / 256.0 * 255)
            err = max(abs(got[0] - want_r), abs(got[2] - want_b), abs(got[3] - 255))
            if err > TOL:
                bad += 1
                if first is None:
                    first = (i % W, i // W, tuple(got), (want_r, 0, want_b, 255))
            worst = max(worst, err)
        rep.check(bad == 0, "nested rotated tiling pattern %s: 16x16 sub-pixel averaging"
                  % "/".join("%g" % s for s in scales[1:]),
                  "%d/%d pixels differ by more than %d, worst %d, first %r"
                  % (bad, W * H, TOL, worst, first))
    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    return 1 if rep.failed else 0


if __name__ == "__main__":
    sys.exit(main())
