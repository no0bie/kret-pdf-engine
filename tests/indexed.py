#!/usr/bin/env python3
"""Generated-PDF integration tests for Indexed image palettes whose base colour
space is a Separation or DeviceN space.

Usage:
    python3 tests/indexed.py [/path/to/libkret_pdf_engine.so] [--save-dir DIR]
    KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/indexed.py

Each case writes a real single-page PDF from this file: the page MediaBox is
W x H, one image XObject fills it at 1:1 sample size, and rendering at 72 dpi
through bp_open_memory / bp_render_page must give W x H pixels.  For an Indexed
space the lookup bytes are not RGB or gray themselves when the base is
Separation or DeviceN: every palette entry is a tint vector that must pass
through the tint transform, then through the alternate space, before becoming
RGB.  That includes Type 2 exponential, Type 4 calculator and compressed Type 0
sampled tint transforms, one or several DeviceN colorants, RGB / gray / CMYK
alternates, compressed lookup streams, indirect objects and sub-byte indices.

Two references keep the expectations honest:

  * Python computes the expected RGB for every palette entry directly from the
    PDF formulas, and the engine must match it channel by channel.
  * Poppler renders the same generated PDF.  pdftocairo (Poppler's Cairo
    backend) is used because it preserves component values for generated
    images; pdftoppm's Splash colour management on some hosts remaps even a
    plain raw DeviceRGB image (255,0,0 arrives as 226,0,0), which is unrelated
    to palette interpretation.  For RGB and gray alternates Poppler and the
    engine are compared directly.  For CMYK alternates Poppler applies a
    display profile instead of the subtractive formula, so the case also
    writes a raw DeviceCMYK reference image of the post-transform palette and
    requires Poppler to render both PDFs alike, while the engine is checked
    against the analytical subtractive result.

Exit codes: 0 all checks passed, 1 a pixel check failed, 2 setup error.
"""
import argparse
import ctypes as C
import math
import os
import shutil
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

try:
    from PIL import Image
except Exception as exc:  # pragma: no cover - reported as a setup error in main
    Image = None
    PIL_ERROR = exc
else:
    PIL_ERROR = None

CHANNEL_TOL = 1       # 8-bit channel tolerance against analytical expectations
POPPLER_TOL = 1       # RGB/gray engine versus Poppler
CMYK_REF_TOL = 2      # Poppler indexed CMYK versus Poppler raw CMYK reference


# ---------------------------------------------------------------------------
# Engine and Poppler drivers
# ---------------------------------------------------------------------------

class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double),
                ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


def load_engine(path):
    lib_path = Path(path).resolve()
    if not lib_path.is_file():
        raise OSError("library not found: %s" % lib_path)
    lib = C.CDLL(str(lib_path))
    lib.bp_version.argtypes, lib.bp_version.restype = [], C.c_char_p
    lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.bp_open_memory.restype = C.c_void_p
    lib.bp_close.argtypes, lib.bp_close.restype = [C.c_void_p], None
    lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int,
                                   C.POINTER(RenderOpts), C.POINTER(C.c_uint8)]
    lib.bp_render_page.restype = C.c_int
    return lib


def engine_version(lib):
    try:
        return lib.bp_version().decode("utf-8", "replace")
    except Exception:
        return "unknown"


def engine_pixels(lib, pdf, w, h):
    err = C.create_string_buffer(512)
    doc = lib.bp_open_memory(pdf, len(pdf), err, len(err))
    if not doc:
        raise RuntimeError("bp_open_memory failed: %s" %
                           err.value.decode("utf-8", "replace").strip())
    try:
        opts = RenderOpts()
        opts.num_threads = 1
        opts.use_viewport = 0
        opts.vx0 = opts.vy0 = opts.vx1 = opts.vy1 = 0.0
        opts.bg_rgba = 0xFFFFFFFF
        opts.font_dir = None
        buf = (C.c_uint8 * (w * h * 4))()
        rc = int(lib.bp_render_page(doc, 0, w, h, C.byref(opts), buf))
        if rc != 0:
            raise RuntimeError("bp_render_page(%dx%d) returned %d" % (w, h, rc))
        raw = bytes(buf)
    finally:
        lib.bp_close(doc)
    return [(raw[i], raw[i + 1], raw[i + 2]) for i in range(0, len(raw), 4)]


def poppler_pixels(pdf, w, h, save_path=None):
    with tempfile.TemporaryDirectory(prefix="indexed-poppler-") as td:
        pdf_path = os.path.join(td, "in.pdf")
        out_prefix = os.path.join(td, "out")
        with open(pdf_path, "wb") as fh:
            fh.write(pdf)
        proc = subprocess.run(["pdftocairo", "-png", "-r", "72", "-singlefile",
                               pdf_path, out_prefix],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if proc.returncode != 0:
            raise RuntimeError("pdftocairo failed: %s" %
                               proc.stderr.decode("utf-8", "replace").strip())
        png_path = out_prefix + ".png"
        if not os.path.isfile(png_path):
            raise RuntimeError("pdftocairo produced no PNG")
        if save_path:
            shutil.copyfile(png_path, save_path)
        with Image.open(png_path) as im:
            rgb = im.convert("RGB")
            if rgb.size != (w, h):
                raise RuntimeError("Poppler returned %dx%d, expected %dx%d" %
                                   (rgb.size[0], rgb.size[1], w, h))
            raw = rgb.tobytes()
    return [(raw[i], raw[i + 1], raw[i + 2]) for i in range(0, len(raw), 3)]


# ---------------------------------------------------------------------------
# Minimal PDF writer and function builders
# ---------------------------------------------------------------------------

class PDF:
    def __init__(self):
        self.objs = [b""]

    def reserve(self):
        self.objs.append(b"")
        return len(self.objs) - 1

    def set(self, num, body):
        self.objs[num] = body if isinstance(body, bytes) else body.encode("latin-1")

    def add(self, body):
        self.objs.append(body if isinstance(body, bytes) else body.encode("latin-1"))
        return len(self.objs) - 1

    def add_stream(self, data, extra=""):
        raw = data if isinstance(data, bytes) else data.encode("latin-1")
        head = ("<< /Length %d %s >>\nstream\n" % (len(raw), extra.strip())).encode("latin-1")
        return self.add(head + raw + b"\nendstream")

    def build(self, root_id):
        out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
        offsets = [0] * len(self.objs)
        for num in range(1, len(self.objs)):
            offsets[num] = len(out)
            out += ("%d 0 obj\n" % num).encode("latin-1") + self.objs[num] + b"\nendobj\n"
        xref = len(out)
        out += ("xref\n0 %d\n" % len(self.objs)).encode("latin-1")
        out += b"0000000000 65535 f \n"
        for num in range(1, len(self.objs)):
            out += ("%010d 00000 n \n" % offsets[num]).encode("latin-1")
        out += ("trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n" %
                (len(self.objs), root_id, xref)).encode("latin-1")
        return bytes(out)


class Doc:
    """Single-page document with catalog, pages, page and content preallocated."""

    def __init__(self):
        self.pdf = PDF()
        self.cat = self.pdf.reserve()
        self.pages = self.pdf.reserve()
        self.page = self.pdf.reserve()
        self.content = self.pdf.reserve()

    def stream(self, data, extra=""):
        return self.pdf.add_stream(data, extra)

    def raw_image_pdf(self, w, h, color_space, data, bpc=8):
        img = self.stream(data, "/Subtype /Image /Width %d /Height %d "
                               "/ColorSpace %s /BitsPerComponent %d" %
                               (w, h, color_space, bpc))
        return self.finish(w, h, {"Im0": img},
                           "q %d 0 0 %d 0 0 cm /Im0 Do Q\n" % (w, h))

    def finish(self, w, h, xobjects, content):
        d = self.pdf
        body = content.encode("latin-1") if isinstance(content, str) else content
        d.set(self.content, b"<< /Length %d >>\nstream\n" % len(body) + body + b"\nendstream")
        d.set(self.cat, "<< /Type /Catalog /Pages %d 0 R >>" % self.pages)
        d.set(self.pages, "<< /Type /Pages /Kids [%d 0 R] /Count 1 >>" % self.page)
        refs = " ".join("/%s %d 0 R" % (name, num) for name, num in xobjects.items())
        d.set(self.page, "<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %g %g] "
                         "/Resources << /XObject << %s >> >> /Contents %d 0 R >>" %
                         (self.pages, w, h, refs, self.content))
        return d.build(self.cat)


def add_type2(doc, c0, c1, n=1.0):
    vals0 = " ".join("%g" % v for v in c0)
    vals1 = " ".join("%g" % v for v in c1)
    return doc.pdf.add("<< /FunctionType 2 /Domain [0 1] /C0 [%s] /C1 [%s] /N %g >>" %
                       (vals0, vals1, n))


def add_type4(doc, n_in, n_out, proc):
    domain = " ".join(["0 1"] * n_in)
    rng = " ".join(["0 1"] * n_out)
    return doc.stream(proc.encode("ascii"), "/FunctionType 4 /Domain [%s] /Range [%s]" %
                      (domain, rng))


def add_type0(doc, n_in, size, n_out, samples, flate=False):
    extra = ("/FunctionType 0 /Domain [%s] /Range [%s] /Size [%s] /BitsPerSample 8" %
             (" ".join(["0 1"] * n_in), " ".join(["0 1"] * n_out),
              " ".join(str(s) for s in size)))
    if flate:
        samples = zlib.compress(samples, 9)
        extra += " /Filter /FlateDecode"
    return doc.stream(samples, extra)


def hex_entry(values):
    return "".join("%02x" % v for v in values)


# ---------------------------------------------------------------------------
# Analytical RGB expectations
# ---------------------------------------------------------------------------

def q8(v):
    if not (v > 0.0):
        v = 0.0
    elif v > 1.0:
        v = 1.0
    return int(v * 255.0 + 0.5)


def cmyk_rgb(c, m, y, k):
    # Subtractive formula used by the engine for DeviceCMYK.
    return (q8((1.0 - c) * (1.0 - k)),
            q8((1.0 - m) * (1.0 - k)),
            q8((1.0 - y) * (1.0 - k)))


def interp3(a, b, t):
    return tuple(a[j] + t * (b[j] - a[j]) for j in range(len(a)))


# ---------------------------------------------------------------------------
# Generated fixtures
# ---------------------------------------------------------------------------

def case_plain_indexed_rgb():
    palette = [(0, 0, 0), (220, 30, 40), (40, 200, 90), (20, 80, 230),
               (250, 220, 30), (30, 210, 220), (200, 40, 210), (240, 240, 240)]
    doc = Doc()
    lut = "".join(hex_entry(c) for c in palette)
    cs = "[/Indexed /DeviceRGB 7 <%s>]" % lut
    pdf = doc.raw_image_pdf(8, 1, cs, bytes(range(8)))
    return dict(name="plain Indexed DeviceRGB regression", pdf=pdf, w=8, h=1,
                expected=palette, poppler="direct")


def case_separation_rgb_type2():
    tints = bytes([0, 32, 64, 96, 128, 160, 192, 255])
    doc = Doc()
    fn = add_type2(doc, (1, 1, 1), (1, 0, 0), 1.0)
    cs = "[/Indexed [/Separation /SpotRed /DeviceRGB %d 0 R] 7 <%s>]" % (fn, tints.hex())
    pdf = doc.raw_image_pdf(8, 1, cs, bytes(range(8)))
    expected = []
    for t in tints:
        x = t / 255.0
        r, g, b = interp3((1.0, 1.0, 1.0), (1.0, 0.0, 0.0), x)
        expected.append((q8(r), q8(g), q8(b)))
    return dict(name="Separation RGB alternate, Type 2 tint", pdf=pdf, w=8, h=1,
                expected=expected, poppler="direct")


def case_separation_gray_type2_gamma():
    tints = bytes([0, 32, 64, 96, 128, 160, 192, 255])
    doc = Doc()
    fn = add_type2(doc, (0.9,), (0.1,), 2.0)
    cs = "[/Indexed [/Separation /SpotGray /DeviceGray %d 0 R] 7 <%s>]" % (fn, tints.hex())
    pdf = doc.raw_image_pdf(8, 1, cs, bytes(range(8)))
    expected = []
    for t in tints:
        x = t / 255.0
        g = q8(0.9 + (x ** 2) * (0.1 - 0.9))
        expected.append((g, g, g))
    return dict(name="Separation gray alternate, Type 2 gamma", pdf=pdf, w=8, h=1,
                expected=expected, poppler="direct")


def case_separation_rgb_type0():
    tints = bytes([0, 32, 64, 96, 128, 160, 192, 255])
    cols = [(10, 20, 30), (200, 100, 50), (250, 240, 10)]
    samples = bytes(sum((tuple(c) for c in cols), ()))
    doc = Doc()
    fn = add_type0(doc, 1, [3], 3, samples, flate=True)
    cs = "[/Indexed [/Separation /SpotWarm /DeviceRGB %d 0 R] 7 <%s>]" % (fn, tints.hex())
    pdf = doc.raw_image_pdf(8, 1, cs, bytes(range(8)))
    expected = []
    for t in tints:
        e = (t / 255.0) * (len(cols) - 1)
        lo = min(int(math.floor(e)), len(cols) - 2)
        frac = e - lo
        rgb = interp3(cols[lo], cols[lo + 1], frac)
        expected.append(tuple(q8(v / 255.0) for v in rgb))
    return dict(name="Separation RGB alternate, compressed Type 0", pdf=pdf, w=8, h=1,
                expected=expected, poppler="direct")


def case_separation_cmyk_type2():
    tints = bytes([0, 32, 64, 96, 128, 160, 192, 255])
    c0, c1 = (0.0, 0.0, 0.0, 0.0), (1.0, 1.0, 0.0, 0.5)
    doc = Doc()
    fn = add_type2(doc, c0, c1, 1.0)
    cs = "[/Indexed [/Separation /SpotInk /DeviceCMYK %d 0 R] 7 <%s>]" % (fn, tints.hex())
    pdf = doc.raw_image_pdf(8, 1, cs, bytes(range(8)))
    expected, ref_data = [], bytearray()
    for t in tints:
        vals = interp3(c0, c1, t / 255.0)
        expected.append(cmyk_rgb(*vals))
        ref_data += bytes(q8(v) for v in vals)
    ref_doc = Doc()
    ref_pdf = ref_doc.raw_image_pdf(8, 1, "/DeviceCMYK", bytes(ref_data))
    return dict(name="Separation CMYK alternate, Type 2 tint", pdf=pdf, w=8, h=1,
                expected=expected, poppler="raw-cmyk", ref_pdf=ref_pdf)


DEVI_N_PAIRS = [(0, 0), (64, 0), (128, 0), (255, 0),
                (0, 64), (0, 128), (0, 255), (128, 128)]
DEVI_N_LUT = "".join(hex_entry(p) for p in DEVI_N_PAIRS)


def case_devicen_two_rgb_type0():
    # Sample order is input0 fastest: corners (x0,x1) are 00, 10, 01, 11 and
    # the alternate RGB is (x0, 0, x1), bilinearly interpolated.
    samples = bytes([0, 0, 0, 255, 0, 0, 0, 0, 255, 255, 0, 255])
    doc = Doc()
    fn = add_type0(doc, 2, [2, 2], 3, samples, flate=True)
    cs = "[/Indexed [/DeviceN [/SpotA /SpotB] /DeviceRGB %d 0 R] 7 <%s>]" % (fn, DEVI_N_LUT)
    pdf = doc.raw_image_pdf(8, 1, cs, bytes(range(8)))
    expected = [(a, 0, b) for a, b in DEVI_N_PAIRS]
    return dict(name="DeviceN 2 colorants to RGB, compressed Type 0", pdf=pdf, w=8, h=1,
                expected=expected, poppler="direct")


def case_devicen_two_rgb_type4():
    doc = Doc()
    # Stack starts [a, b]; exch gives [b, a], then 0 completes RGB = (b, a, 0).
    fn = add_type4(doc, 2, 3, "{ exch 0 }")
    cs = "[/Indexed [/DeviceN [/SpotA /SpotB] /DeviceRGB %d 0 R] 7 <%s>]" % (fn, DEVI_N_LUT)
    pdf = doc.raw_image_pdf(8, 1, cs, bytes(range(8)))
    expected = [(b, a, 0) for a, b in DEVI_N_PAIRS]
    return dict(name="DeviceN 2 colorants to RGB, Type 4", pdf=pdf, w=8, h=1,
                expected=expected, poppler="direct")


def case_devicen_two_gray_type4():
    doc = Doc()
    fn = add_type4(doc, 2, 1, "{ add 0.5 mul }")
    cs = "[/Indexed [/DeviceN [/InkA /InkB] /DeviceGray %d 0 R] 7 <%s>]" % (fn, DEVI_N_LUT)
    pdf = doc.raw_image_pdf(8, 1, cs, bytes(range(8)))
    expected = []
    for a, b in DEVI_N_PAIRS:
        g = q8((a + b) / 510.0)
        expected.append((g, g, g))
    return dict(name="DeviceN 2 colorants to gray, Type 4", pdf=pdf, w=8, h=1,
                expected=expected, poppler="direct")


def case_devicen_three_cmyk_type4():
    lookup = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0),
              (0, 255, 255), (255, 0, 255), (255, 255, 255), (32, 64, 96)]
    doc = Doc()
    # Inputs [a, b, c] pass through, then 0 supplies the K component.
    fn = add_type4(doc, 3, 4, "{ 0 }")
    lut = "".join(hex_entry(p) for p in lookup)
    cs = "[/Indexed [/DeviceN [/InkA /InkB /InkC] /DeviceCMYK %d 0 R] 7 <%s>]" % (fn, lut)
    pdf = doc.raw_image_pdf(8, 1, cs, bytes(range(8)))
    expected = [cmyk_rgb(a / 255.0, b / 255.0, c / 255.0, 0.0) for a, b, c in lookup]
    ref_data = b"".join(bytes((a, b, c, 0)) for a, b, c in lookup)
    ref_doc = Doc()
    ref_pdf = ref_doc.raw_image_pdf(8, 1, "/DeviceCMYK", ref_data)
    return dict(name="DeviceN 3 colorants to CMYK, Type 4", pdf=pdf, w=8, h=1,
                expected=expected, poppler="raw-cmyk", ref_pdf=ref_pdf)


def case_compressed_lookup_two_bit():
    doc = Doc()
    fn = add_type2(doc, (1, 1, 1), (1, 0, 0), 1.0)
    lut = bytes([0, 85, 170, 255])
    lut_obj = doc.stream(zlib.compress(lut, 9), "/Filter /FlateDecode")
    cs_obj = doc.pdf.add("[/Indexed [/Separation /Spot2Bit /DeviceRGB %d 0 R] 3 %d 0 R]" %
                         (fn, lut_obj))
    # Two 2-bit samples per row, high bits first: 0,1,2,3 then 3,2,1,0.
    data = bytes([0x1B, 0xE4])
    pdf = doc.raw_image_pdf(4, 2, "%d 0 R" % cs_obj, data, bpc=2)
    colors = [(255, q, q) for q in (255, 170, 85, 0)]
    expected = [colors[0], colors[1], colors[2], colors[3],
                colors[3], colors[2], colors[1], colors[0]]
    return dict(name="2-bit indices, Flate lookup, indirect ColorSpace", pdf=pdf,
                w=4, h=2, expected=expected, poppler="direct")


CASES = [
    case_plain_indexed_rgb,
    case_separation_rgb_type2,
    case_separation_gray_type2_gamma,
    case_separation_rgb_type0,
    case_separation_cmyk_type2,
    case_devicen_two_rgb_type0,
    case_devicen_two_rgb_type4,
    case_devicen_two_gray_type4,
    case_devicen_three_cmyk_type4,
    case_compressed_lookup_two_bit,
]


# ---------------------------------------------------------------------------
# Comparison and reporting
# ---------------------------------------------------------------------------

def compare(a, b):
    """Return (max channel difference, mean difference, first mismatch index)."""
    if len(a) != len(b):
        return 255, 255.0, 0
    worst = 0
    total = 0
    first = -1
    for i, (pa, pb) in enumerate(zip(a, b)):
        for x, y in zip(pa, pb):
            d = abs(x - y)
            total += d
            if d > worst:
                worst = d
            if d > 0 and first < 0:
                first = i
    mean = total / float(max(1, len(a) * 3))
    return worst, mean, first


def describe_fail(tag, maxdiff, first, got, want):
    detail = ""
    if first >= 0 and first < len(got) and first < len(want):
        detail = " pixel %d got %s want %s" % (first, got[first], want[first])
    return "%s max=%d%s" % (tag, maxdiff, detail)


def run_case(lib, builder, save_dir=None):
    case = builder()
    name, pdf, w, h = case["name"], case["pdf"], case["w"], case["h"]
    expected = case["expected"]
    if save_dir:
        os.makedirs(save_dir, exist_ok=True)
        stem = name.lower().replace(" ", "_").replace(",", "")
        with open(os.path.join(save_dir, stem + ".pdf"), "wb") as fh:
            fh.write(pdf)
        if case.get("ref_pdf"):
            with open(os.path.join(save_dir, stem + "_reference.pdf"), "wb") as fh:
                fh.write(case["ref_pdf"])

    engine = engine_pixels(lib, pdf, w, h)
    poppler = poppler_pixels(pdf, w, h)
    notes, ok = [], True

    e_max, _, e_first = compare(engine, expected)
    if e_max > CHANNEL_TOL:
        ok = False
        notes.append(describe_fail("engine-vs-expected", e_max, e_first, engine, expected))
    else:
        notes.append("engine-vs-expected max=%d" % e_max)

    if case["poppler"] == "direct":
        p_max, _, p_first = compare(poppler, engine)
        if p_max > POPPLER_TOL:
            ok = False
            notes.append(describe_fail("Poppler-vs-engine", p_max, p_first, poppler, engine))
        else:
            notes.append("Poppler-vs-engine max=%d" % p_max)
    else:
        ref = poppler_pixels(case["ref_pdf"], w, h)
        p_max, _, p_first = compare(poppler, ref)
        if p_max > CMYK_REF_TOL:
            ok = False
            notes.append(describe_fail("Poppler-indexed-vs-raw-CMYK", p_max, p_first, poppler, ref))
        else:
            notes.append("Poppler-indexed-vs-raw-CMYK max=%d" % p_max)

    print("%-4s %-52s %s" % ("ok" if ok else "FAIL", name, "  ".join(notes)))
    return ok


def main(argv=None):
    repo = Path(__file__).resolve().parent.parent
    default_lib = os.environ.get("KRET_PDF_LIB") or str(repo / "build" / "libkret_pdf_engine.so")
    ap = argparse.ArgumentParser(description="Indexed Separation/DeviceN palette tests")
    ap.add_argument("lib", nargs="?", default=default_lib,
                    help="path to libkret_pdf_engine.so (default: %(default)s)")
    ap.add_argument("--save-dir", help="write each generated PDF (and Poppler PNG) here")
    args = ap.parse_args(argv)

    if Image is None:
        print("indexed: setup error: Pillow is required to read Poppler PNG output: %s" % PIL_ERROR,
              file=sys.stderr)
        return 2
    if not shutil.which("pdftocairo"):
        print("indexed: setup error: pdftocairo (Poppler) is not installed", file=sys.stderr)
        return 2
    try:
        lib = load_engine(args.lib)
    except OSError as exc:
        print("indexed: setup error: %s" % exc, file=sys.stderr)
        return 2
    ver = subprocess.run(["pdftocairo", "-v"], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True)
    first_line = (ver.stdout or "").strip().splitlines()
    print("engine: %s (%s)" % (Path(args.lib).resolve(), engine_version(lib)))
    print("Poppler: %s" % (first_line[0] if first_line else "pdftocairo"))

    failed = 0
    for builder in CASES:
        try:
            if not run_case(lib, builder, args.save_dir):
                failed += 1
        except Exception as exc:
            print("FAIL %-52s error: %s" % (builder.__name__, exc))
            failed += 1
    if failed:
        print("%d of %d indexed palette checks failed" % (failed, len(CASES)))
        return 1
    print("all %d indexed palette checks passed" % len(CASES))
    return 0


if __name__ == "__main__":
    sys.exit(main())
