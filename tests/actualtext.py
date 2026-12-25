#!/usr/bin/env python3
"""/ActualText marked-content replacement in extraction, quads and search.

Covers inline and named (/Properties) property lists, nested and empty
sequences, replacement geometry for horizontal, rotated, sheared, vertical,
Form XObject and graphic-only content, and the KiCad manual's inline
Span/ActualText usage (ligatures, line feeds and zero-width spaces).

Usage: python3 tests/actualtext.py [path/to/libkret_pdf_engine.so]
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/actualtext.py
"""
import ctypes as C
import os
import sys
from contextlib import contextmanager
from pathlib import Path


# ---------------------------------------------------------------------------
# ctypes bindings
# ---------------------------------------------------------------------------

class TextSpan(C.Structure):
    _fields_ = [
        ("text", C.c_char_p),
        ("x0", C.c_double), ("y0", C.c_double),
        ("x1", C.c_double), ("y1", C.c_double),
        ("font_size", C.c_double),
    ]


class ExtractReport(C.Structure):
    _fields_ = [("status", C.c_int), ("flags", C.c_uint)]


class CharQuad(C.Structure):
    _fields_ = [
        ("x", C.c_double * 4),
        ("y", C.c_double * 4),
        ("x0", C.c_double), ("y0", C.c_double),
        ("x1", C.c_double), ("y1", C.c_double),
        ("font_size", C.c_double),
        ("text_start", C.c_uint32),
        ("text_len", C.c_uint32),
        ("codepoint_count", C.c_uint32),
        ("flags", C.c_uint32),
        ("writing_mode", C.c_uint8),
        ("reserved", C.c_uint8 * 7),
    ]


class CharPage(C.Structure):
    _fields_ = [
        ("text", C.c_char_p),
        ("text_len", C.c_size_t),
        ("quads", C.POINTER(CharQuad)),
        ("quad_count", C.c_int),
    ]


class SearchHit(C.Structure):
    _fields_ = [
        ("page_idx", C.c_int),
        ("snippet", C.c_char * 256),
        ("x0", C.c_double), ("y0", C.c_double),
        ("x1", C.c_double), ("y1", C.c_double),
    ]


STATUS_OK = 0
F_OPS = 1 << 0
F_RUNS = 1 << 1
F_CLUSTERS = 1 << 2
F_TEXT = 1 << 3
F_FORMS = 1 << 4
F_DEPTH = 1 << 5
F_CONTENT_SIZE = 1 << 6
F_FORM_SIZE = 1 << 7
F_ALLOC = 1 << 8
CHAR_VERTICAL = 1 << 0
CHAR_LIGATURE = 1 << 1

DEFAULT_CORPUS = (
    "/tmp/kret-no0bie/-home-no0bie-.kret-projects-bestpdf/"
    "e70fea9b-71ae-40d8-b0d5-a6090342252a/corpus"
)
KICAD_PDF_REL = Path("technical/kicad_10_reference_manual.pdf")

LIB = None


def load_library(argv):
    global LIB
    candidates = []
    if len(argv) > 1:
        candidates.append(argv[1])
    if os.environ.get("KRET_PDF_LIB"):
        candidates.append(os.environ["KRET_PDF_LIB"])
    here = Path(__file__).resolve().parent.parent
    candidates += [str(here / "build" / "libkret_pdf_engine.so"),
                   str(here / "build" / "libkret_pdf_engine.dylib")]
    for c in candidates:
        if c and Path(c).is_file():
            LIB = C.CDLL(c)
            break
    if LIB is None:
        raise SystemExit("library not found; usage: python3 tests/actualtext.py /path/to/lib.so")

    LIB.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
    LIB.bp_open_memory.restype = C.c_void_p
    LIB.bp_open_file.argtypes = [C.c_char_p, C.c_char_p, C.c_size_t]
    LIB.bp_open_file.restype = C.c_void_p
    LIB.bp_close.argtypes = [C.c_void_p]
    LIB.bp_close.restype = None
    LIB.bp_extract_text_ex.argtypes = [
        C.c_void_p, C.c_int, C.POINTER(C.POINTER(TextSpan)), C.POINTER(C.c_int),
        C.POINTER(ExtractReport)]
    LIB.bp_extract_text_ex.restype = C.c_int
    LIB.bp_free_text_spans.argtypes = [C.POINTER(TextSpan), C.c_int]
    LIB.bp_free_text_spans.restype = None
    LIB.bp_extract_char_quads.argtypes = [
        C.c_void_p, C.c_int, C.POINTER(C.POINTER(CharPage)), C.POINTER(ExtractReport)]
    LIB.bp_extract_char_quads.restype = C.c_int
    LIB.bp_free_char_quads.argtypes = [C.POINTER(CharPage)]
    LIB.bp_free_char_quads.restype = None
    LIB.bp_search_text.argtypes = [
        C.c_void_p, C.c_char_p, C.POINTER(C.POINTER(SearchHit)), C.POINTER(C.c_int), C.c_int]
    LIB.bp_search_text.restype = C.c_int
    LIB.bp_free_search_hits.argtypes = [C.POINTER(SearchHit)]
    LIB.bp_free_search_hits.restype = None


class Doc:
    def __init__(self, pdf):
        self._buf = C.create_string_buffer(pdf, len(pdf))
        err = C.create_string_buffer(256)
        self.ptr = LIB.bp_open_memory(self._buf, len(pdf), err, len(err))
        if not self.ptr:
            raise AssertionError("bp_open_memory failed: " + err.value.decode("utf-8", "replace"))

    def close(self):
        if self.ptr:
            LIB.bp_close(self.ptr)
            self.ptr = None


@contextmanager
def opened(pdf):
    d = Doc(pdf)
    try:
        yield d.ptr
    finally:
        d.close()


@contextmanager
def opened_file(path):
    err = C.create_string_buffer(256)
    doc = LIB.bp_open_file(str(path).encode(), err, len(err))
    if not doc:
        raise AssertionError("bp_open_file failed: " + err.value.decode("utf-8", "replace"))
    try:
        yield doc
    finally:
        LIB.bp_close(doc)


def extract_spans(doc, page=0):
    p = C.POINTER(TextSpan)()
    n = C.c_int(-7)
    rep = ExtractReport(77, 77)
    rc = LIB.bp_extract_text_ex(doc, page, C.byref(p), C.byref(n), C.byref(rep))
    out = {"rc": rc, "status": rep.status, "flags": rep.flags, "spans": []}
    if p:
        for i in range(n.value):
            s = p[i]
            out["spans"].append({
                "text": s.text or b"",
                "x0": s.x0, "y0": s.y0, "x1": s.x1, "y1": s.y1,
                "font_size": s.font_size,
            })
        LIB.bp_free_text_spans(p, n.value)
    out["text"] = b"".join(s["text"] for s in out["spans"])
    return out


def extract_chars(doc, page=0):
    p = C.POINTER(CharPage)()
    rep = ExtractReport(77, 77)
    rc = LIB.bp_extract_char_quads(doc, page, C.byref(p), C.byref(rep))
    out = {"rc": rc, "status": rep.status, "flags": rep.flags, "text": b"", "quads": []}
    if not p:
        return out
    pg = p.contents
    text = pg.text[:pg.text_len] if pg.text else b""
    if pg.quads:
        for i in range(pg.quad_count):
            q = pg.quads[i]
            out["quads"].append({
                "x": [q.x[k] for k in range(4)],
                "y": [q.y[k] for k in range(4)],
                "x0": q.x0, "y0": q.y0, "x1": q.x1, "y1": q.y1,
                "font_size": q.font_size,
                "text_start": q.text_start, "text_len": q.text_len,
                "codepoint_count": q.codepoint_count, "flags": q.flags,
                "writing_mode": q.writing_mode,
                "cluster": text[q.text_start:q.text_start + q.text_len],
            })
    LIB.bp_free_char_quads(p)
    out["text"] = text
    return out


def search(doc, query, max_hits=100):
    p = C.POINTER(SearchHit)()
    n = C.c_int(-7)
    rc = LIB.bp_search_text(doc, query.encode("utf-8"), C.byref(p), C.byref(n), max_hits)
    hits = []
    if p:
        for i in range(n.value):
            h = p[i]
            hits.append({
                "page": h.page_idx,
                "snippet": bytes(h.snippet).split(b"\0", 1)[0],
                "x0": h.x0, "y0": h.y0, "x1": h.x1, "y1": h.y1,
            })
        LIB.bp_free_search_hits(p)
    return {"rc": rc, "hits": hits}


# ---------------------------------------------------------------------------
# Synthetic PDF builder
# ---------------------------------------------------------------------------

class PdfBuilder:
    def __init__(self):
        self.objs = [None]

    def reserve(self):
        self.objs.append(None)
        return len(self.objs) - 1

    def add(self, body):
        if isinstance(body, str):
            body = body.encode("latin-1")
        num = self.reserve()
        self.objs[num] = body
        return num

    def stream(self, payload, extra=b""):
        if isinstance(payload, str):
            payload = payload.encode("latin-1")
        if isinstance(extra, str):
            extra = extra.encode("latin-1")
        head = (b"<< /Length " + str(len(payload)).encode() +
                (b" " + extra if extra else b"") + b" >>\nstream\n")
        return self.add(head + payload + b"\nendstream")

    def finish(self, root):
        out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
        offs = {}
        for i in range(1, len(self.objs)):
            assert self.objs[i] is not None, f"object {i} left empty"
            offs[i] = len(out)
            out += f"{i} 0 obj\n".encode() + self.objs[i] + b"\nendobj\n"
        xref = len(out)
        out += f"xref\n0 {len(self.objs)}\n0000000000 65535 f \n".encode()
        for i in range(1, len(self.objs)):
            out += f"{offs[i]:010d} 00000 n \n".encode()
        out += (b"trailer\n<< /Size " + str(len(self.objs)).encode() + b" /Root " +
                str(root).encode() + b" 0 R >>\nstartxref\n" + str(xref).encode() +
                b"\n%%EOF\n")
        return bytes(out)

    def one_page(self, content, resources, w=300.0, h=150.0, rotate=0):
        cnum = self.stream(content)
        pages = self.reserve()
        page = self.add(
            f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 {w:g} {h:g}] "
            + (f"/Rotate {rotate} " if rotate else "")
            + f"/Resources {resources} 0 R /Contents {cnum} 0 R >>")
        self.objs[pages] = (f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>").encode()
        root = self.add(f"<< /Type /Catalog /Pages {pages} 0 R >>")
        return self.finish(root)


def utf16hex(s):
    return s.encode("utf-16-be").hex().upper()


def cmap_for(mapping, code_bytes=1):
    items = sorted(mapping.items())
    width = code_bytes * 2
    lo, hi = (1, 255) if code_bytes == 1 else (1, 65535)
    parts = ["/CIDInit /ProcSet findresource begin", "12 dict begin", "begincmap",
             "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def",
             "/CMapName /ActualText-ToUCS def", "/CMapType 2 def",
             "1 begincodespacerange", f"<{lo:0{width}X}> <{hi:0{width}X}>", "endcodespacerange"]
    for start in range(0, len(items), 100):
        chunk = items[start:start + 100]
        parts.append(f"{len(chunk)} beginbfchar")
        parts += [f"<{code:0{width}X}> <{utf16hex(text)}>" for code, text in chunk]
        parts.append("endbfchar")
    parts += ["endcmap", "CMapName currentdict /CMap defineresource pop", "end", "end", ""]
    return "\n".join(parts)


def add_simple_font(pdf, mapping, widths=None, default_width=500):
    widths = widths or {}
    first, last = 1, max([126] + list(mapping))
    wlist = " ".join(str(widths.get(code, default_width)) for code in range(first, last + 1))
    tu = pdf.stream(cmap_for(mapping))
    return pdf.add(f"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica "
                   f"/FirstChar {first} /LastChar {last} /Widths [{wlist}] "
                   f"/Encoding /WinAnsiEncoding /ToUnicode {tu} 0 R >>")


def add_vertical_font(pdf, mapping):
    tu = pdf.stream(cmap_for(mapping, code_bytes=2))
    cid = pdf.add("<< /Type /Font /Subtype /CIDFontType2 /BaseFont /ActualTextCID "
                  "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
                  "/DW 1000 /DW2 [880 -1000] >>")
    return pdf.add(f"<< /Type /Font /Subtype /Type0 /BaseFont /ActualTextCID "
                   f"/Encoding /Identity-V /DescendantFonts [{cid} 0 R] "
                   f"/ToUnicode {tu} 0 R >>")


def add_resources(pdf, font=None, props=None, xobjects=None, extra=""):
    parts = []
    if font:
        parts.append(f"/Font << /F1 {font} 0 R >>")
    if props:
        parts.append(f"/Properties {props} 0 R")
    if xobjects:
        parts.append("/XObject << " + " ".join(f"/{k} {v} 0 R" for k, v in xobjects.items()) + " >>")
    if extra:
        parts.append(extra)
    return pdf.add("<< " + " ".join(parts) + " >>")


def page_pdf(content, mapping=None, widths=None, props=None, w=300.0, h=150.0,
             rotate=0, extra_resources=""):
    pdf = PdfBuilder()
    font = None
    if mapping is not None:
        font = add_simple_font(pdf, mapping, widths=widths)
    prop_obj = pdf.add(props) if props is not None else None
    res = add_resources(pdf, font=font, props=prop_obj, extra=extra_resources)
    return pdf.one_page(content, res, w=w, h=h, rotate=rotate)


def near(a, b, eps=1e-9):
    return abs(a - b) <= eps


def close(a, b, eps=1e-9):
    return all(near(x, y, eps) for x, y in zip(a, b))


def span_named(res, text):
    for s in res["spans"]:
        if s["text"] == text:
            return s
    raise AssertionError(f"span {text!r} not in {[s['text'] for s in res['spans']]}")


def check_ok(res):
    assert res["rc"] == 0 and res["status"] == STATUS_OK, res
    assert res["flags"] == 0, res


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

def test_inline_replacement_extraction_search_geometry():
    mapping = {65: "A", 66: "B", 67: "C"}
    widths = {65: 600, 66: 700, 67: 500}
    normal = (b"BT /F1 10 Tf 20 60 Td <41> Tj 60 0 Td <42> Tj 80 0 Td <43> Tj ET")
    actual = (b"BT /F1 10 Tf 20 60 Td <41> Tj 60 0 Td /Span <</ActualText (Hello)>> BDC "
              b"<42> Tj EMC 80 0 Td <43> Tj ET")
    with opened(page_pdf(normal, mapping, widths, w=300, h=150)) as doc:
        ns = extract_spans(doc)
        nc = extract_chars(doc)
    with opened(page_pdf(actual, mapping, widths, w=300, h=150)) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
        hit = search(doc, "Hello")
        assert len(hit["hits"]) == 1 and hit["hits"][0]["page"] == 0, hit
        hit2 = search(doc, "Hello")
    check_ok(s); check_ok(c)
    assert ns["text"] == b"ABC" and [x["text"] for x in ns["spans"]] == [b"A", b"B", b"C"]
    assert [x["text"] for x in s["spans"]] == [b"A", b"Hello", b"C"], s["spans"]
    assert s["text"] == b"AHelloC"
    b_normal = ns["spans"][1]
    rep = s["spans"][1]
    for k in ("x0", "y0", "x1", "y1"):
        assert near(rep[k], b_normal[k]), (k, rep, b_normal)
    assert rep["font_size"] == 10.0
    assert c["text"] == b"AHelloC" and len(c["quads"]) == 3
    qn, qr = nc["quads"][1], c["quads"][1]
    assert close(qr["x"], qn["x"]) and close(qr["y"], qn["y"]), (qr, qn)
    assert qr["cluster"] == b"Hello" and qr["codepoint_count"] == 5
    assert qr["flags"] == CHAR_LIGATURE and qr["font_size"] == 10.0
    h = hit["hits"][0]
    assert b"Hello" in h["snippet"]
    for k in ("x0", "y0", "x1", "y1"):
        assert near(h[k], rep[k]), (k, h, rep)

    # Contiguous runs merge in layout order, so a query can cross the replaced
    # run and the surrounding glyphs. The hidden glyph's old text is gone.
    joined = (b"BT /F1 10 Tf 20 60 Td <41> Tj /Span <</ActualText (Nee)>> BDC "
              b"<42> Tj EMC <43> Tj ET")
    with opened(page_pdf(joined, mapping, widths, w=300, h=150)) as doc:
        s2 = extract_spans(doc)
        c2 = extract_chars(doc)
        assert [x["text"] for x in s2["spans"]] == [b"ANeeC"], s2["spans"]
        for q in ("ANeeC", "Nee", "Need"):
            hits = search(doc, q)["hits"]
            if q == "Need":
                assert hits == [], hits
            else:
                assert hits and hits[0]["page"] == 0, (q, hits)
        assert search(doc, "ABC")["hits"] == []
        # The hit covers the merged span that contains the replacement.
        nh = search(doc, "Nee")["hits"][0]
        assert near(nh["x0"], 20 / 300) and near(nh["x1"], 38 / 300), nh
    check_ok(s2); check_ok(c2)
    assert c2["text"] == b"ANeeC" and len(c2["quads"]) == 3
    assert c2["quads"][1]["flags"] == CHAR_LIGATURE and c2["quads"][1]["codepoint_count"] == 3
    print("ok   test_inline_replacement_extraction_search_geometry")


def test_named_resources_and_text_string_encodings():
    props = ("<< /P1 << /ActualText <FEFF00660069> >> "
             "/P2 << /ActualText <808DA0> >> "
             "/P3 << /ActualText <EFBBBF4869> >> "
             "/P4 << /ActualText () >> "
             "/P5 9 0 R >>")
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A", 66: "B"}, widths={65: 600, 66: 700})
    p5 = pdf.add("<< /ActualText <FEFF200B> >>")
    prop_obj = pdf.add(f"<< /P1 << /ActualText <FEFF00660069> >> "
                       f"/P2 << /ActualText <808DA0> >> "
                       f"/P3 << /ActualText <EFBBBF4869> >> "
                       f"/P4 << /ActualText () >> /P5 {p5} 0 R >>")
    # /P1 is addressed with a #-escaped name; /P5 is an indirect property dict.
    res = add_resources(pdf, font=font, props=prop_obj)
    content = (
        b"BT /F1 10 Tf 1 0 0 1 20 100 Tm <41> Tj ET\n"
        b"BT /F1 10 Tf 1 0 0 1 60 100 Tm /Span /P#31 BDC <42> Tj EMC ET\n"
        b"BT /F1 10 Tf 1 0 0 1 110 100 Tm /Span /P2 BDC <42> Tj EMC ET\n"
        b"BT /F1 10 Tf 1 0 0 1 170 100 Tm /Span /P3 BDC <42> Tj EMC ET\n"
        b"BT /F1 10 Tf 1 0 0 1 220 100 Tm <41> Tj /Span /P4 BDC <42> Tj EMC <41> Tj ET\n"
        b"BT /F1 10 Tf 1 0 0 1 20 50 Tm /Span /P5 BDC <42> Tj EMC ET\n"
        b"BT /F1 10 Tf 1 0 0 1 100 50 Tm /Span <</ActualText <808DA0>>> BDC <42> Tj EMC ET\n"
        b"BT /F1 10 Tf 1 0 0 1 170 50 Tm /Span <</ActualText <EFBBBF4869>>> BDC <42> Tj EMC ET"
    )
    page = pdf.one_page(content, res, w=300, h=150)
    expected = "Afi\u2022\u201c\u20acHiAA\u200b\u2022\u201c\u20acHi".encode("utf-8")
    with opened(page) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
        assert s["text"] == expected, (s["text"], expected)
        assert c["text"] == expected
        clusters = [(q["cluster"], q["codepoint_count"], q["flags"]) for q in c["quads"]]
        assert (b"fi", 2, CHAR_LIGATURE) in clusters, clusters
        assert (b"\xe2\x80\x8b", 1, 0) in clusters, clusters
        assert ("\u2022\u201c\u20ac".encode(), 3, CHAR_LIGATURE) in clusters, clusters
        assert search(doc, "fi")["hits"]
        assert search(doc, "Hi")["hits"]
        assert search(doc, "\u2022\u201c\u20ac")["hits"]
        # An empty named replacement suppresses the B, leaving the two As.
        assert b"AB" not in s["text"] and b"AA" in s["text"]
    check_ok(s); check_ok(c)
    print("ok   test_named_resources_and_text_string_encodings")


def test_nested_and_empty_sequences_with_geometry():
    content = (
        b"BT /F1 10 Tf 1 0 0 1 20 120 Tm /Span <</ActualText (Outer)>> BDC <41> Tj "
        b"/Span <</ActualText (Inner)>> BDC <42> Tj EMC <41> Tj EMC ET\n"
        b"BT /F1 10 Tf 1 0 0 1 20 100 Tm <41> Tj BMC /Span <</ActualText (In)>> BDC "
        b"<42> Tj EMC EMC <41> Tj ET\n"
        b"BT /F1 10 Tf 1 0 0 1 20 80 Tm <41> Tj BMC BMC /Span <</ActualText ()>> BDC "
        b"<42> Tj EMC EMC EMC <41> Tj ET\n"
        b"BT /F1 10 Tf 1 0 0 1 20 60 Tm /Span <</ActualText (Hi)>> BDC EMC ET\n"
        b"BT /F1 10 Tf 1 0 0 1 20 40 Tm /Span <</ActualText (Yo)>> BDC <> Tj EMC ET\n"
        b"BT /F1 10 Tf 1 0 0 1 20 20 Tm /Span <</ActualText (No)>> BDC <42> Tj EMC ET"
    )
    page = page_pdf(content, {65: "A", 66: "B"}, {65: 600, 66: 700}, w=200, h=150)
    with opened(page) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
        assert search(doc, "Inner")["hits"] == []
        for q in ("Outer", "AInA", "Hi", "Yo"):
            assert search(doc, q)["hits"], q
    check_ok(s); check_ok(c)
    # Outer wins over Inner; nested empty replacement removes only its B;
    # an empty shown string does not add geometry to the replacement.
    assert s["text"] == "OuterAInAAAHiYoNo".encode(), s["text"]
    assert c["text"] == s["text"]
    clusters = [q["cluster"] for q in c["quads"]]
    assert b"Outer" in clusters and b"In" in clusters and b"Hi" in clusters
    assert b"Inner" not in clusters and b"B" not in clusters
    q_outer = next(q for q in c["quads"] if q["cluster"] == b"Outer")
    assert q_outer["codepoint_count"] == 5 and q_outer["flags"] == CHAR_LIGATURE
    # A half-em fallback cell at the pen where BDC opened: x=20..25, baseline
    # y=60 with bands -0.20..+0.85 fs on a 200x150 page.
    hs = span_named(s, b"Hi")
    expect = (20 / 200, (150 - 68.5) / 150, 25 / 200, (150 - 58.0) / 150)
    assert close((hs["x0"], hs["y0"], hs["x1"], hs["y1"]), expect), (hs, expect)
    assert hs["font_size"] == 10.0
    q_hi = next(q for q in c["quads"] if q["cluster"] == b"Hi")
    assert close(q_hi["x"], [expect[0], expect[2], expect[2], expect[0]])
    assert close(q_hi["y"], [expect[1], expect[1], expect[3], expect[3]])
    assert q_hi["codepoint_count"] == 2 and q_hi["flags"] == CHAR_LIGATURE
    # The empty Tj between BDC and EMC must not shift or shrink that fallback.
    ys = span_named(s, b"Yo")
    expect_y = (20 / 200, (150 - 48.5) / 150, 25 / 200, (150 - 38.0) / 150)
    assert close((ys["x0"], ys["y0"], ys["x1"], ys["y1"]), expect_y), (ys, expect_y)
    print("ok   test_nested_and_empty_sequences_with_geometry")


def test_geometry_rotation_shear_vertical_and_paths():
    mapping = {65: "A", 66: "B"}
    widths = {65: 600, 66: 700}
    cases = [
        ("1 0 0 1 20 60", False, 0),
        ("0 1 -1 0 100 20", True, 0),      # BDC before BT, rotated text
        ("1 0.3 0.2 1 40 30", False, 0),   # sheared
        ("0 1 -1 0 100 20", False, 90),    # page /Rotate 90
    ]
    for tm, bdc_outside, rot in cases:
        normal = f"BT /F1 10 Tf {tm} Tm <41> Tj ET".encode()
        if bdc_outside:
            actual = (f"/Span <</ActualText (B)>> BDC BT /F1 10 Tf {tm} Tm "
                      f"<41> Tj ET EMC").encode()
        else:
            actual = (f"BT /F1 10 Tf {tm} Tm /Span <</ActualText (B)>> BDC "
                      f"<41> Tj EMC ET").encode()
        with opened(page_pdf(normal, mapping, widths, w=300, h=150, rotate=rot)) as d1:
            nq = extract_chars(d1)["quads"][0]
            ns = extract_spans(d1)["spans"][0]
        with opened(page_pdf(actual, mapping, widths, w=300, h=150, rotate=rot)) as d2:
            s = extract_spans(d2)
            aq = extract_chars(d2)["quads"][0]
        check_ok(s)
        assert s["text"] == b"B"
        assert close(aq["x"], nq["x"]) and close(aq["y"], nq["y"]), (tm, rot, aq, nq)
        for k in ("x0", "y0", "x1", "y1"):
            assert near(s["spans"][0][k], ns[k]), (tm, k, s["spans"][0], ns)
        assert aq["flags"] == 0 and aq["codepoint_count"] == 1

    # Vertical writing: replacement of one CID keeps the vertical cell.
    pdf = PdfBuilder()
    vfont = add_vertical_font(pdf, {1: "A", 2: "B"})
    res = add_resources(pdf, font=vfont)
    p_normal = pdf.one_page(b"BT /F1 12 Tf 1 0 0 1 100 180 Tm <0001> Tj ET", res, w=200, h=200)
    pdf2 = PdfBuilder()
    vfont2 = add_vertical_font(pdf2, {1: "A", 2: "B"})
    res2 = add_resources(pdf2, font=vfont2)
    p_actual = pdf2.one_page(
        b"BT /F1 12 Tf 1 0 0 1 100 180 Tm /Span <</ActualText (B)>> BDC <0001> Tj EMC ET",
        res2, w=200, h=200)
    with opened(p_normal) as d1, opened(p_actual) as d2:
        nq = extract_chars(d1)["quads"][0]
        s = extract_spans(d2)
        aq = extract_chars(d2)["quads"][0]
        check_ok(s)
        assert s["text"] == b"B" and close(aq["x"], nq["x"]) and close(aq["y"], nq["y"])
        assert aq["writing_mode"] == 1 and aq["flags"] == CHAR_VERTICAL
        assert aq["font_size"] == 12.0

    # Graphic-only replacement with no /Font resource at all. A stale rotated
    # text matrix before BDC must not rotate the page-axis path box.
    pdf = PdfBuilder()
    prop = pdf.add("<< /P1 << /ActualText (Vec) >> >>")
    res = add_resources(pdf, props=prop)
    page = pdf.one_page(
        b"BT 0 1 -1 0 100 20 Tm ET /Span /P1 BDC 10 20 40 30 re f EMC", res, w=200, h=100)
    with opened(page) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
        hits = search(doc, "Vec")["hits"]
    check_ok(s); check_ok(c)
    assert s["text"] == b"Vec" and c["text"] == b"Vec"
    expect = (0.05, 0.5, 0.25, 0.8)
    sp = s["spans"][0]
    assert close((sp["x0"], sp["y0"], sp["x1"], sp["y1"]), expect), sp
    assert sp["font_size"] == 12.0
    q = c["quads"][0]
    assert close(q["x"], [0.05, 0.25, 0.25, 0.05]) and close(q["y"], [0.5, 0.5, 0.8, 0.8])
    assert q["flags"] == CHAR_LIGATURE and q["codepoint_count"] == 3
    assert hits and near(hits[0]["x0"], 0.05) and near(hits[0]["x1"], 0.25)
    print("ok   test_geometry_rotation_shear_vertical_and_paths")


def test_forms_and_graphic_only_pages():
    # A repeated Form under an enclosing replacement must contribute geometry
    # every time, not be cached as an "empty" Form after the first visit.
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 600})
    fres = add_resources(pdf, font=font)
    form = pdf.stream("BT /F1 10 Tf 1 0 0 1 20 40 Tm <41> Tj ET",
                      f"/Type /XObject /Subtype /Form /BBox [0 0 200 100] "
                      f"/Resources {fres} 0 R")
    prop = pdf.add("<< /P1 << /ActualText (Both) >> >>")
    pres = add_resources(pdf, props=prop, xobjects={"X1": form})
    page = pdf.one_page(
        b"/Span /P1 BDC q 1 0 0 1 10 0 cm /X1 Do Q q 1 0 0 1 80 0 cm /X1 Do Q EMC",
        pres, w=200, h=100)
    with opened(page) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
        hits = search(doc, "Both")["hits"]
    check_ok(s); check_ok(c)
    assert len(s["spans"]) == 1 and s["spans"][0]["text"] == b"Both"
    sp = s["spans"][0]
    assert close((sp["x0"], sp["y0"], sp["x1"], sp["y1"]), (0.15, 0.515, 0.53, 0.62)), sp
    q = c["quads"][0]
    assert q["cluster"] == b"Both" and q["flags"] == CHAR_LIGATURE and q["codepoint_count"] == 4
    assert hits and near(hits[0]["x0"], 0.15) and near(hits[0]["x1"], 0.53)

    # The same graphic-only Form first drawn outside any replacement (no
    # output, so an empty-Form cache must not discard its geometry), then
    # drawn inside one.
    pdf = PdfBuilder()
    form = pdf.stream(
        "10 20 m 50 50 l 70 20 l h f",
        "/Type /XObject /Subtype /Form /BBox [0 0 100 100]")
    prop = pdf.add("<< /P1 << /ActualText (Both) >> >>")
    pres = add_resources(pdf, props=prop, xobjects={"X1": form})
    page = pdf.one_page(
        b"/X1 Do /Span /P1 BDC q 1 0 0 1 100 0 cm /X1 Do Q EMC", pres, w=200, h=100)
    with opened(page) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
    check_ok(s); check_ok(c)
    assert s["text"] == b"Both" and c["text"] == b"Both"
    sp = s["spans"][0]
    assert close((sp["x0"], sp["y0"], sp["x1"], sp["y1"]), (0.55, 0.5, 0.85, 0.8)), sp
    q = c["quads"][0]
    assert close(q["x"], [0.55, 0.85, 0.85, 0.55]) and close(q["y"], [0.5, 0.5, 0.8, 0.8])

    # Form with its own inline ActualText over vector strokes, no Font or
    # XObject resources anywhere, and no /Properties on the page.
    pdf = PdfBuilder()
    form = pdf.stream(
        "/Span <</ActualText (Ink)>> BDC 10 20 m 50 50 l 70 20 l h f EMC",
        "/Type /XObject /Subtype /Form /BBox [0 0 100 100]")
    pres = add_resources(pdf, xobjects={"X1": form})
    page = pdf.one_page(b"/X1 Do", pres, w=200, h=100)
    with opened(page) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
        hits = search(doc, "Ink")["hits"]
    check_ok(s); check_ok(c)
    assert s["text"] == b"Ink" and c["text"] == b"Ink"
    sp = s["spans"][0]
    assert close((sp["x0"], sp["y0"], sp["x1"], sp["y1"]), (0.05, 0.5, 0.35, 0.8)), sp
    assert c["quads"][0]["flags"] == CHAR_LIGATURE and hits
    print("ok   test_forms_and_graphic_only_pages")


def test_vector_forms_do_not_hide_actualtext():
    # Same shape as the attention paper's pages 13-15: hundreds of distinct
    # tiny vector Forms with no /Font, /XObject or BDC/DP, followed by a Form
    # whose own /ActualText paints outlined text. Those no-op Forms must not
    # spend the 256 Form-visit budget and hide the replacement.
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 600})
    blank = add_resources(pdf)
    xobjects = {}
    content = bytearray()
    for i in range(300):
        xobjects[f"V{i}"] = pdf.stream(
            "11 20 30 20 re f",
            f"/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources {blank} 0 R")
        content += f"/V{i} Do\n".encode()
    xobjects["Ink"] = pdf.stream(
        "/Span <</ActualText (Ink)>> BDC 10 20 m 50 50 l 70 20 l h f EMC",
        f"/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources {blank} 0 R")
    content += b"/Ink Do\nBT /F1 10 Tf 1 0 0 1 10 80 Tm <41> Tj ET"
    pres = add_resources(pdf, font=font, xobjects=xobjects)
    page = pdf.one_page(bytes(content), pres, w=200, h=100)
    with opened(page) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
        res = search(doc, "Ink")
    check_ok(s); check_ok(c)
    # Text spans are laid out in visual reading order: the glyph "A" sits at
    # the top of the page (y 80) and precedes the ActualText "Ink" below it
    # (y 20..50).  Char quads keep content-stream order, where the forms
    # come before the glyph.
    assert s["text"] == b"AInk" and c["text"] == b"InkA", (s["text"], c["text"])
    sp = span_named(s, b"Ink")
    assert close((sp["x0"], sp["y0"], sp["x1"], sp["y1"]), (0.05, 0.5, 0.35, 0.8)), sp
    assert res["rc"] == 0 and len(res["hits"]) == 1, res
    assert res["hits"][0]["page"] == 0 and near(res["hits"][0]["x0"], 0.05)
    print("ok   test_vector_forms_do_not_hide_actualtext")


def test_actualtext_enclosing_vector_forms_still_truncates():
    # Inside an open replacement every Form can contribute painted path
    # bounds, so these Forms are walked and must still count against the
    # 256-visit budget instead of being skipped as no-op Forms.
    pdf = PdfBuilder()
    blank = add_resources(pdf)
    xobjects = {}
    content = bytearray(b"/Span <</ActualText (All)>> BDC\n")
    for i in range(257):
        xobjects[f"V{i}"] = pdf.stream(
            "11 20 30 20 re f",
            f"/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources {blank} 0 R")
        content += f"/V{i} Do\n".encode()
    content += b"EMC"
    pres = add_resources(pdf, xobjects=xobjects)
    page = pdf.one_page(bytes(content), pres, w=200, h=100)
    with opened(page) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
    assert s["rc"] == 1 and s["status"] == 1, s
    assert s["flags"] == F_FORMS, hex(s["flags"])
    assert s["text"] == b"", s
    assert c["rc"] == 1 and c["flags"] == F_FORMS, c
    assert c["text"] == b"" and c["quads"] == [], c
    print("ok   test_actualtext_enclosing_vector_forms_still_truncates")


def test_kicad_style_inline_actualtext():
    # KiCad's manual wraps ligatures / line feeds / zero-width spaces in
    # inline /Span << /ActualText ... >> BDC ... EMC without naming resources.
    mapping = {1: "\ufb01", 2: " ", 3: "x"}
    widths = {1: 600, 2: 250, 3: 500}
    content = (b"BT /F1 10 Tf 20 80 Td <01> Tj /Span <</ActualText (fi)>> BDC <01> Tj EMC "
               b"/Span <</ActualText <FEFF200B>>> BDC <02> Tj EMC "
               b"/Span <</ActualText <0A>>> BDC <02> Tj EMC <03> Tj ET")
    page = page_pdf(content, mapping, widths, w=300, h=100)
    with opened(page) as doc:
        s = extract_spans(doc)
        c = extract_chars(doc)
        hits = search(doc, "fi\u200b")["hits"]
    check_ok(s); check_ok(c)
    expected = "\ufb01fi\u200b\nx".encode("utf-8")
    assert s["text"] == expected, (s["text"], expected)
    assert c["text"] == expected
    clusters = [q["cluster"] for q in c["quads"]]
    assert clusters == ["\ufb01".encode(), b"fi", b"\xe2\x80\x8b", b"\n", b"x"], clusters
    lig = c["quads"][1]
    assert lig["codepoint_count"] == 2 and lig["flags"] == CHAR_LIGATURE
    assert hits and hits[0]["page"] == 0, hits
    print("ok   test_kicad_style_inline_actualtext")


def test_kicad_manual_if_present():
    corpus = Path(os.environ.get("KRET_PDF_CORPUS", DEFAULT_CORPUS))
    pdf = corpus / KICAD_PDF_REL
    if not pdf.is_file():
        print("skip test_kicad_manual_if_present (corpus PDF not found)")
        return
    with opened_file(pdf) as doc:
        page4 = extract_spans(doc, 3)
        page5 = extract_spans(doc, 4)
        page6 = extract_spans(doc, 5)
        page7 = extract_spans(doc, 6)
        for res in (page4, page5, page6, page7):
            check_ok(res)
            assert "\ufb01".encode("utf-8") not in res["text"]
        # <0A> ActualText turns the space at a KiCad line break into a newline.
        assert b"printed\ncircuit boards" in page5["text"], page5["text"][:400]
        # Ligature glyph + ActualText (fi) extracts as plain "fi".
        assert b"configuration" in page6["text"]
        # Zero-width-space replacement after the ellipsis is kept verbatim.
        assert b"Import Hotkeys\xe2\x80\xa6\xe2\x80\x8b button" in page7["text"], page7["text"][:400]
        hits = search(doc, "configuration")["hits"]
        assert any(h["page"] == 5 for h in hits), hits
        hits = search(doc, "Hotkeys\u2026\u200bbutton")["hits"]
        assert any(h["page"] == 6 for h in hits), hits
        chars6 = extract_chars(doc, 5)
        check_ok(chars6)
        assert b"fi" in chars6["text"] and "\ufb01".encode() not in chars6["text"]
    print("ok   test_kicad_manual_if_present")


ATTENTION_PDF_REL = Path("technical/arxiv_1706.03762_attention_is_all_you_need.pdf")


def test_attention_pages_if_present():
    candidates = []
    if os.environ.get("KRET_PDF_CORPUS"):
        candidates.append(Path(os.environ["KRET_PDF_CORPUS"]) / ATTENTION_PDF_REL)
    candidates += [Path(DEFAULT_CORPUS) / ATTENTION_PDF_REL,
                   Path(__file__).resolve().parent.parent / "bench/manuals/corpus" / ATTENTION_PDF_REL]
    pdf = next((p for p in candidates if p.is_file()), None)
    if pdf is None:
        print("skip test_attention_pages_if_present (corpus PDF not found)")
        return
    needles = {
        12: b"Attention Visualizations",
        13: b"very sharp for this word.",
        14: b"learned to perform different tasks.",
    }
    with opened_file(pdf) as doc:
        for page, needle in needles.items():
            spans = extract_spans(doc, page)
            chars = extract_chars(doc, page)
            check_ok(spans); check_ok(chars)
            assert needle in spans["text"], (page + 1, spans["text"][-120:])
            # Character quads keep the shown glyphs without synthetic spaces.
            assert needle.replace(b" ", b"") in chars["text"], (page + 1, chars["text"][-120:])
        res = search(doc, "attention", max_hits=1000)
        assert res["rc"] == 0, res["rc"]
        assert len(res["hits"]) == 97, len(res["hits"])
        assert {h["page"] for h in res["hits"]} >= {12, 13, 14}
    print("ok   test_attention_pages_if_present")


TESTS = [
    test_inline_replacement_extraction_search_geometry,
    test_named_resources_and_text_string_encodings,
    test_nested_and_empty_sequences_with_geometry,
    test_geometry_rotation_shear_vertical_and_paths,
    test_forms_and_graphic_only_pages,
    test_vector_forms_do_not_hide_actualtext,
    test_actualtext_enclosing_vector_forms_still_truncates,
    test_kicad_style_inline_actualtext,
    test_kicad_manual_if_present,
    test_attention_pages_if_present,
]


def main():
    load_library(sys.argv)
    failed = 0
    for t in TESTS:
        try:
            t()
        except Exception as exc:
            failed += 1
            print(f"FAIL {t.__name__}: {exc!r}")
            import traceback
            traceback.print_exc()
    if failed:
        print(f"{failed} of {len(TESTS)} tests failed")
        return 1
    print(f"{len(TESTS)}/{len(TESTS)} passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
