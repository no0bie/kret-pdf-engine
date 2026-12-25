#!/usr/bin/env python3
"""Regression test for the bounded JPEG 2000 (/JPXDecode) decoder in src/bp_jpx.c.

Usage:
    python3 tests/jpx.py                        compile src/bp_jpx.c and test it
    python3 tests/jpx.py /path/to/lib.so        test an already built shared library
    python3 tests/jpx.py --stub [lib.so]        check only the no-OpenJPEG stub contract

With no library argument the script compiles src/bp_jpx.c into a temporary
directory twice, once with -DBP_HAVE_OPENJPEG and libopenjp2 and once without
it as the stub, then calls bp_jpx_decode() through ctypes. The test needs a C
compiler, pkg-config (to locate libopenjp2) and ctypes; it needs no Python
imaging packages at run time. Every tested library is first asked
bp_jpx_available(): the stub must report 0 and return NULL for every valid
fixture, while the OpenJPEG build must report 1 and pass the full decode suite.
An enabled build that reports 0, fails to compile, or returns NULL is a test
failure, not a skip. If libopenjp2 cannot be found, the OpenJPEG suite is
skipped with a notice and only the stub contract is checked. With --stub and
no library, only the stub build is compiled and tested.

Fixtures are embedded as base64 so the test is deterministic and self-contained.
They were generated once from deterministic pixel patterns with Pillow 12.2
(OpenJPEG encoder) and opj_compress 2.5.4:
  * rgb.jp2, rgb.j2k     8x6 lossless RGB, JP2 file format and raw J2K codestream
  * gray.jp2, gray.j2k   8x6 lossless 8-bit grayscale
  * cmyk.jp2, cmyk.j2k   8x6 lossless 4-component CMYK in C, M, Y, K order
  * gray16.jp2           8x6 lossless 16-bit grayscale (bpc 16)
  * rgb_lossy.jp2        8x6 irreversible 9-7 encoding at 20:1
  * big_tiles.jp2        48x32 lossless RGB, 16x16 tiles (3x2 tile grid)
  * yuv420.jp2           16x16 raw YUV 4:2:0 compressed with opj_compress, SYCC
                         colour space with 2x2 subsampled chroma components
  * rgba.jp2             8x6 sRGB with an alpha channel (must be rejected)
  * g4.jp2               8x6 4-bit unsigned grayscale (precision expansion)
  * gs.jp2               8x6 8-bit signed grayscale (signed-to-unsigned offset)
"""
import argparse
import base64
import ctypes as C
import os
import random
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

W, H = 8, 6
ROOT = Path(__file__).resolve().parent.parent
MAX_DIM = 65535
MAX_PIXELS = 134217728
INT_MAX = 2**31 - 1


def _b64(text):
    return base64.b64decode("".join(text.split()))


FIXTURES = {
    "rgb.jp2": _b64(
"""\
AAAADGpQICANCocKAAAAFGZ0eXBqcDIgAAAAAGpwMiAAAAAtanAyaAAAABZpaGRyAAAABgAAAAgA
AwcHAAAAAAAPY29scgEAAAAAABAAAADYanAyY/9P/1EALwAAAAAACAAAAAYAAAAAAAAAAAAAAAgA
AAAGAAAAAAAAAAAAAwcBAQcBAQcBAf9SAAwAAAABAAIEBAAB/1wACkBASEhQSEhQ/2QAJQABQ3Jl
YXRlZCBieSBPcGVuSlBFRyB2ZXJzaW9uIDIuNS40/5AACgAAAAAAWgAB/5PfgCAJXD2H34AgBpFb
Od+AKAfPl6Jxx9oIAA0C/3+gPhDACP9/w+oDgHQQDQBTCMHzhAAb7ad/ofUCAAy/KB7B84OD5wgb
9boMvygd/9k=
"""),
    "rgb.j2k": _b64(
"""\
/0//UQAvAAAAAAAIAAAABgAAAAAAAAAAAAAACAAAAAYAAAAAAAAAAAADBwEBBwEBBwEB/1IADAAA
AAEAAgQEAAH/XAAKQEBISFBISFD/ZAAlAAFDcmVhdGVkIGJ5IE9wZW5KUEVHIHZlcnNpb24gMi41
LjT/kAAKAAAAAABaAAH/k9+AIAlcPYffgCAGkVs534AoB8+XonHH2ggADQL/f6A+EMAI/3/D6gOA
dBANAFMIwfOEABvtp3+h9QIADL8oHsHzg4PnCBv1ugy/KB3/2Q==
"""),
    "gray.jp2": _b64(
"""\
AAAADGpQICANCocKAAAAFGZ0eXBqcDIgAAAAAGpwMiAAAAAtanAyaAAAABZpaGRyAAAABgAAAAgA
AQcHAAAAAAAPY29scgEAAAAAABEAAAC6anAyY/9P/1EAKQAAAAAACAAAAAYAAAAAAAAAAAAAAAgA
AAAGAAAAAAAAAAAAAQcBAf9SAAwAAAABAAIEBAAB/1wACkBASEhQSEhQ/2QAJQABQ3JlYXRlZCBi
eSBPcGVuSlBFRyB2ZXJzaW9uIDIuNS40/5AACgAAAAAAQgAB/5PfgCgHt+wencPqBYB0KD6gMA2i
HdBfBX8Le3/D6gafgDR+AIAZyHM6Cn8hehmLhWMZ0/9//9k=
"""),
    "gray.j2k": _b64(
"""\
/0//UQApAAAAAAAIAAAABgAAAAAAAAAAAAAACAAAAAYAAAAAAAAAAAABBwEB/1IADAAAAAEAAgQE
AAH/XAAKQEBISFBISFD/ZAAlAAFDcmVhdGVkIGJ5IE9wZW5KUEVHIHZlcnNpb24gMi41LjT/kAAK
AAAAAABCAAH/k9+AKAe37B6dw+oFgHQoPqAwDaId0F8Ffwt7f8PqBp+ANH4AgBnIczoKfyF6GYuF
YxnT/3//2Q==
"""),
    "cmyk.jp2": _b64(
"""\
AAAADGpQICANCocKAAAAFGZ0eXBqcDIgAAAAAGpwMiAAAAAtanAyaAAAABZpaGRyAAAABgAAAAgA
BAcHAAAAAAAPY29scgEAAAAAAAwAAADyanAyY/9P/1EAMgAAAAAACAAAAAYAAAAAAAAAAAAAAAgA
AAAGAAAAAAAAAAAABAcBAQcBAQcBAQcBAf9SAAwAAAABAAIEBAAB/1wACkBASEhQSEhQ/2QAJQAB
Q3JlYXRlZCBieSBPcGVuSlBFRyB2ZXJzaW9uIDIuNS40/5AACgAAAAAAcQAB/5PfgCgI9/ho79+A
KAaUC11P34AoB4FS17jPtBQB3neDR8HzggANAKAdBAjA+QEADQDB84OAIQAOC38BwPkBgBv1t6D5
wgAMvygdwHwhQHwhgBv1DL8vwHwhwPkCABzzvw4/LQ//2Q==
"""),
    "cmyk.j2k": _b64(
"""\
/0//UQAyAAAAAAAIAAAABgAAAAAAAAAAAAAACAAAAAYAAAAAAAAAAAAEBwEBBwEBBwEBBwEB/1IA
DAAAAAEAAgQEAAH/XAAKQEBISFBISFD/ZAAlAAFDcmVhdGVkIGJ5IE9wZW5KUEVHIHZlcnNpb24g
Mi41LjT/kAAKAAAAAABxAAH/k9+AKAj3+Gjv34AoBpQLXU/fgCgHgVLXuM+0FAHed4NHwfOCAA0A
oB0ECMD5AQANAMHzg4AhAA4LfwHA+QGAG/W3oPnCAAy/KB3AfCFAfCGAG/UMvy/AfCHA+QIAHPO/
Dj8tD//Z
"""),
    "gray16.jp2": _b64(
"""\
AAAADGpQICANCocKAAAAFGZ0eXBqcDIgAAAAAGpwMiAAAAAtanAyaAAAABZpaGRyAAAABgAAAAgA
AQ8HAAAAAAAPY29scgEAAAAAABEAAAC7anAyY/9P/1EAKQAAAAAACAAAAAYAAAAAAAAAAAAAAAgA
AAAGAAAAAAAAAAAAAQ8BAf9SAAwAAAABAAIEBAAB/1wACkCAiIiQiIiQ/2QAJQABQ3JlYXRlZCBi
eSBPcGVuSlBFRyB2ZXJzaW9uIDIuNS40/5AACgAAAAAAQwAB/5Pf+JBQB6tfTdatdlfwgcH/QAFg
H7AYDPohDJYIV1LA/wBoP/AAkBv19E7esAy9iEZ9HPvuV//Z
"""),
    "rgb_lossy.jp2": _b64(
"""\
AAAADGpQICANCocKAAAAFGZ0eXBqcDIgAAAAAGpwMiAAAAAtanAyaAAAABZpaGRyAAAABgAAAAgA
AwcHAAAAAAAPY29scgEAAAAAABAAAACxanAyY/9P/1EALwAAAAAACAAAAAYAAAAAAAAAAAAAAAgA
AAAGAAAAAAAAAAAAAwcBAQcBAQcBAf9SAAwAAAABAAIEBAAA/1wAEUJfUlAFUAVQR1fTV9NXYv9k
ACUAAUNyZWF0ZWQgYnkgT3BlbkpQRUcgdmVyc2lvbiAyLjUuNP+QAAoAAAAAACwAAf+Tx+QGCSyH
x4MGZaLHwCAHgbvqwiAM9oDCIA0BgICA/9k=
"""),
    "big_tiles.jp2": _b64(
"""\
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
u3TlHxt5wMZ//3//f//Z
"""),
    "yuv420.jp2": _b64(
"""\
AAAADGpQICANCocKAAAAFGZ0eXBqcDIgAAAAAGpwMiAAAAAtanAyaAAAABZpaGRyAAAAEAAAABAA
AwcHAAAAAAAPY29scgEAAAAAABIAAADSanAyY/9P/1EALwAAAAAAEAAAABAAAAAAAAAAAAAAABAA
AAAQAAAAAAAAAAAAAwcBAQcCAgcCAv9SAAwAAAABAAIEBAAB/1wACkBASEhQSEhQ/2QAJQABQ3Jl
YXRlZCBieSBPcGVuSlBFRyB2ZXJzaW9uIDIuNS40/5AACgAAAAAAVAAB/5PfgEgRYjT5Vf2x8pXD
5wgNAf9/w+cIBkcA48PqBQAiGghdf8D5AQANAaB8gMALPX/B84QANqGZz8B8IYAiGg+gPhDAA3/f
/9k=
"""),
    "rgba.jp2": _b64(
"""\
AAAADGpQICANCocKAAAAFGZ0eXBqcDIgAAAAAGpwMiAAAABPanAyaAAAABZpaGRyAAAABgAAAAgA
BAcHAAAAAAAPY29scgEAAAAAABAAAAAiY2RlZgAEAAAAAAABAAEAAAACAAIAAAADAAMAAQAAAAAA
+2pwMmP/T/9RADIAAAAAAAgAAAAGAAAAAAAAAAAAAAAIAAAABgAAAAAAAAAAAAQHAQEHAQEHAQEH
AQH/UgAMAAAAAQACBAQAAf9cAApAQEhIUEhIUP9kACUAAUNyZWF0ZWQgYnkgT3BlbkpQRUcgdmVy
c2lvbiAyLjUuNP+QAAoAAAAAAHoAAf+T34AgCVw9h9+AIAaRWznfgCgHz5eicd+AKAeK9iq1x9oI
AA0C/3+gPhDACP9/w+oDgHQQDQBTCMPqA4AhAA0AUwjB84QAG+2nf6H1AgAMvygewfODg+cIG/W6
DL8oHcHzg4HyBAAb9boMvygf/9k=
"""),
    "g4.jp2": _b64(
"""\
AAAADGpQICANCocKAAAAFGZ0eXBqcDIgAAAAAGpwMiAAAAAtanAyaAAAABZpaGRyAAAABgAAAAgA
AQMHAAAAAAAPY29scgEAAAAAABEAAACUanAyY/9P/1EAKQAAAAAACAAAAAYAAAAAAAAAAAAAAAgA
AAAGAAAAAAAAAAAAAQMBAf9SAAwAAAABAAEEBAAB/1wAB0AgKCgw/2QAJQABQ3JlYXRlZCBieSBP
cGVuSlBFRyB2ZXJzaW9uIDIuNS40/5AACgAAAAAAHwAB/5PfIGAGpdqp92TBFBEAG98Mv//Z
"""),
    "gs.jp2": _b64(
"""\
AAAADGpQICANCocKAAAAFGZ0eXBqcDIgAAAAAGpwMiAAAAAtanAyaAAAABZpaGRyAAAABgAAAAgA
AYcHAAAAAAAPY29scgEAAAAAABEAAAC0anAyY/9P/1EAKQAAAAAACAAAAAYAAAAAAAAAAAAAAAgA
AAAGAAAAAAAAAAAAAYcBAf9SAAwAAAABAAEEBAAB/1wAB0BASEhQ/2QAJQABQ3JlYXRlZCBieSBP
cGVuSlBFRyB2ZXJzaW9uIDIuNS40/5AACgAAAAAAPwAB/5PfgHAV08UiOcAYhkl+uG9S78/ALj7Q
iH2ggBLImRxV6G0Rf4/nFeRD0ZsPh5kQSN9n/9k=
"""),
}


# ---------------------------------------------------------------------------
# Reference pixel patterns (the data the fixtures were encoded from)
# ---------------------------------------------------------------------------

def rgb_reference():
    return bytes(v for y in range(H) for x in range(W)
                 for v in ((x * 30) % 256, (y * 40) % 256, ((x + y) * 20) % 256))


def gray_reference():
    return bytes((x * 17 + y * 31) % 256 for y in range(H) for x in range(W))


def cmyk_reference():
    return bytes(v for y in range(H) for x in range(W)
                 for v in ((x * 10) % 256, (y * 20) % 256, ((x + y) * 5) % 256,
                           (250 - x * 7 - y * 9) % 256))


def gray16_reference():
    full = [(x * 3000 + y * 7777) % 65536 for y in range(H) for x in range(W)]
    return bytes(v >> 8 for v in full)  # 16-bit samples are truncated to their top byte


def big_tiles_reference():
    w, h = 48, 32
    return bytes(v for y in range(h) for x in range(w)
                 for v in ((x * 5 + y * 3) % 256, (y * 7 + x * 2) % 256,
                           (x * 11 + y * 13) % 256))


def g4_reference():
    return bytes(((x + y) % 16) * 17 for y in range(H) for x in range(W))


def gs_reference():
    # gs.raw holds signed 8-bit samples (v - 128) as bytes for v = -128 + 30x + 7y.
    # Decoding returns those signed samples; mapping them to unsigned adds 128.
    raw = bytes(((-128 + 30 * x + 7 * y) - 128) & 0xFF for y in range(H) for x in range(W))
    signed = [b - 256 if b >= 128 else b for b in raw]
    return bytes(v + 128 for v in signed)


def yuv420_reference():
    # Raw planes fed to opj_compress -F 16,16,3,8,u@1x1:2x2:2x2: Y is 16x16, Cb and Cr 8x8.
    # Expect BT.601 full-range conversion with nearest-neighbour chroma upsampling.
    w, h = 16, 16

    def clamp(v):
        return max(0, min(255, int(v + 0.5)))

    out = bytearray()
    for y in range(h):
        for x in range(w):
            yy = (x * 16) % 256
            cb = 128 + (x // 2) * 4 - 128
            cr = 100 + (y // 2) * 4 - 128
            out += bytes((clamp(yy + 1.402 * cr),
                          clamp(yy - 0.344136 * cb - 0.714136 * cr),
                          clamp(yy + 1.772 * cb)))
    return bytes(out)


RGB = rgb_reference()
GRAY = gray_reference()
CMYK = cmyk_reference()
GRAY16 = gray16_reference()
BIG = big_tiles_reference()
G4 = g4_reference()
GS = gs_reference()
YUV420 = yuv420_reference()

FIXTURE_DIMS = {
    "rgb.jp2": (W, H), "rgb.j2k": (W, H), "gray.jp2": (W, H), "gray.j2k": (W, H),
    "cmyk.jp2": (W, H), "cmyk.j2k": (W, H), "gray16.jp2": (W, H),
    "rgb_lossy.jp2": (W, H), "big_tiles.jp2": (48, 32), "yuv420.jp2": (16, 16),
    "rgba.jp2": (W, H), "g4.jp2": (W, H), "gs.jp2": (W, H),
}


# ---------------------------------------------------------------------------
# Library loading and ctypes plumbing
# ---------------------------------------------------------------------------

class Decoder:
    def __init__(self, path):
        self.lib = C.CDLL(str(path))
        fn = self.lib.bp_jpx_decode
        fn.argtypes = [C.POINTER(C.c_uint8), C.c_size_t, C.c_int, C.c_int,
                       C.POINTER(C.c_int)]
        fn.restype = C.POINTER(C.c_uint8)
        self.fn = fn
        try:
            avail = self.lib.bp_jpx_available
        except AttributeError:
            raise SystemExit("%s does not export bp_jpx_available(); it cannot be "
                             "identified as an OpenJPEG build or a stub" % path)
        avail.argtypes = []
        avail.restype = C.c_int
        self.fn_available = avail
        self._libc = C.CDLL(None)
        self._libc.free.argtypes = [C.c_void_p]
        self._libc.free.restype = None

    def available(self):
        return self.fn_available()

    @staticmethod
    def _buffer(data, length):
        # ctypes needs a live buffer of at least `length` bytes. The decoder is
        # told the exact length separately, so NUL padding never counts as input.
        size = max(1, len(data), length)
        return (C.c_uint8 * size).from_buffer_copy(data + b"\0" * (size - len(data)))

    def call(self, data, w, h, length=None, components=True):
        """Raw call. Returns (pointer, components value). Pointer is NOT freed."""
        if length is None:
            length = 0 if data is None else len(data)
        comps = C.c_int(0x5A5A5A5A)
        buf = None if data is None else self._buffer(data, length)
        comps_arg = C.byref(comps) if components else None
        ptr = self.fn(buf, length, w, h, comps_arg)
        return ptr, comps.value

    def free(self, ptr):
        self._libc.free(C.cast(ptr, C.c_void_p))

    def decode(self, data, w, h, length=None, components=True):
        """Returns (bytes or None, components value). Frees any returned buffer."""
        ptr, comps = self.call(data, w, h, length, components)
        if not ptr:
            return None, comps
        if not components:
            self.free(ptr)
            return None, None
        size = w * h * comps
        out = C.string_at(ptr, size)
        self.free(ptr)
        return out, comps


class Report:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.failures = []

    def check(self, cond, name, detail=""):
        if cond:
            self.passed += 1
        else:
            self.failed += 1
            msg = "%s: %s" % (name, detail) if detail else name
            self.failures.append(msg)
            print("FAIL " + msg)
        return bool(cond)


def _describe_diff(got, want):
    for i in range(min(len(got), len(want))):
        if got[i] != want[i]:
            return "first difference at byte %d: got %d, want %d; max diff %d" % (
                i, got[i], want[i], max(abs(a - b) for a, b in zip(got, want)))
    return "lengths differ: got %d, want %d" % (len(got), len(want))


# ---------------------------------------------------------------------------
# Checks
# ---------------------------------------------------------------------------

def expect_null(dec, rep, name, data, w, h, length=None):
    before = rep.failed
    ptr, comps = dec.call(data, w, h, length)
    if ptr:
        dec.free(ptr)
    rep.check(not ptr, name, "expected NULL, got a decoded buffer")
    rep.check(comps == 0, name + " [components]", "failure must set *components = 0, got %d" % comps)
    return rep.failed == before


def expect_exact(dec, rep, name, data, w, h, expected, want_comps):
    raw, comps = dec.decode(data, w, h)
    rep.check(comps == want_comps, name + " [components]",
              "expected %d component(s), got %d" % (want_comps, comps))
    if not rep.check(raw is not None, name + " [decode]",
                     "bp_jpx_decode returned NULL for a valid image"):
        return None
    rep.check(len(raw) == w * h * want_comps, name + " [size]",
              "expected %d bytes, got %d" % (w * h * want_comps, len(raw)))
    if expected is not None and len(raw) == len(expected):
        rep.check(raw == expected, name + " [pixels]",
                  _describe_diff(raw, expected) if raw != expected else "")
    return raw


def expect_close(dec, rep, name, data, w, h, expected, want_comps, tolerance):
    raw, comps = dec.decode(data, w, h)
    rep.check(comps == want_comps, name + " [components]",
              "expected %d component(s), got %d" % (want_comps, comps))
    if not rep.check(raw is not None, name + " [decode]",
                     "bp_jpx_decode returned NULL for a valid image"):
        return None
    rep.check(len(raw) == len(expected), name + " [size]",
              "expected %d bytes, got %d" % (len(expected), len(raw)))
    if len(raw) == len(expected):
        diff = max((abs(a - b) for a, b in zip(raw, expected)), default=0)
        rep.check(diff <= tolerance, name + " [pixels]",
                  "max sample difference %d exceeds tolerance %d" % (diff, tolerance))
    return raw


def run_decode_suite(dec, rep):
    # --- lossless grayscale, RGB and CMYK in both JP2 and raw J2K form ---
    expect_exact(dec, rep, "rgb.jp2", FIXTURES["rgb.jp2"], W, H, RGB, 3)
    expect_exact(dec, rep, "rgb.j2k", FIXTURES["rgb.j2k"], W, H, RGB, 3)
    expect_exact(dec, rep, "gray.jp2", FIXTURES["gray.jp2"], W, H, GRAY, 1)
    expect_exact(dec, rep, "gray.j2k", FIXTURES["gray.j2k"], W, H, GRAY, 1)
    expect_exact(dec, rep, "cmyk.jp2", FIXTURES["cmyk.jp2"], W, H, CMYK, 4)
    expect_exact(dec, rep, "cmyk.j2k", FIXTURES["cmyk.j2k"], W, H, CMYK, 4)

    # --- multi-tile image, 16-bit precision, narrow and signed precision ---
    expect_exact(dec, rep, "big_tiles.jp2", FIXTURES["big_tiles.jp2"], 48, 32, BIG, 3)
    expect_exact(dec, rep, "gray16.jp2", FIXTURES["gray16.jp2"], W, H, GRAY16, 1)
    expect_exact(dec, rep, "g4.jp2", FIXTURES["g4.jp2"], W, H, G4, 1)
    expect_exact(dec, rep, "gs.jp2", FIXTURES["gs.jp2"], W, H, GS, 1)

    # --- lossy irreversible 9-7 path: allow codec rounding but require sane pixels ---
    expect_close(dec, rep, "rgb_lossy.jp2", FIXTURES["rgb_lossy.jp2"], W, H, RGB, 3, 48)

    # --- SYCC 4:2:0 JP2: chroma upsampling and YCbCr -> RGB conversion ---
    expect_close(dec, rep, "yuv420.jp2", FIXTURES["yuv420.jp2"], 16, 16, YUV420, 3, 1)

    # --- alpha-bearing JP2 is not a valid PDF JPX image layout ---
    expect_null(dec, rep, "rgba.jp2 rejected (alpha channel)", FIXTURES["rgba.jp2"], W, H)

    # --- dimension validation against the JPEG 2000 header ---
    rgb_jp2 = FIXTURES["rgb.jp2"]
    bad_dims = [
        (0, 6), (8, 0), (-8, 6), (8, -6), (-1, -1),
        (7, 6), (9, 6), (8, 5), (8, 7), (6, 8), (1, 1), (7, 5), (9, 7),
        (MAX_DIM + 1, 6), (8, MAX_DIM + 1),
        (16384, 16384),                      # over the pixel cap, dims individually valid
        (32768, 8192), (MAX_DIM, MAX_DIM),
        (INT_MAX, INT_MAX), (1, INT_MAX), (INT_MAX, 1), (MAX_DIM, 1),
        (16384, 8192),                       # exactly at the pixel cap, still wrong dims
    ]
    for (bw, bh) in bad_dims:
        expect_null(dec, rep, "rgb.jp2 wrong dims %dx%d" % (bw, bh), rgb_jp2, bw, bh)

    expect_null(dec, rep, "gray.jp2 wrong width", FIXTURES["gray.jp2"], W + 1, H)
    expect_null(dec, rep, "gray.j2k wrong height", FIXTURES["gray.j2k"], W, H + 1)
    expect_null(dec, rep, "cmyk.jp2 wrong dims", FIXTURES["cmyk.jp2"], W - 1, H)
    expect_null(dec, rep, "big_tiles.jp2 wrong dims", FIXTURES["big_tiles.jp2"], 47, 32)
    expect_null(dec, rep, "yuv420.jp2 wrong dims", FIXTURES["yuv420.jp2"], 16, 15)
    expect_null(dec, rep, "yuv420.jp2 luma dims only", FIXTURES["yuv420.jp2"], 8, 8)

    # --- invalid pointers and lengths ---
    expect_null(dec, rep, "NULL data", None, W, H, 0)
    expect_null(dec, rep, "NULL data with len 100", None, W, H, 100)
    expect_null(dec, rep, "zero length", rgb_jp2, W, H, 0)
    expect_null(dec, rep, "short length", rgb_jp2, W, H, 4)
    ptr, _ = dec.call(rgb_jp2, W, H, components=False)
    rep.check(not ptr, "NULL components pointer", "expected NULL when components is NULL")
    # Even if a caller passes a bogus components pointer value in, failures reset it.
    ptr, comps = dec.call(rgb_jp2, 7, H)
    if ptr:
        dec.free(ptr)
    rep.check(not ptr and comps == 0, "wrong dims [components]", "must reset *components to 0")

    # --- garbage, missing headers, empty containers ---
    rng = random.Random(0x4A5058)
    garbage = [
        ("empty", b""),
        ("text", b"not a jpeg2000 image at all"),
        ("pdf header", b"%PDF-1.7\n1 0 obj\n<< /Filter /JPXDecode >>\n"),
        ("zero bytes", b"\x00" * 64),
        ("0xff bytes", b"\xff" * 64),
        ("random bytes", bytes(rng.randrange(256) for _ in range(512))),
        ("jp2 signature only", FIXTURES["rgb.jp2"][:12]),
        ("jp2 signature + zeros", FIXTURES["rgb.jp2"][:12] + b"\x00" * 128),
        ("j2k SOC only", b"\xff\x4f"),
        ("j2k SOC + SIZ then zeros", b"\xff\x4f\xff\x51" + b"\x00" * 128),
        ("j2k bad marker", b"\xff\x4f\xff\x00" + b"\x00" * 128),
        ("j2k wrong first byte", b"\xfe" + FIXTURES["rgb.j2k"][1:]),
        ("jp2 wrong signature byte", FIXTURES["rgb.jp2"][:4] + b"kP  " + FIXTURES["rgb.jp2"][8:]),
    ]
    for name, blob in garbage:
        expect_null(dec, rep, "garbage: " + name, blob, W, H)

    # --- truncation: every fixture must fail at several cut points, including len-1 ---
    for name, (w, h) in FIXTURE_DIMS.items():
        data = FIXTURES[name]
        cuts = sorted({1, 3, 11, 12, len(data) // 4, len(data) // 2,
                       (3 * len(data)) // 4, len(data) - 4, len(data) - 1})
        for cut in cuts:
            if 0 < cut < len(data):
                expect_null(dec, rep, "%s truncated to %d/%d bytes" % (name, cut, len(data)),
                            data[:cut], w, h)

    # Note: flipping bytes inside a complete codestream is deliberately not
    # asserted to fail. JPEG 2000 is error-resilient and OpenJPEG may conceal a
    # damaged code-block and still return an image; either outcome is valid as
    # long as the call does not crash or overrun, which the other checks cover.

    # --- trailing padding after a complete image is harmless ---
    for pad in (b"\x00" * 16, b"TRAILING-BYTES"):
        expect_exact(dec, rep, "rgb.jp2 with %d trailing bytes" % len(pad), rgb_jp2 + pad,
                     W, H, RGB, 3)

    # --- independent concurrent decodes must not interfere ---
    jobs = [("rgb.jp2", W, H, RGB, 3), ("gray.jp2", W, H, GRAY, 1),
            ("cmyk.jp2", W, H, CMYK, 4), ("yuv420.jp2", 16, 16, YUV420, 3),
            ("big_tiles.jp2", 48, 32, BIG, 3)]

    def worker(index):
        name, w, h, expected, want_comps = jobs[index % len(jobs)]
        raw, comps = dec.decode(FIXTURES[name], w, h)
        ok = raw is not None and comps == want_comps and len(raw) == len(expected)
        if ok and name != "yuv420.jp2":
            ok = raw == expected
        return ok, name

    with ThreadPoolExecutor(max_workers=8) as pool:
        outcomes = list(pool.map(worker, range(40)))
    bad = sorted({name for ok, name in outcomes if not ok})
    rep.check(not bad, "concurrent decodes", "failed fixtures under concurrency: %s" % ", ".join(bad))
    rep.check(len(outcomes) == 40, "concurrent decodes [count]", "expected 40 results")


def run_stub_suite(dec, rep, label="stub"):
    for name, (w, h) in FIXTURE_DIMS.items():
        raw, comps = dec.decode(FIXTURES[name], w, h)
        rep.check(raw is None, "%s: %s returns NULL" % (label, name),
                  "no-OpenJPEG build must return NULL")
        rep.check(comps == 0, "%s: %s sets *components = 0" % (label, name),
                  "expected 0, got %d" % comps)
    # A stub still rejects NULL arguments and a NULL components pointer.
    ptr, _ = dec.call(FIXTURES["rgb.jp2"], W, H, components=False)
    if ptr:
        dec.free(ptr)
    rep.check(not ptr, "%s: NULL components pointer returns NULL" % label,
              "expected NULL when components is NULL")
    expect_null(dec, rep, "%s: invalid dims still NULL" % label, FIXTURES["rgb.jp2"], 0, -1)
    expect_null(dec, rep, "%s: NULL data still NULL" % label, None, W, H, 0)


def run_stub_contract(dec, rep, label="stub"):
    avail = dec.available()
    rep.check(avail == 0, "%s [bp_jpx_available]" % label,
              "stub build must report bp_jpx_available() == 0, got %d" % avail)
    run_stub_suite(dec, rep, label)


def run_enabled_suite(dec, rep, label="OpenJPEG build"):
    avail = dec.available()
    if not rep.check(avail == 1, "%s [bp_jpx_available]" % label,
                     "OpenJPEG build must report bp_jpx_available() == 1, got %d" % avail):
        return
    raw, comps = dec.decode(FIXTURES["rgb.jp2"], W, H)
    if raw is None:
        rep.check(False, "%s [rgb.jp2 preflight]" % label,
                  "bp_jpx_available() == 1 but bp_jpx_decode() returned NULL for the "
                  "valid RGB fixture (components=%d); the enabled decoder is broken" % comps)
        return
    if not rep.check(comps == 3, "%s [rgb.jp2 preflight components]" % label,
                     "expected 3 components, got %d" % comps):
        return
    if not rep.check(raw == RGB, "%s [rgb.jp2 preflight]" % label, _describe_diff(raw, RGB)):
        return
    run_decode_suite(dec, rep)


# ---------------------------------------------------------------------------
# Self-compilation helpers
# ---------------------------------------------------------------------------

def openjpeg_flags():
    """Returns (cflags, libs) for libopenjp2, or None when it is not installed.

    Candidate flags are verified with a tiny compile and link probe, so a
    header without a usable library still counts as unavailable, while a real
    libopenjp2 that later fails to compile src/bp_jpx.c is a hard test error.
    """
    candidates = []
    try:
        cflags = subprocess.run(["pkg-config", "--cflags", "libopenjp2"],
                                capture_output=True, text=True, check=True).stdout.split()
        libs = subprocess.run(["pkg-config", "--libs", "libopenjp2"],
                              capture_output=True, text=True, check=True).stdout.split()
        candidates.append((cflags, libs))
    except (OSError, subprocess.CalledProcessError):
        pass
    # No pkg-config entry; accept a system header + -lopenjp2 as a fallback.
    for cand in ("/usr/include/openjpeg.h",
                 "/usr/local/include/openjpeg.h",
                 "/usr/include/openjpeg-2.5/openjpeg.h",
                 "/usr/include/openjpeg-2.4/openjpeg.h",
                 "/usr/include/openjpeg-2.3/openjpeg.h",
                 "/opt/homebrew/include/openjpeg-2.5/openjpeg.h"):
        path = Path(cand)
        if path.is_file():
            parent = path.parent
            inc = [] if parent in (Path("/usr/include"), Path("/usr/local/include")) \
                else ["-I%s" % parent]
            candidates.append((inc, ["-lopenjp2"]))
            break
    if not candidates:
        return None
    cc = os.environ.get("CC", "cc")
    try:
        with tempfile.TemporaryDirectory(prefix="jpx-probe-") as td:
            probe = Path(td) / "probe.c"
            probe.write_text("#include <openjpeg.h>\n"
                             "int main(void) { return opj_version() ? 0 : 0; }\n")
            exe = Path(td) / "probe"
            for cflags, libs in candidates:
                try:
                    proc = subprocess.run([cc] + cflags + [str(probe), "-o", str(exe)] + libs,
                                          capture_output=True, text=True)
                except OSError:
                    return None
                if proc.returncode == 0:
                    return cflags, libs
    except OSError:
        return None
    return None


def compile_variant(tmpdir, name, with_openjpeg):
    cc = os.environ.get("CC", "cc")
    out = Path(tmpdir) / ("libjpx_%s.so" % name)
    cmd = [cc, "-std=c11", "-O2", "-fPIC", "-shared", "-Wall", "-Wextra",
           "-I%s" % (ROOT / "include"), "-I%s" % (ROOT / "src")]
    if with_openjpeg:
        flags = openjpeg_flags()
        if flags is None:
            return None, "libopenjp2 / openjpeg.h not found"
        cflags, libs = flags
        cmd += ["-DBP_HAVE_OPENJPEG"] + cflags
    cmd += [str(ROOT / "src" / "bp_jpx.c"), "-o", str(out)]
    if with_openjpeg:
        cmd += libs
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout).strip()
        # openjpeg_flags() already proved the library usable; any compile or
        # link error here is a broken enabled build and must not be skipped.
        raise SystemExit("compiling bp_jpx.c (%s) failed:\n%s\ncommand: %s" % (
            name, detail, " ".join(cmd)))
    return out, None


def main():
    ap = argparse.ArgumentParser(
        description="Test the bounded JPEG 2000 decoder bp_jpx_decode().",
        epilog="With no library argument src/bp_jpx.c is compiled and tested in both "
               "OpenJPEG and stub configurations.")
    ap.add_argument("library", nargs="?", help="existing built shared library to test")
    ap.add_argument("--stub", action="store_true",
                    help="test only the no-OpenJPEG stub contract (NULL, components 0)")
    args = ap.parse_args()

    rep = Report()
    notes = []
    tmpdir = None
    try:
        if args.library:
            lib_path = Path(args.library)
            if not lib_path.is_file():
                raise SystemExit("library not found: %s" % lib_path)
            if args.stub:
                run_stub_contract(Decoder(lib_path), rep, "stub (%s)" % lib_path)
            else:
                run_enabled_suite(Decoder(lib_path), rep, "OpenJPEG build (%s)" % lib_path)
        else:
            tmpbase = ROOT / ".tmp"
            tmpbase.mkdir(exist_ok=True)
            tmpdir = tempfile.mkdtemp(prefix="jpx-test-", dir=str(tmpbase))
            stub_so, _ = compile_variant(tmpdir, "stub", False)
            run_stub_contract(Decoder(stub_so), rep, "no-OpenJPEG build")
            if not args.stub:
                opj_so, why = compile_variant(tmpdir, "openjpeg", True)
                if opj_so is None:
                    notes.append("SKIP OpenJPEG decode suite: %s" % why)
                else:
                    run_enabled_suite(Decoder(opj_so), rep, "OpenJPEG build")
    finally:
        if tmpdir and os.path.isdir(tmpdir):
            shutil.rmtree(tmpdir, ignore_errors=True)

    for n in notes:
        print(n)
    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    if rep.failed:
        print("%d failure(s):" % rep.failed)
        for f in rep.failures[:40]:
            print("  " + f)
        if len(rep.failures) > 40:
            print("  ... and %d more" % (len(rep.failures) - 40))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
