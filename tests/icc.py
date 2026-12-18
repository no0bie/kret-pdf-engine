#!/usr/bin/env python3
"""Regression tests for optional bounded ICCBased image colour conversion.

Builds src/bp_icc.c twice in a temporary directory: once with BP_HAVE_LCMS2
and liblcms2, and once without the macro as the dependency-free stub. The
enabled build is checked against LittleCMS2 called directly over the same ICC
profiles, and both builds are exercised through their public C API via ctypes.

Run: python3 tests/icc.py
"""

import base64
import ctypes as C
import ctypes.util
import os
import shlex
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src" / "bp_icc.c"

MAX_PROFILE_BYTES = 16 * 1024 * 1024
MAX_PIXELS = 134217728

OK = 0
ERR_ARGUMENT = 1
ERR_UNAVAILABLE = 2
ERR_LIMIT = 3
ERR_PROFILE = 4
ERR_ALLOC = 5
ERR_TRANSFORM = 6

SENTINEL = 0xA5
SIZE_MAX = (1 << (8 * C.sizeof(C.c_size_t))) - 1

# Deterministic test profiles generated with LittleCMS 2.20 and saved as ICC:
#   WIDE_RGB_PROFILE: RGB display profile, D65, AdobeRGB-like primaries, gamma 2.2.
#   GRAY_18_PROFILE:  Gray display profile, D65, gamma 1.8.
#   CMYK_PROFILE:     CMYK input profile, ICC v2.4, Lab PCS, A2B0 16-bit CLUT.
# They are tiny, freely generated fixtures, not copies of a colour vendor's data.
WIDE_RGB_PROFILE = base64.b64decode(
    "AAACOGxjbXMEQAAAbW50clJHQiBYWVogB+oADAASAAwAHwAUYWNzcEFQUEwAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAPbWAAEAAAAA0y1sY21zAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAALZGVzYwAAAQgAAAA0Y3BydAAAATwAAABMd3RwdAAAAYgAAAAUY2hh"
    "ZAAAAZwAAAAsclhZWgAAAcgAAAAUYlhZWgAAAdwAAAAUZ1hZWgAAAfAAAAAUclRSQwAAAgQAAAAQ"
    "Z1RSQwAAAgQAAAAQYlRSQwAAAgQAAAAQY2hybQAAAhQAAAAkbWx1YwAAAAAAAAABAAAADGVuVVMA"
    "AAAYAAAAHABSAEcAQgAgAGIAdQBpAGwAdAAtAGkAbm1sdWMAAAAAAAAAAQAAAAxlblVTAAAAMAAA"
    "ABwATgBvACAAYwBvAHAAeQByAGkAZwBoAHQALAAgAHUAcwBlACAAZgByAGUAZQBsAHlYWVogAAAA"
    "AAAA9tYAAQAAAADTLXNmMzIAAAAAAAEMQgAABd7///MlAAAHkwAA/ZD///uh///9ogAAA9wAAMBu"
    "WFlaIAAAAAAAAJwYAABPpQAABPxYWVogAAAAAAAAJjEAABAvAAC+m1hZWiAAAAAAAAA0jQAAoCwA"
    "AA+VcGFyYQAAAAAAAAAAAAIzM2Nocm0AAAAAAAMAAAAAo9cAAFR7AAA1wwAAtcMAACZmAAAPXA=="
)

GRAY_18_PROFILE = base64.b64decode(
    "AAABXGxjbXMEQAAAbW50ckdSQVlYWVogB+oADAASAAwAHwAUYWNzcEFQUEwAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAPbWAAEAAAAA0y1sY21zAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAEZGVzYwAAALQAAAA2Y3BydAAAAOwAAABMd3RwdAAAATgAAAAUa1RS"
    "QwAAAUwAAAAQbWx1YwAAAAAAAAABAAAADGVuVVMAAAAaAAAAHABnAHIAYQB5ACAAYgB1AGkAbAB0"
    "AC0AaQBuAABtbHVjAAAAAAAAAAEAAAAMZW5VUwAAADAAAAAcAE4AbwAgAGMAbwBwAHkAcgBpAGcA"
    "aAB0ACwAIAB1AHMAZQAgAGYAcgBlAGUAbAB5WFlaIAAAAAAAAPNRAAEAAAABFsxwYXJhAAAAAAAA"
    "AAAAAczN"
)

CMYK_PROFILE = base64.b64decode(
    "AAABYGxjbXMCQAAAc2NuckNNWUtMYWIgB+oADAASAAwAHwAUYWNzcEFQUEwAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAPbWAAEAAAAA0y1sY21zAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAACd3RwdAAAAJwAAAAUQTJCMAAAALAAAACwWFlaIAAAAAAAAPbWAAEA"
    "AAAA0y1tZnQyAAAAAAQDAgAAAQAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAAABAAAAAgAC"
    "AAD//wAA//8AAP//AAD/////gICAgIAAgIBxcf//gICkpIAAgICVlf//uLiAgIAAuLhxcf//uLik"
    "pIAAuLiVlTMzYGCAgBmZYGBxcTMzYGCkpBmZYGCVlTMzmJiAgBmZmJhxcTMzmJikpBmZmJiVlQAA"
    "//8AAP//AAD//w=="
)

FIXTURES = {1: GRAY_18_PROFILE, 3: WIDE_RGB_PROFILE, 4: CMYK_PROFILE}


def _pkg_config(args, fallback):
    try:
        proc = subprocess.run(["pkg-config", *args, "lcms2"],
                              capture_output=True, text=True)
        if proc.returncode == 0:
            return proc.stdout.strip()
    except OSError:
        pass
    return fallback


def build_library(tmpdir, enabled):
    suffix = ".dylib" if sys.platform == "darwin" else ".so"
    out = tmpdir / ("libbp_icc_lcms" + suffix if enabled else "libbp_icc_stub" + suffix)
    cc = shlex.split(os.environ.get("CC", "cc"))
    shared = "-dynamiclib" if sys.platform == "darwin" else "-shared"
    cmd = [*cc, "-std=c11", "-fPIC", shared, "-Wall", "-Wextra", "-Werror",
           "-I", str(ROOT / "src")]
    if enabled:
        cflags = os.environ.get("LCMS2_CFLAGS")
        if cflags is None:
            cflags = _pkg_config(["--cflags"], "")
        libs = os.environ.get("LCMS2_LIBS")
        if libs is None:
            libs = _pkg_config(["--libs"], "-llcms2")
        cmd += ["-DBP_HAVE_LCMS2", *shlex.split(cflags), str(SRC),
                *shlex.split(libs), "-o", str(out)]
    else:
        cmd += [str(SRC), "-o", str(out)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError("compiler failed:\n  %s\n%s\n%s" %
                           (" ".join(cmd), proc.stdout, proc.stderr))
    return out


def be32(value):
    return (value & 0xFFFFFFFF).to_bytes(4, "big")


def read_be32(data, offset):
    return int.from_bytes(data[offset:offset + 4], "big")


def mutate(data, offset, replacement):
    out = bytearray(data)
    out[offset:offset + len(replacement)] = replacement
    return bytes(out)


def make_dst(n):
    """Buffer of at least n bytes filled with SENTINEL (plus ctypes' NUL)."""
    return C.create_string_buffer(bytes([SENTINEL]) * n)


def untouched(buf, n):
    return buf.raw[:n] == bytes([SENTINEL]) * n


def find_tag(profile, signature):
    count = read_be32(profile, 128)
    for i in range(count):
        entry = 132 + i * 12
        if profile[entry:entry + 4] == signature:
            return read_be32(profile, entry + 4), read_be32(profile, entry + 8)
    raise AssertionError("tag %r not found" % (signature,))


class ICCLib:
    def __init__(self, path):
        self.cdll = C.CDLL(str(path))
        self.fn_available = self.cdll.bp_icc_available
        self.fn_available.argtypes = []
        self.fn_available.restype = C.c_int
        self.fn_open = self.cdll.bp_icc_open
        self.fn_open.argtypes = [C.c_void_p, C.c_size_t, C.c_int, C.POINTER(C.c_void_p)]
        self.fn_open.restype = C.c_int
        self.fn_apply = self.cdll.bp_icc_apply
        self.fn_apply.argtypes = [C.c_void_p, C.c_void_p, C.c_size_t,
                                  C.c_void_p, C.c_size_t]
        self.fn_apply.restype = C.c_int
        self.fn_close = self.cdll.bp_icc_close
        self.fn_close.argtypes = [C.c_void_p]
        self.fn_close.restype = None
        self.fn_one = self.cdll.bp_icc_to_srgb
        self.fn_one.argtypes = [C.c_void_p, C.c_size_t, C.c_int, C.c_void_p,
                                C.c_size_t, C.c_void_p, C.c_size_t]
        self.fn_one.restype = C.c_int

    def open(self, profile, components, profile_len=None):
        out = C.c_void_p()
        n = len(profile) if profile_len is None else profile_len
        rc = self.fn_open(profile, n, components, C.byref(out))
        return rc, out.value

    def one(self, profile, components, src, pixels=None, profile_len=None):
        if pixels is None:
            pixels = len(src) // components
        need = pixels * 3
        dst = make_dst(need)
        n = len(profile) if profile_len is None else profile_len
        rc = self.fn_one(profile, n, components, src, pixels, dst, need)
        return rc, dst.raw[:need]

    def apply(self, handle, src, pixels):
        need = pixels * 3
        dst = make_dst(need)
        rc = self.fn_apply(handle, src, pixels, dst, need)
        return rc, dst.raw[:need]


class LCMSReference:
    """Direct LittleCMS2 calls used as the oracle for expected RGB bytes."""

    TYPE_GRAY_8 = (3 << 16) | (1 << 3) | 1
    TYPE_RGB_8 = (4 << 16) | (3 << 3) | 1
    TYPE_CMYK_8 = (6 << 16) | (4 << 3) | 1
    TYPE_RGB_8_OUT = TYPE_RGB_8
    INTENT_RELATIVE_COLORIMETRIC = 1
    FLAGS_BLACKPOINTCOMPENSATION = 0x2000

    def __init__(self):
        name = C.util.find_library("lcms2") or "liblcms2.so.2"
        self.lib = C.CDLL(name)
        self.lib.cmsOpenProfileFromMem.argtypes = [C.c_void_p, C.c_uint32]
        self.lib.cmsOpenProfileFromMem.restype = C.c_void_p
        self.lib.cmsCreate_sRGBProfile.argtypes = []
        self.lib.cmsCreate_sRGBProfile.restype = C.c_void_p
        self.lib.cmsCreateTransform.argtypes = [C.c_void_p, C.c_uint32, C.c_void_p,
                                                C.c_uint32, C.c_uint32, C.c_uint32]
        self.lib.cmsCreateTransform.restype = C.c_void_p
        self.lib.cmsDoTransform.argtypes = [C.c_void_p, C.c_void_p, C.c_void_p, C.c_uint32]
        self.lib.cmsDoTransform.restype = None
        self.lib.cmsDeleteTransform.argtypes = [C.c_void_p]
        self.lib.cmsDeleteTransform.restype = None
        self.lib.cmsCloseProfile.argtypes = [C.c_void_p]
        self.lib.cmsCloseProfile.restype = None

    def transform(self, profile, components, src):
        pixels = len(src) // components
        formats = {3: self.TYPE_RGB_8, 4: self.TYPE_CMYK_8, 1: self.TYPE_GRAY_8}
        in_profile = self.lib.cmsOpenProfileFromMem(profile, len(profile))
        assert in_profile, "LittleCMS rejected fixture profile"
        out_profile = self.lib.cmsCreate_sRGBProfile()
        assert out_profile, "LittleCMS could not create sRGB profile"
        xf = None
        try:
            xf = self.lib.cmsCreateTransform(
                in_profile, formats[components], out_profile, self.TYPE_RGB_8_OUT,
                self.INTENT_RELATIVE_COLORIMETRIC, self.FLAGS_BLACKPOINTCOMPENSATION)
            assert xf, "LittleCMS could not create reference transform"
            dst = make_dst(pixels * 3)
            self.lib.cmsDoTransform(xf, src, dst, pixels)
            return dst.raw[:pixels * 3]
        finally:
            if xf:
                self.lib.cmsDeleteTransform(xf)
            self.lib.cmsCloseProfile(out_profile)
            self.lib.cmsCloseProfile(in_profile)


def sample_pixels(components, pixels, seed=0):
    corners = {
        1: [(0,), (255,), (128,), (1,), (254,), (64,), (192,), (32,)],
        3: [(0, 0, 0), (255, 255, 255), (255, 0, 0), (0, 255, 0), (0, 0, 255),
            (64, 128, 192), (255, 128, 0), (12, 200, 77)],
        4: [(0, 0, 0, 0), (0, 0, 0, 255), (255, 0, 0, 0), (0, 255, 0, 0),
            (0, 0, 255, 0), (128, 64, 32, 16), (0, 0, 0, 128), (255, 255, 255, 0),
            (100, 0, 100, 50)],
    }[components]
    out = bytearray(pixels * components)
    for i in range(pixels):
        for c in range(components):
            out[i * components + c] = (17 + 53 * i + 97 * c + 29 * seed) & 0xFF
    for i, pixel in enumerate(corners[:pixels]):
        out[i * components:(i + 1) * components] = bytes(pixel)
    return bytes(out)


def naive_cmyk(src):
    out = bytearray()
    for i in range(0, len(src), 4):
        c, m, y, k = src[i:i + 4]
        ik = 255 - k
        out += bytes((((255 - c) * ik + 127) // 255,
                      ((255 - m) * ik + 127) // 255,
                      ((255 - y) * ik + 127) // 255))
    return bytes(out)


def expect_profile_failure(lib, label, profile, components, allowed=(ERR_PROFILE,)):
    src = sample_pixels(components, 7, seed=13)
    pixels = len(src) // components
    need = pixels * 3
    rc, handle = lib.open(profile, components)
    assert rc in allowed and handle is None, "%s: open returned rc=%d handle=%r" % (
        label, rc, handle)
    dst = make_dst(need)
    rc = lib.fn_one(profile, len(profile), components, src, pixels, dst, need)
    assert rc in allowed, "%s: one-shot returned rc=%d, expected %r" % (label, rc, allowed)
    assert untouched(dst, need), "%s: destination changed on failure" % label


def test_stub(stub):
    assert stub.fn_available() == 0
    for components, profile in FIXTURES.items():
        rc, handle = stub.open(profile, components)
        assert rc == ERR_UNAVAILABLE and handle is None
        src = sample_pixels(components, 5, seed=2)
        need = 15
        rc, got = stub.one(profile, components, src)
        assert rc == ERR_UNAVAILABLE
        assert got == bytes([SENTINEL]) * need

    out = C.c_void_p(0x1234)
    rc = stub.fn_open(WIDE_RGB_PROFILE, len(WIDE_RGB_PROFILE), 3, C.byref(out))
    assert rc == ERR_UNAVAILABLE and out.value is None, "stub must clear output handle"
    rc = stub.fn_open(None, 0, 3, C.byref(out))
    assert rc == ERR_ARGUMENT and out.value is None
    rc = stub.fn_open(WIDE_RGB_PROFILE, len(WIDE_RGB_PROFILE), 2, C.byref(out))
    assert rc == ERR_ARGUMENT
    rc = stub.fn_open(WIDE_RGB_PROFILE, len(WIDE_RGB_PROFILE), 3, None)
    assert rc == ERR_ARGUMENT
    rc = stub.fn_open(WIDE_RGB_PROFILE, MAX_PROFILE_BYTES + 1, 3, C.byref(out))
    assert rc == ERR_LIMIT

    dst = make_dst(15)
    src = b"\x00" * 12
    assert stub.fn_apply(None, src, 4, dst, 12) == ERR_ARGUMENT
    assert untouched(dst, 15)
    # No valid handle can exist in the stub; a fake non-NULL pointer is rejected
    # without being dereferenced.
    assert stub.fn_apply(C.c_void_p(0x1234), src, 4, dst, 12) == ERR_ARGUMENT
    assert untouched(dst, 15)
    # Wrong destination length is an argument error even in the stub.
    assert stub.fn_one(WIDE_RGB_PROFILE, len(WIDE_RGB_PROFILE), 3,
                       src, 4, dst, 15) == ERR_ARGUMENT
    assert untouched(dst, 15)
    # A valid request reports unavailable and still leaves the destination alone.
    assert stub.fn_one(WIDE_RGB_PROFILE, len(WIDE_RGB_PROFILE), 3,
                       src, 4, dst, 12) == ERR_UNAVAILABLE
    assert untouched(dst, 15)
    stub.fn_close(None)


def test_valid_conversions(lib, ref):
    for components, profile in FIXTURES.items():
        assert lib.fn_available() == 1
        for pixels in (1, 2, 17):
            src = sample_pixels(components, pixels, seed=components + pixels)
            want = ref.transform(profile, components, src)
            rc, got = lib.one(profile, components, src)
            assert rc == OK, "components=%d pixels=%d rc=%d" % (components, pixels, rc)
            assert got == want, "components=%d pixels=%d differs from LittleCMS reference" % (
                components, pixels)

    # The profiles must really exercise ICC conversion, not an identity or the
    # caller's existing alternate fallback.
    src = sample_pixels(3, 24, seed=5)
    want = ref.transform(WIDE_RGB_PROFILE, 3, src)
    rc, got = lib.one(WIDE_RGB_PROFILE, 3, src)
    assert rc == OK and got == want and got != src, "RGB fixture did not change under ICC"

    src = sample_pixels(1, 24, seed=6)
    want = ref.transform(GRAY_18_PROFILE, 1, src)
    rc, got = lib.one(GRAY_18_PROFILE, 1, src)
    expanded = b"".join(bytes((v, v, v)) for v in src)
    assert rc == OK and got == want and got != expanded, "Gray fixture did not change under ICC"

    src = sample_pixels(4, 24, seed=7)
    want = ref.transform(CMYK_PROFILE, 4, src)
    rc, got = lib.one(CMYK_PROFILE, 4, src)
    assert rc == OK and got == want and got != naive_cmyk(src), (
        "CMYK fixture matched the naive fallback instead of the ICC transform")


def test_batch_handle_reuse(lib, ref):
    for components, profile in FIXTURES.items():
        total = 97
        src = sample_pixels(components, total, seed=20 + components)
        want = ref.transform(profile, components, src)
        rc, handle = lib.open(profile, components)
        assert rc == OK and handle, "open failed for components=%d: rc=%d" % (components, rc)
        try:
            got = bytearray()
            start = 0
            for count in (1, 6, 24, 31, 35):
                end = start + count
                chunk = src[start * components:end * components]
                rc, part = lib.apply(handle, chunk, count)
                assert rc == OK, "apply failed for chunk [%d,%d): rc=%d" % (start, end, rc)
                assert len(part) == count * 3
                got += part
                start = end
            assert start == total
            assert bytes(got) == want, "chunked handle output differs for components=%d" % components
        finally:
            lib.fn_close(handle)
    lib.fn_close(None)


def test_large_batch(lib, ref):
    pixels = 256 * 256
    src = sample_pixels(3, pixels, seed=9)
    want = ref.transform(WIDE_RGB_PROFILE, 3, src)
    assert len(want) == pixels * 3
    rc, got = lib.one(WIDE_RGB_PROFILE, 3, src, pixels)
    assert rc == OK and got == want, "large one-shot batch mismatch"
    rc, handle = lib.open(WIDE_RGB_PROFILE, 3)
    assert rc == OK and handle
    try:
        rc, got = lib.apply(handle, src, pixels)
        assert rc == OK and got == want, "large handle batch mismatch"
    finally:
        lib.fn_close(handle)


def test_invalid_batch_arguments(lib, _ref):
    profile = WIDE_RGB_PROFILE
    plen = len(profile)
    src = sample_pixels(3, 4, seed=4)  # 12 bytes
    rc, handle = lib.open(profile, 3)
    assert rc == OK and handle
    try:
        base_rc, baseline = lib.apply(handle, src, 4)
        assert base_rc == OK

        def check_both(bad_components, bad_src, pixels, dst_len, status):
            dst1 = make_dst(32)
            rc1 = lib.fn_one(profile, plen, bad_components, bad_src, pixels,
                             dst1, dst_len)
            assert rc1 == status, "one-shot rc=%d expected %d" % (rc1, status)
            assert untouched(dst1, 32), "one-shot modified destination on failure"
            dst2 = make_dst(32)
            rc2 = lib.fn_apply(handle, bad_src, pixels, dst2, dst_len)
            assert rc2 == status, "apply rc=%d expected %d" % (rc2, status)
            assert untouched(dst2, 32), "apply modified destination on failure"

        dst = make_dst(32)
        for components in (0, 2, 5, -1):
            rc = lib.fn_one(profile, plen, components, src, 4, dst, 12)
            assert rc == ERR_ARGUMENT, "components=%d rc=%d" % (components, rc)
            assert untouched(dst, 32)

        check_both(3, None, 4, 12, ERR_ARGUMENT)             # NULL source
        rc = lib.fn_one(profile, plen, 3, src, 4, None, 12)  # NULL destination
        assert rc == ERR_ARGUMENT and untouched(dst, 32)
        rc = lib.fn_one(None, 0, 3, src, 4, dst, 12)       # NULL profile
        assert rc == ERR_ARGUMENT and untouched(dst, 32)

        empty_dst = make_dst(0)
        rc = lib.fn_one(profile, plen, 3, b"", 0, empty_dst, 0)  # zero pixels
        assert rc == ERR_ARGUMENT
        rc = lib.fn_apply(handle, b"", 0, empty_dst, 0)
        assert rc == ERR_ARGUMENT

        for bad_len in (0, 1, 11, 13, 32, SIZE_MAX):
            check_both(3, src, 4, bad_len, ERR_ARGUMENT)

        for pixels in (MAX_PIXELS + 1, MAX_PIXELS + 2, SIZE_MAX):
            check_both(3, src, pixels, 12, ERR_LIMIT)

        # A valid batch with an empty or oversized profile still leaves dst alone.
        rc = lib.fn_one(profile, 0, 3, src, 4, dst, 12)
        assert rc == ERR_PROFILE and untouched(dst, 32)
        rc = lib.fn_one(profile, plen, 3, src, 4, dst, 12)
        assert rc == OK and dst.raw[:12] == baseline
        limit_dst = make_dst(12)
        rc = lib.fn_one(profile, MAX_PROFILE_BYTES + 1, 3, src, 4, limit_dst, 12)
        assert rc == ERR_LIMIT and untouched(limit_dst, 12)
        rc = lib.fn_one(profile, SIZE_MAX, 3, src, 4, limit_dst, 12)
        assert rc == ERR_LIMIT and untouched(limit_dst, 12)

        # open() clears its output on every failure, even if it held stale data.
        out = C.c_void_p(0x1234)
        assert lib.fn_open(profile, plen, 3, None) == ERR_ARGUMENT
        out.value = 0x1234
        assert lib.fn_open(None, plen, 3, C.byref(out)) == ERR_ARGUMENT
        assert out.value is None
        out.value = 0x1234
        assert lib.fn_open(profile, plen, 2, C.byref(out)) == ERR_ARGUMENT
        assert out.value is None
        out.value = 0x1234
        assert lib.fn_open(profile, 0, 3, C.byref(out)) == ERR_PROFILE
        assert out.value is None
        out.value = 0x1234
        assert lib.fn_open(profile, MAX_PROFILE_BYTES + 1, 3, C.byref(out)) == ERR_LIMIT
        assert out.value is None

        # A failed apply does not invalidate the handle.
        rc, after = lib.apply(handle, src, 4)
        assert rc == OK and after == baseline

        # Overlapping input and output are rejected before either is changed;
        # adjacent, non-overlapping ranges are allowed.
        buf = C.create_string_buffer(bytes(range(64)))
        before = buf.raw
        base = C.addressof(buf)
        rc = lib.fn_one(profile, plen, 3, base, 4, base + 8, 12)
        assert rc == ERR_ARGUMENT and buf.raw == before, "overlap modified one-shot buffer"
        rc = lib.fn_apply(handle, base, 4, base + 8, 12)
        assert rc == ERR_ARGUMENT and buf.raw == before, "overlap modified apply buffer"
        rc = lib.fn_apply(handle, base, 4, base, 12)
        assert rc == ERR_ARGUMENT and buf.raw == before, "in-place overlap accepted"
        rc = lib.fn_apply(handle, base, 4, base + 12, 12)
        assert rc == OK, "adjacent non-overlapping buffers should be accepted"
        assert buf.raw[:12] == before[:12]
    finally:
        lib.fn_close(handle)


def test_profile_validation(lib, ref):
    rgb = WIDE_RGB_PROFILE
    declared = len(rgb)
    tag_end = 132 + read_be32(rgb, 128) * 12

    # Truncating anywhere in the fixed ICC header must fail cleanly.
    for n in range(132):
        expect_profile_failure(lib, "header prefix %d" % n, rgb[:n], 3)
    for n in (200, declared // 2, declared - 4, declared - 1):
        expect_profile_failure(lib, "truncated profile %d" % n, rgb[:n], 3)

    expect_profile_failure(lib, "bad acsp signature", mutate(rgb, 36, b"NOPE"), 3)
    for size in (0, 128, 131, declared + 1, 0xFFFFFFFF):
        expect_profile_failure(lib, "declared size %d" % size,
                               mutate(rgb, 0, be32(size)), 3)
    for major in (0, 1, 3, 5, 255):
        expect_profile_failure(lib, "ICC major version %d" % major,
                               mutate(rgb, 8, bytes([major])), 3)
    for klass in (b"link", b"abst", b"nmcl", b"spac", b"XXXX"):
        expect_profile_failure(lib, "device class %r" % klass,
                               mutate(rgb, 12, klass), 3)
    src = sample_pixels(3, 9, seed=5)
    want = ref.transform(rgb, 3, src)
    for klass in (b"mntr", b"scnr", b"prtr"):
        rc, got = lib.one(mutate(rgb, 12, klass), 3, src)
        assert rc == OK and got == want, "device class %r should be accepted" % klass
    for space in (b"GRAY", b"CMYK", b"XYZ ", b"RGB\x00"):
        expect_profile_failure(lib, "data colour space %r" % space,
                               mutate(rgb, 16, space), 3)
    for pcs in (b"GRAY", b"RGB ", b"CMYK", b"Lab\x00"):
        expect_profile_failure(lib, "PCS %r" % pcs,
                               mutate(rgb, 20, pcs), 3)

    # The /N component count must agree with the profile's colour space.
    for profile, wrong_components in ((rgb, 1), (rgb, 4),
                                      (GRAY_18_PROFILE, 3), (CMYK_PROFILE, 3),
                                      (CMYK_PROFILE, 1)):
        expect_profile_failure(lib, "component mismatch %d" % wrong_components,
                               profile, wrong_components)

    for count in (0, 4097, 0xFFFFFFFF):
        expect_profile_failure(lib, "tag count %d" % count,
                               mutate(rgb, 128, be32(count)), 3)
    for count in (declared, declared + 1, 1000):
        expect_profile_failure(lib, "tag table overflow count %d" % count,
                               mutate(rgb, 128, be32(count)), 3)

    first_tag_offset = read_be32(rgb, 136)
    first_tag_size = read_be32(rgb, 140)
    assert first_tag_offset == tag_end and first_tag_size > 0
    for offset in (0, 1, 131, tag_end - 1, declared, declared + 1, 0xFFFFFFFF):
        expect_profile_failure(lib, "tag offset %d" % offset,
                               mutate(rgb, 136, be32(offset)), 3)
    for size in (0, 1, 2, 3, declared - first_tag_offset + 1, 0xFFFFFFFF):
        expect_profile_failure(lib, "tag size %d" % size,
                               mutate(rgb, 140, be32(size)), 3)

    # This keeps the header and tag table valid but destroys the required A2B0
    # payload, so it specifically exercises LittleCMS transform setup failure.
    a2b0_offset, a2b0_size = find_tag(CMYK_PROFILE, b"A2B0")
    assert a2b0_offset >= 132 + read_be32(CMYK_PROFILE, 128) * 12 and a2b0_size >= 4
    broken = mutate(CMYK_PROFILE, a2b0_offset, b"JUNK")
    expect_profile_failure(lib, "damaged A2B0 payload", broken, 4,
                           allowed=(ERR_PROFILE, ERR_TRANSFORM))

    # Bytes after the declared profile size are allowed and ignored by both the
    # module and the reference; the whole request is still bounded by the cap.
    trailing = rgb + b"\x00\xff" * 37
    src = sample_pixels(3, 13, seed=8)
    want = ref.transform(rgb, 3, src)
    rc, got = lib.one(trailing, 3, src)
    assert rc == OK and got == want, "trailing bytes should be ignored"
    rc, got = lib.one(trailing, 3, src, profile_len=declared)
    assert rc == OK and got == want

    oversized = rgb + bytes(MAX_PROFILE_BYTES + 1 - len(rgb))
    assert len(oversized) == MAX_PROFILE_BYTES + 1
    rc, handle = lib.open(oversized, 3)
    assert rc == ERR_LIMIT and handle is None, "oversized profile must be rejected"
    dst = make_dst(len(src))
    rc = lib.fn_one(oversized, len(oversized), 3, src, len(src) // 3, dst, len(src))
    assert rc == ERR_LIMIT and untouched(dst, len(src))


def test_concurrent_calls(lib, ref):
    jobs = []
    for i in range(24):
        components = (1, 3, 4)[i % 3]
        profile = FIXTURES[components]
        pixels = 1 + (i * 7) % 23
        src = sample_pixels(components, pixels, seed=100 + i)
        want = ref.transform(profile, components, src)
        jobs.append((profile, components, src, pixels, want, i))

    def run(job):
        profile, components, src, pixels, want, i = job
        if i % 2:
            rc, handle = lib.open(profile, components)
            if rc != OK:
                return rc, None, want
            try:
                rc, got = lib.apply(handle, src, pixels)
            finally:
                lib.fn_close(handle)
        else:
            rc, got = lib.one(profile, components, src, pixels)
        return rc, got, want

    with ThreadPoolExecutor(max_workers=4) as pool:
        results = list(pool.map(run, jobs))
    for rc, got, want in results:
        assert rc == OK and got == want, "concurrent conversion mismatch"


def main():
    with tempfile.TemporaryDirectory(prefix="bp_icc_test_") as td:
        tmpdir = Path(td)
        lib = ICCLib(build_library(tmpdir, enabled=True))
        stub = ICCLib(build_library(tmpdir, enabled=False))
        ref = LCMSReference()

        tests = [
            ("Gray/RGB/CMYK conversions match LittleCMS", test_valid_conversions),
            ("chunked batch and handle reuse", test_batch_handle_reuse),
            ("large single batch", test_large_batch),
            ("invalid batch arguments and no-write failures", test_invalid_batch_arguments),
            ("bounded profile validation and fallback safety", test_profile_validation),
            ("concurrent independent calls", test_concurrent_calls),
        ]
        for name, fn in tests:
            fn(lib, ref)
            print("ok:", name)
        test_stub(stub)
        print("ok: absent-lcms2 stub")
    print("PASS: %d ICC colour tests" % (len(tests) + 1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
