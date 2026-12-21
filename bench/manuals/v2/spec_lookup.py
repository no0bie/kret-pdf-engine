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
* A row anchor normally occupies one line.  A label wrapped over two adjacent
  lines is matched when the first part of the anchor is printed on one line
  and the continuation starts on the next line at the same left x; the first
  line is the value line (the sub-row printed beside the start of the label).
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
  signs, a stray space before a decimal point as printed in Tektronix
  "2 .0 GS/s"); a unit token attached to the number (``0.02%``) or following it
  (``200 MHz``) binds to that number.  When the cell's numbers carry no unit of
  their own, the unit column's canonical unit binds to them; a range that
  prints its unit on the upper bound keeps it.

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

# A unit cell merged over several rows is printed at most this far from the
# requested row (fraction of page height); the benchmark documents this
# distance heuristic.  A unit printed on another populated row is penalised by
# ROW_OWNERSHIP_PENALTY so it is only borrowed when no closer free-standing
# merged cell exists.
MERGED_UNIT_WINDOW = 0.06
ROW_OWNERSHIP_PENALTY = 0.02

# A wrapped row label continues on the next line in the same left column; the
# start x of the continuation must be within this fraction of the page width.
WRAPPED_LABEL_X_TOL = 0.02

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
    """Group word boxes into lines (same vertical tolerance as glyph lines)."""
    lines: list[dict] = []
    for word in sorted(words, key=lambda w: w["yc"]):
        height = max(word["y1"] - word["y0"], 1e-6)
        best = None
        for line in lines:
            if abs(word["yc"] - line["yc"]) <= 0.72 * max(line["h"], height):
                if best is None or abs(word["yc"] - line["yc"]) < abs(word["yc"] - best["yc"]):
                    best = line
        if best is None:
            lines.append({"yc": word["yc"], "h": height, "words": [word]})
        else:
            best["words"].append(word)
            best["yc"] = sum(w["yc"] for w in best["words"]) / len(best["words"])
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


def _sequence_positions(tokens: list[tuple[int, str, dict]], wanted: list[str]) -> list[int]:
    """Start indices of contiguous wanted folded tokens in one line's tokens."""
    if not wanted:
        return []
    return [start for start in range(len(tokens) - len(wanted) + 1)
            if all(tokens[start + j][1] == wanted[j] for j in range(len(wanted)))]


def _anchor_positions(tokens: list[tuple[int, str, dict]], anchor: str) -> list[tuple[int, int]]:
    """Contiguous subsequence matches of the anchor's folded tokens."""
    wanted = _anchor_wanted(anchor)
    return [(start, start + len(wanted) - 1)
            for start in _sequence_positions(tokens, wanted)]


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
    return len(groups) >= 3 and all(len(group) <= 2 for group in groups)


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
                         wanted: list[str]) -> list[dict]:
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
        while j < len(tokens) and want_idx < len(wanted) and tokens[j][1] == wanted[want_idx]:
            want_idx += 1
            j += 1
            parts = segments + [(line_idx, token_idx, j - 1)]
            if want_idx == len(wanted):
                if len(parts) >= 2:
                    hits.append({"start_line": start, "end_line": line_idx, "segments": parts})
                continue
            if line_idx + 1 >= end:
                continue
            for b, (_, token, word) in enumerate(_tokens(lines[line_idx + 1])):
                if token == wanted[want_idx] and abs(word["x0"] - label_x) <= WRAPPED_LABEL_X_TOL:
                    extend(line_idx + 1, b, want_idx, label_x, parts)

    for a, (_, token, word) in enumerate(_tokens(lines[start])):
        if token == wanted[0]:
            extend(start, a, 0, word["x0"], [])
    return hits


def _section_end(lines: list[dict], li: int, row_anchor: str, wanted_header: list[str]) -> int:
    """Index of the next table header (or line repeating the column) below li."""
    for lj in range(li + 1, len(lines)):
        boundary = _looks_like_header(lines[lj])
        if (not boundary and not _looks_like_prose(lines[lj])
                and not _anchor_positions(_tokens(lines[lj]), row_anchor)):
            boundary = bool(_sequence_positions(_tokens(lines[lj]), wanted_header))
        if boundary:
            return lj
    return len(lines)


def _candidate_info(lines: list[dict], li: int, first: int, last: int,
                    tokens: list[tuple[int, str, dict]], hits: list[tuple[int, int]],
                    section_end: int, row_anchor: str, wanted_row: list[str],
                    header_anchor: str, require_complete: bool) -> tuple[dict, str | None]:
    """Rows of the requested anchor under one header hit, with cell geometry."""
    lo, hi = _band(tokens, first, last)
    rows = []
    for rj in range(li + 1, section_end):
        row_line = lines[rj]
        row_tokens = _tokens(row_line)
        single_hits = _anchor_positions(row_tokens, row_anchor)
        wrapped_hits = [] if single_hits else _wrapped_anchor_hits(
            lines, rj, section_end, wanted_row)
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


def extract_quantity(words: list[dict], row_anchor: str, header_anchor: str) -> dict:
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
    header_candidates = []
    for li, line in enumerate(lines):
        if _looks_like_prose(line):
            continue
        tokens = _tokens(line)
        hits = _anchor_positions(tokens, header_anchor)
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
            section_end = _section_end(lines, li, row_anchor, wanted_header)
            empty_complete_reason = None
            for first, last in hits:
                info, empty_here = _candidate_info(
                    lines, li, first, last, tokens, hits, section_end,
                    row_anchor, wanted_row, header_anchor, require_complete)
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
        section_end = _section_end(lines, li, row_anchor, wanted_header)
        for first, last in hits:
            info, _ = _candidate_info(
                lines, li, first, last, tokens, hits, section_end,
                row_anchor, wanted_row, header_anchor, chosen_require_complete)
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


__all__ = [
    "LAYOUT", "COORDINATES", "LABEL_INLINE_GAP", "MERGED_UNIT_WINDOW", "ROW_OWNERSHIP_PENALTY",
    "WRAPPED_LABEL_X_TOL",
    "clean_text", "fold_token", "canonical_unit", "is_unit_token",
    "normalize_numeric_text", "parse_quantity_pairs",
    "words_from_quads", "recorded_words_to_boxes", "words_to_recorded", "lines_from_words",
    "extract_quantity",
]
