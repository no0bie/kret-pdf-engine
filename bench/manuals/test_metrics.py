#!/usr/bin/env python3
"""Tests for bench/manuals/metrics.py (independent Poppler reference metrics).

Run from the project root:

    python3 bench/manuals/test_metrics.py -v
    python3 -m unittest discover -s bench/manuals -p 'test_metrics.py' -v

Requirements:

* Pillow (always; every test is skipped with a clear message without it).
* Poppler ``pdftoppm`` / ``pdftotext`` on PATH for the integration tests
  (skipped when absent).
* Ghostscript ``gs`` to build the encrypted copy:no / copy:ok fixtures
  (that class is skipped when gs is absent or cannot produce the fixture).
* The external benchmark corpus for the Fluke 87V Ex page 10 and the real
  ABB ACS580 p392 / Xerox p123 / Axis P13 p12 false-positive regression tests
  (skipped when the PDF, or the sibling staged candidate renders, are not
  found; set BESTPDF_MANUAL_CORPUS_DIR to the corpus root explicitly).

Every test writes only inside its own temporary directory.
"""

from __future__ import annotations

import glob
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import metrics  # noqa: E402

try:
    from PIL import Image, ImageDraw, ImageFont
except Exception as exc:  # pragma: no cover - Pillow missing
    Image = ImageDraw = ImageFont = None
    _PIL_EXC = exc
else:
    _PIL_EXC = None

HAS_POPPLER = bool(shutil.which("pdftoppm") and shutil.which("pdftotext"))
HAS_GS = bool(shutil.which("gs"))

FLUKE_NAME = "fluke-87v-ex-users-manual.pdf"


def setUpModule():
    if Image is None:
        raise unittest.SkipTest("Pillow is not installed: %s" % (_PIL_EXC,))


def _needs_pillow(obj):
    return unittest.skipIf(Image is None, "Pillow is not installed")(obj)


# ---------------------------------------------------------------------------
# Fonts
# ---------------------------------------------------------------------------

_FONT_CANDIDATES = {
    "DejaVuSans": [
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    ],
    "DejaVuSerif": [
        "/usr/share/fonts/TTF/DejaVuSerif.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf",
    ],
    "LiberationSans": [
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
    ],
    "LiberationSerif": [
        "/usr/share/fonts/liberation/LiberationSerif-Regular.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf",
        "/usr/share/fonts/truetype/liberation2/LiberationSerif-Regular.ttf",
    ],
}


def _available_fonts():
    """Return {name: path} for the TrueType fonts installed on this machine."""
    found = {}
    for name, paths in _FONT_CANDIDATES.items():
        for path in paths:
            if os.path.isfile(path):
                found[name] = path
                break
    return found


# ---------------------------------------------------------------------------
# Synthetic PDF builder (plain xref table, stdlib only)
# ---------------------------------------------------------------------------

def _escape_pdf_text(text):
    return text.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")


def text_content(lines, font_size=12, x=72, y=720, leading=None):
    """Content stream drawing ``lines`` in Helvetica (``/F1``) top to bottom."""
    parts = [b"BT", b"/F1 %g Tf" % font_size, b"%g %g Td" % (x, y)]
    if lines:
        parts.append(b"%g TL" % (leading if leading is not None else font_size * 1.3))
        for index, line in enumerate(lines):
            data = _escape_pdf_text(line).encode("cp1252", errors="replace")
            parts.append(b"(" + data + b") Tj")
            if index != len(lines) - 1:
                parts.append(b"T*")
    parts.append(b"ET")
    return b"\n".join(parts)


def write_pdf(path, objects, root=1, trailer_extra=b""):
    """Serialise object bodies (1-based order) into a PDF with an xref table."""
    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = []
    for number, body in enumerate(objects, 1):
        offsets.append(len(out))
        out += b"%d 0 obj\n" % number + body + b"\nendobj\n"
    xref = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)
    for offset in offsets:
        out += b"%010d 00000 n \n" % offset
    out += b"trailer\n<< /Size %d /Root %d 0 R %s>>\nstartxref\n%d\n%%%%EOF\n" % (
        len(objects) + 1, root, trailer_extra, xref)
    with open(path, "wb") as fh:
        fh.write(bytes(out))
    return bytes(out)


def build_pdf(path, pages, *, font="Helvetica"):
    """Write a minimal PDF and return its bytes.

    Each page spec is a dict with optional keys: ``size`` ((w, h) in points,
    default Letter 612x792), ``crop`` ([x0, y0, x1, y1] CropBox), ``rotate``
    (degrees), ``text`` (list of str, drawn in Helvetica), ``font_size``,
    ``lines`` as ``[(text, font_size, y)]`` for mixed sizes, or ``content``
    (raw content-stream bytes, overrides the text keys).  ``text=None`` gives
    an empty content stream (blank page).
    """
    page_ids = [4 + 2 * i for i in range(len(pages))]
    content_ids = [5 + 2 * i for i in range(len(pages))]
    objects = [None, None]
    objects.append(b"<< /Type /Font /Subtype /Type1 /BaseFont /%s /Encoding /WinAnsiEncoding >>"
                   % font.encode("ascii"))
    for spec, pid, cid in zip(pages, page_ids, content_ids):
        w, h = spec.get("size", (612, 792))
        entries = [b"/Type /Page", b"/Parent 2 0 R", b"/MediaBox [0 0 %g %g]" % (w, h)]
        crop = spec.get("crop")
        if crop is not None:
            entries.append(b"/CropBox [%g %g %g %g]" % tuple(crop))
        rotate = int(spec.get("rotate", 0))
        if rotate:
            entries.append(b"/Rotate %d" % rotate)
        entries.append(b"/Resources << /Font << /F1 3 0 R >> >>")
        entries.append(b"/Contents %d 0 R" % cid)
        objects.append(b"<< " + b" ".join(entries) + b" >>")
        content = spec.get("content")
        if content is None:
            if "lines" in spec:
                size = 12
                chunks = []
                for text, line_size, y in spec["lines"]:
                    chunks.append(text_content([text], font_size=line_size, x=48, y=y, leading=line_size * 1.2))
                content = b"\n".join(chunks)
            else:
                size = spec.get("font_size", 12)
                content = text_content(spec.get("text") or [], font_size=size)
        objects.append(b"<< /Length %d >>\nstream\n" % len(content) + content + b"\nendstream")
    kids = b" ".join(b"%d 0 R" % i for i in page_ids)
    objects[0] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objects[1] = b"<< /Type /Pages /Kids [" + kids + b"] /Count %d >>" % len(page_ids)
    return write_pdf(path, objects)


# ---------------------------------------------------------------------------
# Poppler helpers for tests
# ---------------------------------------------------------------------------

def pdftoppm(pdf, page, base, *, cropbox=True, long_edge=1200):
    """Render one page with Poppler; returns the PNG path ``base + '.png'``."""
    cmd = ["pdftoppm", "-f", str(page), "-l", str(page), "-singlefile"]
    if cropbox:
        cmd.append("-cropbox")
    cmd += ["-scale-to", str(long_edge), "-png", str(pdf), str(base)]
    subprocess.run(cmd, check=True, timeout=120, capture_output=True)
    return str(base) + ".png"


def pdftotext(pdf, page, out_txt):
    """Extract one page's text with Poppler; returns the TXT path."""
    subprocess.run(
        ["pdftotext", "-f", str(page), "-l", str(page), "-enc", "UTF-8", str(pdf), str(out_txt)],
        check=True, timeout=120, capture_output=True,
    )
    return str(out_txt)


def _clean_env():
    env = os.environ.copy()
    for key in ("SOURCE_DATE_EPOCH",):
        env.pop(key, None)
    return env


# ---------------------------------------------------------------------------
# Pillow helpers for tests
# ---------------------------------------------------------------------------

def white(size=(300, 400)):
    return Image.new("L", size, 255)


def draw_hollow_rect(img, box, fill=0, width=1):
    ImageDraw.Draw(img).rectangle(box, outline=fill, width=width)
    return img


def draw_tofu(img, x, y, w, h, stroke=1, fill=0, inner=255):
    """Draw a crisp hollow box whose outer bounds are (x, y)-(x+w-1, y+h-1)."""
    d = ImageDraw.Draw(img)
    d.rectangle([x, y, x + w - 1, y + h - 1], fill=fill)
    if stroke:
        d.rectangle([x + stroke, y + stroke, x + w - 1 - stroke, y + h - 1 - stroke], fill=inner)
    return img


def render_glyph(font_path, size, ch, canvas=(500, 700), origin=(60, 80)):
    img = Image.new("L", canvas, 255)
    font = ImageFont.truetype(font_path, size)
    ImageDraw.Draw(img).text(origin, ch, font=font, fill=0)
    return img


# ===========================================================================
# Normalisation
# ===========================================================================

class NormalizeTextTests(unittest.TestCase):

    def test_nfkc_ligatures_and_compatibility_forms(self):
        self.assertEqual(metrics.normalize_text("ﬁle"), "file")
        self.assertEqual(metrics.normalize_text("ﬂow ﬀ"), "flow ff")
        self.assertEqual(metrics.normalize_text("x² + y³"), "x2 + y3")
        # Full-width letters and digits fold to ASCII.
        self.assertEqual(metrics.normalize_text("ＡＢＣ１２３"), "ABC123")
        # Roman numeral compatibility character folds to IV.
        self.assertEqual(metrics.normalize_text("Ⅳ"), "IV")

    def test_invisible_characters_are_removed_not_turned_into_spaces(self):
        self.assertEqual(metrics.normalize_text("cal\u00adibrate"), "calibrate")  # soft hyphen
        self.assertEqual(metrics.normalize_text("a\u200bb\u200cc\u200dd\u2060e"), "abcde")
        self.assertEqual(metrics.normalize_text("\ufeffhello\ufeff"), "hello")
        self.assertEqual(metrics.normalize_text("re\u00adsis\u00adtor"), "resistor")

    def test_whitespace_runs_collapse_and_strip(self):
        text = "  alpha \n\t beta\r\n\r\n gamma \u00a0 delta \u2003 epsilon \u2028 zeta \u2029 "
        self.assertEqual(metrics.normalize_text(text), "alpha beta gamma delta epsilon zeta")
        self.assertEqual(metrics.normalize_text("\n\n\t  "), "")
        self.assertEqual(metrics.normalize_text(""), "")

    def test_control_and_format_characters_become_spaces(self):
        self.assertEqual(metrics.normalize_text("a\x00b\x07c"), "a b c")
        self.assertEqual(metrics.normalize_text("word\u200ejoin\u200f"), "word join")

    def test_composed_and_decomposed_accents_match(self):
        self.assertEqual(metrics.normalize_text("medici\u00f3n"), metrics.normalize_text("medicio\u0301n"))
        self.assertEqual(metrics.normalize_text("medición"), "medición")

    def test_printable_characters_survive(self):
        sample = "Ünïcödé ½ ° ± × ÷ µ € £ ¥ «» ¡¿ © ® ™ – — …"
        norm = metrics.normalize_text(sample)
        for ch in ("Ü", "€", "£", "±", "®"):
            self.assertIn(ch, norm)
        # ™ is a compatibility character: NFKC turns it into the letters TM.
        self.assertIn("TM", norm)
        # Micro sign (U+00B5) is the one NFKC compatibility mapping in the
        # sample: it becomes Greek small letter mu (U+03BC).
        self.assertIn("\u03bc", norm)
        self.assertNotIn("\u00b5", norm)
        self.assertEqual(metrics.normalize_text("5\u00a0\u00b5m"), "5 \u03bcm")
        # Em dash survives NFKC as itself; the ellipsis becomes three dots.
        self.assertIn("\u2014", norm)
        self.assertIn("...", norm)
        self.assertNotIn("\u2026", norm)

    def test_non_string_raises_type_error(self):
        for bad in (None, b"bytes", 123, ["a"]):
            with self.assertRaises(TypeError):
                metrics.normalize_text(bad)

    def test_idempotent(self):
        sample = "  ﬁle\u00adname\u200b  with\n\nspaces & ＡＢＣ  "
        once = metrics.normalize_text(sample)
        self.assertEqual(metrics.normalize_text(once), once)


# ===========================================================================
# Levenshtein distance and CER
# ===========================================================================

def _reference_levenshtein(a, b):
    """Straightforward O(n*m) DP used as the oracle for small inputs."""
    prev = list(range(len(b) + 1))
    for i, ca in enumerate(a, 1):
        cur = [i]
        for j, cb in enumerate(b, 1):
            cur.append(min(prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (ca != cb)))
        prev = cur
    return prev[-1]


class LevenshteinTests(unittest.TestCase):

    def test_known_values(self):
        self.assertEqual(metrics.levenshtein_distance("kitten", "sitting"), 3)
        self.assertEqual(metrics.levenshtein_distance("flaw", "lawn"), 2)
        self.assertEqual(metrics.levenshtein_distance("saturday", "sunday"), 3)
        self.assertEqual(metrics.levenshtein_distance("", ""), 0)
        self.assertEqual(metrics.levenshtein_distance("", "abc"), 3)
        self.assertEqual(metrics.levenshtein_distance("abc", ""), 3)
        self.assertEqual(metrics.levenshtein_distance("abc", "abc"), 0)
        self.assertEqual(metrics.levenshtein_distance("abc", "ab"), 1)
        self.assertEqual(metrics.levenshtein_distance("ab", "abc"), 1)

    def test_symmetric(self):
        self.assertEqual(
            metrics.levenshtein_distance("intention", "execution"),
            metrics.levenshtein_distance("execution", "intention"),
        )

    def test_unicode_characters_are_single_symbols(self):
        self.assertEqual(metrics.levenshtein_distance("medición", "medición"), 0)
        self.assertEqual(metrics.levenshtein_distance("medición", "medicion"), 1)
        # 字 is shared; only 漢/汉 differ, and each is one edit.
        self.assertEqual(metrics.levenshtein_distance("漢字", "汉字"), 1)
        self.assertEqual(metrics.levenshtein_distance("漢字", "汉字"), metrics.levenshtein_distance("汉字", "漢字"))

    def test_matches_dp_oracle_random(self):
        rng = random.Random(20261218)
        alphabet = "abcde"
        for _ in range(400):
            a = "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 25)))
            b = "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 25)))
            self.assertEqual(metrics.levenshtein_distance(a, b), _reference_levenshtein(a, b), (a, b))

    def test_matches_dp_oracle_longer_alphabet(self):
        rng = random.Random(7)
        alphabet = "abcdefghijklmnopqrstuvwxyz "
        for _ in range(60):
            a = "".join(rng.choice(alphabet) for _ in range(rng.randint(30, 90)))
            b = "".join(rng.choice(alphabet) for _ in range(rng.randint(30, 90)))
            self.assertEqual(metrics.levenshtein_distance(a, b), _reference_levenshtein(a, b))

    def test_bit_parallel_edge_lengths(self):
        # Pattern lengths around machine-word multiples exercise the shift masks.
        for n in (1, 2, 7, 8, 31, 32, 33, 63, 64, 65, 127, 128, 129):
            a = "a" * n
            b = "a" * (n - 1) + "b" if n > 1 else "b"
            self.assertEqual(metrics.levenshtein_distance(a, b), 1 if n > 1 else 1)
            self.assertEqual(metrics.levenshtein_distance(a, a), 0)
            self.assertEqual(metrics.levenshtein_distance(a, "b" * n), n)

    def test_long_strings_are_practical(self):
        rng = random.Random(3)
        alphabet = "abcdefghij "
        a = "".join(rng.choice(alphabet) for _ in range(6000))
        b = "".join(rng.choice(alphabet) for _ in range(6000))
        t0 = time.perf_counter()
        d = metrics.levenshtein_distance(a, b)
        elapsed = time.perf_counter() - t0
        self.assertIsInstance(d, int)
        self.assertTrue(0 <= d <= 6000)
        self.assertLess(elapsed, 15.0)
        # Equal long strings short-circuit.
        t0 = time.perf_counter()
        self.assertEqual(metrics.levenshtein_distance("x" * 300000, "x" * 300000), 0)
        self.assertLess(time.perf_counter() - t0, 1.0)


class CerTests(unittest.TestCase):

    def test_fraction_values(self):
        self.assertEqual(metrics.character_error_rate("hello world", "hello world"), 0.0)
        self.assertAlmostEqual(metrics.character_error_rate("abcd", "abxd"), 0.25)
        self.assertAlmostEqual(metrics.character_error_rate("abcd", ""), 1.0)
        # Insertions can push CER above 1.0: candidate added 8 chars to a 4-char ref.
        self.assertAlmostEqual(metrics.character_error_rate("abcd", "abcd" + "xxxxxxxx"), 2.0)
        self.assertIsInstance(metrics.character_error_rate("abcd", "abxd"), float)

    def test_normalisation_is_applied_to_both_sides(self):
        self.assertEqual(metrics.character_error_rate("ﬁle  name", "file name"), 0.0)
        self.assertEqual(metrics.character_error_rate("ＡＢＣ\n１２３", "ABC 123"), 0.0)
        self.assertEqual(metrics.character_error_rate("cal\u00adibrate", "calibrate"), 0.0)
        self.assertEqual(metrics.character_error_rate("resistor\nvalue", "resistor value"), 0.0)

    def test_empty_reference(self):
        self.assertEqual(metrics.character_error_rate("", ""), 0.0)
        self.assertEqual(metrics.character_error_rate(" \n\t\f ", ""), 0.0)
        self.assertEqual(metrics.character_error_rate("", "abc"), 1.0)
        self.assertEqual(metrics.character_error_rate("\f", "phantom"), 1.0)

    def test_max_chars_caps_the_distance(self):
        ref = "ab" * 50_000          # 100 000 chars
        cand = "ba" * 50_000
        t0 = time.perf_counter()
        cer_capped = metrics.character_error_rate(ref, cand, max_chars=500)
        elapsed = time.perf_counter() - t0
        self.assertLess(elapsed, 5.0)
        self.assertEqual(cer_capped, metrics.character_error_rate("ab" * 250, "ba" * 250))
        self.assertGreater(cer_capped, 0.0)

    def test_default_cap_is_bounded(self):
        ref = "a" * (metrics.MAX_CER_CHARS + 5000)
        cand = "a" * metrics.MAX_CER_CHARS + "b" * 5000
        t0 = time.perf_counter()
        # Only the first MAX_CER_CHARS characters of each text count.
        self.assertEqual(metrics.character_error_rate(ref, cand), 0.0)
        self.assertLess(time.perf_counter() - t0, 10.0)

    def test_invalid_max_chars(self):
        for bad in (0, -5, 1.5, True, "10"):
            with self.assertRaises(ValueError):
                metrics.character_error_rate("a", "b", max_chars=bad)

    def test_cer_details_and_helper(self):
        details = metrics._cer_details("abcdef", "abXdef")
        self.assertEqual(details, {
            "cer": 1 / 6, "edit_distance": 1, "ref_chars": 6, "cand_chars": 6, "truncated": False,
        })
        for name in metrics.__all__:
            self.assertTrue(hasattr(metrics, name), name)
        self.assertIn("character_error_rate", metrics.__all__)


# ===========================================================================
# MAE
# ===========================================================================

class MaeTests(unittest.TestCase):

    def test_identical_images(self):
        img = Image.new("L", (64, 48), 200)
        self.assertEqual(metrics.mean_absolute_error(img, img), 0.0)

    def test_extremes(self):
        black = Image.new("L", (20, 10), 0)
        white_img = Image.new("L", (20, 10), 255)
        self.assertEqual(metrics.mean_absolute_error(black, white_img), 255.0)
        self.assertEqual(metrics.mean_absolute_error(white_img, black), 255.0)
        half = Image.new("L", (20, 10), 128)
        self.assertEqual(metrics.mean_absolute_error(black, half), 128.0)

    def test_known_mean(self):
        ref = Image.new("L", (4, 2), 0)
        cand = Image.new("L", (4, 2), 0)
        cand.putpixel((0, 0), 100)
        cand.putpixel((1, 0), 30)
        # Differences: 100 + 30 = 130 over 8 pixels.
        self.assertEqual(metrics.mean_absolute_error(ref, cand), 16.25)

    def test_range_and_type(self):
        rng = random.Random(11)
        a = Image.frombytes("L", (40, 30), bytes(rng.randrange(256) for _ in range(40 * 30)))
        b = Image.frombytes("L", (40, 30), bytes(rng.randrange(256) for _ in range(40 * 30)))
        value = metrics.mean_absolute_error(a, b)
        self.assertIsInstance(value, float)
        self.assertGreaterEqual(value, 0.0)
        self.assertLessEqual(value, 255.0)

    def test_rgb_and_rgba_inputs(self):
        red = Image.new("RGB", (10, 10), (255, 0, 0))
        green = Image.new("RGB", (10, 10), (0, 255, 0))
        # L of pure red (Pillow ITU-R 601-2: 0.299*255 = 76) vs green (150).
        self.assertEqual(metrics.mean_absolute_error(red, green), abs(76 - 150))

    def test_transparent_pixels_are_flattened_onto_white(self):
        clear = Image.new("RGBA", (10, 10), (0, 0, 0, 0))
        white_img = Image.new("L", (10, 10), 255)
        black = Image.new("RGBA", (10, 10), (0, 0, 0, 255))
        # Fully transparent black is blank paper, not ink.
        self.assertEqual(metrics.mean_absolute_error(white_img, clear), 0.0)
        self.assertEqual(metrics.mean_absolute_error(clear, white_img), 0.0)
        self.assertEqual(metrics.mean_absolute_error(clear, black), 255.0)
        # Half-transparent black over white is mid gray.
        half = Image.new("RGBA", (10, 10), (0, 0, 0, 128))
        value = metrics.mean_absolute_error(white_img, half)
        self.assertAlmostEqual(value, 255 - round(255 * (127 / 255)), delta=1.0)

    def test_resizes_candidate_to_reference_frame(self):
        ref = Image.new("L", (100, 50), 255)
        cand = Image.new("L", (200, 100), 255)
        self.assertEqual(metrics.mean_absolute_error(ref, cand), 0.0)
        cand2 = Image.new("L", (50, 25), 0)
        self.assertEqual(metrics.mean_absolute_error(ref, cand2), 255.0)

    def test_non_image_raises_type_error(self):
        img = Image.new("L", (4, 4), 0)
        for bad in ("x", None, 42, [[0]]):
            with self.assertRaises(TypeError):
                metrics.mean_absolute_error(bad, img)
            with self.assertRaises(TypeError):
                metrics.mean_absolute_error(img, bad)


# ===========================================================================
# Visual tofu detection
# ===========================================================================

class TofuDetectorTests(unittest.TestCase):

    def test_detects_crisp_hollow_boxes(self):
        # On a 500x700 page the plausible box height is 8..56 px (up to 8 % of
        # the page height) and the width up to 75 px (15 %), so all of these
        # fit the glyph geometry; strokes go from hairline to heavy.
        for w, h, stroke in ((7, 10, 1), (10, 14, 1), (14, 22, 2), (26, 46, 3), (40, 50, 4)):
            img = white((500, 700))
            draw_tofu(img, 100, 100, w, h, stroke=stroke)
            res = metrics.detect_missing_glyph_boxes(img)
            self.assertEqual(res["count"], 1, (w, h, stroke, res))
            self.assertTrue(res["complete"])
            self.assertEqual(len(res["boxes"]), 1)
            x0, y0, x1, y1 = res["boxes"][0]
            self.assertEqual((x0, y0, x1, y1), (100, 100, 100 + w - 1, 100 + h - 1))
        # Too tall for a glyph on this page (70 px > 8 % of 700 px): ignored.
        huge = white((500, 700))
        draw_tofu(huge, 100, 100, 40, 70, stroke=4)
        self.assertEqual(metrics.detect_missing_glyph_boxes(huge)["count"], 0)

    def test_counts_every_box_on_a_page(self):
        img = white((848, 1200))
        positions = [(40, 60, 7, 11), (70, 61, 8, 12), (110, 62, 9, 13), (160, 60, 12, 18), (300, 400, 20, 34),
                     (500, 700, 30, 50), (100, 900, 10, 15)]
        for x, y, w, h in positions:
            draw_tofu(img, x, y, w, h)
        res = metrics.detect_missing_glyph_boxes(img)
        self.assertEqual(res["count"], len(positions))
        self.assertEqual(len(res["boxes"]), len(positions))
        # Boxes come in scan order; compare as a set of (x0, y0, x1, y1).
        self.assertEqual(sorted(tuple(b) for b in res["boxes"]),
                         sorted((x, y, x + w - 1, y + h - 1) for x, y, w, h in positions))

    def test_blank_and_noise_free_images_have_no_boxes(self):
        self.assertEqual(metrics.detect_missing_glyph_boxes(white((400, 600)))["count"], 0)
        black = Image.new("L", (400, 600), 0)
        self.assertEqual(metrics.detect_missing_glyph_boxes(black)["count"], 0)
        # A solid filled rectangle is not a hollow tofu box.
        solid = white((500, 700))
        ImageDraw.Draw(solid).rectangle([100, 100, 112, 124], fill=0)
        self.assertEqual(metrics.detect_missing_glyph_boxes(solid)["count"], 0)

    def test_single_strokes_and_lines_are_not_boxes(self):
        img = white((500, 700))
        d = ImageDraw.Draw(img)
        d.line([(60, 60), (240, 60)], fill=0, width=2)          # horizontal rule
        d.line([(60, 100), (60, 260)], fill=0, width=2)        # vertical rule
        d.line([(80, 120), (200, 240)], fill=0, width=3)        # diagonal
        d.line([(300, 300), (300, 340)], fill=0, width=2)      # small | stroke
        res = metrics.detect_missing_glyph_boxes(img)
        self.assertEqual(res["count"], 0, res["boxes"])

    def test_open_brackets_and_corners_are_not_boxes(self):
        img = white((600, 800))
        d = ImageDraw.Draw(img)
        # '[' shape: vertical stroke with short top and bottom bars, open right.
        d.rectangle([80, 80, 92, 104], outline=0, width=1)
        d.rectangle([82, 82, 200, 102], fill=255)  # erase the right side -> '[' bracket
        # 'L' corner
        d.rectangle([300, 300, 312, 324], outline=0, width=1)
        d.rectangle([302, 302, 340, 322], fill=255)
        res = metrics.detect_missing_glyph_boxes(img)
        self.assertEqual(res["count"], 0, res["boxes"])

    def test_boxes_too_small_or_too_tall_are_ignored(self):
        small = white((600, 800))
        draw_tofu(small, 100, 100, 6, 7)       # height 7 px < min height 8
        self.assertEqual(metrics.detect_missing_glyph_boxes(small)["count"], 0)
        tall = white((600, 800))
        draw_tofu(tall, 100, 20, 30, 160)      # 160 px > 8 % of 800 = 64 px
        self.assertEqual(metrics.detect_missing_glyph_boxes(tall)["count"], 0)

    def test_min_height_and_threshold_arguments(self):
        img = white((600, 800))
        draw_tofu(img, 100, 100, 6, 7, stroke=1)
        self.assertEqual(metrics.detect_missing_glyph_boxes(img, min_height=3)["count"], 1)
        faint = white((600, 800))
        draw_tofu(faint, 100, 100, 10, 14, stroke=1, fill=240)   # gray 240 box
        self.assertEqual(metrics.detect_missing_glyph_boxes(faint, ink_threshold=160)["count"], 0)
        self.assertEqual(metrics.detect_missing_glyph_boxes(faint, ink_threshold=250)["count"], 1)

    def test_work_is_bounded_on_pathological_images(self):
        rng = random.Random(5)
        noise = Image.frombytes("L", (500, 500), bytes(rng.randrange(256) for _ in range(500 * 500)))
        t0 = time.perf_counter()
        res = metrics.detect_missing_glyph_boxes(noise, max_runs=20_000, max_boxes=5, ink_threshold=60)
        self.assertLess(time.perf_counter() - t0, 10.0)
        self.assertEqual(res["complete"], False)
        self.assertLessEqual(len(res["boxes"]), 5)
        self.assertIsInstance(res["count"], int)

    def test_reported_boxes_are_capped_but_count_is_complete(self):
        img = white((900, 1200))
        n = 0
        for row in range(4):
            for col in range(20):
                draw_tofu(img, 20 + col * 42, 20 + row * 130, 8, 12)
                n += 1
        res = metrics.detect_missing_glyph_boxes(img, max_boxes=10)
        self.assertTrue(res["complete"])
        self.assertEqual(res["count"], n)
        self.assertEqual(len(res["boxes"]), 10)

    def test_anti_aliased_tofu_like_poppler_is_detected(self):
        """A box whose strokes are gray (anti-aliased) still counts once."""
        img = Image.new("L", (600, 800), 255)
        px = img.load()
        # Draw a 8x13 stroke-like box with soft edges: core black, halo light gray.
        x0, y0, w, h = 100, 100, 8, 13
        for y in range(y0, y0 + h):
            for x in range(x0, x0 + w):
                px[x, y] = 120
        for y in range(y0 + 1, y0 + h - 1):
            for x in range(x0 + 1, x0 + w - 1):
                px[x, y] = 255
        res = metrics.detect_missing_glyph_boxes(img)
        self.assertEqual(res["count"], 1, res["boxes"])

    def test_rounded_rings_are_not_boxes(self):
        img = white((500, 700))
        d = ImageDraw.Draw(img)
        d.ellipse([100, 100, 180, 180], outline=0, width=3)       # ring
        res = metrics.detect_missing_glyph_boxes(img)
        self.assertEqual(res["count"], 0, res["boxes"])

    def test_invalid_image_raises_type_error(self):
        with self.assertRaises(TypeError):
            metrics.detect_missing_glyph_boxes("not an image")

    def test_tiny_image(self):
        self.assertEqual(metrics.detect_missing_glyph_boxes(Image.new("L", (2, 2), 0)),
                         {"count": 0, "boxes": [], "complete": True})

    def test_rgb_image_input(self):
        img = Image.new("RGB", (500, 700), (255, 255, 255))
        draw_tofu(img, 100, 100, 8, 12, fill=(0, 0, 0), inner=(255, 255, 255))
        res = metrics.detect_missing_glyph_boxes(img)
        self.assertEqual(res["count"], 1)

    def test_tofu_boxes_render(self):
        # Doc sanity: the helper really draws a hollow rectangle.
        img = white((120, 120))
        draw_tofu(img, 10, 10, 9, 14)
        px = img.load()
        self.assertEqual(px[10, 10], 0)
        self.assertEqual(px[18, 10], 0)
        self.assertEqual(px[10, 23], 0)
        self.assertEqual(px[14, 17], 255)


class TofuReferenceCorrelationTests(unittest.TestCase):
    """Matching candidate tofu boxes to hollow boxes in the same page region."""

    def test_identical_box_in_reference_is_discounted(self):
        only, correlated = metrics._correlate_tofu_boxes(
            [[100, 100, 108, 112]], [[100, 100, 108, 112]], (848, 1200), (848, 1200))
        self.assertEqual(correlated, 1)
        self.assertEqual(only, [])

    def test_candidate_only_box_is_kept(self):
        only, correlated = metrics._correlate_tofu_boxes(
            [[100, 100, 108, 112]], [[400, 500, 408, 512]], (848, 1200), (848, 1200))
        self.assertEqual(correlated, 0)
        self.assertEqual(only, [[100, 100, 108, 112]])

    def test_one_pixel_rounding_and_render_scale_are_tolerated(self):
        # Candidate 847x1200 maps into the 848x1200 Poppler frame; a one-pixel
        # width difference in the box is still the same page rectangle.
        only, correlated = metrics._correlate_tofu_boxes(
            [[100, 100, 108, 112]], [[100, 100, 109, 112]], (847, 1200), (848, 1200))
        self.assertEqual(correlated, 1, only)
        self.assertEqual(only, [])
        # A uniformly smaller candidate render maps the same box upwards.
        only, correlated = metrics._correlate_tofu_boxes(
            [[50, 50, 54, 56]], [[100, 100, 108, 112]], (424, 600), (848, 1200))
        self.assertEqual(correlated, 1, only)
        self.assertEqual(only, [])

    def test_small_vertical_shift_still_matches_but_far_box_does_not(self):
        only, correlated = metrics._correlate_tofu_boxes(
            [[100, 102, 108, 114]], [[100, 100, 108, 112]], (848, 1200), (848, 1200))
        self.assertEqual(correlated, 1, only)
        only, correlated = metrics._correlate_tofu_boxes(
            [[100, 104, 108, 116]], [[100, 100, 108, 112]], (848, 1200), (848, 1200))
        self.assertEqual(correlated, 0, only)
        self.assertEqual(only, [[100, 104, 108, 116]])

    def test_matching_is_one_to_one_and_does_not_double_count(self):
        cand_boxes = [[100, 100, 108, 112], [102, 100, 110, 112], [300, 300, 308, 312]]
        ref_boxes = [[100, 100, 108, 112]]
        only, correlated = metrics._correlate_tofu_boxes(cand_boxes, ref_boxes, (848, 1200), (848, 1200))
        self.assertEqual(correlated, 1)
        self.assertEqual(len(only), 2)
        self.assertIn([300, 300, 308, 312], only)

    def test_small_box_inside_a_large_unrelated_rectangle_is_not_matched(self):
        # Same centre, but the candidate box occupies only a tiny fraction of
        # the reference rectangle, so it cannot be the same hollow box.
        only, correlated = metrics._correlate_tofu_boxes(
            [[100, 100, 108, 112]], [[80, 80, 128, 140]], (848, 1200), (848, 1200))
        self.assertEqual(correlated, 0)
        self.assertEqual(only, [[100, 100, 108, 112]])

    def test_empty_inputs_are_handled(self):
        self.assertEqual(metrics._correlate_tofu_boxes([], [], (10, 10), (10, 10)), ([], 0))
        box = [1, 2, 9, 14]
        self.assertEqual(metrics._correlate_tofu_boxes([box], [], (10, 10), (10, 10)), ([box], 0))
        self.assertEqual(metrics._correlate_tofu_boxes([box], [box], (0, 0), (10, 10)), ([box], 0))


@_needs_pillow
class TofuDetectorFontTests(unittest.TestCase):
    """Real rasterised glyphs must not be mistaken for missing-glyph boxes."""

    @classmethod
    def setUpClass(cls):
        cls.fonts = _available_fonts()
        if not cls.fonts:
            raise unittest.SkipTest("no DejaVu/Liberation TrueType fonts installed")

    def test_digits_letters_and_punctuation_produce_no_boxes(self):
        chars = (
            "0123456789"
            "OoDQCGU%&@B8#§"
            ".:,;!'\"()[]{}<>+=*-_/\\|~^?`"
            "áéíñüçÁÉÍÑÜÇßøæ"
        )
        sizes = (8, 10, 12, 14, 18, 24)
        failures = []
        for name, path in sorted(self.fonts.items()):
            for size in sizes:
                for ch in chars:
                    img = render_glyph(path, size, ch)
                    res = metrics.detect_missing_glyph_boxes(img)
                    if res["count"]:
                        failures.append((name, size, ch, res["boxes"]))
        self.assertEqual(failures, [], "false tofu boxes on real glyphs: %r" % (failures[:10],))

    def test_words_and_bullet_lists_produce_no_boxes(self):
        lines = [
            "• General Safety Information",
            "The Meter complies with: EN61010-1:2001, ANSI/ISA S82.01-2004",
            "Voltage accuracy: ±(0.05 % + 1); 00.00 Ω 1000 V CAT IV",
            "100 mA ~ 600 V  800 mW  (o)  [O]  {0}",
        ]
        failures = []
        for name, path in sorted(self.fonts.items()):
            for size in (8, 9, 10, 11, 12, 14, 18):
                canvas = Image.new("L", (848, 1200), 255)
                font = ImageFont.truetype(path, size)
                d = ImageDraw.Draw(canvas)
                y = 40
                for line in lines:
                    d.text((40, y), line, font=font, fill=0)
                    y += int(size * 1.6) + 4
                res = metrics.detect_missing_glyph_boxes(canvas)
                if res["count"]:
                    failures.append((name, size, res["boxes"][:3]))
        self.assertEqual(failures, [], "false tofu boxes on text lines: %r" % (failures[:6],))

    def test_hollow_box_among_real_text_is_still_counted(self):
        name, path = sorted(self.fonts.items())[0]
        canvas = Image.new("L", (848, 1200), 255)
        font = ImageFont.truetype(path, 12)
        ImageDraw.Draw(canvas).text((40, 40), "Fluke 87V Ex Users Manual", font=font, fill=0)
        draw_tofu(canvas, 120, 200, 8, 13)
        res = metrics.detect_missing_glyph_boxes(canvas)
        self.assertEqual(res["count"], 1, res["boxes"])
        self.assertEqual(res["boxes"][0], [120, 200, 127, 212])


# ===========================================================================
# PDF text permission
# ===========================================================================

def _fake_encrypted_pdf(tmpdir, name, enc_object=None, trailer=b"/Encrypt 5 0 R /ID [<00><00>]"):
    """Tiny PDF whose trailer points at object 5 (the encryption dictionary)."""
    path = os.path.join(tmpdir, name)
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [] /Count 0 >>",
        b"<< /Producer (test) >>",
        b"<< >>",  # object 4: placeholder
    ]
    if enc_object is not None:
        objects.append(enc_object)
    data = b"%PDF-1.4\n"
    offsets = []
    for number, body in enumerate(objects, 1):
        offsets.append(len(data))
        data += b"%d 0 obj\n" % number + body + b"\nendobj\n"
    xref = len(data)
    data += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)
    for off in offsets:
        data += b"%010d 00000 n \n" % off
    data += b"trailer\n<< /Size %d /Root 1 0 R %s >>\nstartxref\n%d\n%%%%EOF\n" % (
        len(objects) + 1, trailer, xref)
    with open(path, "wb") as fh:
        fh.write(data)
    return path


class PdfPermissionUnitTests(unittest.TestCase):

    def test_plain_pdf_is_permitted(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "plain.pdf")
            build_pdf(path, [{"text": ["hello"]}])
            permitted, reason = metrics.pdf_text_permission(path)
            self.assertIs(permitted, True)
            self.assertIn("not encrypted", reason)

    def test_indirect_encryption_dict_copy_bits(self):
        with tempfile.TemporaryDirectory() as tmp:
            # /P -4 has every permission bit set including copy (bit 5 = 16).
            allowed = _fake_encrypted_pdf(
                tmp, "allow.pdf",
                enc_object=b"<< /Filter /Standard /V 1 /R 2 /Length 40 /P -4 /O <00> /U <00> >>")
            permitted, reason = metrics.pdf_text_permission(allowed)
            self.assertIs(permitted, True)
            self.assertIn("allows copying", reason)
            # /P -3904 (0xFFFFF0C0): copy bit clear -> copying forbidden.
            denied = _fake_encrypted_pdf(
                tmp, "deny.pdf",
                enc_object=b"<< /Filter /Standard /V 1 /R 2 /Length 40 /P -3904 /O <00> /U <00> >>")
            permitted, reason = metrics.pdf_text_permission(denied)
            self.assertIs(permitted, False)
            self.assertIn("forbids copying", reason)
            # Unsigned 32-bit form of the same flags (4294963392 == -3904 mod 2**32).
            denied_u = _fake_encrypted_pdf(
                tmp, "deny_unsigned.pdf",
                enc_object=b"<< /Filter /Standard /P 4294963392 /O <00> /U <00> >>")
            self.assertIs(metrics.pdf_text_permission(denied_u)[0], False)

    def test_copy_bit_is_the_fifth_bit(self):
        with tempfile.TemporaryDirectory() as tmp:
            for flags, expected in ((-1, True), (-16, True), (-17, False), (-32, True),
                                    (-33, False), (0xF0, True), (0xE0, False), (0, False),
                                    (-44, True), (-3904, False)):
                path = _fake_encrypted_pdf(
                    tmp, "p%d.pdf" % (flags & 0xFFFF),
                    enc_object=b"<< /Filter /Standard /P %d /O <00> /U <00> >>" % flags)
                self.assertIs(metrics.pdf_text_permission(path)[0], bool(flags & 16), flags)

    def test_inline_encryption_dictionary(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = _fake_encrypted_pdf(
                tmp, "inline.pdf",
                trailer=b"/Encrypt << /Filter /Standard /V 1 /R 2 /P -3904 /O <00> /U <00> >>")
            self.assertIs(metrics.pdf_text_permission(path)[0], False)
            path_ok = _fake_encrypted_pdf(
                tmp, "inline_ok.pdf",
                trailer=b"/Encrypt << /Filter /Standard /V 1 /R 2 /P -4 /O <00> /U <00> >>")
            self.assertIs(metrics.pdf_text_permission(path_ok)[0], True)

    def test_string_bytes_are_not_mistaken_for_the_p_flag(self):
        with tempfile.TemporaryDirectory() as tmp:
            # The literal string of /O contains "/P 4" (before the real /P -3904)
            # and the /U string contains "/P -4": neither may be read as the key.
            path = _fake_encrypted_pdf(
                tmp, "tricky.pdf",
                enc_object=b"<< /Filter /Standard /O (xx/P 4yy) /U (zz/P -4) /P -3904 >>")
            self.assertIs(metrics.pdf_text_permission(path)[0], False)
            # A hex string /O containing the ASCII of "/P 4" must not leak either.
            path2 = _fake_encrypted_pdf(
                tmp, "tricky_hex.pdf",
                enc_object=b"<< /Filter /Standard /O <2F502034> /U <2F50202D34> /P -3904 >>")
            self.assertIs(metrics.pdf_text_permission(path2)[0], False)

    def test_unknown_and_broken_inputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            # /Encrypt present but the referenced object does not exist.
            missing_ref = _fake_encrypted_pdf(tmp, "missing_ref.pdf")
            permitted, reason = metrics.pdf_text_permission(missing_ref)
            self.assertIsNone(permitted)
            self.assertIn("not found", reason)
            # Encryption object exists but has no /P flags.
            no_p = _fake_encrypted_pdf(tmp, "no_p.pdf", enc_object=b"<< /Filter /Standard >>")
            permitted, reason = metrics.pdf_text_permission(no_p)
            self.assertIsNone(permitted)
            self.assertIn("/P", reason)
            # Empty file.
            empty = os.path.join(tmp, "empty.pdf")
            open(empty, "wb").close()
            permitted, reason = metrics.pdf_text_permission(empty)
            self.assertIsNone(permitted)
            self.assertIn("empty", reason)
            # Missing file never raises.
            permitted, reason = metrics.pdf_text_permission(os.path.join(tmp, "nope.pdf"))
            self.assertIsNone(permitted)
            self.assertIn("cannot read", reason)
            # Non-path argument is a programming error.
            with self.assertRaises(ValueError):
                metrics.pdf_text_permission(None)


# ===========================================================================
# compare() integration tests against Poppler
# ===========================================================================

@unittest.skipUnless(HAS_POPPLER, "Poppler pdftoppm/pdftotext are not installed")
class CompareIntegrationTests(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metrics_test_")
        tmp = cls.tmp = cls._tmp.name
        cls.pdf = os.path.join(tmp, "text.pdf")
        build_pdf(cls.pdf, [
            {"text": [
                "Quarterly calibration report 2026",
                "Voltage accuracy: 0.05 percent",
                "Temperature coefficient: 0.004 % per degree C",
                "Serial number: 87V-EX-0042",
            ], "font_size": 14},
            {"text": None},  # blank page, no text layer
        ])
        cls.crop_pdf = os.path.join(tmp, "crop.pdf")
        build_pdf(cls.crop_pdf, [
            {"size": (612, 792), "crop": [9, 185.2, 603, 599.2],
             "text": ["Cropped landscape frame", "CropBox 594 x 414 pt"], "font_size": 16},
        ])
        cls.rot_pdf = os.path.join(tmp, "rotated_crop.pdf")
        build_pdf(cls.rot_pdf, [
            {"size": (612, 792), "crop": [9, 185.2, 603, 599.2], "rotate": 90,
             "text": ["Rotated cropped page", "Rotate 90"], "font_size": 16},
        ])
        # Page with a drawn hollow rectangle (tofu look-alike) and one with a
        # solid rectangle, both next to real text.
        rect = b"q 0.6 w 300 520 5.5 7.5 re S Q"
        solid = b"q 300 520 5.5 7.5 re f Q"
        cls.tofu_pdf = os.path.join(tmp, "tofu.pdf")
        build_pdf(cls.tofu_pdf, [
            {"content": text_content(["Checking tofu box"], font_size=14) + b"\n" + rect},
        ])
        cls.solid_pdf = os.path.join(tmp, "solid.pdf")
        build_pdf(cls.solid_pdf, [
            {"content": text_content(["Checking solid box"], font_size=14) + b"\n" + solid},
        ])
        # Dense small text page (digits, punctuation, look-alike letters).
        dense_lines = []
        dense_text = ("0OoDQCGU%&@B8# 0123456789 ()[]{} 100.00 mV 0.05 % "
                      "Serial 87V-EX-0042 (o) [O] {0} 0.0 8.8 9.9 6.6")
        y = 780.0
        for size in (8, 9, 10, 11, 12, 14, 16, 18, 24):
            dense_lines.append((dense_text, size, y))
            y -= max(size * 2.6, 26)
        cls.dense_pdf = os.path.join(tmp, "dense.pdf")
        build_pdf(cls.dense_pdf, [{"lines": dense_lines}])

        # Reference-perfect candidates for text.pdf page 1 and page 2.
        cls.good_png = pdftoppm(cls.pdf, 1, os.path.join(tmp, "good"), cropbox=True)
        cls.good_txt = pdftotext(cls.pdf, 1, os.path.join(tmp, "good.txt"))
        cls.blank_png = pdftoppm(cls.pdf, 2, os.path.join(tmp, "blank"), cropbox=True)
        cls.empty_txt = os.path.join(tmp, "empty.txt")
        open(cls.empty_txt, "w", encoding="utf-8").close()
        cls.missing = os.path.join(tmp, "does-not-exist.bin")

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def out(self, name):
        return os.path.join(self.tmp, name)

    # -- helpers ----------------------------------------------------------

    def assertResultShape(self, res, page=1):
        self.assertIsInstance(res, dict)
        json.dumps(res, ensure_ascii=False)  # JSON-serialisable, no tuples/objects
        for key in ("ok", "page", "long_edge", "pdf", "png", "txt", "mae", "cer", "missing_glyphs",
                    "missing_glyphs_is_proxy", "missing_glyphs_source", "missing_glyphs_visual",
                    "missing_glyphs_candidate_only", "missing_glyphs_reference_correlated",
                    "missing_glyphs_proxy", "missing_glyphs_text", "tofu_boxes",
                    "ref_render_ok", "ref_text_ok",
                    "cand_png_ok", "cand_txt_ok", "ref_size", "cand_size", "ref_aspect",
                    "cand_aspect", "aspect_delta", "frame_mismatch", "candidate_resized",
                    "ref_ink_fraction", "cand_ink_fraction", "text_permitted", "text_skipped",
                    "text_skip_reason", "ref_chars", "cand_chars", "edit_distance",
                    "ref_text_empty", "cand_text_empty", "text_truncated", "warnings", "errors"):
            self.assertIn(key, res, "result key %r missing" % (key,))
        self.assertEqual(res["page"], page)
        self.assertIsInstance(res["warnings"], list)
        self.assertIsInstance(res["errors"], list)
        self.assertIsInstance(res["frame_mismatch"], bool)
        self.assertIsInstance(res["candidate_resized"], bool)
        self.assertIsInstance(res["text_skipped"], bool)
        self.assertIsInstance(res["ok"], bool)
        if res["mae"] is not None:
            self.assertNotIsInstance(res["mae"], bool)
            self.assertGreaterEqual(res["mae"], 0.0)
            self.assertLessEqual(res["mae"], 255.0)
        if res["cer"] is not None:
            self.assertNotIsInstance(res["cer"], bool)
            self.assertGreaterEqual(res["cer"], 0.0)
        if res["missing_glyphs"] is not None:
            self.assertIsInstance(res["missing_glyphs"], int)
            self.assertNotIsInstance(res["missing_glyphs"], bool)
            self.assertGreaterEqual(res["missing_glyphs"], 0)
        for key in ("missing_glyphs_candidate_only", "missing_glyphs_reference_correlated",
                    "missing_glyphs_proxy", "missing_glyphs_visual", "missing_glyphs_text"):
            value = res[key]
            if value is not None:
                self.assertIsInstance(value, int, key)
                self.assertNotIsInstance(value, bool, key)
                self.assertGreaterEqual(value, 0, key)
        if res["missing_glyphs_visual"] is not None:
            # Visual report categories: raw boxes split into candidate-only
            # defects and boxes discounted because the reference shows them.
            self.assertEqual(
                res["missing_glyphs_candidate_only"] + res["missing_glyphs_reference_correlated"],
                res["missing_glyphs_visual"], res["tofu_boxes"])
            self.assertEqual(res["missing_glyphs"], res["missing_glyphs_candidate_only"])
            self.assertIsNone(res["missing_glyphs_proxy"])
            self.assertEqual(res["missing_glyphs_source"], "visual")
        else:
            self.assertIsNone(res["missing_glyphs_candidate_only"])
            self.assertIsNone(res["missing_glyphs_reference_correlated"])
            if res["missing_glyphs_source"] == "text_proxy":
                self.assertEqual(res["missing_glyphs_proxy"], res["missing_glyphs"])
                self.assertEqual(res["missing_glyphs_proxy"], res["missing_glyphs_text"])
            else:
                self.assertIsNone(res["missing_glyphs_proxy"])

    # -- perfect and near-perfect candidates -------------------------------

    def test_perfect_match(self):
        res = metrics.compare(self.pdf, 1, self.good_png, self.good_txt)
        self.assertResultShape(res, page=1)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["mae"], 0.0)
        self.assertEqual(res["cer"], 0.0)
        self.assertEqual(res["edit_distance"], 0)
        self.assertEqual(res["missing_glyphs"], 0)
        self.assertEqual(res["missing_glyphs_source"], "visual")
        self.assertFalse(res["missing_glyphs_is_proxy"])
        self.assertEqual(res["missing_glyphs_visual"], 0)
        self.assertEqual(res["missing_glyphs_candidate_only"], 0)
        self.assertEqual(res["missing_glyphs_reference_correlated"], 0)
        self.assertIsNone(res["missing_glyphs_proxy"])
        self.assertEqual(res["tofu_boxes"], [])
        self.assertEqual(res["errors"], [])
        self.assertEqual(res["warnings"], [])
        self.assertFalse(res["frame_mismatch"])
        self.assertFalse(res["candidate_resized"])
        self.assertFalse(res["text_skipped"])
        self.assertIs(res["text_permitted"], True)
        self.assertIsNone(res["text_skip_reason"])
        self.assertEqual(res["long_edge"], 1200)
        self.assertEqual(res["ref_size"], res["cand_size"])
        self.assertEqual(max(res["ref_size"]), 1200)
        self.assertTrue(res["ref_render_ok"] and res["ref_text_ok"])
        self.assertTrue(res["cand_png_ok"] and res["cand_txt_ok"])
        self.assertGreater(res["ref_chars"], 50)
        self.assertEqual(res["ref_chars"], res["cand_chars"])
        self.assertFalse(res["ref_text_empty"])
        self.assertFalse(res["text_truncated"])
        self.assertGreater(res["ref_ink_fraction"], 0.0)
        self.assertEqual(res["ref_ink_fraction"], res["cand_ink_fraction"])

    def test_same_aspect_smaller_candidate_is_resized(self):
        half = os.path.join(self.tmp, "half.png")
        with Image.open(self.good_png) as src:
            src.convert("L").resize((src.width // 2, src.height // 2), Image.LANCZOS).save(half)
        res = metrics.compare(self.pdf, 1, half, self.good_txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertFalse(res["frame_mismatch"])
        self.assertTrue(res["candidate_resized"])
        self.assertNotEqual(res["cand_size"], res["ref_size"])
        self.assertLess(res["aspect_delta"], metrics.ASPECT_RATIO_TOLERANCE)
        self.assertGreater(res["mae"], 0.0)
        self.assertLess(res["mae"], 25.0)
        self.assertEqual(res["cer"], 0.0)

    def test_one_pixel_rounding_difference_is_the_same_frame(self):
        """Engine rounding (e.g. 1200x836) vs pdftoppm ceiling (1200x837)."""
        with Image.open(self.good_png) as src:
            w, h = src.size
            size = (w - 1, h) if w >= h else (w, h - 1)
            cand = src.convert("L").resize(size, Image.LANCZOS)
        path = os.path.join(self.tmp, "rounded.png")
        cand.save(path)
        res = metrics.compare(self.pdf, 1, path, self.good_txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertFalse(res["frame_mismatch"])
        self.assertTrue(res["candidate_resized"])
        self.assertEqual(len(res["errors"]), 0)
        self.assertIsNotNone(res["mae"])
        self.assertLess(res["mae"], 40.0)

    def test_blank_candidate_image_is_valid_with_warning(self):
        blank = os.path.join(self.tmp, "white.png")
        with Image.open(self.good_png) as src:
            Image.new("L", src.size, 255).save(blank)
        res = metrics.compare(self.pdf, 1, blank, self.empty_txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["errors"], [])
        self.assertEqual(res["cand_ink_fraction"], 0.0)
        self.assertGreater(res["mae"], 0.0)
        self.assertEqual(res["cer"], 1.0)
        self.assertFalse(res["ref_text_empty"])
        self.assertTrue(res["cand_text_empty"])
        self.assertTrue(any("blank" in w for w in res["warnings"]), res["warnings"])
        self.assertEqual(res["missing_glyphs"], 0)
        self.assertEqual(res["missing_glyphs_source"], "visual")

    # -- empty pages and text-layer edge cases ------------------------------

    def test_blank_reference_page_with_empty_candidate_text(self):
        res = metrics.compare(self.pdf, 2, self.blank_png, self.empty_txt)
        self.assertResultShape(res, page=2)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["mae"], 0.0)
        self.assertEqual(res["cer"], 0.0)
        self.assertTrue(res["ref_text_empty"])
        self.assertTrue(res["cand_text_empty"])
        self.assertEqual(res["ref_chars"], 0)
        self.assertEqual(res["cand_chars"], 0)
        self.assertTrue(any("both empty" in w for w in res["warnings"]), res["warnings"])
        self.assertEqual(res["missing_glyphs"], 0)
        self.assertEqual(res["errors"], [])

    def test_blank_reference_page_with_hallucinated_candidate_text(self):
        phantom = self.out("phantom.txt")
        with open(phantom, "w", encoding="utf-8") as fh:
            fh.write("phantom text that is not on the page\n")
        res = metrics.compare(self.pdf, 2, self.blank_png, phantom)
        self.assertResultShape(res, page=2)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["mae"], 0.0)
        self.assertEqual(res["cer"], 1.0)
        self.assertTrue(res["ref_text_empty"])
        self.assertFalse(res["cand_text_empty"])
        self.assertEqual(res["ref_chars"], 0)
        self.assertGreater(res["cand_chars"], 0)
        self.assertTrue(any("reference text is empty" in w for w in res["warnings"]), res["warnings"])

    def test_text_only_difference_is_reflected_in_cer(self):
        amended = self.out("amended.txt")
        with open(self.good_txt, encoding="utf-8") as fh:
            text = fh.read()
        with open(amended, "w", encoding="utf-8") as fh:
            fh.write(text.replace("Quarterly", "Quartely"))
        res = metrics.compare(self.pdf, 1, self.good_png, amended)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["mae"], 0.0)
        self.assertGreater(res["cer"], 0.0)
        self.assertLess(res["cer"], 0.05)
        self.assertEqual(res["edit_distance"], 1)

    def test_crlf_and_extra_whitespace_do_not_change_cer(self):
        variant = self.out("crlf.txt")
        with open(self.good_txt, encoding="utf-8") as fh:
            text = fh.read()
        with open(variant, "w", encoding="utf-8", newline="") as fh:
            fh.write("  " + text.replace("\n", "   \r\n\t") + "\r\n\r\n")
        res = metrics.compare(self.pdf, 1, self.good_png, variant)
        self.assertEqual(res["cer"], 0.0)
        self.assertTrue(res["ok"], res["errors"])

    def test_candidate_txt_missing_is_an_error(self):
        res = metrics.compare(self.pdf, 1, self.good_png, self.missing)
        self.assertResultShape(res)
        self.assertFalse(res["ok"])
        self.assertIsNone(res["cer"])
        self.assertIsNone(res["cand_chars"])
        self.assertEqual(res["mae"], 0.0)
        self.assertFalse(res["cand_txt_ok"])
        self.assertTrue(res["ref_text_ok"])
        self.assertTrue(any("candidate text not found" in e for e in res["errors"]), res["errors"])
        # The missing-glyph metric is unaffected by the text failure.
        self.assertEqual(res["missing_glyphs"], 0)
        self.assertEqual(res["missing_glyphs_source"], "visual")

    # -- candidate PNG problems and the text proxy --------------------------

    def test_missing_png_falls_back_to_text_proxy(self):
        txt = self.out("proxy.txt")
        with open(txt, "w", encoding="utf-8") as fh:
            fh.write("Quarterly calibration report 2026\nBad: \ufffd and \u25a1 and \ufffd\n")
        res = metrics.compare(self.pdf, 1, self.missing, txt)
        self.assertResultShape(res)
        self.assertFalse(res["ok"])
        self.assertIsNone(res["mae"])
        self.assertIsNone(res["missing_glyphs_visual"])
        self.assertIsNone(res["missing_glyphs_candidate_only"])
        self.assertIsNone(res["missing_glyphs_reference_correlated"])
        self.assertEqual(res["missing_glyphs_text"], 3)
        self.assertEqual(res["missing_glyphs_proxy"], 3)
        self.assertEqual(res["missing_glyphs"], 3)
        self.assertEqual(res["missing_glyphs_source"], "text_proxy")
        self.assertTrue(res["missing_glyphs_is_proxy"])
        self.assertFalse(res["cand_png_ok"])
        self.assertTrue(res["cand_txt_ok"])          # the text file exists and was read
        self.assertTrue(any("candidate PNG not found" in e for e in res["errors"]), res["errors"])
        self.assertTrue(any("proxy" in w for w in res["warnings"]), res["warnings"])
        # CER is still a number: the comparison ran with the text that exists.
        self.assertIsInstance(res["cer"], float)
        self.assertGreater(res["cer"], 0.0)

    def test_corrupt_png_falls_back_to_text_proxy(self):
        bad = self.out("corrupt.png")
        with open(bad, "wb") as fh:
            fh.write(b"\x89PNG\r\n\x1a\nthis is not really a png")
        res = metrics.compare(self.pdf, 1, bad, self.good_txt)
        self.assertResultShape(res)
        self.assertFalse(res["ok"])
        self.assertIsNone(res["mae"])
        self.assertEqual(res["missing_glyphs_source"], "text_proxy")
        self.assertEqual(res["missing_glyphs"], 0)  # no markers in the good text
        self.assertEqual(res["missing_glyphs_proxy"], 0)
        self.assertIsNone(res["missing_glyphs_candidate_only"])
        self.assertIsNone(res["missing_glyphs_reference_correlated"])
        self.assertIs(res["missing_glyphs_is_proxy"], True)
        self.assertTrue(any("candidate PNG" in e for e in res["errors"]), res["errors"])
        self.assertEqual(res["cer"], 0.0)

    def test_visual_detection_wins_over_text_markers(self):
        txt = self.out("markers.txt")
        with open(self.good_txt, encoding="utf-8") as fh:
            text = fh.read()
        with open(txt, "w", encoding="utf-8") as fh:
            fh.write(text + "\n\ufffd\ufffd\u25a1\n")
        res = metrics.compare(self.pdf, 1, self.good_png, txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["missing_glyphs_visual"], 0)
        self.assertEqual(res["missing_glyphs_candidate_only"], 0)
        self.assertEqual(res["missing_glyphs_reference_correlated"], 0)
        self.assertIsNone(res["missing_glyphs_proxy"])
        self.assertEqual(res["missing_glyphs_text"], 3)
        self.assertEqual(res["missing_glyphs"], 0)
        self.assertEqual(res["missing_glyphs_source"], "visual")
        self.assertFalse(res["missing_glyphs_is_proxy"])
        self.assertEqual(res["missing_glyphs_is_proxy"], False)

    def test_no_glyph_information_at_all(self):
        res = metrics.compare(self.pdf, 1, self.missing, self.missing)
        self.assertResultShape(res)
        self.assertFalse(res["ok"])
        self.assertIsNone(res["mae"])
        self.assertIsNone(res["cer"])
        self.assertIsNone(res["missing_glyphs_visual"])
        self.assertIsNone(res["missing_glyphs_text"])
        self.assertIsNone(res["missing_glyphs"])
        self.assertEqual(res["missing_glyphs_source"], "none")
        self.assertEqual(res["missing_glyphs_proxy"], None)
        self.assertFalse(res["missing_glyphs_is_proxy"])
        self.assertGreaterEqual(len(res["errors"]), 2)

    # -- reference frame: CropBox and aspect mismatch -----------------------

    def test_cropbox_reference_frame(self):
        cand = pdftoppm(self.crop_pdf, 1, self.out("crop_good"), cropbox=True)
        txt = pdftotext(self.crop_pdf, 1, self.out("crop.txt"))
        res = metrics.compare(self.crop_pdf, 1, cand, txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["mae"], 0.0)
        self.assertEqual(res["cer"], 0.0)
        self.assertEqual(res["errors"], [])
        ref_w, ref_h = res["ref_size"]
        self.assertEqual((ref_w, ref_h), tuple(res["cand_size"]))
        self.assertEqual(max(ref_w, ref_h), 1200)
        # CropBox is 594 x 414 pt (landscape), MediaBox is 612 x 792 (portrait).
        self.assertGreater(ref_w, ref_h, "reference frame is not the landscape CropBox")
        self.assertAlmostEqual(ref_w / ref_h, 594.0 / 414.0, delta=0.01)
        self.assertFalse(res["frame_mismatch"])
        self.assertFalse(res["candidate_resized"])

    def test_media_box_candidate_is_a_frame_mismatch_not_resized(self):
        cand = pdftoppm(self.crop_pdf, 1, self.out("crop_media"), cropbox=False)
        txt = pdftotext(self.crop_pdf, 1, self.out("crop_media.txt"))
        res = metrics.compare(self.crop_pdf, 1, cand, txt)
        self.assertResultShape(res)
        self.assertFalse(res["ok"])
        self.assertTrue(res["frame_mismatch"])
        self.assertIsNone(res["mae"])
        self.assertFalse(res["candidate_resized"])
        ref_w, ref_h = res["ref_size"]
        cand_w, cand_h = res["cand_size"]
        self.assertEqual((ref_w, ref_h), (1200, 837))
        self.assertEqual((cand_w, cand_h), (928, 1200))  # MediaBox portrait render
        self.assertGreater(cand_h, cand_w)    # portrait candidate (MediaBox)
        self.assertGreater(ref_w, ref_h)      # landscape reference (CropBox)
        self.assertAlmostEqual(res["cand_aspect"], 612.0 / 792.0, delta=0.005)
        self.assertAlmostEqual(res["ref_aspect"], 594.0 / 414.0, delta=0.01)
        self.assertGreater(res["aspect_delta"], 0.4)
        self.assertTrue(any("frame mismatch" in e for e in res["errors"]), res["errors"])
        self.assertTrue(any("not resized" in e for e in res["errors"]), res["errors"])
        # Metrics that do not depend on the frame are still reported.
        self.assertEqual(res["cer"], 0.0)
        self.assertEqual(res["missing_glyphs"], 0)
        self.assertEqual(res["missing_glyphs_source"], "visual")
        self.assertTrue(res["ref_render_ok"] and res["cand_png_ok"])

    def test_squashed_candidate_of_the_right_page_is_also_rejected(self):
        good = pdftoppm(self.crop_pdf, 1, self.out("crop_good2"), cropbox=True)
        squashed = self.out("squashed.png")
        with Image.open(good) as src:
            src.convert("L").resize((928, 1200), Image.LANCZOS).save(squashed)
        res = metrics.compare(self.crop_pdf, 1, squashed, self.out("crop_media.txt"))
        self.assertFalse(res["ok"])
        self.assertTrue(res["frame_mismatch"])
        self.assertIsNone(res["mae"])
        self.assertFalse(res["candidate_resized"])

    def test_letter_and_a4_frames_do_not_mix(self):
        a4 = self.out("a4.pdf")
        build_pdf(a4, [{"size": (595, 842), "text": ["A4 page"], "font_size": 16}])
        cand = pdftoppm(self.crop_pdf, 1, self.out("crop_for_a4"), cropbox=True)  # 1200x837
        res = metrics.compare(a4, 1, cand, self.out("crop_media.txt"))
        self.assertTrue(res["frame_mismatch"], res)
        self.assertIsNone(res["mae"])
        self.assertFalse(res["candidate_resized"])
        self.assertFalse(res["ok"])
        self.assertGreater(res["aspect_delta"], 0.3)

    def test_rotated_cropped_page_uses_the_cropbox_frame(self):
        cand = pdftoppm(self.rot_pdf, 1, self.out("rot_good"), cropbox=True)
        txt = pdftotext(self.rot_pdf, 1, self.out("rot.txt"))
        res = metrics.compare(self.rot_pdf, 1, cand, txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["mae"], 0.0)
        with Image.open(cand) as src:
            self.assertEqual(tuple(src.size), tuple(res["ref_size"]))
        self.assertEqual(max(res["ref_size"]), 1200)
        self.assertFalse(res["frame_mismatch"])
        self.assertFalse(res["candidate_resized"])

    # -- visual tofu through a Poppler-rendered page -------------------------

    def test_hollow_rectangle_in_both_candidate_and_reference_is_discounted(self):
        cand = pdftoppm(self.tofu_pdf, 1, self.out("tofu_cand"), cropbox=True)
        txt = pdftotext(self.tofu_pdf, 1, self.out("tofu.txt"))
        res = metrics.compare(self.tofu_pdf, 1, cand, txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["mae"], 0.0)
        # The candidate really draws a hollow rectangle, but so does Poppler:
        # it is page artwork, not a candidate missing-glyph defect.
        self.assertEqual(res["missing_glyphs_visual"], 1, res["tofu_boxes"])
        self.assertEqual(res["missing_glyphs_reference_correlated"], 1)
        self.assertEqual(res["missing_glyphs_candidate_only"], 0)
        self.assertEqual(res["missing_glyphs"], 0, res["tofu_boxes"])
        self.assertEqual(res["tofu_boxes"], [])
        self.assertEqual(res["missing_glyphs_source"], "visual")
        self.assertEqual(res["missing_glyphs_text"], 0)
        self.assertIsNone(res["missing_glyphs_proxy"])
        self.assertFalse(res["missing_glyphs_is_proxy"])

    def test_candidate_only_hollow_rectangle_is_a_missing_glyph(self):
        # Positive controlled test: the reference (solid.pdf) has no hollow
        # rectangle; only the candidate PNG is given one, so it must count.
        cand = pdftoppm(self.solid_pdf, 1, self.out("cand_only"), cropbox=True)
        with Image.open(cand) as src:
            img = src.convert("L")
        draw_tofu(img, 100, 200, 8, 13)
        img.save(cand)
        txt = pdftotext(self.solid_pdf, 1, self.out("cand_only.txt"))
        res = metrics.compare(self.solid_pdf, 1, cand, txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertGreater(res["mae"], 0.0)
        self.assertEqual(res["missing_glyphs_visual"], 1, res["tofu_boxes"])
        self.assertEqual(res["missing_glyphs_reference_correlated"], 0)
        self.assertEqual(res["missing_glyphs_candidate_only"], 1)
        self.assertEqual(res["missing_glyphs"], 1, res["tofu_boxes"])
        self.assertEqual(res["tofu_boxes"], [[100, 200, 107, 212]])
        self.assertEqual(res["missing_glyphs_source"], "visual")
        self.assertEqual(res["missing_glyphs_text"], 0)
        self.assertIsNone(res["missing_glyphs_proxy"])
        self.assertFalse(res["missing_glyphs_is_proxy"])

    def test_mixed_boxes_report_candidate_only_and_reference_correlated(self):
        # The PDF's own rectangle is in both images (discounted); a second
        # rectangle added only to the candidate PNG must remain a defect.
        cand = pdftoppm(self.tofu_pdf, 1, self.out("tofu_plus"), cropbox=True)
        with Image.open(cand) as src:
            img = src.convert("L")
        draw_tofu(img, 100, 200, 8, 13)
        img.save(cand)
        txt = pdftotext(self.tofu_pdf, 1, self.out("tofu_plus.txt"))
        res = metrics.compare(self.tofu_pdf, 1, cand, txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["missing_glyphs_visual"], 2, res["tofu_boxes"])
        self.assertEqual(res["missing_glyphs_reference_correlated"], 1)
        self.assertEqual(res["missing_glyphs_candidate_only"], 1)
        self.assertEqual(res["missing_glyphs"], 1, res["tofu_boxes"])
        self.assertEqual(res["tofu_boxes"], [[100, 200, 107, 212]])
        self.assertEqual(res["missing_glyphs_source"], "visual")
        self.assertIsNone(res["missing_glyphs_proxy"])
        self.assertFalse(res["missing_glyphs_is_proxy"])

    def test_drawn_solid_rectangle_is_not_a_missing_glyph(self):
        cand = pdftoppm(self.solid_pdf, 1, self.out("solid_cand"), cropbox=True)
        txt = pdftotext(self.solid_pdf, 1, self.out("solid.txt"))
        res = metrics.compare(self.solid_pdf, 1, cand, txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["missing_glyphs"], 0, res["tofu_boxes"])
        self.assertEqual(res["missing_glyphs_source"], "visual")

    def test_dense_small_text_page_has_no_false_tofu_boxes(self):
        cand = pdftoppm(self.dense_pdf, 1, self.out("dense_cand"), cropbox=True)
        txt = pdftotext(self.dense_pdf, 1, self.out("dense.txt"))
        res = metrics.compare(self.dense_pdf, 1, cand, txt)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["mae"], 0.0)
        self.assertEqual(res["missing_glyphs"], 0, res["tofu_boxes"])
        self.assertEqual(res["missing_glyphs_source"], "visual")
        self.assertGreater(res["ref_ink_fraction"], 0.0)

    # -- bad pages, bad PDFs, argument validation ----------------------------

    def test_page_out_of_range(self):
        res = metrics.compare(self.pdf, 3, self.good_png, self.good_txt)
        self.assertResultShape(res, page=3)
        self.assertFalse(res["ok"])
        self.assertIsNone(res["mae"])
        self.assertIsNone(res["cer"])
        self.assertGreaterEqual(len(res["errors"]), 2, res["errors"])
        # The candidate itself was still analysed.
        self.assertTrue(res["cand_png_ok"])
        self.assertEqual(res["missing_glyphs_source"], "visual")

    def test_missing_pdf(self):
        res = metrics.compare(self.out("no-such.pdf"), 1, self.good_png, self.good_txt)
        self.assertResultShape(res)
        self.assertFalse(res["ok"])
        self.assertIsNone(res["mae"])
        self.assertIsNone(res["cer"])
        self.assertFalse(res["ref_render_ok"])
        self.assertFalse(res["ref_text_ok"])
        self.assertGreaterEqual(len(res["errors"]), 2)
        self.assertEqual(res["missing_glyphs"], 0)

    def test_garbage_pdf(self):
        junk = self.out("junk.pdf")
        with open(junk, "wb") as fh:
            fh.write(b"this is definitely not a PDF file\n" * 20)
        res = metrics.compare(junk, 1, self.good_png, self.good_txt)
        self.assertResultShape(res)
        self.assertFalse(res["ok"])
        self.assertIsNone(res["mae"])
        self.assertIsNone(res["cer"])
        self.assertFalse(res["ref_render_ok"])
        self.assertGreaterEqual(len(res["errors"]), 1)

    def test_invalid_arguments_raise_value_error(self):
        bad_calls = [
            dict(page_number=0), dict(page_number=-1), dict(page_number="1"), dict(page_number=1.5),
            dict(page_number=True), dict(page_number=2**31),
            dict(long_edge=8), dict(long_edge=9000), dict(long_edge="1200"),
            dict(max_chars=0), dict(max_chars=None),
            dict(ink_threshold=-1), dict(ink_threshold=256), dict(ink_threshold=1.5),
            dict(timeout=0), dict(timeout=-1), dict(timeout="5"), dict(timeout=True),
            dict(text_allowed="yes"), dict(text_allowed=1), dict(text_allowed=0),
            dict(pdf_path=None), dict(png_path=12), dict(txt_path=12), dict(pdf_path=["a.pdf"]),
        ]
        for kwargs in bad_calls:
            args = dict(pdf_path=self.pdf, page_number=1, png_path=self.good_png, txt_path=self.good_txt)
            args.update(kwargs)
            with self.assertRaises(ValueError, msg=repr(kwargs)):
                metrics.compare(**args)

    # -- custom long edge and text skipping ----------------------------------

    def test_custom_long_edge(self):
        cand = pdftoppm(self.pdf, 1, self.out("good600"), cropbox=True, long_edge=600)
        res = metrics.compare(self.pdf, 1, cand, self.good_txt, long_edge=600)
        self.assertResultShape(res)
        self.assertEqual(res["long_edge"], 600)
        self.assertEqual(max(res["ref_size"]), 600)
        self.assertEqual(res["ref_size"], res["cand_size"])
        self.assertEqual(res["mae"], 0.0)
        self.assertTrue(res["ok"], res["errors"])

    def test_text_allowed_false_skips_cer_and_does_not_read_txt(self):
        res = metrics.compare(self.pdf, 1, self.good_png, self.missing, text_allowed=False)
        self.assertResultShape(res)
        self.assertTrue(res["ok"], res["errors"])
        self.assertTrue(res["text_skipped"])
        self.assertIsNone(res["cer"])
        self.assertIn("text_allowed=False", res["text_skip_reason"])
        self.assertEqual(res["errors"], [])           # a missing TXT is not an error now
        self.assertFalse(res["cand_txt_ok"])
        self.assertFalse(res["ref_text_ok"])
        self.assertIsNone(res["ref_chars"])
        self.assertEqual(res["mae"], 0.0)
        self.assertIsNotNone(res["text_permitted"])    # still reported (True here)
        self.assertTrue(any("CER skipped" in w for w in res["warnings"]), res["warnings"])

    def test_text_allowed_true_behaves_like_default_for_normal_pdf(self):
        res = metrics.compare(self.pdf, 1, self.good_png, self.good_txt, text_allowed=True)
        self.assertFalse(res["text_skipped"])
        self.assertEqual(res["cer"], 0.0)
        self.assertTrue(res["ok"], res["errors"])

    # -- CLI -----------------------------------------------------------------

    def test_cli_prints_json_and_exit_codes(self):
        cmd = [sys.executable, metrics.__file__, self.pdf, "1", self.good_png, self.good_txt]
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=_clean_env())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertIsInstance(data, dict)
        self.assertTrue(data["ok"])
        self.assertEqual(data["mae"], 0.0)
        self.assertEqual(data["cer"], 0.0)
        # Failure path: missing candidate PNG -> exit code 1 with JSON on stdout.
        cmd = [sys.executable, metrics.__file__, self.pdf, "1", self.missing, self.good_txt]
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=_clean_env())
        self.assertEqual(proc.returncode, 1)
        data = json.loads(proc.stdout)
        self.assertFalse(data["ok"])
        self.assertIsNone(data["mae"])
        self.assertEqual(data["missing_glyphs_source"], "text_proxy")
        # --skip-text: CER skipped, MAE still scored, exit 0.
        cmd = [sys.executable, metrics.__file__, self.pdf, "1", self.good_png, self.missing, "--skip-text"]
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=_clean_env())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertTrue(data["text_skipped"])
        self.assertIsNone(data["cer"])
        self.assertTrue(data["ok"])


# ===========================================================================
# Encrypted PDFs: copy:no skips CER, copy:ok scores it
# ===========================================================================

def _ghostscript_encrypt(src_pdf, out_pdf, permissions):
    cmd = [
        "gs", "-q", "-dNOPAUSE", "-dBATCH", "-dSAFER", "-sDEVICE=pdfwrite",
        "-sOwnerPassword=owner-secret", "-sUserPassword=",
        "-dEncryptionR=3", "-dKeyLength=128", "-dPermissions=%d" % permissions,
        "-sOutputFile=" + out_pdf, src_pdf,
    ]
    proc = subprocess.run(cmd, capture_output=True, timeout=120)
    return proc.returncode == 0 and os.path.isfile(out_pdf)


@unittest.skipUnless(HAS_POPPLER, "Poppler pdftoppm/pdftotext are not installed")
@unittest.skipUnless(HAS_GS, "Ghostscript (gs) is not installed")
class EncryptedCopyRestrictionTests(unittest.TestCase):
    """Real RC4-encrypted PDFs with an empty user password.

    ``enc_deny.pdf`` carries /P -3904 (copy bit clear: ``copy:no``);
    ``enc_allow.pdf`` carries /P -4 (all permissions).  Both open without a
    password, exactly like the copy-restricted manuals in the wild.
    """

    DENY_PERMISSIONS = -3904
    ALLOW_PERMISSIONS = -4

    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metrics_enc_")
        tmp = cls.tmp = cls._tmp.name
        cls.plain = os.path.join(tmp, "plain.pdf")
        build_pdf(cls.plain, [{"text": [
            "Encrypted calibration certificate",
            "Voltage accuracy: 0.05 percent",
        ], "font_size": 14}])
        cls.deny = os.path.join(tmp, "enc_deny.pdf")
        cls.allow = os.path.join(tmp, "enc_allow.pdf")
        ok = (_ghostscript_encrypt(cls.plain, cls.deny, cls.DENY_PERMISSIONS)
              and _ghostscript_encrypt(cls.plain, cls.allow, cls.ALLOW_PERMISSIONS))
        if not ok:
            raise unittest.SkipTest("Ghostscript could not produce the encrypted fixtures")
        with open(cls.deny, "rb") as fh:
            deny_bytes = fh.read()
        with open(cls.allow, "rb") as fh:
            allow_bytes = fh.read()
        if b"/Encrypt" not in deny_bytes or b"/P -3904" not in deny_bytes or b"/P -4" not in allow_bytes:
            raise unittest.SkipTest("Ghostscript output does not carry the expected /Encrypt and /P flags")
        cls.deny_png = pdftoppm(cls.deny, 1, os.path.join(tmp, "deny"), cropbox=True)
        cls.allow_png = pdftoppm(cls.allow, 1, os.path.join(tmp, "allow"), cropbox=True)
        cls.plain_png = pdftoppm(cls.plain, 1, os.path.join(tmp, "plain"), cropbox=True)
        cls.allow_txt = pdftotext(cls.allow, 1, os.path.join(tmp, "allow.txt"))
        with open(cls.allow_txt, encoding="utf-8") as fh:
            cls.allow_text = fh.read()
        if "Voltage accuracy" not in cls.allow_text:
            raise unittest.SkipTest("Poppler could not read the encrypted fixture: %r" % (cls.allow_text[:80],))
        cls.missing_txt = os.path.join(tmp, "not-written.txt")

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_permission_detection(self):
        self.assertIs(metrics.pdf_text_permission(self.plain)[0], True)
        permitted, reason = metrics.pdf_text_permission(self.deny)
        self.assertIs(permitted, False)
        self.assertIn("forbids copying", reason)
        permitted, reason = metrics.pdf_text_permission(self.allow)
        self.assertIs(permitted, True)
        self.assertIn("allows copying", reason)

    def test_copy_no_skips_cer_even_without_a_candidate_txt(self):
        res = metrics.compare(self.deny, 1, self.deny_png, self.missing_txt)
        self.assertIs(res["text_permitted"], False)
        self.assertTrue(res["text_skipped"])
        self.assertIn("not permitted", res["text_skip_reason"])
        self.assertIsNone(res["cer"])
        self.assertIsNone(res["ref_chars"])
        self.assertIsNone(res["edit_distance"])
        self.assertFalse(res["ref_text_ok"])       # pdftotext was never called
        self.assertFalse(res["cand_txt_ok"])       # the TXT was never opened
        self.assertEqual(res["errors"], [])
        self.assertTrue(any("CER skipped" in w for w in res["warnings"]), res["warnings"])
        self.assertEqual(res["mae"], 0.0)
        self.assertTrue(res["ok"])

    def test_copy_no_ignores_an_existing_candidate_txt(self):
        arbitrary = os.path.join(self.tmp, "arbitrary.txt")
        with open(arbitrary, "w", encoding="utf-8") as fh:
            fh.write("whatever the engine managed to extract\n")
        res = metrics.compare(self.deny, 1, self.deny_png, arbitrary)
        self.assertTrue(res["text_skipped"])
        self.assertIsNone(res["cer"])
        self.assertFalse(res["cand_txt_ok"])
        self.assertIsNone(res["cand_chars"])
        self.assertEqual(res["errors"], [])
        self.assertTrue(res["ok"])

    def test_copy_no_can_be_forced_with_text_allowed_true(self):
        """text_allowed=True opts back in; outcome follows what pdftotext did."""
        cand_txt = os.path.join(self.tmp, "deny_cand.txt")
        with open(self.allow_txt, "rb") as src, open(cand_txt, "wb") as dst:
            dst.write(src.read())
        res = metrics.compare(self.deny, 1, self.deny_png, cand_txt, text_allowed=True)
        self.assertIs(res["text_permitted"], False)
        self.assertFalse(res["text_skipped"])
        self.assertIsNone(res["text_skip_reason"])
        self.assertEqual(res["mae"], 0.0)
        if res["ref_text_ok"]:
            # This Poppler build extracted text despite the /P flag.
            self.assertEqual(res["cer"], 0.0)
            self.assertEqual(res["errors"], [])
            self.assertTrue(res["ok"], res["errors"])
        else:
            # Poppler refused to extract: forcing CER on makes that an error.
            self.assertIsNone(res["cer"])
            self.assertTrue(any("reference text" in e for e in res["errors"]), res["errors"])
            self.assertFalse(res["ok"])
            self.assertIsNone(res["ref_chars"])

    def test_copy_allowed_encrypted_pdf_is_scored_normally(self):
        res = metrics.compare(self.allow, 1, self.allow_png, self.allow_txt)
        self.assertIs(res["text_permitted"], True)
        self.assertFalse(res["text_skipped"])
        self.assertTrue(res["ref_text_ok"])
        self.assertTrue(res["cand_txt_ok"])
        self.assertEqual(res["cer"], 0.0)
        self.assertEqual(res["edit_distance"], 0)
        self.assertEqual(res["mae"], 0.0)
        self.assertEqual(res["errors"], [])
        self.assertTrue(res["ok"])
        self.assertGreater(res["ref_chars"], 30)

    def test_plain_pdf_is_not_affected(self):
        res = metrics.compare(self.plain, 1, self.plain_png, self.allow_txt)
        # The text is the one Poppler extracted from the encrypted copy of the
        # same page, so permission handling must not change the unencrypted case.
        self.assertIs(res["text_permitted"], True)
        self.assertFalse(res["text_skipped"])
        self.assertEqual(res["mae"], 0.0)
        self.assertEqual(res["cer"], 0.0)
        self.assertTrue(res["ok"], res["errors"])


# ===========================================================================
# Fluke 87V Ex page 10: CropBox 594x414 on a 612x792 MediaBox
# ===========================================================================

def _find_corpus_pdf(name, subdir="equipment"):
    candidates = []
    env = os.environ.get("BESTPDF_MANUAL_CORPUS_DIR")
    if env:
        # Either the PDF itself, the corpus root (with equipment/...), or the
        # equipment/ folder holding it.
        candidates.append(env)
        candidates.append(os.path.join(env, subdir, name))
        candidates.append(os.path.join(env, name))
    candidates.append(os.path.join(os.path.dirname(HERE), "..", "corpus", subdir, name))
    # The benchmark corpus is unpacked under the harness scratch directory as
    # /tmp/kret-<user>/<project>/<session>/corpus/equipment/ (one or two levels).
    for pattern in ("/tmp/kret-no0bie/*/corpus/%s/" + name,
                    "/tmp/kret-no0bie/*/*/corpus/%s/" + name,
                    "/tmp/*/corpus/%s/" + name,
                    "/tmp/*/*/corpus/%s/" + name):
        candidates.extend(sorted(glob.glob(pattern % subdir)))
    for path in candidates:
        if os.path.isfile(path):
            return os.path.abspath(path)
    return None


def _find_fluke_pdf():
    return _find_corpus_pdf(FLUKE_NAME)


@unittest.skipUnless(HAS_POPPLER, "Poppler pdftoppm/pdftotext are not installed")
class Fluke87VExPage10Tests(unittest.TestCase):
    """Regression test for the reference-frame bug.

    Page 10 of the Fluke 87V Ex Users Manual has MediaBox 612x792 pt but
    CropBox 594x414 pt.  Without ``pdftoppm -cropbox`` the reference was a
    portrait 928x1200 render of a landscape page, and the candidate (the
    engine renders the CropBox: 1200x836) was silently resized to it.
    """

    PAGE = 10

    @classmethod
    def setUpClass(cls):
        cls.pdf = _find_fluke_pdf()
        if not cls.pdf:
            raise unittest.SkipTest(
                "Fluke 87V Ex manual not in the external corpus (set BESTPDF_MANUAL_CORPUS_DIR)")
        cls._tmp = tempfile.TemporaryDirectory(prefix="metrics_fluke_")
        tmp = cls.tmp = cls._tmp.name
        # What the engine worker produces: CropBox fitted to the 1200 px long
        # edge with round() -> 1200x836 (worker.py fit_render_size).
        cls.good_png = pdftoppm(cls.pdf, cls.PAGE, os.path.join(tmp, "good"), cropbox=True)
        cls.txt = pdftotext(cls.pdf, cls.PAGE, os.path.join(tmp, "page10.txt"))
        # What the old reference produced: pdftoppm without -cropbox (MediaBox).
        cls.media_png = pdftoppm(cls.pdf, cls.PAGE, os.path.join(tmp, "media"), cropbox=False)
        # Exactly what the engine worker writes for this page: 1200x836.
        cls.engine_like_png = os.path.join(tmp, "engine_like.png")
        with Image.open(cls.good_png) as src:
            src.convert("L").resize((1200, 836), Image.LANCZOS).save(cls.engine_like_png)

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_page10_is_the_cropbox_landscape_frame(self):
        res = metrics.compare(self.pdf, self.PAGE, self.good_png, self.txt)
        self.assertTrue(res["ok"], res["errors"])
        self.assertEqual(res["errors"], [])
        self.assertFalse(res["frame_mismatch"])
        self.assertFalse(res["candidate_resized"])
        self.assertEqual(res["mae"], 0.0)
        self.assertEqual(res["cer"], 0.0)
        ref_w, ref_h = res["ref_size"]
        with Image.open(self.good_png) as good_im:
            good_size = good_im.size
        self.assertEqual((ref_w, ref_h), good_size)
        self.assertEqual(ref_w, 1200)
        self.assertTrue(836 <= ref_h <= 837, res["ref_size"])
        # Landscape CropBox (594 x 414 pt), not the portrait MediaBox (612 x 792).
        self.assertAlmostEqual(res["ref_aspect"], 594.0 / 414.0, delta=0.005)
        self.assertEqual(res["cand_aspect"], res["ref_aspect"])
        self.assertEqual(res["aspect_delta"], 0.0)
        self.assertEqual(res["long_edge"], 1200)
        self.assertEqual(res["missing_glyphs"], 0, res["tofu_boxes"])
        self.assertEqual(res["missing_glyphs_source"], "visual")
        self.assertGreater(res["ref_chars"], 500)

    def test_page10_old_media_box_reference_is_detected_as_frame_mismatch(self):
        # A candidate in the old reference frame (MediaBox portrait 928x1200)
        # must be flagged, not resized into the landscape frame.
        res = metrics.compare(self.pdf, self.PAGE, self.media_png, self.txt)
        self.assertFalse(res["ok"])
        self.assertTrue(res["frame_mismatch"])
        self.assertIsNone(res["mae"])
        self.assertFalse(res["candidate_resized"])
        ref_w, ref_h = res["ref_size"]
        cand_w, cand_h = res["cand_size"]
        self.assertEqual((ref_w, ref_h), (1200, 837))
        self.assertEqual((cand_w, cand_h), (928, 1200))
        self.assertAlmostEqual(res["cand_aspect"], 612.0 / 792.0, delta=0.005)
        self.assertGreater(res["aspect_delta"], 0.4)
        self.assertTrue(any("frame mismatch" in e for e in res["errors"]), res["errors"])
        # Text metrics are unaffected by the frame mismatch.
        self.assertEqual(res["cer"], 0.0)
        self.assertIsInstance(res["missing_glyphs"], int)

    def test_page10_engine_rounding_1200x836_is_the_same_frame(self):
        # The engine worker renders 1200x836 (round) while pdftoppm ceilings
        # to 1200x837: one pixel of rounding must NOT be a frame mismatch.
        res = metrics.compare(self.pdf, self.PAGE, self.engine_like_png, self.txt)
        self.assertTrue(res["ok"], res["errors"])
        self.assertFalse(res["frame_mismatch"])
        self.assertTrue(res["candidate_resized"])
        self.assertEqual(res["cand_size"], [1200, 836])
        self.assertEqual(res["ref_size"], [1200, 837])
        self.assertLess(res["aspect_delta"], metrics.ASPECT_RATIO_TOLERANCE)
        self.assertIsNotNone(res["mae"])
        self.assertLess(res["mae"], 20.0)
        self.assertEqual(res["errors"], [])

    def test_page10_tall_media_box_candidate_is_not_accepted(self):
        # A MediaBox render cropped to 1200 px tall then squashed to landscape
        # (the kind of distortion the old code would silently score) is also a
        # frame mismatch as soon as its aspect ratio differs.
        distorted = os.path.join(self.tmp, "distorted.png")
        with Image.open(self.media_png) as src:
            src.convert("L").resize((1200, 700), Image.LANCZOS).save(distorted)
        res = metrics.compare(self.pdf, self.PAGE, distorted, self.txt)
        self.assertTrue(res["frame_mismatch"], res)
        self.assertIsNone(res["mae"])
        self.assertFalse(res["candidate_resized"])
        self.assertFalse(res["ok"])


# ===========================================================================
# Real manual pages whose tofu flags were all false positives
# ===========================================================================

#: Pages the equipment benchmark had flagged with visual tofu boxes even though
#: the candidate pixels matched Poppler.  They must never report a candidate-only
#: missing glyph: either the detector finds nothing, or every raw box is
#: discounted against the corresponding Poppler reference region.
REAL_FALSE_POSITIVE_PAGES = (
    ("abb-acs580-standard-control-program-firmware-manual", 392),
    ("xerox-versalink-c405-user-guide", 123),
    ("axis-p13-series-network-camera-user-manual", 12),
)


def _real_candidate_pair(pdf_path, slug, page):
    """Return ``(png, txt)`` for a staged benchmark candidate if both exist."""
    session_root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(pdf_path))))
    rel = os.path.join("equipment-baseline", "out", slug, "main", str(page))
    for root in (session_root,):
        png = os.path.join(root, rel + ".png")
        txt = os.path.join(root, rel + ".txt")
        if os.path.isfile(png) and os.path.isfile(txt):
            return png, txt
    return None


@unittest.skipUnless(HAS_POPPLER, "Poppler pdftoppm/pdftotext are not installed")
class RealManualFalsePositiveRegressionTests(unittest.TestCase):
    """The actual equipment-baseline candidates for the reported false positives."""

    def test_actual_false_positive_pages_report_no_candidate_only_defects(self):
        checked = []
        for slug, page in REAL_FALSE_POSITIVE_PAGES:
            pdf = _find_corpus_pdf(slug + ".pdf")
            if not pdf:
                continue
            pair = _real_candidate_pair(pdf, slug, page)
            if pair is None:
                continue
            png, txt = pair
            res = metrics.compare(pdf, page, png, txt)
            self.assertIsInstance(res, dict)
            self.assertTrue(res["ok"], res["errors"])
            self.assertEqual(res["missing_glyphs_source"], "visual")
            self.assertEqual(res["missing_glyphs_candidate_only"], 0,
                             (slug, page, res["tofu_boxes"]))
            self.assertEqual(res["missing_glyphs"], 0, (slug, page, res["tofu_boxes"]))
            self.assertEqual(res["tofu_boxes"], [], (slug, page, res["tofu_boxes"]))
            self.assertIsNone(res["missing_glyphs_proxy"], (slug, page))
            self.assertEqual(
                res["missing_glyphs_reference_correlated"] + res["missing_glyphs_candidate_only"],
                res["missing_glyphs_visual"], (slug, page))
            checked.append((slug, page))
        if not checked:
            self.skipTest("no staged real-manual candidates found for the false-positive pages")


# ===========================================================================
# Reference-derived search queries and copy-right enforcement
# ===========================================================================

class ReferenceQueryTermTests(unittest.TestCase):

    def test_ranking_prefers_unique_then_longer_deterministically(self):
        text = "alpha beta beta gamma delta QUANTUM quantum"
        self.assertEqual(
            metrics.reference_query_terms(text, max_queries=3),
            ["alpha", "gamma", "delta"],
        )
        self.assertEqual(
            metrics.reference_query_terms(text, max_queries=5),
            ["alpha", "gamma", "delta", "QUANTUM", "beta"],
        )
        # Same input, same output; asking for fewer terms is a prefix of more.
        self.assertEqual(
            metrics.reference_query_terms(text, max_queries=1),
            ["alpha"],
        )

    def test_skips_short_numeric_and_ligature_tokens(self):
        self.assertEqual(
            metrics.reference_query_terms("\ufb01le 12345 ab x oc\u00e9an"),
            ["oc\u00e9an", "file"],
        )
        self.assertEqual(metrics.reference_query_terms(""), [])
        self.assertEqual(metrics.reference_query_terms("a bb 12 3456 !!!"), [])

    def test_non_ascii_words_are_eligible(self):
        self.assertEqual(
            metrics.reference_query_terms("turbo calibraci\u00f3n medici\u00f3n manual"),
            ["calibraci\u00f3n", "medici\u00f3n", "manual"],
        )

    def test_argument_validation(self):
        with self.assertRaises(TypeError):
            metrics.reference_query_terms(None)
        with self.assertRaises(ValueError):
            metrics.reference_query_terms("alpha beta", max_queries=0)
        with self.assertRaises(ValueError):
            metrics.reference_query_terms("alpha beta", min_length=0)
        with self.assertRaises(ValueError):
            metrics.reference_query_terms("alpha beta", min_length=10, max_length=5)


@unittest.skipUnless(HAS_POPPLER, "Poppler pdftoppm/pdftotext are not installed")
class DeriveReferenceQueriesTests(unittest.TestCase):

    def test_queries_come_from_poppler_reference_text_and_exclusions_are_counted(self):
        with tempfile.TemporaryDirectory() as tmp:
            pdf = os.path.join(tmp, "manual.pdf")
            build_pdf(pdf, [
                {"text": ["Quantum turbine calibration manual"]},
                {"text": ["ab cd 12 34"]},          # only ineligible tokens
                {"text": None},                     # blank page: no reference text
            ])
            res = metrics.derive_reference_queries(pdf, [1, 2, 3])
            self.assertIs(res["permitted"], True)
            p1 = res["pages"]["1"]
            self.assertIsNone(p1["excluded"])
            self.assertEqual(len(p1["queries"]), metrics.SEARCH_QUERY_MAX_PER_PAGE)
            self.assertIn("calibration", p1["queries"])
            self.assertTrue(all(len(q) >= metrics.SEARCH_QUERY_MIN_LENGTH for q in p1["queries"]))
            self.assertEqual(res["pages"]["2"]["queries"], [])
            self.assertEqual(res["pages"]["2"]["excluded"], "no_reference_query")
            self.assertEqual(res["pages"]["3"]["queries"], [])
            self.assertEqual(res["pages"]["3"]["excluded"], "no_reference_text")

    def test_bad_page_is_a_per_page_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            pdf = os.path.join(tmp, "manual.pdf")
            build_pdf(pdf, [{"text": ["calibration procedure"]}])
            res = metrics.derive_reference_queries(pdf, [9])
            self.assertEqual(res["pages"]["9"]["queries"], [])
            self.assertEqual(res["pages"]["9"]["excluded"], "reference_text_error")

    def test_copy_denied_pdf_never_runs_pdftotext(self):
        from unittest import mock
        with tempfile.TemporaryDirectory() as tmp:
            denied = _fake_encrypted_pdf(
                tmp, "deny.pdf",
                enc_object=b"<< /Filter /Standard /V 1 /R 2 /P -3904 /O <00> /U <00> >>")
            with mock.patch.object(metrics, "_run_tool", side_effect=AssertionError("pdftotext must not run")):
                res = metrics.derive_reference_queries(denied, [1])
            self.assertIs(res["permitted"], False)
            self.assertEqual(res["pages"]["1"]["queries"], [])
            self.assertEqual(res["pages"]["1"]["excluded"], "copy_restricted")

    def test_unknown_copy_permission_is_refused(self):
        from unittest import mock
        with tempfile.TemporaryDirectory() as tmp:
            unknown = _fake_encrypted_pdf(
                tmp, "unknown.pdf",
                enc_object=b"<< /Filter /Standard /V 1 /R 2 >>")
            self.assertIsNone(metrics.pdf_text_permission(unknown)[0])
            with mock.patch.object(metrics, "_run_tool", side_effect=AssertionError("pdftotext must not run")):
                res = metrics.derive_reference_queries(unknown, [1, 2])
            self.assertIsNone(res["permitted"])
            for key in ("1", "2"):
                self.assertEqual(res["pages"][key]["queries"], [])
                self.assertEqual(res["pages"][key]["excluded"], "copy_permission_unknown")

    def test_invalid_page_arguments_raise(self):
        with tempfile.TemporaryDirectory() as tmp:
            pdf = os.path.join(tmp, "manual.pdf")
            build_pdf(pdf, [{"text": ["calibration procedure"]}])
            with self.assertRaises(ValueError):
                metrics.derive_reference_queries(pdf, [0])
            with self.assertRaises(ValueError):
                metrics.derive_reference_queries(pdf, [1, 1])
            with self.assertRaises(ValueError):
                metrics.derive_reference_queries(pdf, [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
