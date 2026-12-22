#!/usr/bin/env python3
"""Regression checks for annotation appearance streams (/AP /N).

ISO 32000-1 12.5.5, Algorithm 8.1: the appearance form's /BBox is transformed
by its /Matrix, the upright bounding rectangle of that quadrilateral is scaled
and translated onto the annotation /Rect in default user space, and the form is
painted there over the page content.  Annots with /F bit 2 (Hidden) or bit 6
(NoView) must not be painted; a widget-style /AP /N subdictionary selects the
stream named by /AS.  An annotation with no usable normal appearance is simply
left out.

All fixtures are generated here with analytical colours and coordinates; no
engine output is used as a reference.

Usage: python3 tests/annotation_appearance.py /path/to/libkret_pdf_engine.so
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/annotation_appearance.py
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from thin_fill import Engine, Report  # noqa: E402

PAGE = 64
WHITE = (255, 255, 255)
BLUE = (51, 153, 255)    # 0.2 0.6 1
RED = (255, 0, 0)
GREEN = (0, 255, 0)
INK = (64, 128, 191)     # 0.25 0.5 0.75
FORM_INK = b"0.25 0.5 0.75 rg 0 0 100 100 re f"
FORM_RED = b"1 0 0 rg 0 0 100 100 re f"
FORM_GREEN = b"0 1 0 rg 0 0 100 100 re f"


# ----------------------------------------------------------------------------
# PDF writer
# ----------------------------------------------------------------------------

def stream(entries, data):
    return (("<< %s /Length %d >>\nstream\n" % (entries, len(data))).encode("ascii")
            + data + b"\nendstream")


def build_pdf(objs):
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


def pixel(engine, pdf, x, y):
    buf = engine.render_memory(pdf, PAGE, PAGE)
    i = (y * PAGE + x) * 4
    return tuple(buf[i:i + 3])


def exact(report, got, expected, label):
    report.check(got == expected, label, "got %s expected %s" % (got, expected))


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB", "")
    if not lib:
        raise SystemExit("usage: annotation_appearance.py /path/to/libkret_pdf_engine.so "
                         "(or set KRET_PDF_LIB)")
    engine = Engine(lib)
    r = Report()
    bg_blue = b"0.2 0.6 1 rg 0 0 64 64 re f"

    # 1. Full-page appearance scaled from a 100x100 BBox. Hidden (F 2) and
    # NoView (F 32) annotations after it must not paint over the result.
    form_ink = stream("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << >>", FORM_INK)
    form_red = stream("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << >>", FORM_RED)
    form_green = stream("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << >>", FORM_GREEN)
    ann = (b"<< /Type /Annot /Subtype /Square /Rect [0 0 64 64] /F 4 /AP << /N 5 0 R >> >>\n"
           b"<< /Type /Annot /Subtype /Square /Rect [0 0 64 64] /F 2 /AP << /N 6 0 R >> >>\n"
           b"<< /Type /Annot /Subtype /Square /Rect [0 0 64 64] /F 32 /AP << /N 7 0 R >> >>")
    page_dict = (("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << >> "
                  "/Contents 4 0 R /Annots [" % (PAGE, PAGE)).encode("ascii")
                 + ann + b"] >>")
    pdf_full = build_pdf([b"<< /Type /Catalog /Pages 2 0 R >>",
                          b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                          page_dict,
                          stream("", bg_blue),
                          form_ink, form_red, form_green])
    for x, y in ((8, 8), (32, 32), (56, 56)):
        exact(r, pixel(engine, pdf_full, x, y), INK,
              "visible_appearance_scaled_over_background_%d_%d" % (x, y))
    # Hidden-only page proves F 2 is the reason the red form did not show.
    hidden_page = build_pdf([b"<< /Type /Catalog /Pages 2 0 R >>",
                             b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                             ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] /Resources << >> "
                              "/Contents 4 0 R /Annots [<< /Type /Annot /Subtype /Square "
                              "/Rect [0 0 64 64] /F 2 /AP << /N 5 0 R >> >>] >>").encode("ascii"),
                             stream("", bg_blue), form_red])
    exact(r, pixel(engine, hidden_page, 32, 32), BLUE, "hidden_flag_skips_appearance")
    noview_page = build_pdf([b"<< /Type /Catalog /Pages 2 0 R >>",
                             b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                             ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] /Resources << >> "
                              "/Contents 4 0 R /Annots [<< /Type /Annot /Subtype /Square "
                              "/Rect [0 0 64 64] /F 32 /AP << /N 5 0 R >> >>] >>").encode("ascii"),
                             stream("", bg_blue), form_green])
    exact(r, pixel(engine, noview_page, 32, 32), BLUE, "noview_flag_skips_appearance")

    # 2. Partial Rect with a non-unity /Matrix and a BBox not starting at the
    # origin: Matrix [2 0 0 2 0 0] turns BBox [-5 -5 5 5] into [-10 -10 10 10],
    # which Algorithm 8.1 maps onto Rect [16 16 48 48]. Reversed Rect corners
    # are normalised. The form fills its own BBox, so the whole Rect is red.
    form_part = stream("/Type /XObject /Subtype /Form /BBox [-5 -5 5 5] "
                       "/Matrix [2 0 0 2 0 0] /Resources << >>",
                       b"1 0 0 rg -5 -5 10 10 re f")
    for label, rect in (("partial_rect_scaled", b"[16 16 48 48]"),
                        ("partial_rect_reversed", b"[48 48 16 16]")):
        part_pdf = build_pdf([b"<< /Type /Catalog /Pages 2 0 R >>",
                              b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                              ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] /Resources << >> "
                               "/Contents 4 0 R /Annots [<< /Type /Annot /Subtype /Square "
                               "/Rect %s /F 4 /AP << /N 5 0 R >> >>] >>" % rect.decode("ascii")).encode("ascii"),
                              stream("", b"1 1 1 rg 0 0 64 64 re f"),
                              form_part])
        exact(r, pixel(engine, part_pdf, 32, 32), RED, label + "_inside")
        exact(r, pixel(engine, part_pdf, 20, 20), RED, label + "_inside_corner")
        for x, y in ((12, 32), (52, 32), (32, 12), (32, 52), (8, 8), (56, 56)):
            exact(r, pixel(engine, part_pdf, x, y), WHITE,
                  "%s_outside_%d_%d" % (label, x, y))

    # Non-uniform fit: 20x20 transformed BBox onto a 48x16 Rect (sx != sy).
    wide_pdf = build_pdf([b"<< /Type /Catalog /Pages 2 0 R >>",
                          b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                          (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] /Resources << >> "
                           b"/Contents 4 0 R /Annots [<< /Type /Annot /Subtype /Square "
                           b"/Rect [8 8 56 24] /F 4 /AP << /N 5 0 R >> >>] >>"),
                          stream("", b"1 1 1 rg 0 0 64 64 re f"),
                          form_part])
    exact(r, pixel(engine, wide_pdf, 32, 48), RED, "nonuniform_fit_inside")
    exact(r, pixel(engine, wide_pdf, 12, 44), RED, "nonuniform_fit_inside_left")
    exact(r, pixel(engine, wide_pdf, 52, 52), RED, "nonuniform_fit_inside_right")
    for x, y in ((32, 32), (32, 60), (4, 48), (60, 48), (32, 38)):
        exact(r, pixel(engine, wide_pdf, x, y), WHITE,
              "nonuniform_fit_outside_%d_%d" % (x, y))

    # 3. /AP /N as an appearance-state subdictionary: /AS chooses /On or /Off.
    form_red_small = stream("/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Resources << >>", FORM_RED)
    form_green_small = stream("/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Resources << >>", FORM_GREEN)
    states = (b"<< /Type /Annot /Subtype /Widget /Rect [0 0 32 64] /F 4 /AS /On "
              b"/AP << /N << /On 5 0 R /Off 6 0 R >> >> >>\n"
              b"<< /Type /Annot /Subtype /Widget /Rect [32 0 64 64] /F 4 /AS /Off "
              b"/AP << /N << /On 5 0 R /Off 6 0 R >> >> >>")
    states_page = build_pdf([b"<< /Type /Catalog /Pages 2 0 R >>",
                             b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                             (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] /Resources << >> "
                              b"/Contents 4 0 R /Annots [" + states + b"] >>"),
                             stream("", b"1 1 1 rg 0 0 64 64 re f"),
                             form_red_small, form_green_small])
    exact(r, pixel(engine, states_page, 16, 32), RED, "appearance_state_On")
    exact(r, pixel(engine, states_page, 48, 32), GREEN, "appearance_state_Off")

    # 4. Annotations without a usable normal appearance (missing /AP or /AP /N)
    # paint nothing and do not disturb the background.
    noap_page = build_pdf([b"<< /Type /Catalog /Pages 2 0 R >>",
                           b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                           ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] /Resources << >> "
                            "/Contents 4 0 R /Annots [<< /Type /Annot /Subtype /Link "
                            "/Rect [0 0 64 64] >> << /Type /Annot /Subtype /Square "
                            "/Rect [0 0 64 64] /AP << /R 5 0 R >> >>] >>").encode("ascii"),
                           stream("", bg_blue), form_red])
    exact(r, pixel(engine, noap_page, 32, 32), BLUE, "missing_normal_appearance_ignored")

    # 5. Annotation coordinates live in default user space: on a page rotated
    # 90 degrees clockwise, Rect [0 0 32 16] lands in the top-left 16x32 strip
    # of the rendered page because it is transformed by the page CTM.
    form_rot = stream("/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Resources << >>", FORM_RED)
    rot_page = build_pdf([b"<< /Type /Catalog /Pages 2 0 R >>",
                          b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                          ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] /Rotate 90 "
                           "/Resources << >> /Contents 4 0 R /Annots [<< /Type /Annot "
                           "/Subtype /Square /Rect [0 0 32 16] /F 4 /AP << /N 5 0 R >> >>] >>").encode("ascii"),
                          stream("", b"1 1 1 rg 0 0 64 64 re f"), form_rot])
    exact(r, pixel(engine, rot_page, 8, 8), RED, "rotated_page_annotation_inside")
    exact(r, pixel(engine, rot_page, 8, 28), RED, "rotated_page_annotation_inside_edge")
    exact(r, pixel(engine, rot_page, 24, 8), WHITE, "rotated_page_annotation_outside_x")
    exact(r, pixel(engine, rot_page, 8, 40), WHITE, "rotated_page_annotation_outside_y")

    return 0 if r.failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
