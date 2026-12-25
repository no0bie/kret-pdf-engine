#!/usr/bin/env python3
"""Regression test: word-fragment coalescing with bp_layout_merge().

Drives bp_layout_merge() (and bp_layout_order() / bp_layout_search_spans() for
context) through the shared library with synthetic text spans, the same way
tests/layout.py does.  Span text buffers and the span array itself are
allocated with libc malloc/calloc, not with Python ctypes buffers, because
bp_layout_merge() takes ownership of every merged span's text buffer (frees
the members' buffers, installs one freshly allocated buffer) and the array is
released with bp_free_text_spans().  Running every scenario through
bp_free_text_spans() therefore also exercises the ownership contract: a
double free, a leaked buffer that is freed twice, or a stale text pointer in
the zeroed tail aborts or is caught under a hardened allocator.

Covered:
  - touching glyph spans in one word coalesce into one span with the union
    bounding box and the leader's font_size; word-space gaps do not coalesce
  - whitespace-only spans and NULL text are barriers, never merged
  - different visual lines do not merge even when they touch in x
  - negative-kerning overlaps merge; overprinted duplicates and fragments
    contained in a preceding box do not
  - shuffled input: bp_layout_order() followed by bp_layout_merge() gives the
    reading-order words
  - the returned count compacts the array, slots [count, original) are zeroed,
    bp_free_text_spans(original count) remains safe
  - no-op cases (count 0, count 1, NULL spans) return the input count
  - search over unmerged spans and over merged spans returns the same hits

Usage: python3 tests/layout_join.py [path/to/libkret_pdf_engine.so]
"""
import ctypes as C
import os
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


LIBC = C.CDLL(None)
LIBC.calloc.argtypes = [C.c_size_t, C.c_size_t]
LIBC.calloc.restype = C.c_void_p
LIBC.malloc.argtypes = [C.c_size_t]
LIBC.malloc.restype = C.c_void_p
LIBC.memset.argtypes = [C.c_void_p, C.c_int, C.c_size_t]
LIBC.memset.restype = C.c_void_p
LIBC.memcpy.argtypes = [C.c_void_p, C.c_void_p, C.c_size_t]
LIBC.memcpy.restype = C.c_void_p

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
        raise SystemExit("library not found; usage: python3 tests/layout_join.py /path/to/libkret_pdf_engine.so")

    LIB.bp_layout_order.argtypes = [C.POINTER(TextSpan), C.c_int]
    LIB.bp_layout_order.restype = None
    LIB.bp_layout_merge.argtypes = [C.POINTER(TextSpan), C.c_int]
    LIB.bp_layout_merge.restype = C.c_int
    LIB.bp_layout_search_spans.argtypes = [
        C.POINTER(TextSpan), C.c_int, C.c_char_p,
        C.POINTER(C.POINTER(SearchHit)), C.POINTER(C.c_int), C.c_int,
    ]
    LIB.bp_layout_search_spans.restype = C.c_int
    LIB.bp_free_search_hits.argtypes = [C.POINTER(SearchHit)]
    LIB.bp_free_search_hits.restype = None
    LIB.bp_free_text_spans.argtypes = [C.POINTER(TextSpan), C.c_int]
    LIB.bp_free_text_spans.restype = None


# ---------------------------------------------------------------------------
# Span construction with libc-owned buffers (ownership contract of the API)
# ---------------------------------------------------------------------------

class SpanSet:
    """Builds a malloc'd ctypes TextSpan array whose texts are libc strdup-like
    buffers, so bp_layout_merge()/bp_free_text_spans() may free them."""

    def __init__(self):
        self._specs = []

    def add(self, text, box, fs=10.0):
        self._specs.append((text, tuple(box), fs))
        return self

    def build(self):
        n = len(self._specs)
        raw = LIBC.calloc(max(1, n), C.sizeof(TextSpan))
        arr = C.cast(raw, C.POINTER(TextSpan))
        for i, (text, box, fs) in enumerate(self._specs):
            ts = TextSpan()
            if text is not None:
                b = text if isinstance(text, bytes) else text.encode("utf-8")
                buf = LIBC.malloc(len(b) + 1)
                if len(b):
                    LIBC.memcpy(buf, b, len(b))
                LIBC.memset(buf + len(b), 0, 1)
                ts.text = C.cast(buf, C.c_char_p)
            ts.x0, ts.y0, ts.x1, ts.y1 = box
            ts.font_size = fs
            arr[i] = ts
        return arr, n


def read_spans(arr, n):
    out = []
    for i in range(n):
        s = arr[i]
        t = s.text.decode("utf-8", "replace") if s.text is not None else None
        out.append((t, round(s.x0, 9), round(s.y0, 9), round(s.x1, 9), round(s.y1, 9), s.font_size))
    return out


def texts(arr, n):
    return [s[0] for s in read_spans(arr, n)]


def glyphs(text, x, y0, y1, w=0.010, gap=0.0, fs=10.0):
    """One span per character, left to right, boxes touching or `gap` apart."""
    out = []
    for i, ch in enumerate(text):
        x0 = x + i * (w + gap)
        out.append((ch, (x0, y0, x0 + w, y1), fs))
    return out


def run(specs, merge=True, order=True):
    """Build specs, order, optionally merge; returns (texts, spans, new_n, old_n, arr)."""
    ss = SpanSet()
    for text, box, fs in specs:
        ss.add(text, box, fs)
    arr, n = ss.build()
    if order:
        LIB.bp_layout_order(arr, n)
    new_n = LIB.bp_layout_merge(arr, n) if merge else n
    assert 0 <= new_n <= n, "merge returned %d for count %d" % (new_n, n)
    got = read_spans(arr, new_n)
    # slots [new_n, n) must be zeroed (safe to pass the original count to free)
    for i in range(new_n, n):
        assert arr[i].text is None, "slot %d beyond new count is not zeroed" % i
        assert arr[i].x0 == 0.0 and arr[i].x1 == 0.0, "slot %d beyond new count is not zeroed" % i
    return [g[0] for g in got], got, new_n, n, arr


def free(arr, n):
    LIB.bp_free_text_spans(arr, n)


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

def test_line_coalesces_with_space_barrier():
    """Hello World as touching glyph spans plus a space span -> Hello, ' ', World."""
    y0, y1 = 0.100, 0.112
    specs = glyphs("Hello", 0.100, y0, y1)
    specs.append((" ", (0.150, y0, 0.157, y1), 10.0))          # space glyph
    # World sits 1h after the space span: an ordinary word gap, no merge
    specs += glyphs("World", 0.170, y0, y1, w=0.011)
    tx, got, new_n, n, arr = run(specs)
    free(arr, n)
    assert n == 11, n
    assert tx == ["Hello", " ", "World"], tx
    assert new_n == 3, new_n
    h, sp, w = got
    # union bounding box of the five Hello glyphs = first x0 .. last x1
    assert (h[1], h[2], h[3], h[4]) == (0.100, 0.100, 0.150, 0.112), h
    assert h[5] == 10.0, h
    assert (sp[1], sp[3]) == (0.150, 0.157), sp
    assert (w[1], w[2], w[3], w[4]) == (0.170, 0.100, 0.225, 0.112), w


def test_word_gap_without_space_span_ends_run():
    """Letters coalesce inside each word; a gap wider than 0.15 hmin separates words."""
    y0, y1 = 0.200, 0.212                                  # h = 0.012
    specs = glyphs("Hello", 0.100, y0, y1)
    # 0.15 * h = 0.0018; put World 0.004 (0.33 h) to the right of Hello
    specs += glyphs("World", 0.160 + 0.004, y0, y1)
    tx, got, new_n, n, arr = run(specs)
    free(arr, n)
    assert tx == ["Hello", "World"], tx
    assert new_n == 2, new_n
    assert got[0][3] == 0.150, got[0]
    assert got[1][1] == 0.164, got[1]


def test_touching_threshold_boundary():
    """gap == 0.10 h merges (a tight in-word gap); gap == 0.30 h does not."""
    y0, y1 = 0.300, 0.312                                  # h = 0.012
    specs = [("R", (0.100, y0, 0.110, y1), 10.0),
             ("o", (0.1112, y0, 0.1212, y1), 10.0)]        # gap 0.0012 = 0.10 h
    tx, _, _, n, arr = run(specs)
    free(arr, n)
    assert tx == ["Ro"], tx
    specs = [("R", (0.100, y0, 0.110, y1), 10.0),
             ("o", (0.1136, y0, 0.1236, y1), 10.0)]        # gap 0.0036 = 0.30 h
    tx, _, _, n, arr = run(specs)
    free(arr, n)
    assert tx == ["R", "o"], tx


def test_whitespace_only_and_null_are_barriers():
    y0, y1 = 0.400, 0.412
    specs = [("a", (0.100, y0, 0.110, y1), 10.0),
             ("  ", (0.110, y0, 0.118, y1), 10.0),        # blank text: barrier
             ("b", (0.118, y0, 0.128, y1), 10.0),
             (None, (0.128, y0, 0.136, y1), 10.0),        # NULL text: barrier
             ("c", (0.136, y0, 0.146, y1), 10.0)]
    tx, got, new_n, n, arr = run(specs)
    free(arr, n)
    assert n == 5 and new_n == 5, (n, new_n)
    assert tx == ["a", "  ", "b", None, "c"], tx
    # 'd' touching the blank span must not absorb the blank span either
    specs = [(" ", (0.100, y0, 0.108, y1), 10.0),
             ("d", (0.108, y0, 0.118, y1), 10.0),
             ("e", (0.118, y0, 0.128, y1), 10.0)]
    tx, _, new_n, n, arr = run(specs)
    free(arr, n)
    assert tx == [" ", "de"], tx


def test_different_lines_do_not_merge():
    """Two tight lines, glyph columns aligned: c (line 1) touches d (line 2) in x."""
    specs = glyphs("abc", 0.100, 0.500, 0.512)             # line 1
    specs += glyphs("def", 0.100, 0.514, 0.526)            # line 2, 0.002 below (0.17 h)
    tx, got, new_n, n, arr = run(specs)
    free(arr, n)
    assert tx == ["abc", "def"], tx
    assert new_n == 2, new_n
    assert got[0][4] == 0.512 and got[1][4] == 0.526, got
    # a touching fragment on its own row is still merged within that row
    tx, _, new_n, n, arr = run(glyphs("xy", 0.100, 0.500, 0.512) + [("z", (0.100, 0.520, 0.110, 0.532), 10.0)])
    free(arr, n)
    assert tx == ["xy", "z"], tx


def test_overprint_and_contained_fragments_not_merged():
    y0, y1 = 0.600, 0.612
    # identical overprinted glyph pair: the second does not extend past the first;
    # B sits a word gap (0.6 h) away so nothing here may merge
    specs = [("A", (0.100, y0, 0.112, y1), 10.0),
             ("A", (0.100, y0, 0.112, y1), 10.0),
             ("B", (0.119, y0, 0.131, y1), 10.0)]
    tx, _, _, n, arr = run(specs)
    free(arr, n)
    assert tx == ["A", "A", "B"], tx
    # slightly offset overprint: starts left of A's start + 0.25 h -> not merged
    specs = [("H", (0.100, y0, 0.112, y1), 10.0),
             ("H", (0.098, y0, 0.111, y1), 10.0)]
    tx, _, _, n, arr = run(specs)
    free(arr, n)
    assert tx == ["H", "H"], tx
    # a fragment contained in the preceding box is a duplicate, not a successor
    specs = [("M", (0.100, y0, 0.130, y1), 10.0),
             ("i", (0.105, y0, 0.115, y1), 10.0)]
    tx, _, _, n, arr = run(specs)
    free(arr, n)
    assert tx == ["M", "i"], tx


def test_negative_kerning_overlap_merges():
    y0, y1 = 0.700, 0.712
    specs = [("A", (0.100, y0, 0.120, y1), 10.0),
             ("V", (0.114, y0, 0.134, y1), 10.0)]
    tx, got, _, n, arr = run(specs)
    free(arr, n)
    assert tx == ["AV"], tx
    assert (got[0][1], got[0][3]) == (0.100, 0.134), got[0]


def test_shuffled_input_orders_then_merges():
    y0, y1 = 0.800, 0.812
    specs = glyphs("Hello", 0.100, y0, y1, w=0.012, fs=9.0)
    # shuffled insertion order; glyph shapes keep y0 identical
    shuffled = [specs[i] for i in (4, 1, 3, 0, 2)]
    tx, got, new_n, n, arr = run(shuffled)
    free(arr, n)
    assert tx == ["Hello"], tx
    assert new_n == 1
    assert got[0][5] == 9.0, got[0]                       # leader's attributes survive ordering


def test_font_size_and_bbox_union_of_mixed_members():
    specs = [("G", (0.100, 0.900, 0.112, 0.920), 10.0),   # taller leader
             ("-", (0.112, 0.902, 0.118, 0.914), 12.0),
             ("1", (0.118, 0.906, 0.126, 0.912), 14.0)]   # narrower, lower
    tx, got, new_n, n, arr = run(specs)
    free(arr, n)
    assert tx == ["G-1"], tx
    assert new_n == 1
    g = got[0]
    assert g[5] == 10.0, g                                  # leader's font_size kept
    assert (g[1], g[2], g[3], g[4]) == (0.100, 0.900, 0.126, 0.920), g


def test_already_merged_words_unchanged():
    """Word-level spans stay byte-for-byte identical and keep their boxes."""
    specs = [("Removing", (0.100, 0.100, 0.180, 0.112), 10.0),
             ("Used", (0.190, 0.100, 0.230, 0.112), 10.0),
             ("Ribbon", (0.240, 0.100, 0.300, 0.112), 10.0)]
    tx, got, new_n, n, arr = run(specs)
    # run() already checked that slots [new_n, n) are zeroed
    assert tx == ["Removing", "Used", "Ribbon"], tx
    assert new_n == 3
    assert got == [(t, b[0], b[1], b[2], round(b[3], 9), 10.0) for t, b, _ in specs], got
    free(arr, n)                                            # original count: safe


def test_empty_tail_zeroed_and_original_count_free_safe():
    y0, y1 = 0.100, 0.112
    specs = glyphs("abcdef", 0.300, y0, y1)
    ss = SpanSet()
    for text, box, fs in specs:
        ss.add(text, box, fs)
    arr, n = ss.build()
    LIB.bp_layout_order(arr, n)
    new_n = LIB.bp_layout_merge(arr, n)
    assert new_n == 1, new_n
    assert arr[0].text == b"abcdef", arr[0].text
    for i in range(1, n):                                   # tail fully zeroed
        assert arr[i].text is None
        assert (arr[i].x0, arr[i].y0, arr[i].x1, arr[i].y1, arr[i].font_size) == (0, 0, 0, 0, 0)
    free(arr, n)                                            # original count: safe
    # double merge is idempotent
    specs = glyphs("Hello", 0.100, y0, y1) + [("x", (0.160, y0, 0.170, y1), 10.0)]
    tx, _, new_n, n, arr = run(specs)
    assert tx == ["Hello", "x"], tx
    again = LIB.bp_layout_merge(arr, new_n)
    assert again == new_n
    assert texts(arr, again) == ["Hello", "x"]
    free(arr, n)


def test_noop_arguments():
    arr = (TextSpan * 1)()
    arr[0] = TextSpan(None, 0.1, 0.1, 0.2, 0.2, 10.0)
    assert LIB.bp_layout_merge(arr, 0) == 0
    assert LIB.bp_layout_merge(arr, 1) == 1
    assert LIB.bp_layout_merge(None, 0) == 0
    assert LIB.bp_layout_merge(None, 7) == 7
    assert arr[0].x1 == 0.2


def search(lib, arr, n, query):
    hits = C.POINTER(SearchHit)()
    cnt = C.c_int(-1)
    rc = lib.bp_layout_search_spans(arr, n, query.encode("utf-8"), C.byref(hits), C.byref(cnt), 64)
    out = []
    if rc == 0 and hits:
        for i in range(cnt.value):
            out.append((hits[i].page_idx, hits[i].snippet.decode("utf-8", "replace")))
        lib.bp_free_search_hits(hits)
    return rc, out


def test_search_neutral_between_unmerged_and_merged():
    """Merging touching spans must not change what cross-span search finds."""
    y0, y1 = 0.100, 0.112
    specs = glyphs("Hello", 0.100, y0, y1)
    specs.append((" ", (0.150, y0, 0.157, y1), 10.0))
    specs += glyphs("World", 0.170, y0, y1, w=0.011)
    queries = ["Hello", "World", "lo Wo", "Hello World"]

    # unmerged: order only
    ss = SpanSet()
    for t, b, fs in specs:
        ss.add(t, b, fs)
    arr_a, n_a = ss.build()
    LIB.bp_layout_order(arr_a, n_a)

    # merged: order then bp_layout_merge on the caller's C-owned array
    ss = SpanSet()
    for t, b, fs in specs:
        ss.add(t, b, fs)
    arr_b, n_b = ss.build()
    LIB.bp_layout_order(arr_b, n_b)
    n_b2 = LIB.bp_layout_merge(arr_b, n_b)
    assert n_b2 < n_b

    try:
        hit_total = 0
        for q in queries:
            rc_a, hits_a = search(LIB, arr_a, n_a, q)
            rc_b, hits_b = search(LIB, arr_b, n_b2, q)
            assert rc_a == 0 and rc_b == 0, (q, rc_a, rc_b)
            # same number of hits, on the same pages: the snippet text may grow
            # from the match fragment to the whole (now merged) span, e.g.
            # "lo Wo" -> "Hello World", but what is found must not change.
            assert [h[0] for h in hits_a] == [h[0] for h in hits_b], (q, hits_a, hits_b)
            assert len(hits_a) == len(hits_b), (q, hits_a, hits_b)
            for (_, sa), (_, sb) in zip(hits_a, hits_b):
                assert q in sa or sa.strip(), (q, sa)
                assert q in sb, "merged snippet %r must contain %r" % (sb, q)
            if q == "Hello World":
                assert hits_b, "cross-word phrase must still be found"
                hit_total += len(hits_b)
        assert hit_total >= 1
    finally:
        # arr_b is our own C-owned array (search_spans never mutates it)
        LIB.bp_free_text_spans(arr_a, n_a)
        LIB.bp_free_text_spans(arr_b, n_b)                  # original count: tail is zeroed


TESTS = [
    test_line_coalesces_with_space_barrier,
    test_word_gap_without_space_span_ends_run,
    test_touching_threshold_boundary,
    test_whitespace_only_and_null_are_barriers,
    test_different_lines_do_not_merge,
    test_overprint_and_contained_fragments_not_merged,
    test_negative_kerning_overlap_merges,
    test_shuffled_input_orders_then_merges,
    test_font_size_and_bbox_union_of_mixed_members,
    test_already_merged_words_unchanged,
    test_empty_tail_zeroed_and_original_count_free_safe,
    test_noop_arguments,
    test_search_neutral_between_unmerged_and_merged,
]


def main():
    load_library(sys.argv)
    failed = 0
    for fn in TESTS:
        try:
            fn()
        except AssertionError as e:
            failed += 1
            print("FAIL %s: %s" % (fn.__name__, e))
        except Exception as e:  # noqa: BLE001
            failed += 1
            print("ERROR %s: %r" % (fn.__name__, e))
        else:
            print("ok   %s" % fn.__name__)
    print("%d/%d passed" % (len(TESTS) - failed, len(TESTS)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
