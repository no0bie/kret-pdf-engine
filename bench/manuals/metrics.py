#!/usr/bin/env python3
"""Independent reference-quality metrics for rendered manual pages.

The reference side is produced only by Poppler's command line tools
(``pdftoppm`` and ``pdftotext``), never by the in-tree engine.  The candidate
side is the PNG render and plain-text extract handed in by the caller.

Entry point
-----------
``compare(pdf_path, page_number, png_path, txt_path)`` compares one 1-based
page and returns a JSON-serialisable ``dict`` (it never raises for missing
files, broken images or Poppler failures; those are reported in the result).
Only invalid arguments raise ``ValueError``.

``derive_reference_queries(pdf_path, pages)`` is the independent search
oracle: it picks deterministic query tokens from Poppler ``pdftotext`` page
text (``reference_query_terms`` normalises, ranks unique-then-long tokens and
drops short, numeric and letterless tokens).  It enforces copy rights itself:
unless ``pdf_text_permission`` returns ``True`` the PDF is never passed to
``pdftotext`` and every page is returned excluded.  Per-page exclusions are
explicit (no reference text, no eligible token, Poppler error); the function
does not raise for Poppler problems.

Primary metrics (always present as keys, numeric on success)
------------------------------------------------------------
``mae``
    Mean absolute grayscale error between the Poppler reference render and
    the candidate PNG, in gray levels ``0..255`` (0.0 = identical).  The
    reference is rendered with
    ``pdftoppm -singlefile -cropbox -scale-to <long_edge> -png`` (default
    ``CANDIDATE_LONG_EDGE = 1200`` for the page's longer side): the frame is
    the page's CropBox, honouring /Rotate, which is the frame the engine
    worker renders.  Alpha is flattened onto white.  ``None`` when either
    image is unavailable or when the frames are incompatible (below).

``cer``
    Character error rate: Levenshtein edit distance between the normalised
    candidate text and the normalised reference text divided by the number of
    reference characters.  It is a fraction: 0.0 means identical, 1.0 means
    every reference character is wrong.  Values above 1.0 are possible when
    the candidate inserted more characters than the reference length.  If the
    reference text is empty the value is 0.0 when the candidate is empty too
    and 1.0 otherwise.  ``None`` when either text is unavailable, or when text
    comparison is skipped because the PDF does not permit text extraction
    (see "Copy-restricted PDFs").

Reference frame and aspect mismatches
-------------------------------------
The candidate frame is compared with the reference frame before any MAE is
computed: ``ref_size``, ``cand_size``, ``ref_aspect``, ``cand_aspect`` and the
relative ``aspect_delta`` are always reported once both images are known.
Candidates within one pixel of the reference width and height are the same
frame.  Otherwise, if the aspect ratios differ by more than
``ASPECT_RATIO_TOLERANCE`` (2 %), the candidate is a different page geometry
(for example a MediaBox render of a page whose CropBox is smaller, or Letter
against A4): the result sets ``frame_mismatch = True``, adds a descriptive
``errors`` entry, leaves ``mae`` as ``None`` and does **not** resize the image,
so a distorted frame can never produce an artificially low MAE.  Only a
candidate with the same aspect ratio at a different scale (for example a
2400 px render) is resized to the reference frame with Lanczos, in which case
``candidate_resized`` is true.  ``ok`` is false on a frame mismatch.

Copy-restricted PDFs (``copy:no``)
----------------------------------
``pdf_text_permission(pdf_path)`` reads the PDF encryption dictionary and
returns whether the ``/P`` copy bit allows text extraction.  When the
document forbids copying (the bit is clear), a renderer may legitimately
refuse text extraction, so demanding a candidate TXT would punish it for
obeying the permission: ``compare`` then skips CER by default instead of
calling it a failure.  The result reports ``text_permitted = False``,
``text_skipped = True``, ``text_skip_reason`` (human readable),
``cer = None`` and no ``errors`` entry (only an informational ``warnings``
note naming the skip); ``pdftotext`` is not run and ``txt_path`` is not read
at all (so it may be missing).  ``ok`` does not depend on the skipped CER.  ``text_allowed=True`` forces the comparison anyway and
``text_allowed=False`` skips it unconditionally.  An encrypted PDF whose
``/P`` flags cannot be located yields ``text_permitted = None`` and is
treated as permitted, as are unencrypted PDFs (``text_permitted = True``).

``missing_glyphs``
    Count of missing-glyph defects in the candidate page: candidate-only
    visual tofu boxes.  A hollow box detected on the candidate PNG is first
    correlated with the Poppler reference render at the corresponding page
    position; boxes also present in the reference (same page artwork or a
    font defect shared with the reference) are not candidate defects and are
    discounted.  Only boxes with no matching reference box remain.  When the
    candidate PNG cannot be analysed, candidate text markers (``U+FFFD``
    REPLACEMENT CHARACTER, ``U+25A1`` WHITE SQUARE) are used as a proxy.

``missing_glyphs_visual`` / ``missing_glyphs_candidate_only`` /
``missing_glyphs_reference_correlated`` / ``missing_glyphs_proxy``
    ``missing_glyphs_visual`` is the raw number of tofu boxes detected in the
    candidate PNG before any reference comparison.
    ``missing_glyphs_reference_correlated`` is how many of those matched a
    tofu box in the corresponding Poppler reference region and were
    discounted; ``missing_glyphs_candidate_only`` is the remainder and is the
    value of ``missing_glyphs`` when the source is ``visual``
    (``candidate_only + reference_correlated == visual``).
    ``missing_glyphs_proxy`` is the text-marker count only when the text
    fallback supplied ``missing_glyphs`` (source ``text_proxy``); otherwise
    it is ``None``.  ``missing_glyphs_text`` always reports the raw candidate
    text marker count when the candidate text was readable.  If the reference
    render is unavailable or its frame does not match the candidate, no box
    can be correlated and all raw candidate boxes stay candidate-only.

``missing_glyphs_is_proxy`` / ``missing_glyphs_source``
    Whether ``missing_glyphs`` came from the visual detector
    (``source == "visual"``, ``is_proxy is False``) or from the text fallback
    (``source == "text_proxy"``, ``is_proxy is True``).  ``source == "none"``
    with ``missing_glyphs is None`` means neither candidate artefact was
    readable.

Text normalisation (``normalize_text``)
---------------------------------------
NFKC, removal of soft hyphens / zero-width and other format characters
(including BOM and directional marks), every remaining whitespace or control
character collapsed to a single space, leading and trailing space stripped.
Line-break and layout differences between extractors therefore do not count
as errors.

Bounded work
------------
* ``levenshtein_distance`` is Myers' bit-parallel algorithm (O(n*m/word)
  with big-int words, O(alphabet) memory), not a quadratic Python DP.
* Both normalised texts are cut to ``max_chars`` characters before the edit
  distance (``text_truncated`` is then true and a warning is added).
* Candidate text files are read up to ``MAX_TXT_BYTES`` bytes.
* Candidate images with more than ``MAX_CANDIDATE_PIXELS`` pixels are
  rejected before decoding.
* The tofu detector works on horizontal ink runs (run-length connected
  components) and gives up with ``complete = False`` past ``MAX_INK_RUNS``.
* Every Poppler call has a timeout (``DEFAULT_TIMEOUT_S`` by default).

Empty and failed pages
----------------------
* Out-of-range page numbers, unreadable PDFs, missing Poppler binaries,
  timeouts and non-zero exits are recorded in ``errors``; the affected metric
  is ``None`` and ``ok`` is false.
* A candidate file that does not exist, or a PNG that cannot be decoded, is
  recorded the same way; the remaining metric is still computed.
* An empty (blank) candidate image is a valid comparison: it yields a numeric
  ``mae`` (when the frame matches) and the ``cand_ink_fraction`` diagnostic
  is 0.0.
* A page without a text layer yields an empty reference text; CER still has a
  value as described above.
* ``ok`` is true exactly when ``mae`` is numeric, there are no ``errors``,
  and either ``cer`` is numeric or text comparison was intentionally skipped
  for a copy-restricted PDF (``text_skipped``).  All other keys are
  diagnostics and never reset ``ok``.

The module only needs Pillow and the standard library at runtime, plus the
``pdftoppm`` and ``pdftotext`` binaries on ``PATH``.

CLI: ``python3 bench/manuals/metrics.py PDF PAGE PNG TXT [--long-edge N]
[--ink-threshold N] [--skip-text]`` prints the result dict as JSON and exits
0 when ``ok`` is true, 1 otherwise.
"""

from __future__ import annotations

import json
import mmap
import os
import re
import subprocess
import sys
import tempfile
import unicodedata
from array import array
from collections import Counter

try:
    from PIL import Image, ImageChops, ImageStat
except ImportError as _exc:  # pragma: no cover - exercised only without Pillow
    Image = None
    _PIL_IMPORT_ERROR = _exc
else:
    _PIL_IMPORT_ERROR = None

__all__ = [
    "SCHEMA_VERSION",
    "CANDIDATE_LONG_EDGE",
    "TEXT_MISSING_GLYPH_MARKERS",
    "normalize_text",
    "levenshtein_distance",
    "character_error_rate",
    "mean_absolute_error",
    "detect_missing_glyph_boxes",
    "pdf_text_permission",
    "reference_query_terms",
    "derive_reference_queries",
    "compare",
]

# --------------------------------------------------------------------------
# Constants
# --------------------------------------------------------------------------

SCHEMA_VERSION = 1

#: Long edge (pixels) candidates are rendered at, and the default long edge
#: of the Poppler reference render.
CANDIDATE_LONG_EDGE = 1200

#: Bounds of ``mae`` (gray levels).
MAE_MIN = 0.0
MAE_MAX = 255.0

#: Character cap applied to each normalised text before the edit distance.
MAX_CER_CHARS = 20_000

#: Byte cap applied when reading a text extract from disk.
MAX_TXT_BYTES = 8 * 1024 * 1024

#: Pixel cap for the candidate PNG (a 1200-px long edge page is ~2 Mpx).
MAX_CANDIDATE_PIXELS = 30_000_000

#: Relative difference between the candidate and reference aspect ratios that
#: still counts as the same page frame.  Candidates within one pixel of the
#: reference width and height are always the same frame; otherwise the ratio
#: must agree to within this fraction, so an ordinary 1 px rounding of a
#: 1200 px reference long edge (about 0.1 %) never trips it, while a render of
#: a different page box (MediaBox versus CropBox, Letter versus A4) does.
#: When the frame differs the candidate is NOT resized and ``mae`` is None.
ASPECT_RATIO_TOLERANCE = 0.02

#: Accepted range for the ``long_edge`` argument.
MIN_LONG_EDGE = 16
MAX_LONG_EDGE = 8000

#: Timeout in seconds for each Poppler invocation.
DEFAULT_TIMEOUT_S = 120.0

#: Maximum length of Poppler stderr text copied into error messages.
POPPLER_STDERR_CHARS = 400

#: Candidate text markers treated as missing-glyph proxies.
TEXT_MISSING_GLYPH_MARKERS = ("\ufffd", "\u25a1")

# Bit 5 (value 16) of the /P flags of a PDF encryption dictionary: "copy or
# otherwise extract text and graphics".  When it is clear the document forbids
# text extraction, so CER is skipped instead of demanding a candidate TXT.
COPY_PERMISSION_BIT = 16

#: Reference-derived search queries (the engine-search recall metric).  Terms
#: are selected independently from Poppler's pdftotext output for the page,
#: never from the candidate engine's own extraction.  Short tokens (len < 4),
#: pure numbers, and overly long garbage tokens are skipped; up to three
#: distinct tokens are used per page, preferring tokens that occur once on the
#: page and then longer tokens.  Keep these values in sync with the policy
#: recorded in report.json (reference_query_policy).
SEARCH_QUERY_MIN_LENGTH = 4
SEARCH_QUERY_MAX_CHARS = 64
SEARCH_QUERY_MAX_PER_PAGE = 3

_QUERY_WORD_RE = re.compile(r"[^\W_]+", re.UNICODE)

# Characters removed outright by ``normalize_text``: soft hyphen, zero-width
# space / non-joiner / joiner / word joiner, BOM, Mongolian vowel separator,
# variation selectors.
_DROPPED_CHARS = "\u00ad\u200b\u200c\u200d\u2060\ufeff\u180e\ufe0e\ufe0f"

# --------------------------------------------------------------------------
# Tofu detector tuning
# --------------------------------------------------------------------------

#: Gray level at or below which a candidate pixel counts as ink for the tofu
#: detector (0 = black, 255 = white).
INK_THRESHOLD = 160

#: Gray level at or below which a pixel counts as ink for the
#: ``ref_ink_fraction`` / ``cand_ink_fraction`` diagnostics.
INK_FRACTION_LEVEL = 200

#: Stop the run-length scan after this many ink runs (pathological images).
MAX_INK_RUNS = 300_000

#: Report at most this many tofu boxes in the result (the count is complete).
MAX_REPORTED_BOXES = 50

#: Plausible tofu-box geometry as a function of the image size.  A hollow
#: rectangle only counts when its height is within these bounds, its width is
#: not wider than ``max_width_fraction`` of the image and its width/height
#: ratio is within ``[min_aspect, max_aspect]``.
TOFU_MIN_HEIGHT_PX = 8
TOFU_MAX_HEIGHT_FRACTION = 0.08
TOFU_MAX_WIDTH_FRACTION = 0.15
TOFU_MIN_ASPECT = 0.25
TOFU_MAX_ASPECT = 2.5

#: An edge row of a candidate box may start/end this many pixels away from
#: the component's bounding box (anti-aliasing tolerance).
TOFU_EDGE_TOLERANCE_PX = 1

#: Largest stroke width of a tofu box, as a fraction of its shorter side
#: (with a floor of 2 pixels).
TOFU_MAX_STROKE_FRACTION = 0.30

#: Photometric checks that keep tiny rounded glyphs (``o``, ``O``, ``0`` at
#: small pixel sizes) from passing as rectangles: the darkest ink of each
#: side stroke must be uniform along the side to within this many gray
#: levels, and the four bounding-box corners must not all be lighter than
#: ``max(TOFU_CORNER_LIGHT_LEVEL, darkest stroke + TOFU_CORNER_LIGHT_MARGIN)``
#: (a rectangle's corner pixels belong to both bars; a ring's are empty).
TOFU_MAX_STROKE_GRAY_SPREAD = 48
TOFU_CORNER_LIGHT_LEVEL = 215
TOFU_CORNER_LIGHT_MARGIN = 40

#: A candidate tofu box is discounted as reference-correlated when the Poppler
#: reference render has a corresponding hollow rectangle at the same page
#: position.  The candidate box is mapped into reference pixels; a pair needs
#: at least this intersection-over-union AND its centres must lie within
#: ``TOFU_REFERENCE_MAX_CENTER_DISTANCE`` reference pixels.  The centre guard
#: stops a small box nested inside a larger unrelated rectangle from matching,
#: while the IoU tolerance absorbs the one-pixel frame rounding and slight
#: rasterisation differences between the candidate and Poppler.
TOFU_REFERENCE_MIN_IOU = 0.25
TOFU_REFERENCE_MAX_CENTER_DISTANCE = 3.0

_RUN_RE = re.compile(rb"\xff+")
_RECT_LABELS = re.compile(r"F+S+F+")


# --------------------------------------------------------------------------
# Pillow helpers
# --------------------------------------------------------------------------


def _require_pillow():
    if Image is None:  # pragma: no cover - only without Pillow installed
        raise ImportError(
            "bench/manuals/metrics.py needs Pillow (Pillow import failed: %s)"
            % (_PIL_IMPORT_ERROR,)
        )


def _lanczos():
    resampling = getattr(Image, "Resampling", Image)
    return resampling.LANCZOS


def _to_gray(image):
    """Return a new 8-bit grayscale (``L``) image.

    Transparent images are composited onto white first so that transparent
    pixels read as blank paper instead of black.  The input image is never
    returned, so callers may close it.
    """
    _require_pillow()
    if not isinstance(image, Image.Image):
        raise TypeError("expected a PIL image, got %r" % (type(image).__name__,))
    if "A" in image.getbands() or (
        image.mode == "P" and "transparency" in image.info
    ):
        rgba = image.convert("RGBA")
        canvas = Image.new("RGB", rgba.size, (255, 255, 255))
        canvas.paste(rgba, mask=rgba.getchannel("A"))
        return canvas.convert("L")
    return image.convert("L")


def _as_gray(image):
    """Like ``_to_gray`` but avoids a copy when the image already is ``L``."""
    if isinstance(image, Image.Image) and image.mode == "L":
        return image
    return _to_gray(image)


# --------------------------------------------------------------------------
# Text normalisation and CER
# --------------------------------------------------------------------------


def normalize_text(text):
    """Normalise extracted page text for CER comparison.

    NFKC (ligatures such as ``fi`` become two letters, full-width forms and
    compatibility characters become their canonical form), invisible format
    characters removed, and every remaining whitespace / control / separator
    character collapsed to one plain space with the ends stripped.
    """
    if not isinstance(text, str):
        raise TypeError("normalize_text expects str, got %r" % (type(text).__name__,))
    text = unicodedata.normalize("NFKC", text)
    out = []
    for ch in text:
        if ch in _DROPPED_CHARS:
            continue
        if ch.isspace():
            out.append(" ")
            continue
        category = unicodedata.category(ch)
        if category in ("Cc", "Cf", "Zl", "Zp", "Zs"):
            out.append(" ")
        else:
            out.append(ch)
    return " ".join("".join(out).split())


def levenshtein_distance(a, b):
    """Exact unit-cost Levenshtein distance between two strings.

    Myers' bit-parallel algorithm: the DP column of the classic quadratic
    algorithm is kept as one Python integer, so the cost is
    O(len(text) * ceil(len(pattern) / word bits)) with C-speed big-int
    operations and O(len(pattern)) bits of common state instead of an
    ``O(n * m)`` table.  The shorter string is used as the pattern.
    """
    if a == b:
        return 0
    if not a:
        return len(b)
    if not b:
        return len(a)
    if len(a) > len(b):
        a, b = b, a
    m = len(a)
    peq = {}
    for i, ch in enumerate(a):
        peq[ch] = peq.get(ch, 0) | (1 << i)
    all_bits = (1 << m) - 1
    top_bit = 1 << (m - 1)
    vp = all_bits
    vn = 0
    score = m
    for ch in b:
        eq = peq.get(ch, 0)
        xv = eq | vn
        xh = ((((eq & vp) + vp) ^ vp) | eq) & all_bits
        ph = (vn | ~(xh | vp)) & all_bits
        mh = vp & xh
        if ph & top_bit:
            score += 1
        elif mh & top_bit:
            score -= 1
        ph = ((ph << 1) | 1) & all_bits
        mh = (mh << 1) & all_bits
        vp = (mh | ~(xv | ph)) & all_bits
        vn = ph & xv
    return score


def _cer_details(ref_norm, cand_norm, max_chars=MAX_CER_CHARS):
    """CER internals on already normalised texts (see ``character_error_rate``)."""
    truncated = False
    if len(ref_norm) > max_chars:
        ref_norm = ref_norm[:max_chars]
        truncated = True
    if len(cand_norm) > max_chars:
        cand_norm = cand_norm[:max_chars]
        truncated = True
    ref_chars = len(ref_norm)
    cand_chars = len(cand_norm)
    if ref_chars == 0:
        distance = cand_chars
        cer = 0.0 if cand_chars == 0 else 1.0
    else:
        distance = levenshtein_distance(ref_norm, cand_norm)
        cer = distance / ref_chars
    return {
        "cer": cer,
        "edit_distance": distance,
        "ref_chars": ref_chars,
        "cand_chars": cand_chars,
        "truncated": truncated,
    }


def character_error_rate(reference, candidate, *, max_chars=MAX_CER_CHARS):
    """CER between two raw texts (normalised here), as a fraction.

    0.0 = identical, 1.0 = every reference character wrong; values above 1.0
    mean the candidate inserted more characters than the reference length.
    Empty reference: 0.0 if the candidate is empty too, 1.0 otherwise.  Both
    texts are cut to ``max_chars`` characters before the distance is computed.
    """
    if isinstance(max_chars, bool) or not isinstance(max_chars, int) or max_chars < 1:
        raise ValueError("max_chars must be a positive integer, got %r" % (max_chars,))
    ref_norm = normalize_text(reference)
    cand_norm = normalize_text(candidate)
    return _cer_details(ref_norm, cand_norm, max_chars)["cer"]


# --------------------------------------------------------------------------
# Image comparison
# --------------------------------------------------------------------------


def mean_absolute_error(reference, candidate):
    """Mean absolute grayscale difference in ``0..255`` between two images.

    ``reference`` and ``candidate`` are PIL images (anything Pillow can
    convert to 8-bit grayscale; alpha is flattened onto white).  If their
    sizes differ the candidate is resized to the reference size with Lanczos.
    """
    _require_pillow()
    ref = _as_gray(reference)
    cand = _as_gray(candidate)
    width, height = ref.size
    if width <= 0 or height <= 0:
        raise ValueError("reference image is empty")
    if cand.size != ref.size:
        cand = cand.resize(ref.size, _lanczos())
    diff = ImageChops.difference(ref, cand)
    return float(round(ImageStat.Stat(diff).mean[0], 4))


def _ink_fraction(gray, level=INK_FRACTION_LEVEL):
    """Fraction of pixels at or below ``level`` (diagnostic, 0.0 = blank)."""
    width, height = gray.size
    total = width * height
    if total <= 0:
        return None
    hist = gray.histogram()
    return round(sum(hist[: level + 1]) / total, 6)


# --------------------------------------------------------------------------
# Visual tofu detection
# --------------------------------------------------------------------------


def _uf_find(parent, i):
    while parent[i] != i:
        parent[i] = parent[parent[i]]
        i = parent[i]
    return i


def _uf_union(parent, sizes, a, b):
    ra = _uf_find(parent, a)
    rb = _uf_find(parent, b)
    if ra == rb:
        return
    if sizes[ra] < sizes[rb]:
        ra, rb = rb, ra
    parent[rb] = ra
    sizes[ra] += sizes[rb]


def _hollow_rectangle_sides(rowmap, x0, x1, y0, y1, tolerance):
    """Return the side-stroke rows when the runs trace a hollow rectangle.

    ``rowmap`` maps each scan row ``y0..y1`` to the component's ink runs
    ``[(start, end), ...]`` (inclusive, sorted).  Reading top to bottom, the
    rows must be: one or more full-width rows (the top bar, one run spanning
    the bounding box), then rows with exactly two runs hugging the left and
    right edges (the side strokes, each no wider than ``max_stroke``), then
    one or more full-width rows (the bottom bar).  Every row in ``y0..y1``
    must exist, so the interior is guaranteed to be empty.

    Returns the list of ``(y, left_run, right_run)`` tuples for the side
    rows, or ``None`` when the shape is not such a rectangle.
    """
    width = x1 - x0 + 1
    height = y1 - y0 + 1
    max_stroke = max(2, int(round(TOFU_MAX_STROKE_FRACTION * min(width, height))))
    labels = []
    sides = []
    for y in range(y0, y1 + 1):
        runs = rowmap.get(y)
        if not runs:
            return None
        if len(runs) == 1:
            a, b = runs[0]
            if a > x0 + tolerance or b < x1 - tolerance:
                return None
            labels.append("F")
        elif len(runs) == 2:
            (a1, b1), (a2, b2) = runs
            if a1 > x0 + tolerance or b2 < x1 - tolerance or b1 >= a2:
                return None
            if (b1 - a1 + 1) > max_stroke or (b2 - a2 + 1) > max_stroke:
                return None
            labels.append("S")
            sides.append((y, runs[0], runs[1]))
        else:
            return None
    if _RECT_LABELS.fullmatch("".join(labels)) is None:
        return None
    return sides


def _is_hollow_rectangle(rowmap, x0, x1, y0, y1, tolerance):
    """True when the component's runs trace an axis-aligned hollow rectangle.

    Geometry only; see ``_hollow_rectangle_sides``.  Rounded letters such as
    ``O`` and ``0`` fail at normal sizes because their top rows do not reach
    the bounding-box corners; solid or single-stroke shapes fail because they
    have no two-stroke rows or no full rows.
    """
    return _hollow_rectangle_sides(rowmap, x0, x1, y0, y1, tolerance) is not None


def _strokes_look_rectangular(px, x0, y0, x1, y1, sides):
    """Photometric confirmation for a geometric hollow rectangle.

    ``px`` is the grayscale pixel access of the image the ink mask came from
    and ``sides`` the side rows returned by ``_hollow_rectangle_sides``.
    Tiny rounded glyphs (``o``, ``O``, ``0``, ``%`` at small pixel sizes) are
    rasterised as square-ish rings that can pass the run geometry; they are
    told apart because the darkest ink of a ring's left/right stroke varies
    strongly along the side and the ring's corners are empty (light), while a
    rectangle's side strokes keep one darkness from top to bottom and its
    corner pixels belong to the bars.
    """
    left = []
    right = []
    for y, (a1, b1), (a2, b2) in sides:
        left.append(min(px[x, y] for x in range(a1, b1 + 1)))
        right.append(min(px[x, y] for x in range(a2, b2 + 1)))
    if max(left) - min(left) > TOFU_MAX_STROKE_GRAY_SPREAD:
        return False
    if max(right) - min(right) > TOFU_MAX_STROKE_GRAY_SPREAD:
        return False
    stroke_darkest = max(max(left), max(right))
    corner_lightest = min(px[x0, y0], px[x1, y0], px[x0, y1], px[x1, y1])
    limit = max(TOFU_CORNER_LIGHT_LEVEL, stroke_darkest + TOFU_CORNER_LIGHT_MARGIN)
    return not corner_lightest > limit


def detect_missing_glyph_boxes(
    image,
    *,
    ink_threshold=INK_THRESHOLD,
    max_runs=MAX_INK_RUNS,
    max_boxes=MAX_REPORTED_BOXES,
    min_height=TOFU_MIN_HEIGHT_PX,
    max_height_fraction=TOFU_MAX_HEIGHT_FRACTION,
    max_width_fraction=TOFU_MAX_WIDTH_FRACTION,
    min_aspect=TOFU_MIN_ASPECT,
    max_aspect=TOFU_MAX_ASPECT,
    tolerance=TOFU_EDGE_TOLERANCE_PX,
):
    """Find tofu boxes (hollow rectangles drawn for missing glyphs) in an image.

    ``image`` is a PIL image (converted to grayscale, alpha flattened onto
    white).  Pixels at or below ``ink_threshold`` are ink.  Connected
    components are built from horizontal ink runs (run-length union-find), so
    the cost is proportional to the number of runs rather than the number of
    pixels.  A component is a tofu box when it is an isolated, axis-aligned
    hollow rectangle: full-width top and bottom bars, two narrow side strokes
    and an empty interior (see ``_is_hollow_rectangle``), and its bounding box
    is within the plausible glyph-size limits (``min_height`` pixels to
    ``max_height_fraction`` of the image height, at most
    ``max_width_fraction`` of the image width, aspect ratio in
    ``[min_aspect, max_aspect]``).

    Returns ``{"count": int, "boxes": [[x0, y0, x1, y1], ...], "complete": bool}``.
    Box coordinates are inclusive pixel indices.  ``boxes`` holds at most
    ``max_boxes`` entries while ``count`` is the full total.  ``complete`` is
    false when the image exceeded ``max_runs`` ink runs; the scan stopped
    there and the counts are only partial, so callers must not trust them.

    This is a geometric heuristic, not OCR.  Glyphs that are themselves
    hollow rectangles (for example the CJK ideograph ``口``) and small framed
    boxes in line art look like tofu and are counted; rounded or crossed
    missing-glyph shapes are not detected.  Candidate text markers
    (``U+FFFD``) cover the cases the geometry misses.
    """
    _require_pillow()
    if not isinstance(image, Image.Image):
        raise TypeError("expected a PIL image, got %r" % (type(image).__name__,))
    gray = _as_gray(image)
    width, height = gray.size
    if width < 3 or height < 3:
        return {"count": 0, "boxes": [], "complete": True}
    threshold = int(ink_threshold)
    threshold = 0 if threshold < 0 else 255 if threshold > 255 else threshold
    max_runs = int(max_runs)
    max_boxes = max(0, int(max_boxes))

    mask = gray.point([255 if value <= threshold else 0 for value in range(256)])
    data = mask.tobytes()
    del mask

    xs0 = array("i")
    xs1 = array("i")
    ys = array("i")
    parent = array("i")
    sizes = array("i")
    prev = []
    too_complex = False
    for y in range(height):
        row = data[y * width:(y + 1) * width]
        cur = []
        for match in _RUN_RE.finditer(row):
            idx = len(xs0)
            if idx >= max_runs:
                too_complex = True
                break
            a = match.start()
            b = match.end() - 1
            xs0.append(a)
            xs1.append(b)
            ys.append(y)
            parent.append(idx)
            sizes.append(1)
            cur.append((a, b, idx))
        if too_complex:
            break
        if cur and prev:
            i = 0
            n_prev = len(prev)
            for a, b, idx in cur:
                while i < n_prev and prev[i][1] < a:
                    i += 1
                k = i
                while k < n_prev and prev[k][0] <= b:
                    _uf_union(parent, sizes, idx, prev[k][2])
                    k += 1
        prev = cur
    del data

    members = {}
    for idx in range(len(xs0)):
        root = _uf_find(parent, idx)
        members.setdefault(root, []).append(idx)

    min_h = max(3, int(min_height))
    max_h = max(min_h, int(max_height_fraction * height))
    max_w = int(max_width_fraction * width)
    gray_px = gray.load()

    count = 0
    boxes = []
    for idxs in members.values():
        bx0 = width
        bx1 = -1
        by0 = height
        by1 = -1
        for idx in idxs:
            a = xs0[idx]
            b = xs1[idx]
            y = ys[idx]
            if a < bx0:
                bx0 = a
            if b > bx1:
                bx1 = b
            if y < by0:
                by0 = y
            if y > by1:
                by1 = y
        box_h = by1 - by0 + 1
        box_w = bx1 - bx0 + 1
        if box_h < min_h or box_h > max_h or box_w < 3 or box_w > max_w:
            continue
        aspect = box_w / box_h
        if aspect < min_aspect or aspect > max_aspect:
            continue
        rowmap = {}
        for idx in idxs:
            rowmap.setdefault(ys[idx], []).append((xs0[idx], xs1[idx]))
        sides = _hollow_rectangle_sides(rowmap, bx0, bx1, by0, by1, tolerance)
        if sides and _strokes_look_rectangular(gray_px, bx0, by0, bx1, by1, sides):
            count += 1
            if len(boxes) < max_boxes:
                boxes.append([int(bx0), int(by0), int(bx1), int(by1)])
    return {"count": count, "boxes": boxes, "complete": not too_complex}


def _correlate_tofu_boxes(
    candidate_boxes,
    reference_boxes,
    candidate_size,
    reference_size,
    *,
    min_iou=TOFU_REFERENCE_MIN_IOU,
    max_center_distance=TOFU_REFERENCE_MAX_CENTER_DISTANCE,
):
    """Split candidate boxes into candidate-only and reference-correlated.

    Both box lists use inclusive ``[x0, y0, x1, y1]`` pixel indices in their
    own image.  Candidate boxes are mapped into reference pixel coordinates
    (the page frames can differ by a pixel of rounding or by a uniform render
    scale), then matched one-to-one against reference boxes.  Matching is
    greedy: highest intersection-over-union first, nearest centre as tie
    breaker.  A pair must reach ``min_iou`` and its centres must be within
    ``max_center_distance`` reference pixels.

    Returns ``(candidate_only_boxes, correlated_count)``.  Boxes in the first
    list keep their original candidate coordinates.  A reference that has no
    hollow rectangle at a candidate box's position leaves that box in the
    candidate-only list, which is the evidence of a missing glyph the
    reference does not contain.
    """
    cand_w, cand_h = candidate_size
    ref_w, ref_h = reference_size
    if not candidate_boxes or not reference_boxes or cand_w <= 0 or cand_h <= 0 or ref_w <= 0 or ref_h <= 0:
        return list(candidate_boxes), 0
    sx = ref_w / float(cand_w)
    sy = ref_h / float(cand_h)
    refs = []
    for rx0, ry0, rx1, ry1 in reference_boxes:
        x0 = float(rx0)
        y0 = float(ry0)
        x1 = float(rx1) + 1.0
        y1 = float(ry1) + 1.0
        refs.append((x0, y0, x1, y1, (x0 + x1) / 2.0, (y0 + y1) / 2.0))

    pairs = []
    for ci, (cx0, cy0, cx1, cy1) in enumerate(candidate_boxes):
        # Map the half-open pixel extent to reference pixels.  Using the
        # extent rather than just the centre keeps different-sized boxes
        # from matching merely because they are near each other.
        x0 = cx0 * sx
        y0 = cy0 * sy
        x1 = (float(cx1) + 1.0) * sx
        y1 = (float(cy1) + 1.0) * sy
        cx = (x0 + x1) / 2.0
        cy = (y0 + y1) / 2.0
        area_c = (x1 - x0) * (y1 - y0)
        for ri, (rx0, ry0, rx1, ry1, rcx, rcy) in enumerate(refs):
            dx = cx - rcx
            dy = cy - rcy
            distance = (dx * dx + dy * dy) ** 0.5
            if distance > max_center_distance:
                continue
            ix0 = max(x0, rx0)
            iy0 = max(y0, ry0)
            ix1 = min(x1, rx1)
            iy1 = min(y1, ry1)
            if ix1 <= ix0 or iy1 <= iy0:
                continue
            inter = (ix1 - ix0) * (iy1 - iy0)
            area_r = (rx1 - rx0) * (ry1 - ry0)
            union = area_c + area_r - inter
            iou = inter / union if union > 0.0 else 0.0
            if iou >= min_iou:
                pairs.append((-iou, distance, ci, ri))
    pairs.sort()
    matched_candidate = set()
    matched_reference = set()
    for _neg_iou, _distance, ci, ri in pairs:
        if ci in matched_candidate or ri in matched_reference:
            continue
        matched_candidate.add(ci)
        matched_reference.add(ri)
    candidate_only = [
        box for idx, box in enumerate(candidate_boxes) if idx not in matched_candidate
    ]
    return candidate_only, len(matched_candidate)


# --------------------------------------------------------------------------
# File / Poppler helpers
# --------------------------------------------------------------------------


def _short(text):
    text = " ".join((text or "").split())
    if len(text) > POPPLER_STDERR_CHARS:
        text = text[: POPPLER_STDERR_CHARS - 3] + "..."
    return text


def _run_tool(cmd, timeout):
    """Run a Poppler command.  Returns ``(returncode, stderr, error)``.

    ``returncode`` is None and ``error`` describes the problem when the tool
    could not be started or timed out.  stdout is discarded (both tools write
    to files here) and stderr is captured, bounded and decoded leniently.
    """
    try:
        proc = subprocess.run(
            cmd,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            timeout=timeout,
            check=False,
        )
    except FileNotFoundError:
        return None, "", "%s not found on PATH" % (cmd[0],)
    except subprocess.TimeoutExpired:
        return None, "", "%s timed out after %gs" % (cmd[0], float(timeout))
    except OSError as exc:
        return None, "", "%s could not be started: %s" % (cmd[0], exc)
    stderr = (proc.stderr or b"").decode("utf-8", errors="replace")
    return proc.returncode, _short(stderr), None


def _read_text_bounded(path, max_bytes=MAX_TXT_BYTES):
    """Read a UTF-8 text file, returning ``(text, byte_truncated)``."""
    with open(path, "rb") as handle:
        raw = handle.read(max_bytes + 1)
    truncated = len(raw) > max_bytes
    if truncated:
        raw = raw[:max_bytes]
    return raw.decode("utf-8", errors="replace"), truncated


def _poppler_failure(tool, returncode, stderr, error, page):
    if error is not None:
        return "%s: %s" % (tool, error)
    detail = (" " + stderr) if stderr else ""
    return "%s exited with status %d for page %d:%s" % (tool, returncode, page, detail)


# --------------------------------------------------------------------------
# PDF permissions (copy:no documents)
# --------------------------------------------------------------------------


_PDF_STRING_OR_HEX = re.compile(rb"\((?:\\.|[^\\()])*\)|<[0-9A-Fa-f\s]*>", re.DOTALL)


def _p_flag_in(chunk):
    """Integer ``/P`` flags of an encryption dictionary chunk, or ``None``.

    Literal ``(...)`` and hex ``<...>`` string values are blanked out first,
    so binary bytes inside the ``/O`` and ``/U`` hashes can never be mistaken
    for the ``/P`` key.
    """
    blank = _PDF_STRING_OR_HEX.sub(b" ", chunk)
    m = re.search(rb"/P\s*([+-]?\d+)", blank)
    return None if m is None else int(m.group(1))


def _pdf_text_permission_bytes(data):
    """Worker for ``pdf_text_permission`` on the whole file bytes."""
    if not data:
        return None, "PDF file is empty"
    m = re.search(rb"/Encrypt\s+(?:(\d+)\s+(\d+)\s+R\b|<<)", data)
    if m is None:
        return True, "PDF is not encrypted"
    if m.group(1) is not None:
        # Indirect encryption dictionary: locate "N G obj" and read up to endobj.
        num, gen = int(m.group(1)), int(m.group(2))
        obj = re.search(rb"(?<![0-9])%d\s+%d\s+obj\b" % (num, gen), data)
        if obj is None:
            return None, "PDF is encrypted but its /Encrypt object was not found"
        start = obj.end()
        end = data.find(b"endobj", start)
        chunk = bytes(data[start:end if end != -1 else len(data)][:65536])
    else:
        # Inline encryption dictionary: from "<<" to the closing ">>".
        start = m.end() - 2
        end = data.find(b">>", start + 2)
        chunk = bytes(data[start:end + 2 if end != -1 else len(data)][:65536])
    flags = _p_flag_in(chunk)
    if flags is None:
        return None, "PDF is encrypted but its /P permission flags were not found"
    if flags & COPY_PERMISSION_BIT:
        return True, "PDF encryption allows copying text (/P copy bit is set)"
    return False, "PDF encryption forbids copying text (/P copy bit is clear)"


def pdf_text_permission(pdf_path):
    """Text-extraction permission derived from the PDF's encryption dictionary.

    Returns ``(permitted, reason)``:

    * ``(True, ...)``: the file is not encrypted, or it is encrypted and the
      ``/P`` copy bit (bit 5, value 16) is set, so extraction is permitted.
    * ``(False, ...)``: the file is encrypted and the ``/P`` copy bit is
      clear: the document forbids copying text out (a ``copy:no`` PDF).
    * ``(None, ...)``: the state could not be determined (unreadable or empty
      file, ``/Encrypt`` present but its dictionary or ``/P`` flags not
      found).  Callers must treat this as "not known to be forbidden".

    This is a byte-level scan for ``/Encrypt`` in the trailer, the referenced
    encryption object (or inline dictionary) and its ``/P`` integer; nothing
    is decrypted and the PDF is never modified.  Encryption dictionaries are
    plain top-level objects, which is why no xref parsing is needed.
    """
    path = _check_path("pdf_path", pdf_path)
    try:
        with open(path, "rb") as fh:
            try:
                data = mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ)
            except (ValueError, OSError):
                # Empty file (mmap cannot map it) or a non-mappable special file.
                data = fh.read()
            try:
                return _pdf_text_permission_bytes(data)
            finally:
                if isinstance(data, mmap.mmap):
                    data.close()
    except OSError as exc:
        return None, "cannot read PDF (%s)" % (exc,)


# --------------------------------------------------------------------------
# compare
# --------------------------------------------------------------------------


def _check_int(name, value, minimum, maximum):
    if isinstance(value, bool) or not isinstance(value, int):
        raise ValueError("%s must be an integer, got %r" % (name, value))
    if value < minimum or value > maximum:
        raise ValueError("%s must be in %d..%d, got %d" % (name, minimum, maximum, value))
    return value


def _check_path(name, value):
    try:
        path = os.fspath(value)
    except TypeError:
        raise ValueError(
            "%s must be a filesystem path, got %r" % (name, type(value).__name__)
        ) from None
    if not path:
        raise ValueError("%s must not be empty" % (name,))
    return path


# --------------------------------------------------------------------------
# Reference-derived search queries (independent engine-search recall)
# --------------------------------------------------------------------------


def reference_query_terms(
    text,
    *,
    max_queries=SEARCH_QUERY_MAX_PER_PAGE,
    min_length=SEARCH_QUERY_MIN_LENGTH,
    max_length=SEARCH_QUERY_MAX_CHARS,
):
    """Pick deterministic search terms from independent reference text.

    ``text`` is a page text extract produced by Poppler ``pdftotext`` (never
    the candidate engine's output).  After ``normalize_text`` (NFKC, so
    ligatures become plain letters) the page is split into Unicode
    alphanumeric tokens.  Tokens shorter than ``min_length``, longer than
    ``max_length`` and tokens without a letter (pure numbers) are ignored.
    The remaining tokens are ranked by: occurring once on the page first,
    then longer first, then lower count, then document order; up to
    ``max_queries`` distinct case-insensitive tokens are returned verbatim
    (NFKC-normalised) for the engine's Unicode-aware search.

    The result is a list of strings, possibly empty (blank/scanned page or no
    eligible token).  Invalid arguments raise ``ValueError``.
    """
    if not isinstance(text, str):
        raise TypeError("text must be str, got %r" % (type(text).__name__,))
    for name, value, minimum in (
        ("max_queries", max_queries, 1),
        ("min_length", min_length, 1),
        ("max_length", max_length, 1),
    ):
        if isinstance(value, bool) or not isinstance(value, int) or value < minimum:
            raise ValueError("%s must be an integer >= %d, got %r" % (name, minimum, value))
    if max_length < min_length:
        raise ValueError("max_length must be >= min_length")
    norm = normalize_text(text)
    tokens = [
        token
        for token in _QUERY_WORD_RE.findall(norm)
        if min_length <= len(token) <= max_length and any(ch.isalpha() for ch in token)
    ]
    if not tokens:
        return []
    counts = Counter(token.casefold() for token in tokens)
    order = sorted(
        range(len(tokens)),
        key=lambda i: (
            0 if counts[tokens[i].casefold()] == 1 else 1,
            -len(tokens[i]),
            counts[tokens[i].casefold()],
            i,
        ),
    )
    chosen = []
    seen = set()
    for index in order:
        token = tokens[index]
        folded = token.casefold()
        if folded in seen:
            continue
        seen.add(folded)
        chosen.append(token)
        if len(chosen) >= max_queries:
            break
    return chosen


def derive_reference_queries(
    pdf_path,
    pages,
    *,
    max_queries=SEARCH_QUERY_MAX_PER_PAGE,
    min_length=SEARCH_QUERY_MIN_LENGTH,
    max_length=SEARCH_QUERY_MAX_CHARS,
    timeout=DEFAULT_TIMEOUT_S,
):
    """Derive per-page search queries from Poppler reference text.

    Copy rights are enforced here, independently of the coordinator: if
    ``pdf_text_permission(pdf_path)`` is not ``True`` the PDF is not passed to
    ``pdftotext`` at all and every requested page is excluded (reason
    ``copy_restricted`` when extraction is forbidden, or
    ``copy_permission_unknown`` when it cannot be determined).

    Returns a JSON-serialisable dict::

        {
          "permitted": True | False | None,
          "permission_reason": str,
          "pages": {
            "<page>": {
              "queries": [str, ...],     # empty when excluded
              "excluded": None | str,    # reason when queries is empty
              "error": None | str,       # Poppler failure detail
            }, ...
          },
        }

    Page exclusion reasons: ``copy_restricted``, ``copy_permission_unknown``,
    ``reference_text_error`` (pdftotext failed or timed out),
    ``no_reference_text`` (empty page text) and ``no_reference_query`` (text
    has no eligible token).  Only invalid arguments raise ``ValueError``;
    Poppler problems are reported per page.
    """
    path = _check_path("pdf_path", pdf_path)
    if isinstance(pages, (str, bytes)) or not hasattr(pages, "__iter__"):
        raise ValueError("pages must be an iterable of 1-based page numbers")
    page_list = []
    for value in pages:
        if isinstance(value, bool) or not isinstance(value, int) or value < 1:
            raise ValueError("pages must contain positive integers, got %r" % (value,))
        if value in page_list:
            raise ValueError("duplicate page %d" % (value,))
        page_list.append(value)
    if not page_list:
        raise ValueError("pages must not be empty")
    # Validate the query arguments before doing any work.
    reference_query_terms("", max_queries=max_queries, min_length=min_length, max_length=max_length)

    permitted, permission_reason = pdf_text_permission(path)
    result = {
        "permitted": permitted,
        "permission_reason": permission_reason,
        "pages": {},
    }
    doc_excluded = None
    if permitted is False:
        doc_excluded = "copy_restricted"
    elif permitted is not True:
        doc_excluded = "copy_permission_unknown"
    if doc_excluded is not None:
        for page in page_list:
            result["pages"][str(page)] = {
                "queries": [],
                "excluded": doc_excluded,
                "error": None,
            }
        return result

    with tempfile.TemporaryDirectory(prefix="bestpdf-manual-queries-") as tmpdir:
        for page in page_list:
            key = str(page)
            out_txt = os.path.join(tmpdir, "ref-page-%d.txt" % (page,))
            cmd = [
                "pdftotext", "-f", str(page), "-l", str(page),
                "-enc", "UTF-8", path, out_txt,
            ]
            rc, stderr, err = _run_tool(cmd, timeout)
            if err is not None or rc != 0:
                result["pages"][key] = {
                    "queries": [],
                    "excluded": "reference_text_error",
                    "error": _poppler_failure("pdftotext", rc, stderr, err, page),
                }
                continue
            if not os.path.isfile(out_txt):
                result["pages"][key] = {
                    "queries": [],
                    "excluded": "reference_text_error",
                    "error": "pdftotext produced no text file for page %d" % (page,),
                }
                continue
            try:
                text, _truncated = _read_text_bounded(out_txt)
            except OSError as exc:
                result["pages"][key] = {
                    "queries": [],
                    "excluded": "reference_text_error",
                    "error": "cannot read pdftotext output: %s" % (exc,),
                }
                continue
            if not normalize_text(text):
                result["pages"][key] = {
                    "queries": [],
                    "excluded": "no_reference_text",
                    "error": None,
                }
                continue
            queries = reference_query_terms(
                text,
                max_queries=max_queries,
                min_length=min_length,
                max_length=max_length,
            )
            if not queries:
                result["pages"][key] = {
                    "queries": [],
                    "excluded": "no_reference_query",
                    "error": None,
                }
                continue
            result["pages"][key] = {
                "queries": queries,
                "excluded": None,
                "error": None,
            }
    return result


def compare(
    pdf_path,
    page_number,
    png_path,
    txt_path,
    *,
    long_edge=CANDIDATE_LONG_EDGE,
    timeout=DEFAULT_TIMEOUT_S,
    max_chars=MAX_CER_CHARS,
    ink_threshold=INK_THRESHOLD,
    text_allowed=None,
):
    """Compare one candidate manual page against the Poppler reference.

    Parameters
    ----------
    pdf_path : path to the source PDF.
    page_number : 1-based page number (``int``, >= 1).
    png_path : path to the candidate PNG render of that page (expected long
        edge ``CANDIDATE_LONG_EDGE`` = 1200 px, frame = the page's CropBox as
        rendered by ``pdftoppm -cropbox``).  A candidate of the same aspect
        ratio at another scale (or within one pixel of the reference width
        and height) is resized to the reference frame for the MAE; a candidate
        whose aspect ratio differs by more than ``ASPECT_RATIO_TOLERANCE`` is a
        different page frame: it is NOT resized, ``frame_mismatch`` is true,
        ``mae`` stays ``None`` and an error is recorded.
    txt_path : path to the candidate plain-text extract of that page (UTF-8).
    long_edge : pixel length of the longer side of the Poppler reference
        render (default 1200, ``pdftoppm -scale-to``).
    timeout : seconds allowed for each Poppler call.
    max_chars : per-text character cap for the CER distance.
    ink_threshold : gray level at or below which candidate pixels count as
        ink for the visual tofu detector.
    text_allowed : ``None`` (default) decides from the PDF's encryption
        permissions (see ``pdf_text_permission``): when the document forbids
        copying, text comparison is skipped instead of demanding extraction
        the renderer may legitimately refuse.  ``True`` forces CER even for
        copy-restricted PDFs; ``False`` always skips it.  A skipped comparison
        reports ``cer = None``, ``text_skipped = True`` and no error; pdftotext
        is not run and ``txt_path`` is not read.

    Returns
    -------
    dict
        JSON-serialisable result; see the module docstring for every key.
        ``ok`` is true when ``mae`` is numeric and either ``cer`` is numeric or
        text comparison was intentionally skipped (``text_skipped``).

    Raises
    ------
    ValueError
        For invalid arguments only (bad page number, bad numeric options,
        non-path arguments).  Missing files, unreadable images and Poppler
        failures never raise; they appear in ``errors``.
    """
    _require_pillow()
    page = _check_int("page_number", page_number, 1, 2**31 - 1)
    long_edge = _check_int("long_edge", long_edge, MIN_LONG_EDGE, MAX_LONG_EDGE)
    max_chars = _check_int("max_chars", max_chars, 1, 2**31 - 1)
    ink_threshold = _check_int("ink_threshold", ink_threshold, 0, 255)
    if isinstance(timeout, bool) or not isinstance(timeout, (int, float)) or not timeout > 0:
        raise ValueError("timeout must be a positive number, got %r" % (timeout,))
    if text_allowed is not None and not isinstance(text_allowed, bool):
        raise ValueError("text_allowed must be None, True or False, got %r" % (text_allowed,))
    pdf = _check_path("pdf_path", pdf_path)
    png = _check_path("png_path", png_path)
    txt = _check_path("txt_path", txt_path)

    errors = []
    warnings = []

    result = {
        "schema": SCHEMA_VERSION,
        "ok": False,
        "page": page,
        "long_edge": long_edge,
        "pdf": os.fsdecode(pdf),
        "png": os.fsdecode(png),
        "txt": os.fsdecode(txt),
        # primary metrics
        "mae": None,
        "cer": None,
        "missing_glyphs": None,
        "missing_glyphs_is_proxy": False,
        "missing_glyphs_source": "none",
        # missing-glyph components: raw visual detections, those discounted
        # by the Poppler reference, the remaining candidate-only defects, and
        # the text-marker fallback when it was needed.
        "missing_glyphs_visual": None,
        "missing_glyphs_candidate_only": None,
        "missing_glyphs_reference_correlated": None,
        "missing_glyphs_proxy": None,
        "missing_glyphs_text": None,
        "tofu_boxes": [],
        # availability flags
        "ref_render_ok": False,
        "ref_text_ok": False,
        "cand_png_ok": False,
        "cand_txt_ok": False,
        # image diagnostics
        "ref_size": None,
        "cand_size": None,
        "ref_aspect": None,
        "cand_aspect": None,
        "aspect_delta": None,
        "frame_mismatch": False,
        "candidate_resized": False,
        "ref_ink_fraction": None,
        "cand_ink_fraction": None,
        # text diagnostics
        "text_permitted": None,
        "text_skipped": False,
        "text_skip_reason": None,
        "ref_chars": None,
        "cand_chars": None,
        "edit_distance": None,
        "ref_text_empty": None,
        "cand_text_empty": None,
        "text_truncated": False,
        # problems
        "warnings": warnings,
        "errors": errors,
    }

    # -- text extraction permission (copy:no PDFs) ---------------------------
    text_permitted, permission_reason = pdf_text_permission(pdf)
    result["text_permitted"] = text_permitted
    skip_text = False
    skip_reason = None
    if text_allowed is False:
        skip_text, skip_reason = True, "text comparison disabled by caller (text_allowed=False)"
    elif text_allowed is None and text_permitted is False:
        skip_text = True
        skip_reason = "text extraction is not permitted by this PDF (%s)" % (permission_reason,)
    if skip_text:
        result["text_skipped"] = True
        result["text_skip_reason"] = skip_reason
        warnings.append("CER skipped: " + skip_reason)

    # -- reference side: Poppler only --------------------------------------
    ref_gray = None
    ref_text = None
    ref_bytes_truncated = False
    with tempfile.TemporaryDirectory(prefix="bestpdf-manual-metrics-") as tmpdir:
        img_prefix = os.path.join(tmpdir, "ref-page")
        ref_png = img_prefix + ".png"
        render_cmd = [
            "pdftoppm", "-f", str(page), "-l", str(page),
            "-singlefile", "-cropbox", "-scale-to", str(long_edge), "-png",
            pdf, img_prefix,
        ]
        rc, stderr, err = _run_tool(render_cmd, timeout)
        if err is not None or rc != 0:
            errors.append("reference render: " + _poppler_failure("pdftoppm", rc, stderr, err, page))
        elif not os.path.isfile(ref_png):
            errors.append("reference render: pdftoppm produced no image for page %d" % (page,))
        else:
            try:
                with Image.open(ref_png) as im:
                    ref_gray = _to_gray(im)
                if ref_gray.size[0] <= 0 or ref_gray.size[1] <= 0:
                    raise ValueError("reference image is empty")
            except Exception as exc:  # Pillow raises several unrelated types
                ref_gray = None
                errors.append(
                    "reference render: cannot decode pdftoppm output (%s: %s)"
                    % (type(exc).__name__, exc)
                )

        if not skip_text:
            ref_txt = os.path.join(tmpdir, "ref-page.txt")
            text_cmd = [
                "pdftotext", "-f", str(page), "-l", str(page),
                "-enc", "UTF-8", pdf, ref_txt,
            ]
            rc, stderr, err = _run_tool(text_cmd, timeout)
            if err is not None or rc != 0:
                errors.append("reference text: " + _poppler_failure("pdftotext", rc, stderr, err, page))
            elif not os.path.isfile(ref_txt):
                errors.append("reference text: pdftotext produced no text file for page %d" % (page,))
            else:
                try:
                    ref_text, ref_bytes_truncated = _read_text_bounded(ref_txt)
                except OSError as exc:
                    errors.append("reference text: cannot read pdftotext output: %s" % (exc,))

    result["ref_render_ok"] = ref_gray is not None
    result["ref_text_ok"] = ref_text is not None
    if ref_gray is not None:
        result["ref_size"] = [int(ref_gray.size[0]), int(ref_gray.size[1])]
        result["ref_ink_fraction"] = _ink_fraction(ref_gray)

    # -- candidate image ---------------------------------------------------
    cand_gray = None
    try:
        with Image.open(png) as im:
            width, height = im.size
            if width <= 0 or height <= 0:
                raise ValueError("image has zero size (%dx%d)" % (width, height))
            if width * height > MAX_CANDIDATE_PIXELS:
                raise ValueError(
                    "image too large (%dx%d pixels, limit %d)"
                    % (width, height, MAX_CANDIDATE_PIXELS)
                )
            im.load()
            cand_gray = _to_gray(im)
    except FileNotFoundError:
        errors.append("candidate PNG not found: %s" % (os.fsdecode(png),))
    except Exception as exc:
        errors.append(
            "candidate PNG unreadable: %s: %s" % (type(exc).__name__, exc)
        )
    if cand_gray is not None and (cand_gray.size[0] <= 0 or cand_gray.size[1] <= 0):
        errors.append("candidate PNG unreadable: converted image is empty")
        cand_gray = None

    result["cand_png_ok"] = cand_gray is not None
    if cand_gray is not None:
        result["cand_size"] = [int(cand_gray.size[0]), int(cand_gray.size[1])]
        result["cand_ink_fraction"] = _ink_fraction(cand_gray)

    # -- candidate text ----------------------------------------------------
    cand_text = None
    cand_bytes_truncated = False
    if not skip_text:
        try:
            cand_text, cand_bytes_truncated = _read_text_bounded(txt)
        except FileNotFoundError:
            errors.append("candidate text not found: %s" % (os.fsdecode(txt),))
        except OSError as exc:
            errors.append("candidate text unreadable: %s" % (exc,))
    result["cand_txt_ok"] = cand_text is not None

    # -- frame compatibility and MAE ---------------------------------------
    # The reference frame is the page's CropBox (pdftoppm -cropbox, honouring
    # /Rotate), which is what the engine worker renders.  A candidate whose
    # aspect ratio differs from that frame is a different page geometry (for
    # example a MediaBox render of a page whose CropBox is smaller): resizing
    # it to the reference size would silently distort the image and fake a
    # low MAE, so it is reported as a frame mismatch and the MAE is skipped.
    if ref_gray is not None and cand_gray is not None:
        ref_w, ref_h = ref_gray.size
        cand_w, cand_h = cand_gray.size
        ref_aspect = ref_w / ref_h
        cand_aspect = cand_w / cand_h
        aspect_delta = abs(cand_aspect - ref_aspect) / ref_aspect
        result["ref_aspect"] = round(ref_aspect, 6)
        result["cand_aspect"] = round(cand_aspect, 6)
        result["aspect_delta"] = round(aspect_delta, 6)
        same_frame = abs(cand_w - ref_w) <= 1 and abs(cand_h - ref_h) <= 1
        if aspect_delta > ASPECT_RATIO_TOLERANCE and not same_frame:
            result["frame_mismatch"] = True
            errors.append(
                "frame mismatch: candidate PNG is %dx%d (aspect %.4f) but the "
                "reference frame (pdftoppm -cropbox) is %dx%d (aspect %.4f); relative "
                "aspect difference %.2f%% exceeds %.2f%%, so the candidate is not "
                "resized and MAE is not computed"
                % (
                    cand_w, cand_h, cand_aspect, ref_w, ref_h, ref_aspect,
                    aspect_delta * 100.0, ASPECT_RATIO_TOLERANCE * 100.0,
                )
            )
        else:
            try:
                result["mae"] = mean_absolute_error(ref_gray, cand_gray)
                result["candidate_resized"] = cand_gray.size != ref_gray.size
            except Exception as exc:
                errors.append("MAE failed: %s: %s" % (type(exc).__name__, exc))
        if result["cand_ink_fraction"] == 0.0 and (result["ref_ink_fraction"] or 0.0) > 0.0:
            warnings.append("candidate PNG contains no ink (blank page)")

    # -- CER ---------------------------------------------------------------
    if ref_text is not None and cand_text is not None:
        ref_norm = normalize_text(ref_text)
        cand_norm = normalize_text(cand_text)
        details = _cer_details(ref_norm, cand_norm, max_chars)
        result["cer"] = details["cer"]
        result["edit_distance"] = details["edit_distance"]
        result["ref_chars"] = details["ref_chars"]
        result["cand_chars"] = details["cand_chars"]
        result["ref_text_empty"] = details["ref_chars"] == 0
        result["cand_text_empty"] = details["cand_chars"] == 0
        truncated = bool(details["truncated"] or ref_bytes_truncated or cand_bytes_truncated)
        result["text_truncated"] = truncated
        if details["truncated"]:
            warnings.append(
                "text longer than max_chars=%d; CER is computed on the first %d "
                "characters of each normalised text" % (max_chars, max_chars)
            )
        if ref_bytes_truncated or cand_bytes_truncated:
            warnings.append(
                "text file larger than %d bytes; only the first %d bytes were read"
                % (MAX_TXT_BYTES, MAX_TXT_BYTES)
            )
        if details["ref_chars"] == 0:
            if details["cand_chars"] == 0:
                warnings.append(
                    "reference and candidate texts are both empty after "
                    "normalisation; cer is 0.0"
                )
            else:
                warnings.append(
                    "reference text is empty after normalisation (no text layer "
                    "for this page?) but the candidate text is not; cer is 1.0"
                )

    # -- missing glyphs ----------------------------------------------------
    # A hollow box detected in the candidate is only evidence of a missing
    # glyph when the Poppler reference does not show the same box at that page
    # position.  Boxes present in both renders are ordinary page artwork (or a
    # font defect shared with the reference), not candidate defects, so they
    # are counted as reference-correlated and removed from tofu_boxes and
    # from the primary count.  Without a usable reference frame nothing is
    # discounted: every raw candidate box stays candidate-only.
    visual_count = None
    candidate_only_count = None
    reference_correlated_count = None
    if cand_gray is not None:
        try:
            detection = detect_missing_glyph_boxes(cand_gray, ink_threshold=ink_threshold)
            if detection["complete"]:
                visual_count = int(detection["count"])
                raw_boxes = detection["boxes"]
                correlated = 0
                candidate_only_boxes = raw_boxes
                if raw_boxes and ref_gray is not None and not result["frame_mismatch"]:
                    try:
                        ref_detection = detect_missing_glyph_boxes(
                            ref_gray, ink_threshold=ink_threshold
                        )
                        candidate_only_boxes, correlated = _correlate_tofu_boxes(
                            raw_boxes,
                            ref_detection["boxes"],
                            cand_gray.size,
                            ref_gray.size,
                        )
                    except Exception as exc:
                        correlated = 0
                        candidate_only_boxes = raw_boxes
                        warnings.append(
                            "reference tofu correlation failed (%s: %s); no "
                            "candidate boxes are discounted"
                            % (type(exc).__name__, exc)
                        )
                reference_correlated_count = int(correlated)
                candidate_only_count = max(0, visual_count - reference_correlated_count)
                result["tofu_boxes"] = candidate_only_boxes
            else:
                warnings.append(
                    "candidate PNG has more than %d ink runs; visual tofu "
                    "detection is inconclusive and the text proxy is used"
                    % (MAX_INK_RUNS,)
                )
        except Exception as exc:
            warnings.append(
                "visual tofu detection failed (%s: %s); the text proxy is used"
                % (type(exc).__name__, exc)
            )
    result["missing_glyphs_visual"] = visual_count
    result["missing_glyphs_candidate_only"] = candidate_only_count
    result["missing_glyphs_reference_correlated"] = reference_correlated_count

    text_markers = None
    if cand_text is not None:
        text_markers = sum(cand_text.count(marker) for marker in TEXT_MISSING_GLYPH_MARKERS)
    result["missing_glyphs_text"] = text_markers

    if visual_count is not None:
        result["missing_glyphs"] = candidate_only_count
        result["missing_glyphs_is_proxy"] = False
        result["missing_glyphs_source"] = "visual"
    elif text_markers is not None:
        result["missing_glyphs"] = int(text_markers)
        result["missing_glyphs_is_proxy"] = True
        result["missing_glyphs_source"] = "text_proxy"
        result["missing_glyphs_proxy"] = int(text_markers)
        warnings.append(
            "candidate PNG could not be analysed; missing_glyphs is the text "
            "proxy count (%s occurrences of %s in the candidate text)"
            % (text_markers, "/".join("U+%04X" % ord(m) for m in TEXT_MISSING_GLYPH_MARKERS))
        )
    else:
        result["missing_glyphs"] = None
        result["missing_glyphs_is_proxy"] = False
        result["missing_glyphs_source"] = "none"

    result["ok"] = result["mae"] is not None and (
        result["cer"] is not None or result["text_skipped"]
    )
    return result


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------


def main(argv=None):
    import argparse

    parser = argparse.ArgumentParser(
        description="Compare one manual page (PNG + TXT) against the Poppler reference; prints JSON."
    )
    parser.add_argument("pdf", help="source PDF")
    parser.add_argument("page", type=int, help="1-based page number")
    parser.add_argument("png", help="candidate PNG render")
    parser.add_argument("txt", help="candidate text extract")
    parser.add_argument("--long-edge", type=int, default=CANDIDATE_LONG_EDGE,
                        help="reference render long edge in pixels (default %(default)s)")
    parser.add_argument("--skip-text", action="store_true",
                        help="skip CER and do not read TXT (pdftotext is not run); "
                             "useful for copy-restricted PDFs")
    args = parser.parse_args(argv)
    try:
        text_allowed = False if args.skip_text else None
        result = compare(args.pdf, args.page, args.png, args.txt,
                         long_edge=args.long_edge, text_allowed=text_allowed)
    except ValueError as exc:
        parser.error(str(exc))
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
