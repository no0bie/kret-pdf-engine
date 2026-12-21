#!/usr/bin/env python3
"""Regression test: PBIN text-block coalescing must not drop font changes.

Builds large multi-stream Flate pages so the parallel content-stream (PBIN)
path runs, with two self-contained Type 3 fonts of different glyph area.
Each text line switches between /F1 and /F2; every line must render with the
font its own Tf selects.  The parallel render must also equal the sequential
render of the same PDF.

Usage: python3 tests/pbin_font_change.py /path/to/libkret_pdf_engine.so
"""
import base64
import ctypes as C
import hashlib
import os
import random
import sys
import zlib

W, H = 600, 480          # page 300 x 240 pt, scale 2
PAGE_W, PAGE_H = 300, 240
PAD_N = 720000
POOL = random.Random(7).randbytes(10 * 1024 * 1024)
LINES = 8


class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double),
                ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


def load_api(lib_path):
    lib = C.CDLL(os.path.abspath(lib_path))
    lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.bp_open_memory.restype = C.c_void_p
    lib.bp_close.argtypes, lib.bp_close.restype = [C.c_void_p], None
    lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int,
                                   C.POINTER(RenderOpts), C.POINTER(C.c_uint8)]
    lib.bp_render_page.restype = C.c_int
    return lib


def pad(i):
    off = (i * 104729) % (len(POOL) - PAD_N - 1)
    return b"%" + base64.b64encode(POOL[off:off + PAD_N]) + b"\n"


def build_pdf(seq):
    p1 = b"1000 0 d0 0 0 1000 1000 re f\n"
    p2 = b"500 0 d0 250 0 500 1000 re f\n"
    f1 = (b"<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] "
          b"/FontMatrix [0.001 0 0 0.001 0 0] /CharProcs << /sq 6 0 R >> "
          b"/Encoding << /Type /Encoding /Differences [65 /sq] >> "
          b"/FirstChar 65 /LastChar 65 /Widths [1000] /Resources << >> >>")
    f2 = (b"<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] "
          b"/FontMatrix [0.001 0 0 0.001 0 0] /CharProcs << /sq 7 0 R >> "
          b"/Encoding << /Type /Encoding /Differences [65 /sq] >> "
          b"/FirstChar 65 /LastChar 65 /Widths [500] /Resources << >> >>")
    first = 8
    objs = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        b"", f1, f2,
        b"<< /Length %d >>\nstream\n" % len(p1) + p1 + b"endstream",
        b"<< /Length %d >>\nstream\n" % len(p2) + p2 + b"endstream",
    ]
    contents = b"[" + b" ".join(b"%d 0 R" % (first + i) for i in range(LINES)) + b"]"
    objs[2] = (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 240] "
               b"/Resources << /Font << /F1 4 0 R /F2 5 0 R >> >> /Contents "
               + contents + b" >>")
    for i in range(LINES):
        line = b"BT /%s 20 Tf 1 0 0 1 20 %d Tm (AAAA) Tj ET\n" % (seq[i], 204 - 26 * i)
        data = zlib.compress(line + pad(i), 1)
        assert len(data) >= 512 * 1024, len(data)
        objs.append(b"<< /Length %d /Filter /FlateDecode >>\nstream\n" % len(data)
                    + data + b"\nendstream")
    out = b"%PDF-1.4\n"
    offs = []
    for i, body in enumerate(objs, 1):
        offs.append(len(out))
        out += b"%d 0 obj\n" % i + body + b"\nendobj\n"
    xref = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
    for off in offs:
        out += b"%010d 00000 n \n" % off
    out += (b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, xref))
    assert sum(len(o.split(b"stream\n", 1)[1].split(b"\nendstream")[0])
               for o in objs[7:]) >= 4 * 1024 * 1024
    return out


def render(lib, pdf, threads):
    old = os.environ.get("KRET_PDF_MEM_MB")
    os.environ["KRET_PDF_MEM_MB"] = "512"
    try:
        err = C.create_string_buffer(256)
        doc = lib.bp_open_memory(pdf, len(pdf), err, len(err))
        assert doc, err.value
        try:
            opts = RenderOpts(threads, 0, 0.0, 0.0, 1.0, 1.0, 0xFFFFFFFF, None)
            buf = (C.c_uint8 * (W * H * 4))()
            assert lib.bp_render_page(doc, 0, W, H, C.byref(opts), buf) == 0
            return bytes(buf)
        finally:
            lib.bp_close(doc)
    finally:
        if old is None:
            os.environ.pop("KRET_PDF_MEM_MB", None)
        else:
            os.environ["KRET_PDF_MEM_MB"] = old


def line_inks(buf):
    out = []
    for i in range(LINES):
        y0 = 204 - 26 * i
        top, bot = (PAGE_H - (y0 + 20)) * 2, (PAGE_H - y0) * 2
        out.append(sum(1 for y in range(top, bot) for x in range(W)
                       if buf[(y * W + x) * 4] < 128))
    return out


def main():
    lib = load_api(sys.argv[1])
    all1 = render(lib, build_pdf([b"F1"] * LINES), 1)
    all2 = render(lib, build_pdf([b"F2"] * LINES), 1)
    ink1, ink2 = line_inks(all1), line_inks(all2)
    assert ink1[0] > 0 and ink2[0] > 0 and ink1[0] != ink2[0], (ink1, ink2)
    seqs = [
        [b"F1", b"F2"] * 4,
        [b"F2", b"F1"] * 4,
        [b"F1", b"F1", b"F2", b"F1", b"F1", b"F2", b"F2", b"F1"],
        [b"F2", b"F2", b"F1", b"F2", b"F2", b"F1", b"F1", b"F2"],
    ]
    for seq in seqs:
        pdf = build_pdf(seq)
        want = [ink1[i] if seq[i] == b"F1" else ink2[i] for i in range(LINES)]
        got_par = render(lib, pdf, 8)
        got_seq = render(lib, pdf, 1)
        assert got_par == got_seq, "PBIN render differs from sequential render"
        inks = line_inks(got_par)
        assert inks == want, f"font change not honored: {inks} != {want}"
        print(f"ok   {b''.join(seq).decode()} inks={inks} sha={hashlib.sha256(got_par).hexdigest()[:10]}")
    print("all PBIN font-change checks passed")


if __name__ == "__main__":
    main()
