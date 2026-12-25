#!/usr/bin/env python3
"""Independent regression: every equivalent full-page paint keeps one clip run.

A growing square clip is intersected with its predecessor and each step then
paints the whole page with a new colour.  The true intersection is always the
first (smallest) square, so the final page is white except for that square in
the last colour.  The PDF spells the full-page paint in all the ways the
generator (Pluma) does (`re`, negative height, four lines, `f`/`f*`, with or
without `h`, `rg`/`sc`/`scn`) and interleaves neutral operators (`q Q`,
`ri`, marked content, identity `cm`).  A neutral operator or an even-odd
full-page paint must not end the pending clip run early, or later larger
clips repaint outside the true intersection.

Usage: python3 tests/clip_run_equivalents.py [LIB]
"""
import ctypes as C
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from thin_fill import Engine, RenderOpts, Report, make_pdf  # noqa: E402

PAGE = 32
LAST = (0, 204, 51)           # 0 0.8 0.2, exact 8-bit values
WHITE = (255, 255, 255)

PAINTS = (
    "0 0 32 32 re f",
    "-5 -5 42 42 re f",
    "0 32 32 -32 re f",
    "0 0 m 32 0 l 32 32 l 0 32 l h f",
    "0 0 m 32 0 l 32 32 l 0 32 l f",
    "-5 -5 42 42 re f*",
    "-5 37 m -5 -5 l 37 -5 l 37 37 l h f*",
)
COLORS = ("{r:.3f} {g:.3f} {b:.3f} rg",
          "/DeviceRGB cs {r:.3f} {g:.3f} {b:.3f} sc",
          "/DeviceRGB cs {r:.3f} {g:.3f} {b:.3f} scn")
NEUTRALS = ("", " q Q", " /RelativeColorimetric ri",
            " /Span << /Lang (es) >> BDC EMC",
            " /Figure << /Alt (arena) >> BDC EMC",
            " /Artifact BMC EMC", " 1 0 0 1 0 0 cm")


def make_content(paint, color, neutral):
    steps = []
    n = 8
    for j in range(n):
        half = 8 + j
        lo, hi = 16 - half, 16 + half
        # Final step uses the exact last colour; earlier steps use rotations.
        c = (0.0, 0.8, 0.2) if j == n - 1 else ((j % 4) * 0.2, 0.2, (j % 3) * 0.2)
        rgb = color.format(r=c[0], g=c[1], b=c[2])
        steps.append("%d %d %d %d re W n %s %s%s" % (lo, lo, 2 * half, 2 * half,
                                                      rgb, paint, neutral))
    return "\n".join(steps) + "\n"


def expect():
    want = [WHITE] * (PAGE * PAGE)
    for y in range(8, 24):
        for x in range(8, 24):
            want[y * PAGE + x] = LAST
    return want


def pixel(raw, x, y):
    o = (y * PAGE + x) * 4
    return raw[o], raw[o + 1], raw[o + 2]


def render_replay(engine, pdf):
    """Warm the page so the second render goes through display-list replay."""
    lib = engine.lib
    err = C.create_string_buffer(1024)
    doc = lib.bp_open_memory(pdf, len(pdf), err, len(err))
    if not doc:
        raise AssertionError("bp_open_memory failed: %s"
                             % err.value.decode("utf-8", "replace").strip())
    try:
        for rw, rh, want_replay in ((72, 72, False), (PAGE, PAGE, True)):
            opts = RenderOpts()
            opts.num_threads = 1
            opts.use_viewport = 0
            opts.bg_rgba = 0xFFFFFFFF
            opts.font_dir = None
            buf = (C.c_uint8 * (PAGE * PAGE * 4))() if want_replay else (C.c_uint8 * (rw * rh * 4))()
            rc = int(lib.bp_render_page(doc, 0, rw, rh, C.byref(opts), buf))
            if rc != 0:
                raise AssertionError("bp_render_page(%dx%d) returned %d" % (rw, rh, rc))
            if want_replay:
                return bytes(buf)
    finally:
        lib.bp_close(doc)


def check(engine, rep, label, raw, want=None):
    if want is None:
        want = expect()
    bad = 0
    first = None
    for y in range(PAGE):
        for x in range(PAGE):
            got = pixel(raw, x, y)
            if got != want[y * PAGE + x]:
                bad += 1
                if first is None:
                    first = (x, y, got, want[y * PAGE + x])
    rep.check(bad == 0, "%s: %d/%d pixels wrong, first %r" % (label, bad, PAGE * PAGE, first))


Q_CLIP_CONTENT = (
    "q\n"
    "0 0.8 0 rg 0 0 32 32 re f\n"
    "4 4 24 24 re W n\n"
    "1 0 0 rg 0 0 32 32 re f\n"
    "Q\n"
    "0 0 16 32 re W n\n"
    "0 0 1 rg 0 0 32 32 re f\n"
)


def check_q_clip_scope(engine, rep):
    """Q restoring a different clip mask must retire the inner clip run with
    the inner state, not carry it into the next clip at the outer level."""
    green, red, blue = (0, 204, 0), (255, 0, 0), (0, 0, 255)
    want = [green] * (PAGE * PAGE)
    for y in range(PAGE):
        for x in range(PAGE):
            if x < 16:
                want[y * PAGE + x] = blue
            elif 4 <= x < 28 and 4 <= y < 28:
                want[y * PAGE + x] = red
    pdf = make_pdf(Q_CLIP_CONTENT, PAGE, PAGE)
    for tag, raw in (("fresh", engine.render_memory(pdf, PAGE, PAGE)),
                     ("replay", render_replay(engine, pdf))):
        check(engine, rep, "q_clip_scope/%s" % tag, bytes(raw), want)


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build",
                           "libkret_pdf_engine.so")
    if not os.path.exists(lib):
        print("usage: clip_run_equivalents.py [LIB]", file=sys.stderr)
        return 2
    engine = Engine(lib)
    rep = Report()
    print("clip_run_equivalents: %s" % lib)
    for pi, paint in enumerate(PAINTS):
        for ci, color in enumerate(COLORS):
            for ni, neutral in enumerate(NEUTRALS):
                pdf = make_pdf(make_content(paint, color, neutral), PAGE, PAGE)
                label = "paint%d/color%d/neutral%d fresh" % (pi, ci, ni)
                check(engine, rep, label, engine.render_memory(pdf, PAGE, PAGE))
                label = "paint%d/color%d/neutral%d replay" % (pi, ci, ni)
                try:
                    check(engine, rep, label, render_replay(engine, pdf))
                except AssertionError as exc:
                    rep.check(False, "%s: %s" % (label, exc))
    check_q_clip_scope(engine, rep)
    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    return 1 if rep.failed else 0


if __name__ == "__main__":
    sys.exit(main())
