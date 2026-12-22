#!/usr/bin/env python3
"""Regression test: layout reconstruction and Unicode cross-span search.

Drives bp_layout_order(), bp_layout_search_spans(), bp_layout_search() and
bp_layout_search_ex() through the shared library with synthetic text spans
(no PDF parsing involved), so the reading-order heuristics and the Unicode
normalization/search semantics are tested deterministically.

Usage: python3 tests/layout.py [path/to/libkret_pdf_engine.so]
"""
import ctypes as C
import math
import os
import random
import sys
from pathlib import Path


# ---------------------------------------------------------------------------
# ctypes bindings
# ---------------------------------------------------------------------------

class TextSpan(C.Structure):
    _fields_ = [
        ("text", C.c_char_p),
        ("x0", C.c_double),
        ("y0", C.c_double),
        ("x1", C.c_double),
        ("y1", C.c_double),
        ("font_size", C.c_double),
    ]


class SearchHit(C.Structure):
    _fields_ = [
        ("page_idx", C.c_int),
        ("snippet", C.c_char * 256),
        ("x0", C.c_double),
        ("y0", C.c_double),
        ("x1", C.c_double),
        ("y1", C.c_double),
    ]


class SearchReport(C.Structure):
    _fields_ = [
        ("pages_total", C.c_int),
        ("pages_scanned", C.c_int),
        ("pages_failed", C.c_int),
        ("pages_remaining", C.c_int),
        ("hit_limit_reached", C.c_int),
        ("incomplete", C.c_int),
        ("stop_reason", C.c_int),
    ]


LIB = None


def load_library(argv):
    global LIB
    candidates = []
    if len(argv) > 1:
        candidates.append(argv[1])
    env = os.environ.get("KRET_PDF_LIB")
    if env:
        candidates.append(env)
    here = Path(__file__).resolve().parent.parent
    candidates += [
        str(here / "build" / "libkret_pdf_engine.so"),
        str(here / "build" / "libkret_pdf_engine.dylib"),
    ]
    for c in candidates:
        if c and Path(c).is_file():
            LIB = C.CDLL(c)
            break
    if LIB is None:
        raise SystemExit("library not found; usage: python3 tests/layout.py /path/to/libkret_pdf_engine.so")

    LIB.bp_layout_order.argtypes = [C.POINTER(TextSpan), C.c_int]
    LIB.bp_layout_order.restype = None
    LIB.bp_layout_order_lines.argtypes = [C.POINTER(TextSpan), C.c_int]
    LIB.bp_layout_order_lines.restype = None
    LIB.bp_layout_has_columns.argtypes = [C.POINTER(TextSpan), C.c_int]
    LIB.bp_layout_has_columns.restype = C.c_int
    LIB.bp_layout_stream_is_column_major.argtypes = [C.POINTER(TextSpan), C.c_int]
    LIB.bp_layout_stream_is_column_major.restype = C.c_int
    LIB.bp_layout_search_spans.argtypes = [
        C.POINTER(TextSpan), C.c_int, C.c_char_p,
        C.POINTER(C.POINTER(SearchHit)), C.POINTER(C.c_int), C.c_int,
    ]
    LIB.bp_layout_search_spans.restype = C.c_int
    LIB.bp_layout_search.argtypes = [
        C.c_void_p, C.c_char_p, C.POINTER(C.POINTER(SearchHit)),
        C.POINTER(C.c_int), C.c_int,
    ]
    LIB.bp_layout_search.restype = C.c_int
    LIB.bp_layout_search_ex.argtypes = [
        C.c_void_p, C.c_char_p, C.POINTER(C.POINTER(SearchHit)),
        C.POINTER(C.c_int), C.c_int, C.c_int, C.c_double, C.POINTER(SearchReport),
    ]
    LIB.bp_layout_search_ex.restype = C.c_int
    LIB.bp_free_search_hits.argtypes = [C.POINTER(SearchHit)]
    LIB.bp_free_search_hits.restype = None


# ---------------------------------------------------------------------------
# Span / hit helpers
# ---------------------------------------------------------------------------

class SpanSet:
    """Builds a ctypes TextSpan array and keeps the text buffers alive."""

    def __init__(self):
        self._keep = []
        self._specs = []

    def add(self, text, box, fs=10.0):
        if text is None:
            self._specs.append((None, box, fs))
            return
        b = text if isinstance(text, bytes) else text.encode("utf-8")
        buf = C.create_string_buffer(b)
        self._keep.append(buf)
        self._specs.append((C.cast(buf, C.c_char_p), box, fs))

    def build(self):
        n = len(self._specs)
        arr = (TextSpan * max(1, n))()
        for i, (ptr, box, fs) in enumerate(self._specs):
            ts = TextSpan()
            ts.text = ptr
            ts.x0, ts.y0, ts.x1, ts.y1 = box
            ts.font_size = fs
            arr[i] = ts
        return arr


def make_array(specs):
    ss = SpanSet()
    for item in specs:
        text, box = item[0], item[1]
        fs = item[2] if len(item) > 2 else 10.0
        ss.add(text, box, fs)
    return ss, ss.build()


def order_texts(specs):
    _ss, arr = make_array(specs)
    LIB.bp_layout_order(arr, len(specs))
    out = []
    for i in range(len(specs)):
        t = arr[i].text
        out.append(None if t is None else t.decode("utf-8", "replace"))
    return out


class Hit:
    def __init__(self, page_idx, snippet, x0, y0, x1, y1):
        self.page_idx = page_idx
        self.snippet = snippet
        self.x0, self.y0, self.x1, self.y1 = x0, y0, x1, y1


def search_specs(specs, query, max_hits=100, raw_query=None):
    ss, arr = make_array(specs)
    before = [arr[i].text for i in range(len(specs))]
    if raw_query is not None:
        q = raw_query
    elif isinstance(query, bytes):
        q = query
    else:
        q = query.encode("utf-8")
    hits_p = C.POINTER(SearchHit)()
    n = C.c_int(-7)
    rc = LIB.bp_layout_search_spans(arr, len(specs), q, C.byref(hits_p), C.byref(n), max_hits)
    hits = []
    for i in range(n.value):
        h = hits_p[i]
        snippet = bytes(h.snippet).split(b"\x00", 1)[0]
        hits.append(Hit(h.page_idx, snippet, h.x0, h.y0, h.x1, h.y1))
    if hits_p:
        LIB.bp_free_search_hits(hits_p)
    after = [arr[i].text for i in range(len(specs))]
    assert before == after, "bp_layout_search_spans modified the caller's span array"
    return rc, hits, n.value


def snip(hit):
    return hit.snippet.decode("utf-8")


def close(a, b, tol=1e-9):
    return abs(a - b) <= tol


def check_box(hit, x0, y0, x1, y1, tag=""):
    assert close(hit.x0, x0) and close(hit.y0, y0) and close(hit.x1, x1) and close(hit.y1, y1), (
        "%s expected bbox (%g, %g, %g, %g), got (%g, %g, %g, %g)"
        % (tag, x0, y0, x1, y1, hit.x0, hit.y0, hit.x1, hit.y1))


def shuffled(specs, seed=1):
    r = random.Random(seed)
    out = list(specs)
    r.shuffle(out)
    return out


def lines_specs(texts, x0=0.08, x1=0.92, top=0.06, step=0.05, h=0.02):
    return [(t, (x0, top + i * step, x1, top + i * step + h)) for i, t in enumerate(texts)]


def expect_one(specs, query, **kw):
    rc, hits, n = search_specs(specs, query, **kw)
    assert rc == 0, "query %r: rc=%d" % (query, rc)
    assert n == 1 and len(hits) == 1, "query %r: expected 1 hit, got %d" % (query, n)
    return hits[0]


def expect_none(specs, query, **kw):
    rc, hits, n = search_specs(specs, query, **kw)
    assert rc == 0, "query %r: rc=%d" % (query, rc)
    assert n == 0 and not hits, "query %r: expected 0 hits, got %d" % (query, n)


# ---------------------------------------------------------------------------
# Reading order tests
# ---------------------------------------------------------------------------

def test_order_degenerate():
    LIB.bp_layout_order(None, 0)
    LIB.bp_layout_order(None, 5)
    empty = (TextSpan * 1)()
    LIB.bp_layout_order(empty, 0)
    specs = [("Only line", (0.1, 0.1, 0.6, 0.12))]
    assert order_texts(specs) == ["Only line"]
    assert order_texts([]) == []


def test_order_single_column_lines():
    rows = ["First line", "Second line", "Third line", "Fourth line"]
    specs = lines_specs(rows)
    assert order_texts(shuffled(specs, 3)) == rows


def test_order_same_row_left_to_right():
    specs = [
        ("Left", (0.10, 0.16, 0.18, 0.18)),
        ("Right", (0.19, 0.16, 0.27, 0.18)),
        ("world", (0.21, 0.10, 0.32, 0.12)),
        ("Hello", (0.10, 0.10, 0.20, 0.12)),
    ]
    assert order_texts(specs) == ["Hello", "world", "Left", "Right"]
    # Reading order feeds cross-span search: row then row.
    specs_full = [
        ("Hello", (0.10, 0.10, 0.20, 0.12)),
        ("world", (0.21, 0.10, 0.32, 0.12)),
        ("Left", (0.10, 0.16, 0.18, 0.18)),
        ("Right", (0.19, 0.16, 0.27, 0.18)),
    ]
    h = expect_one(shuffled(specs_full, 8), "world Left")
    assert snip(h) == "world Left"
    check_box(h, 0.10, 0.10, 0.32, 0.18)


TWO_COL_L = [
    ("Left alpha one", (0.08, 0.10, 0.44, 0.12)),
    ("Left beta two", (0.08, 0.15, 0.44, 0.17)),
    ("Left gamma three", (0.08, 0.20, 0.44, 0.22)),
]
TWO_COL_R = [
    ("Right delta one", (0.56, 0.10, 0.92, 0.12)),
    ("Right epsilon two", (0.56, 0.15, 0.92, 0.17)),
    ("Right zeta three", (0.56, 0.20, 0.92, 0.22)),
]


def test_order_two_column_column_major():
    specs = shuffled(TWO_COL_L + TWO_COL_R, 11)
    expected = [t for t, _ in TWO_COL_L] + [t for t, _ in TWO_COL_R]
    assert order_texts(specs) == expected
    # Phrase crossing the column boundary (last left line -> first right line).
    h = expect_one(specs, "three Right")
    assert snip(h) == "Left gamma three Right delta one"
    check_box(h, 0.08, 0.10, 0.92, 0.22)
    expect_none(specs, "Right three")
    # Hits are reported in reading order: left column first.
    rc, hits, n = search_specs(specs, "one")
    assert rc == 0 and n == 2
    assert snip(hits[0]) == "Left alpha one"
    assert snip(hits[1]) == "Right delta one"
    assert hits[0].x0 < 0.44 and hits[1].x0 >= 0.56
    check_box(hits[0], 0.08, 0.10, 0.44, 0.12, "left hit")
    check_box(hits[1], 0.56, 0.10, 0.92, 0.12, "right hit")


def test_order_two_column_with_title_footer():
    specs = [
        ("The Quarterly Report", (0.08, 0.04, 0.92, 0.075), 20.0),
        ("Alpha one", (0.08, 0.12, 0.44, 0.14)),
        ("Alpha two", (0.08, 0.17, 0.44, 0.19)),
        ("Alpha three", (0.08, 0.22, 0.44, 0.24)),
        ("Alpha four", (0.08, 0.27, 0.44, 0.29)),
        ("Gamma one", (0.56, 0.12, 0.92, 0.14)),
        ("Gamma two", (0.56, 0.17, 0.92, 0.19)),
        ("Gamma three", (0.56, 0.22, 0.92, 0.24)),
        ("Gamma four", (0.56, 0.27, 0.92, 0.29)),
        ("Page 1", (0.08, 0.35, 0.92, 0.375), 12.0),
    ]
    expected = [
        "The Quarterly Report",
        "Alpha one", "Alpha two", "Alpha three", "Alpha four",
        "Gamma one", "Gamma two", "Gamma three", "Gamma four",
        "Page 1",
    ]
    order = shuffled(specs, 5)
    assert order_texts(order) == expected
    h = expect_one(order, "four Gamma")
    assert snip(h) == "Alpha four Gamma one"
    check_box(h, 0.08, 0.12, 0.92, 0.29)
    h = expect_one(order, "Quarterly Report")
    check_box(h, 0.08, 0.04, 0.92, 0.075)
    h = expect_one(order, "page 1")
    check_box(h, 0.08, 0.35, 0.92, 0.375)
    # Query crossing title -> left column and right column -> footer.
    h = expect_one(order, "Report Alpha one")
    assert snip(h) == "The Quarterly Report Alpha one"
    h = expect_one(order, "four Page 1")
    assert snip(h) == "Gamma four Page 1"
    check_box(h, 0.08, 0.27, 0.92, 0.375)
    expect_none(order, "Page four")


def test_order_three_columns():
    cols = [
        (0.04, 0.22, ["Alpha col one", "Beta col two", "Gamma col three"]),
        (0.38, 0.58, ["Delta col one", "Epsilon col two", "Zeta col three"]),
        (0.72, 0.92, ["Eta col one", "Theta col two", "Iota col three"]),
    ]
    specs = []
    expected = []
    for x0, x1, texts in cols:
        for i, t in enumerate(texts):
            specs.append((t, (x0, 0.10 + i * 0.05, x1, 0.12 + i * 0.05)))
        expected += texts
    order = shuffled(specs, 21)
    assert order_texts(order) == expected
    rc, hits, n = search_specs(order, "col one")
    assert rc == 0 and n == 3
    assert [snip(h) for h in hits] == ["Alpha col one", "Delta col one", "Eta col one"]
    assert [round(h.x0, 2) for h in hits] == [0.04, 0.38, 0.72]
    assert hits[0].x0 < hits[1].x0 < hits[2].x0


def test_order_two_column_with_intro_paragraph():
    specs = [
        ("Intro one two", (0.08, 0.04, 0.92, 0.06)),
        ("Intro three four", (0.08, 0.07, 0.92, 0.09)),
        ("Intro five six", (0.08, 0.10, 0.92, 0.12)),
    ]
    for i, (ltext, rtext) in enumerate([
        ("Left alpha one", "Right delta one"),
        ("Left beta two", "Right epsilon two"),
        ("Left gamma three", "Right zeta three"),
    ]):
        specs.append((ltext, (0.08, 0.16 + i * 0.05, 0.44, 0.18 + i * 0.05)))
        specs.append((rtext, (0.56, 0.16 + i * 0.05, 0.92, 0.18 + i * 0.05)))
    expected = [
        "Intro one two", "Intro three four", "Intro five six",
        "Left alpha one", "Left beta two", "Left gamma three",
        "Right delta one", "Right epsilon two", "Right zeta three",
    ]
    order = shuffled(specs, 17)
    assert order_texts(order) == expected
    h = expect_one(order, "two Intro three")
    assert snip(h) == "Intro one two Intro three four"
    h = expect_one(order, "three Right delta")
    assert snip(h) == "Left gamma three Right delta one"


TABLE_COLS = [(0.10, 0.24), (0.40, 0.52), (0.70, 0.88)]
TABLE_ROWS = [
    ["Item", "Qty", "Price"],
    ["Widget", "3", "1.20"],
    ["Gadget", "10", "4.50"],
]


def table_specs(rows=TABLE_ROWS, cols=TABLE_COLS, top=0.20, step=0.05, h=0.02):
    specs = []
    for r, row in enumerate(rows):
        for c, text in enumerate(row):
            if text is None:
                continue
            x0, x1 = cols[c]
            y0 = top + r * step
            specs.append((text, (x0, y0, x1, y0 + h)))
    return specs


def test_order_table_row_major():
    specs = table_specs()
    expected = [t for row in TABLE_ROWS for t in row]
    order = shuffled(specs, 13)
    assert order_texts(order) == expected
    # Search inside one cell.
    h = expect_one(order, "widget")
    assert snip(h) == "Widget"
    check_box(h, 0.10, 0.25, 0.24, 0.27)
    # Phrase spanning cells within a row.
    h = expect_one(order, "widget 3 1.20")
    assert snip(h) == "Widget 3 1.20"
    check_box(h, 0.10, 0.25, 0.88, 0.27)
    # Phrase spanning a row boundary (row-major reading order).
    h = expect_one(order, "3 1.20 gadget")
    assert snip(h) == "3 1.20 Gadget"
    check_box(h, 0.10, 0.25, 0.88, 0.32)
    # Column-major phrases must not match.
    expect_none(order, "item widget")
    expect_none(order, "qty 3")
    expect_none(order, "3 10")
    # Row boundary is a space, not a join.
    expect_none(order, "widget3")


def test_order_table_merged_cells():
    specs = [
        ("Item", (0.10, 0.20, 0.15, 0.22)),
        ("Name", (0.155, 0.20, 0.19, 0.22)),
        ("Qty", (0.50, 0.20, 0.55, 0.22)),
        ("Widget", (0.10, 0.25, 0.16, 0.27)),
        ("3", (0.50, 0.25, 0.51, 0.27)),
    ]
    expected = ["Item", "Name", "Qty", "Widget", "3"]
    order = shuffled(specs, 4)
    assert order_texts(order) == expected
    h = expect_one(order, "item name qty")
    assert snip(h) == "Item Name Qty"
    check_box(h, 0.10, 0.20, 0.55, 0.22)
    h = expect_one(order, "name qty widget")
    assert snip(h) == "Name Qty Widget"
    check_box(h, 0.10, 0.20, 0.55, 0.27)
    expect_none(order, "namewidget")


def test_order_text_columns_not_table():
    # Aligned columns of running text: many words per cell and uniform widths.
    # The table heuristic must reject them and read column by column.
    specs = []
    expected = []
    for col, (x0, x1, texts) in enumerate([
        (0.08, 0.44, ["Left alpha one", "Left beta two", "Left gamma three"]),
        (0.56, 0.92, ["Right delta one", "Right epsilon two", "Right zeta three"]),
    ]):
        for i, t in enumerate(texts):
            specs.append((t, (x0, 0.10 + i * 0.05, x1, 0.12 + i * 0.05)))
        expected += texts
    assert order_texts(shuffled(specs, 23)) == expected


def test_order_reversed_bounds_and_null_text():
    specs = [
        ("Bottom line", (0.10, 0.31, 0.50, 0.29)),   # reversed y
        ("Top line", (0.50, 0.11, 0.10, 0.09)),      # reversed x and y
        (None, (0.10, 0.19, 0.50, 0.21)),
        ("Middle line", (0.10, 0.16, 0.50, 0.18)),
    ]
    _ss, arr = make_array(specs)
    LIB.bp_layout_order(arr, len(specs))
    texts = [None if arr[i].text is None else arr[i].text.decode("utf-8") for i in range(len(specs))]
    assert texts == ["Top line", "Middle line", None, "Bottom line"], texts


# ---------------------------------------------------------------------------
# Cross-span search tests
# ---------------------------------------------------------------------------

def test_search_single_span_basic():
    specs = [("The quick brown fox", (0.10, 0.10, 0.90, 0.12))]
    h = expect_one(specs, "quick")
    assert h.page_idx == 0
    assert snip(h) == "The quick brown fox"
    check_box(h, 0.10, 0.10, 0.90, 0.12)
    h = expect_one(specs, "QUICK")
    assert snip(h) == "The quick brown fox"
    h = expect_one(specs, "The")
    assert snip(h) == "The quick brown fox"
    h = expect_one(specs, "fox")
    assert snip(h) == "The quick brown fox"
    expect_none(specs, "slow")
    h = expect_one(specs, "qu")
    assert snip(h) == "The quick brown fox"


def test_search_split_word_on_one_line():
    # A word broken between spans on the same line (kerning/font change): the
    # touching boxes join with no space.  A wrapped word needs a hyphen, which
    # test_search_dehyphenation covers.
    specs = [
        ("Hello wor", (0.08, 0.10, 0.40, 0.12)),
        ("ld again", (0.40, 0.10, 0.92, 0.12)),
    ]
    h = expect_one(shuffled(specs, 2), "world")
    assert snip(h) == "Hello world again"
    check_box(h, 0.08, 0.10, 0.92, 0.12)
    h = expect_one(specs, "hello world again")
    assert snip(h) == "Hello world again"
    check_box(h, 0.08, 0.10, 0.92, 0.12)
    # The space already inside the second span still separates "again".
    expect_none(specs, "worldagain")


def test_search_join_vs_space_geometry():
    # Touching boxes on one line: split word joins with no space.
    joined = [
        ("Hel", (0.10, 0.10, 0.20, 0.12)),
        ("lo", (0.20, 0.10, 0.30, 0.12)),
    ]
    h = expect_one(shuffled(joined, 1), "hello")
    assert snip(h) == "Hello"
    check_box(h, 0.10, 0.10, 0.30, 0.12)
    expect_none(joined, "hel lo")

    # Small gap (0.002, below 0.15 line height = 0.003): still one word.
    close_gap = [
        ("Hello", (0.10, 0.10, 0.20, 0.12)),
        ("world", (0.202, 0.10, 0.30, 0.12)),
    ]
    h = expect_one(close_gap, "helloworld")
    assert snip(h) == "Helloworld"
    expect_none(close_gap, "hello world")

    # Wider gap (0.01): word space.
    wide_gap = [
        ("Hello", (0.10, 0.10, 0.20, 0.12)),
        ("world", (0.21, 0.10, 0.31, 0.12)),
    ]
    h = expect_one(wide_gap, "hello world")
    assert snip(h) == "Hello world"
    check_box(h, 0.10, 0.10, 0.31, 0.12)
    expect_none(wide_gap, "helloworld")

    # Explicit whitespace inside a span overrides touching geometry.
    trailing_ws = [
        ("Hello ", (0.10, 0.10, 0.20, 0.12)),
        ("world", (0.20, 0.10, 0.30, 0.12)),
    ]
    h = expect_one(trailing_ws, "hello world")
    assert snip(h) == "Hello world"
    expect_none(trailing_ws, "helloworld")
    leading_ws = [
        ("Hello", (0.10, 0.10, 0.20, 0.12)),
        (" world", (0.20, 0.10, 0.30, 0.12)),
    ]
    h = expect_one(leading_ws, "hello world")
    assert snip(h) == "Hello world"
    expect_none(leading_ws, "helloworld")

    # Line break is a space even when the boxes overlap horizontally.
    lines = [
        ("Hello", (0.10, 0.10, 0.30, 0.12)),
        ("world", (0.10, 0.15, 0.30, 0.17)),
    ]
    h = expect_one(lines, "hello world")
    assert snip(h) == "Hello world"
    check_box(h, 0.10, 0.10, 0.30, 0.17)
    expect_none(lines, "helloworld")


def test_search_three_span_join():
    specs = [
        ("Inter", (0.10, 0.10, 0.16, 0.12)),
        ("na", (0.16, 0.10, 0.22, 0.12)),
        ("tional", (0.22, 0.10, 0.34, 0.12)),
    ]
    h = expect_one(shuffled(specs, 6), "international")
    assert snip(h) == "International"
    check_box(h, 0.10, 0.10, 0.34, 0.12)
    expect_none(specs, "Inter national")
    expect_one(specs, "NATIONAL")


def test_search_dehyphenation():
    specs = [
        ("The computa-", (0.08, 0.10, 0.92, 0.12)),
        ("tion works", (0.08, 0.15, 0.92, 0.17)),
    ]
    order = shuffled(specs, 9)
    h = expect_one(order, "computation")
    assert snip(h) == "The computa-tion works"
    check_box(h, 0.08, 0.10, 0.92, 0.17)
    h = expect_one(order, "computa-tion")
    assert snip(h) == "The computa-tion works"
    check_box(h, 0.08, 0.10, 0.92, 0.17)
    h = expect_one(order, "the computation works")
    assert snip(h) == "The computa-tion works"
    expect_none(order, "computa - tion")
    # Query ending on the optional hyphen matches the literal form only.
    h = expect_one(order, "computa-")
    assert snip(h) == "The computa-"
    check_box(h, 0.08, 0.10, 0.92, 0.12)
    # Prefix of the hyphenated word.
    h = expect_one(order, "computa")
    assert snip(h) == "The computa-"
    check_box(h, 0.08, 0.10, 0.92, 0.12)

    # Paragraph break: hyphen stays literal and the break becomes a space.
    para = [("computa-\n\ntion", (0.08, 0.10, 0.92, 0.20))]
    expect_none(para, "computation")
    expect_none(para, "computa-tion")
    h = expect_one(para, "computa- tion")
    assert snip(h) == "computa- tion"

    # Single line break inside one span: hyphen optional both ways.
    inner = [("computa-\ntion", (0.08, 0.10, 0.92, 0.20))]
    for q in ("computation", "computa-tion", "COMPUTATION"):
        h = expect_one(inner, q)
        check_box(h, 0.08, 0.10, 0.92, 0.20)
    assert snip(expect_one(inner, "computation")) == "computa- tion"

    # Line-end hyphen before a non-letter is not optional dehyphenation.
    numeric = [
        ("page 1-", (0.08, 0.10, 0.92, 0.12)),
        ("2", (0.08, 0.15, 0.92, 0.17)),
    ]
    h = expect_one(numeric, "page 1- 2")
    assert snip(h) == "page 1- 2"
    expect_none(numeric, "page 1-2")
    expect_none(numeric, "page 12")


def test_search_occurrences_and_bboxes():
    specs = [("aaaa", (0.10, 0.10, 0.30, 0.12))]
    rc, hits, n = search_specs(specs, "aa")
    assert rc == 0 and n == 2, n
    assert all(snip(h) == "aaaa" for h in hits)
    expect_one(specs, "aa", max_hits=1)
    rc, hits, n = search_specs([("banana", (0.1, 0.1, 0.3, 0.12))], "ana")
    assert rc == 0 and n == 1
    rc, hits, n = search_specs([("abcabc", (0.1, 0.1, 0.3, 0.12))], "abc")
    assert rc == 0 and n == 2
    rc, hits, n = search_specs([("x x x x", (0.1, 0.1, 0.3, 0.12))], "x")
    assert rc == 0 and n == 4
    rc, hits, n = search_specs([("x x x x", (0.1, 0.1, 0.3, 0.12))], "x", max_hits=2)
    assert rc == 0 and n == 2

    # Per-occurrence bbox: each hit covers only its own occurrence.
    two_words = [
        ("foo", (0.10, 0.10, 0.20, 0.12)),
        ("foo", (0.25, 0.10, 0.35, 0.12)),
    ]
    rc, hits, n = search_specs(two_words, "foo")
    assert rc == 0 and n == 2
    check_box(hits[0], 0.10, 0.10, 0.20, 0.12, "first foo")
    check_box(hits[1], 0.25, 0.10, 0.35, 0.12, "second foo")
    assert snip(hits[0]) == "foo" and snip(hits[1]) == "foo"

    # Partial occurrence inside a longer word still finds non-overlapping hits.
    rc, hits, n = search_specs([("abababa", (0.1, 0.1, 0.3, 0.12))], "aba")
    assert rc == 0 and n == 2


def test_search_unicode_casefold():
    box = (0.1, 0.1, 0.9, 0.12)
    s = [("Straße", box)]
    for q in ("STRASSE", "strasse", "straße", "Straße", "STRASSE"):
        assert snip(expect_one(s, q)) == "Straße"
    expect_none(s, "strase")
    for q in ("istanbul", "İSTANBUL", "i\u0307stanbul"):
        expect_one([("İSTANBUL", box)], q)
    greek = [("ΣΟΦΊΑ", box)]
    for q in ("σοφια", "Σοφία", "ΣΟΦΙΑ", "ΣΟΦΊΑ", "σοφιά"):
        expect_one(greek, q)
    cyr = [("Привет, мир", box)]
    for q in ("ПРИВЕТ, МИР", "привет", "мир", "Привет, мир"):
        expect_one(cyr, q)
    for q in ("елка", "ёлка", "ЁЛКА"):
        expect_one([("Ёлка", box)], q)
    cjk = [("中文测试", box)]
    for q in ("中文测试", "中文", "文测"):
        expect_one(cjk, q)
    expect_none(cjk, "中 文")
    # Multi-word phrase around a case-folded word.
    phrase = [("Die Straße ist lang", box)]
    h = expect_one(phrase, "STRASSE IST")
    assert snip(h) == "Die Straße ist lang"


def test_search_unicode_diacritics():
    box = (0.1, 0.1, 0.9, 0.12)
    s = [("Café résumé", box)]
    for q in ("cafe resume", "CAFÉ RÉSUMÉ", "café résumé", "cafe  resume", "cafe",
              "café", "resume", "cafe résumé"):
        expect_one(s, q)
    expect_none(s, "resume cafe")
    s = [("Cafe\u0301 au lait", box)]
    for q in ("café au lait", "cafe au lait", "CAFE AU LAIT", "Café"):
        expect_one(s, q)
    s = [("Łódź", box)]
    for q in ("lodz", "LODZ", "ŁÓDŹ", "Łódź"):
        expect_one(s, q)
    s = [("Øl og æbler", box)]
    for q in ("ol og aebler", "ØL OG ÆBLER", "ol"):
        expect_one(s, q)
    expect_none(s, "ol og ebler")
    for q in ("muller", "MÜLLER", "Müller"):
        expect_one([("Müller", box)], q)
    for q in ("coeur", "CŒUR", "cœur"):
        expect_one([("cœur", box)], q)
    for q in ("file", "ﬁle", "FILE"):
        expect_one([("ﬁle", box)], q)
    expect_one([("file", box)], "ﬁle")
    for q in ("dorde", "ĐORĐE"):
        expect_one([("Đorđe", box)], q)
    for q in ("aegir", "ÆGIR"):
        expect_one([("Ægir", box)], q)
    for q in ("francais", "FRANÇAIS"):
        expect_one([("Français", box)], q)
    expect_one([("naïve", box)], "naive")
    expect_one([("naive", box)], "naïve")
    expect_one([("resume", box)], "résumé")
    # Folded letters in a phrase across lines.
    lines = [("Le café crème", (0.08, 0.10, 0.92, 0.12)), ("est chaud", (0.08, 0.15, 0.92, 0.17))]
    h = expect_one(lines, "cafe creme est chaud")
    assert snip(h) == "Le café crème est chaud"
    # Spacing clones of combining accents (TeX/Type1 fonts emit the accent
    # as its own glyph next to the base letter) fold like combining marks.
    for q in ("muller", "MÜLLER", "Müller", "M¨uller", "Mu¨ller"):
        h = expect_one([("M¨uller", box)], q)
        assert snip(h) == "M¨uller"
        check_box(h, box[0], box[1], box[2], box[3], q)
    for q in ("mobius", "Möbius", "MO¨BIUS"):
        assert snip(expect_one([("M¨obius", box)], q)) == "M¨obius"
    for text, q in [
        ("P´etur Run´olfsson", "petur runolfsson"),
        ("Sch¨olkopf", "scholkopf"),
        ("l’hˆopital", "hopital"),
        ("proc´edure", "procedure"),
        ("Universit¨at M¨unchen", "universitat munchen"),
        ("sant´e", "sante"),
        ("Café", "cafe"),
    ]:
        assert snip(expect_one([(text, box)], q)) == text
    # The accent glyph may sit at the end of the span it modifies, with the
    # base letter opening the next span on the same line.
    split = [
        ("van Merri¨", (0.10, 0.10, 0.40, 0.12)),
        ("enboer", (0.395, 0.10, 0.70, 0.12)),
    ]
    h = expect_one(split, "merrienboer")
    assert snip(h) == "van Merri¨enboer", snip(h)
    check_box(h, 0.10, 0.10, 0.70, 0.12, "accent split across spans")
    h = expect_one(split, "MERRÏENBOER")
    check_box(h, 0.10, 0.10, 0.70, 0.12, "accented split query")
    expect_none(split, "merri enboer")
    # A spacing symbol that is notation rather than a spelling accent is
    # kept in the indexed text: a query without it must not match across it.
    notations = [
        ("f˜(s) ds", "f(s) ds", "f˜(s) ds"),
        ("fˆ(x) = 0", "f(x) = 0", "fˆ(x) = 0"),
        ("xˆ y", "x y", "xˆ y"),
        ("f˜[k]", "f[k]", "f˜[k]"),
        ("45˚ so", "45 so", "45˚ so"),
        ("˚C/˚F", "c/f", "˚c/˚f"),
        ("Cal ´ Meas", "cal meas", "cal ´ meas"),
        ("Cal ´ Meas", "calmeas", "cal ´ meas"),
        ("x ´ y", "x y", "x ´ y"),
        ("a ´ b", "ab", "´"),
    ]
    for text, absent, present in notations:
        expect_none([(text, box)], absent)
        assert snip(expect_one([(text, box)], present)) == text
    # Bars drawn over a symbol (macron) are math notation even directly after
    # a letter or a digit, and a numeric degree mark stays a degree mark.
    expect_none([("45˚ so", box)], "45c")
    for text, absent in [("∂µ¯λ", "∂µλ"), ("d¯x", "dx"), ("A¯B", "ab"), ("✷¯ T", "✷ t")]:
        expect_none([(text, box)], absent)
        assert snip(expect_one([(text, box)], text)) == text
    # An accent glyph repeated as its own span between the accented word
    # fragment and the rest of the word is still an orthographic accent, not
    # a standalone symbol: the word stays searchable without its accent.
    repeat = [
        ("economique europ´", (0.10, 0.10, 0.60, 0.12)),
        ("´", (0.102, 0.095, 0.112, 0.108)),
        ("een].", (0.595, 0.10, 0.70, 0.12)),
    ]
    h = expect_one(repeat, "europeen")
    assert snip(h) == "economique europ´een].", snip(h)
    check_box(h, 0.10, 0.10, 0.70, 0.12, "repeated accent span")


def test_search_unicode_compat_punctuation():
    box = (0.1, 0.1, 0.9, 0.12)
    s = [("ＡＢＣ　１２３", box)]
    for q in ("abc 123", "ABC\t123", "ＡＢＣ １２３"):
        expect_one(s, q)
    expect_none(s, "abc123")
    s = [("Don’t stop", box)]
    for q in ("don't stop", "DON'T STOP", "Don’t stop"):
        expect_one(s, q)
    s = [("pages 1–5", box)]
    for q in ("pages 1-5", "pages 1—5", "pages 1–5", "PAGES 1-5"):
        expect_one(s, q)
    expect_one([("well‐known", box)], "well-known")
    expect_one([("x−y", box)], "x-y")
    # Curly apostrophe inside a split word across spans.
    split = [
        ("don’", (0.10, 0.10, 0.16, 0.12)),
        ("t", (0.16, 0.10, 0.18, 0.12)),
    ]
    h = expect_one(split, "don't")
    assert snip(h) == "don’t"
    # Fullwidth letters in a phrase across lines.
    lines = [("Ｈｅｌｌｏ", (0.08, 0.10, 0.92, 0.12)), ("Ｗｏｒｌｄ", (0.08, 0.15, 0.92, 0.17))]
    h = expect_one(lines, "hello world")
    assert snip(h) == "Ｈｅｌｌｏ Ｗｏｒｌｄ"


def test_search_trademark_fold_and_dehyphen_alignment():
    box = (0.30, 0.34, 0.90, 0.36)
    for q in ("RecognitionTM", "recognitiontm", "RECOGNITION™"):
        h = expect_one([("Label Recognition™ works", box)], q)
        assert snip(h) == "Label Recognition™ works"
        check_box(h, 0.30, 0.34, 0.90, 0.36, q)
    # ™ still folds inside a phrase and next to a line break.
    lines = [("Automatic Recognition™", (0.08, 0.10, 0.92, 0.12)),
             ("works", (0.08, 0.15, 0.92, 0.17))]
    h = expect_one(lines, "recognitiontm works")
    assert snip(h) == "Automatic Recognition™ works"

    # A leading space left on the continuation span must not block the join.
    spaced = [
        ("The computa-", (0.08, 0.10, 0.92, 0.12)),
        (" tion works", (0.08, 0.15, 0.92, 0.17)),
    ]
    h = expect_one(spaced, "computation")
    assert snip(h) == "The computa- tion works"
    check_box(h, 0.08, 0.10, 0.92, 0.17)

    # Carrier word starts slightly right of its x0 on the line above (B1).
    b1 = [
        ("prefix text ", (0.08, 0.10, 0.45, 0.12)),
        ("recom-", (0.45, 0.10, 0.92, 0.12)),
        ("mendations follow", (0.451, 0.15, 0.92, 0.17)),
    ]
    h = expect_one(b1, "recommendations")
    assert snip(h) == "recom-mendations follow"
    check_box(h, 0.45, 0.10, 0.92, 0.17)

    # A short right-cell hyphen at the edge continues at the left margin (D).
    d1 = [
        ("Contents", (0.08, 0.10, 0.25, 0.12)),
        ("Speci-", (0.60, 0.10, 0.66, 0.12)),
        ("fications follow", (0.08, 0.13, 0.30, 0.15)),
    ]
    h = expect_one(d1, "specifications")
    assert snip(h) == "Speci-fications follow"
    check_box(h, 0.08, 0.10, 0.66, 0.15)

    # A hyphen with a touching word after it on the same line is not line-final.
    not_final = [
        ("exam-", (0.08, 0.10, 0.28, 0.12)),
        ("ple today", (0.29, 0.10, 0.92, 0.12)),
        ("next line", (0.08, 0.15, 0.92, 0.17)),
    ]
    expect_none(not_final, "example")
    # A table row / footer separator is not joined to a body line below.
    table = [("Y  Y  -  -  -", (0.08, 0.10, 0.92, 0.12)),
             ("lowercase cell text", (0.08, 0.13, 0.40, 0.15))]
    expect_none(table, "Y  Y  -lowercase")


def test_search_dehyphenation_rounded_left_edge():
    # The continuation can round a hair right of the carrier line's left edge.
    # A margin label on the continuation's visual line starts further left, so
    # "first span on the line" tests alone cannot see the join; the alignment
    # tolerance must accept this small right-hand offset too.
    rounded = [
        ("The measure-", (0.2401, 0.7203, 0.9174, 0.7327)),
        ("Operation", (0.1703, 0.7409, 0.2233, 0.7499)),
        ("ment has been completed.", (0.24012, 0.7370, 0.9174, 0.7494)),
    ]
    h = expect_one(rounded, "measurement")
    assert snip(h) == "The measure-ment has been completed."
    check_box(h, 0.2401, 0.7203, 0.9174, 0.7494)
    # The margin label is neither part of the phrase nor the hit box.
    expect_none(rounded, "measurement operation")
    expect_none(rounded, "operation measurement")
    # A query on the hyphenated fragment still covers only its own line.
    h = expect_one(rounded, "measure-")
    assert snip(h) == "The measure-"
    check_box(h, 0.2401, 0.7203, 0.9174, 0.7327)

    # Negative control: a continuation indented beyond the small right-hand
    # rounding allowance (though by less than one line height) is a different
    # block and must not be glued to the hyphenated line above.
    indented = [
        ("The measure-", (0.2401, 0.7203, 0.9174, 0.7327)),
        ("Operation", (0.1703, 0.7409, 0.2233, 0.7499)),
        ("ment has been completed.", (0.2450, 0.7370, 0.9174, 0.7494)),
    ]
    expect_none(indented, "measurement")
    expect_one(indented, "The measure-")
    expect_one(indented, "ment has been completed")

    # Negative control: a right-margin carrier must not grab the word directly
    # below it at the right margin and push away its real continuation, which
    # is already next in stream order here.
    right_margin = [
        ("Left margin text", (0.156, 0.279, 0.650, 0.290)),
        ("Sig-", (0.827, 0.279, 0.859, 0.290)),
        ("nal,' as follows", (0.112, 0.300, 0.500, 0.310)),
        ("stop", (0.8278, 0.299, 0.8599, 0.3095)),
    ]
    h = expect_one(right_margin, "signal")
    assert snip(h) == "Sig-nal,' as follows"
    check_box(h, 0.112, 0.279, 0.859, 0.310)
    expect_none(right_margin, "sigstop")


def test_search_whitespace_and_zero_width():
    box = (0.1, 0.1, 0.9, 0.12)
    s = [("  Hello \t\n  world  ", box)]
    for q in ("hello world", "  hello   world  ", "HELLO WORLD"):
        expect_one(s, q)
    expect_none(s, "helloworld")
    s = [("foo\u00a0bar\u2003baz", box)]
    for q in ("foo bar baz", "foo\u00a0bar", "foo bar"):
        expect_one(s, q)
    expect_one([("inter\u200bnational", box)], "international")
    expect_one([("international", box)], "inter\u200bnational")
    expect_one([("co\u00adoperate", box)], "cooperate")
    expect_none([("co\u00adoperate", box)], "co-operate")
    expect_none([("co\u00adoperate", box)], "co operate")
    # Only whitespace / ignorable query normalizes to nothing: success, no hits.
    rc, hits, n = search_specs([("something", box)], "   \t\n\u200b")
    assert rc == 0 and n == 0


def test_search_invalid_utf8_text():
    box = (0.1, 0.1, 0.9, 0.12)
    # Raw invalid bytes in the text: each bad byte becomes one U+FFFD and does
    # not stop matching around it.  Snippets carry the raw bytes.
    s = [(b"abc\xffdef", box)]
    h = expect_one(s, "abc")
    assert h.snippet.startswith(b"abc")
    h = expect_one(s, "def")
    assert b"def" in h.snippet and h.snippet.endswith(b"def")
    expect_none(s, "abcdef")
    s = [(b"ok\xc3", box)]
    h = expect_one(s, "ok")
    assert h.snippet.startswith(b"ok")
    # Invalid bytes outside the phrase do not disturb a clean match.
    s = [(b"\xff\xfe broken text \xc3\x28", box)]
    rc, hits, n = search_specs(s, "broken text")
    assert rc == 0 and n == 1
    assert b"broken text" in hits[0].snippet
    # Valid UTF-8 next to invalid bytes still matches in its own right.
    s = [(b"pr\xfffix caf\xc3\xa9", box)]
    h = expect_one(s, "cafe")
    assert "café".encode("utf-8") in h.snippet
    raw = [(b"abc\xffdef", box)]
    rc, hits, n = search_specs(raw, None, raw_query=b"abc")
    assert rc == 0 and n == 1


def test_search_snippet_context_and_truncation():
    # Context from the same span: 40 bytes before and after.
    box = (0.1, 0.1, 0.9, 0.12)
    long_text = "prefix words here " + "x" * 30 + " needle " + "y" * 30 + " suffix"
    h = expect_one([(long_text, box)], "needle")
    s = snip(h)
    assert "needle" in s
    assert len(s) <= 255
    assert len(s) <= 40 + len("needle") + 40
    assert s.startswith("rds here x") and s.endswith("y suffix")
    assert "prefix words here" not in s
    # Multi-byte prefix is cut on a code point boundary.
    multi = "€" * 50 + "é needle " + "€" * 10
    h = expect_one([(multi, box)], "needle")
    s = snip(h)
    assert " needle " in s
    assert s.startswith("€")
    assert len(s.encode("utf-8")) <= 255
    # 255-byte cap on a long match, ASCII.
    h = expect_one([("a" * 300, box)], "a" * 300)
    assert len(h.snippet) <= 255
    s = snip(h)
    assert s == "a" * len(s)
    # Cap cuts between whole UTF-8 characters.
    h = expect_one([("é" * 300, box)], "é" * 200)
    s = snip(h)
    assert len(h.snippet) <= 255
    assert s == "é" * len(s)
    assert len(s) > 100
    # Snippet crosses span boundaries used by the match.
    specs = [
        ("alpha beta", (0.08, 0.10, 0.92, 0.12)),
        ("gamma delta", (0.08, 0.15, 0.92, 0.17)),
    ]
    h = expect_one(specs, "beta gamma")
    assert snip(h) == "alpha beta gamma delta"
    # Snippet with Unicode folding keeps raw text.
    h = expect_one([("Café résumé", box)], "CAFE RESUME")
    assert snip(h) == "Café résumé"


def test_search_arguments_and_invalid_calls():
    _ss, arr = make_array([("hello world", (0.1, 0.1, 0.5, 0.12))])
    hits_p = C.POINTER(SearchHit)()
    n = C.c_int(5)

    # Empty query is invalid, whitespace-only query is valid with no hits.
    rc = LIB.bp_layout_search_spans(arr, 1, b"", C.byref(hits_p), C.byref(n), 10)
    assert rc == -1 and n.value == 0 and not hits_p
    n.value = 5
    rc = LIB.bp_layout_search_spans(arr, 1, None, C.byref(hits_p), C.byref(n), 10)
    assert rc == -1 and n.value == 0 and not hits_p
    n.value = 5
    rc = LIB.bp_layout_search_spans(arr, 1, b"x", C.byref(hits_p), C.byref(n), 0)
    assert rc == -1 and n.value == 0 and not hits_p
    n.value = 5
    rc = LIB.bp_layout_search_spans(arr, 1, b"x", C.byref(hits_p), C.byref(n), -3)
    assert rc == -1 and n.value == 0 and not hits_p
    n.value = 5
    rc = LIB.bp_layout_search_spans(arr, -1, b"x", C.byref(hits_p), C.byref(n), 10)
    assert rc == -1 and n.value == 0 and not hits_p
    n.value = 5
    rc = LIB.bp_layout_search_spans(None, 1, b"x", C.byref(hits_p), C.byref(n), 10)
    assert rc == -1 and n.value == 0 and not hits_p
    n.value = 5
    rc = LIB.bp_layout_search_spans(arr, 1, b"x", None, C.byref(n), 10)
    assert rc == -1
    n.value = 5
    rc = LIB.bp_layout_search_spans(arr, 1, b"x", C.byref(hits_p), None, 10)
    assert rc == -1

    # Zero spans is valid and returns no hits; NULL spans with count 0 too.
    rc = LIB.bp_layout_search_spans(arr, 0, b"x", C.byref(hits_p), C.byref(n), 10)
    assert rc == 0 and n.value == 0 and not hits_p
    n.value = 5
    rc = LIB.bp_layout_search_spans(None, 0, b"x", C.byref(hits_p), C.byref(n), 10)
    assert rc == 0 and n.value == 0 and not hits_p
    # NULL text span inside the array is skipped.
    ss, arr2 = make_array([(None, (0.1, 0.1, 0.5, 0.12)), ("hello", (0.1, 0.2, 0.5, 0.22))])
    rc = LIB.bp_layout_search_spans(arr2, 2, b"hello", C.byref(hits_p), C.byref(n), 10)
    assert rc == 0 and n.value == 1
    LIB.bp_free_search_hits(hits_p)
    hits_p = C.POINTER(SearchHit)()

    # Document entry points reject NULL arguments before touching the doc.
    n.value = 5
    rc = LIB.bp_layout_search(None, b"x", C.byref(hits_p), C.byref(n), 10)
    assert rc == -1 and n.value == 0 and not hits_p
    n.value = 5
    rc = LIB.bp_layout_search(None, None, C.byref(hits_p), C.byref(n), 10)
    assert rc == -1 and n.value == 0 and not hits_p

    rep = SearchReport()
    C.memset(C.byref(rep), 0x5A, C.sizeof(rep))
    n.value = 5
    rc = LIB.bp_layout_search_ex(None, b"x", C.byref(hits_p), C.byref(n), 10, 0, 0.0, C.byref(rep))
    assert rc == -1 and n.value == 0 and not hits_p
    assert bytes(rep) == b"\x00" * C.sizeof(rep), "report not zeroed on invalid call"
    # Invalid budgets are rejected.
    for kw in ({"max_pages": -1}, {"max_pages": 0}, {"time": -1.0}, {"time": float("nan")}):
        rep = SearchReport()
        C.memset(C.byref(rep), 0x5A, C.sizeof(rep))
        rc = LIB.bp_layout_search_ex(
            None, b"x", C.byref(hits_p), C.byref(n), 10,
            kw.get("max_pages", 0), kw.get("time", 0.0), C.byref(rep))
        assert rc == -1, kw
        assert bytes(rep) == b"\x00" * C.sizeof(rep), kw


def test_search_long_query_no_match():
    box = (0.1, 0.1, 0.9, 0.12)
    specs = [("short text only", box)]
    expect_none(specs, "x" * 500)
    expect_none(specs, "short text only " + "y" * 100)
    rc, hits, n = search_specs(specs, "short text only ", raw_query=b"short text only ")
    assert rc == 0 and n == 1
    assert snip(hits[0]) == "short text only"
    # Single-letter query.
    rc, hits, n = search_specs([("abc", box)], "a")
    assert rc == 0 and n == 1
    rc, hits, n = search_specs([("abc", box)], "abcd")
    assert rc == 0 and n == 0


def test_search_reading_order_across_structures():
    # Table and columns together: table cells contain the only hits, reported
    # in row-major order; the phrase crosses from table into the column text.
    specs = table_specs()
    specs += [
        ("After table left", (0.08, 0.40, 0.44, 0.42)),
        ("After table right", (0.56, 0.40, 0.92, 0.42)),
        ("Closing line", (0.08, 0.48, 0.92, 0.50)),
    ]
    order = shuffled(specs, 31)
    rc, hits, n = search_specs(order, "1.20 Gadget")
    assert rc == 0 and n == 1
    assert snip(hits[0]) == "1.20 Gadget"
    h = expect_one(order, "After table right Closing")
    assert snip(h) == "After table right Closing line"
    # Query crossing from the last table cell into the right column line: the
    # last table cell precedes everything after the table.
    h = expect_one(order, "10 4.50 After table left")
    assert snip(h) == "10 4.50 After table left"


# ---------------------------------------------------------------------------
# Column probe, line-only order and hyphenated span order
# ---------------------------------------------------------------------------

def test_has_columns_and_order_lines():
    two_col = [
        ("Left one", (0.08, 0.10, 0.42, 0.12)),
        ("Left two", (0.08, 0.15, 0.42, 0.17)),
        ("Left three", (0.08, 0.20, 0.42, 0.22)),
        ("Right one", (0.58, 0.10, 0.92, 0.12)),
        ("Right two", (0.58, 0.15, 0.92, 0.17)),
        ("Right three", (0.58, 0.20, 0.92, 0.22)),
    ]
    _ss, arr = make_array(shuffled(two_col, 4))
    assert LIB.bp_layout_has_columns(arr, len(two_col)) == 1
    # Degenerate inputs report no columns and never modify anything.
    assert LIB.bp_layout_has_columns(None, 0) == 0
    assert LIB.bp_layout_has_columns(None, 5) == 0

    single = lines_specs(["Only one", "Only two", "Only three"])
    _ss, arr = make_array(single)
    assert LIB.bp_layout_has_columns(arr, len(single)) == 0

    # Line-only order ignores the gutter: rows top to bottom, left to right.
    _ss, arr = make_array(list(reversed(two_col)))
    LIB.bp_layout_order_lines(arr, len(two_col))
    assert [(arr[i].text or b"").decode() for i in range(len(two_col))] == [
        "Left one", "Right one", "Left two", "Right two", "Left three", "Right three",
    ]
    LIB.bp_layout_order_lines(None, 0)  # safe no-ops
    LIB.bp_layout_order_lines(arr, 1)


def test_order_lines_keeps_sideways_table_stream_order():
    # A table drawn turned a quarter turn has tall, narrow text runs, and its
    # stream already visits the cells in reading order.  Sorting those spans
    # by page y would collect one table column at a time and transpose it, so
    # a page dominated by sideways text must keep its stream order.
    sideways = [
        ("Row one cell one", (0.10, 0.40, 0.14, 0.70)),
        ("Row one cell two", (0.20, 0.10, 0.24, 0.35)),
        ("Row two cell one", (0.30, 0.40, 0.34, 0.70)),
        ("Row two cell two", (0.40, 0.10, 0.44, 0.35)),
    ]
    _ss, arr = make_array(sideways)
    LIB.bp_layout_order_lines(arr, len(sideways))
    assert [arr[i].text.decode() for i in range(len(sideways))] == [t for t, _ in sideways]

    # Ordinary horizontal lines, including a page with a sideways
    # axis labels, are still sorted top to bottom, left to right.
    horizontal = [
        ("Second row right", (0.55, 0.20, 0.90, 0.22)),
        ("First row left", (0.08, 0.10, 0.40, 0.12)),
        ("Second row left", (0.08, 0.20, 0.40, 0.22)),
        ("First row right", (0.55, 0.10, 0.90, 0.12)),
    ]
    _ss, arr = make_array(horizontal)
    LIB.bp_layout_order_lines(arr, len(horizontal))
    assert [arr[i].text.decode() for i in range(len(horizontal))] == [
        "First row left", "First row right", "Second row left", "Second row right",
    ]
    mixed = horizontal + [("axis 1", (0.02, 0.05, 0.04, 0.16))]
    _ss, arr = make_array(mixed)
    LIB.bp_layout_order_lines(arr, len(mixed))
    out = [arr[i].text.decode() for i in range(len(mixed))]
    assert [t for t in out if t != "axis 1"] == [
        "First row left", "First row right", "Second row left", "Second row right",
    ]


def _column_walk_specs(rows=6):
    # Title spanning both columns, then the stream walks the left column top
    # to bottom and the right column top to bottom, as Poppler reads it.
    specs = [("Wide Report Title", (0.08, 0.03, 0.92, 0.06), 18.0)]
    for i in range(rows):
        specs.append(("Left line %d" % (i + 1), (0.08, 0.10 + i * 0.04, 0.44, 0.12 + i * 0.04)))
    for i in range(rows):
        specs.append(("Right line %d" % (i + 1), (0.56, 0.10 + i * 0.04, 0.92, 0.12 + i * 0.04)))
    return specs


def _rotated_grid(words, degrees):
    """A 3x3 table turned a quarter turn: page x is the table row axis, page
    y runs along each rotated line, so cells of one row share an x band."""
    out = []
    for r in range(3):
        for c in range(3):
            if degrees == 90:       # text runs bottom to top, lines left to right
                x0 = 0.10 + r * 0.10
                y1 = 0.90 - c * 0.15
                y0 = y1 - 0.12
            else:                   # 270: text runs top to bottom, lines right to left
                x0 = 0.80 - r * 0.10
                y0 = 0.10 + c * 0.15
                y1 = y0 + 0.12
            out.append((words[r][c], (round(x0, 3), round(y0, 3),
                                      round(x0 + 0.05, 3), round(y1, 3))))
    return out


def _ordered_texts(specs):
    _ss, arr = make_array(specs)
    LIB.bp_layout_order_lines(arr, len(specs))
    return [arr[i].text.decode() for i in range(len(specs))]


def test_order_lines_sideways_geometry_and_unordered_streams():
    words = [["one", "two", "three"], ["four", "five", "six"], ["seven", "eight", "nine"]]
    expected = [w for row in words for w in row]

    # 90 degrees: even a completely shuffled stream is put back into the
    # rotated reading order from the span geometry.
    for seed in (1, 2, 7):
        assert _ordered_texts(shuffled(_rotated_grid(words, 90), seed)) == expected
    # 270 degrees: the stream is already in 270 reading order (possibly with a
    # local swap); the rotated frame is recognised and kept.
    assert _ordered_texts(_rotated_grid(words, 270)) == expected
    swapped = _rotated_grid(words, 270)
    swapped[1], swapped[2] = swapped[2], swapped[1]
    assert _ordered_texts(swapped) == expected
    # Mixed labels: upright words above and below the rotated block keep their
    # normal reading order and wrap it, whatever order the stream has.
    title = ("Table title", (0.10, 0.03, 0.40, 0.044))
    footer = ("Page 7", (0.10, 0.96, 0.20, 0.974))
    for degrees in (90, 270):
        body = _rotated_grid(words, degrees)
        mixed = body + [title, footer]
        if degrees == 90:
            mixed = shuffled(mixed, 11)
        assert _ordered_texts(mixed) == ["Table title"] + expected + ["Page 7"]
        # Labels alone (an upright page) are unaffected.
        assert _ordered_texts(shuffled([title, footer], 3)) == ["Table title", "Page 7"]


def test_order_lines_single_glyphs_are_not_sideways():
    # Tall narrow boxes holding one upright glyph ("I", "l", "1", a hex digit
    # in a narrow cell) are not rotated text.  A page whose weight is mostly
    # such glyphs must still be sorted line by line.
    specs = [("Alpha", (0.10, 0.10, 0.20, 0.114)), ("Beta", (0.10, 0.30, 0.18, 0.314))]
    for k in range(12):
        x = 0.10 + 0.05 * k
        specs.append(("I", (x, 0.20, x + 0.008, 0.225)))
    assert _ordered_texts(shuffled(specs, 5)) == ["Alpha"] + ["I"] * 12 + ["Beta"]
    # Punctuation and symbol glyphs in tall boxes carry no word weight, so a
    # table of them next to real horizontal text cannot flip the page either.
    symbols = [("Alpha", (0.10, 0.10, 0.20, 0.114)), ("Beta", (0.10, 0.30, 0.18, 0.314))]
    for k in range(20):
        x = 0.05 + 0.03 * k
        symbols.append(("⎢", (x, 0.20, x + 0.008, 0.225)))
    assert _ordered_texts(shuffled(symbols, 9))[0] == "Alpha"
    assert _ordered_texts(symbols)[-1] == "Beta"


def test_order_lines_keeps_degenerate_offpage_spans_in_place():
    # A vertical run entirely off the page clamps to a zero-width span.  It is
    # not a rotated word run and has no x position to sort by, so the sideways
    # page ordering must leave it in its stream slot instead of putting it
    # before the visible run (vertical_render V10 regression from e1b5845).
    visible = ("HelloWorld", (0.04, 0.0, 0.12, 0.5904))
    offpage = ("Hello", (0.0, 0.4904, 0.0, 0.8904))
    assert _ordered_texts([visible, offpage]) == ["HelloWorld", "Hello"]
    assert _ordered_texts([offpage, visible]) == ["Hello", "HelloWorld"]
    # A zero-height span is equally unplaceable and keeps its slot.
    flat = ("mark", (0.20, 0.50, 0.30, 0.50))
    assert _ordered_texts([visible, flat, offpage]) == ["HelloWorld", "mark", "Hello"]

    # On a genuinely rotated table the degenerate span stays at its original
    # index while the rotated cells are still ordered by their geometry.
    words = [["one", "two", "three"], ["four", "five", "six"], ["seven", "eight", "nine"]]
    expected = [w for row in words for w in row]
    body = _rotated_grid(words, 90)
    stream = body[:4] + [offpage] + body[4:]
    assert _ordered_texts(stream) == expected[:4] + ["Hello"] + expected[4:]


def test_stream_is_column_major_detects_column_walk():
    specs = _column_walk_specs()
    _ss, arr = make_array(specs)
    assert LIB.bp_layout_stream_is_column_major(arr, len(specs)) == 1
    # A wide equation crossing the gutter does not break the walk.
    crossed = list(specs[:3]) + [("Wide equation", (0.08, 0.20, 0.92, 0.22))] + list(specs[3:])
    _ss, arr = make_array(crossed)
    assert LIB.bp_layout_stream_is_column_major(arr, len(crossed)) == 1
    # Degenerate inputs are rejected and safe.
    assert LIB.bp_layout_stream_is_column_major(None, 0) == 0
    assert LIB.bp_layout_stream_is_column_major(None, 5) == 0
    _ss, arr = make_array(specs[:1])
    assert LIB.bp_layout_stream_is_column_major(arr, 1) == 0


def test_stream_is_column_major_rejects_line_scrambled_stream():
    # Row-interleaved stream over two aligned columns: sorting line by line is
    # the right thing here, so the column-walk test must not claim otherwise.
    specs = _column_walk_specs(5)
    interleaved = [specs[0]]
    left, right = specs[1:6], specs[6:11]
    for a, b in zip(left, right):
        interleaved += [a, b]
    _ss, arr = make_array(interleaved)
    assert LIB.bp_layout_stream_is_column_major(arr, len(interleaved)) == 0
    # A table whose cells the stream visits cell by cell in row order.
    table = [("c%d%d" % (r, c), (0.08 + 0.16 * c, 0.10 + 0.05 * r, 0.20 + 0.16 * c, 0.12 + 0.05 * r))
             for r in range(5) for c in range(5)]
    _ss, arr = make_array(table)
    assert LIB.bp_layout_stream_is_column_major(arr, len(table)) == 0
    # Single-column body text has no two-sided split at all.
    single = lines_specs(["Body line %d" % (i + 1) for i in range(10)])
    _ss, arr = make_array(single)
    assert LIB.bp_layout_stream_is_column_major(arr, len(single)) == 0


def test_stream_is_column_major_dominant_run_bounds():
    # Left column 8 lines, right 8, then four stray left-side labels the stream
    # emits bottom to top: two side changes and four upward jumps score 10, but
    # one unbroken run covers 8 of 20 side-classified spans (40%), which still
    # qualifies as a column walk on a page with headings and figures crossing
    # the split.
    stray = [("Stray %d" % (i + 1), (0.08, 0.10 - i * 0.02, 0.30, 0.12 - i * 0.02))
             for i in range(4)]
    walk = _column_walk_specs(8) + stray
    _ss, arr = make_array(walk)
    assert LIB.bp_layout_stream_is_column_major(arr, len(walk)) == 1
    # The same 10-point score with only 4-line columns (longest run 4/12 = 33%)
    # is too weak a walk; the page gets ordinary line order instead.
    short = _column_walk_specs(4) + stray
    _ss, arr = make_array(short)
    assert LIB.bp_layout_stream_is_column_major(arr, len(short)) == 0


def test_order_small_side_gutter_is_not_a_column():
    # A full-page single-column body with two stray margin fragments beside it:
    # the 2-against-60 side must not be treated as a column and lifted out of
    # its vertical place; the region keeps ordinary line order.
    body = [("Body line %02d" % (i + 1), (0.40, 0.05 + i * 0.012, 0.95, 0.060 + i * 0.012))
            for i in range(60)]
    stray = [
        ("stray one", (0.05, 0.30, 0.35, 0.31)),
        ("stray two", (0.05, 0.35, 0.35, 0.36)),
    ]
    out = order_texts(body + stray)
    assert len(out) == 62
    assert out[0] == "Body line 01" and out[-1] == "Body line 60"
    assert out.index("stray one") == 21
    assert out.index("stray two") == 26
    # The same spans with a real second column still order column-major.
    col = [("Side %d" % (i + 1), (0.05, 0.05 + i * 0.012, 0.35, 0.060 + i * 0.012))
           for i in range(8)]
    assert order_texts(body + col) == ["Side %d" % (i + 1) for i in range(8)] + \
        ["Body line %02d" % (i + 1) for i in range(60)]


def test_search_hyphen_span_order():
    # Stream order interleaves a second column between the hyphenated line and
    # its continuation: search pairs the hyphen with the continuation directly
    # below it on the left, not with whatever span follows in stream order.
    specs = [
        ("Schmitt-", (0.08, 0.10, 0.30, 0.12)),
        ("Right alpha", (0.55, 0.10, 0.92, 0.12)),
        ("Right beta", (0.55, 0.15, 0.92, 0.17)),
        ("trigger works", (0.08, 0.15, 0.30, 0.17)),
    ]
    h = expect_one(specs, "Schmitttrigger")
    assert snip(h) == "Schmitt-trigger works"
    check_box(h, 0.08, 0.10, 0.30, 0.17)
    h = expect_one(specs, "Schmitt-trigger")
    assert snip(h) == "Schmitt-trigger works"
    check_box(h, 0.08, 0.10, 0.30, 0.17)
    expect_none(specs, "Schmitt - trigger")
    # The right column keeps its own adjacency: its lines join with a space.
    h = expect_one(specs, "Right alpha Right beta")
    assert snip(h) == "Right alpha Right beta"
    check_box(h, 0.55, 0.10, 0.92, 0.17)

    # The hyphen may be its own span between the columns in stream order.
    split = [
        ("Schmitt", (0.08, 0.10, 0.28, 0.12)),
        ("Right alpha", (0.55, 0.10, 0.92, 0.12)),
        ("-", (0.28, 0.10, 0.30, 0.12)),
        ("Right beta", (0.55, 0.15, 0.92, 0.17)),
        ("trigger works", (0.08, 0.15, 0.30, 0.17)),
    ]
    h = expect_one(split, "Schmitttrigger")
    assert snip(h) == "Schmitt-trigger works"
    check_box(h, 0.08, 0.10, 0.30, 0.17)
    expect_none(split, "Schmitt - trigger")
    # A span with no hyphenated continuation keeps stream order untouched.
    plain = [
        ("alpha", (0.08, 0.10, 0.30, 0.12)),
        ("beta", (0.55, 0.10, 0.92, 0.12)),
        ("gamma", (0.08, 0.15, 0.30, 0.17)),
    ]
    rc, hits, n = search_specs(plain, "alpha beta")
    assert rc == 0 and n == 1 and snip(hits[0]) == "alpha beta"


# ---------------------------------------------------------------------------
# Runner
# ---------------------------------------------------------------------------

def main():
    load_library(sys.argv)
    tests = [(name, fn) for name, fn in sorted(globals().items())
             if name.startswith("test_") and callable(fn)]
    failed = []
    for name, fn in tests:
        try:
            fn()
        except Exception as e:  # noqa: BLE001 - report every failure and continue
            failed.append((name, e))
            print("FAIL %s: %s: %s" % (name, type(e).__name__, e))
        else:
            print("ok   %s" % name)
    print("\n%d passed, %d failed, %d total" % (len(tests) - len(failed), len(failed), len(tests)))
    if failed:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
