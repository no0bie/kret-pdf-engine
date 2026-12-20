#!/usr/bin/env python3
"""Font-stack regression test through the public C API.

Covers what tests/manual_fonts.py does not:
  1. CIDFontType0 with FontFile3: glyphs selected by CID (gid = CID) and /W
     advances, checked by exact outline bboxes (TrueType program) and by ink
     (CFF OpenType program when one is installed).
  2. A non-Identity custom CMap: mixed 1- and 2-byte codespace, cidchar and
     cidrange, CIDFontType2 CIDToGIDMap, and a multi-character ToUnicode
     destination: extraction emits the whole expansion (text), drawing emits
     one glyph per code (pixels).
  3. Fallback Unicode without ToUnicode: simple-font /Encoding and
     /Differences (ligature names extract as their letters), padded-key
     ToUnicode fallback for simple fonts only, exact byte-width keys for
     composite fonts, and Identity-H CIDs (printable only, controls and
     surrogates become U+FFFD).

Usage: python3 tests/manual_fonts_advanced.py /path/to/libkret_pdf_engine.so
"""
import ctypes as C
import os
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import manual_fonts as mf  # noqa: E402

PAGE_W, PAGE_H = 300.0, 120.0
FONT_SIZE = 36.0
TEXT_X, TEXT_Y = 25.0, 30.0
RENDER_W, RENDER_H = mf.RENDER_W, mf.RENDER_H
SX, SY = RENDER_W / PAGE_W, RENDER_H / PAGE_H
INK_TOL = 4.0
FFFD = "\ufffd"


def stream(payload, extra=b""):
    return mf.pdf_stream(extra, payload)


def emit(objs):
    """objs[1..n] bytes -> complete PDF with xref and trailer."""
    n = len(objs) - 1
    out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offset = {}
    for num in range(1, n + 1):
        offset[num] = len(out)
        out += f"{num} 0 obj\n".encode() + objs[num] + b"\nendobj\n"
    xref = len(out)
    out += f"xref\n0 {n + 1}\n0000000000 65535 f \n".encode()
    for num in range(1, n + 1):
        out += f"{offset[num]:010d} 00000 n \n".encode()
    out += f"trailer\n<< /Size {n + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode()
    return bytes(out)


def type0_pdf(subtype="CIDFontType2", encoding=b"/Identity-H", to_unicode=None, cmap=None,
              font_data=None, font_key=b"FontFile2", cid_extra=b"", content=b"",
              cid_to_gid=None):
    objs = [b""] * 12
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[2] = b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"
    objs[3] = (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 120] "
               b"/Resources << /Font << /F1 4 0 R >> >> /Contents 10 0 R >>")
    objs[4] = (b"<< /Type /Font /Subtype /Type0 /BaseFont /Test /Encoding " + encoding +
               b" /DescendantFonts [5 0 R]" +
               (b" /ToUnicode 9 0 R" if to_unicode else b"") + b" >>")
    desc = b" /FontDescriptor 6 0 R" if font_data else b""
    gmap = b" /CIDToGIDMap 11 0 R" if cid_to_gid else b""
    objs[5] = (b"<< /Type /Font /Subtype /" + subtype.encode() + b" /BaseFont /Test "
               b"/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>" +
               desc + b" /DW 1000 " + cid_extra + gmap + b" >>")
    if font_data:
        objs[6] = (b"<< /Type /FontDescriptor /FontName /Test /Flags 32 "
                   b"/FontBBox [-600 -600 1600 1600] /ItalicAngle 0 /Ascent 900 "
                   b"/Descent -300 /CapHeight 700 /StemV 80 /" + font_key + b" 7 0 R >>")
        objs[7] = stream(font_data, b"/Length1 " + str(len(font_data)).encode())
    else:
        objs[6] = b"null"
        objs[7] = b"null"
    objs[8] = stream(cmap) if cmap else b"null"
    objs[9] = stream(to_unicode.encode("latin-1")) if to_unicode else b"null"
    objs[10] = stream(content)
    objs[11] = stream(cid_to_gid) if cid_to_gid else b"null"
    return emit(objs)


def simple_pdf(encoding_entry, content, to_unicode=None):
    objs = [b""] * 7
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[2] = b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"
    objs[3] = (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 120] "
               b"/Resources << /Font << /F1 4 0 R >> >> /Contents 6 0 R >>")
    objs[4] = (b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica " + encoding_entry +
               (b" /ToUnicode 5 0 R" if to_unicode else b"") + b" >>")
    objs[5] = stream(to_unicode.encode("latin-1")) if to_unicode else b"null"
    objs[6] = stream(content)
    return emit(objs)


def to_unicode_cmap(codespace, pairs):
    """codespace: list of (nbytes, lo, hi); pairs: list of (code_int, nbytes, text)."""
    out = ["/CIDInit /ProcSet findresource begin", "12 dict begin", "begincmap",
           "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def",
           "/CMapName /FontTest-UCS def", "/CMapType 2 def",
           f"{len(codespace)} begincodespacerange"]
    for nb, lo, hi in codespace:
        out.append(f"<{lo:0{2 * nb}X}> <{hi:0{2 * nb}X}>")
    out.append("endcodespacerange")
    out.append(f"{len(pairs)} beginbfchar")
    for code, nb, text in pairs:
        dest = text.encode("utf-16-be").hex().upper()
        out.append(f"<{code:0{2 * nb}X}> <{dest}>")
    out.append("endbfchar")
    out += ["endcmap", "CMapName currentdict /CMap defineresource pop", "end", "end", ""]
    return "\n".join(out)


def content_show(hexcodes, size=FONT_SIZE, x=TEXT_X, y=TEXT_Y):
    return (f"BT /F1 {size:g} Tf 1 0 0 1 {x:g} {y:g} Tm <{hexcodes}> Tj ET\n").encode("ascii")


def extract_text(lib, doc):
    spans = C.POINTER(mf.TextSpan)()
    count = C.c_int(0)
    assert lib.bp_extract_text(doc, 0, C.byref(spans), C.byref(count)) == 0
    try:
        pieces = []
        for i in range(count.value):
            raw = spans[i].text
            assert raw is not None, "null text span"
            pieces.append(raw.decode("utf-8"))
        return "".join(pieces)
    finally:
        if spans:
            lib.bp_free_text_spans(spans, count.value)


def open_render(lib, pdf, render=True):
    """Returns (extracted_text, pixel_buffer or None). Closes the document."""
    err = C.create_string_buffer(256)
    doc = lib.bp_open_memory(pdf, len(pdf), err, len(err))
    assert doc, f"open failed: {err.value.decode()}"
    try:
        text = extract_text(lib, doc)
        if not render:
            return text, None
        opts = mf.RenderOpts(1, 0, 0.0, 0.0, 1.0, 1.0, 0xFFFFFFFF, None)
        buf = (C.c_uint8 * (RENDER_W * RENDER_H * 4))()
        assert lib.bp_render_page(doc, 0, RENDER_W, RENDER_H, C.byref(opts), buf) == 0
        return text, bytes(buf)
    finally:
        lib.bp_close(doc)


def dark_pixels(buf):
    px = []
    for y in range(RENDER_H):
        row = y * RENDER_W * 4
        for x in range(RENDER_W):
            i = row + x * 4
            if buf[i] < 128 and buf[i + 1] < 128 and buf[i + 2] < 128:
                px.append((x, y))
    return px


def ink_bbox(pixels):
    assert pixels, "no ink"
    return (min(p[0] for p in pixels), min(p[1] for p in pixels),
            max(p[0] for p in pixels), max(p[1] for p in pixels))


def expect_glyph_boxes(pixels, ttf, cids, widths):
    """Checks every inked pixel against the TrueType outline boxes of `cids`
    placed at pens driven by the /W `widths`, and each glyph's own bbox."""
    t = INK_TOL
    pen = TEXT_X
    boxes = []
    for cid, w in zip(cids, widths):
        gid = cid  # CIDFontType0: gid = CID
        xmin, ymin, xmax, ymax = ttf.bbox(gid)
        s = FONT_SIZE / ttf.upem
        x0 = (pen + xmin * s) * SX
        x1 = (pen + xmax * s) * SX
        top = (PAGE_H - (TEXT_Y + ymax * s)) * SY
        bot = (PAGE_H - (TEXT_Y + ymin * s)) * SY
        boxes.append((cid, x0, top, x1, bot))
        pen += w / 1000.0 * FONT_SIZE
    stray = [p for p in pixels if not any(x0 - t <= p[0] <= x1 + t and top - t <= p[1] <= bot + t
                                          for (_c, x0, top, x1, bot) in boxes)]
    assert not stray, f"{len(stray)} ink pixels outside expected glyph boxes, e.g. {stray[:5]}"
    for cid, x0, top, x1, bot in boxes:
        got = [p for p in pixels if x0 - t <= p[0] <= x1 + t and top - t <= p[1] <= bot + t]
        assert len(got) >= 20, f"CID {cid} has too little ink ({len(got)} px)"
        gx0, gy0, gx1, gy1 = ink_bbox(got)
        for got_v, want_v, what in ((gx0, x0, "left"), (gy0, top, "top"),
                                    (gx1, x1, "right"), (gy1, bot, "bottom")):
            assert abs(got_v - want_v) <= t, f"CID {cid} {what} edge {got_v} != {want_v:.1f}"
    return boxes


def test_cid_type0_fontfile3(lib, ttf):
    """CIDFontType0 + FontFile3: the glyph is selected by CID (gid = CID), not
    by the character code it was written through."""
    text = "Wi."
    cids = [ttf.cmap[ord(ch)] for ch in text]
    assert all(c > 0 and c < 0xFFFF for c in cids) and len(set(cids)) == len(cids)
    widths = [round(ttf.advance(c) * 1000 / ttf.upem) for c in cids]
    # Identity-H: CID == code == gid for CIDFontType0. The code written is the
    # glyph index itself, /W is keyed by it, and /ToUnicode maps it to the
    # character, so extraction follows ToUnicode rather than the code value.
    hexcodes = "".join(f"{c:04X}" for c in cids)
    pairs = [(cid, 2, ch) for cid, ch in zip(cids, text)]
    tu = to_unicode_cmap([(2, 0, 0xFFFF)], pairs)
    wlist = " ".join(f"{cid} [{w}]" for cid, w in zip(cids, widths))
    pdf = type0_pdf(subtype="CIDFontType0", encoding=b"/Identity-H", to_unicode=tu,
                    font_data=ttf.data, font_key=b"FontFile3",
                    cid_extra=b"/W [" + wlist.encode() + b"]",
                    content=content_show(hexcodes))
    got, buf = open_render(lib, pdf)
    print(f"CIDFontType0/FontFile3 extracted {got!r}")
    assert got == text, f"extracted {got!r}, expected {text!r}"
    pixels = dark_pixels(buf)
    assert len(pixels) > 300, "CIDFontType0 text is not visibly inked"
    expect_glyph_boxes(pixels, ttf, cids, widths)
    print(f"CIDFontType0/FontFile3 OK: {len(pixels)} ink pixels at gid=CID positions")


def find_cff_otf():
    cands = [os.environ.get("CFF_OTF", ""),
             "/usr/share/fonts/gsfonts/NimbusSans-Regular.otf",
             "/usr/share/fonts/opentype/urw-base35/NimbusSans-Regular.otf"]
    for c in cands:
        if c and Path(c).is_file():
            return Path(c)
    for root in ("/usr/share/fonts", "/usr/local/share/fonts"):
        p = Path(root)
        if p.is_dir():
            for hit in sorted(p.rglob("*.otf")):
                try:
                    f = mf.TTF(hit)
                    if ord("W") in f.cmap and f.cmap[ord("W")]:
                        return hit
                except Exception:
                    continue
    return None


def test_cid_type0_cff(lib):
    """CIDFontType0 FontFile3 carrying a CFF OpenType program: only ink at the
    pen cell is checked because no outline table is parsed for CFF."""
    otf = find_cff_otf()
    if otf is None:
        print("SKIP CIDFontType0 CFF: no OpenType CFF font found")
        return
    f = mf.TTF(otf)
    gid = f.cmap[ord("W")]
    tu = to_unicode_cmap([(2, 0, 0xFFFF)], [(gid, 2, "W")])
    pdf = type0_pdf(subtype="CIDFontType0", encoding=b"/Identity-H", to_unicode=tu,
                    font_data=Path(otf).read_bytes(), font_key=b"FontFile3",
                    content=content_show(f"{gid:04X}"))
    got, buf = open_render(lib, pdf)
    assert got == "W", f"extracted {got!r}"
    pixels = dark_pixels(buf)
    assert len(pixels) > 200, f"CFF glyph 'W' (CID {gid}) not visibly inked: {len(pixels)} px"
    x0, y0, x1, y1 = ink_bbox(pixels)
    # One em cell starting at the pen (25 pt, baseline 30 pt), size 36 pt.
    assert TEXT_X * SX - INK_TOL <= x0 and x1 <= (TEXT_X + FONT_SIZE) * SX + INK_TOL, \
        f"ink x range ({x0},{x1}) outside the CID {gid} cell"
    assert 0 <= y0 and y1 <= PAGE_H * SY, f"ink y range ({y0},{y1}) outside the page"
    print(f"CIDFontType0/FontFile3 CFF ({otf.name}) OK: {len(pixels)} ink pixels, "
          f"bbox ({x0},{y0})-({x1},{y1})")


CUSTOM_CMAP = (
    "/CIDInit /ProcSet findresource begin\n"
    "12 dict begin\nbegincmap\n"
    "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> def\n"
    "/CMapName /FontTest-Custom def\n/CMapType 1 def\n"
    "2 begincodespacerange\n"
    "<00> <7F>\n"
    "<8000> <80FF>\n"
    "endcodespacerange\n"
    "2 begincidchar\n"
    "<01> 101\n"
    "<02> 102\n"
    "endcidchar\n"
    "1 begincidrange\n"
    "<8000> <8001> 103\n"
    "endcidrange\n"
    "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n"
)


def test_custom_cmap_mixed(lib, ttf):
    """Non-Identity CMap with mixed 1- and 2-byte codes, cidchar and cidrange.
    Code 0x01 draws one glyph ('W') but its ToUnicode destination is two
    scalars ("Wi"); drawing and extraction must disagree in the right way."""
    shown = [("W", 101), ("i", 102), ("f", 103), ("l", 104)]
    cid_to_gid = {cid: ttf.cmap[ord(ch)] for ch, cid in shown}
    assert len(set(cid_to_gid.values())) == len(shown) and all(
        c != g for c, g in cid_to_gid.items())
    widths = {cid: round(ttf.advance(g) * 1000 / ttf.upem) for cid, g in cid_to_gid.items()}
    c2g = bytearray(2 * 105)
    for cid, gid in cid_to_gid.items():
        struct.pack_into(">H", c2g, 2 * cid, gid)
    # Drawn codes: 01 -> CID 101 (W), 02 -> CID 102 (i), 8000 -> CID 103 (f),
    # 8001 -> CID 104 (l). Bytes: 01 02 80 00 80 01.
    widths_str = " ".join(f"{cid} [{widths[cid]}]" for _ch, cid in shown)
    pairs = [(0x01, 1, "Wi"), (0x02, 1, "i"), (0x8000, 2, "f"), (0x8001, 2, "l")]
    tu = to_unicode_cmap([(1, 0, 0x7F), (2, 0x8000, 0x80FF)], pairs)
    pdf = type0_pdf(subtype="CIDFontType2", encoding=b"8 0 R", to_unicode=tu,
                    cmap=CUSTOM_CMAP.encode("ascii"), font_data=ttf.data, font_key=b"FontFile2",
                    cid_extra=b"/W [" + widths_str.encode() + b"]", cid_to_gid=bytes(c2g),
                    content=content_show("010280008001"))
    got, buf = open_render(lib, pdf)
    print(f"custom CMap extracted {got!r}")
    assert got == "Wi" + "ifl", f"extracted {got!r}, expected 'Wiifl'"
    pixels = dark_pixels(buf)
    assert len(pixels) > 300, "custom CMap text is not visibly inked"

    # Drawing: four glyphs at pens driven by /W of CIDs 101..104, each at its
    # CIDToGIDMap glyph. The first ink is 'W' even though extraction says "Wi".
    t = INK_TOL
    pen = TEXT_X
    boxes = []
    for ch, cid in shown:
        xmin, ymin, xmax, ymax = ttf.bbox(cid_to_gid[cid])
        s = FONT_SIZE / ttf.upem
        x0 = (pen + xmin * s) * SX
        x1 = (pen + xmax * s) * SX
        top = (PAGE_H - (TEXT_Y + ymax * s)) * SY
        bot = (PAGE_H - (TEXT_Y + ymin * s)) * SY
        boxes.append((ch, cid, x0, top, x1, bot))
        pen += widths[cid] / 1000.0 * FONT_SIZE
    stray = [p for p in pixels if not any(x0 - t <= p[0] <= x1 + t and top - t <= p[1] <= bot + t
                                          for (_c, _i, x0, top, x1, bot) in boxes)]
    assert not stray, f"{len(stray)} ink pixels outside expected glyph boxes, e.g. {stray[:5]}"
    for ch, cid, x0, top, x1, bot in boxes:
        got_px = [p for p in pixels if x0 - t <= p[0] <= x1 + t and top - t <= p[1] <= bot + t]
        assert len(got_px) >= 20, f"glyph {ch!r} (CID {cid}) has too little ink ({len(got_px)} px)"
        gx0, gy0, gx1, gy1 = ink_bbox(got_px)
        assert abs(gx0 - x0) <= t and abs(gx1 - x1) <= t, f"{ch!r} x edges differ"
        assert abs(gy0 - top) <= t and abs(gy1 - bot) <= t, f"{ch!r} y edges differ"
    print(f"custom CMap OK: 4 glyphs from CIDs 101..104, extraction expanded to 'Wiifl'")


def test_fallback_unicode(lib):
    # Simple font, WinAnsi, no ToUnicode: Encoding gives the scalars.
    pdf = simple_pdf(b"/Encoding /WinAnsiEncoding", content_show("636166E92080"))
    got, _ = open_render(lib, pdf, render=False)
    assert got == "caf\u00e9 \u20ac", f"simple WinAnsi fallback {got!r}"
    # Differences overriding WinAnsi codes, glyph names resolved to Unicode.
    enc = (b"/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding "
           b"/Differences [1 /fi /Euro /Aacute] >>")
    pdf = simple_pdf(enc, content_show("01020341"))
    got, _ = open_render(lib, pdf, render=False)
    assert got == "fi\u20ac\u00c1A", f"Differences fallback {got!r}"
    # MacRomanEncoding fi/fl bytes are U+FB01/U+FB02 in the table; viewers
    # extract them as the two letters.
    pdf = simple_pdf(b"/Encoding /MacRomanEncoding", content_show("DEDF"))
    got, _ = open_render(lib, pdf, render=False)
    assert got == "fifl", f"MacRoman ligature fallback {got!r}"
    # A simple font matches its exact one-byte ToUnicode key first; a key
    # padded with leading zero bytes is only a fallback, so a later <0044>
    # cannot replace <44>, while <0042> and <0045> still resolve when they
    # are the only spelling present.
    tu = to_unicode_cmap([(2, 0, 0xFFFF)], [(0x0042, 2, "Y"), (0x0043, 2, "Q"),
                                            (0x43, 1, "Z"), (0x44, 1, "D"),
                                            (0x0044, 2, "X"), (0x0045, 2, "E")])
    pdf = simple_pdf(b"/Encoding /WinAnsiEncoding", content_show("4142434445"), to_unicode=tu)
    got, _ = open_render(lib, pdf, render=False)
    assert got == "AYZDE", f"padded ToUnicode key {got!r}"
    # Composite fonts match only the code's own byte width: one-byte <42> and
    # four-byte <00000043> must not apply to Identity-H codes 0x0042 and 0x0043
    # (CID fallback gives B and C), while the exact two-byte key resolves.
    tu = to_unicode_cmap([(2, 0, 0xFFFF)], [(0x0041, 2, "X"), (0x42, 1, "Y"),
                                            (0x00000043, 4, "Z")])
    pdf = type0_pdf(subtype="CIDFontType2", encoding=b"/Identity-H", to_unicode=tu,
                    cid_extra=b"/DW 500", content=content_show("004100420043"))
    got, _ = open_render(lib, pdf, render=False)
    assert got == "XBC", f"composite ToUnicode width {got!r}"
    # Simple font, undefined control code without Differences -> U+FFFD.
    pdf = simple_pdf(b"/Encoding /WinAnsiEncoding", content_show("0141"))
    got, _ = open_render(lib, pdf, render=False)
    assert got == FFFD + "A", f"control-code fallback {got!r}"

    # Identity-H without ToUnicode: CIDs in the printable range become scalars,
    # NUL, controls, surrogate and non-characters become U+FFFD.
    pdf = type0_pdf(subtype="CIDFontType2", encoding=b"/Identity-H", cid_extra=b"/DW 500",
                    content=content_show("004100E900000009007FD800FFFFD83D"))
    got, _ = open_render(lib, pdf, render=False)
    want = "A\u00e9" + FFFD * 6
    assert got == want, f"Identity-H fallback {got!r}, expected {want!r}"
    # An Identity-H code with a multi-character ToUnicode destination is
    # extracted in full.
    tu = to_unicode_cmap([(2, 0, 0xFFFF)], [(0x0001, 2, "fi"), (0x0002, 2, "\U0001F600")])
    pdf = type0_pdf(subtype="CIDFontType2", encoding=b"/Identity-H", to_unicode=tu,
                    cid_extra=b"/DW 500", content=content_show("000100020003"))
    got, _ = open_render(lib, pdf, render=False)
    assert got == "fi\U0001F600" + FFFD, f"multi-character fallback {got!r}"
    print("fallback Unicode OK: WinAnsi, Differences, Identity-H controls/surrogates, multi-char")


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: manual_fonts_advanced.py /path/to/libkret_pdf_engine.so")
    lib = mf.load_api(sys.argv[1])
    ttf = mf.TTF(mf.find_font())
    test_cid_type0_fontfile3(lib, ttf)
    test_cid_type0_cff(lib)
    test_custom_cmap_mixed(lib, ttf)
    test_fallback_unicode(lib)
    print("OK: advanced font tests passed")


if __name__ == "__main__":
    main()
