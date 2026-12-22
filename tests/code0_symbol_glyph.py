#!/usr/bin/env python3
"""Code 0 of a simple font is a character code, not "no glyph".

A simple font may select a real glyph with byte 0x00: TeX's CMEX10 reaches
parenleftbig (and parenrightbig) through code 0, and CMSY10 reaches minus
through code 0, using the font's own Adobe Custom encoding.  When the PDF's
/ToUnicode maps that same code to U+FFFD (a placeholder written by the
producer because the glyph has no Unicode value), the Unicode lookup misses
and the engine has to fall back to the raw code.  The embedded-font lookup
used to skip the raw-code step whenever code == 0, so it found no glyph,
returned false, and the raster fallback painted a replacement tofu box over
the real character.

The fixture is a synthetic Type1 font whose built-in encoding maps code 0 to
/filledbox (a solid 700 x 700 square, advance 700) and whose PDF /ToUnicode
maps <00> to <FFFD>.  The page draws byte 0 at 100 pt, so the real glyph is a
solid 70 x 70 px square from (50, 80) to (119, 149) on the 200 x 200 page.
A tofu outline has the same outer box in the fallback raster font but leaves
the interior empty: before the fix the region centred on the glyph held about
930 dark pixels, after the fix 4900.

Run:  python3 tests/code0_symbol_glyph.py [LIB]
      KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/code0_symbol_glyph.py
"""

import ctypes as C
import os
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from zero_caps import Engine  # noqa: E402

PAGE = 200
SIDE = 70
X0, Y0 = 50, 80  # device-pixel corner of the 70 x 70 pt glyph box
C1, C2 = 52845, 22719


def _encrypt(data, r=55665):
    """Type1 eexec encryption (plain -> cipher), starting at r = 55665."""
    out = bytearray()
    for p in data:
        c = p ^ (r >> 8)
        out.append(c & 0xFF)
        r = ((c + r) * C1 + C2) & 0xFFFF
    return bytes(out)


def _num(n):
    """Type1 charstring integer encoding."""
    if 0 <= n <= 107:
        return bytes([139 + n])
    if 108 <= n <= 1131:
        v = n - 108
        return bytes([247 + (v >> 8), v & 0xFF])
    if -1131 <= n <= -108:
        v = -n - 108
        return bytes([251 + (v >> 8), v & 0xFF])
    raise ValueError(n)


def _cs(*ops):
    out = b""
    for o in ops:
        out += _num(o) if isinstance(o, int) else o
    return out


HSBW, RMOVETO, RLINETO = b"\x0d", b"\x15", b"\x05"
CLOSEPATH, ENDCHAR = b"\x09", b"\x0e"

# .notdef: an empty glyph (hsbw 0 0, endchar).  filledbox: hsbw 0 700,
# rmoveto 0 0, four rlineto sides of 700, closepath, endchar.  lenIV -1
# stores the charstrings without the 4-byte length/IV prefix.
NOTDEF = _cs(0, 0, HSBW, ENDCHAR)
FILLEDBOX = _cs(0, 700, HSBW, 0, 0, RMOVETO,
                700, 0, RLINETO, 0, 700, RLINETO, -700, 0, RLINETO,
                0, -700, RLINETO, CLOSEPATH, ENDCHAR)


def type1_font():
    """PFA program: code 0 is /filledbox in the font's own encoding."""
    clear = (
        "%!PS-AdobeFont-1.0: TinySym 1.000\n"
        "11 dict begin\n"
        "/FontName /TinySym def\n"
        "/PaintType 0 def\n"
        "/FontType 1 def\n"
        "/FontMatrix [0.001 0 0 0.001 0 0] readonly def\n"
        "/FontBBox {0 0 700 700} readonly def\n"
        "/Encoding 256 array\n"
        "0 1 255 {1 index exch /.notdef put} for\n"
        "dup 0 /filledbox put\n"
        "readonly def\n"
        "currentdict end\n"
        "currentfile eexec\n"
    ).encode("ascii")
    priv = b"dup /Private 8 dict dup begin\n"
    priv += b"/lenIV -1 def\n"
    priv += b"/BlueValues [] def\n/MinFeature {16 16} def\n"
    priv += b"/Subrs 0 array def\n"
    priv += b"/CharStrings 2 dict dup begin\n"
    priv += b"/.notdef %d RD " % len(NOTDEF) + NOTDEF + b" ND\n"
    priv += b"/filledbox %d RD " % len(FILLEDBOX) + FILLEDBOX + b" ND\n"
    priv += b"end end readonly put\nreadonly put\nnoaccess put\n"
    priv += b"dup /FontName get exch definefont pop\n"
    priv += b"mark currentfile closefile\n"
    enc = _encrypt(bytes([0x11, 0x22, 0x33, 0x44]) + priv)
    tail = (b"0" * 64 + b"\n") * 8 + b"cleartomark\n"
    return clear + enc + b"\n" + tail


def make_pdf():
    prog = type1_font()
    content = zlib.compress(b"BT /F1 100 Tf 50 50 Td (\\000) Tj ET\n")
    bf = (
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\n"
        "begincmap\n"
        "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
        "1 beginbfchar\n<00> <FFFD>\nendbfchar\n"
        "endcmap\nCMapName currentdict /CMap defineresource pop\n"
        "end\nend\n"
    ).encode("ascii")
    objs = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] "
         "/Resources << /Font << /F1 4 0 R >> >> /Contents 8 0 R >>"
         % (PAGE, PAGE)).encode("ascii"),
        (b"<< /Type /Font /Subtype /Type1 /BaseFont /TinySym "
         b"/FontDescriptor 5 0 R /FirstChar 0 /LastChar 0 /Widths [700] "
         b"/ToUnicode 7 0 R >>"),
        (b"<< /Type /FontDescriptor /FontName /TinySym /Flags 4 "
         b"/FontBBox [0 0 700 700] /ItalicAngle 0 /Ascent 700 /Descent 0 "
         b"/CapHeight 700 /StemV 80 /FontFile 6 0 R >>"),
        b"<< /Length %d >>\nstream\n" % len(prog) + prog + b"\nendstream",
        b"<< /Length %d >>\nstream\n" % len(bf) + bf + b"\nendstream",
        b"<< /Length %d /Filter /FlateDecode >>\nstream\n" % len(content)
        + content + b"\nendstream",
    ]
    pdf = bytearray(b"%PDF-1.7\n")
    offs = []
    for i, o in enumerate(objs, 1):
        offs.append(len(pdf))
        pdf += b"%d 0 obj\n" % i + o + b"\nendobj\n"
    xref = len(pdf)
    pdf += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
    for off in offs:
        pdf += b"%010d 00000 n \n" % off
    pdf += (b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, xref))
    return bytes(pdf)


def main(argv):
    lib = argv[1] if len(argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        print("usage: python3 tests/code0_symbol_glyph.py /path/to/libkret_pdf_engine.so",
              file=sys.stderr)
        return 2
    engine = Engine(lib)
    print("code0_symbol_glyph: engine %s" % engine.version())
    buf = engine.render(make_pdf(), PAGE, PAGE)[0]

    def dark(x, y):
        return buf[(y * PAGE + x) * 4] < 128

    region = sum(dark(x, y) for y in range(Y0, Y0 + SIDE) for x in range(X0, X0 + SIDE))
    outside = sum(
        1 for y in range(0, PAGE, 3) for x in range(0, PAGE, 3)
        if not (X0 <= x < X0 + SIDE and Y0 <= y < Y0 + SIDE) and dark(x, y)
    )
    cx, cy = X0 + SIDE // 2, Y0 + SIDE // 2
    checks = [
        ("centre of code-0 glyph is filled (not a tofu outline)", dark(cx, cy)),
        ("70x70 pt solid box covers its 4900 px region (got %d)" % region,
         region >= 4500),
        ("no ink outside the glyph box (got %d)" % outside, outside == 0),
    ]
    ok = True
    for label, passed in checks:
        print("  %s %s" % ("ok  " if passed else "FAIL", label))
        ok = ok and passed
    print("%d checks passed, %d failed" % (sum(1 for _, p in checks if p),
                                           sum(1 for _, p in checks if not p)))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
