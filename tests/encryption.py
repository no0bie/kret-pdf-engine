#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Offline encrypted-PDF verification through the public C API.

Usage:
    python3 tests/encryption.py /path/to/libkret_pdf_engine.so
    KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/encryption.py

Everything needed is in tests/encryption/: five synthetic PDFs and their
manifest.json (sha256, passwords, encryption parameters). No third-party
Python package and no network access are required; the fixtures were made
ahead of time with pikepdf/libqpdf (see tests/encryption/README.md).

Fixtures (all owned by this project, two pages, one /ObjStm holding the font
and the outline item, top-level annotation and /Info strings each encrypted
on their own, xref stream):

    clear.pdf           unencrypted control
    rc4_128_empty.pdf   /V 4 /R 4, /CFM /V2  (RC4-128), empty user password
    rc4_128_user.pdf    /V 4 /R 4, /CFM /V2  (RC4-128), user password below
    aes_128_empty.pdf   /V 4 /R 4, /CFM /AESV2 (AES-128), empty user password
    aes_128_user.pdf    /V 4 /R 4, /CFM /AESV2 (AES-128), user password below

API contract under test:
    bp_open_file_password(path, password, err, cap)
    bp_open_memory_password(data, len, password, err, cap)
    bp_open_file(path, err, cap) / bp_open_memory(data, len, err, cap)
    NULL and "" passwords both mean the empty password; the legacy entry
    points behave as if the empty password had been passed. A missing or
    wrong password returns NULL with an error message that mentions
    "password" and never echoes the supplied or the expected password.

Only the published fixture passwords are used. Nothing here guesses,
searches for or recovers a password.

Exit codes: 0 every check passed, 1 one or more checks failed, 2 setup error.
"""
import argparse
import ctypes as C
import hashlib
import json
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
FIXTURE_DIR = HERE / "encryption"
RENDER_W, RENDER_H = 300, 200
ERR_CAP = 1024

# The rectangle each page paints, and the pixel that lands inside it at
# RENDER_W x RENDER_H (page 0: red, page 1: blue). See make_fixtures.py.
RECT_PIXEL = (80, 135)
BG_PIXEL = (10, 10)
EXPECTED_RECT = [(217, 38, 26), (26, 77, 204)]
RECT_TOL = 3
MIN_INK_PIXELS = 1000  # non-white pixels in the control: 8690 (p0), 7921 (p1)

# The clear control's text per page, in reading order.
EXPECTED_TEXT = [
    ["Encryption verification fixture",
     "Quarterly report ENC25: alpha 137, bravo 246",
     "Page one of two"],
    ["Second page survives object streams",
     "Last line marker zulu-25"],
]

# Published test constants. "user" is the open password; the owner password
# was used by the generator only and is recorded so reject paths can prove
# it is not echoed either.
PASSWORDS = {
    "clear.pdf": {"user": None, "owner": ""},
    "rc4_128_empty.pdf": {"user": None, "owner": "encqa25-rc4-owner"},
    "rc4_128_user.pdf": {"user": "encqa25-rc4-user", "owner": "encqa25-rc4-owner"},
    "aes_128_empty.pdf": {"user": None, "owner": "encqa25-aes-owner"},
    "aes_128_user.pdf": {"user": "encqa25-aes-user", "owner": "encqa25-aes-owner"},
}
# Fixtures that open with the empty password.
EMPTY_PASSWORD_FIXTURES = ["clear.pdf", "rc4_128_empty.pdf", "aes_128_empty.pdf"]
# Fixtures that need a nonempty user password.
USER_PASSWORD_FIXTURES = ["rc4_128_user.pdf", "aes_128_user.pdf"]

# Fixed wrong passwords used only to check rejection (not guessing).
WRONG_PASSWORD = "not-a-password-for-this-fixture"


# ---------------------------------------------------------------------------
# Public C API declarations (include/kret_pdf_engine.h)
# ---------------------------------------------------------------------------

class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double),
                ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


class PageBox(C.Structure):
    _fields_ = [("x0", C.c_double), ("y0", C.c_double),
                ("x1", C.c_double), ("y1", C.c_double),
                ("user_unit", C.c_double), ("rotate", C.c_int)]


class TextSpan(C.Structure):
    _fields_ = [("text", C.c_char_p),
                ("x0", C.c_double), ("y0", C.c_double),
                ("x1", C.c_double), ("y1", C.c_double),
                ("font_size", C.c_double)]


class ExtractReport(C.Structure):
    _fields_ = [("status", C.c_int), ("flags", C.c_uint)]


class SearchHit(C.Structure):
    _fields_ = [("page_idx", C.c_int), ("snippet", C.c_char * 256),
                ("x0", C.c_double), ("y0", C.c_double),
                ("x1", C.c_double), ("y1", C.c_double)]


class OutlineItem(C.Structure):
    _fields_ = [("title", C.c_char_p), ("page_idx", C.c_int), ("level", C.c_int)]


class Annot(C.Structure):
    _fields_ = [("subtype", C.c_char_p), ("author", C.c_char_p),
                ("contents", C.c_char_p),
                ("x0", C.c_double), ("y0", C.c_double),
                ("x1", C.c_double), ("y1", C.c_double),
                ("color", C.c_float * 3)]


class SetupError(RuntimeError):
    pass


def _text(ptr):
    return ptr.decode("utf-8", "replace") if ptr else ""


def norm(s):
    return " ".join(s.split())


class Engine:
    """Thin ctypes binding over the public API; file and memory entry points."""

    def __init__(self, path):
        self.lib = C.CDLL(os.path.abspath(path))
        lib = self.lib

        def bind(name, argtypes, restype):
            try:
                fn = getattr(lib, name)
            except AttributeError:
                raise SetupError("public symbol %s is missing from %s" % (name, path))
            fn.argtypes, fn.restype = argtypes, restype
            return fn

        vp, sz, cp = C.c_void_p, C.c_size_t, C.c_char_p
        self.open_file = bind("bp_open_file", [cp, cp, sz], vp)
        self.open_memory = bind("bp_open_memory", [vp, sz, cp, sz], vp)
        # The two password entry points are resolved leniently so a baseline
        # library without them still runs the control cases and reports the
        # missing symbols as failures instead of a setup error.
        self.open_file_pw = self._optional("bp_open_file_password", [cp, cp, cp, sz], vp)
        self.open_memory_pw = self._optional("bp_open_memory_password", [vp, sz, cp, cp, sz], vp)

        self.close = bind("bp_close", [vp], None)
        self.page_count = bind("bp_page_count", [vp], C.c_int)
        self.page_info = bind("bp_page_info", [vp, C.c_int, C.POINTER(PageBox)], C.c_int)
        self.render_page = bind("bp_render_page", [vp, C.c_int, C.c_int, C.c_int,
                                                   C.POINTER(RenderOpts), C.POINTER(C.c_uint8)],
                                C.c_int)
        self.extract_text = bind("bp_extract_text", [vp, C.c_int, C.POINTER(C.POINTER(TextSpan)),
                                                     C.POINTER(C.c_int)], C.c_int)
        self.extract_text_ex = bind("bp_extract_text_ex",
                                    [vp, C.c_int, C.POINTER(C.POINTER(TextSpan)),
                                     C.POINTER(C.c_int), C.POINTER(ExtractReport)], C.c_int)
        self.free_spans = bind("bp_free_text_spans", [C.POINTER(TextSpan), C.c_int], None)
        self.get_outlines = bind("bp_get_outlines", [vp, C.POINTER(C.POINTER(OutlineItem)),
                                                     C.POINTER(C.c_int), C.c_int], C.c_int)
        self.free_outlines = bind("bp_free_outlines", [C.POINTER(OutlineItem), C.c_int], None)
        self.get_annotations = bind("bp_get_annotations", [vp, C.c_int, C.POINTER(C.POINTER(Annot)),
                                                           C.POINTER(C.c_int)], C.c_int)
        self.free_annotations = bind("bp_free_annotations", [C.POINTER(Annot), C.c_int], None)
        self.search_text = bind("bp_search_text", [vp, cp, C.POINTER(C.POINTER(SearchHit)),
                                                   C.POINTER(C.c_int), C.c_int], C.c_int)
        self.free_hits = bind("bp_free_search_hits", [C.POINTER(SearchHit)], None)

    def _optional(self, name, argtypes, restype):
        fn = getattr(self.lib, name, None)
        if fn is not None:
            fn.argtypes, fn.restype = argtypes, restype
        return fn

    # -- open helpers -------------------------------------------------------
    def _open_file(self, path, password, via_pw):
        err = C.create_string_buffer(ERR_CAP)
        if via_pw:
            if self.open_file_pw is None:
                raise SetupError("bp_open_file_password is not exported")
            doc = self.open_file_pw(os.fsencode(str(path)), password, err, ERR_CAP)
        else:
            doc = self.open_file(os.fsencode(str(path)), err, ERR_CAP)
        return doc, _text(err.value)

    def _open_memory(self, data, password, via_pw):
        # A writable copy with no extra NUL: the API takes (pointer, length)
        # and must treat the buffer as read-only.
        buf = C.create_string_buffer(data, len(data))
        err = C.create_string_buffer(ERR_CAP)
        ptr = C.cast(buf, C.c_void_p)
        if via_pw:
            if self.open_memory_pw is None:
                raise SetupError("bp_open_memory_password is not exported")
            doc = self.open_memory_pw(ptr, len(data), password, err, ERR_CAP)
        else:
            doc = self.open_memory(ptr, len(data), err, ERR_CAP)
        return doc, _text(err.value), buf


# ---------------------------------------------------------------------------
# Document probes
# ---------------------------------------------------------------------------

def render(eng, doc, page):
    opts = RenderOpts()
    opts.num_threads = 1
    opts.bg_rgba = 0xFFFFFFFF
    buf = (C.c_uint8 * (RENDER_W * RENDER_H * 4))()
    rc = eng.render_page(doc, page, RENDER_W, RENDER_H, C.byref(opts), buf)
    if rc != 0:
        raise AssertionError("bp_render_page(page=%d) returned %d" % (page, rc))
    return bytes(buf)


def pixel(raw, xy):
    x, y = xy
    o = (y * RENDER_W + x) * 4
    return tuple(raw[o:o + 4])


def ink_pixels(raw):
    return sum(1 for o in range(0, len(raw), 4) if raw[o:o + 3] != b"\xff\xff\xff")


def text_ex(eng, doc, page):
    spans = C.POINTER(TextSpan)()
    count = C.c_int(-1)
    report = ExtractReport()
    report.status = 123
    report.flags = 0xFFFFFFFF
    rc = eng.extract_text_ex(doc, page, C.byref(spans), C.byref(count), C.byref(report))
    if rc != 0:
        raise AssertionError("bp_extract_text_ex(page=%d) returned %d" % (page, rc))
    if report.status != 0 or report.flags != 0:
        raise AssertionError("bp_extract_text_ex(page=%d): status=%d flags=%#x"
                             % (page, report.status, report.flags))
    try:
        n = int(count.value)
        if n < 0:
            raise AssertionError("bp_extract_text_ex(page=%d) returned count %d" % (page, n))
        return [norm(_text(spans[i].text)) for i in range(n)]
    finally:
        eng.free_spans(spans, count.value)


def text_legacy(eng, doc, page):
    spans = C.POINTER(TextSpan)()
    count = C.c_int(-1)
    rc = eng.extract_text(doc, page, C.byref(spans), C.byref(count))
    if rc != 0:
        raise AssertionError("bp_extract_text(page=%d) returned %d" % (page, rc))
    try:
        n = int(count.value)
        if n <= 0:
            raise AssertionError("bp_extract_text(page=%d) returned %d spans" % (page, n))
        return [norm(_text(spans[i].text)) for i in range(n)]
    finally:
        eng.free_spans(spans, count.value)


def outlines(eng, doc):
    items = C.POINTER(OutlineItem)()
    count = C.c_int(-1)
    rc = eng.get_outlines(doc, C.byref(items), C.byref(count), 16)
    if rc != 0:
        raise AssertionError("bp_get_outlines returned %d" % rc)
    try:
        return [(_text(items[i].title), int(items[i].page_idx), int(items[i].level))
                for i in range(int(count.value))]
    finally:
        eng.free_outlines(items, count.value)


def annotations(eng, doc, page):
    items = C.POINTER(Annot)()
    count = C.c_int(-1)
    rc = eng.get_annotations(doc, page, C.byref(items), C.byref(count))
    if rc != 0:
        raise AssertionError("bp_get_annotations(page=%d) returned %d" % (page, rc))
    try:
        return [(_text(items[i].subtype), _text(items[i].author), _text(items[i].contents))
                for i in range(int(count.value))]
    finally:
        eng.free_annotations(items, count.value)


def search(eng, doc, query, max_hits=8):
    hits = C.POINTER(SearchHit)()
    count = C.c_int(-1)
    rc = eng.search_text(doc, query.encode("utf-8"), C.byref(hits), C.byref(count), max_hits)
    if rc != 0:
        raise AssertionError("bp_search_text(%r) returned %d" % (query, rc))
    try:
        return [(int(hits[i].page_idx), _text(hits[i].snippet))
                for i in range(int(count.value))]
    finally:
        eng.free_hits(hits)


def verify_open_document(eng, doc, name, ref):
    """Full content check of a successfully opened document against the clear control."""
    pages = int(eng.page_count(doc))
    if pages != 2:
        raise AssertionError("%s: bp_page_count=%d, expected 2" % (name, pages))
    for p in range(pages):
        box = PageBox()
        rc = eng.page_info(doc, p, C.byref(box))
        if rc != 0:
            raise AssertionError("%s: bp_page_info(page=%d) returned %d" % (name, p, rc))
        got_box = (box.x0, box.y0, box.x1, box.y1, box.user_unit, box.rotate)
        if got_box != (0.0, 0.0, 300.0, 200.0, 1.0, 0):
            raise AssertionError("%s: page %d box %r, expected (0,0,300,200,1,0)"
                                 % (name, p, got_box))

        # --- rendering: byte-identical to the clear control, and really inked
        raw = render(eng, doc, p)
        if raw != ref["render"][p]:
            diff = sum(1 for a, b in zip(raw, ref["render"][p]) if a != b)
            raise AssertionError("%s: page %d render differs from clear control in %d bytes"
                                 % (name, p, diff))
        got_rect = pixel(raw, RECT_PIXEL)
        want = EXPECTED_RECT[p] + (255,)
        if any(abs(got_rect[c] - want[c]) > RECT_TOL for c in range(3)) or got_rect[3] != 255:
            raise AssertionError("%s: page %d rectangle pixel %r, expected %r"
                                 % (name, p, got_rect, want))
        if pixel(raw, BG_PIXEL) != (255, 255, 255, 255):
            raise AssertionError("%s: page %d background pixel %r is not white"
                                 % (name, p, pixel(raw, BG_PIXEL)))
        if ink_pixels(raw) < MIN_INK_PIXELS:
            raise AssertionError("%s: page %d looks blank (%d ink pixels)"
                                 % (name, p, ink_pixels(raw)))

        # --- extraction: same text as the control and the expected markers
        got_ex = text_ex(eng, doc, p)
        joined_ex = norm(" ".join(got_ex))
        if joined_ex != ref["text"][p]:
            raise AssertionError("%s: page %d text %r, control has %r"
                                 % (name, p, joined_ex, ref["text"][p]))
        for marker in EXPECTED_TEXT[p]:
            if marker not in joined_ex:
                raise AssertionError("%s: page %d text lacks %r (got %r)"
                                     % (name, p, marker, joined_ex))
        got_legacy = norm(" ".join(text_legacy(eng, doc, p)))
        if got_legacy != ref["text"][p]:
            raise AssertionError("%s: page %d legacy text %r, control has %r"
                                 % (name, p, got_legacy, ref["text"][p]))

    # --- strings decrypted from inside the object stream
    got_outlines = outlines(eng, doc)
    if got_outlines != [("ENC25 outline chapter", 0, 0)]:
        raise AssertionError("%s: outlines %r" % (name, got_outlines))
    got_annots = annotations(eng, doc, 0)
    if ("Text", "ENC25 annot author", "ENC25 annotation note") not in got_annots:
        raise AssertionError("%s: annotations %r" % (name, got_annots))

    # --- search over the decrypted text (uses the per-document span cache)
    for query, want_page in (("Quarterly report ENC25", 0), ("bravo 246", 0), ("zulu-25", 1)):
        got = search(eng, doc, query)
        if not got or got[0][0] != want_page or query not in got[0][1]:
            raise AssertionError("%s: search %r returned %r, expected page %d"
                                 % (name, query, [(g[0], g[1]) for g in got], want_page))


def check_rejected(err_text, secret_values, context):
    """A rejected open must say 'password' and echo no secret."""
    stripped = err_text.strip()
    if not stripped:
        raise AssertionError("%s: open was rejected but err_buf is empty" % context)
    if "password" not in stripped.lower():
        raise AssertionError("%s: error %r does not mention 'password'" % (context, stripped))
    for secret in secret_values:
        if secret and secret in stripped:
            raise AssertionError("%s: error %r echoes a password" % (context, stripped))


# ---------------------------------------------------------------------------
# Test cases
# ---------------------------------------------------------------------------

def build_cases(eng, ref, fixtures):
    cases = []

    def add(name, fn):
        cases.append((name, fn))

    def fixture(name):
        return fixtures[name]

    def secrets_of(name, wrong=None):
        pw = PASSWORDS[name]
        out = [pw["owner"]]
        if pw["user"]:
            out.append(pw["user"])
        if wrong:
            out.append(wrong)
        return out

    # ---- API surface ------------------------------------------------------
    def api_symbols():
        missing = [n for n, fn in (("bp_open_file_password", eng.open_file_pw),
                                   ("bp_open_memory_password", eng.open_memory_pw)) if fn is None]
        if missing:
            raise AssertionError("missing public symbols: %s" % ", ".join(missing))
    add("api/password_symbols", api_symbols)

    def api_manifest():
        manifest = json.loads((FIXTURE_DIR / "manifest.json").read_text())
        for fname in PASSWORDS:
            want = manifest["fixtures"][fname]["sha256"]
            got = hashlib.sha256(fixture(fname)).hexdigest()
            if got != want:
                raise AssertionError("%s sha256 %s does not match manifest %s" % (fname, got, want))
    add("api/fixture_manifest_sha256", api_manifest)

    # ---- successful opens: full content verification ----------------------
    # (fixture, label, via, password) with via in {"file", "mem"};
    # password is a (kind, value): "NULL" -> None, "empty"/"user" -> bytes,
    # "ignored" -> a nonempty password on the clear control.
    opens = []
    for name in ["clear.pdf"]:
        for via in ("file", "mem"):
            for label, pw in (("default", "LEGACY"), ("pw_NULL", None),
                              ("pw_empty", b""), ("pw_ignored", b"irrelevant-password")):
                opens.append((name, label, via, pw))
    for name in ["rc4_128_empty.pdf", "aes_128_empty.pdf"]:
        for via in ("file", "mem"):
            for label, pw in (("default", "LEGACY"), ("pw_NULL", None), ("pw_empty", b"")):
                opens.append((name, label, via, pw))
    for name in USER_PASSWORD_FIXTURES:
        pw = PASSWORDS[name]["user"].encode("ascii")
        for via in ("file", "mem"):
            opens.append((name, "pw_user", via, pw))

    def make_open_case(name, via, pw, expect_success, wrong_for_secret=None):
        def run():
            data = fixture(name)
            if via == "file":
                doc, err = eng._open_file(FIXTURE_DIR / name, pw if pw != "LEGACY" else None,
                                          via_pw=(pw != "LEGACY"))
                buf = None
            else:
                doc, err, buf = eng._open_memory(data, pw if pw != "LEGACY" else None,
                                                 via_pw=(pw != "LEGACY"))
            if not expect_success:
                if doc:
                    eng.close(doc)
                    raise AssertionError("%s via %s: open succeeded with a password that must "
                                         "not be accepted" % (name, via))
                check_rejected(err, secrets_of(name, wrong_for_secret), "%s via %s" % (name, via))
                return "rejected: %s" % norm(err)
            if not doc:
                raise AssertionError("%s via %s: open failed: %s" % (name, via, err.strip()))
            try:
                verify_open_document(eng, doc, "%s via %s" % (name, via), ref)
            finally:
                eng.close(doc)
            if buf is not None and bytes(buf) != data:
                raise AssertionError("%s via memory: the caller's buffer was modified" % name)
            return "2 pages, render+text+outlines+annots+search match control"
        return run

    for name, label, via, pw in opens:
        add("open_ok/%s/%s/%s" % (name[:-4], via, label), make_open_case(name, via, pw, True))

    # ---- rejected opens: missing, empty, wrong, near-miss passwords --------
    rejects = []
    # Empty-password encrypted fixtures: the legacy API and NULL/"" open them,
    # but any nonempty password is not a valid password for them.
    for name in ["rc4_128_empty.pdf", "aes_128_empty.pdf"]:
        for via in ("file", "mem"):
            rejects.append((name, via, "pw_wrong", WRONG_PASSWORD.encode("ascii")))
    # User-password fixtures: legacy default, NULL and "" all mean the empty
    # password, which is not authorised; a wrong password and a truncated
    # near-miss of the real one are rejected too.
    for name in USER_PASSWORD_FIXTURES:
        real = PASSWORDS[name]["user"]
        for via in ("file", "mem"):
            rejects.append((name, via, "default", "LEGACY"))
            rejects.append((name, via, "pw_NULL", None))
            rejects.append((name, via, "pw_empty", b""))
            rejects.append((name, via, "pw_wrong", WRONG_PASSWORD.encode("ascii")))
            rejects.append((name, via, "pw_truncated", real[:-1].encode("ascii")))

    for name, via, label, pw in rejects:
        wrong = pw.decode("ascii") if isinstance(pw, bytes) and label == "pw_wrong" else None
        add("reject/%s/%s/%s" % (name[:-4], via, label),
            make_open_case(name, via, pw, False, wrong))

    return cases


def clear_reference(eng, fixtures):
    """Render and extract clear.pdf through the legacy API: the control values."""
    path = FIXTURE_DIR / "clear.pdf"
    doc, err = eng._open_file(path, None, via_pw=False)
    if not doc:
        raise SetupError("bp_open_file(clear.pdf) failed: %s" % err)
    try:
        if int(eng.page_count(doc)) != 2:
            raise SetupError("clear.pdf: bp_page_count=%d, expected 2" % eng.page_count(doc))
        ref = {"render": [], "text": [], "spans": []}
        for p in range(2):
            raw = render(eng, doc, p)
            spans = text_ex(eng, doc, p)
            joined = norm(" ".join(spans))
            for marker in EXPECTED_TEXT[p]:
                if marker not in joined:
                    raise SetupError("clear.pdf page %d text %r lacks %r" % (p, joined, marker))
            if pixel(raw, BG_PIXEL) != (255, 255, 255, 255):
                raise SetupError("clear.pdf page %d background is not white" % p)
            got_rect = pixel(raw, RECT_PIXEL)[:3]
            if any(abs(got_rect[c] - EXPECTED_RECT[p][c]) > RECT_TOL for c in range(3)):
                raise SetupError("clear.pdf page %d rectangle pixel %r, expected %r"
                                 % (p, got_rect, EXPECTED_RECT[p]))
            if ink_pixels(raw) < MIN_INK_PIXELS:
                raise SetupError("clear.pdf page %d looks blank" % p)
            ref["render"].append(raw)
            ref["text"].append(joined)
            ref["spans"].append(spans)
        if outlines(eng, doc) != [("ENC25 outline chapter", 0, 0)]:
            raise SetupError("clear.pdf outlines: %r" % (outlines(eng, doc),))
        if ("Text", "ENC25 annot author", "ENC25 annotation note") not in annotations(eng, doc, 0):
            raise SetupError("clear.pdf annotations: %r" % (annotations(eng, doc, 0),))
        return ref
    finally:
        eng.close(doc)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("library", nargs="?", help="libkret_pdf_engine shared library")
    args = ap.parse_args(argv)
    lib_path = args.library or os.environ.get("KRET_PDF_LIB")
    if not lib_path or not os.path.exists(lib_path):
        print("error: library not found: %r (pass it as an argument or set KRET_PDF_LIB)"
              % (lib_path,), file=sys.stderr)
        return 2
    if not FIXTURE_DIR.is_dir():
        print("error: fixture directory not found: %s" % FIXTURE_DIR, file=sys.stderr)
        return 2
    fixtures = {}
    for fname in PASSWORDS:
        path = FIXTURE_DIR / fname
        if not path.is_file():
            print("error: fixture not found: %s" % path, file=sys.stderr)
            return 2
        fixtures[fname] = path.read_bytes()

    try:
        eng = Engine(lib_path)
        ref = clear_reference(eng, fixtures)
    except SetupError as e:
        print("error: %s" % e, file=sys.stderr)
        return 2

    cases = build_cases(eng, ref, fixtures)
    passed = failed = 0
    for name, fn in cases:
        try:
            detail = fn()
            passed += 1
            print("ok   %-46s %s" % (name, detail or ""))
        except Exception as e:  # noqa: BLE001 - report every case, keep going
            failed += 1
            print("FAIL %-46s %s" % (name, e))

    print("\n%d passed, %d failed, %d total" % (passed, failed, passed + failed))
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
