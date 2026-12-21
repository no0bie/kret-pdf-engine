#!/usr/bin/env python3
"""Regression tests for zero-length stroke subpaths ("dots") and their batch.

Usage:
    python3 tests/zero_caps.py /path/to/libkret_pdf_engine.so
    KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/zero_caps.py

Every fixture is generated here from its geometry; the expected pixels come
from the analytic disc coverage model, never from engine output.  Pages are
rendered twice on one document: the first render takes the normal interpreter,
the second takes the page display-list replay (the state machine shared with
the parallel Flate reader).

  zero_length_butt_and_square_paint_nothing
    Zero-length subpaths with butt (0) or square (2) caps, open or closed,
    with every line width, must leave the page untouched.

  round_disc_matches_model
    A lone open or closed zero-length subpath with a round cap (1) is a disc
    of diameter equal to the line width; every pixel must follow the analytic
    disc kernel, for sub-pixel widths (queued dot batch) and ordinary widths
    (direct rasteriser).

  tiny_dot_batch_matches_direct_and_replay
    Sub-pixel round dots share a row-banded queue; each band is composited
    independently in stroke order.  A grid of tiny dots across the 32-pixel
    band boundaries, with state switches every few dots (alpha and radius)
    and an overlap, is rendered through the interpreter and through replay.
    Both must be byte-identical, identical across thread counts, and match
    the direct per-dot rasteriser (reached on a transparent background with
    no opaque page fill) when the opaque result is converted back to ink
    coverage.

  clip_flush_cases
    The clip mask is edited in place by "W n" and freed by "Q".  Queued dots
    keep a pointer to the mask, so the queue must be settled before either
    event: a dot painted before an unrelated clip must survive it, a dot
    painted outside an active clip must stay out, dots queued before an
    in-place mask edit must use the mask they were painted under, and a dot
    painted after Q must use the restored clip.  Each case is checked through
    the interpreter and through replay.

  nonuniform_transforms_match_generic_stroker
    Under non-uniform scaling and shear a lone zero-length round subpath takes
    the dot path, while the same dots placed as two subpaths of one path go
    through the generic stroker.  Both must agree pixel for pixel, and each
    disc must match the analytic kernel at the CTM-mapped centre with radius
    0.5 * line_width * 0.5 * (|a,b| + |c,d|).

Exit status is 0 only when every check passes.
"""
import ctypes as C
import math
import os
import sys
import zlib

WHITE = b"\xff\xff\xff\xff"
TRANSPARENT_WHITE = 0xFFFFFF00  # bg_rgba is R<<24 | G<<16 | B<<8 | A


# ----------------------------------------------------------------------------
# Engine (public C API)
# ----------------------------------------------------------------------------

class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double),
                ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


class Engine:
    """Public C API of one built kret-pdf-engine shared library."""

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

    def version(self):
        try:
            return self.lib.bp_version().decode("utf-8", "replace")
        except Exception:
            return "unknown"

    def render(self, pdf_bytes, w, h, threads=1, bg=0xFFFFFFFF, replays=1):
        """Render page 0 `replays + 1` times on one document; return buffers.

        First call: normal interpreter (and display-list admission for the
        page).  Second call: display-list replay for small pages (the page
        cache only leaves a fingerprint on first sight), or unchanged normal
        rendering if the page was not admitted.
        """
        err = C.create_string_buffer(1024)
        doc = self.lib.bp_open_memory(pdf_bytes, len(pdf_bytes), err, len(err))
        if not doc:
            raise AssertionError("bp_open_memory failed: %s"
                                 % err.value.decode("utf-8", "replace").strip())
        try:
            if int(self.lib.bp_page_count(doc)) != 1:
                raise AssertionError("expected a one-page fixture")
            opts = RenderOpts()
            opts.num_threads = int(threads)
            opts.use_viewport = 0
            opts.bg_rgba = int(bg)
            opts.font_dir = None
            out = []
            for _ in range(replays + 1):
                buf = (C.c_uint8 * (w * h * 4))()
                rc = int(self.lib.bp_render_page(doc, 0, w, h, C.byref(opts), buf))
                if rc != 0:
                    raise AssertionError("bp_render_page(%dx%d, threads=%d) returned %d"
                                         % (w, h, threads, rc))
                out.append(bytes(buf))
            return out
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
# PDF writer and geometry helpers
# ----------------------------------------------------------------------------

def make_pdf(content, w, h, extgstate=None):
    comp = zlib.compress(content.encode("ascii"))
    res = "<< >>"
    extra = []
    if extgstate:
        names = []
        for i, body in enumerate(extgstate):
            objnum = 5 + i
            names.append("/GS%d %d 0 R" % (i, objnum))
            extra.append(("<< /Type /ExtGState %s >>" % body).encode("ascii"))
        res = "<< /ExtGState << %s >> >>" % " ".join(names)
    objs = [b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources %s /Contents 4 0 R >>"
             % (w, h, res)).encode("ascii"),
            ("<< /Length %d /Filter /FlateDecode >>\nstream\n" % len(comp)).encode("ascii")
            + comp + b"\nendstream"] + extra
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


def px(buf, w, x, y):
    """RGBA bytes of device pixel (col x, row y)."""
    i = (y * w + x) * 4
    return buf[i:i + 4]


def ink(buf, w, x, y):
    """Ink coverage (0..255) of one pixel on an opaque white page."""
    return 255 - px(buf, w, x, y)[0]


def dot_pdf(ux, uy, lw, cap=1, color=None, gs=None, closed=False):
    """PDF operators for one zero-length subpath at user point (ux, uy)."""
    rgb = color if color is not None else (0.0, 0.0, 0.0)
    s = "%g w %d J %g %g %g RG" % (lw, cap, rgb[0], rgb[1], rgb[2])
    if gs is not None:
        s += " /GS%d gs" % gs
    if closed:
        s += " %g %g m h S\n" % (ux, uy)
    else:
        s += " %g %g m %g %g l S\n" % (ux, uy, ux, uy)
    return s


def mat_scale(a, b, c, d):
    """Line-width scale used by the stroker: mean axis length of the CTM."""
    return 0.5 * (math.hypot(a, b) + math.hypot(c, d))


def dot_model(w, h, cx, cy, rad, eff_a=1.0):
    """Expected ink coverage (0..255) per device pixel for a black round dot.

    cx, cy are device coordinates (y down) of the centre; rad is in pixels.
    Uses the analytic disc kernel cov = clamp(0.5 - (dist - rad), 0, 1) with
    straight-alpha normal blending of black over white.
    """
    out = {}
    x0 = max(0, int(math.floor(cx - rad - 1)))
    x1 = min(w, int(math.ceil(cx + rad + 1)))
    y0 = max(0, int(math.floor(cy - rad - 1)))
    y1 = min(h, int(math.ceil(cy + rad + 1)))
    for py in range(y0, y1):
        for pxx in range(x0, x1):
            dx = (pxx + 0.5) - cx
            dy = (py + 0.5) - cy
            sd = math.hypot(dx, dy) - rad
            cov = min(1.0, max(0.0, 0.5 - sd))
            if cov > 1e-6:
                out[(pxx, py)] = eff_a * cov
    return out


def support_box(cx, cy, rad):
    """Device rectangle guaranteed to contain every pixel of the kernel."""
    x0 = int(math.floor(cx - rad - 2))
    x1 = int(math.ceil(cx + rad + 2))
    y0 = int(math.floor(cy - rad - 2))
    y1 = int(math.ceil(cy + rad + 2))
    return x0, y0, x1, y1


def compare_dot(buf, w, h, cx, cy, rad, eff_a=1.0):
    """Return (worst pixel delta against model, stray-ink pixel count, model mass)."""
    model = dot_model(w, h, cx, cy, rad, eff_a)
    x0, y0, x1, y1 = support_box(cx, cy, rad)
    worst = 0
    for y in range(max(0, y0), min(h, y1)):
        for x in range(max(0, x0), min(w, x1)):
            want = round(255.0 * model.get((x, y), 0.0))
            worst = max(worst, abs(ink(buf, w, x, y) - want))
    stray = 0
    for y in range(max(0, y0), min(h, y1)):
        for x in range(max(0, x0), min(w, x1)):
            if ink(buf, w, x, y) > 0 and (x, y) not in model:
                stray += 1
    return worst, stray, sum(model.values())


def region_mass(buf, w, h, x0, y0, x1, y1):
    total = 0
    for y in range(max(0, y0), min(h, y1)):
        for x in range(max(0, x0), min(w, x1)):
            total += ink(buf, w, x, y)
    return total / 255.0


# ----------------------------------------------------------------------------
# Tests
# ----------------------------------------------------------------------------

def test_butt_square_paint_nothing(engine, rep):
    W = H = 160
    lws = [0.05, 0.4, 1.0, 6.0, 20.0]
    s = ""
    for cap in (0, 2):
        for i, lw in enumerate(lws):
            s += dot_pdf(20 + i * 28, 140 - cap * 6, lw, cap=cap)
            s += dot_pdf(20 + i * 28, 96 - cap * 6, lw, cap=cap, color=(0.8, 0.1, 0.1), gs=0)
        for i, lw in enumerate([0.2, 0.9, 6.0]):
            s += "%g w %d J 0 0 0 RG %g %g m h S\n" % (lw, cap, 30 + i * 40, 50 - cap * 14)
    pdf = make_pdf(s, W, H, extgstate=["<< /CA 0.5 >>"])
    views = engine.render(pdf, W, H, replays=1)
    for tag, buf in (("interp", views[0]), ("replay", views[1])):
        bad = [(x, y) for y in range(H) for x in range(W) if px(buf, W, x, y) != WHITE]
        rep.check(not bad, "butt/square zero-length paints nothing (%s)" % tag,
                  "%d non-white pixels, first %s" % (len(bad), bad[:4]))
    rep.check(views[0] == views[1], "butt/square interpreter == replay")


def test_round_disc_matches_model(engine, rep):
    W = H = 160
    dots = [(24.5, 122.0, 0.3, False), (48.0, 122.0, 0.7, False), (84.0, 122.0, 6.0, False),
            (24.5, 80.0, 0.3, True), (48.0, 80.0, 0.7, True), (84.0, 80.0, 6.0, True)]
    s = ""
    for (ux, uy, lw, closed) in dots:
        s += dot_pdf(ux, uy, lw, cap=1, closed=closed)
    pdf = make_pdf(s, W, H)
    views = engine.render(pdf, W, H, replays=1)
    rep.check(views[0] == views[1], "round dots interpreter == replay")
    for tag, buf in (("interp", views[0]), ("replay", views[1])):
        for (ux, uy, lw, closed) in dots:
            cx, cy, rad = ux, H - uy, 0.5 * lw
            worst, stray, mass = compare_dot(buf, W, H, cx, cy, rad)
            label = "%s lw=%g %s" % (tag, lw, "closed" if closed else "open")
            rep.check(worst <= 2, "round dot pixel model (%s)" % label, "worst delta %d" % worst)
            x0, y0, x1, y1 = support_box(cx, cy, rad)
            got = region_mass(buf, W, H, x0, y0, x1, y1)
            rep.check(abs(got - mass) <= 0.03 + 0.01 * mass, "round dot ink mass (%s)" % label,
                      "got %.3f px, model %.3f px" % (got, mass))
            rep.check(stray == 0, "round dot no stray ink (%s)" % label, "%d pixels" % stray)


def test_tiny_dot_batch(engine, rep):
    W, H = 220, 160
    # Device rows chosen to cross the 32-pixel batch band boundaries, with
    # runs of equal paint state to fill the queue and switches in alpha and
    # radius every few dots to force state flushes.
    gs_alpha = (0.5, 0.7, 1.0)  # /GS0 -> CA 0.5, /GS1 -> CA 0.7, /GS2 -> CA 1
    states = [(0.3, 2), (0.55, 0), (0.8, 1), (0.55, 2), (0.3, 1), (0.8, 0)]
    dots = []
    seq = ""
    k = 0
    for run in range(10):
        lw, gs = states[run % len(states)]
        count = 4 + (run % 5)
        for j in range(count):
            devx = 12.3 + (k * 37.7) % (W - 24)
            devy = 6.5 + ((k * 29.3 + run * 11.1) % (H - 13))
            seq += dot_pdf(devx, H - devy, lw, cap=1, gs=gs)
            dots.append((devx, devy, 0.5 * lw, gs_alpha[gs]))
            k += 1
    # Two overlapping dots of the same state: order matters and must survive
    # batching (the second composites over the first).
    seq += dot_pdf(150.2, H - 48.0, 0.8, cap=1, gs=1)
    seq += dot_pdf(150.45, H - 48.1, 0.8, cap=1, gs=1)
    dots += [(150.2, 48.0, 0.4, 0.7), (150.45, 48.1, 0.4, 0.7)]
    pdf = make_pdf(seq, W, H, extgstate=["<< /CA 0.5 >>", "<< /CA 0.7 >>", "<< /CA 1 >>"])

    views1 = engine.render(pdf, W, H, threads=1, replays=1)
    rep.check(views1[0] == views1[1], "batched tiny dots interpreter == replay")
    views8 = engine.render(pdf, W, H, threads=8, replays=1)
    rep.check(views8[0] == views1[0], "batched tiny dots 8 threads == 1 thread")
    rep.check(views8[1] == views1[1], "replayed tiny dots 8 threads == 1 thread")

    # Direct rasteriser reference: a transparent background with no opaque
    # page fill makes the surface not all-opaque, so queued dots are disabled
    # and every dot is composited immediately; alpha is the ink coverage.
    direct = engine.render(pdf, W, H, threads=1, bg=TRANSPARENT_WHITE, replays=1)
    rep.check(direct[0] == direct[1], "direct tiny dots interpreter == replay")
    buf_op = views1[0]
    buf_dr = direct[0]
    worst = 0
    for y in range(H):
        for x in range(W):
            worst = max(worst, abs(ink(buf_op, W, x, y) - px(buf_dr, W, x, y)[3]))
    rep.check(worst <= 2, "batched tiny dots match direct rasteriser (coverage)",
              "worst channel delta %d" % worst)

    # No ink where no dot can reach (catches stale band contents / leaks).
    cover = {}
    for (cx, cy, rad, a) in dots:
        for (x, y), cov in dot_model(W, H, cx, cy, rad, a).items():
            cover[(x, y)] = min(1.0, cover.get((x, y), 0.0) + cov)
    stray = 0
    for y in range(H):
        for x in range(W):
            if ink(buf_op, W, x, y) > 0 and (x, y) not in cover:
                stray += 1
    rep.check(stray == 0, "batched tiny dots leave no stray ink", "%d pixels" % stray)


# Each clip case supplies content and the visible dot centres in DEVICE
# coordinates (x right, y down).  All dots have lw 0.7 (radius 0.35 px).
def _clip_case(name, W, H):
    r = 0.35

    def P(dx, dy):
        return dx, H - dy  # device -> PDF user space (72 dpi, y up)

    def rect(x0, y0, x1, y1):
        # Clip rectangle given in device coordinates.
        return "%g %g %g %g re W n\n" % (x0, H - y1, x1 - x0, y1 - y0)

    s = ""
    if name == "before_clip":
        # Dot first, then a clip that excludes it: the dot must survive.
        s += dot_pdf(*P(20.5, 40.5), 0.7)
        s += rect(0, 0, 10, 10)
        visible = [(20.5, 40.5)]
    elif name == "inside_clip":
        # Active clip: the dot inside paints, the one outside must not.
        s += rect(0, 0, 60, 60)
        s += dot_pdf(*P(30.5, 30.5), 0.7)
        s += dot_pdf(*P(80.5, 80.5), 0.7)
        visible = [(30.5, 30.5)]
    elif name == "q_clip_release":
        # Dot queued under a clip, then Q drops the clip and another dot
        # paints outside the old region.
        s += "q " + rect(0, 0, 40, 40)
        s += dot_pdf(*P(10.5, 10.5), 0.7)
        s += dot_pdf(*P(60.5, 20.5), 0.7)
        s += "Q\n"
        s += dot_pdf(*P(70.5, 20.5), 0.7)
        visible = [(10.5, 10.5), (70.5, 20.5)]
    elif name == "nested_clip":
        s += "q " + rect(0, 0, 90, 90)
        s += dot_pdf(*P(45.5, 45.5), 0.7)
        s += "q " + rect(0, 0, 30, 30)
        s += dot_pdf(*P(15.5, 15.5), 0.7)
        s += dot_pdf(*P(70.5, 70.5), 0.7)
        s += "Q\n"
        s += dot_pdf(*P(70.5, 20.5), 0.7)
        s += "Q\n"
        s += dot_pdf(*P(100.5, 100.5), 0.7)
        visible = [(45.5, 45.5), (15.5, 15.5), (70.5, 20.5), (100.5, 100.5)]
    elif name == "clip_edit_owned":
        # First clip makes the mask owned; the second W n edits it in place
        # while a dot queued between the two clips still references it.
        s += rect(0, 0, 80, 80)
        s += dot_pdf(*P(50.5, 50.5), 0.7)
        s += rect(0, 0, 20, 20)
        s += dot_pdf(*P(50.5, 50.5), 0.7)
        s += dot_pdf(*P(10.5, 10.5), 0.7)
        visible = [(50.5, 50.5), (10.5, 10.5)]
    else:
        raise ValueError(name)
    return s, visible, r


CLIP_NAMES = ("before_clip", "inside_clip", "q_clip_release", "nested_clip", "clip_edit_owned")


def test_clip_flushing(engine, rep):
    W = H = 128
    for name in CLIP_NAMES:
        s, visible, r = _clip_case(name, W, H)
        pdf = make_pdf(s, W, H)
        views = engine.render(pdf, W, H, replays=1)
        rep.check(views[0] == views[1], "clip %s interpreter == replay" % name)
        for tag, buf in (("interp", views[0]), ("replay", views[1])):
            worst = 0
            stray = 0
            for (cx, cy) in visible:
                wdelta, st, _mass = compare_dot(buf, W, H, cx, cy, r)
                worst = max(worst, wdelta)
                stray += st
            # Pixels with ink that no visible dot can reach.
            all_nonwhite = [(x, y) for y in range(H) for x in range(W)
                            if px(buf, W, x, y) != WHITE]
            allowed = set()
            for (cx, cy) in visible:
                x0, y0, x1, y1 = support_box(cx, cy, r)
                for y in range(max(0, y0), min(H, y1)):
                    for x in range(max(0, x0), min(W, x1)):
                        allowed.add((x, y))
            outside = [p for p in all_nonwhite if p not in allowed]
            rep.check(not outside, "clip %s (%s): no dot outside the expected region" % (name, tag),
                      str(outside[:5]))
            rep.check(worst <= 2, "clip %s (%s): visible dots match model" % (name, tag),
                      "worst delta %d" % worst)
            rep.check(stray == 0, "clip %s (%s): no stray ink around visible dots" % (name, tag),
                      "%d pixels" % stray)


def test_nonuniform_transforms(engine, rep):
    W, H = 240, 164
    # (ctm a,b,c,d, lw): non-uniform scale, shear, anisotropic rotation, a
    # shrinking transform and a mirror-like scale.  Each (ctm, lw) pair paints
    # two dots 10 device pixels apart.  Above the queue threshold (radius >=
    # 0.5 px) the same dots are also painted as two subpaths of one stroke,
    # which takes the generic stroker; both must agree pixel for pixel.
    # Below the threshold the lone dot paints the true disc radius
    # 0.5 * lw * 0.5 * (|a,b| + |c,d|) at stroke alpha (the generic sub-pixel
    # thin-stroke rule is a separate long-standing approximation for strokes
    # thinner than one device pixel) and is checked against the model.
    combos = [
        ((3.0, 0.0, 0.0, 0.5), 0.8), ((3.0, 0.0, 0.0, 0.5), 0.4),
        ((0.5, 0.0, 0.0, 3.0), 0.8), ((0.5, 0.0, 0.0, 3.0), 0.4),
        ((1.0, 0.0, 0.4, 1.0), 1.2), ((1.0, 0.0, 0.4, 1.0), 0.6),
        ((0.8660254, 0.5, -0.25, 0.5), 1.6), ((0.8660254, 0.5, -0.25, 0.5), 0.9),
        ((5.0, 0.0, 0.0, 5.0), 0.3), ((5.0, 0.0, 0.0, 5.0), 0.12),
        ((0.05, 0.0, 0.0, 0.02), 40.0), ((0.05, 0.0, 0.0, 0.02), 8.0),
        ((2.0, 0.5, -0.5, 0.75), 0.9), ((2.0, 0.5, -0.5, 0.75), 0.4),
    ]
    s_fast = ""
    s_gen = ""
    dots = []          # (device cx, cy, rad, generic_comparable)
    for i, ((a, b, c, d), lw) in enumerate(combos):
        target_x = 26.0 + 46.0 * (i % 5)
        target_y = 26.0 + 46.0 * (i // 5)
        ux, uy = 10.0, 20.0
        # Choose e,f so the first dot lands on (target_x, target_y).
        e = target_x - (a * ux + c * uy)
        f = (H - target_y) - (b * ux + d * uy)
        dx = 10.0 / a if a != 0.0 else 0.0
        ux2 = ux + (10.0 / a)
        rad = 0.5 * lw * mat_scale(a, b, c, d)
        cy_a = H - (b * ux + d * uy + f)
        cy_b = H - (b * ux2 + d * uy + f)
        pa = (a * ux + c * uy + e, cy_a, rad)
        pb = (a * ux2 + c * uy + e, cy_b, rad)
        dots += [pa, pb]
        pre = "q %.8g %.8g %.8g %.8g %.8g %.8g cm\n%g w 1 J 0 0 0 RG " % (a, b, c, d, e, f, lw)
        s_fast += pre + "%g %g m %g %g l S\nQ\n" % (ux, uy, ux, uy)
        s_fast += pre + "%g %g m %g %g l S\nQ\n" % (ux2, uy, ux2, uy)
        if rad >= 0.5 - 1e-9:
            s_gen += pre + "%g %g m %g %g l %g %g m %g %g l S\nQ\n" % (
                ux, uy, ux, uy, ux2, uy, ux2, uy)
    # The generic-stroker page contains only the above-threshold dots, all at
    # the same device positions as in the fast page, so the two pages must
    # match byte for byte (clear both to white first).
    r_fast = engine.render(make_pdf(s_fast, W, H), W, H, threads=1, replays=1)
    r_gen = engine.render(make_pdf(s_gen, W, H), W, H, threads=4, replays=1)
    rep.check(r_fast[0] == r_fast[1], "non-uniform dots interpreter == replay")
    rep.check(r_gen[0] == r_gen[1], "generic stroker interpreter == replay")

    # Compare on the pixels of above-threshold dots only (page overlap is all
    # white otherwise; below-threshold dots are only on the fast page).
    worst = 0
    for y in range(H):
        for x in range(W):
            if ink(r_fast[0], W, x, y) == 0 and ink(r_gen[0], W, x, y) == 0:
                continue
            # Inside a below-threshold dot's support the generic page is white.
            near_fast_only = any(abs(x + 0.5 - cx) <= rad + 1.5 and abs(y + 0.5 - cy) <= rad + 1.5
                                 and rad < 0.5 - 1e-9 for (cx, cy, rad) in dots)
            if near_fast_only:
                continue
            pa = px(r_fast[0], W, x, y)
            pb = px(r_gen[0], W, x, y)
            worst = max(worst, max(abs(u - v) for u, v in zip(pa, pb)))
    rep.check(worst <= 1, "lone dot path == generic stroker above 0.5 px under non-uniform CTMs",
              "worst channel delta %d" % worst)

    for i, ((a, b, c, d), lw) in enumerate(combos):
        for which, (cx, cy, rad) in (("A", dots[2 * i]), ("B", dots[2 * i + 1])):
            tag = "dot"
            buf = r_fast[0]
            wdelta, stray, mass = compare_dot(buf, W, H, cx, cy, rad)
            x0, y0, x1, y1 = support_box(cx, cy, rad)
            got = region_mass(buf, W, H, x0, y0, x1, y1)
            label = "ctm=(%g %g %g %g) lw=%g rad=%.3f" % (a, b, c, d, lw, rad)
            rep.check(wdelta <= 2, "non-uniform pixel model (%s)" % label,
                      "worst delta %d" % wdelta)
            rep.check(abs(got - mass) <= 0.03 + 0.01 * mass,
                      "non-uniform ink mass (%s, %s)" % (label, which),
                      "got %.3f, model %.3f" % (got, mass))
            rep.check(stray == 0, "non-uniform no stray ink (%s, %s)" % (label, which),
                      "%d pixels" % stray)
            if rad >= 0.5 - 1e-9:
                # Generic stroker page: same model at the same device spot.
                wdelta_g, stray_g, _ = compare_dot(r_gen[0], W, H, cx, cy, rad)
                rep.check(wdelta_g <= 2, "non-uniform pixel model (generic, %s, %s)" % (label, which),
                          "worst delta %d" % wdelta_g)
                rep.check(stray_g == 0, "non-uniform no stray ink (generic, %s, %s)" % (label, which),
                          "%d pixels" % stray_g)


def main(argv):
    lib = argv[1] if len(argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        print("usage: python3 tests/zero_caps.py /path/to/libkret_pdf_engine.so", file=sys.stderr)
        return 2
    engine = Engine(lib)
    print("zero_caps: engine %s" % engine.version())
    rep = Report()
    test_butt_square_paint_nothing(engine, rep)
    test_round_disc_matches_model(engine, rep)
    test_tiny_dot_batch(engine, rep)
    test_clip_flushing(engine, rep)
    test_nonuniform_transforms(engine, rep)
    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    if rep.failed:
        for label, detail in rep.failures:
            print("  FAILED %s%s" % (label, (": " + detail) if detail else ""))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
