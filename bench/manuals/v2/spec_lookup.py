#!/usr/bin/env python3
"""Reusable specification-table lookup from engine word geometry.

This module answers one question about a page of word boxes: *what does the
cell at (row label, column header) print, as a number with a unit?*  It is
deliberately independent of any benchmark, ground truth, tolerance or expected
answer.  The caller passes only glyph geometry (word boxes from
``words_from_quads`` or recorded boxes) and the two printed anchors; the
lookup returns the located cell, the unit cell and the parsed ``(value, unit)``
pairs.  ``spec_benchmark.py`` is one caller; other tools can reuse the same
lookup on any page.

Geometry model
--------------
``bp_extract_char_quads`` gives glyph clusters with text cells.  A non-space
cluster wider than twice its height is clipped to one glyph height before gaps
are measured (PCA9685 Table 14 has a hyphen whose reported cell is several
times its glyph height and would otherwise swallow the next column).  Words
are split at whitespace clusters and at horizontal gaps wider than 0.30 of the
line's median glyph height; vertical writing (``wm != 0``) is ignored.  Word
boxes are then grouped into lines by vertical centre (0.72 of the line
height).  Boxes are top-down, normalised to the page: ``[x0, y0, x1, y1]``.

Lookup rules
------------
* Header candidates are lines containing the header anchor as a contiguous
  run of folded tokens.  They are tried from the bottom of the page upwards.
  A header owns only the lines down to the next table header (a line with the
  same kind of column labels, or the next occurrence of the requested header),
  so a row in a lower table cannot fall through to an upper table's header.
  The first candidate with a row anchor below it before that boundary wins.
* A row anchor normally occupies one line.  A label wrapped over two or more
  adjacent lines is matched when the first part of the anchor is printed on
  one line and the continuation starts on the next line at the same left x.
  The value line is the first line in the wrapped label's span that carries
  content in the requested column: normally the start line (the sub-row
  printed beside the start of the label), or a continuation line when the
  label parts surround the printed values.
* Prose and footnote lines below a table never act as row candidates or as
  merged-unit sources: a prose line that has at most two gap-separated word
  groups, or one that starts with a footnote marker, is a running text line,
  not a table row.
* A row match is *complete* when the anchor covers the whole printed label:
  on each side of the matched token run the gap to the neighbouring word is a
  column gap (at least ``LABEL_INLINE_GAP`` times the line's median word
  height) or the line ends there.  Among the rows that have content in the
  requested column, complete labels win over anchors that only match a
  substring of a longer label (LIS3DH "Supply voltage" versus "I/O pins
  supply voltage"); substring matching is still the fallback when no complete
  label matches, so an intentionally partial anchor such as the test's
  "Output" keeps reaching its three "Output ..." rows.
* The column band is bounded by the midpoint to each neighbouring header token;
  the first and last columns extend to the page edge.  A cell is the words in
  the band.  A numeric cell or a dash-only placeholder counts as row content;
  a dash cell is returned as ``cell_kind == "dash"`` with no pairs instead of
  falling through to another table.  An empty cell does not count as content
  (two-column list entries such as "Bandwidth limit" must not compete with the
  numeric "Bandwidth" row when the requested model column is empty).
* A ``Unit``/``Units`` header token defines the unit column band on the same
  line.  If the row's unit cell is empty, a unit word in that band on a nearby
  line inside the same table section is borrowed (a vertically merged unit
  cell centred over several rows, at most ``MERGED_UNIT_WINDOW`` page heights
  away).  A candidate on another row that has numeric content in the requested
  column pays ``ROW_OWNERSHIP_PENALTY`` in the distance score: that unit is
  more likely to belong to the other row than to the requested one.  This keeps
  the NCP1117 dropout sub-row from borrowing the next group's ``mA`` while
  still finding a merged ``°C``/``MHz`` cell printed on a populated row.
  ``unit_from_merged_cell`` is set when a unit is borrowed.
* Numbers are parsed from the cell text (leading ``±``, Unicode minus/en dash
  and the mapped Symbol-font glyphs, a stray space before a decimal point as
  printed in Tektronix "2 .0 GS/s"); a unit token attached to the number
  (``0.02%``) or following it (``200 MHz``) binds to that number.  When the
  cell's numbers carry no unit of their own, the unit column's canonical unit
  binds to them; a range that prints its unit on the upper bound keeps it.
  A glyph that is not a standard sign is never guessed into one here: these
  word boxes carry text and geometry, not font provenance.  The engine
  resolves non-Unicode CIDs at the font layer from the font's own metadata
  (Adobe-GB1 CID 0x26B6 in FandolSong-Regular arrives as U+2013 EN DASH via
  the standard Adobe-GB1-UCS2 CMap), so that cell reaches the lookup as an
  ordinary dash.  A punctuation, symbol, private-use or unidentified glyph
  glued before digits (including U+26B6 with no font provenance, or a real
  U+26B6 printed by an unrelated font) is not a sign: the token is left
  unparsed (abstain) instead of being guessed negative.
* A single trailing digit 1-9 glued to a label word ("pins1" for "pins") is a
  footnote marker only with actual footnote evidence: the word box is taller
  than its line and rises above the line's normal word top (the superscript
  digit merged into the box) and the same digit leads a raised footnote line
  on the page.  Without both the digit belongs to the printed name: APB1,
  BOOT0 and VDD3P3 are never read as APB, BOOT or VDD3P.

The lookup never sees an expected value, expected unit or tolerance, and it
does not read ground-truth files.  Matching answers against expectations is the
evaluator's job.
"""

from __future__ import annotations

import re
import statistics
import unicodedata

# Layout pipeline that turns glyph quads into word boxes.  Recorded word boxes
# are only comparable while this stays the same (or is refreshed explicitly).
LAYOUT = "words-v1"
# Coordinate convention of every word box and evidence box returned here.
COORDINATES = "normalized top-down page coordinates [x0, y0, x1, y1] in [0, 1]"

# Private-use codes a Symbol-like font maps to (observed in the v2 corpus via
# bp_extract_char_quads) plus their standard Unicode equivalents.
_CHAR_MAP = {
    "\uf02d": "-", "\u2212": "-", "\u2013": "-", "\u2014": "-", "\u2010": "-", "\u2011": "-",
    "\u2012": "-", "\u2015": "-", "\u2043": "-", "\ufe58": "-", "\ufe63": "-", "\uff0d": "-",
    "\uf0b0": "°", "\u00ba": "°", "\u00b0": "°",
    "\uf06d": "µ", "\u00b5": "µ", "\u03bc": "µ",
    "\u2126": "Ω",
    "\u00a0": " ", "\u202f": " ", "\u2009": " ", "\u2007": " ",
}
_CHAR_TABLE = str.maketrans(_CHAR_MAP)

# Tokens that may follow a bare number in a cell without being its unit.
_NOT_UNITS = {
    "to", "and", "at", "or", "of", "a", "an", "the", "in", "on", "per", "with", "for",
    "dc", "ac", "typ", "min", "max", "nom", "typical", "minimum", "maximum", "note", "notes",
}
_UNIT_RE = re.compile(r"^[A-Za-zµΩ°%][A-Za-z0-9µΩ°%/]*$")

# There is deliberately no table of non-standard minus glyphs here.  Cell
# text alone cannot prove which font or CID produced a glyph, so a glyph that
# is not a standard sign (_CHAR_MAP) is never read as a minus; the font-layer
# CID resolution in src/bp_font.c supplies the real dash before lookup.

# Evidence needed to read a trailing digit glued to a label word ("pins1")
# as a footnote marker rather than as part of the name (APB1, BOOT0).
# FOOTNOTE_RAISE: how far, in line median word heights, the word box (or the
# footnote marker) must rise above the line's normal word top.
# FOOTNOTE_GROWTH: how much taller than the line's median word box the word
# with the merged superscript digit must be.
FOOTNOTE_RAISE = 0.15
FOOTNOTE_GROWTH = 1.12

# A unit cell merged over several rows is printed at most this far from the
# requested row (fraction of page height); the benchmark documents this
# distance heuristic.  A unit printed on another populated row is penalised by
# ROW_OWNERSHIP_PENALTY so it is only borrowed when no closer free-standing
# merged cell exists.
MERGED_UNIT_WINDOW = 0.06
ROW_OWNERSHIP_PENALTY = 0.02

# Printed lines in the lookup are split more tightly than glyph clusters in
# words_from_quads: a tall glyph in a tightly leaded table must not make the
# line tolerance swallow the adjacent printed line (a two-line row label and
# its value line sit less than one word height apart).
LOOKUP_LINE_TOL = 0.55

# A wrapped row label continues on the next line in the same left column; the
# start x of the continuation must be within this fraction of the page width.
# A centered unit glyph or value printed between the label parts has no word
# at that left column and is skipped (at most this many lines).
WRAPPED_LABEL_X_TOL = 0.02
WRAPPED_LABEL_SKIP_LINES = 2

# A word directly beside an anchor match belongs to the same printed label
# when the gap between the two word boxes is below this fraction of the line's
# median word height.  Printed label words sit ~0.3-0.4 heights apart while
# columns are separated by ~0.9 heights or more.  Matches with no adjacent
# label word on either side are complete labels and are preferred over
# substring matches; the threshold uses geometry only, never an answer.
LABEL_INLINE_GAP = 0.6

# Tokens that identify a printed table header row (not prose containing the
# word "min" or "max").  A header-like line ends the table section above it.
_COLUMN_HEADER_WORDS = {
    "symbol", "parameter", "parameters", "conditions", "condition",
    "min", "typ", "max", "nom", "unit", "units", "value", "values",
    "resolution", "accuracy", "range", "function", "model",
}
_HEADER_PROSE_WORDS = {
    "and", "or", "the", "of", "a", "an", "is", "are", "for", "in", "to",
    "with", "from", "unless", "noted", "otherwise", "applies", "apply",
}


def clean_text(text: str) -> str:
    """Map private-use and non-ASCII punctuation/dash glyph codes to plain text."""
    return unicodedata.normalize("NFC", text.translate(_CHAR_TABLE))


def fold_token(token: str) -> str:
    """Fold one printed token for anchor matching (case, punctuation, footnote marks)."""
    folded = clean_text(token).lower()
    folded = re.sub(r"\(\s*\d+\s*\)$", "", folded)  # trailing footnote "(3)"
    folded = folded.strip("()[]{}.,;:'\"")
    return folded


def canonical_unit(raw: str) -> str:
    """Return the canonical unit symbol for a printed unit token.

    Only spellings of the same symbol collapse: micro sign / Greek mu / ASCII
    "u" prefix, Greek and Latin omega, degree-sign variants, ohm(s) written
    out, and bit/bits.  Prefix case is preserved: mW, MW, mA, MA, mV, MV are
    different units and are never folded together.
    """
    unit = clean_text(raw).strip().strip(",;:()")
    unit = unit.replace("℃", "°C").replace("℉", "°F")
    unit = unit.replace("º", "°")
    if unit.startswith("µ") or unit.startswith("μ"):
        unit = "µ" + unit[1:]
    elif len(unit) >= 2 and unit[0] == "u" and unit[1] in "VAsFgWmΩ":
        unit = "µ" + unit[1:]
    if unit in ("ohm", "ohms", "Ohm", "Ohms"):
        unit = "Ω"
    if unit.lower() in ("bit", "bits"):
        unit = "bits"
    if unit in ("Vrms", "VRMS", "vrms"):
        unit = "Vrms"
    if unit in ("Vpp", "VPP", "vpp"):
        unit = "Vpp"
    return unit


def is_unit_token(token: str) -> bool:
    """True when a token can be a unit symbol (not a stop word or a number)."""
    token = clean_text(token).strip(",;:()")
    # "A" is ampere; only the lower-case article "a" is a stop word.
    if not token or (token.lower() in _NOT_UNITS and not (len(token) == 1 and token.isupper())):
        return False
    if re.fullmatch(r"[+-]?\d+(?:\.\d+)?", token):
        return False
    return bool(_UNIT_RE.match(token))


def normalize_numeric_text(text: str) -> str:
    """Clean cell text before number parsing.

    Joins a decimal point separated from its integer part by typographic
    spacing ("2 .0" printed in one Tektronix table, "2 .0 GS/s"), which is how
    the page is read.  PUA dashes/degrees/micro signs are mapped first.
    """
    text = clean_text(text)
    text = re.sub(r"(?<=\d)\s+\.\s*(?=\d)", ".", text)
    return text


def parse_quantity_pairs(text: str) -> list[list]:
    """Parse every number in a cell with the unit printed next to it.

    Returns [[value, unit-or-None], ...] in left-to-right order.  Attached
    units ("0.02%", "5.5V") bind to their own number; a separate following
    token binds only when it looks like a unit ("200 MHz", "2.0 GS/s"); a
    range keeps its unit on the bound it is printed with ("0 to 32 V" yields
    [0, None], [32, "V"]).  No unit is borrowed from a later cell here.
    """
    tokens = normalize_numeric_text(text).split()
    pairs: list[list] = []
    i = 0
    while i < len(tokens):
        token = tokens[i].strip(",;:()")
        match = re.match(r"^[±]?([+-]?\d+(?:\.\d+)?)(.*)$", token)
        if not match:
            i += 1
            continue
        number = float(match.group(1))
        tail = match.group(2).strip(",;:()")
        if tail:
            pairs.append([number, canonical_unit(tail) if is_unit_token(tail) else None])
            i += 1
            continue
        unit = None
        if i + 1 < len(tokens):
            nxt = tokens[i + 1].strip(",;:()")
            if is_unit_token(nxt):
                unit = canonical_unit(nxt)
                i += 1
        pairs.append([number, unit])
        i += 1
    return pairs


# ---------------------------------------------------------------------------
# Glyph quads -> word boxes -> lines
# ---------------------------------------------------------------------------

def words_from_quads(quads: list[dict]) -> list[dict]:
    """Group character quads into word boxes with a usable horizontal extent.

    ``bp_extract_char_quads`` reports each cluster's text cell (pen to the
    next pen).  In tables whose PDF positions glyphs with TJ offsets or a
    fallback advance the cell can be several times wider than the glyph
    (observed: a "-" whose cell spans 7 % of the page width).  Such a cell
    overlaps the next column's glyphs and would glue columns into one word, so
    a non-space cluster wider than twice its height is clipped to one glyph
    height before word gaps are measured.  The glyph's left edge (x0) is kept
    as reported.  Whitespace clusters are word separators; a horizontal gap
    wider than 0.30 of the line's median glyph height is a separator too.
    """
    chars: list[dict] = []
    for quad in quads:
        if quad.get("wm", 0) != 0:
            continue  # vertical writing is not used by any ground-truth table
        text = quad.get("text", "")
        if not text:
            continue
        y0, y1 = float(quad["y0"]), float(quad["y1"])
        x0, x1 = float(quad["x0"]), float(quad["x1"])
        height = max(y1 - y0, 1e-6)
        is_space = text.isspace()
        if not is_space and (x1 - x0) > 2.0 * height:
            x1 = min(x1, x0 + 1.0 * height)
        chars.append({
            "t": text, "x0": x0, "y0": y0, "x1": x1, "y1": y1,
            "yc": 0.5 * (y0 + y1), "h": height, "ws": is_space,
        })
    if not chars:
        return []

    # 1. Cluster glyphs into lines by vertical overlap of their centres.
    chars.sort(key=lambda c: (c["yc"], c["x0"]))
    lines: list[dict] = []
    for char in chars:
        best = None
        for line in lines:
            tol = 0.72 * max(line["h"], char["h"])
            if abs(char["yc"] - line["yc"]) <= tol:
                if best is None or abs(char["yc"] - line["yc"]) < abs(char["yc"] - best["yc"]):
                    best = line
        if best is None:
            lines.append({"yc": char["yc"], "h": char["h"], "chars": [char]})
        else:
            best["chars"].append(char)
            best["yc"] = sum(c["yc"] for c in best["chars"]) / len(best["chars"])
            best["h"] = max(best["h"], char["h"])

    # 2. Split each line into words at whitespace clusters and gaps.
    words: list[dict] = []
    for line in lines:
        ordered = sorted(line["chars"], key=lambda c: c["x0"])
        solid = [c for c in ordered if not c["ws"]]
        if not solid:
            continue
        gap_limit = 0.30 * statistics.median(c["h"] for c in solid)
        current: list[dict] = []
        previous: dict | None = None

        def flush() -> None:
            if not current:
                return
            words.append({
                "t": "".join(c["t"] for c in current),
                "x0": min(c["x0"] for c in current),
                "y0": min(c["y0"] for c in current),
                "x1": max(c["x1"] for c in current),
                "y1": max(c["y1"] for c in current),
                "yc": sum(c["yc"] for c in current) / len(current),
            })

        for char in ordered:
            if char["ws"]:
                flush()
                current, previous = [], None
                continue
            if current and previous is not None and char["x0"] - previous["x1"] > gap_limit:
                flush()
                current = []
            current.append(char)
            previous = char
        flush()
    words.sort(key=lambda w: (w["yc"], w["x0"]))
    return words


def recorded_words_to_boxes(rows: list) -> list[dict]:
    """Convert recorded [x0, y0, x1, y1, text] rows back into word boxes."""
    words = []
    for row in rows:
        x0, y0, x1, y1, text = row
        words.append({
            "t": str(text), "x0": float(x0), "y0": float(y0), "x1": float(x1), "y1": float(y1),
            "yc": 0.5 * (float(y0) + float(y1)),
        })
    words.sort(key=lambda w: (w["yc"], w["x0"]))
    return words


def words_to_recorded(words: list[dict]) -> list:
    """Compact recorded form: [x0, y0, x1, y1, text] with 4-decimal coordinates."""
    return [[round(w["x0"], 4), round(w["y0"], 4), round(w["x1"], 4), round(w["y1"], 4), w["t"]]
            for w in words]


def lines_from_words(words: list[dict]) -> list[dict]:
    """Group word boxes into lines by their box vertical centre.

    The centre is taken from the word box (y0, y1) rather than any engine
    per-character average so live glyph extraction and the recorded word-box
    round trip put the same word on the same printed line.
    """
    def centre(word: dict) -> float:
        return 0.5 * (float(word["y0"]) + float(word["y1"]))

    lines: list[dict] = []
    for word in sorted(words, key=lambda w: (centre(w), w["x0"], w.get("t", ""))):
        yc = centre(word)
        height = max(float(word["y1"]) - float(word["y0"]), 1e-6)
        best = None
        for line in lines:
            if abs(yc - line["yc"]) <= LOOKUP_LINE_TOL * max(line["h"], height):
                if best is None or abs(yc - line["yc"]) < abs(yc - best["yc"]):
                    best = line
        if best is None:
            lines.append({"yc": yc, "h": height, "words": [word]})
        else:
            best["words"].append(word)
            best["yc"] = sum(centre(w) for w in best["words"]) / len(best["words"])
            best["h"] = max(best["h"], height)
    out = []
    for line in sorted(lines, key=lambda ln: ln["yc"]):
        out.append({"y": line["yc"], "words": sorted(line["words"], key=lambda w: w["x0"])})
    return out


# ---------------------------------------------------------------------------
# Row / header / cell lookup
# ---------------------------------------------------------------------------

def _center(word: dict) -> float:
    return 0.5 * (word["x0"] + word["x1"])


def _tokens(line: dict) -> list[tuple[int, str, dict]]:
    """(word index, folded token, word) for the words of one line with content."""
    return [(i, folded, word) for i, word in enumerate(line["words"])
            if (folded := fold_token(word["t"]))]


def _anchor_wanted(anchor: str) -> list[str]:
    return [t for t in (fold_token(part) for part in anchor.split()) if t]


def _token_matches(printed: str, wanted: str, word: dict | None = None,
                   line: dict | None = None,
                   footnote_digits: set[str] | frozenset = frozenset()) -> bool:
    """True when a printed token is the wanted label token.

    A single trailing digit 1-9 glued to a word that itself does not end in a
    digit is accepted as a superscript footnote marker ("pins1" for "pins")
    only with actual footnote evidence: the digit leads a raised footnote
    line on the page, and the word box showing the word is taller than its
    line and rises above the line's normal word top (the merged superscript
    digit).  Without both, the digit is part of the printed name: APB1 does
    not match APB, BOOT0 and VDD3P3 keep their digits, and a call without
    word, line or footnote evidence abstains.
    """
    if printed == wanted:
        return True
    if word is None or line is None or not wanted or wanted[-1].isdigit():
        return False
    if not printed.startswith(wanted):
        return False
    suffix = printed[len(wanted):]
    if not re.fullmatch(r"[1-9]", suffix) or suffix not in footnote_digits:
        return False
    return _has_raised_footnote_suffix(word, line)


def _footnote_marker_digits(lines: list[dict]) -> set[str]:
    """Digits 1-9 printed as a raised footnote marker leading a page line.

    A footnote line starts with a single-digit marker word at the left of the
    line, raised above the line's other words, followed by the footnote text
    ("1 For more information on input power pins, ...").  Only these digits
    can have been printed as a superscript footnote reference on the page.
    """
    digits: set[str] = set()
    for line in lines:
        words = [w for w in sorted(line["words"], key=lambda w: w["x0"])
                 if clean_text(w["t"]).strip()]
        if len(words) < 4:
            continue
        marker = re.fullmatch(r"[\[\(]?([1-9])[\]\).:]?", clean_text(words[0]["t"]).strip())
        if not marker:
            continue
        rest = words[1:]
        rest_heights = [max(w["y1"] - w["y0"], 1e-6) for w in rest]
        rest_top = statistics.median(w["y0"] for w in rest)
        if words[0]["y0"] <= rest_top - FOOTNOTE_RAISE * statistics.median(rest_heights):
            digits.add(marker.group(1))
    return digits


def _has_raised_footnote_suffix(word: dict, line: dict) -> bool:
    """True when a word box shows a superscript digit merged into the word.

    A footnote reference glued to a label makes the word box taller than the
    line's median word box and lifts its top above the line's normal word
    top, while its bottom stays on the line's common bottom: the printed
    shape of "pins" followed by a raised "1".  A plain trailing digit of a
    name keeps the line's own word box and fails this test.
    """
    words = [w for w in line["words"] if clean_text(w["t"]).strip()]
    if len(words) < 2:
        return False
    heights = [max(w["y1"] - w["y0"], 1e-6) for w in words]
    h_med = statistics.median(heights)
    top_med = statistics.median(w["y0"] for w in words)
    bottom_med = statistics.median(w["y1"] for w in words)
    height = max(word["y1"] - word["y0"], 1e-6)
    return (height >= FOOTNOTE_GROWTH * h_med
            and word["y0"] <= top_med - FOOTNOTE_RAISE * h_med
            and abs(word["y1"] - bottom_med) <= FOOTNOTE_RAISE * h_med)


def _sequence_positions(tokens: list[tuple[int, str, dict]], wanted: list[str],
                        line: dict | None = None,
                        footnote_digits: set[str] | frozenset = frozenset()) -> list[int]:
    """Start indices of contiguous wanted folded tokens in one line's tokens."""
    if not wanted:
        return []
    return [start for start in range(len(tokens) - len(wanted) + 1)
            if all(_token_matches(tokens[start + j][1], wanted[j],
                                  tokens[start + j][2], line, footnote_digits)
                   for j in range(len(wanted)))]


def _anchor_positions(tokens: list[tuple[int, str, dict]], anchor: str,
                      line: dict | None = None,
                      footnote_digits: set[str] | frozenset = frozenset()) -> list[tuple[int, int]]:
    """Contiguous subsequence matches of the anchor's folded tokens."""
    wanted = _anchor_wanted(anchor)
    return [(start, start + len(wanted) - 1)
            for start in _sequence_positions(tokens, wanted, line, footnote_digits)]


def _band(tokens: list[tuple[int, str, dict]], first: int, last: int) -> tuple[float, float]:
    """Column band around a header token range: midpoints to its neighbours."""
    x0 = tokens[first][2]["x0"]
    x1 = tokens[last][2]["x1"]
    centre = 0.5 * (x0 + x1)
    lo = 0.5 * (_center(tokens[first - 1][2]) + centre) if first > 0 else float("-inf")
    hi = 0.5 * (centre + _center(tokens[last + 1][2])) if last + 1 < len(tokens) else float("inf")
    return lo, hi


def _words_in_band(words: list[dict], lo: float, hi: float) -> list[dict]:
    return [w for w in sorted(words, key=lambda w: w["x0"]) if lo <= _center(w) <= hi]


def _has_number(words: list[dict]) -> bool:
    return any(re.search(r"\d", clean_text(w["t"])) for w in words)


def _cell_kind(words: list[dict]) -> str:
    """Classify a cell as ``value`` (has a digit), ``dash`` (placeholder) or ``none``."""
    # A footnote marker printed beside a dash ("- (1)") is not a value.
    words = [word for word in words if fold_token(word["t"])]
    if _has_number(words):
        return "value"
    text = clean_text(" ".join(w["t"] for w in words)).strip()
    if text and all(ch == "-" or ch.isspace() for ch in text):
        return "dash"
    return "none"


def _looks_like_geometry_header(line: dict) -> bool:
    """True for a row of isolated column-label words, regardless of vocabulary.

    An unfamiliar lower table prints a header such as "Part Rating Limit Note"
    whose words are not in the generic column vocabulary.  Geometrically it is
    still a header row: at least three column groups (gaps of at least
    ``LABEL_INLINE_GAP`` times the line's median word height), each group a
    short label of at most two adjacent words, no numeric cell, no prose stop
    word and no sentence punctuation.  Data rows, wrapped label fragments and
    prose sentences either carry a number, have a long phrase group, or run
    their words together without column gaps.
    """
    words = line["words"]
    tokens = _tokens(line)
    if len(words) < 3 or len(tokens) != len(words):
        return False
    if any(token in _HEADER_PROSE_WORDS for _, token, _ in tokens):
        return False
    if any(re.search(r"\d", clean_text(word["t"])) for word in words):
        return False
    # A dash placeholder cell ("- - -" or "– V") belongs to a data row.
    if any(clean_text(fold_token(word["t"])).strip() and
           all(ch == "-" for ch in clean_text(fold_token(word["t"])).strip())
           for word in words):
        return False
    if any(any(ch in clean_text(word["t"]) for ch in ".,;:?!()[]{}")
           for word in words):
        return False
    height = _line_word_height(line)
    groups: list[list[dict]] = [[words[0]]]
    for previous, word in zip(words, words[1:]):
        if word["x0"] - previous["x1"] >= LABEL_INLINE_GAP * height:
            groups.append([word])
        else:
            groups[-1].append(word)
    # Multi-level grouped headings can have two column groups with repeated
    # subcolumn labels (MIN MAX | MIN MAX) or named modes (FAST MODE |
    # HIGH-SPEED MODE). Require four short words plus a repeated token or a
    # hyphenated label, avoiding ordinary two-column prose/data rows.
    repeated = len({token for _, token, _ in tokens}) < len(tokens)
    hyphenated = any("-" in clean_text(word["t"]) for word in words)
    return ((len(groups) >= 3 or
             (len(groups) == 2 and len(words) >= 4 and (repeated or hyphenated)))
            and all(len(group) <= 2 for group in groups))


def _looks_like_header(line: dict) -> bool:
    """True for a printed table-header row (column labels, no prose).

    Vocabulary-known labels (Min/Max/Parameter/...) are recognised directly;
    an unfamiliar header row is recognised from its geometry alone.
    """
    folded = [folded for _, folded, _ in _tokens(line)]
    if not folded or any(token in _HEADER_PROSE_WORDS for token in folded):
        return False
    # A data row can contain two header words ("Resolution accuracy 12 bits");
    # printed header labels do not carry numeric cells.
    if any(re.search(r"\d", fold_token(word["t"])) for word in line["words"]):
        return False
    labels = sum(1 for token in folded if token in _COLUMN_HEADER_WORDS)
    if labels >= 2:
        return True
    return _looks_like_geometry_header(line)


def _looks_like_prose(line: dict) -> bool:
    """True for a sentence line that must not act as a table header."""
    if _looks_like_header(line):
        return False
    if any(token in _HEADER_PROSE_WORDS for _, token, _ in _tokens(line)):
        return True
    return any(clean_text(word["t"]).rstrip().endswith((".", ",", ";", ":", "?", "!"))
               for word in line["words"])


_FOOTNOTE_MARKER_RE = re.compile(r"^(?:[\[\(]?\d+[\]\)\.:]?|[*†‡§¶])$")


def _word_groups(words: list[dict]) -> list[list[dict]]:
    """Split one printed line into column-like groups at column gaps."""
    ordered = sorted(words, key=lambda w: w["x0"])
    if not ordered:
        return []
    heights = [max(w["y1"] - w["y0"], 1e-6) for w in ordered]
    gap_limit = LABEL_INLINE_GAP * statistics.median(heights)
    groups: list[list[dict]] = [[ordered[0]]]
    for previous, word in zip(ordered, ordered[1:]):
        if word["x0"] - previous["x1"] >= gap_limit:
            groups.append([word])
        else:
            groups[-1].append(word)
    return groups


def _looks_like_footnote(line: dict) -> bool:
    """True for a footnote/running-prose line, never a table row.

    A prose line whose words run together as one group (or start with a
    footnote marker at the left of a two-group line) is a sentence spanning
    the table, not a row with separated column cells.  Data rows keep at least
    three column groups or sit outside prose vocabulary.
    """
    if not _looks_like_prose(line):
        return False
    groups = _word_groups(line["words"])
    if len(groups) >= 3:
        return False
    if len(groups) <= 1:
        return True
    first = min(line["words"], key=lambda w: w["x0"])
    return bool(_FOOTNOTE_MARKER_RE.match(clean_text(first["t"]).strip()))


def _empty_evidence() -> dict:
    """No-geometry evidence block for a failed lookup (stable JSON shape)."""
    return {"header": None, "row": None, "cell": None, "unit": None}


def _empty_extraction(reason: str, failure: str = "unknown") -> dict:
    return {
        "row_located": False, "header_located": False, "row_unique": False, "header_unique": False,
        "cell": "", "cell_kind": "none", "dash_cell": False,
        "unit_cell": "", "unit_from_merged_cell": False, "pairs": [],
        "header_y": None, "row_y": None,
        "header_candidates_with_content": 0,
        "evidence": _empty_evidence(), "failure": failure,
        "reasons": [reason],
    }


def _union_box(words: list[dict]) -> list[float] | None:
    """Union of word boxes as normalised top-down [x0, y0, x1, y1], or None."""
    if not words:
        return None
    return [round(min(float(w["x0"]) for w in words), 6),
            round(min(float(w["y0"]) for w in words), 6),
            round(max(float(w["x1"]) for w in words), 6),
            round(max(float(w["y1"]) for w in words), 6)]


def _evidence_item(words: list[dict]) -> dict:
    """Printed text plus its word boxes: the geometry behind one lookup step."""
    return {
        "text": " ".join(w["t"] for w in words),
        "box": _union_box(words),
        "words": [{"text": w["t"], "box": _union_box([w])} for w in words],
    }


def _cell_unit_words(cell_words: list[dict], pairs: list[list]) -> list[dict]:
    """Cell words that carry a unit bound to one of the parsed quantities.

    Covers a separate unit token ("200 MHz") and a unit attached to its number
    ("0.02%", "5.5V").  Only words actually in the cell are considered.
    """
    units = {canonical_unit(str(unit)) for _, unit in pairs if unit}
    if not units:
        return []
    matched = []
    for word in cell_words:
        token = clean_text(word["t"]).strip(",;:()")
        if is_unit_token(token) and canonical_unit(token) in units:
            matched.append(word)
            continue
        match = re.match(r"^[±]?[+-]?\d+(?:\.\d+)?(.*)$", token)
        if match:
            tail = match.group(1).strip(" \t,;:()")
            if tail and is_unit_token(tail) and canonical_unit(tail) in units:
                matched.append(word)
    return matched


def _line_word_height(line: dict) -> float:
    """Median word-box height of one line (the scale for label word gaps)."""
    heights = [max(w["y1"] - w["y0"], 1e-6) for w in line["words"]]
    return statistics.median(heights) if heights else 1e-6


def _match_is_complete(tokens: list[tuple[int, str, dict]], first: int, last: int,
                       line_height: float) -> bool:
    """True when a matched token run is a whole printed label, not a substring.

    A neighbouring word closer than ``LABEL_INLINE_GAP * line_height`` is
    printed as part of the same label; a wider gap is a column boundary.  Only
    word-box geometry is inspected.
    """
    limit = LABEL_INLINE_GAP * line_height
    if first > 0 and tokens[first][2]["x0"] - tokens[first - 1][2]["x1"] <= limit:
        return False
    if last + 1 < len(tokens) and tokens[last + 1][2]["x0"] - tokens[last][2]["x1"] <= limit:
        return False
    return True


def _wrapped_anchor_hits(lines: list[dict], start: int, end: int,
                         wanted: list[str],
                         footnote_digits: set[str] | frozenset = frozenset()) -> list[dict]:
    """Match an anchor label wrapped over two or more adjacent lines.

    Each line carries a non-empty contiguous part of the anchor.  Continuation
    lines start at the same left x as the first part (the label's own column).
    Returns matches anchored at ``start``, which is also the value line for
    that label.
    """
    if len(wanted) < 2 or start + 1 >= end:
        return []
    hits: list[dict] = []

    def extend(line_idx: int, token_idx: int, want_idx: int, label_x: float,
               segments: list[tuple[int, int, int]]) -> None:
        tokens = _tokens(lines[line_idx])
        j = token_idx
        while (j < len(tokens) and want_idx < len(wanted)
               and _token_matches(tokens[j][1], wanted[want_idx], tokens[j][2],
                                  lines[line_idx], footnote_digits)):
            want_idx += 1
            j += 1
            parts = segments + [(line_idx, token_idx, j - 1)]
            if want_idx == len(wanted):
                if len(parts) >= 2:
                    hits.append({"start_line": start, "end_line": line_idx, "segments": parts})
                continue
            next_idx = line_idx + 1
            skipped = 0
            while next_idx < end and skipped <= WRAPPED_LABEL_SKIP_LINES:
                if any(abs(w["x0"] - label_x) <= WRAPPED_LABEL_X_TOL
                       for w in lines[next_idx]["words"]):
                    break
                next_idx += 1
                skipped += 1
            if next_idx >= end or skipped > WRAPPED_LABEL_SKIP_LINES:
                continue
            for b, (_, token, word) in enumerate(_tokens(lines[next_idx])):
                if (_token_matches(token, wanted[want_idx], word, lines[next_idx], footnote_digits)
                        and abs(word["x0"] - label_x) <= WRAPPED_LABEL_X_TOL):
                    extend(next_idx, b, want_idx, label_x, parts)

    for a, (_, token, word) in enumerate(_tokens(lines[start])):
        if _token_matches(token, wanted[0], word, lines[start], footnote_digits):
            extend(start, a, 0, word["x0"], [])
    return hits


def _wrapped_value_line(lines: list[dict], hit: dict, lo: float, hi: float) -> int | None:
    """First line inside a wrapped label's span with content in the column."""
    for line_idx in range(hit["start_line"], hit["end_line"] + 1):
        line = lines[line_idx]
        if _looks_like_footnote(line):
            continue
        kind = _cell_kind(_words_in_band(line["words"], lo, hi))
        if kind in ("value", "dash"):
            return line_idx
    return None


def _section_end(lines: list[dict], li: int, row_anchor: str, wanted_header: list[str],
                 footnote_digits: set[str] | frozenset = frozenset()) -> int:
    """Index of the next table header (or line repeating the column) below li."""
    for lj in range(li + 1, len(lines)):
        boundary = _looks_like_header(lines[lj])
        if (not boundary and not _looks_like_prose(lines[lj])
                and not _anchor_positions(_tokens(lines[lj]), row_anchor,
                                          lines[lj], footnote_digits)):
            boundary = bool(_sequence_positions(_tokens(lines[lj]), wanted_header,
                                                lines[lj], footnote_digits))
        if boundary:
            return lj
    return len(lines)


def _candidate_info(lines: list[dict], li: int, first: int, last: int,
                    tokens: list[tuple[int, str, dict]], hits: list[tuple[int, int]],
                    section_end: int, row_anchor: str, wanted_row: list[str],
                    header_anchor: str, require_complete: bool,
                    footnote_digits: set[str] | frozenset = frozenset()) -> tuple[dict, str | None]:
    """Rows of the requested anchor under one header hit, with cell geometry."""
    lo, hi = _band(tokens, first, last)
    rows = []
    wrapped_cache: dict[int, list[dict]] = {}
    for rj in range(li + 1, section_end):
        row_line = lines[rj]
        if _looks_like_footnote(row_line):
            continue
        row_tokens = _tokens(row_line)
        single_hits = _anchor_positions(row_tokens, row_anchor, row_line, footnote_digits)
        wrapped_hits = []
        if not single_hits:
            # The wrapped label may have started on an earlier line; attach it
            # to the first line in its span with content in this column
            # (normally the start line).
            for start_li in range(li + 1, rj + 1):
                if start_li not in wrapped_cache:
                    wrapped_cache[start_li] = _wrapped_anchor_hits(
                        lines, start_li, section_end, wanted_row, footnote_digits)
                for hit in wrapped_cache[start_li]:
                    if (hit["start_line"] <= rj <= hit["end_line"]
                            and _wrapped_value_line(lines, hit, lo, hi) == rj):
                        wrapped_hits.append(hit)
        if not single_hits and not wrapped_hits:
            continue
        row_height = _line_word_height(row_line)
        complete_single = [
            (s, e) for s, e in single_hits
            if _match_is_complete(row_tokens, s, e, row_height)
        ]
        complete_wrapped = []
        for hit in wrapped_hits:
            if all(_match_is_complete(_tokens(lines[seg_li]), s, e,
                                      _line_word_height(lines[seg_li]))
                   for seg_li, s, e in hit["segments"]):
                complete_wrapped.append(hit)
        complete = bool(complete_single or complete_wrapped)
        if complete:
            single_hits, wrapped_hits = complete_single, complete_wrapped
        cell_words = _words_in_band(row_line["words"], lo, hi)
        kind = _cell_kind(cell_words)
        rows.append({
            "li": rj, "hits": single_hits, "wrapped_hits": wrapped_hits,
            "complete": complete,
            "cell_words": cell_words, "cell_kind": kind,
            "content": kind in ("value", "dash"),
        })
    content_rows = [r for r in rows if r["content"]]
    if require_complete:
        content_rows = [r for r in content_rows if r["complete"]]
    info = {"li": li, "first": first, "last": last, "lo": lo, "hi": hi,
            "tokens": tokens, "rows": rows, "content_rows": content_rows,
            "header_hits": hits, "section_end": section_end}
    empty_reason = None
    if require_complete and not content_rows:
        if any(r["complete"] and r["cell_kind"] == "none" for r in rows):
            empty_reason = (f"row anchor {row_anchor!r} matches an empty cell "
                            f"below header {header_anchor!r}")
    return info, empty_reason


def _extract_quantity_base(words: list[dict], row_anchor: str, header_anchor: str) -> dict:
    """Extract the cell at (row_anchor, column header_anchor) on one page.

    The arguments are only the word boxes and the two printed anchors; the
    lookup has no access to an expected value, expected unit or tolerance.

    Header candidates are tried from the bottom of the page upwards.  Each
    candidate owns the lines below it until the next table header, and wins
    when one of those lines carries the row anchor and numeric (or dash-only)
    content in its column band.  Among matching row lines the nearest below the
    header is used.

    Besides the parsed quantities the result carries ``evidence``: the word
    boxes of the matched header anchor, row anchor, cell and unit, each with
    its union box ``[x0, y0, x1, y1]`` in normalised top-down page coordinates.
    ``header_candidates_with_content`` counts every header candidate that
    yields row content at the chosen match strength, so a caller can refuse a
    page where the same question has more than one plausible table section.
    """
    lines = lines_from_words(words)
    # Digits printed as raised footnote markers on this page; a trailing
    # digit glued to a label word is only a footnote reference when its digit
    # is one of these and its own word box shows the raised superscript.
    footnote_digits = _footnote_marker_digits(lines)
    header_candidates = []
    for li, line in enumerate(lines):
        if _looks_like_prose(line):
            continue
        tokens = _tokens(line)
        hits = _anchor_positions(tokens, header_anchor, line, footnote_digits)
        if hits:
            header_candidates.append((li, hits, tokens))
    if not header_candidates:
        return _empty_extraction(f"header anchor {header_anchor!r} not found on page",
                                 "missing_header")

    wanted_row = _anchor_wanted(row_anchor)
    wanted_header = _anchor_wanted(header_anchor)
    best_header = None
    chosen_require_complete = True
    # First pass accepts only rows whose anchor is the complete printed label;
    # a second pass falls back to substring matches when no complete label has
    # content in the column.  Both passes walk headers bottom-up and keep the
    # table-section boundary, so a row cannot fall through to another table.
    for require_complete in (True, False):
        for li, hits, tokens in reversed(header_candidates):
            # The table section ends at the next printed header row.  This keeps
            # a row from a lower table from falling through to an upper table
            # whose column has the same name (PCA9685 Tables 13/14).
            section_end = _section_end(lines, li, row_anchor, wanted_header, footnote_digits)
            empty_complete_reason = None
            for first, last in hits:
                info, empty_here = _candidate_info(
                    lines, li, first, last, tokens, hits, section_end,
                    row_anchor, wanted_row, header_anchor, require_complete, footnote_digits)
                if info["content_rows"]:
                    best_header = info
                    chosen_require_complete = require_complete
                    break
                if require_complete and empty_complete_reason is None and empty_here:
                    empty_complete_reason = empty_here
            if best_header is not None:
                break
            if empty_complete_reason is not None:
                return _empty_extraction(empty_complete_reason, "empty_cell")
        if best_header is not None:
            break
    if best_header is None:
        return _empty_extraction(f"row anchor {row_anchor!r} not found below header {header_anchor!r} "
                                 "with numeric or dash content in that column", "missing_row")

    # Count every table section on the page that answers the same question at
    # the chosen match strength.  The selected answer is still the lowest one
    # (unchanged benchmark behaviour); callers that need a single unambiguous
    # answer can refuse when this is greater than one.
    header_candidates_with_content = 0
    for li, hits, tokens in header_candidates:
        section_end = _section_end(lines, li, row_anchor, wanted_header, footnote_digits)
        for first, last in hits:
            info, _ = _candidate_info(
                lines, li, first, last, tokens, hits, section_end,
                row_anchor, wanted_row, header_anchor, chosen_require_complete, footnote_digits)
            if info["content_rows"]:
                header_candidates_with_content += 1

    header = best_header
    li = header["li"]
    header_line = lines[li]
    section_end = header["section_end"]
    chosen_row = header["content_rows"][0]  # lines are in y order: nearest below
    row_line = lines[chosen_row["li"]]
    cell_words = chosen_row["cell_words"]
    cell_text = " ".join(w["t"] for w in cell_words)
    cell_kind = chosen_row["cell_kind"]

    # Unit column on the same header line ("Unit"/"UNIT"/"Units").
    unit_band = None
    for ui, (_, folded, _word) in enumerate(header["tokens"]):
        if folded in ("unit", "units"):
            unit_band = _band(header["tokens"], ui, ui)
            break
    unit_cell = ""
    unit_cell_words: list[dict] = []
    unit_word: dict | None = None
    unit_from_merged = False
    if unit_band is not None:
        unit_cell_words = _words_in_band(row_line["words"], unit_band[0], unit_band[1])
        unit_cell = " ".join(w["t"] for w in unit_cell_words)
        if not unit_cell and cell_kind == "value":
            # Vertically merged unit cell: the unit glyphs are centred over
            # the whole merged cell, so they sit on some other line inside the
            # same table section.  Borrow the nearest unit word in the unit
            # band within MERGED_UNIT_WINDOW; a candidate printed on another
            # row that already has numeric content in this column is penalised
            # because that unit is likely that row's own.
            best = None
            for lj in range(li + 1, section_end):
                if lj == chosen_row["li"]:
                    continue
                other = lines[lj]
                if _looks_like_footnote(other):
                    continue
                dy = abs(other["y"] - row_line["y"])
                if dy > MERGED_UNIT_WINDOW:
                    continue
                other_kind = _cell_kind(_words_in_band(other["words"], header["lo"], header["hi"]))
                other_populated = other_kind in ("value", "dash")
                score = dy + (ROW_OWNERSHIP_PENALTY if other_populated else 0.0)
                for word in _words_in_band(other["words"], unit_band[0], unit_band[1]):
                    if is_unit_token(word["t"]) and (best is None or score < best[0]):
                        best = (score, word)
            if best is not None:
                unit_word = best[1]
                unit_cell = unit_word["t"]
                unit_from_merged = True

    pairs = [] if cell_kind == "dash" else parse_quantity_pairs(cell_text)
    # A unit kept in the row's unit column binds to the cell's numbers only
    # when the cell itself carries no unit (a range that prints its unit on
    # the upper bound already has one and is left as printed).
    cell_has_own_unit = any(p[1] for p in pairs)
    unit_canon = canonical_unit(unit_cell) if unit_cell and is_unit_token(unit_cell) else None
    if unit_canon and pairs and not cell_has_own_unit:
        for pair in pairs:
            pair[1] = unit_canon

    reasons = []
    if len(header["header_hits"]) > 1:
        reasons.append(f"header anchor {header_anchor!r} appears {len(header['header_hits'])} times "
                       f"on line y={header_line['y']:.3f}")
    row_hits = len(chosen_row["hits"]) + len(chosen_row["wrapped_hits"])
    if len(header["content_rows"]) > 1:
        reasons.append(f"row anchor {row_anchor!r} matches {len(header['content_rows'])} rows "
                       "with content in that column")
    elif row_hits > 1:
        reasons.append(f"row anchor {row_anchor!r} appears {row_hits} times on line "
                       f"y={row_line['y']:.3f}")

    # Evidence: the printed words and normalised boxes behind each step.
    header_words = [header["tokens"][i][2] for i in range(header["first"], header["last"] + 1)]
    header_ev = _evidence_item(header_words)
    header_ev["y"] = round(header_line["y"], 4)

    row_tokens = _tokens(row_line)
    row_anchor_words: list[dict] = []
    row_lines_ev: list[dict] = []
    for start, end in chosen_row["hits"]:
        hit_words = [row_tokens[i][2] for i in range(start, end + 1)]
        row_anchor_words.extend(hit_words)
        line_ev = _evidence_item(hit_words)
        line_ev["y"] = round(row_line["y"], 4)
        row_lines_ev.append(line_ev)
    for hit in chosen_row["wrapped_hits"]:
        for seg_li, start, end in hit["segments"]:
            seg_tokens = _tokens(lines[seg_li])
            hit_words = [seg_tokens[i][2] for i in range(start, end + 1)]
            row_anchor_words.extend(hit_words)
            line_ev = _evidence_item(hit_words)
            line_ev["y"] = round(lines[seg_li]["y"], 4)
            row_lines_ev.append(line_ev)
    row_ev = _evidence_item(row_anchor_words)
    row_ev["y"] = round(row_line["y"], 4)
    row_ev["lines"] = row_lines_ev

    cell_ev = _evidence_item(cell_words)
    cell_ev["y"] = round(row_line["y"], 4)

    unit_source = None
    evidence_unit_words: list[dict] = []
    if pairs and cell_has_own_unit:
        unit_source = "cell"
        evidence_unit_words = _cell_unit_words(cell_words, pairs)
    elif unit_canon and pairs and not cell_has_own_unit:
        if unit_from_merged:
            unit_source = "merged_unit_cell"
            evidence_unit_words = [unit_word] if unit_word is not None else []
        else:
            unit_source = "unit_column"
            evidence_unit_words = list(unit_cell_words)
    unit_ev = _evidence_item(evidence_unit_words)
    unit_ev["source"] = unit_source
    if not unit_ev["text"] and unit_source == "cell":
        bound = [str(unit) for _, unit in pairs if unit]
        unit_ev["text"] = bound[0] if bound else ""
    if evidence_unit_words:
        unit_ev["y"] = round(sum(0.5 * (w["y0"] + w["y1"]) for w in evidence_unit_words)
                             / len(evidence_unit_words), 4)

    evidence = {
        "header": header_ev, "row": row_ev, "cell": cell_ev, "unit": unit_ev,
        "coordinates": COORDINATES,
    }
    return {
        "row_located": True,
        "header_located": True,
        "row_unique": len(header["content_rows"]) == 1 and row_hits == 1,
        "header_unique": len(header["header_hits"]) == 1,
        "header_candidates_with_content": header_candidates_with_content,
        "cell": cell_text,
        "cell_kind": cell_kind,
        "dash_cell": cell_kind == "dash",
        "unit_cell": unit_cell,
        "unit_from_merged_cell": unit_from_merged,
        "pairs": pairs,
        "header_y": round(header_line["y"], 4),
        "row_y": round(row_line["y"], 4),
        "evidence": evidence,
        "failure": None,
        "reasons": reasons,
    }


def extract_quantity(words: list[dict], row_anchor: str, header_anchor: str) -> dict:
    """Extract a spec value using only the two printed table anchors."""
    return _extract_quantity_base(words, row_anchor, header_anchor)


def extract_quantity_conditioned(words: list[dict], row_anchor: str, header_anchor: str,
                                 condition: str) -> dict:
    """Extract a spec value associated with an explicit printed condition."""
    result = _extract_quantity_base(words, row_anchor, header_anchor)
    match = locate_condition(words, result.get("evidence", {}).get("row"), condition)
    result["condition"] = {"anchor": condition, "status": match["status"],
                           "matches": match["matches"]}
    if match["status"] != "unique":
        result["failure"] = ("missing_condition" if match["status"] == "absent"
                             else "ambiguous_condition")
        result["reasons"] = [f"condition {condition!r} has {match['status']} association "
                             "within the selected parameter group"]
    elif result.get("failure") is None and match["matches"]:
        lines = lines_from_words(words)
        condition_y = match["matches"][0]["y"]
        c_lines = [line for line in lines if abs(line["y"] - condition_y) < 0.00006]
        cell_box = result.get("evidence", {}).get("cell", {}).get("box")
        # A condition-specific answer must not retain the base row value if
        # the matched condition line has no defensible value in this column.
        inherited_pairs = result.get("pairs", [])
        inherited_cell = result.get("cell", "")
        inherited_cell_evidence = result.get("evidence", {}).get("cell")
        inherited_unit = next((unit for _, unit in inherited_pairs if unit), None)
        result["pairs"] = []
        result["value"] = None
        result["cell"] = ""
        if result.get("evidence"):
            result["evidence"]["cell"] = None
        if result.get("unit_from_merged_cell"):
            result["unit_from_merged_cell"] = False
        candidates = []
        if c_lines and cell_box:
            center = 0.5 * (cell_box[0] + cell_box[2])
            half_width = 0.5 * (cell_box[2] - cell_box[0]) + 0.02
            for word in c_lines[0]["words"]:
                word_center = 0.5 * (word["x0"] + word["x1"])
                if abs(word_center - center) <= half_width:
                    pairs = parse_quantity_pairs(word["t"])
                    if pairs:
                        candidates.append((word, pairs))
        if len(candidates) == 1 and len(candidates[0][1]) == 1:
            word, pairs = candidates[0]
            if inherited_unit and pairs[0][1] is None:
                pairs[0][1] = inherited_unit
            result["pairs"] = pairs
            result["cell"] = word["t"]
            result["evidence"]["cell"] = _evidence_item([word])
            result["value"] = pairs[0][0]
        elif c_lines and not any(
                parse_quantity_pairs(w["t"])
                for w in c_lines[0]["words"]
                if w["x0"] > match["matches"][0]["box"][2] + 0.005):
            # A row-wide condition with no numeric value after the condition
            # phrase qualifies the selected row value. Numeric text elsewhere
            # on that line is not silently treated as an answer.
            if inherited_pairs:
                result["pairs"] = inherited_pairs
                result["value"] = inherited_pairs[0][0]
                result["cell"] = inherited_cell
                result["evidence"]["cell"] = inherited_cell_evidence
        else:
            result["failure"] = "ambiguous_value" if candidates else "missing_value"
            result["reasons"] = ["condition line has no unique numeric value in selected column"]
    return result


def locate_condition(words: list[dict], row_evidence: dict | None, condition: str) -> dict:
    """Locate a unique printed condition within the selected parameter group.

    The condition is matched as a contiguous folded-token phrase to the right
    of the selected row label. Its group starts at that row and ends at the
    next printed label farther left. Only printed geometry and text are used.
    """
    lines = lines_from_words(words)
    row_box = (row_evidence or {}).get("box")
    if not row_box:
        return {"status": "absent", "matches": []}
    row_y = float(row_evidence.get("y", row_box[1]))
    row_x = float(row_box[0])
    row_end_x = float(row_box[2])
    if not _anchor_wanted(condition):
        return {"status": "absent", "matches": []}
    # Row evidence stores a rounded line y. Choose the nearest geometry line
    # rather than the next line below it, otherwise a condition printed on
    # the row's own baseline (or a line fractionally above due to rounding)
    # can be silently skipped.
    start = min(range(len(lines)), key=lambda i: abs(lines[i]["y"] - row_y)) if lines else None
    if start is None or abs(lines[start]["y"] - row_y) > 0.02:
        return {"status": "absent", "matches": []}
    end = len(lines)
    row_is_wrapped = len(row_evidence.get("lines", [])) > 1
    for i in range(start + 1, len(lines)):
        left_words = [w for w in lines[i]["words"] if w["x0"] <= row_x + 0.03]
        if not left_words:
            continue
        label_edge = max(w["x1"] for w in left_words)
        starts_at_row_label = abs(min(w["x0"] for w in left_words) - row_x) <= 0.03
        if row_is_wrapped and starts_at_row_label and label_edge <= row_end_x + 0.035:
            continue  # wrapped continuation of this parameter label
        end = i
        break
    matches = []
    for line in lines[start:end]:
        tokens = _tokens(line)
        for first, last in _anchor_positions(tokens, condition, line):
            found = [tokens[i][2] for i in range(first, last + 1)]
            if min(w["x0"] for w in found) < row_x - 0.035:
                continue
            matches.append(_evidence_item(found) | {"y": round(line["y"], 4)})
    status = "unique" if len(matches) == 1 else ("ambiguous" if matches else "absent")
    return {"status": status, "matches": matches}


__all__ = [
    "LAYOUT", "COORDINATES", "LABEL_INLINE_GAP", "MERGED_UNIT_WINDOW", "ROW_OWNERSHIP_PENALTY",
    "WRAPPED_LABEL_X_TOL",
    "clean_text", "fold_token", "canonical_unit", "is_unit_token",
    "normalize_numeric_text", "parse_quantity_pairs",
    "words_from_quads", "recorded_words_to_boxes", "words_to_recorded", "lines_from_words",
    "extract_quantity", "extract_quantity_conditioned",
]
