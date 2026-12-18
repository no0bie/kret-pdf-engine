#!/usr/bin/env python3
"""Regression test: embedded DejaVuSans TrueType font, Type0 / Identity-H,
non-identity CIDToGIDMap, /W widths and /ToUnicode through the public C API.

Usage: python3 tests/manual_fonts.py /path/to/libkret_pdf_engine.so
"""
import ctypes as C
import os
import struct
import sys
from pathlib import Path

PAGE_W, PAGE_H = 300.0, 120.0
FONT_SIZE = 36.0
TEXT_X, TEXT_Y = 25.0, 30.0  # baseline
RENDER_W, RENDER_H = 900, 360
TEXT = "W i l . \u00e9 \u03a9"
FIRST_CID = 101
INK_TOL = 3.5


def find_font():
    candidates = [
        os.environ.get("DEJAVU_SANS_TTF", ""),
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/usr/local/share/fonts/DejaVuSans.ttf",
        "/Library/Fonts/DejaVuSans.ttf",
    ]
    for c in candidates:
        if c and Path(c).is_file():
            return Path(c)
    for root in ("/usr/share/fonts", "/usr/local/share/fonts", str(Path.home() / ".fonts")):
        p = Path(root)
        if p.is_dir():
            hits = sorted(p.rglob("DejaVuSans.ttf"))
            if hits:
                return hits[0]
    raise SystemExit("DejaVuSans.ttf not found; set DEJAVU_SANS_TTF")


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
        self.loc_fmt = struct.unpack_from(">h", d, head + 50)[0]
        self.head_bbox = struct.unpack_from(">hhhh", d, head + 36)
        hhea = self.tables["hhea"][0]
        self.ascent = struct.unpack_from(">h", d, hhea + 4)[0]
        self.descent = struct.unpack_from(">h", d, hhea + 6)[0]
        self.num_hmetrics = struct.unpack_from(">H", d, hhea + 34)[0]
        self.num_glyphs = struct.unpack_from(">H", d, self.tables["maxp"][0] + 4)[0]
        self.cmap = self._read_cmap()

    def u16(self, off):
        return struct.unpack_from(">H", self.data, off)[0]

    def u32(self, off):
        return struct.unpack_from(">I", self.data, off)[0]

    def _read_cmap(self):
        d = self.data
        coff = self.tables["cmap"][0]
        subs = []
        for i in range(self.u16(coff + 2)):
            pid, eid, sub = struct.unpack_from(">HHI", d, coff + 4 + 8 * i)
            off = coff + sub
            subs.append((self.u16(off), pid, eid, off))
        order = {(3, 10, 12): 0, (0, 4, 12): 1, (0, 6, 12): 2, (3, 1, 4): 3, (0, 3, 4): 4}
        subs.sort(key=lambda s: order.get((s[1], s[2], s[0]), 99))
        for fmt, pid, eid, off in subs:
            if fmt == 12:
                cmap = {}
                for i in range(self.u32(off + 12)):
                    s, e, g = struct.unpack_from(">III", d, off + 16 + 12 * i)
                    for cp in range(s, min(e, 0x10FFFF) + 1):
                        cmap[cp] = g + (cp - s)
                return cmap
            if fmt == 4:
                cmap = {}
                seg = self.u16(off + 6) // 2
                ends = off + 14
                starts = ends + 2 * seg + 2
                deltas = starts + 2 * seg
                ranges = deltas + 2 * seg
                for i in range(seg):
                    s = self.u16(starts + 2 * i)
                    e = self.u16(ends + 2 * i)
                    delta = struct.unpack_from(">h", d, deltas + 2 * i)[0]
                    ro = self.u16(ranges + 2 * i)
                    ro_pos = ranges + 2 * i
                    for cp in range(s, e + 1):
                        if cp == 0xFFFF:
                            continue
                        if ro == 0:
                            g = (cp + delta) & 0xFFFF
                        else:
                            g = self.u16(ro_pos + ro + 2 * (cp - s))
                            if g:
                                g = (g + delta) & 0xFFFF
                        if g:
                            cmap[cp] = g
                return cmap
        raise SystemExit("no usable cmap format 4/12 in DejaVuSans.ttf")

    def advance(self, gid):
        hmtx = self.tables["hmtx"][0]
        idx = gid if gid < self.num_hmetrics else self.num_hmetrics - 1
        return self.u16(hmtx + 4 * idx)

    def bbox(self, gid):
        """Glyph outline bbox (xMin, yMin, xMax, yMax) in font units, or None."""
        loca = self.tables["loca"][0]
        if self.loc_fmt == 0:
            a, b = self.u16(loca + 2 * gid) * 2, self.u16(loca + 2 * gid + 2) * 2
        else:
            a = self.u32(loca + 4 * gid)
            b = self.u32(loca + 4 * gid + 4)
        if b <= a:
            return None
        gy = self.tables["glyf"][0] + a
        return struct.unpack_from(">hhhh", self.data, gy + 2)


def utf16hex(ch):
    return ch.encode("utf-16-be").hex().upper()


def pdf_stream(extra_dict, payload):
    d = (b"/Length " + str(len(payload)).encode() + (b" " + extra_dict if extra_dict else b""))
    return b"<< " + d + b" >>\nstream\n" + payload + b"\nendstream"


def build_pdf(ttf):
    chars = []
    for ch in TEXT:
        if ch not in chars:
            chars.append(ch)
    for ch in chars:
        cp = ord(ch)
        if cp not in ttf.cmap or ttf.cmap[cp] == 0:
            raise SystemExit(f"DejaVuSans has no glyph for U+{cp:04X}")

    n = len(chars)
    # Assign CID numbers in reverse character order, so every character's glyph is
    # reached through a CID that differs from its real GID (non-identity CIDToGIDMap).
    cid_of = {ch: FIRST_CID + (n - 1 - i) for i, ch in enumerate(chars)}
    cid_to_gid = {cid_of[ch]: ttf.cmap[ord(ch)] for ch in chars}
    assert all(c != g and g != 0 for c, g in cid_to_gid.items())
    width_of = {c: round(ttf.advance(g) * 1000 / ttf.upem) for c, g in cid_to_gid.items()}
    widths = [width_of[FIRST_CID + i] for i in range(n)]
    assert len(set(widths)) > 2, "widths should be varied"

    font_data = ttf.data
    c2g = bytearray(2 * (max(cid_to_gid) + 1))
    for cid, gid in cid_to_gid.items():
        struct.pack_into(">H", c2g, 2 * cid, gid)

    bf = "".join(f"<{cid:04X}> <{utf16hex(ch)}>\n" for ch, cid in sorted(((c, cid_of[c]) for c in chars), key=lambda x: x[1]))
    cmap = (
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\nbegincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /DejaVuSans-Regression-UCS def\n/CMapType 2 def\n"
        "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n"
        f"{n} beginbfchar\n{bf}endbfchar\n"
        "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n"
    )

    s = 1000.0 / ttf.upem
    fb = [round(v * s) for v in ttf.head_bbox]
    ascent = round(ttf.ascent * s)
    descent = round(ttf.descent * s)
    wlist = " ".join(str(w) for w in widths)
    hexcodes = "".join(f"{cid_of[ch]:04X}" for ch in TEXT)
    content = (
        "BT\n"
        f"/F1 {FONT_SIZE:g} Tf\n"
        f"1 0 0 1 {TEXT_X:g} {TEXT_Y:g} Tm\n"
        f"<{hexcodes}> Tj\n"
        "ET\n"
    ).encode("ascii")

    objs = [None] * 11
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[2] = b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"
    objs[3] = (
        b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 120] "
        b"/Resources << /Font << /F1 4 0 R >> >> /Contents 10 0 R >>"
    )
    objs[4] = b"<< /Type /Font /Subtype /Type0 /BaseFont /DejaVuSans /Encoding /Identity-H /DescendantFonts [5 0 R] /ToUnicode 9 0 R >>"
    objs[5] = (
        b"<< /Type /Font /Subtype /CIDFontType2 /BaseFont /DejaVuSans "
        b"/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
        b"/FontDescriptor 6 0 R /DW 1000 /W [" + f"{FIRST_CID} [{wlist}]".encode() + b"] "
        b"/CIDToGIDMap 8 0 R >>"
    )
    objs[6] = (
        b"<< /Type /FontDescriptor /FontName /DejaVuSans /Flags 32 "
        b"/FontBBox [" + " ".join(str(v) for v in fb).encode() + b"] "
        b"/ItalicAngle 0 /Ascent " + str(ascent).encode() + b" /Descent " + str(descent).encode() +
        b" /CapHeight 729 /StemV 80 /FontFile2 7 0 R >>"
    )
    objs[7] = pdf_stream(b"/Length1 " + str(len(font_data)).encode(), font_data)
    objs[8] = pdf_stream(b"", bytes(c2g))
    objs[9] = pdf_stream(b"", cmap.encode("ascii"))
    objs[10] = pdf_stream(b"", content)

    out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offsets = {}
    for num in range(1, 11):
        offsets[num] = len(out)
        out += f"{num} 0 obj\n".encode() + objs[num] + b"\nendobj\n"
    xref = len(out)
    out += b"xref\n0 11\n0000000000 65535 f \n"
    for num in range(1, 11):
        out += f"{offsets[num]:010d} 00000 n \n".encode()
    out += b"trailer\n<< /Size 11 /Root 1 0 R >>\nstartxref\n" + str(xref).encode() + b"\n%%EOF\n"
    return bytes(out), (cid_of, cid_to_gid, width_of)


def expected_glyph_boxes(ttf, cid_of, cid_to_gid, width_of):
    """Ink bbox in rendered pixel coordinates for every visible glyph, from
    PDF /W advances and the glyph shapes selected by CIDToGIDMap."""
    sx, sy = RENDER_W / PAGE_W, RENDER_H / PAGE_H
    scale = FONT_SIZE / ttf.upem
    pen = TEXT_X
    boxes = []
    for ch in TEXT:
        cid = cid_of[ch]
        gid = cid_to_gid[cid]
        box = ttf.bbox(gid)
        if box is not None:
            xmin, ymin, xmax, ymax = box
            x0 = (pen + xmin * scale) * sx
            x1 = (pen + xmax * scale) * sx
            top = (PAGE_H - (TEXT_Y + ymax * scale)) * sy
            bot = (PAGE_H - (TEXT_Y + ymin * scale)) * sy
            boxes.append((ch, x0, top, x1, bot))
        pen += width_of[cid] / 1000.0 * FONT_SIZE
    return boxes


class PageBox(C.Structure):
    _fields_ = [("x0", C.c_double), ("y0", C.c_double), ("x1", C.c_double), ("y1", C.c_double),
                ("user_unit", C.c_double), ("rotate", C.c_int)]


class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double), ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


class TextSpan(C.Structure):
    _fields_ = [("text", C.c_char_p), ("x0", C.c_double), ("y0", C.c_double),
                ("x1", C.c_double), ("y1", C.c_double), ("font_size", C.c_double)]


def load_api(lib_path):
    lib = C.CDLL(os.path.abspath(lib_path))
    lib.bp_version.argtypes, lib.bp_version.restype = [], C.c_char_p
    lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.bp_open_memory.restype = C.c_void_p
    lib.bp_close.argtypes, lib.bp_close.restype = [C.c_void_p], None
    lib.bp_page_count.argtypes, lib.bp_page_count.restype = [C.c_void_p], C.c_int
    lib.bp_page_info.argtypes, lib.bp_page_info.restype = [C.c_void_p, C.c_int, C.POINTER(PageBox)], C.c_int
    lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int,
                                   C.POINTER(RenderOpts), C.POINTER(C.c_uint8)]
    lib.bp_render_page.restype = C.c_int
    lib.bp_extract_text.argtypes = [C.c_void_p, C.c_int, C.POINTER(C.POINTER(TextSpan)), C.POINTER(C.c_int)]
    lib.bp_extract_text.restype = C.c_int
    lib.bp_free_text_spans.argtypes, lib.bp_free_text_spans.restype = [C.POINTER(TextSpan), C.c_int], None
    return lib


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: manual_fonts.py /path/to/libkret_pdf_engine.so")
    ttf = TTF(find_font())
    pdf, layout = build_pdf(ttf)
    lib = load_api(sys.argv[1])
    lib.bp_version()  # public symbol smoke check

    err = C.create_string_buffer(512)
    doc = lib.bp_open_memory(pdf, len(pdf), err, len(err))
    if not doc:
        raise AssertionError("bp_open_memory failed: " + err.value.decode("utf-8", "replace"))
    try:
        assert lib.bp_page_count(doc) == 1
        box = PageBox()
        assert lib.bp_page_info(doc, 0, C.byref(box)) == 0
        assert (box.x0, box.y0, box.x1, box.y1) == (0.0, 0.0, PAGE_W, PAGE_H), "unexpected page box"

        # 1) UTF-8 text extraction must follow ToUnicode, not raw CIDs/bytes.
        spans = C.POINTER(TextSpan)()
        count = C.c_int(0)
        assert lib.bp_extract_text(doc, 0, C.byref(spans), C.byref(count)) == 0
        try:
            pieces = []
            for i in range(count.value):
                raw = spans[i].text
                assert raw is not None, "null text span"
                pieces.append(raw.decode("utf-8"))  # strict UTF-8
            extracted = "".join(pieces)
        finally:
            if spans:
                lib.bp_free_text_spans(spans, count.value)
        print(f"extracted UTF-8: {extracted!r}")
        assert extracted == TEXT, f"extracted {extracted!r}, expected {TEXT!r}"

        # 2) Render and verify every glyph has visible ink at its /W-driven position.
        opts = RenderOpts(1, 0, 0.0, 0.0, 1.0, 1.0, 0xFFFFFFFF, None)
        buf = (C.c_uint8 * (RENDER_W * RENDER_H * 4))()
        assert lib.bp_render_page(doc, 0, RENDER_W, RENDER_H, C.byref(opts), buf) == 0

        ink = []
        for y in range(RENDER_H):
            row = y * RENDER_W * 4
            for x in range(RENDER_W):
                i = row + x * 4
                if buf[i] < 128 and buf[i + 1] < 128 and buf[i + 2] < 128:
                    ink.append((x, y))
        print(f"dark ink pixels: {len(ink)}")
        assert len(ink) > 500, "rendered text is not visibly inked"

        boxes = expected_glyph_boxes(ttf, *layout)
        assert boxes, "no visible glyph boxes expected?"
        t = INK_TOL

        # Every ink pixel must be within tolerance of a glyph box derived from the
        # mapped glyph and the /W advance (no ink in inter-glyph gaps).
        stray = []
        for (x, y) in ink:
            if not any(x0 - t <= x <= x1 + t and top - t <= y <= bot + t
                       for (_ch, x0, top, x1, bot) in boxes):
                stray.append((x, y))
        assert not stray, f"{len(stray)} ink pixels outside expected glyph boxes, e.g. {stray[:5]}"

        # Each glyph must be present and its actual ink bbox must match the TTF
        # outline bbox at the pen position computed from /W widths.
        for ch, ex0, etop, ex1, ebot in boxes:
            got = [(x, y) for (x, y) in ink
                   if ex0 - t <= x <= ex1 + t and etop - t <= y <= ebot + t]
            assert len(got) >= 20, f"glyph {ch!r} (U+{ord(ch):04X}) has too little ink ({len(got)} px)"
            gx0 = min(p[0] for p in got)
            gx1 = max(p[0] for p in got)
            gy0 = min(p[1] for p in got)
            gy1 = max(p[1] for p in got)
            assert abs(gx0 - ex0) <= t, f"{ch!r} left edge {gx0} != {ex0:.1f}"
            assert abs(gx1 - ex1) <= t, f"{ch!r} right edge {gx1} != {ex1:.1f}"
            assert abs(gy0 - etop) <= t, f"{ch!r} top edge {gy0} != {etop:.1f}"
            assert abs(gy1 - ebot) <= t, f"{ch!r} bottom edge {gy1} != {ebot:.1f}"
            print(f"glyph {ch!r} ink bbox ({gx0},{gy0})-({gx1},{gy1}) "
                  f"expected ({ex0:.1f},{etop:.1f})-({ex1:.1f},{ebot:.1f})")
    finally:
        lib.bp_close(doc)

    print("OK: embedded Type0/Identity-H font renders with correct spacing and UTF-8 extraction")


if __name__ == "__main__":
    main()
