#!/usr/bin/env python3
"""Regression checks for /Background in shading patterns (PatternType 2).

A shading dictionary's optional /Background colour is the backdrop of the
shading when it is used as a shading pattern: it is painted over the filled
path before the shading, so parts not covered by the shading (outside the
domain or radius when /Extend is false) show it.  It has no effect when the
shading is painted by the sh operator.

The fixtures are built here and every expected pixel is analytical.

Usage: python3 tests/shading_pattern.py [LIB]
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/shading_pattern.py
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from thin_fill import Engine, Report  # noqa: E402

W = H = 64
WHITE = (255, 255, 255)
BLUE = (0, 0, 255)
RED = (255, 0, 0)
GREEN = (0, 255, 0)
TOL = 2

# Constant blue axial shading over x in [0, 20].
AXIAL = ("/ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 20 0] "
         "/Function << /FunctionType 2 /Domain [0 1] /C0 [0 0 1] /C1 [0 0 1] /N 1 >>")
T1 = ("/ShadingType 1 /ColorSpace /DeviceRGB /Domain [0 20 0 64] "
      "/Function << /FunctionType 2 /Domain [0 20] /C0 [0 0 1] /C1 [0 0 1] /N 1 >> "
      "/Background [1 0 0]")


def build_pdf(objs):
    pdf = bytearray(b"%PDF-1.7\n")
    offsets = []
    for number, body in enumerate(objs, 1):
        offsets.append(len(pdf))
        pdf += ("%d 0 obj\n" % number).encode("ascii") + body + b"\nendobj\n"
    xref = len(pdf)
    pdf += ("xref\n0 %d\n" % (len(objs) + 1)).encode("ascii") + b"0000000000 65535 f \n"
    for offset in offsets:
        pdf += ("%010d 00000 n \n" % offset).encode("ascii")
    pdf += ("trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, xref)).encode("ascii")
    return bytes(pdf)


def page(content, resources, extra=()):
    content = content.encode("ascii")
    objs = [b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << %s >> "
             "/Contents 4 0 R >>" % (W, H, resources)).encode("ascii"),
            ("<< /Length %d >>\nstream\n" % len(content)).encode("ascii")
            + content + b"\nendstream"] + list(extra)
    return build_pdf(objs)


def pattern_pdf(shading, content="/Pattern cs /P scn 0 0 64 64 re f", extra_res=""):
    pat = ("<< /Type /Pattern /PatternType 2 /Shading << %s >> >>" % shading).encode("ascii")
    return page(content, "/Pattern << /P 5 0 R >> " + extra_res, [pat])


def sh_pdf(shading, content="q 0 0 64 64 re W n /Sh sh Q"):
    return page(content, "/Shading << /Sh 5 0 R >>", [("<< %s >>" % shading).encode("ascii")])


def pixel(raw, x, y):
    off = (y * W + x) * 4
    return tuple(raw[off:off + 4])


def near(got, want, tol=TOL):
    return len(got) >= 3 and all(abs(got[i] - want[i]) <= tol for i in range(3))


def check_px(rep, raw, label, x, y, want):
    got = pixel(raw, x, y)
    rep.check(near(got, want) and got[3] == 255, label,
              "pixel (%d,%d) = %s, want %s" % (x, y, got, want))


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build",
                           "libkret_pdf_engine.so")
    if not os.path.exists(lib):
        print("usage: shading_pattern.py [LIB]  (or set KRET_PDF_LIB)", file=sys.stderr)
        return 2
    engine = Engine(lib)
    rep = Report()
    print("shading_pattern: %s" % lib)

    def render(pdf):
        return engine.render_memory(pdf, W, H)

    # /Background fills the part of the path the unextended shading misses.
    raw = render(pattern_pdf(AXIAL + " /Background [1 0 0]"))
    check_px(rep, raw, "unextended axial pattern: shading inside domain", 10, 32, BLUE)
    check_px(rep, raw, "unextended axial pattern: background outside domain", 50, 32, RED)

    # Extending the shading hides the background where it now paints.
    raw = render(pattern_pdf(AXIAL + " /Extend [true true] /Background [1 0 0]"))
    check_px(rep, raw, "extended both sides: no background at left", 4, 32, BLUE)
    check_px(rep, raw, "extended both sides: no background at right", 50, 32, BLUE)

    axial_mid = ("/ShadingType 2 /ColorSpace /DeviceRGB /Coords [10 0 30 0] "
                 "/Function << /FunctionType 2 /Domain [0 1] /C0 [0 0 1] /C1 [0 0 1] /N 1 >> "
                 "/Extend [false true] /Background [1 0 0]")
    raw = render(pattern_pdf(axial_mid))
    check_px(rep, raw, "extended right only: background before start", 5, 32, RED)
    check_px(rep, raw, "extended right only: shading covers start", 20, 32, BLUE)
    check_px(rep, raw, "extended right only: extension covers right", 50, 32, BLUE)

    # Without /Background, uncovered parts of the path stay unchanged.
    raw = render(pattern_pdf(
        AXIAL, "0 1 0 rg 0 0 64 64 re f /Pattern cs /P scn 0 0 64 64 re f"))
    check_px(rep, raw, "no background: shading paints its domain", 10, 32, BLUE)
    check_px(rep, raw, "no background: destination kept outside", 50, 32, GREEN)

    # The sh operator ignores /Background.
    raw = render(sh_pdf(AXIAL + " /Background [1 0 0]"))
    check_px(rep, raw, "sh type 2: shading inside domain", 10, 32, BLUE)
    check_px(rep, raw, "sh type 2: background ignored after domain", 50, 32, WHITE)
    axial_open = axial_mid.replace(" [false true]", " [false false]")
    raw = render(sh_pdf(axial_open))
    check_px(rep, raw, "sh type 2: background ignored before domain", 5, 32, WHITE)

    raw = render(sh_pdf(T1))
    check_px(rep, raw, "sh type 1: shading inside domain", 10, 32, BLUE)
    check_px(rep, raw, "sh type 1: background ignored outside domain", 50, 32, WHITE)

    raw = render(pattern_pdf(T1))
    check_px(rep, raw, "type 1 pattern: shading inside domain", 10, 32, BLUE)
    check_px(rep, raw, "type 1 pattern: background outside domain", 50, 32, RED)

    # Background is converted from the shading's colour space.
    gray = ("/ShadingType 2 /ColorSpace /DeviceGray /Coords [0 0 20 0] "
            "/Function << /FunctionType 2 /Domain [0 1] /C0 [1] /C1 [1] /N 1 >> "
            "/Background [0.5]")
    raw = render(pattern_pdf(gray))
    check_px(rep, raw, "gray background: shading inside domain", 10, 32, WHITE)
    check_px(rep, raw, "gray background: 0.5 outside domain", 50, 32, (128, 128, 128))

    cmyk = ("/ShadingType 2 /ColorSpace /DeviceCMYK /Coords [0 0 20 0] "
            "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0 0] /C1 [1 0 0 0] /N 1 >> "
            "/Background [0 1 1 0]")
    raw = render(pattern_pdf(cmyk))
    check_px(rep, raw, "cmyk background: cyan shading inside domain", 10, 32, (0, 255, 255))
    check_px(rep, raw, "cmyk background: [0 1 1 0] outside is red", 50, 32, RED)

    radial = ("/ShadingType 3 /ColorSpace /DeviceRGB /Coords [32 32 0 32 32 10] "
              "/Function << /FunctionType 2 /Domain [0 1] /C0 [0 0 1] /C1 [0 0 1] /N 1 >> "
              "/Background [1 0 0]")
    raw = render(pattern_pdf(radial))
    check_px(rep, raw, "unextended radial pattern: circle inside", 32, 32, BLUE)
    check_px(rep, raw, "unextended radial pattern: background right", 50, 32, RED)
    check_px(rep, raw, "unextended radial pattern: background below", 32, 50, RED)

    # Background only covers the filled path, and obeys the clip.
    raw = render(pattern_pdf(
        AXIAL + " /Background [1 0 0]",
        "0 1 0 rg 0 0 64 64 re f /Pattern cs /P scn 0 0 m 64 0 l 0 64 l h f"))
    check_px(rep, raw, "triangle path: shading inside", 10, 50, BLUE)
    check_px(rep, raw, "triangle path: background inside uncovered part", 40, 50, RED)
    check_px(rep, raw, "triangle path: outside stays green", 50, 10, GREEN)

    raw = render(pattern_pdf(
        AXIAL + " /Background [1 0 0]",
        "0 1 0 rg 0 0 64 64 re f 0 0 32 64 re W n /Pattern cs /P scn 0 0 64 64 re f"))
    check_px(rep, raw, "clipped fill: shading inside clip", 10, 32, BLUE)
    check_px(rep, raw, "clipped fill: background inside clip", 26, 32, RED)
    check_px(rep, raw, "clipped fill: outside clip stays green", 50, 32, GREEN)

    # Translucent and blended fills composite backdrop and shading once.
    raw = render(pattern_pdf(
        AXIAL + " /Background [1 0 0]",
        "q /GS gs /Pattern cs /P scn 0 0 64 64 re f Q",
        "/ExtGState << /GS << /ca 0.5 >> >>"))
    check_px(rep, raw, "alpha 0.5: shading half over white", 10, 32, (128, 128, 255))
    check_px(rep, raw, "alpha 0.5: red background half over white", 50, 32, (255, 128, 128))

    raw = render(pattern_pdf(
        AXIAL + " /Background [0.5 0.5 0.5]",
        "q 1 1 0 rg 0 0 64 64 re f /GS gs /Pattern cs /P scn 0 0 64 64 re f Q",
        "/ExtGState << /GS << /BM /Multiply >> >>"))
    check_px(rep, raw, "multiply: blue shading times yellow", 10, 32, (0, 0, 0))
    check_px(rep, raw, "multiply: gray background times yellow", 50, 32, (128, 128, 0))

    print("shading_pattern: %d passed, %d failed" % (rep.passed, rep.failed))
    return 0 if rep.failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
