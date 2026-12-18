#!/usr/bin/env python3
"""Tests for the optional bounded JBIG2 PDF decoder in src/bp_jbig2.c.

Builds the decoder twice in a temporary directory, directly with the C compiler
and without touching the project's build outputs or installing anything:

  * with -DBP_HAVE_JBIG2DEC, linked to the system jbig2dec, driven through
    ctypes to check packed 1-bit output, PDF polarity, JBIG2Globals, bounds and
    failure handling;
  * without that macro, proving the same API exists as a stub returning NULL and
    needs no jbig2dec at compile or link time.

The small JBIG2 fixtures are generated here: immediate generic regions use MMR
(G4) rows encoded with horizontal mode only, and the globals test uses a
one-glyph Huffman symbol dictionary referenced by a one-instance text region.
No third-party Python modules are needed. Run with `python3 tests/jbig2.py`.
"""
from concurrent.futures import ThreadPoolExecutor
import ctypes as C
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "bp_jbig2.c"
MAX_DIM = 65535
MAX_PIXELS = 1 << 28
MAX_OUTPUT = 32 * 1024 * 1024
MAX_INPUT = 64 * 1024 * 1024

# MMR (ITU-T T.6) terminating run codes, lengths 0..13. Test rows never need a
# run longer than 13 pixels, so makeup codes are deliberately absent.
_MMR_WHITE = (
    "00110101", "000111", "0111", "1000", "1011", "1100", "1110", "1111",
    "10011", "10100", "00111", "01000", "001000", "000011",
)
_MMR_BLACK = (
    "0000110111", "010", "11", "10", "011", "0011", "0010", "00011",
    "000101", "000100", "0000100", "0000101", "0000111", "00000100",
)


def _segment(number, seg_type, page, payload, refs=()):
    """One JBIG2 segment: header, referred-to segments, page association, body."""
    flags = seg_type & 0x3F
    if page > 0xFF:
        flags |= 0x40
    if len(refs) > 7:
        raise ValueError("test helper only encodes short reference counts")
    rtscarf = (len(refs) << 5) & 0xE0
    if not refs:
        ref_bytes = b""
    elif number <= 256:
        ref_bytes = bytes(refs)
    elif number <= 65536:
        ref_bytes = b"".join(struct.pack(">H", r) for r in refs)
    else:
        ref_bytes = b"".join(struct.pack(">I", r) for r in refs)
    pa = struct.pack(">I", page) if flags & 0x40 else bytes([page])
    return (struct.pack(">I", number) + bytes([flags, rtscarf]) + ref_bytes + pa +
            struct.pack(">I", len(payload)) + payload)


def _page_info(width, height):
    return struct.pack(">IIII", width, height, 0, 0) + bytes([0]) + struct.pack(">h", 0)


def _mmr_rows_bits(width, rows):
    """Encode each row independently as a sequence of T.6 horizontal-mode blocks."""
    bits = []
    for row in rows:
        pos = 0
        while pos < width:
            white = 0
            while pos < width and row[pos] == "0":
                white += 1
                pos += 1
            black = 0
            while pos < width and row[pos] == "1":
                black += 1
                pos += 1
            if white >= len(_MMR_WHITE) or black >= len(_MMR_BLACK):
                raise ValueError("test MMR encoder only supports runs up to 13 pixels")
            bits.append("001")  # horizontal mode
            bits.append(_MMR_WHITE[white])
            bits.append(_MMR_BLACK[black])
    bitstr = "".join(bits)
    bitstr += "0" * ((-len(bitstr)) % 8)
    return int(bitstr, 2).to_bytes(len(bitstr) // 8, "big") if bitstr else b""


def make_mmr_page(width, rows):
    """Embedded JBIG2 stream: page info, immediate generic region (MMR), end page."""
    height = len(rows)
    if width <= 0 or height == 0:
        raise ValueError("empty fixture")
    for row in rows:
        if len(row) != width or any(ch not in "01" for ch in row):
            raise ValueError("bad test row")
    mmr = _mmr_rows_bits(width, rows)
    region_info = struct.pack(">IIII", width, height, 0, 0) + bytes([0])  # OR composition
    region_flags = bytes([1])  # MMR = 1
    region = _segment(1, 38, 1, region_info + region_flags + mmr)
    return (_segment(0, 48, 1, _page_info(width, height)) + region +
            _segment(2, 49, 1, b""))


def expected_pdf_bits(width, rows):
    """PDF 1-bit samples: row-aligned, MSB first, 0=black, 1=white, tail bits 0."""
    stride = (width + 7) // 8
    tail = stride * 8 - width
    full_mask = (1 << (8 * stride)) - 1
    tail_mask = 0xFF if tail == 0 else (0xFF << tail) & 0xFF
    out = bytearray()
    for row in rows:
        raw = int(row, 2) << tail  # what jbig2dec stores: 1 = foreground/black
        packed = (~raw) & full_mask  # PDF samples invert that: 0 = black
        data = bytearray(packed.to_bytes(stride, "big"))
        data[-1] &= tail_mask
        out += data
    return bytes(out)


VALID_WIDTH = 13
VALID_ROWS = [
    "0000000000000",
    "0000011111000",
    "0011100001110",
    "1111111111111",
]
VALID_HEIGHT = len(VALID_ROWS)
VALID_PAGE = make_mmr_page(VALID_WIDTH, VALID_ROWS)
VALID_EXPECTED = expected_pdf_bits(VALID_WIDTH, VALID_ROWS)

# A global symbol dictionary (segment 10, page association 0) holding one
# 3x3 glyph, rows 010 / 111 / 010. Huffman coded (SDHUFF=1, default tables,
# one new and one exported symbol, uncompressed collective 3-byte bitmap).
GLOBAL_SYMBOLS = bytes.fromhex(
    "0000000a" "00" "00" "00" "00000012"
    "0001" "00000001" "00000001" "dc3f0040e0400040"
)

# Page stream referencing that dictionary from a one-instance Huffman text
# region: page info 13x4, text region segment 1 (one 3x3 glyph at 0,0 using
# global segment 10), end of page. The glyph covers page pixels:
#   rows 0..2 at x 0..2 = 010, 111, 010; the rest of the page stays default 0.
GLOBAL_PAGE_TEXT = bytes.fromhex(
    # page information segment 0, 13x4
    "00000000300001000000130000000d000000040000000000000000000000"
    # text region segment 1, referring to global segment 10
    "0000000106200a010000002d0000000d000000040000000000000000000011"
    "0000000000010100000000000000000000000000000000000004"
    # end-of-page segment 2
    "0000000231000100000000"
)
GLOBAL_EXPECTED = bytes.fromhex("bff81ff8bff8fff8")


def _pkg_config(args, fallback):
    try:
        out = subprocess.check_output(["pkg-config", *args, "jbig2dec"],
                                      stderr=subprocess.DEVNULL, text=True).strip()
        return out or fallback
    except (OSError, subprocess.CalledProcessError):
        return fallback


def build_library(tmpdir, enabled):
    cc = shlex.split(os.environ.get("CC", "cc"))
    shared = "-dynamiclib" if sys.platform == "darwin" else "-shared"
    out = tmpdir / ("libbp_jbig2_decoder.dylib" if enabled else "libbp_jbig2_stub.dylib") \
        if sys.platform == "darwin" else tmpdir / ("libbp_jbig2_decoder.so" if enabled else "libbp_jbig2_stub.so")
    cmd = cc + ["-std=c11", "-fPIC", shared, "-Wall", "-Wextra",
                "-I", str(ROOT / "include"), "-I", str(ROOT / "src")]
    if enabled:
        cflags = os.environ.get("JBIG2DEC_CFLAGS")
        if cflags is None:
            cflags = _pkg_config(["--cflags"], "")
        libs = os.environ.get("JBIG2DEC_LIBS")
        if libs is None:
            libs = _pkg_config(["--libs"], "-ljbig2dec")
        cmd += ["-DBP_HAVE_JBIG2DEC", *shlex.split(cflags), str(SRC),
                *shlex.split(libs), "-o", str(out)]
    else:
        cmd += [str(SRC), "-o", str(out)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError("compiler failed:\n  %s\n%s\n%s" %
                           (" ".join(cmd), proc.stdout, proc.stderr))
    return out


class Decoder:
    def __init__(self, path):
        self.cdll = C.CDLL(str(path))
        self.fn = self.cdll.bp_jbig2_decode
        self.fn.argtypes = [C.c_char_p, C.c_size_t, C.c_int, C.c_int,
                            C.c_char_p, C.c_size_t]
        self.fn.restype = C.c_void_p
        self.free = C.CDLL(None).free
        self.free.argtypes = [C.c_void_p]
        self.free.restype = None

    def call(self, data, length, width, height, globals_=None, globals_len=0):
        """Raw call for bad-argument tests; returns the pointer as an int or None."""
        ptr = self.fn(data, length, width, height, globals_, globals_len)
        return int(ptr) if ptr else None

    def decode(self, data, width, height, globals_=None):
        """Call with bytes lengths inferred; returns an owned copied result or None."""
        data_len = len(data) if data is not None else 0
        globals_len = len(globals_) if globals_ is not None else 0
        ptr = self.fn(data, data_len, width, height, globals_, globals_len)
        if not ptr:
            return None
        stride = (width + 7) // 8
        try:
            return C.string_at(ptr, stride * height)
        finally:
            self.free(ptr)


def test_absent_stub(stub):
    assert stub.decode(VALID_PAGE, VALID_WIDTH, VALID_HEIGHT) is None
    assert stub.decode(None, 0, 0) is None
    assert stub.decode(GLOBAL_PAGE_TEXT, 13, 4, GLOBAL_SYMBOLS) is None
    assert stub.call(VALID_PAGE, len(VALID_PAGE), VALID_WIDTH, VALID_HEIGHT) is None


def test_packed_1bit_output(dec):
    cases = [
        (VALID_WIDTH, VALID_ROWS),  # width not a multiple of 8
        (8, ["01011010", "00000000", "11111111"]),  # exact byte width
        (9, ["101010101", "000011111"]),  # one bit into the second byte
        (7, ["1111111", "0000000"]),  # sub-byte rows
        (1, ["1"]),  # single pixel, seven zero tail bits
        (13, ["1010101010101", "0101010101010"]),
    ]
    for width, rows in cases:
        page = make_mmr_page(width, rows)
        got = dec.decode(page, width, len(rows))
        want = expected_pdf_bits(width, rows)
        assert got == want, "packed output mismatch for %dx%d: got %r want %r" % (
            width, len(rows), got, want)


def test_chunked_large_stream(dec):
    # 60,000 all-white MMR rows encode to about 139 KiB, more than two 64 KiB
    # feed chunks, so this exercises jbig2dec feeding across chunk boundaries.
    rows = ["0" * 13] * 60000
    page = make_mmr_page(13, rows)
    assert len(page) > 2 * 64 * 1024
    got = dec.decode(page, 13, len(rows))
    assert got == expected_pdf_bits(13, rows)


def test_globals_support(dec):
    got = dec.decode(GLOBAL_PAGE_TEXT, 13, 4, GLOBAL_SYMBOLS)
    assert got == GLOBAL_EXPECTED, "globals fixture decoded as %r" % (got,)

    # The page's text region refers only to symbol dictionary segment 10 in the
    # global stream, so it cannot produce the glyph without usable globals.
    assert dec.decode(GLOBAL_PAGE_TEXT, 13, 4) is None
    assert dec.decode(GLOBAL_PAGE_TEXT, 13, 4, b"") is None
    assert dec.decode(GLOBAL_PAGE_TEXT, 13, 4, b"not a jbig2 stream") is None
    assert dec.decode(GLOBAL_PAGE_TEXT, 13, 4, GLOBAL_SYMBOLS[:8]) is None
    assert dec.decode(GLOBAL_PAGE_TEXT, 13, 4, GLOBAL_SYMBOLS[:-4]) is None

    # Non-NULL globals with zero length means absent. NULL with nonzero length is
    # invalid even for a page that does not need global segments.
    assert dec.call(GLOBAL_PAGE_TEXT, len(GLOBAL_PAGE_TEXT), 13, 4, b"x", 0) is None
    assert dec.call(GLOBAL_PAGE_TEXT, len(GLOBAL_PAGE_TEXT), 13, 4, None, 1) is None
    assert dec.call(VALID_PAGE, len(VALID_PAGE), VALID_WIDTH, VALID_HEIGHT, None, 1) is None

    # Supplying globals must not disturb an otherwise self-contained page.
    assert dec.decode(VALID_PAGE, VALID_WIDTH, VALID_HEIGHT, GLOBAL_SYMBOLS) == VALID_EXPECTED


def test_dimension_mismatch(dec):
    # The page information segment says 13x4. Widths that share the same packed
    # byte stride (12, 14) and larger/smaller requests must all be rejected, not
    # silently cropped or padded.
    for width, height in [(12, 4), (14, 4), (8, 4), (16, 4), (13, 3), (13, 5)]:
        assert dec.decode(VALID_PAGE, width, height) is None, (width, height)
    # Same rule for the text-region/globals fixture.
    assert dec.decode(GLOBAL_PAGE_TEXT, 12, 4, GLOBAL_SYMBOLS) is None


def test_bad_arguments(dec):
    page = VALID_PAGE
    plen = len(page)
    assert dec.call(None, 0, VALID_WIDTH, VALID_HEIGHT) is None
    assert dec.call(None, plen, VALID_WIDTH, VALID_HEIGHT) is None
    assert dec.call(page, 0, VALID_WIDTH, VALID_HEIGHT) is None
    assert dec.call(b"", 0, VALID_WIDTH, VALID_HEIGHT) is None

    for width, height in [(0, 4), (-1, 4), (13, 0), (13, -1),
                          (MAX_DIM + 1, 1), (1, MAX_DIM + 1),
                          (1 << 30, 1), (1, 1 << 30),
                          (2147483647, 2147483647), (65535, 65535),
                          (MAX_DIM, 4097),  # bytes exceed output cap
                          (1, MAX_OUTPUT + 1),  # pixel count fits, byte count does not
                          (2, MAX_OUTPUT + 1),
                          (32768, 8193)]:  # 2^28 pixels just over cap and > 32 MiB packed
        assert dec.call(page, plen, width, height) is None, (width, height)

    size_max = (1 << (8 * C.sizeof(C.c_size_t))) - 1
    assert dec.call(page, MAX_INPUT + 1, VALID_WIDTH, VALID_HEIGHT) is None
    assert dec.call(page, size_max, VALID_WIDTH, VALID_HEIGHT) is None
    assert dec.call(page, plen, VALID_WIDTH, VALID_HEIGHT, b"g", MAX_INPUT + 1) is None
    assert dec.call(page, plen, VALID_WIDTH, VALID_HEIGHT, b"g", size_max) is None


def test_malformed_and_truncated(dec):
    bad_streams = [
        b"\x00",
        b"\x00" * 11,
        b"\xff" * 64,
        VALID_PAGE[:6],   # inside the first segment header
        VALID_PAGE[:22],  # page info header plus part of page info data
        VALID_PAGE[:29],  # page info one byte short, so no page is created
    ]
    for blob in bad_streams:
        assert dec.decode(blob, VALID_WIDTH, VALID_HEIGHT) is None, len(blob)

    # A globals stream cut before its segment header completes yields no symbol
    # dictionary and the dependent page must fail cleanly.
    assert dec.decode(GLOBAL_PAGE_TEXT, 13, 4, GLOBAL_SYMBOLS[:8]) is None


def test_decoder_memory_is_bounded(dec):
    # The caller asks for a small allowed output (13x4), but the stream's page
    # information segment claims a 65535x65535 page, whose raw bitmap would need
    # 512 MiB. The decoder's 256 MiB allocator must refuse it and return NULL
    # instead of letting the stream choose the allocation size.
    hostile = (_segment(0, 48, 1, _page_info(MAX_DIM, MAX_DIM)) +
               _segment(1, 49, 1, b""))
    assert dec.decode(hostile, 13, 4) is None


def test_concurrent_calls(dec):
    jobs = []
    for i in range(16):
        if i % 2:
            jobs.append((GLOBAL_PAGE_TEXT, 13, 4, GLOBAL_SYMBOLS, GLOBAL_EXPECTED))
        else:
            jobs.append((VALID_PAGE, VALID_WIDTH, VALID_HEIGHT, None, VALID_EXPECTED))

    def run(job):
        return dec.decode(job[0], job[1], job[2], job[3])

    with ThreadPoolExecutor(max_workers=4) as pool:
        results = list(pool.map(run, jobs))
    for job, got in zip(jobs, results):
        assert got == job[4], "concurrent decode mismatch"


def main():
    with tempfile.TemporaryDirectory(prefix="bp_jbig2_test_") as td:
        tmpdir = Path(td)
        dec = Decoder(build_library(tmpdir, enabled=True))
        stub = Decoder(build_library(tmpdir, enabled=False))

        tests = [
            ("packed 1-bit output and PDF polarity", test_packed_1bit_output),
            ("chunked input over 64 KiB", test_chunked_large_stream),
            ("JBIG2Globals support and absence handling", test_globals_support),
            ("page dimension mismatch", test_dimension_mismatch),
            ("invalid arguments and size caps", test_bad_arguments),
            ("malformed and truncated streams", test_malformed_and_truncated),
            ("decoder memory bound", test_decoder_memory_is_bounded),
            ("concurrent calls", test_concurrent_calls),
        ]
        for name, fn in tests:
            fn(dec)
            print("ok:", name)
        test_absent_stub(stub)
        print("ok: absent-jbig2dec stub")
    print("PASS: %d JBIG2 decoder tests" % (len(tests) + 1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
