#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Revision 2 (/V 1 /R 2, 40-bit RC4) encrypted PDF verification.

Usage:
    python3 tests/encryption_legacy_r2.py /path/to/libkret_pdf_engine.so
    KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/encryption_legacy_r2.py

The own fixtures are embedded in tests/encryption/legacy_r2_fixtures.py as
base64; they were made with pikepdf/libqpdf and need no third-party module.
They cover an empty user and owner password, a nonempty user and owner
password, and a user password whose /P clears the copy/extract bit. Byte
edits derive /Length-omitted, stray-/Length-48 and tampered-/P variants;
another turns /P -12 into the equivalent unsigned literal 4294967284 and
shifts startxref to match. Revision 2 always uses its five-byte key, so
/Length 48 is ignored rather than treated as a different key size; the
tampered /P must fail authentication.

Two public empty-user documents are also checked when the corpus is present:
    bench/manuals/corpus/electronics/microchip_attiny25_45_85_datasheet.pdf
    bench/manuals/corpus/electronics/microchip_mcp3004_mcp3008_datasheet.pdf
Set KRET_PDF_CORPUS to the corpus directory (or to either PDF) when running
outside the full repository checkout. Missing public files are reported as
SKIP, not as a failure.

The tests use only the published passwords and one fixed wrong password per
fixture. Nothing here guesses, searches for or recovers a password. A wrong
supplied password must be rejected even when the empty password would open
the same document. User-password sessions must obey /P bit 5 (copy/extract):
text extraction, character quads and search refuse to decrypt content when it
is clear, while page rendering stays available. The owner password unlocks
all operations.

Exit codes: 0 every check passed, 1 one or more checks failed, 2 setup error.
"""
import argparse
import base64
import ctypes as C
import hashlib
import os
import re
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE / "encryption"))

from encryption import (Engine, ExtractReport, RENDER_H, RENDER_W, SearchHit,  # noqa: E402
                        SetupError, TextSpan, check_rejected, ink_pixels, norm,
                        outlines, pixel, render, search, text_ex, text_legacy)
from legacy_r2_fixtures import FIXTURE_B64, FIXTURE_SHA256  # noqa: E402

ERR_CAP = 1024
USER_PW = b"r2-user-29"
OWNER_PW = b"r2-owner-29"
WRONG_PW = b"not-a-password-for-this-fixture"
LEGACY = "LEGACY"

EXPECTED_TEXT = [
    "Legacy R2 page one ALPHA-2741",
    "Second page survives BRAVO-2742",
]
EXPECTED_OUTLINE = [("Legacy R2 outline DELTA-2744", 0, 0)]

PUBLIC = {
    "attiny25_45_85": {
        "name": "microchip_attiny25_45_85_datasheet.pdf",
        "pages": 234,
        "texts": {
            0: ["ATtiny25/V", "ATtiny45/V", "ATtiny85/V", "Features"],
            1: ["Pin Configurations"],
            117: ["Table 15-2"],
            233: ["Atmel Corporation"],
        },
        "search": "In-System Programmable Flash",
    },
    "mcp3004_mcp3008": {
        "name": "microchip_mcp3004_mcp3008_datasheet.pdf",
        "pages": 40,
        "texts": {
            0: ["MCP3004/3008", "10-Bit", "Features"],
            1: ["NOTES:"],
            20: ["APPLICATIONS INFORMATION"],
            39: ["DS21295D-page 40"],
        },
        "search": "SPI Serial Interface",
    },
}


def decode_fixture(name):
    return base64.b64decode(FIXTURE_B64[name], validate=True)


def replace_once(data, old, new):
    if len(old) != len(new):
        raise AssertionError("in-place edit must keep the xref offsets: %r -> %r" % (old, new))
    if data.count(old) != 1:
        raise AssertionError("expected one %r in fixture, found %d" % (old, data.count(old)))
    return data.replace(old, new, 1)


def replace_and_shift_xref(data, old, new):
    """Replace bytes before the xref and move startxref by the size change."""
    if data.count(old) != 1:
        raise AssertionError("expected one %r in fixture, found %d" % (old, data.count(old)))
    match = re.search(rb"startxref\n(\d+)\n%%EOF", data)
    if not match:
        raise AssertionError("simple fixture must end with a plain startxref")
    delta = len(new) - len(old)
    tail = (b"startxref\n%d\n%%%%EOF" % (int(match.group(1)) + delta) +
            data[match.end():])
    return (data[:match.start()] + tail).replace(old, new, 1)


def build_fixtures():
    """Decode the embedded PDFs and derive the byte-edited variants."""
    out = {name: decode_fixture(name) for name in FIXTURE_B64}
    base = out["r2_empty_owner.pdf"]
    out["r2_nolength.pdf"] = replace_once(base, b"/Length 40", b"/DummyX 40")
    out["r2_length48.pdf"] = replace_once(base, b"/Length 40", b"/Length 48")
    out["r2_tampered_p.pdf"] = replace_once(base, b"/P -12", b"/P -28")
    out["r2_unsigned_p.pdf"] = replace_and_shift_xref(
        base, b"/P -12 ", b"/P 4294967284 ")
    return out


def open_any(eng, path, data, pw, via):
    """pw is LEGACY, None, bytes; via is 'file' or 'mem'."""
    password = None if pw == LEGACY else pw
    via_pw = pw != LEGACY
    if via == "file":
        doc, err = eng._open_file(path, password, via_pw=via_pw)
        return doc, err
    doc, err, _buf = eng._open_memory(data, password, via_pw=via_pw)
    return doc, err


def assert_rejected(eng, name, path, data, pw, secrets, via):
    label = "%s via %s (%s)" % (name, via, pw if not isinstance(pw, bytes) else pw.decode("ascii"))
    doc, err = open_any(eng, path, data, pw, via)
    if doc:
        eng.close(doc)
        raise AssertionError("%s: open succeeded with a password that must not be accepted" % label)
    check_rejected(err, [s.decode("ascii") if isinstance(s, bytes) else s
                         for s in secrets if s != LEGACY], label)
    return "rejected: %s" % norm(err)


def verify_full(eng, doc, ref, label):
    if int(eng.page_count(doc)) != 2:
        raise AssertionError("%s: bp_page_count=%d, expected 2" % (label, eng.page_count(doc)))
    for p in range(2):
        raw = render(eng, doc, p)
        if raw != ref["render"][p]:
            diff = sum(1 for a, b in zip(raw, ref["render"][p]) if a != b)
            raise AssertionError("%s: page %d render differs from clear control in %d bytes"
                                 % (label, p, diff))
        got = norm(" ".join(text_ex(eng, doc, p)))
        if got != ref["text"][p]:
            raise AssertionError("%s: page %d text %r, expected %r" % (label, p, got, ref["text"][p]))
        got_legacy = norm(" ".join(text_legacy(eng, doc, p)))
        if got_legacy != ref["text"][p]:
            raise AssertionError("%s: page %d legacy text %r, expected %r"
                                 % (label, p, got_legacy, ref["text"][p]))
    got_outline = outlines(eng, doc)
    if got_outline != EXPECTED_OUTLINE:
        raise AssertionError("%s: outlines %r, expected %r" % (label, got_outline, EXPECTED_OUTLINE))
    for query, page in (("ALPHA-2741", 0), ("BRAVO-2742", 1)):
        got = search(eng, doc, query)
        if not got or got[0][0] != page or query not in got[0][1]:
            raise AssertionError("%s: search %r returned %r, expected page %d"
                                 % (label, query, [(g[0], g[1]) for g in got], page))
    return "2 pages, render+text+outline+search match clear control"


def check_extract_denied(eng, doc, label):
    spans = C.POINTER(TextSpan)()
    count = C.c_int(-1)
    rc = eng.extract_text(doc, 0, C.byref(spans), C.byref(count))
    try:
        if rc != -1 or count.value != 0:
            raise AssertionError("%s: bp_extract_text returned %d, count %d; expected -1, 0"
                                 % (label, rc, count.value))
    finally:
        if spans:
            eng.free_spans(spans, count.value)

    spans = C.POINTER(TextSpan)()
    count = C.c_int(-1)
    report = ExtractReport()
    report.status = 123
    rc = eng.extract_text_ex(doc, 0, C.byref(spans), C.byref(count), C.byref(report))
    try:
        if rc != -1 or report.status != -1 or count.value != 0:
            raise AssertionError("%s: bp_extract_text_ex returned %d, status %d, count %d; "
                                 "expected -1, -1, 0" % (label, rc, report.status, count.value))
    finally:
        if spans:
            eng.free_spans(spans, count.value)

    fn = getattr(eng.lib, "bp_extract_char_quads", None)
    if fn is None:
        raise SetupError("public symbol bp_extract_char_quads is missing")
    fn.argtypes = [C.c_void_p, C.c_int, C.POINTER(C.c_void_p), C.c_void_p]
    fn.restype = C.c_int
    page = C.c_void_p()
    rc = fn(doc, 0, C.byref(page), None)
    if rc != -1 or page.value:
        raise AssertionError("%s: bp_extract_char_quads returned %d, output %r; expected -1, NULL"
                             % (label, rc, page.value))

    hits = C.POINTER(SearchHit)()
    hc = C.c_int(-1)
    rc = eng.search_text(doc, b"ALPHA-2741", C.byref(hits), C.byref(hc), 8)
    try:
        if rc >= 0 or hc.value != 0:
            raise AssertionError("%s: bp_search_text returned %d with %d hits; expected a refusal"
                                 % (label, rc, hc.value))
    finally:
        if hits:
            eng.free_hits(hits)
    return "text, quads and search refuse copy-disabled user session"


def clear_reference(eng, path):
    doc, err = eng._open_file(path, None, via_pw=False)
    if not doc:
        raise SetupError("bp_open_file(clear.pdf) failed: %s" % err)
    try:
        if int(eng.page_count(doc)) != 2:
            raise SetupError("clear.pdf: page count %d, expected 2" % eng.page_count(doc))
        ref = {"render": [], "text": []}
        for p in range(2):
            raw = render(eng, doc, p)
            got = norm(" ".join(text_ex(eng, doc, p)))
            if got != EXPECTED_TEXT[p]:
                raise SetupError("clear.pdf page %d text %r, expected %r" % (p, got, EXPECTED_TEXT[p]))
            if ink_pixels(raw) < 1000:
                raise SetupError("clear.pdf page %d looks blank" % p)
            ref["render"].append(raw)
            ref["text"].append(got)
        got_rect = pixel(ref["render"][0], (80, 135))
        want = (217, 38, 26, 255)
        if any(abs(got_rect[c] - want[c]) > 3 for c in range(4)):
            raise SetupError("clear.pdf page 0 rectangle pixel %r, expected %r" % (got_rect, want))
        if pixel(ref["render"][0], (10, 10)) != (255, 255, 255, 255):
            raise SetupError("clear.pdf page 0 background is not white")
        if outlines(eng, doc) != EXPECTED_OUTLINE:
            raise SetupError("clear.pdf outlines: %r" % (outlines(eng, doc),))
        return ref
    finally:
        eng.close(doc)


def find_public(name):
    env = os.environ.get("KRET_PDF_CORPUS")
    candidates = []
    if env:
        p = Path(env).expanduser()
        if p.is_file():
            candidates.append(p)
        else:
            candidates.extend([p / name, p / "electronics" / name,
                               p / "bench" / "manuals" / "corpus" / "electronics" / name])
    candidates.append(HERE.parent / "bench" / "manuals" / "corpus" / "electronics" / name)
    for cand in candidates:
        if cand.is_file():
            return cand
    return None


def verify_public(eng, doc, spec, label):
    pages = int(eng.page_count(doc))
    if pages != spec["pages"]:
        raise AssertionError("%s: bp_page_count=%d, expected %d" % (label, pages, spec["pages"]))
    for p, markers in sorted(spec["texts"].items()):
        got = norm(" ".join(text_ex(eng, doc, p)))
        for marker in markers:
            if marker not in got:
                raise AssertionError("%s: page %d text lacks %r (got %r)" % (label, p, marker, got[:300]))
    if ink_pixels(render(eng, doc, 0)) < 1000:
        raise AssertionError("%s: page 0 render looks blank" % label)
    got = search(eng, doc, spec["search"], max_hits=1)
    if not got or got[0][0] != 0 or spec["search"] not in got[0][1]:
        raise AssertionError("%s: search %r returned %r, expected page 0"
                             % (label, spec["search"], [(g[0], g[1]) for g in got]))
    return "%d pages, text+render+search decrypted" % pages


def build_cases(eng, ref, fixtures, tmpdir, public_paths):
    cases = []

    def add(name, fn):
        cases.append((name, fn))

    def path_of(name):
        return tmpdir / name

    def secrets(name):
        if name in ("r2_user.pdf", "r2_user_copy_no.pdf"):
            return [USER_PW, OWNER_PW, WRONG_PW]
        if name in ("r2_empty_owner.pdf", "r2_nolength.pdf", "r2_length48.pdf",
                    "r2_tampered_p.pdf", "r2_unsigned_p.pdf"):
            return [OWNER_PW, WRONG_PW]
        return [WRONG_PW]

    # ---- fixture integrity -------------------------------------------------
    def fixture_hashes():
        for name, want in FIXTURE_SHA256.items():
            got = hashlib.sha256(decode_fixture(name)).hexdigest()
            if got != want:
                raise AssertionError("%s sha256 %s does not match %s" % (name, got, want))
        for name in ("r2_nolength.pdf", "r2_length48.pdf", "r2_tampered_p.pdf"):
            if len(fixtures[name]) != len(fixtures["r2_empty_owner.pdf"]):
                raise AssertionError("%s changed file length" % name)
        if len(fixtures["r2_unsigned_p.pdf"]) != len(fixtures["r2_empty_owner.pdf"]) + 7:
            raise AssertionError("r2_unsigned_p.pdf did not grow by the /P literal delta")
        return "%d embedded PDFs plus 4 derived variants" % len(FIXTURE_SHA256)
    add("api/fixture_sha256", fixture_hashes)

    # ---- clear control through all entry points ----------------------------
    def clear_case(via, pw):
        def run():
            doc, err = open_any(eng, path_of("clear.pdf"), fixtures["clear.pdf"], pw, via)
            if not doc:
                raise AssertionError("clear.pdf via %s (%s) failed: %s" % (via, pw, err))
            try:
                return verify_full(eng, doc, ref, "clear.pdf via %s" % via)
            finally:
                eng.close(doc)
        return run
    for via in ("file", "mem"):
        for label, pw in (("default", LEGACY), ("pw_any", WRONG_PW)):
            add("clear/%s/%s" % (via, label), clear_case(via, pw))

    # ---- 40-bit opens: full content compared with the clear control --------
    open_ok = [
        ("r2_empty_empty.pdf", "legacy", LEGACY),
        ("r2_empty_empty.pdf", "pw_NULL", None),
        ("r2_empty_empty.pdf", "pw_empty", b""),
        ("r2_empty_owner.pdf", "legacy", LEGACY),
        ("r2_empty_owner.pdf", "pw_empty", b""),
        ("r2_empty_owner.pdf", "pw_owner", OWNER_PW),
        ("r2_user.pdf", "pw_user", USER_PW),
        ("r2_user.pdf", "pw_owner", OWNER_PW),
        ("r2_nolength.pdf", "legacy", LEGACY),
        ("r2_nolength.pdf", "pw_owner", OWNER_PW),
        ("r2_length48.pdf", "legacy", LEGACY),
        ("r2_length48.pdf", "pw_owner", OWNER_PW),
        ("r2_unsigned_p.pdf", "legacy", LEGACY),
        ("r2_unsigned_p.pdf", "pw_owner", OWNER_PW),
        ("r2_user_copy_no.pdf", "pw_owner", OWNER_PW),
    ]
    for name, label, pw in open_ok:
        for via in ("file", "mem"):
            def make(name=name, label=label, pw=pw, via=via):
                def run():
                    doc, err = open_any(eng, path_of(name), fixtures[name], pw, via)
                    if not doc:
                        raise AssertionError("%s via %s (%s) failed: %s" % (name, via, label, err))
                    try:
                        return verify_full(eng, doc, ref, "%s via %s" % (name, via))
                    finally:
                        eng.close(doc)
                return run
            add("open_ok/%s/%s/%s" % (name[:-4], via, label), make())

    # ---- wrong or missing passwords are rejected, never retried as empty ---
    rejects = []
    for name in ("r2_empty_empty.pdf", "r2_empty_owner.pdf", "r2_nolength.pdf",
                 "r2_user.pdf", "r2_user_copy_no.pdf"):
        for via in ("file", "mem"):
            rejects.append((name, via, "pw_wrong", WRONG_PW))
    for via in ("file", "mem"):
        rejects.append(("r2_empty_owner.pdf", via, "pw_user_as_owner", USER_PW))
        rejects.append(("r2_user.pdf", via, "legacy", LEGACY))
        rejects.append(("r2_user.pdf", via, "pw_NULL", None))
        rejects.append(("r2_user.pdf", via, "pw_empty", b""))
        rejects.append(("r2_user.pdf", via, "pw_truncated_user", USER_PW[:-1]))
        rejects.append(("r2_user.pdf", via, "pw_truncated_owner", OWNER_PW[:-1]))
        rejects.append(("r2_user_copy_no.pdf", via, "legacy", LEGACY))
        rejects.append(("r2_user_copy_no.pdf", via, "pw_empty", b""))
    for name, via, label, pw in rejects:
        def make(name=name, via=via, label=label, pw=pw):
            def run():
                return assert_rejected(eng, name, path_of(name), fixtures[name], pw,
                                       secrets(name), via)
            return run
        add("reject/%s/%s/%s" % (name[:-4], via, label), make())

    # ---- tampered /P no longer matches the key: fail closed ---------------
    for via in ("file", "mem"):
        for label, pw in (("legacy", LEGACY), ("pw_owner", OWNER_PW), ("pw_other", b"other")):
            def make(via=via, label=label, pw=pw):
                def run():
                    return assert_rejected(eng, "r2_tampered_p.pdf", path_of("r2_tampered_p.pdf"),
                                           fixtures["r2_tampered_p.pdf"], pw,
                                           secrets("r2_tampered_p.pdf"), via)
                return run
            add("reject/r2_tampered_p/%s/%s" % (via, label), make())

    # ---- /P bit 5 (copy/extract): user denied, owner allowed, render stays --
    def copy_no_user():
        doc, err = open_any(eng, path_of("r2_user_copy_no.pdf"),
                            fixtures["r2_user_copy_no.pdf"], USER_PW, "file")
        if not doc:
            raise AssertionError("r2_user_copy_no.pdf user open failed: %s" % err)
        try:
            if int(eng.page_count(doc)) != 2:
                raise AssertionError("copy-no: page count %d, expected 2" % eng.page_count(doc))
            for p in range(2):
                if render(eng, doc, p) != ref["render"][p]:
                    raise AssertionError("copy-no: page %d render differs from clear control" % p)
            if outlines(eng, doc) != EXPECTED_OUTLINE:
                raise AssertionError("copy-no: outlines %r" % (outlines(eng, doc),))
            detail = check_extract_denied(eng, doc, "copy-no user")
            return detail + "; render+outline still available"
        finally:
            eng.close(doc)
    add("permissions/copy_no/user_denied_owner_only", copy_no_user)

    def copy_no_owner():
        doc, err = open_any(eng, path_of("r2_user_copy_no.pdf"),
                            fixtures["r2_user_copy_no.pdf"], OWNER_PW, "file")
        if not doc:
            raise AssertionError("r2_user_copy_no.pdf owner open failed: %s" % err)
        try:
            return verify_full(eng, doc, ref, "copy-no owner")
        finally:
            eng.close(doc)
    add("permissions/copy_no/owner_grants_copy", copy_no_owner)

    # ---- public empty-user legacy documents ---------------------------------
    for key, spec in PUBLIC.items():
        p = public_paths.get(key)
        if p is None:
            continue
        data = p.read_bytes()

        def make_public(spec=spec, p=p, data=data, via="file", pw=LEGACY, reject=False, label="default"):
            def run():
                if reject:
                    return assert_rejected(eng, p.name, p, data, pw, [WRONG_PW], via)
                doc, err = open_any(eng, p, data, pw, via)
                if not doc:
                    raise AssertionError("%s via %s (%s) failed: %s" % (p.name, via, label, err))
                try:
                    return verify_public(eng, doc, spec, "%s via %s" % (p.name, via))
                finally:
                    eng.close(doc)
            return run
        add("public/%s/file/default" % key, make_public(via="file", pw=LEGACY, label="default"))
        add("public/%s/file/empty" % key, make_public(via="file", pw=b"", label="empty"))
        add("public/%s/mem/legacy" % key, make_public(via="mem", pw=LEGACY, label="legacy"))
        add("public/%s/reject/wrong_despite_empty_user" % key,
            make_public(via="file", pw=WRONG_PW, reject=True, label="wrong"))
    return cases


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("library", nargs="?", help="libkret_pdf_engine shared library")
    args = ap.parse_args(argv)
    lib_path = args.library or os.environ.get("KRET_PDF_LIB")
    if not lib_path or not os.path.exists(lib_path):
        print("error: library not found: %r (pass it as an argument or set KRET_PDF_LIB)"
              % (lib_path,), file=sys.stderr)
        return 2
    try:
        fixtures = build_fixtures()
    except Exception as e:  # noqa: BLE001
        print("error: cannot decode embedded fixtures: %s" % e, file=sys.stderr)
        return 2

    public_paths = {}
    for key, spec in PUBLIC.items():
        p = find_public(spec["name"])
        if p is None:
            print("SKIP public/%s (%s not found; set KRET_PDF_CORPUS)" % (key, spec["name"]))
        else:
            public_paths[key] = p

    with tempfile.TemporaryDirectory(prefix="bp-r2-") as td:
        tmpdir = Path(td)
        for name, data in fixtures.items():
            (tmpdir / name).write_bytes(data)
        try:
            eng = Engine(lib_path)
            ref = clear_reference(eng, tmpdir / "clear.pdf")
        except SetupError as e:
            print("error: %s" % e, file=sys.stderr)
            return 2

        cases = build_cases(eng, ref, fixtures, tmpdir, public_paths)
        passed = failed = 0
        for name, fn in cases:
            try:
                detail = fn()
                passed += 1
                print("ok   %-58s %s" % (name, detail or ""))
            except Exception as e:  # noqa: BLE001 - report every case, keep going
                failed += 1
                print("FAIL %-58s %s" % (name, e))

    print("\n%d passed, %d failed, %d total" % (passed, failed, passed + failed))
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
