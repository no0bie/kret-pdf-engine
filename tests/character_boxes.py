#!/usr/bin/env python3
"""Character-quad extraction, rotation/ligature geometry and explicit budgets.

Exercises bp_extract_char_quads(), bp_free_char_quads(), the new
bp_extract_text_ex() status/report, and the unchanged bp_extract_text()
return contract through the shared library with synthetic PDFs.

Usage: python3 tests/character_boxes.py [path/to/libkret_pdf_engine.so]
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/character_boxes.py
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


STATUS_INVALID = -1
STATUS_ALLOC = -3
STATUS_OK = 0
STATUS_TRUNCATED = 1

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
        raise SystemExit("library not found; usage: python3 tests/character_boxes.py /path/to/lib.so")

    LIB.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
    LIB.bp_open_memory.restype = C.c_void_p
    LIB.bp_close.argtypes = [C.c_void_p]
    LIB.bp_close.restype = None
    LIB.bp_extract_text.argtypes = [
        C.c_void_p, C.c_int, C.POINTER(C.POINTER(TextSpan)), C.POINTER(C.c_int)]
    LIB.bp_extract_text.restype = C.c_int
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


# ---------------------------------------------------------------------------
# Snapshots and engine wrappers
# ---------------------------------------------------------------------------

class Doc:
    def __init__(self, pdf, keepalive=None):
        self._buf = C.create_string_buffer(pdf, len(pdf))
        self.keepalive = keepalive
        err = C.create_string_buffer(256)
        self.ptr = LIB.bp_open_memory(self._buf, len(pdf), err, len(err))
        if not self.ptr:
            raise AssertionError("bp_open_memory failed: " + err.value.decode("utf-8", "replace"))

    def close(self):
        if self.ptr:
            LIB.bp_close(self.ptr)
            self.ptr = None


@contextmanager
def opened(pdf, keepalive=None):
    d = Doc(pdf, keepalive)
    try:
        yield d.ptr
    finally:
        d.close()


def extract_spans(doc, page=0, ex=False):
    p = C.POINTER(TextSpan)()
    n = C.c_int(-7)
    rep = ExtractReport(77, 77)
    if ex:
        rc = LIB.bp_extract_text_ex(doc, page, C.byref(p), C.byref(n), C.byref(rep))
    else:
        rc = LIB.bp_extract_text(doc, page, C.byref(p), C.byref(n))
    texts = []
    if p:
        for i in range(n.value):
            texts.append(p[i].text or b"")
        LIB.bp_free_text_spans(p, n.value)
    return {
        "rc": rc,
        "count": n.value,
        "text": b"".join(texts),
        "texts": texts,
        "status": rep.status if ex else None,
        "flags": rep.flags if ex else None,
    }


def extract_chars(doc, page=0):
    p = C.POINTER(CharPage)()
    rep = ExtractReport(77, 77)
    rc = LIB.bp_extract_char_quads(doc, page, C.byref(p), C.byref(rep))
    out = {"rc": rc, "status": rep.status, "flags": rep.flags,
           "page": None, "text": b"", "quads": []}
    if not p:
        return out
    pg = p.contents
    text = pg.text[:pg.text_len] if pg.text else b""
    quads = []
    if pg.quads:
        for i in range(pg.quad_count):
            q = pg.quads[i]
            quads.append({
                "x": [q.x[k] for k in range(4)],
                "y": [q.y[k] for k in range(4)],
                "x0": q.x0, "y0": q.y0, "x1": q.x1, "y1": q.y1,
                "font_size": q.font_size,
                "text_start": q.text_start, "text_len": q.text_len,
                "codepoint_count": q.codepoint_count, "flags": q.flags,
                "writing_mode": q.writing_mode,
                "cluster": text[q.text_start:q.text_start + q.text_len],
                "reserved": bytes(q.reserved),
            })
    LIB.bp_free_char_quads(p)
    out.update({"page": True, "text": text, "quads": quads})
    return out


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

    def one_page(self, content, resources, w=300.0, h=300.0, rotate=0):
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
             "/CMapName /CharBox-ToUCS def", "/CMapType 2 def",
             "1 begincodespacerange", f"<{lo:0{width}X}> <{hi:0{width}X}>", "endcodespacerange"]
    for start in range(0, len(items), 100):
        chunk = items[start:start + 100]
        parts.append(f"{len(chunk)} beginbfchar")
        parts += [f"<{code:0{width}X}> <{utf16hex(text)}>" for code, text in chunk]
        parts.append("endbfchar")
    parts += ["endcmap", "CMapName currentdict /CMap defineresource pop", "end", "end", ""]
    return "\n".join(parts)


def add_simple_font(pdf, mapping, widths=None, default_width=500):
    """One-byte Type1 font; `mapping` maps byte codes to Unicode strings."""
    widths = widths or {}
    first, last = 1, max([126] + list(mapping))
    wlist = " ".join(str(widths.get(code, default_width)) for code in range(first, last + 1))
    tu = pdf.stream(cmap_for(mapping))
    return pdf.add(f"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica "
                   f"/FirstChar {first} /LastChar {last} /Widths [{wlist}] "
                   f"/Encoding /WinAnsiEncoding /ToUnicode {tu} 0 R >>")


def add_vertical_font(pdf, mapping):
    """Two-byte Identity-V Type0 font with default /DW2 [880 -1000]."""
    tu = pdf.stream(cmap_for(mapping, code_bytes=2))
    cid = pdf.add("<< /Type /Font /Subtype /CIDFontType2 /BaseFont /CharBoxCID "
                  "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
                  "/DW 1000 /DW2 [880 -1000] >>")
    return pdf.add(f"<< /Type /Font /Subtype /Type0 /BaseFont /CharBoxCID "
                   f"/Encoding /Identity-V /DescendantFonts [{cid} 0 R] "
                   f"/ToUnicode {tu} 0 R >>")


def make_res(pdf, font=None, xobjects=None):
    parts = []
    if font:
        parts.append(f"/Font << /F1 {font} 0 R >>")
    if xobjects:
        parts.append("/XObject << " + " ".join(f"/{k} {v} 0 R" for k, v in xobjects.items()) + " >>")
    return pdf.add("<< " + " ".join(parts) + " >>")


def add_form(pdf, content, resources, bbox="[0 0 1000 1000]"):
    return pdf.stream(content, f"/Type /XObject /Subtype /Form /BBox {bbox} "
                               f"/Resources {resources} 0 R")


def close_enough(a, b, eps=1e-9):
    return abs(a - b) <= eps


def expect_quad(q, corners, text=None, flags=None, cp_count=None, start=None,
                length=None, writing_mode=None, fs=10.0):
    for k, (ex, ey) in enumerate(corners):
        assert close_enough(q["x"][k], ex), (k, "x", q["x"][k], ex, q)
        assert close_enough(q["y"][k], ey), (k, "y", q["y"][k], ey, q)
    assert close_enough(q["x0"], min(c[0] for c in corners)), q
    assert close_enough(q["x1"], max(c[0] for c in corners)), q
    assert close_enough(q["y0"], min(c[1] for c in corners)), q
    assert close_enough(q["y1"], max(c[1] for c in corners)), q
    assert close_enough(q["font_size"], fs), q
    assert q["reserved"] == bytes(7), q
    if text is not None:
        assert q["cluster"] == text, (q["cluster"], text)
    if flags is not None:
        assert q["flags"] == flags, (q["flags"], flags)
    if cp_count is not None:
        assert q["codepoint_count"] == cp_count, (q["codepoint_count"], cp_count)
    if start is not None:
        assert q["text_start"] == start, (q["text_start"], start)
    if length is not None:
        assert q["text_len"] == length, (q["text_len"], length)
    if writing_mode is not None:
        assert q["writing_mode"] == writing_mode, (q["writing_mode"], writing_mode)


def check_text_mapping(res):
    """Every cluster is a contiguous slice of page text and slices cover it."""
    pos = 0
    for q in res["quads"]:
        assert q["text_start"] == pos, (q["text_start"], pos)
        assert q["text_len"] == len(q["cluster"]) > 0, q
        assert q["codepoint_count"] >= 1, q
        pos += q["text_len"]
    assert pos == len(res["text"]), (pos, len(res["text"]))


# ---------------------------------------------------------------------------
# Geometry tests
# ---------------------------------------------------------------------------

def test_horizontal_clusters_and_ligature():
    assert C.sizeof(CharQuad) == 128, C.sizeof(CharQuad)
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A", 1: "fi", 66: "B", 32: " "},
                           widths={32: 250, 65: 600, 1: 500, 66: 700})
    res = make_res(pdf, font=font)
    content = "BT /F1 10 Tf 2 Tc 3 Tw 1 0 0 1 20 60 Tm <4120012042> Tj ET"
    pdf_bytes = pdf.one_page(content, res, w=200, h=100)
    with opened(pdf_bytes) as doc:
        r = extract_chars(doc)
    assert r["rc"] == STATUS_OK and r["status"] == STATUS_OK and r["flags"] == 0, r
    assert r["page"] is True
    assert r["text"] == b"A fi B", r["text"]
    assert len(r["quads"]) == 5
    check_text_mapping(r)
    # Advances at 10 pt: A 6+Tc2=8, space 2.5+2+Tw3=7.5, ligature 5+2=7,
    # space 7.5, B 7+2=9, so local pen positions are 0, 8, 15.5, 22.5, 30, 39.
    spans = [(0.0, 8.0), (8.0, 15.5), (15.5, 22.5), (22.5, 30.0), (30.0, 39.0)]
    for i, (q, (local0, local1)) in enumerate(zip(r["quads"], spans)):
        xa, xb = (20.0 + local0) / 200.0, (20.0 + local1) / 200.0
        expect_quad(q, [(xa, 0.315), (xb, 0.315), (xb, 0.42), (xa, 0.42)],
                    flags=CHAR_LIGATURE if i == 2 else 0,
                    cp_count=2 if i == 2 else 1, writing_mode=0)
    expect_quad(r["quads"][0], [(.10, .315), (.14, .315), (.14, .42), (.10, .42)],
                text=b"A", start=0, length=1, flags=0)
    expect_quad(r["quads"][1], [(.14, .315), (.1775, .315), (.1775, .42), (.14, .42)],
                text=b" ", start=1, length=1, flags=0)
    expect_quad(r["quads"][2], [(.1775, .315), (.2125, .315), (.2125, .42), (.1775, .42)],
                text=b"fi", start=2, length=2, cp_count=2, flags=CHAR_LIGATURE)
    expect_quad(r["quads"][4], [(.25, .315), (.295, .315), (.295, .42), (.25, .42)],
                text=b"B", start=5, length=1, flags=0)


def test_tj_gap_has_no_synthetic_cluster_and_tz_scales_cells():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A", 66: "B"}, widths={65: 600, 66: 700})
    res = make_res(pdf, font=font)
    content = ("BT /F1 10 Tf 1 0 0 1 20 70 Tm [<41> -300 <42>] TJ ET\n"
               "BT /F1 10 Tf 50 Tz 1 0 0 1 20 30 Tm <41> Tj ET")
    with opened(pdf.one_page(content, res, w=200, h=100)) as doc:
        r = extract_chars(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0, r
    assert r["text"] == b"ABA", r["text"]       # no invented space for the TJ gap
    assert len(r["quads"]) == 3
    check_text_mapping(r)
    # A: 20..26, then TJ -300 moves +3 pt, B: 29..36. Y band 68..78.5.
    expect_quad(r["quads"][0], [(.10, .215), (.13, .215), (.13, .32), (.10, .32)],
                text=b"A", start=0, length=1)
    expect_quad(r["quads"][1], [(.145, .215), (.18, .215), (.18, .32), (.145, .32)],
                text=b"B", start=1, length=1)
    # Tz 50 scales the 6 pt advance to 3 pt; the vertical band is unscaled.
    expect_quad(r["quads"][2], [(.10, .615), (.115, .615), (.115, .72), (.10, .72)],
                text=b"A", start=2, length=1)


def test_page_rotations_rotate_oriented_corners():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 600})
    res = make_res(pdf, font=font)
    content = "BT /F1 10 Tf 1 0 0 1 20 60 Tm <41> Tj ET"
    expected = {
        0: [(.10, .315), (.13, .315), (.13, .42), (.10, .42)],
        90: [(.685, .10), (.685, .13), (.58, .13), (.58, .10)],
        180: [(.90, .685), (.87, .685), (.87, .58), (.90, .58)],
        270: [(.315, .90), (.315, .87), (.42, .87), (.42, .90)],
    }
    for rot in (0, 90, 180, 270):
        with opened(pdf.one_page(content, res, w=200, h=100, rotate=rot)) as doc:
            r = extract_chars(doc)
        assert r["rc"] == STATUS_OK and r["flags"] == 0, (rot, r)
        assert r["text"] == b"A" and len(r["quads"]) == 1, rot
        expect_quad(r["quads"][0], expected[rot], text=b"A", start=0, length=1,
                    flags=0, cp_count=1, writing_mode=0)


def test_rotated_text_matrix():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 600})
    res = make_res(pdf, font=font)
    # 90-degree CCW text matrix: local (x,y) -> PDF (100-y, 20+x).
    content = "BT /F1 10 Tf 0 1 -1 0 100 20 Tm <41> Tj ET"
    with opened(pdf.one_page(content, res, w=200, h=120)) as doc:
        r = extract_chars(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0, r
    expect_quad(r["quads"][0],
                [(.4575, .8333333333333334), (.4575, .7833333333333333),
                 (.51, .7833333333333333), (.51, .8333333333333334)],
                text=b"A", start=0, length=1, flags=0, cp_count=1, writing_mode=0)


def test_vertical_downward_upward_ligature_and_page_rotation():
    pdf = PdfBuilder()
    font = add_vertical_font(pdf, {1: "A", 2: "fi"})
    res = make_res(pdf, font=font)
    # Downward default /DW2: 10 pt advance each. Upward: Tc=15 turns the
    # -10 pt w1y advance into +5 pt per code.
    content = ("BT /F1 10 Tf 0 Tc 1 0 0 1 100 150 Tm <00010002> Tj ET\n"
               "BT /F1 10 Tf 15 Tc 1 0 0 1 100 50 Tm <00010002> Tj ET")
    with opened(pdf.one_page(content, res, w=200, h=200)) as doc:
        r = extract_chars(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0, r
    assert r["text"] == b"AfiAfi", r["text"]
    assert len(r["quads"]) == 4
    check_text_mapping(r)
    # Downward at (100,150): first cell PDF y 141.2..151.2, second 131.2..141.2.
    expect_quad(r["quads"][0], [(.475, .244), (.525, .244), (.525, .294), (.475, .294)],
                text=b"A", start=0, length=1, flags=CHAR_VERTICAL, cp_count=1,
                writing_mode=1)
    expect_quad(r["quads"][1], [(.475, .294), (.525, .294), (.525, .344), (.475, .344)],
                text=b"fi", start=1, length=2, flags=CHAR_VERTICAL | CHAR_LIGATURE,
                cp_count=2, writing_mode=1)
    # Upward at (100,50): first cell PDF y 41.2..46.2, second 46.2..51.2.
    expect_quad(r["quads"][2], [(.475, .769), (.525, .769), (.525, .794), (.475, .794)],
                text=b"A", start=3, length=1, flags=CHAR_VERTICAL, cp_count=1,
                writing_mode=1)
    expect_quad(r["quads"][3], [(.475, .744), (.525, .744), (.525, .769), (.475, .769)],
                text=b"fi", start=4, length=2, flags=CHAR_VERTICAL | CHAR_LIGATURE,
                cp_count=2, writing_mode=1)

    # Same vertical font, downward pen at PDF (20,60), on a /Rotate 90 page.
    # PDF cell x 15..25, y 51.2..61.2 -> engine norm (y/100, x/200).
    vcontent = "BT /F1 10 Tf 1 0 0 1 20 60 Tm <0001> Tj ET"
    with opened(pdf.one_page(vcontent, res, w=200, h=100, rotate=90)) as doc:
        rr = extract_chars(doc)
    assert rr["rc"] == STATUS_OK and rr["flags"] == 0, rr
    expect_quad(rr["quads"][0],
                [(.612, .075), (.612, .125), (.512, .125), (.512, .075)],
                text=b"A", start=0, length=1, flags=CHAR_VERTICAL, cp_count=1,
                writing_mode=1)


# ---------------------------------------------------------------------------
# Budget and compatibility tests
# ---------------------------------------------------------------------------

def test_run_text_budget_explicit_and_legacy_status():
    mapping = {65: "A"}
    for count, cut in ((4097, True), (4096, False)):
        pdf = PdfBuilder()
        font = add_simple_font(pdf, mapping, widths={65: 500})
        res = make_res(pdf, font=font)
        content = "BT /F1 10 Tf 1 0 0 1 10 20 Tm <" + "41" * count + "> Tj ET"
        with opened(pdf.one_page(content, res, w=300, h=300)) as doc:
            old = extract_spans(doc, ex=False)
            ex = extract_spans(doc, ex=True)
            chars = extract_chars(doc)
        assert old["rc"] == 0, (count, old)
        assert len(old["text"]) == 4096, (count, len(old["text"]))
        assert ex["rc"] == (STATUS_TRUNCATED if cut else STATUS_OK), (count, ex)
        assert ex["status"] == ex["rc"]
        assert ex["flags"] == (F_TEXT if cut else 0), (count, ex)
        assert len(ex["text"]) == 4096
        assert chars["rc"] == STATUS_OK and chars["flags"] == 0, (count, chars)
        assert chars["status"] == STATUS_OK
        assert len(chars["quads"]) == count
        assert chars["text"] == b"A" * count


def test_runs_budget_reports_20000_runs():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 500})
    res = make_res(pdf, font=font)
    content = ("BT /F1 10 Tf 1 0 0 1 10 20 Tm " + "<41> Tj " * 20001 + "ET").encode()
    with opened(pdf.one_page(content, res, w=300, h=300)) as doc:
        old = extract_spans(doc, ex=False)
        ex = extract_spans(doc, ex=True)
        chars = extract_chars(doc)
    assert old["rc"] == 0
    assert ex["rc"] == STATUS_TRUNCATED and ex["status"] == STATUS_TRUNCATED
    assert ex["flags"] == F_RUNS, hex(ex["flags"])
    assert chars["rc"] == STATUS_TRUNCATED
    assert chars["status"] == STATUS_TRUNCATED and chars["flags"] == F_RUNS, chars
    assert chars["text"] == b"A" * 20000
    assert len(chars["quads"]) == 20000
    check_text_mapping(chars)


def test_ops_budget_reports_500000_ops():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 500})
    res = make_res(pdf, font=font)
    content = b"q " * 500001
    assert len(content) < 4 * 1024 * 1024
    with opened(pdf.one_page(content, res, w=300, h=300)) as doc:
        old = extract_spans(doc, ex=False)
        ex = extract_spans(doc, ex=True)
        chars = extract_chars(doc)
    assert old["rc"] == 0 and old["count"] == 0
    assert ex["rc"] == STATUS_TRUNCATED and ex["flags"] == F_OPS, hex(ex["flags"])
    assert chars["rc"] == STATUS_TRUNCATED and chars["flags"] == F_OPS, chars
    assert chars["text"] == b"" and len(chars["quads"]) == 0


def test_cluster_budget_100000_clusters():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 500})
    res = make_res(pdf, font=font)
    content = "BT /F1 10 Tf 1 0 0 1 10 20 Tm <" + "41" * 100001 + "> Tj ET"
    with opened(pdf.one_page(content, res, w=300, h=300)) as doc:
        old = extract_spans(doc, ex=False)
        ex = extract_spans(doc, ex=True)
        chars = extract_chars(doc)
    assert old["rc"] == 0 and len(old["text"]) == 4096
    assert ex["rc"] == STATUS_TRUNCATED and ex["flags"] == F_TEXT, hex(ex["flags"])
    assert chars["rc"] == STATUS_TRUNCATED and chars["flags"] == F_CLUSTERS, chars
    assert len(chars["quads"]) == 100000
    assert chars["text"] == b"A" * 100000
    check_text_mapping(chars)


def test_page_text_budget_16mib_with_256_scalar_clusters():
    pdf = PdfBuilder()
    big = "\u20ac" * 256                 # 512-byte UTF-16 destination, 768 UTF-8 bytes
    font = add_simple_font(pdf, {65: big}, widths={65: 500})
    res = make_res(pdf, font=font)
    n = 21846                            # 21845 * 768 fits; the next cluster does not
    content = "BT /F1 10 Tf 1 0 0 1 10 20 Tm <" + "41" * n + "> Tj ET"
    with opened(pdf.one_page(content, res, w=300, h=300)) as doc:
        chars = extract_chars(doc)
    assert chars["rc"] == STATUS_TRUNCATED and chars["flags"] == F_TEXT, chars
    assert chars["status"] == STATUS_TRUNCATED
    assert len(chars["quads"]) == 21845, len(chars["quads"])
    assert len(chars["text"]) == 21845 * 768
    q = chars["quads"][0]
    assert q["codepoint_count"] == 256 and q["text_len"] == 768
    assert q["flags"] == CHAR_LIGATURE and q["cluster"] == big.encode("utf-8")
    check_text_mapping(chars)


def test_forms_budget_256_visits():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 500})
    fres = make_res(pdf, font=font)
    leaf = add_form(pdf, "BT /F1 10 Tf 1 0 0 1 10 10 Tm <41> Tj ET", fres)
    # The budget is hit inside a nested form; the root's trailing text must
    # not be appended after the wrapper returns with budget_hit set.
    wrap_res = make_res(pdf, xobjects={"Fm": leaf})
    wrap = add_form(pdf, b"q /Fm Do Q " * 257, wrap_res)
    pres = make_res(pdf, font=font, xobjects={"Wrap": wrap})
    content = (b"q /Wrap Do Q\n"
               b"BT /F1 10 Tf 1 0 0 1 10 200 Tm <41> Tj ET")
    with opened(pdf.one_page(content, pres, w=300, h=300)) as doc:
        old = extract_spans(doc, ex=False)
        ex = extract_spans(doc, ex=True)
        chars = extract_chars(doc)
    assert old["rc"] == 0
    assert ex["rc"] == STATUS_TRUNCATED and ex["flags"] == F_FORMS, hex(ex["flags"])
    assert chars["rc"] == STATUS_TRUNCATED and chars["flags"] == F_FORMS, chars
    # 256 form visits include the wrapper itself, leaving 255 leaf emissions.
    assert chars["text"] == b"A" * 255 and len(chars["quads"]) == 255
    assert len(ex["text"]) == 255
    check_text_mapping(chars)


def test_forms_budget_ignores_no_output_vector_forms():
    # A figure made of hundreds of tiny vector Forms (no /Font, /XObject or
    # BDC/DP in the Form) must not spend the Form-visit budget: before the
    # ActualText walk these were skipped without counting, and counting them
    # truncated the attention paper's pages 13-15 at Form 256. Forms that do
    # carry a BDC still count, so the 256-visit limit remains honest.
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 500})
    blank = make_res(pdf)
    xobjects = {}
    content = bytearray()
    for i in range(300):
        xobjects[f"V{i}"] = add_form(pdf, "11 20 30 20 re f", blank)
        content += f"/V{i} Do\n".encode()
    for i in range(256):
        xobjects[f"T{i}"] = add_form(
            pdf, "/Span <</ActualText ()>> BDC 11 20 30 20 re f EMC", blank)
        content += f"/T{i} Do\n".encode()
    xobjects["Ink"] = add_form(
        pdf, "/Span <</ActualText (Ink)>> BDC 10 20 m 50 50 l 70 20 l h f EMC", blank)
    content += b"BT /F1 10 Tf 1 0 0 1 10 280 Tm <41> Tj ET\n/Ink Do"
    pres = make_res(pdf, font=font, xobjects=xobjects)
    with opened(pdf.one_page(bytes(content), pres, w=300, h=300)) as doc:
        old = extract_spans(doc, ex=False)
        ex = extract_spans(doc, ex=True)
        chars = extract_chars(doc)
    assert old["rc"] == 0
    # The 300 pure vector Forms cost nothing; the 256 empty-ActualText Forms
    # fill the budget exactly, the trailing glyph is kept, and the next Form
    # (which would contribute "Ink") is the one that stops the walk.
    assert ex["rc"] == STATUS_TRUNCATED and ex["status"] == STATUS_TRUNCATED
    assert ex["flags"] == F_FORMS, hex(ex["flags"])
    assert ex["text"] == b"A" and ex["count"] == 1, ex
    assert chars["rc"] == STATUS_TRUNCATED and chars["flags"] == F_FORMS, chars
    assert chars["text"] == b"A" and len(chars["quads"]) == 1, chars
    check_text_mapping(chars)


def test_form_depth_budget_16_levels():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 500})
    fres = make_res(pdf, font=font)
    nxt = add_form(pdf, "BT /F1 10 Tf 1 0 0 1 10 10 Tm <41> Tj ET", fres)
    for _ in range(16):
        r = make_res(pdf, xobjects={"N": nxt})
        nxt = add_form(pdf, b"q /N Do Q", r)
    pres = make_res(pdf, font=font, xobjects={"N": nxt})
    # Trailing root text must not appear after the nested depth stop.
    content = (b"q /N Do Q\n"
               b"BT /F1 10 Tf 1 0 0 1 10 200 Tm <41> Tj ET")
    with opened(pdf.one_page(content, pres, w=300, h=300)) as doc:
        old = extract_spans(doc, ex=False)
        ex = extract_spans(doc, ex=True)
        chars = extract_chars(doc)
    assert old["rc"] == 0 and old["count"] == 0 and old["text"] == b""
    assert ex["rc"] == STATUS_TRUNCATED and ex["flags"] == F_DEPTH, hex(ex["flags"])
    assert chars["rc"] == STATUS_TRUNCATED and chars["flags"] == F_DEPTH, chars
    assert chars["text"] == b"" and len(chars["quads"]) == 0


def test_content_size_budget_4mib():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 500})
    res = make_res(pdf, font=font)
    prefix = "BT /F1 10 Tf 1 0 0 1 10 20 Tm <41> Tj ET\n%"
    pad = 4 * 1024 * 1024 + 1 - len(prefix)
    content = (prefix + "x" * pad).encode()   # raw stream one byte over 4 MiB
    assert len(content) == 4 * 1024 * 1024 + 1
    with opened(pdf.one_page(content, res, w=300, h=300)) as doc:
        old = extract_spans(doc, ex=False)
        ex = extract_spans(doc, ex=True)
        chars = extract_chars(doc)
    assert old["rc"] == 0 and old["count"] == 0
    assert ex["rc"] == STATUS_TRUNCATED and ex["flags"] == F_CONTENT_SIZE, hex(ex["flags"])
    assert chars["rc"] == STATUS_TRUNCATED and chars["flags"] == F_CONTENT_SIZE, chars
    assert chars["page"] is True and chars["text"] == b"" and len(chars["quads"]) == 0


def test_form_size_budget_skips_only_the_form():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A", 66: "B"}, widths={65: 600, 66: 700})
    fres = make_res(pdf, font=font)
    prefix = b"BT /F1 10 Tf 1 0 0 1 10 10 Tm <41> Tj ET\n%"
    pad = 4 * 1024 * 1024 + 1 - len(prefix)
    big = add_form(pdf, prefix + b"x" * pad, fres)  # one byte over 4 MiB
    pres = make_res(pdf, font=font, xobjects={"Big": big})
    content = ("BT /F1 10 Tf 1 0 0 1 10 260 Tm <41> Tj ET\n"
               "q /Big Do Q\n"
               "BT /F1 10 Tf 1 0 0 1 40 260 Tm <42> Tj ET")
    with opened(pdf.one_page(content, pres, w=300, h=300)) as doc:
        old = extract_spans(doc, ex=False)
        ex = extract_spans(doc, ex=True)
        chars = extract_chars(doc)
    assert old["rc"] == 0
    assert ex["rc"] == STATUS_TRUNCATED and ex["flags"] == F_FORM_SIZE, hex(ex["flags"])
    assert chars["rc"] == STATUS_TRUNCATED and chars["flags"] == F_FORM_SIZE, chars
    assert chars["text"] == b"AB" and len(chars["quads"]) == 2
    check_text_mapping(chars)


# ---------------------------------------------------------------------------
# Invalid arguments and runner
# ---------------------------------------------------------------------------

def test_out_of_order_stream_sorted_when_single_column():
    """Extraction orders spans line by line unless the stream walks columns.

    A single-column page whose content stream emits lines out of order (four
    upward drops between line starts) must come out top to bottom, and so must
    a two-column page whose stream interleaves the columns cell by cell: the
    stream is not a column walk there, so line order (row by row) wins over
    the interleaved stream.
    """
    pdf = PdfBuilder()
    mapping = {c: chr(c) for c in range(48, 58)}
    mapping[76] = "L"
    font = add_simple_font(pdf, mapping)
    res = make_res(pdf, font=font)
    ys = [250, 230, 210, 190, 170, 150, 130, 110, 90, 70]  # L01 (top) .. L10
    order = [6, 0, 7, 1, 8, 2, 9, 3, 4, 5]
    content = "".join(
        "BT /F1 10 Tf 1 0 0 1 36 %d Tm (L%02d) Tj ET\n" % (ys[i], i + 1) for i in order)
    with opened(pdf.one_page(content, res, w=300, h=300)) as doc:
        r = extract_spans(doc, ex=True)
    assert r["rc"] == STATUS_OK and r["status"] == STATUS_OK and r["flags"] == 0, r
    assert r["texts"] == [b"L%02d" % (i + 1) for i in range(10)], r["texts"]

    # Two columns (left x 160..320, right x 360..520 on a 600 pt page)
    # interleaved out of order: the stream hops between columns on every span,
    # so it is not a column walk and the words come out in line order.
    pdf = PdfBuilder()
    mapping = {ord(c): c for c in " abcdefghijklmnopqrstuvwxyz"}
    font = add_simple_font(pdf, mapping)
    res = make_res(pdf, font=font)
    left = ["Left column one", "Left column two", "Left column three",
            "Left column four", "Left column five"]
    right = ["Right column one", "Right column two", "Right column three",
             "Right column four", "Right column five"]
    rows = [500, 450, 400, 350, 300]
    stream = [(1, 0), (0, 4), (1, 2), (0, 0), (1, 4), (0, 1), (1, 1), (0, 3), (1, 3), (0, 2)]
    ops = []
    for side, i in stream:
        text = (left if side == 0 else right)[i]
        x = 160 if side == 0 else 360
        ops.append("BT /F1 20 Tf 1 0 0 1 %d %d Tm (%s) Tj ET\n" % (x, rows[i], text))
    with opened(pdf.one_page("".join(ops), res, w=600, h=600)) as doc:
        r = extract_spans(doc, ex=True)
    assert r["rc"] == STATUS_OK and r["flags"] == 0, r
    line_order = [((left if side == 0 else right)[i]).encode()
                  for i in range(5) for side in (0, 1)]
    assert r["texts"] == line_order, r["texts"]


def test_invalid_arguments():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 500})
    res = make_res(pdf, font=font)
    with opened(pdf.one_page("BT /F1 10 Tf <41> Tj ET", res)) as doc:
        r = extract_chars(doc, page=-1)
        assert r["rc"] == STATUS_INVALID and r["status"] == STATUS_INVALID, r
        assert r["flags"] == 0 and r["page"] is None and r["quads"] == [], r
        r = extract_chars(doc, page=1)
        assert r["rc"] == STATUS_INVALID and r["page"] is None, r
        old = extract_spans(doc, page=-1, ex=False)
        ex = extract_spans(doc, page=-1, ex=True)
        assert old["rc"] == STATUS_INVALID and old["count"] == 0
        assert ex["rc"] == STATUS_INVALID and ex["status"] == STATUS_INVALID, ex
        # NULL out pointers are rejected without dereferencing them.
        rep = ExtractReport(77, 77)
        rc = LIB.bp_extract_char_quads(doc, 0, None, C.byref(rep))
        assert rc == STATUS_INVALID and rep.status == STATUS_INVALID and rep.flags == 0
        rc = LIB.bp_extract_text_ex(doc, 0, None, None, C.byref(rep))
        assert rc == STATUS_INVALID and rep.status == STATUS_INVALID
        rc = LIB.bp_extract_text(doc, 0, None, None)
        assert rc == STATUS_INVALID


def test_empty_page_is_complete():
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A"}, widths={65: 500})
    res = make_res(pdf, font=font)
    with opened(pdf.one_page("% only a comment\n", res)) as doc:
        ex = extract_spans(doc, ex=True)
        chars = extract_chars(doc)
    assert ex["rc"] == STATUS_OK and ex["flags"] == 0 and ex["count"] == 0
    assert chars["rc"] == STATUS_OK and chars["status"] == STATUS_OK and chars["flags"] == 0
    assert chars["page"] is True and chars["text"] == b"" and len(chars["quads"]) == 0


TESTS = [
    test_horizontal_clusters_and_ligature,
    test_tj_gap_has_no_synthetic_cluster_and_tz_scales_cells,
    test_page_rotations_rotate_oriented_corners,
    test_rotated_text_matrix,
    test_vertical_downward_upward_ligature_and_page_rotation,
    test_run_text_budget_explicit_and_legacy_status,
    test_runs_budget_reports_20000_runs,
    test_ops_budget_reports_500000_ops,
    test_cluster_budget_100000_clusters,
    test_page_text_budget_16mib_with_256_scalar_clusters,
    test_forms_budget_256_visits,
    test_forms_budget_ignores_no_output_vector_forms,
    test_form_depth_budget_16_levels,
    test_content_size_budget_4mib,
    test_form_size_budget_skips_only_the_form,
    test_out_of_order_stream_sorted_when_single_column,
    test_invalid_arguments,
    test_empty_page_is_complete,
]


def test_negative_font_size_advances_and_mirrors_box():
    # Negative /Tfs flips glyphs about the baseline: the pen advances in -x
    # and the reported box sits on the drawn side (ascent below the baseline
    # in PDF y, descent above), not mirrored like a positive size.
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A", 66: "B"}, widths={65: 600, 66: 700})
    res = make_res(pdf, font=font)
    content = "BT /F1 -10 Tf 1 0 0 1 20 60 Tm (AB) Tj ET"
    pdf_bytes = pdf.one_page(content, res, w=300, h=100)
    with opened(pdf_bytes) as doc:
        p = C.POINTER(TextSpan)()
        n = C.c_int(-7)
        rc = LIB.bp_extract_text(doc, 0, C.byref(p), C.byref(n))
        assert rc == STATUS_OK and n.value == 1, (rc, n.value)
        s = p[0]
        assert bytes(s.text) == b"AB", s.text
        # Advance = -(6.0 + 7.0) pt from x=20 -> [7, 20] pt of 300 pt page.
        assert abs(s.x0 - 7.0 / 300.0) < 1e-9, s.x0
        assert abs(s.x1 - 20.0 / 300.0) < 1e-9, s.x1
        # PDF y spans [60 - 8.5, 60 + 2.0] -> top-down [0.38, 0.485].
        assert abs(s.y0 - 0.38) < 1e-9, s.y0
        assert abs(s.y1 - 0.485) < 1e-9, s.y1
        assert abs(s.font_size - 10.0) < 1e-9, s.font_size
        LIB.bp_free_text_spans(p, n.value)


TESTS.append(test_negative_font_size_advances_and_mirrors_box)


def extract_span_boxes(doc, page=0):
    """Spans with their normalized boxes, for checking placement against quads."""
    p = C.POINTER(TextSpan)()
    n = C.c_int(-7)
    rc = LIB.bp_extract_text(doc, page, C.byref(p), C.byref(n))
    out = {"rc": rc, "spans": []}
    if p:
        for i in range(n.value):
            s = p[i]
            out["spans"].append((bytes(s.text), s.x0, s.y0, s.x1, s.y1, s.font_size))
        LIB.bp_free_text_spans(p, n.value)
    return out


def expect_one_span(sp, text, x0, y0, x1, y1, fs=10.0):
    assert sp["rc"] == STATUS_OK and len(sp["spans"]) == 1, sp
    got_text, gx0, gy0, gx1, gy1, gfs = sp["spans"][0]
    assert got_text == text, (got_text, text)
    for got, want, name in ((gx0, x0, "x0"), (gy0, y0, "y0"),
                            (gx1, x1, "x1"), (gy1, y1, "y1"),
                            (gfs, fs, "font_size")):
        assert close_enough(got, want), (name, got, want, sp)


def test_negative_font_size_character_quads_match_spans():
    # Quads and spans share the signed cell model.  With -10 Tf the pen runs
    # left and the horizontal cell band is mirrored about the baseline rise,
    # for plain text, a rotated text matrix and a rotated page alike.
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A", 66: "B"}, widths={65: 600, 66: 700})
    res = make_res(pdf, font=font)

    # Pen 20 -> 14 -> 7 pt; PDF y 51.5..62 -> top-down .38...485.
    with opened(pdf.one_page("BT /F1 -10 Tf 1 0 0 1 20 60 Tm (AB) Tj ET",
                             res, w=300, h=100)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"AB", r
    assert len(r["quads"]) == 2
    check_text_mapping(r)
    xb0, xa0, xa1 = 7.0 / 300.0, 14.0 / 300.0, 20.0 / 300.0
    expect_quad(r["quads"][0], [(xa0, .38), (xa1, .38), (xa1, .485), (xa0, .485)],
                text=b"A", start=0, length=1, flags=0, cp_count=1, writing_mode=0)
    expect_quad(r["quads"][1], [(xb0, .38), (xa0, .38), (xa0, .485), (xb0, .485)],
                text=b"B", start=1, length=1)
    expect_one_span(sp, b"AB", xb0, .38, xa1, .485)

    # 90-degree CCW text matrix (x,y) -> PDF (100-y, 20+x) with -10 Tf:
    # local cell x [-6, 0], y [-8.5, 2] -> normalized corners below.
    with opened(pdf.one_page("BT /F1 -10 Tf 0 1 -1 0 100 20 Tm (A) Tj ET",
                             res, w=200, h=120)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"A", r
    expect_quad(r["quads"][0], [(.49, 106.0 / 120.0), (.49, 100.0 / 120.0),
                                (.5425, 100.0 / 120.0), (.5425, 106.0 / 120.0)],
                text=b"A", start=0, length=1, flags=0, cp_count=1, writing_mode=0)
    expect_one_span(sp, b"A", .49, 100.0 / 120.0, .5425, 106.0 / 120.0)

    # Same cell on a /Rotate 90 page: PDF x 14..20, y 51.5..62.
    with opened(pdf.one_page("BT /F1 -10 Tf 1 0 0 1 20 60 Tm (A) Tj ET",
                             res, w=200, h=100, rotate=90)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"A", r
    expect_quad(r["quads"][0], [(.62, .07), (.62, .10), (.515, .10), (.515, .07)],
                text=b"A", start=0, length=1, flags=0, cp_count=1, writing_mode=0)
    expect_one_span(sp, b"A", .515, .07, .62, .10)


TESTS.append(test_negative_font_size_character_quads_match_spans)


def test_signed_tfs_tz_and_tj_adjustments_share_pen_geometry():
    # "-10 Tf -100 Tz" advances toward +x (the product of two negatives)
    # while the cell band stays mirrored; TJ numbers move the pen and the
    # reported span box by the same Tz-scaled amount as the quad pen.
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A", 66: "B"}, widths={65: 600, 66: 700})
    res = make_res(pdf, font=font)
    with opened(pdf.one_page("BT /F1 -10 Tf -100 Tz 1 0 0 1 20 60 Tm [<41> 200 <42>] TJ ET",
                             res, w=200, h=100)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"AB", r
    # A: 6 pt from x=20; TJ 200 moves -2 pt to x=24; B: 7 pt to x=31.
    expect_quad(r["quads"][0], [(.10, .38), (.13, .38), (.13, .485), (.10, .485)],
                text=b"A", start=0, length=1, flags=0, cp_count=1, writing_mode=0)
    expect_quad(r["quads"][1], [(.12, .38), (.155, .38), (.155, .485), (.12, .485)],
                text=b"B", start=1, length=1)
    expect_one_span(sp, b"AB", .10, .38, .155, .485)

    # Positive control: 10 Tf 50 Tz, A 3 pt wide, TJ -300 moves +1.5 pt.
    with opened(pdf.one_page("BT /F1 10 Tf 50 Tz 1 0 0 1 20 60 Tm [<41> -300 <42>] TJ ET",
                             res, w=200, h=100)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"AB", r
    # A: PDF x 20..23; B: 24.5..28 -> normalized x .10...115 and .1225...14.
    expect_quad(r["quads"][0], [(.10, .315), (.115, .315), (.115, .42), (.10, .42)],
                text=b"A", start=0, length=1, flags=0, cp_count=1, writing_mode=0)
    expect_quad(r["quads"][1], [(.1225, .315), (.14, .315), (.14, .42), (.1225, .42)],
                text=b"B", start=1, length=1)
    # The negative TJ number also inserts a synthetic space in span text.
    expect_one_span(sp, b"A B", .10, .315, .14, .42)


TESTS.append(test_signed_tfs_tz_and_tj_adjustments_share_pen_geometry)


def test_negative_font_size_vertical_writing_and_rotation():
    # Vertical WMode 1 with -10 Tf: the default w1y = -1000 now advances +10
    # pt (upward), and the cell mirrors about the pen: the /DW2 origin sits
    # at pen + 8.8 pt and the cell spans PDF y [pen - 1.2, pen + 8.8].
    pdf = PdfBuilder()
    font = add_vertical_font(pdf, {1: "A"})
    res = make_res(pdf, font=font)
    with opened(pdf.one_page("BT /F1 -10 Tf 1 0 0 1 100 150 Tm <0001> Tj ET",
                             res, w=200, h=200)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"A", r
    # PDF x 95..105, y 148.8..158.8 -> x .475...525, y .206...256.
    expect_quad(r["quads"][0], [(.475, .206), (.525, .206), (.525, .256), (.475, .256)],
                text=b"A", start=0, length=1, flags=CHAR_VERTICAL, cp_count=1,
                writing_mode=1)
    expect_one_span(sp, b"A", .475, .206, .525, .256)

    # Same cell at PDF (50,80) on a /Rotate 90 page, 200x120.
    with opened(pdf.one_page("BT /F1 -10 Tf 1 0 0 1 50 80 Tm <0001> Tj ET",
                             res, w=200, h=120, rotate=90)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"A", r
    expect_quad(r["quads"][0], [(.74, .225), (.74, .275),
                                (1.0 - 41.2 / 120.0, .275), (1.0 - 41.2 / 120.0, .225)],
                text=b"A", start=0, length=1, flags=CHAR_VERTICAL, cp_count=1,
                writing_mode=1)
    expect_one_span(sp, b"A", 1.0 - 41.2 / 120.0, .225, .74, .275)

    # Tc = -15 cancels the +10 pt step to -5 (downward): the mirrored band
    # uses the +0.88 |fs| downward offset, PDF y 153.8..158.8.
    with opened(pdf.one_page("BT /F1 -10 Tf -15 Tc 1 0 0 1 100 150 Tm <0001> Tj ET",
                             res, w=200, h=200)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"A", r
    expect_quad(r["quads"][0], [(.475, .206), (.525, .206), (.525, .231), (.475, .231)],
                text=b"A", start=0, length=1, flags=CHAR_VERTICAL, cp_count=1,
                writing_mode=1)
    expect_one_span(sp, b"A", .475, .206, .525, .231)


TESTS.append(test_negative_font_size_vertical_writing_and_rotation)


def test_negative_font_size_actualtext_geometry_and_size():
    # /ActualText around text shown with -10 Tf reports font_size as +10 and
    # bounds the mirrored cells; the affine frame keeps the oriented corners.
    pdf = PdfBuilder()
    font = add_simple_font(pdf, {65: "A", 66: "B"}, widths={65: 600, 66: 700})
    res = make_res(pdf, font=font)
    with opened(pdf.one_page("/Span << /ActualText (X) >> BDC "
                             "BT /F1 -10 Tf 1 0 0 1 20 60 Tm (AB) Tj ET EMC",
                             res, w=300, h=100)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"X", r
    assert len(r["quads"]) == 1
    x0a, x1a = 7.0 / 300.0, 20.0 / 300.0
    expect_quad(r["quads"][0], [(x0a, .38), (x1a, .38), (x1a, .485), (x0a, .485)],
                text=b"X", start=0, length=1, flags=0, cp_count=1, writing_mode=0)
    expect_one_span(sp, b"X", x0a, .38, x1a, .485)

    with opened(pdf.one_page("/Span << /ActualText (X) >> BDC "
                             "BT /F1 -10 Tf 0 1 -1 0 100 20 Tm (A) Tj ET EMC",
                             res, w=200, h=120)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"X", r
    expect_quad(r["quads"][0], [(.49, 106.0 / 120.0), (.49, 100.0 / 120.0),
                                (.5425, 100.0 / 120.0), (.5425, 106.0 / 120.0)],
                text=b"X", start=0, length=1, flags=0, cp_count=1, writing_mode=0)
    expect_one_span(sp, b"X", .49, 100.0 / 120.0, .5425, 106.0 / 120.0)

    # No drawn glyph: the fallback half-em cell lies left of the pen under
    # -10 Tf, not right of it, and still reports the absolute size.
    with opened(pdf.one_page("BT /F1 -10 Tf 1 0 0 1 20 60 Tm "
                             "/Span << /ActualText (X) >> BDC EMC ET",
                             res, w=300, h=100)) as doc:
        r = extract_chars(doc)
        sp = extract_span_boxes(doc)
    assert r["rc"] == STATUS_OK and r["flags"] == 0 and r["text"] == b"X", r
    expect_quad(r["quads"][0], [(15.0 / 300.0, .38), (20.0 / 300.0, .38),
                                (20.0 / 300.0, .485), (15.0 / 300.0, .485)],
                text=b"X", start=0, length=1, flags=0, cp_count=1, writing_mode=0)
    expect_one_span(sp, b"X", 15.0 / 300.0, .38, 20.0 / 300.0, .485)


TESTS.append(test_negative_font_size_actualtext_geometry_and_size)


def main():
    load_library(sys.argv)
    failed = 0
    for fn in TESTS:
        try:
            fn()
            print(f"ok   {fn.__name__}")
        except Exception as exc:  # keep going so one failure does not hide others
            failed += 1
            print(f"FAIL {fn.__name__}: {type(exc).__name__}: {exc}")
    print(f"{len(TESTS) - failed}/{len(TESTS)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
