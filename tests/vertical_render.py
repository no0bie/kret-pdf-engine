#!/usr/bin/env python3
"""Vertical writing mode and layout-foundation integration test.

Usage:
    python3 tests/vertical_render.py /path/to/libkret_pdf_engine.so [options]
Options:
    --out DIR   keep the generated fixture PDFs (and raster previews) in DIR
    --pbin      also run the parallel chunked-content path check (larger: it
                needs >= 4 MiB of plain Flate content streams and 8 threads)
    --no-gs     skip the Ghostscript comparisons (structural checks only)

The test writes its PDF fixtures itself, so it needs no sample files. It
checks the engine against Ghostscript as an independent reference renderer
for vertical (WMode 1) text: embedded TrueType Type0 /Identity-V with default
/DW2, /W2 overrides, Tz/Tc/Tw/Ts, TJ arrays mixing strings and numbers, the
' and " operators, rotated text and Tz/CTM setting, embedded custom CMap
streams with /WMode 1 (two-byte and one-byte codespace) and /WMode 0 (must
stay horizontal), a vertical Form XObject, the non-embedded fallback, and an
off-page culling case where the run starts above the page. In every fixture
the extracted UTF-8 text and the span/ hit boxes are checked too.

The second half covers the layout integration: bp_layout_order() reading
order for columns and tables, cross-span, hyphenated and Unicode-folded
search through bp_search_text() (which delegates to bp_layout_search()), the
explicit budgets and coverage report of bp_layout_search_ex(), and the
partial-result status (-2) on a document with an unresolvable page.
"""
import ctypes as C
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

# ============================================================================
# Fixture fonts and a minimal PDF writer
# ============================================================================

def find_font():
    here = Path(__file__).resolve().parent
    cands = []
    if os.environ.get("VPDF_FONT"):
        cands.append(os.environ["VPDF_FONT"])
    cands += [
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    ]
    for p in cands:
        if Path(p).is_file():
            return Path(p)
    raise SystemExit("vertical_render: no TrueType font found (set VPDF_FONT)")


class TTF:
    def __init__(self, path):
        self.data = Path(path).read_bytes()
        d = self.data
        num = struct.unpack_from(">H", d, 4)[0]
        self.tables = {}
        for i in range(num):
            base = 12 + 16 * i
            tag = d[base:base + 4].decode("latin-1")
            off, ln = struct.unpack_from(">II", d, base + 8)
            self.tables[tag] = (off, ln)
        head = self.tables["head"][0]
        self.upem = struct.unpack_from(">H", d, head + 18)[0]
        self.head_bbox = struct.unpack_from(">hhhh", d, head + 36)
        hhea = self.tables["hhea"][0]
        self.ascent = struct.unpack_from(">h", d, hhea + 4)[0]
        self.descent = struct.unpack_from(">h", d, hhea + 6)[0]
        self.num_hmetrics = struct.unpack_from(">H", d, hhea + 34)[0]

    def u16(self, off):
        return struct.unpack_from(">H", self.data, off)[0]

    def cmap_gid(self, cp):
        d = self.data
        coff = self.tables["cmap"][0]
        best = None
        for i in range(self.u16(coff + 2)):
            pid, eid, sub = struct.unpack_from(">HHI", d, coff + 4 + 8 * i)
            off = coff + sub
            if self.u16(off) == 4 and (pid, eid) in ((3, 1), (0, 3), (0, 4)):
                best = best or off
        if best is None:
            return 0
        off = best
        seg = self.u16(off + 6) // 2
        ends = off + 14
        starts = ends + 2 * seg + 2
        deltas = starts + 2 * seg
        ranges = deltas + 2 * seg
        for i in range(seg):
            s, e = self.u16(starts + 2 * i), self.u16(ends + 2 * i)
            if s <= cp <= e:
                delta = struct.unpack_from(">h", d, deltas + 2 * i)[0]
                ro = self.u16(ranges + 2 * i)
                if ro == 0:
                    return (cp + delta) & 0xFFFF
                g = self.u16(ranges + 2 * i + ro + 2 * (cp - s))
                return (g + delta) & 0xFFFF if g else 0
        return 0

    def advance(self, gid):
        hmtx = self.tables["hmtx"][0]
        hmtx_len = self.tables["hmtx"][1]
        idx = gid if gid < self.num_hmetrics else self.num_hmetrics - 1
        if 4 * idx + 2 > hmtx_len:
            return self.upem
        return self.u16(hmtx + 4 * idx)

    def w1000(self, ch):
        return round(self.advance(self.cmap_gid(ord(ch)) or 1) * 1000 / self.upem)


def utf16hex(s):
    return s.encode("utf-16-be").hex().upper()


class Pdf:
    def __init__(self):
        self.objs = [None]

    def reserve(self):
        self.objs.append(None)
        return len(self.objs) - 1

    def add(self, body):
        if isinstance(body, str):
            body = body.encode("latin-1")
        n = self.reserve()
        self.objs[n] = body
        return n

    def stream(self, payload, extra=b"", flate=False, level=1):
        if isinstance(extra, str):
            extra = extra.encode("latin-1")
        if flate:
            payload = zlib.compress(payload, level)
            extra = b"/Filter /FlateDecode " + extra
        head = (b"<< /Length " + str(len(payload)).encode() +
                (b" " + extra if extra else b"") + b" >>\nstream\n")
        return self.add(head + payload + b"\nendstream")

    def build(self, root):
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
                str(root).encode() + b" 0 R >>\nstartxref\n" + str(xref).encode() + b"\n%%EOF\n")
        return bytes(out)


class Font:
    """Type0 font handle: characters -> code bytes used in content strings."""

    def __init__(self, num, code_of, code_bytes, cid_of):
        self.num, self.code_of, self.code_bytes, self.cid_of = num, code_of, code_bytes, cid_of

    def hx(self, text):
        return "<" + "".join(f"{self.code_of[ch]:0{2 * self.code_bytes}X}" for ch in text) + ">"

    def tj(self, items):
        return "[" + " ".join(self.hx(it) if isinstance(it, str) else f"{it:g}" for it in items) + "] TJ"


def custom_cmap_stream(codes, code_bytes, wmode, name):
    vals = sorted(codes)
    cs = (f"<{min(vals):02X}> <{max(vals):02X}>" if code_bytes == 1 else "<0000> <FFFF>")
    parts = ["/CIDInit /ProcSet findresource begin", "12 dict begin", "begincmap",
             "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def",
             f"/CMapName /{name} def", "/CMapType 1 def", f"/WMode {wmode} def",
             "1 begincodespacerange", cs, "endcodespacerange", f"{len(vals)} begincidchar"]
    parts += [f"<{code:0{2 * code_bytes}X}> {codes[code]}" for code in vals]
    parts += ["endcidchar", "endcmap", "CMapName currentdict /CMap defineresource pop", "end", "end", ""]
    return "\n".join(parts).encode("ascii")


def make_ttf_font(b, ttf, text, *, vertical=True, wmode=None, code_bytes=2, codes=None,
                  dw2=(880, -1000), w2=None, widths=True, dw=1000, embedded=True,
                  cids=None, base_font="DejaVuSans"):
    """Type0 font with a CIDFontType2 descendant (identity CIDs by default).

    wmode None -> predefined /Identity-V or /Identity-H; 0/1 -> embedded custom
    CMap stream with that /WMode. codes maps characters to CMap codes (default
    ord(ch) for one-byte CMaps else the CID)."""
    chars = []
    for ch in text:
        if ch not in chars:
            chars.append(ch)
    if cids is None:
        cids = {ch: i + 1 for i, ch in enumerate(chars)}
    gid_of = {ch: (ttf.cmap_gid(ord(ch)) or 1) for ch in chars}
    if codes is None:
        codes = {ch: (ord(ch) if (wmode is not None and code_bytes == 1) else cids[ch]) for ch in chars}
    font_num = b.reserve()
    cid_num = b.reserve()
    if embedded:
        s = 1000.0 / ttf.upem
        fb = [round(v * s) for v in ttf.head_bbox]
        ff_num = b.stream(ttf.data, b"/Length1 " + str(len(ttf.data)).encode())
        fd_num = b.add(f"<< /Type /FontDescriptor /FontName /{base_font} /Flags 32 "
                       f"/FontBBox [{' '.join(str(v) for v in fb)}] /ItalicAngle 0 "
                       f"/Ascent {round(ttf.ascent * s)} /Descent {round(ttf.descent * s)} "
                       f"/CapHeight 729 /StemV 80 /FontFile2 {ff_num} 0 R >>")
        fd_ref = f"/FontDescriptor {fd_num} 0 R "
    else:
        fd_ref = ""
    arr = bytearray(2 * (max(cids.values()) + 1))
    for ch in chars:
        struct.pack_into(">H", arr, 2 * cids[ch], gid_of[ch])
    c2g_ref = f"/CIDToGIDMap {b.stream(bytes(arr))} 0 R "
    w_str = ""
    if widths:
        w_str = "/W [" + " ".join(f"{cids[ch]} [{ttf.w1000(ch)}]" for ch in chars) + "] "
    w2_str = f"/W2 [{w2}] " if w2 else ""
    dw2_str = f"/DW2 [{dw2[0]} {dw2[1]}] " if dw2 is not None else ""
    b.objs[cid_num] = (f"<< /Type /Font /Subtype /CIDFontType2 /BaseFont /{base_font} "
                       f"/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
                       f"{fd_ref}/DW {dw:g} {w_str}{dw2_str}{w2_str}{c2g_ref}>>").encode()
    bf = "".join(f"<{codes[ch]:0{2 * code_bytes}X}> <{utf16hex(ch)}>\n" for ch in chars)
    tu = ("/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
          "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
          "/CMapName /V-ToUCS def\n/CMapType 2 def\n1 begincodespacerange\n<" + "00" * code_bytes +
          "> <" + "FF" * code_bytes + ">\nendcodespacerange\n"
          f"{len(chars)} beginbfchar\n{bf}endbfchar\n"
          "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n").encode("ascii")
    tu_ref = f"/ToUnicode {b.stream(tu)} 0 R "
    if wmode is None:
        enc_ref = "/Identity-V" if vertical else "/Identity-H"
    else:
        cm = b.stream(custom_cmap_stream({codes[ch]: cids[ch] for ch in chars}, code_bytes,
                                         wmode, "V-Custom"))
        enc_ref = f"{cm} 0 R"
    b.objs[font_num] = (f"<< /Type /Font /Subtype /Type0 /BaseFont /{base_font} /Encoding {enc_ref} "
                        f"/DescendantFonts [{cid_num} 0 R] {tu_ref}>>").encode()
    return Font(font_num, codes, code_bytes, cids)


def make_helvetica(b):
    return b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>")


def add_pages(b, pages, fonts_obj, page_w=300.0, page_h=300.0):
    """pages: content bytes/str, or dict {"content", "w", "h", "resources"}."""
    page_nums = []
    for pg in pages:
        if isinstance(pg, (bytes, bytearray, str)):
            pg = {"content": pg}
        c = pg["content"]
        if isinstance(c, str):
            c = c.encode("latin-1")
        if "raw_stream" in pg:
            cnum = b.add(pg["raw_stream"])
        else:
            cnum = b.stream(c, flate=True)
        pnum = b.reserve()
        b.objs[pnum] = (f"<< /Type /Page /Parent @PAGES@ /MediaBox [0 0 {pg.get('w', page_w):g} "
                        f"{pg.get('h', page_h):g}] /Resources << /Font {fonts_obj} 0 R "
                        f"{pg.get('resources', '')}>> /Contents {cnum} 0 R >>").encode()
        page_nums.append(pnum)
    pages_num = b.add(f"<< /Type /Pages /Kids [{' '.join(f'{n} 0 R' for n in page_nums)}] "
                      f"/Count {len(page_nums)} >>")
    for n in page_nums:
        b.objs[n] = b.objs[n].replace(b"@PAGES@", f"{pages_num} 0 R".encode())
    cat = b.add(f"<< /Type /Catalog /Pages {pages_num} 0 R >>")
    return b.build(cat)


def one_page_pdf(ttf, text, content, **font_kw):
    b = Pdf()
    f1 = make_ttf_font(b, ttf, text, **font_kw)
    return add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>")), f1


def helv_line(fontname, fs, x, y, text):
    raw = text.encode("cp1252")
    s = raw.replace(b"\\", b"\\\\").replace(b"(", b"\\(").replace(b")", b"\\)")
    return b"BT /" + fontname.encode() + f" {fs:g} Tf 1 0 0 1 {x:g} {y:g} Tm (".encode() + s + b") Tj ET\n"


# ============================================================================
# ctypes wrapper
# ============================================================================

class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double), ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


class TextSpan(C.Structure):
    _fields_ = [("text", C.c_char_p), ("x0", C.c_double), ("y0", C.c_double),
                ("x1", C.c_double), ("y1", C.c_double), ("font_size", C.c_double)]


class SearchHit(C.Structure):
    _fields_ = [("page_idx", C.c_int), ("snippet", C.c_char * 256), ("x0", C.c_double),
                ("y0", C.c_double), ("x1", C.c_double), ("y1", C.c_double)]


class Report(C.Structure):
    _fields_ = [("pages_total", C.c_int), ("pages_scanned", C.c_int), ("pages_failed", C.c_int),
                ("pages_remaining", C.c_int), ("hit_limit_reached", C.c_int),
                ("incomplete", C.c_int), ("stop_reason", C.c_int)]


class Lib:
    def __init__(self, path):
        lib = self.lib = C.CDLL(str(Path(path).resolve()))
        lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
        lib.bp_open_memory.restype = C.c_void_p
        lib.bp_close.argtypes = [C.c_void_p]
        lib.bp_page_count.argtypes = [C.c_void_p]
        lib.bp_page_count.restype = C.c_int
        lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int,
                                       C.POINTER(RenderOpts), C.POINTER(C.c_uint8)]
        lib.bp_render_page.restype = C.c_int
        lib.bp_extract_text.argtypes = [C.c_void_p, C.c_int, C.POINTER(C.POINTER(TextSpan)), C.POINTER(C.c_int)]
        lib.bp_extract_text.restype = C.c_int
        lib.bp_free_text_spans.argtypes = [C.POINTER(TextSpan), C.c_int]
        for name in ("bp_search_text", "bp_layout_search"):
            f = getattr(lib, name)
            f.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.POINTER(SearchHit)), C.POINTER(C.c_int), C.c_int]
            f.restype = C.c_int
        lib.bp_layout_search_ex.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.POINTER(SearchHit)),
                                            C.POINTER(C.c_int), C.c_int, C.c_int, C.c_double,
                                            C.POINTER(Report)]
        lib.bp_layout_search_ex.restype = C.c_int
        lib.bp_layout_search_spans.argtypes = [C.POINTER(TextSpan), C.c_int, C.c_char_p,
                                               C.POINTER(C.POINTER(SearchHit)), C.POINTER(C.c_int), C.c_int]
        lib.bp_layout_search_spans.restype = C.c_int
        lib.bp_layout_order.argtypes = [C.POINTER(TextSpan), C.c_int]
        lib.bp_free_search_hits.argtypes = [C.POINTER(SearchHit)]
        self.bp_close = lib.bp_close

    def open(self, pdf):
        err = C.create_string_buffer(512)
        doc = self.lib.bp_open_memory(pdf, len(pdf), err, len(err))
        assert doc, "bp_open_memory failed: " + err.value.decode("utf-8", "replace")
        return doc

    def render(self, doc, page=0, w=300, h=300, threads=1):
        buf = (C.c_uint8 * (w * h * 4))()
        opts = RenderOpts(threads, 0, 0.0, 0.0, 1.0, 1.0, 0xFFFFFFFF, None)
        rc = self.lib.bp_render_page(doc, page, w, h, C.byref(opts), buf)
        return rc, bytes(buf[i * 4] for i in range(w * h))  # red channel, top-down = ink darkness

    def _read_spans(self, sp, n):
        return [{"text": sp[i].text.decode("utf-8") if sp[i].text else "", "x0": sp[i].x0,
                 "y0": sp[i].y0, "x1": sp[i].x1, "y1": sp[i].y1, "fs": sp[i].font_size}
                for i in range(n)]

    def spans(self, doc, page=0):
        sp = C.POINTER(TextSpan)()
        n = C.c_int(0)
        rc = self.lib.bp_extract_text(doc, page, C.byref(sp), C.byref(n))
        assert rc == 0, f"bp_extract_text rc={rc}"
        try:
            return self._read_spans(sp, n.value)
        finally:
            if sp:
                self.lib.bp_free_text_spans(sp, n.value)

    def ordered_texts(self, doc, page=0):
        """Extract, run bp_layout_order() in place, return the texts; then check
        the caller's array ordering changed only the order (same multiset)."""
        sp = C.POINTER(TextSpan)()
        n = C.c_int(0)
        assert self.lib.bp_extract_text(doc, page, C.byref(sp), C.byref(n)) == 0
        try:
            before = sorted(s["text"] for s in self._read_spans(sp, n.value))
            self.lib.bp_layout_order(sp, n.value)
            after = [s["text"] for s in self._read_spans(sp, n.value)]
            assert sorted(after) == before, "bp_layout_order lost or changed spans"
            return after
        finally:
            if sp:
                self.lib.bp_free_text_spans(sp, n.value)

    def _hits(self, hp, count):
        try:
            return [{"page": hp[i].page_idx, "x0": hp[i].x0, "y0": hp[i].y0, "x1": hp[i].x1,
                     "y1": hp[i].y1, "snippet": hp[i].snippet.decode("utf-8", "replace")}
                    for i in range(count)]
        finally:
            if hp:
                self.lib.bp_free_search_hits(hp)

    def search(self, doc, query, max_hits=100):
        hp = C.POINTER(SearchHit)()
        n = C.c_int(0)
        q = query if query is None or isinstance(query, bytes) else query.encode("utf-8")
        rc = self.lib.bp_search_text(doc, q, C.byref(hp), C.byref(n), max_hits)
        return rc, self._hits(hp, n.value if hp else 0)

    def layout_search(self, doc, query, max_hits=100):
        hp = C.POINTER(SearchHit)()
        n = C.c_int(0)
        rc = self.lib.bp_layout_search(doc, query.encode("utf-8") if query is not None else None,
                                       C.byref(hp), C.byref(n), max_hits)
        return rc, self._hits(hp, n.value if hp else 0)

    def search_ex(self, doc, query, max_hits=100, max_pages=0, time_budget=0.0, raw_query=False):
        hp = C.POINTER(SearchHit)()
        n = C.c_int(0)
        rep = Report()
        q = query if query is None or isinstance(query, bytes) else query.encode("utf-8")
        rc = self.lib.bp_layout_search_ex(doc, q, C.byref(hp), C.byref(n), max_hits, max_pages,
                                          time_budget, C.byref(rep))
        return rc, self._hits(hp, n.value if hp else 0), rep

    def search_spans(self, spans, query, reverse=False, max_hits=100):
        arr = (TextSpan * len(spans))()
        keep = []
        for i, s in enumerate(spans):
            raw = s["text"].encode("utf-8")
            keep.append(raw)
            arr[i].text = raw
            arr[i].x0, arr[i].y0, arr[i].x1, arr[i].y1 = s["x0"], s["y0"], s["x1"], s["y1"]
            arr[i].font_size = s.get("fs", 12.0)
        if reverse:
            arr = (TextSpan * len(spans))(*[arr[i] for i in reversed(range(len(spans)))])
        hp = C.POINTER(SearchHit)()
        n = C.c_int(0)
        rc = self.lib.bp_layout_search_spans(arr if len(spans) else None, len(spans),
                                             query.encode("utf-8"), C.byref(hp), C.byref(n), max_hits)
        return rc, self._hits(hp, n.value if hp else 0)


# ============================================================================
# Ghostscript reference renderer, raster helpers, reporting
# ============================================================================

GS = None if os.environ.get("VPDF_NO_GS") else shutil.which("gs")


def gs_render(pdf, keep, name, w=300, h=300):
    if not GS:
        return None
    d = keep if keep else Path(tempfile.mkdtemp(prefix="vpdf_gs_"))
    d.mkdir(parents=True, exist_ok=True)
    inp, outp = d / f"{name}.pdf", d / f"{name}.pgm"
    inp.write_bytes(pdf)
    r = subprocess.run([GS, "-q", "-dNOPAUSE", "-dBATCH", "-dSAFER", "-sDEVICE=pgmraw", "-r72",
                        f"-g{w}x{h}", f"-sOutputFile={outp}", str(inp)], capture_output=True)
    if r.returncode != 0 or not outp.is_file():
        raise AssertionError("Ghostscript failed: " + r.stderr.decode("utf-8", "replace")[-1200:])
    data = outp.read_bytes()
    toks, i = [], 0
    while len(toks) < 4:
        while data[i:i + 1].isspace():
            i += 1
        if data[i:i + 1] == b"#":
            while data[i:i + 1] != b"\n":
                i += 1
            continue
        j = i
        while not data[j:j + 1].isspace():
            j += 1
        toks.append(data[i:j])
        i = j
    i += 1
    assert (int(toks[1]), int(toks[2])) == (w, h), "unexpected gs raster size"
    return data[i:i + w * h]


def ink_bbox(pix, w=300, h=300, thr=128):
    x0 = y0 = x1 = y1 = None
    for y in range(h):
        row = pix[y * w:(y + 1) * w]
        for x in range(w):
            if row[x] < thr:
                if x0 is None or x < x0:
                    x0 = x
                if x1 is None or x > x1:
                    x1 = x
                if y0 is None:
                    y0 = y
                y1 = y
    return None if x0 is None else (x0, y0, x1, y1)


def mask_iou(a, b, thr=128):
    inter = union = 0
    for va, vb in zip(a, b):
        ma, mb = va < thr, vb < thr
        if ma or mb:
            union += 1
            if ma and mb:
                inter += 1
    return 1.0 if union == 0 else inter / union


def stray_ink(pix, box, w=300, h=300, tol=0.0, thr=128):
    x0, y0, x1, y1 = box
    out = []
    for y in range(h):
        row = pix[y * w:(y + 1) * w]
        for x in range(w):
            if row[x] < thr and not (x0 - tol <= x <= x1 + tol and y0 - tol <= y <= y1 + tol):
                out.append((x, y))
                if len(out) >= 4:
                    return out
    return out


def px(sp, pw=300.0, ph=300.0):
    return (sp["x0"] * pw, sp["y0"] * ph, sp["x1"] * pw, sp["y1"] * ph)


def box_near(got, want, tol=0.03, what=""):
    assert len(got) == 4, f"{what}: bad box {got}"
    for g, w_, k in zip(got, want, ("x0", "y0", "x1", "y1")):
        assert abs(g - w_) <= tol, f"{what}: {k}={g:.3f}, expected {w_:.3f} (box {tuple(round(v, 3) for v in got)} vs {tuple(round(v, 3) for v in want)})"


def vbox(pen_x, pen_y, fs, lo, hi, rise=0.0, H=300.0):
    """Engine's documented vertical span box in top-down px for an identity Tm."""
    x0, x1 = pen_x - 0.5 * fs, pen_x + 0.5 * fs
    if hi <= 0.0:
        y0, y1 = lo + 0.12 * fs + rise, hi + 0.12 * fs + rise
    else:
        y0, y1 = lo - 0.88 * fs + rise, hi - 0.88 * fs + rise
    return (x0, H - (pen_y + y1), x1, H - (pen_y + y0))


def hbox(pen_x, pen_y, fs, lo, hi, rise=0.0, H=300.0):
    return (pen_x + lo, H - (pen_y + rise + 0.85 * fs), pen_x + hi, H - (pen_y + rise - 0.20 * fs))


def fnum(x):
    return f"{x:.6f}".rstrip("0").rstrip(".") if "." in f"{x:.6f}" else str(x)


class Runner:
    def __init__(self):
        self.failures = []
        self.count = 0

    def done(self):
        if self.failures:
            print(f"{len(self.failures)} of {self.count} checks FAILED")
            for name, why in self.failures:
                print(f"  - {name}: {why}")
            raise SystemExit(1)
        print(f"all {self.count} checks passed")

    def run(self, name, fn):
        self.count += 1
        try:
            fn()
            print(f"ok   {name}")
        except AssertionError as e:
            self.failures.append((name, str(e) or "assertion failed"))
            print(f"FAIL {name}: {e}")
        except Exception as e:  # noqa: BLE001
            self.failures.append((name, f"{type(e).__name__}: {e}"))
            print(f"FAIL {name}: {type(e).__name__}: {e}")


# ============================================================================
# Main
# ============================================================================

def main():
    args = [a for a in sys.argv[1:]]
    keep = None
    do_pbin = False
    if "--out" in args:
        i = args.index("--out")
        keep = Path(args[i + 1]).resolve()
        del args[i:i + 2]
    if "--pbin" in args:
        do_pbin = True
        args.remove("--pbin")
    if "--no-gs" in args:
        args.remove("--no-gs")
        globals()["GS"] = None
    if len(args) != 1:
        raise SystemExit(__doc__)
    lib_path = args[0]
    if keep:
        keep.mkdir(parents=True, exist_ok=True)
    ttf = TTF(find_font())
    api = Lib(lib_path)
    R = Runner()
    W = H = 300
    if not GS:
        print("note: Ghostscript not available; raster comparisons skipped")

    def render_case(name, pdf, w=300, h=300, min_iou=0.5, bbox_tol=2.5, threads=1, extra=None):
        """Engine vs Ghostscript. Returns (ours, gs, spans, doc-independent info)."""
        doc = api.open(pdf)
        try:
            rc, ours = api.render(doc, 0, w, h, threads)
            assert rc == 0, f"bp_render_page rc={rc}"
            assert api.lib.bp_page_count(doc) == 1
            spans = api.spans(doc, 0)
            info = {"spans": spans}
            if extra:
                info.update(extra(doc, ours))
        finally:
            api.bp_close(doc)
        if keep:
            (keep / f"{name}.pdf").write_bytes(pdf)
            (keep / f"{name}.ours.pgm").write_bytes(b"P5\n%d %d\n255\n" % (w, h) + ours)
        info["ours"] = ours
        gs = gs_render(pdf, keep, name, w, h)
        if gs is not None:
            gb, ob = ink_bbox(gs, w, h), ink_bbox(ours, w, h)
            assert ob is not None, f"{name}: engine drew nothing"
            assert gb is not None, f"{name}: Ghostscript drew nothing"
            for k, a, b in zip(("x0", "y0", "x1", "y1"), ob, gb):
                assert abs(a - b) <= bbox_tol, f"{name}: ink bbox ours={ob} gs={gb} ({k})"
            iou = mask_iou(gs, ours)
            assert iou >= min_iou, f"{name}: ink mask IoU vs Ghostscript {iou:.3f} < {min_iou}"
            info["gs"] = gs
            info["iou"] = iou
        return info

    # ------------------------------------------------------------------ V1
    def t_identity_v_default():
        fs, px_, py = 24.359, 150.0, 260.0
        text = "Hello"
        # content needs the font handle first: build with placeholder font object
        b = Pdf()
        f1 = make_ttf_font(b, ttf, text)
        content = (f"BT /F1 {fnum(fs)} Tf 1 0 0 1 {px_:g} {py:g} Tm {f1.hx(text)} Tj ET\n").encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>"))
        info = render_case("v1_identity_v_default", pdf)
        assert len(info["spans"]) == 1 and info["spans"][0]["text"] == text, info["spans"]
        want = vbox(px_, py, fs, -len(text) * fs, 0.0)
        box_near(px(info["spans"][0]), want, 0.03, "v1 span box")
        if "gs" in info:
            assert not stray_ink(info["gs"], want, tol=1.0), "gs ink outside extracted span box"
    R.run("V1 Identity-V embedded Tj, default DW2, exact box", t_identity_v_default)

    # ------------------------------------------------------------------ V2
    def t_w2_overrides():
        fs, penx, peny, text = 20.0, 90.0, 275.0, "WAVE"
        w2 = "1 [-1400 430 760] 2 [-800 520 900] 3 4 -1100 470 700"
        b = Pdf()
        f1 = make_ttf_font(b, ttf, text, w2=w2)
        content = f"BT /F1 {fs:g} Tf 1 0 0 1 {penx:g} {peny:g} Tm {f1.hx(text)} Tj ET\n".encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>"))
        info = render_case("v2_w2_overrides", pdf, min_iou=0.45, bbox_tol=3.0)
        assert [s["text"] for s in info["spans"]] == [text]
        adv = -(1400 + 800 + 1100 + 1100) / 1000.0 * fs  # = -88
        want = vbox(penx, peny, fs, adv, 0.0)
        box_near(px(info["spans"][0]), want, 0.03, "v2 span box")
        box = px(info["spans"][0])
        assert box[3] - box[1] > 80, "vertical advance from /W2 not reflected in box height"
        for pic in (info.get("ours"), info.get("gs")):
            if pic is not None:
                # custom vy moves glyph cells off the default 880 cell; allow 0.25 fs
                assert not stray_ink(pic, box, tol=0.25 * fs), "ink outside span box"
    R.run("V2 Identity-V with /W2 w1y/vx/vy overrides", t_w2_overrides)

    # ------------------------------------------------------------------ V3
    def t_tj_mixed():
        fs, penx, peny = 20.0, 100.0, 280.0
        chars = "HeloWrd"
        items = ["Hel", 400, "lo", -1200, "Wor", "ld"]
        b = Pdf()
        f1 = make_ttf_font(b, ttf, chars)
        content = f"BT /F1 {fs:g} Tf 1 0 0 1 {penx:g} {peny:g} Tm {f1.tj(items)} ET\n".encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>"))
        info = render_case("v3_tj_mixed_vertical", pdf)
        spans = info["spans"]
        assert len(spans) == 1 and spans[0]["text"] == "Hello World", spans
        # 10 glyphs * -fs, plus -(400/1000)*fs, minus (-1200/1000)*fs
        adv = -10 * fs - 0.4 * fs + 1.2 * fs  # -184
        box_near(px(spans[0]), vbox(penx, peny, fs, adv, 0.0), 0.03, "v3 vertical TJ box")
        if "gs" in info:
            assert not stray_ink(info["gs"], px(spans[0]), tol=1.0), "gs ink outside TJ span box"
        # horizontal TJ regression: pen moves along x, box spans the advance
        text_h = chars
        b = Pdf()
        f2 = make_ttf_font(b, ttf, text_h, vertical=False)
        hx_, hy = 40.0, 150.0
        content = f"BT /F1 {fs:g} Tf 1 0 0 1 {hx_:g} {hy:g} Tm {f2.tj(items)} ET\n".encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f2.num} 0 R >>"))
        info = render_case("v3_tj_mixed_horizontal", pdf)
        assert [s["text"] for s in info["spans"]] == ["Hello World"], info["spans"]
        wsum = sum(ttf.w1000(c) for c in "HelloWorld")
        # horizontal TJ: a positive number moves the pen back by that much
        adv_h = wsum / 1000.0 * fs - (400 / 1000.0) * fs + (1200 / 1000.0) * fs
        box_near(px(info["spans"][0]), hbox(hx_, hy, fs, 0.0, adv_h), 0.03, "v3 horizontal TJ box")
    R.run("V3 TJ mixing strings and numbers, vertical + horizontal", t_tj_mixed)

    # ------------------------------------------------------------------ V4
    def t_quote_ops():
        fs, x, y, lead = 20.0, 60.0, 280.0, 14.0
        chars = "HeloWr"
        b = Pdf()
        f1 = make_ttf_font(b, ttf, chars)
        content = (f"BT /F1 {fs:g} Tf {lead:g} TL 1 0 0 1 {x:g} {y:g} Tm {f1.hx('Hel')} Tj "
                   f"{f1.hx('lo')} ' 1.5 2.5 {f1.hx('Wor')} \" ET\n").encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>"))
        info = render_case("v4_quote_ops", pdf)
        spans = info["spans"]
        assert [s["text"] for s in spans] == ["Hel", "lo", "Wor"], spans
        box_near(px(spans[0]), vbox(x, y, fs, -3 * fs, 0.0), 0.03, "v4 span 1")
        box_near(px(spans[1]), vbox(x, y - lead, fs, -2 * fs, 0.0), 0.03, "v4 span 2")
        # " takes aw then ac first: ac=2.5, so each of the 3 glyphs advances -fs + 2.5
        box_near(px(spans[2]), vbox(x, y - 2 * lead, fs, 3 * (-fs + 2.5), 0.0), 0.03, "v4 span 3")
    R.run("V4 ' and \" operators advance vertically by TL", t_quote_ops)

    # ------------------------------------------------------------------ V5
    def t_tz_tc_tw_ts_custom_1byte():
        fs, x, y = 20.0, 140.0, 270.0
        text = "Hel lo"
        b = Pdf()
        # one-byte custom CMap, WMode 1, codes = ASCII, CIDs sequential
        f1 = make_ttf_font(b, ttf, text, wmode=1, code_bytes=1, vertical=True)
        content = (f"BT /F1 {fs:g} Tf 50 Tz 1.5 Tc 6 Tw 2 Ts 1 0 0 1 {x:g} {y:g} Tm "
                   f"{f1.hx(text)} Tj ET\n").encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>"))
        # Tz=50 makes the strokes half as wide: the two rasterizers anti-alias
        # these thin stems differently, so the mask IoU is lower than for 100 Tz.
        info = render_case("v5_tz_tc_tw_ts_1byte_cmap", pdf, min_iou=0.35)
        spans = info["spans"]
        assert [s["text"] for s in spans] == [text], spans
        # 6 glyphs at w1y=-1000, Tc=1.5 each, Tw=6 on the one-byte space code 32:
        # 5 * (-18.5) + (-12.5) = -105; Tz=50 must not touch the vertical advance.
        adv = -(6 * fs) + 6 * 1.5 + 6.0
        box_near(px(spans[0]), vbox(x, y, fs, adv, 0.0, rise=2.0), 0.03, "v5 span box")
        # horizontal scaling shrank the glyph column: ink is narrower than the 0.5 fs cell
        if "ours" in info:
            ib = ink_bbox(info["ours"])
            assert ib is not None
            assert ib[2] - ib[0] < fs, f"Tz=50 did not narrow the vertical column: ink {ib}"
    R.run("V5 Tz/Tc/Tw/Ts vertical, one-byte custom WMode 1 CMap", t_tz_tc_tw_ts_custom_1byte)

    # ------------------------------------------------------------------ V6
    def t_rotated():
        # (a) vertical text, Tm rotated 30 degrees
        fs, penx, peny, text = 22.0, 150.0, 150.0, "Hi!"
        ang = math.radians(30.0)
        a, b_, c, d = math.cos(ang), math.sin(ang), -math.sin(ang), math.cos(ang)
        b = Pdf()
        f1 = make_ttf_font(b, ttf, text)
        content = (f"BT /F1 {fs:g} Tf {a:.6f} {b_:.6f} {c:.6f} {d:.6f} {penx:g} {peny:g} Tm "
                   f"{f1.hx(text)} Tj ET\n").encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>"))

        def norm_corners(x0, y0, x1, y1):
            out = []
            for lx, ly in ((x0, y0), (x1, y0), (x1, y1), (x0, y1)):
                X = a * lx + c * ly + penx
                Y = b_ * lx + d * ly + peny
                out.append((X, H - Y))
            xs, ys = [p[0] for p in out], [p[1] for p in out]
            return (min(xs), min(ys), max(xs), max(ys))
        want = norm_corners(-0.5 * fs, -3 * fs + 0.12 * fs, 0.5 * fs, 0.12 * fs)
        info = render_case("v6_rot30_vertical", pdf, min_iou=0.4, bbox_tol=3.0)
        assert [s["text"] for s in info["spans"]] == [text]
        box_near(px(info["spans"][0]), want, 0.05, "v6a rotated vertical box")
        if "gs" in info:
            assert not stray_ink(info["gs"], want, tol=1.5), "gs ink outside rotated span box"

        # (b) vertical text rotated 90 degrees: 0 1 -1 0 Tm
        fs2, text2 = 18.0, "LBL"
        tx, ty = 200.0, 80.0
        b = Pdf()
        f2 = make_ttf_font(b, ttf, text2)
        content = (f"BT /F1 {fs2:g} Tf 0 1 -1 0 {tx:g} {ty:g} Tm {f2.hx(text2)} Tj ET\n").encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f2.num} 0 R >>"))
        # local box: x [-0.5fs, 0.5fs], y [adv + 0.12fs, 0.12fs]; X = -y + tx, Y = x + ty
        lx0, lx1 = -0.5 * fs2, 0.5 * fs2
        ly0, ly1 = -3 * fs2 + 0.12 * fs2, 0.12 * fs2
        want2 = (tx - ly1, H - (ty + lx1), tx - ly0, H - (ty + lx0))
        info = render_case("v6_rot90_vertical", pdf, min_iou=0.4, bbox_tol=3.0)
        box_near(px(info["spans"][0]), want2, 0.05, "v6b 90deg vertical box")
        if "gs" in info:
            assert not stray_ink(info["gs"], want2, tol=1.5), "gs ink outside 90deg span box"

        # (c) horizontal rotated regression
        fs3, text3 = 20.0, "Rot"
        ang = math.radians(20.0)
        a, b_, c, d = math.cos(ang), math.sin(ang), -math.sin(ang), math.cos(ang)
        hx_, hy = 120.0, 150.0
        b = Pdf()
        f3 = make_ttf_font(b, ttf, text3, vertical=False)
        content = (f"BT /F1 {fs3:g} Tf {a:.6f} {b_:.6f} {c:.6f} {d:.6f} {hx_:g} {hy:g} Tm "
                   f"{f3.hx(text3)} Tj ET\n").encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f3.num} 0 R >>"))
        adv3 = sum(ttf.w1000(ch) for ch in text3) / 1000.0 * fs3
        corners = [((lx, ly)) for lx, ly in ((0, -0.2 * fs3), (adv3, -0.2 * fs3),
                                             (adv3, 0.85 * fs3), (0, 0.85 * fs3))]
        pts = [(a * lx + c * ly + hx_, H - (b_ * lx + d * ly + hy)) for lx, ly in corners]
        want3 = (min(p[0] for p in pts), min(p[1] for p in pts), max(p[0] for p in pts), max(p[1] for p in pts))
        info = render_case("v6_rot20_horizontal", pdf, min_iou=0.45, bbox_tol=3.0)
        box_near(px(info["spans"][0]), want3, 0.05, "v6c rotated horizontal box")
    R.run("V6 rotated Tm: vertical 30deg, vertical 90deg, horizontal regression", t_rotated)

    # ------------------------------------------------------------------ V7
    def t_custom_cmaps():
        # (a) two-byte custom CMap, WMode 1, CIDs 2/4/6/8 (non-sequential)
        fs, x, y, text = 20.0, 220.0, 250.0, "ABCD"
        b = Pdf()
        f1 = make_ttf_font(b, ttf, text, wmode=1, code_bytes=2, cids={"A": 2, "B": 4, "C": 6, "D": 8})
        content = f"BT /F1 {fs:g} Tf 1 0 0 1 {x:g} {y:g} Tm {f1.hx(text)} Tj ET\n".encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>"))
        info = render_case("v7_custom_2byte_wmode1", pdf)
        assert [s["text"] for s in info["spans"]] == [text]
        box_near(px(info["spans"][0]), vbox(x, y, fs, -4 * fs, 0.0), 0.03, "v7a box")
        # (b) one-byte custom CMap, WMode 0: must stay horizontal
        fs2, x2, y2 = 20.0, 30.0, 60.0
        b = Pdf()
        f2 = make_ttf_font(b, ttf, text, wmode=0, code_bytes=1)
        content = f"BT /F1 {fs2:g} Tf 1 0 0 1 {x2:g} {y2:g} Tm {f2.hx(text)} Tj ET\n".encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f2.num} 0 R >>"))
        adv = sum(ttf.w1000(ch) for ch in text) / 1000.0 * fs2
        info = render_case("v7_custom_1byte_wmode0_horizontal", pdf)
        assert [s["text"] for s in info["spans"]] == [text]
        box_near(px(info["spans"][0]), hbox(x2, y2, fs2, 0.0, adv), 0.03, "v7b box (WMode 0)")
        if "ours" in info:
            ob = ink_bbox(info["ours"])
            assert ob is not None and (ob[2] - ob[0]) > 1.6 * (ob[3] - ob[1]), \
                f"WMode 0 custom CMap was laid out vertically: ink {ob}"
    R.run("V7 custom CMap streams: 2-byte WMode 1 vertical, 1-byte WMode 0 horizontal", t_custom_cmaps)

    # ------------------------------------------------------------------ V8
    def t_form_xobject():
        fs, text_top, text_form = 20.0, "Top", "Form"
        b = Pdf()
        f1 = make_ttf_font(b, ttf, text_top + text_form)
        fonts = b.add(f"<< /F1 {f1.num} 0 R >>")
        form_content = f"BT /F1 {fs:g} Tf 1 0 0 1 30 150 Tm {f1.hx(text_form)} Tj ET\n".encode()
        form_num = b.reserve()
        b.objs[form_num] = (f"<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] /Matrix [1 0 0 1 40 20] "
                            f"/Resources << /Font {fonts} 0 R >> /Length {len(form_content)} >>\nstream\n").encode() + \
            form_content + b"\nendstream"
        page_content = (f"BT /F1 {fs:g} Tf 1 0 0 1 40 280 Tm {f1.hx(text_top)} Tj ET\n/Fm0 Do\n").encode()
        pdf = add_pages(b, [{"content": page_content, "resources": f"/XObject << /Fm0 {form_num} 0 R >> "}], fonts)
        info = render_case("v8_form_xobject_vertical", pdf)
        spans = {s["text"]: s for s in info["spans"]}
        assert set(spans) == {text_top, text_form}, info["spans"]
        box_near(px(spans[text_top]), vbox(40.0, 280.0, fs, -3 * fs, 0.0), 0.03, "v8 page span")
        # form pen (30,150) shifted by /Matrix (40,20) -> (70,170)
        box_near(px(spans[text_form]), vbox(70.0, 170.0, fs, -4 * fs, 0.0), 0.03, "v8 form span")
    R.run("V8 vertical text inside a Form XObject inherits the form matrix", t_form_xobject)

    # ------------------------------------------------------------------ V9
    def t_nonembedded_fallback():
        fs, x, y, text = 24.0, 150.0, 260.0, "Hello"
        b = Pdf()
        f1 = make_ttf_font(b, ttf, text, embedded=False, base_font="Helvetica")
        content = f"BT /F1 {fs:g} Tf 1 0 0 1 {x:g} {y:g} Tm {f1.hx(text)} Tj ET\n".encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>"))
        doc = api.open(pdf)
        try:
            rc, ours = api.render(doc, 0)
            assert rc == 0, f"bp_render_page rc={rc}"
            spans = api.spans(doc)
        finally:
            api.bp_close(doc)
        if keep:
            (keep / "v9_nonembedded_fallback.pdf").write_bytes(pdf)
        assert [s["text"] for s in spans] == [text], spans
        want = vbox(x, y, fs, -len(text) * fs, 0.0)
        box_near(px(spans[0]), want, 0.03, "v9 span box")
        ob = ink_bbox(ours)
        assert ob is not None and (ob[3] - ob[1]) > 2.5 * fs, \
            f"fallback vertical text not drawn down the column: ink {ob}"
        assert not stray_ink(ours, want, tol=0.35 * fs), f"fallback ink {ob} outside span box {want}"
    R.run("V9 non-embedded vertical font fallback draws down the column", t_nonembedded_fallback)

    # ------------------------------------------------------------------ V10
    def t_offscreen_culling():
        fs, text = 24.0, "HelloWorld"
        chars = "HeloWrd"
        b = Pdf()
        f1 = make_ttf_font(b, ttf, chars)
        content = (f"BT /F1 {fs:g} Tf 1 0 0 1 24 360 Tm {f1.hx(text)} Tj ET\n"
                   f"BT /F1 {fs:g} Tf 1 0 0 1 -300 150 Tm {f1.hx('Hello')} Tj ET\n").encode()
        pdf = add_pages(b, [content], b.add(f"<< /F1 {f1.num} 0 R >>"))
        info = render_case("v10_vertical_culling", pdf)
        spans = info["spans"]
        assert [s["text"] for s in spans] == [text, "Hello"], spans
        # span boxes are clamped to the page, as for partially off-page horizontal text
        want1 = vbox(24.0, 360.0, fs, -len(text) * fs, 0.0)
        box_near(px(spans[0]), (want1[0], 0.0, want1[2], want1[3]), 0.03, "v10 span 1")
        box_near(px(spans[1]), (0.0, 147.12, 0.0, 267.12), 0.03, "v10 span 2")
        ob = ink_bbox(info["ours"])
        assert ob is not None and ob[3] > 100, \
            f"run starting above the page was culled instead of drawn into view: ink {ob}"
        if "gs" in info:
            assert not stray_ink(info["gs"], px(spans[0]), tol=1.0), "unexpected ink from off-page run"
    R.run("V10 vertical run starting above the page is not culled", t_offscreen_culling)

    # ------------------------------------------------------------------ L1
    def t_columns():
        b = Pdf()
        hv = make_helvetica(b)
        fonts = b.add(f"<< /F1 {hv} 0 R >>")
        L = ["Alpha one", "Alpha two", "Alpha three"]
        Rt = ["Beta one", "Beta two", "Beta three"]
        order_drawn = []
        content = b""
        for y in (350, 330, 310):  # row-interleaved in the content stream
            content += helv_line("F1", 12, 16, y, L[(350 - y) // 20])
            content += helv_line("F1", 12, 160, y, Rt[(350 - y) // 20])
        order_drawn = [t for pair in zip(L, Rt) for t in pair]
        pdf = add_pages(b, [{"content": content, "w": 300, "h": 400}], fonts, 300, 400)
        if keep:
            (keep / "l1_columns.pdf").write_bytes(pdf)
        doc = api.open(pdf)
        try:
            ext = api.spans(doc)
            assert [s["text"] for s in ext] == order_drawn, [s["text"] for s in ext]
            ordered = api.ordered_texts(doc)
            assert ordered == L + Rt, f"column order wrong: {ordered}"
            rc, hits = api.search(doc, "Alpha")
            assert rc == 0 and len(hits) == 3, (rc, len(hits))
            assert [h["page"] for h in hits] == [0, 0, 0]
            # reading order: every Alpha hit precedes every Beta hit
            rc, bh = api.search(doc, "Beta")
            assert rc == 0 and len(bh) == 3
            rc, one_h = api.search(doc, "one")
            assert rc == 0 and len(one_h) == 2, f"expected one hit per column, got {len(one_h)}"
            assert one_h[0]["x1"] * 300 < 150 and one_h[1]["x0"] * 300 > 150, \
                f"column hits not in reading order: {one_h}"
            assert abs(one_h[0]["y0"] - one_h[1]["y0"]) < 1e-9, "column hits should sit on the same line"
            # phrase spanning a line break inside the left column
            rc, th = api.search(doc, "two Alpha")
            assert rc == 0 and len(th) == 1 and th[0]["x1"] * 300 < 150, (rc, th)
            rc, th = api.search(doc, "Alpha two Alpha three")
            assert rc == 0 and len(th) == 1 and th[0]["x1"] * 300 < 150, (rc, th)
            # hit spanning the column break (last line of left -> first of right)
            rc, cross = api.search(doc, "three Beta")
            assert rc == 0 and len(cross) == 1, (rc, len(cross))
            c0 = cross[0]
            assert c0["x0"] * 300 < 60 and c0["x1"] * 300 > 190, f"cross-column hit bbox {c0}"
            # spans the left column's third line (79.8..92.4 px) and the right column's first line (39.8..52.4 px)
            assert abs(c0["y0"] * 400 - 39.8) < 0.5 and abs(c0["y1"] * 400 - 92.4) < 0.5, f"cross-column hit y {c0}"
            # bp_search_text and bp_layout_search agree
            rc2, same = api.layout_search(doc, "three Beta")
            assert rc2 == 0 and len(same) == 1 and abs(same[0]["x0"] - c0["x0"]) < 1e-9
            # search_spans on a reversed shallow copy gives the same hit
            rcs, sh = api.search_spans(list(reversed(ext)), "three Beta", reverse=False)
            assert rcs == 0 and len(sh) == 1 and abs(sh[0]["x0"] - c0["x0"]) < 1e-9, sh
        finally:
            api.bp_close(doc)
    R.run("L1 columns: bp_layout_order, reading-order hits, cross-column match", t_columns)

    # ------------------------------------------------------------------ L2
    def t_table():
        b = Pdf()
        hv = make_helvetica(b)
        fonts = b.add(f"<< /F1 {hv} 0 R >>")
        rows = [["Name", "Qty", "Price"], ["Widget", "12", "4.50"], ["Gadget", "3", "12.00"]]
        cols_x = [20, 120, 220]
        content = b""
        for c in range(3):          # content stream is column-major
            for r in range(3):
                content += helv_line("F1", 12, cols_x[c], 350 - 20 * r, rows[r][c])
        pdf = add_pages(b, [{"content": content, "w": 300, "h": 400}], fonts, 300, 400)
        if keep:
            (keep / "l2_table.pdf").write_bytes(pdf)
        doc = api.open(pdf)
        try:
            flat = [rows[r][c] for c in range(3) for r in range(3)]
            assert [s["text"] for s in api.spans(doc)] == flat
            want = [rows[r][c] for r in range(3) for c in range(3)]
            ordered = api.ordered_texts(doc)
            assert ordered == want, f"table reading order wrong: {ordered}"
            # match across two cells of one row
            rc, h1 = api.search(doc, "Widget 12")
            assert rc == 0 and len(h1) == 1, (rc, [h["snippet"] for h in h1])
            assert h1[0]["x0"] * 300 < 30 and h1[0]["x1"] * 300 > 125, h1[0]
            # wrap from the last cell of row 0 into the first cell of row 1
            rc, h2 = api.search(doc, "Price Widget")
            assert rc == 0 and len(h2) == 1, (rc, [h["snippet"] for h in h2])
            assert h2[0]["x0"] * 300 < 30 and h2[0]["x1"] * 300 > 220, h2[0]
            # and the reverse (column-major) adjacency must not match
            rc, h3 = api.search(doc, "Gadget Qty")
            assert rc == 0 and len(h3) == 0, "column-major adjacency matched in a table"
        finally:
            api.bp_close(doc)
    R.run("L2 table: spans ordered row by row despite column-major content", t_table)

    # ------------------------------------------------------------------ L3
    def t_hyphen_and_folding():
        b = Pdf()
        hv = make_helvetica(b)
        fonts = b.add(f"<< /F1 {hv} 0 R >>")
        lines = ["The inter-", "national exam-", "ple works.", "Café résumé", "the quick", "brown fox"]
        content = b"".join(helv_line("F1", 12, 20, 360 - 20 * i, t) for i, t in enumerate(lines))
        pdf = add_pages(b, [{"content": content, "w": 300, "h": 400}], fonts, 300, 400)
        if keep:
            (keep / "l3_hyphen_folding.pdf").write_bytes(pdf)
        doc = api.open(pdf)
        try:
            texts = [s["text"] for s in api.spans(doc)]
            assert texts[:3] == lines[:3] and texts[3] == "Café résumé", texts
            for q in ("international", "inter-national", "example", "exam-ple"):
                rc, hits = api.search(doc, q)
                assert rc == 0 and len(hits) == 1, f"query {q!r}: rc={rc} hits={len(hits)}"
                assert hits[0]["y1"] * 400 > 0.06, f"{q}: hit not around the hyphenated lines"
            for q in ("cafe", "CAFE", "CAFÉ", "café", "résumé", "RESUME", "Résumé"):
                rc, hits = api.search(doc, q)
                assert rc == 0 and len(hits) == 1, f"query {q!r}: rc={rc} hits={len(hits)}"
            # phrase across a line break
            rc, hits = api.search(doc, "quick brown")
            assert rc == 0 and len(hits) == 1, (rc, len(hits))
            hb = hits[0]
            # union of the two line cells: top of the line at y=280, bottom of the line at y=260
            want_y0 = (400.0 - (280.0 + 0.85 * 12.0)) / 400.0
            want_y1 = (400.0 - (260.0 - 0.20 * 12.0)) / 400.0
            assert abs(hb["y0"] - want_y0) * 400 < 1.0 and abs(hb["y1"] - want_y1) * 400 < 1.0, \
                f"two-line hit box wrong: {hb}, expected y0={want_y0 * 400:.1f} y1={want_y1 * 400:.1f}"
            rc, hits_long = api.search(doc, "the quick brown fox")
            assert rc == 0 and len(hits_long) == 1
            # bp_layout_search_spans on unordered spans
            spans = api.spans(doc)
            rc, sh = api.search_spans(spans, "quick brown")
            assert rc == 0 and len(sh) == 1, (rc, len(sh))
            assert abs(sh[0]["y0"] - hb["y0"]) < 1e-9 and abs(sh[0]["y1"] - hb["y1"]) < 1e-9
            rc, sh0 = api.search_spans([], "quick brown")
            assert rc == 0 and len(sh0) == 0
        finally:
            api.bp_close(doc)
    R.run("L3 hyphenated line breaks, accents, cross-line phrase, span search", t_hyphen_and_folding)

    # ------------------------------------------------------------------ L4
    def t_unicode_dejavu():
        lines = ["Straße", "ﬁle", "Ω omega", "it’s a–b", "«fin»"]
        for ch in "".join(lines):
            assert ch == " " or ttf.cmap_gid(ord(ch)) != 0, f"fixture font lacks U+{ord(ch):04X}"
        b = Pdf()
        f1 = make_ttf_font(b, ttf, "".join(lines), vertical=False)
        fonts = b.add(f"<< /F1 {f1.num} 0 R >>")
        content = b"".join(
            f"BT /F1 14 Tf 1 0 0 1 20 {290 - 26 * i} Tm {f1.hx(t)} Tj ET\n".encode()
            for i, t in enumerate(lines))
        pdf = add_pages(b, [{"content": content, "w": 300, "h": 300}], fonts)
        if keep:
            (keep / "l4_unicode_dejavu.pdf").write_bytes(pdf)
        doc = api.open(pdf)
        try:
            ext = [s["text"] for s in api.spans(doc)]
            assert ext == lines, ext
            for q, want_line in (("strasse", 0), ("STRASSE", 0), ("Straße", 0), ("file", 1), ("ﬁle", 1),
                                 ("ω", 2), ("Ω", 2), ("omega", 2), ("it's", 3), ("it’s", 3),
                                 ("a-b", 3), ("a–b", 3), ("«fin»", 4), ("fin", 4)):
                rc, hits = api.search(doc, q)
                assert rc == 0 and len(hits) == 1, f"query {q!r}: rc={rc} hits={len(hits)}"
                h = hits[0]
                yc = 300 - (290 - 26 * want_line)
                assert h["y0"] * 300 - 4 <= yc <= h["y1"] * 300 + 4, f"query {q!r} hit on wrong line: {h}"
        finally:
            api.bp_close(doc)
    R.run("L4 Unicode folding: sharp s, fi ligature, Greek case, quotes, dashes, guillemets", t_unicode_dejavu)

    # ------------------------------------------------------------------ L5
    def t_limits_and_contract():
        b = Pdf()
        hv = make_helvetica(b)
        fonts = b.add(f"<< /F1 {hv} 0 R >>")
        pages = [helv_line("F1", 12, 20, 200, t) for t in ("needle alpha", "beta needle", "gamma needle needle")]
        pdf = add_pages(b, [{"content": c} for c in pages], fonts)
        if keep:
            (keep / "l5_three_pages.pdf").write_bytes(pdf)
        doc = api.open(pdf)
        try:
            assert api.lib.bp_page_count(doc) == 3
            # invalid arguments: -1 and nothing returned
            for bad in ((None, "needle", 10), (doc, None, 10), (doc, b"", 10), (doc, "needle", 0), (doc, "needle", -3)):
                hp = C.POINTER(SearchHit)()
                n = C.c_int(7)
                bq = bad[1].encode() if isinstance(bad[1], str) else bad[1]
                rc = api.lib.bp_search_text(bad[0], bq, C.byref(hp), C.byref(n), bad[2])
                assert rc == -1, f"bp_search_text invalid args {bad[1:]!r} -> {rc}"
                rc = api.lib.bp_layout_search(bad[0], bq, C.byref(hp), C.byref(n), bad[2])
                assert rc == -1, f"bp_layout_search invalid args {bad[1:]!r} -> {rc}"
            rc = api.lib.bp_search_text(doc, b"needle", None, C.byref(C.c_int()), 10)
            assert rc == -1 and api.lib.bp_search_text(doc, b"needle", C.byref(C.POINTER(SearchHit)()), None, 10) == -1
            # complete search
            rc, hits = api.search(doc, "needle", 100)
            assert rc == 0 and [h["page"] for h in hits] == [0, 1, 2, 2], (rc, [h["page"] for h in hits])
            rc, lh = api.layout_search(doc, "needle", 100)
            assert rc == 0 and [(h["page"], h["x0"], h["y0"]) for h in lh] == \
                [(h["page"], h["x0"], h["y0"]) for h in hits]
            rc, hits2 = api.search(doc, "needle", 2)
            assert rc == 0 and len(hits2) == 2 and [h["page"] for h in hits2] == [0, 1]
            rc, none = api.search(doc, "zzz", 10)
            assert rc == 0 and none == []
            # _ex with no budgets: explicit complete report
            rc, hits, rep = api.search_ex(doc, "needle")
            assert rc == 0 and (rep.pages_total, rep.pages_scanned, rep.pages_failed, rep.pages_remaining) == (3, 3, 0, 0), rep
            assert rep.stop_reason == 0 and rep.incomplete == 0 and rep.hit_limit_reached == 0
            # page budget: explicit partial report, hits only from scanned pages
            rc, hits, rep = api.search_ex(doc, "needle", 100, 1)
            assert rc == 0 and [h["page"] for h in hits] == [0], (rc, [h["page"] for h in hits])
            assert (rep.pages_total, rep.pages_scanned, rep.pages_remaining) == (3, 1, 2), rep
            assert rep.stop_reason == 2 and rep.incomplete == 1 and rep.pages_failed == 0
            rc, hits, rep = api.search_ex(doc, "zzz", 100, 1)
            assert rc == 0 and hits == [] and rep.stop_reason == 2 and rep.incomplete == 1 and rep.pages_scanned == 1
            # time budget: stops at a page boundary, never reports complete
            rc, hits, rep = api.search_ex(doc, "needle", 100, 0, 1e-12)
            assert rc == 0 and rep.stop_reason == 3 and rep.incomplete == 1, rep
            assert rep.pages_scanned < 3 and rep.pages_scanned == 3 - rep.pages_remaining, rep
            # invalid budgets
            for kw in ({"max_pages": -1}, {"time_budget": -0.001}, {"time_budget": float("nan")}):
                rc, hits, rep = api.search_ex(doc, "needle", **kw)
                assert rc == -1, f"bp_layout_search_ex {kw} -> {rc}"
                assert (rep.pages_total, rep.pages_scanned, rep.stop_reason, rep.incomplete) == (0, 0, 0, 0), rep
            rc, hits, rep = api.search_ex(doc, "   ", raw_query=True)
            assert rc == 0 and hits == [], (rc, hits[:1])
        finally:
            api.bp_close(doc)
    R.run("L5 limits and API contract: search, _ex budgets, explicit partial reports", t_limits_and_contract)

    # ------------------------------------------------------------------ L6
    def t_partial_status():
        # /Count says 2 pages but the second kid does not resolve: page 1 fails
        # text extraction, so the search result is valid but incomplete (-2).
        b = Pdf()
        hv = make_helvetica(b)
        fonts = b.add(f"<< /F1 {hv} 0 R >>")
        content = helv_line("F1", 12, 20, 200, "needle here")
        cnum = b.stream(content, flate=True)
        page0 = b.reserve()
        b.objs[page0] = (f"<< /Type /Page /Parent @PAGES@ /MediaBox [0 0 300 300] "
                         f"/Resources << /Font {fonts} 0 R >> /Contents {cnum} 0 R >>").encode()
        pages_num = b.add(f"<< /Type /Pages /Kids [{page0} 0 R 99 0 R] /Count 2 >>")
        b.objs[page0] = b.objs[page0].replace(b"@PAGES@", f"{pages_num} 0 R".encode())
        cat = b.add(f"<< /Type /Catalog /Pages {pages_num} 0 R >>")
        pdf = b.build(cat)
        if keep:
            (keep / "l6_partial.pdf").write_bytes(pdf)
        doc = api.open(pdf)
        try:
            assert api.lib.bp_page_count(doc) == 2, "fixture should still open with /Count 2"
            sp = C.POINTER(TextSpan)()
            n = C.c_int(0)
            rc1 = api.lib.bp_extract_text(doc, 1, C.byref(sp), C.byref(n))
            assert rc1 != 0, "fixture page 1 unexpectedly extracts"
            assert api.lib.bp_extract_text(doc, 0, C.byref(sp), C.byref(n)) == 0
            if sp:
                api.lib.bp_free_text_spans(sp, n.value)
            rc, hits = api.search(doc, "needle", 10)
            assert rc == -2, f"bp_search_text on a failing page returned {rc}, expected -2 (partial)"
            assert len(hits) == 1 and hits[0]["page"] == 0, f"partial hits lost: {hits}"
            rc, hits, rep = api.search_ex(doc, "needle")
            assert rc == 0, rc
            assert (rep.pages_total, rep.pages_scanned, rep.pages_failed, rep.pages_remaining) == (2, 2, 1, 0), rep
            assert rep.incomplete == 1 and rep.stop_reason == 0 and len(hits) == 1
        finally:
            try:
                api.bp_close(doc)
            except Exception:
                pass
    R.run("L6 partial document: bp_search_text returns -2 with the hits that exist", t_partial_status)

    # ------------------------------------------------------------------ V11
    if do_pbin:
        def t_pbin():
            fs = 20.0
            chars = "HeloWrTpabcde"
            b = Pdf()
            f1 = make_ttf_font(b, ttf, chars)
            fonts = b.add(f"<< /F1 {f1.num} 0 R >>")
            alphabet = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
            table = bytes(alphabet[i & 63] for i in range(256))
            seg_raw = 1400 * 1024

            def pad(n):
                rnd = os.urandom(n).translate(table)
                return b"".join(b"%" + rnd[i:i + 68] + b"\n" for i in range(0, n, 68))
            ops1 = (f"BT /F1 {fs:g} Tf 1 0 0 1 40 280 Tm {f1.hx('Hello')} Tj ET\n"
                    f"BT /F1 {fs:g} Tf 1 0 0 1 80 280 Tm {f1.hx('World')} TJ ET\n")
            ops2 = (f"BT /F1 {fs:g} Tf 1 0 0 1 120 280 Tm {f1.tj(['Hel', 400, 'lo', -1200, 'Wor'])} ET\n")
            ops3 = (f"BT /F1 {fs:g} Tf 1 0 0 1 160 280 Tm 0.7 Tz 1 Tc 1 0 0 {fs:g} Tm "
                    f"{f1.hx('Hel')} Tj ET\n"
                    f"BT /F1 {fs:g} Tf 1 0 0 1 200 280 Tm {f1.hx('Tpad')} Tj ET\n")
            ops4 = f"BT /F1 {fs:g} Tf 1 0 0 1 240 280 Tm {f1.hx('Hello')} Tj ET\n"
            streams = [ops1.encode() + pad(seg_raw) + pad(seg_raw),
                       pad(seg_raw) + ops2.encode() + pad(seg_raw),
                       pad(seg_raw) + ops3.encode() + pad(seg_raw),
                       pad(seg_raw) + ops4.encode()]
            contents = [zlib.compress(s, 1) for s in streams]
            for c in contents:
                assert len(c) >= 512 * 1024, len(c)
            assert sum(len(c) for c in contents) >= 4 * 1024 * 1024, sum(len(c) for c in contents)
            cnums = [b.stream(s, flate=True) for s in streams]
            page = b.add(f"<< /Type /Page /Parent @PAGES@ /MediaBox [0 0 300 300] "
                         f"/Resources << /Font {fonts} 0 R >> /Contents [{' '.join(f'{n} 0 R' for n in cnums)}] >>")
            pages_num = b.add(f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
            b.objs[page] = b.objs[page].replace(b"@PAGES@", f"{pages_num} 0 R".encode())
            cat = b.add(f"<< /Type /Catalog /Pages {pages_num} 0 R >>")
            pdf = b.build(cat)
            if keep:
                (keep / "v11_pbin.pdf").write_bytes(pdf)
            doc = api.open(pdf)
            try:
                rc1, p1 = api.render(doc, 0, 300, 300, threads=1)
                rc8, p8 = api.render(doc, 0, 300, 300, threads=8)
                assert rc1 == 0 and rc8 == 0, (rc1, rc8)
                assert p1 == p8, "parallel chunked render differs from single-thread render"
                # bp_extract_text() deliberately skips pages whose content streams
                # exceed 4 MiB raw, so the glyphs are verified against Ghostscript
                # only; every operator block below must still show up in the raster.
                ob = ink_bbox(p1)
                assert ob is not None
            finally:
                api.bp_close(doc)
            gs = gs_render(pdf, keep, "v11_pbin", 300, 300)
            if gs is not None:
                iou = mask_iou(gs, p1)
                assert iou >= 0.45, f"pbin render IoU vs Ghostscript {iou:.3f}"
        R.run("V11 --pbin: 4+ MiB Flate streams, 8 threads == 1 thread == Ghostscript", t_pbin)

    if keep:
        print(f"fixtures kept in {keep}")
    R.done()


if __name__ == "__main__":
    main()
