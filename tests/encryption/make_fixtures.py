#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Regenerate the offline encrypted-PDF fixtures in tests/encryption/.

Run with the pinned writer (pikepdf/qpdf) and the independent checker (pypdf):

    uv run --with pikepdf==10.0.2 --with pypdf==6.1.1 --with cryptography==51.0.1 \
        python3 tests/encryption/make_fixtures.py

The test suite itself (tests/encryption.py) never imports pikepdf or pypdf:
it only reads the committed PDFs and the manifest written here.

Every PDF is synthetic and owned by this project. Passwords are published
test constants; nothing here guesses or recovers a password.

The base document is built by hand below (PDF 1.7: xref stream, one /ObjStm
holding the font and the outline item, a top-level annotation and top-level
/Info whose strings are encrypted one by one).
libqpdf then rewrites it with object-stream mode "preserve" so the same
object layout is kept for the clear control and all four encrypted variants.
With --static-id the clear and RC4 files are byte-reproducible; the AES-128
files get a fresh random IV/salt for every encrypted string and stream, so
their bytes and sha256 change on every run. Commit the PDFs and the
regenerated manifest.json together.
"""
import hashlib
import io
import json
import sys
import zlib
from pathlib import Path

OUT = Path(__file__).resolve().parent

PAGE_W, PAGE_H = 300, 200

# Plain-text markers that must be absent from every encrypted file's bytes.
MARKERS = [
    b"ENC25",
    b"Encryption verification fixture",
    b"Quarterly report",
    b"alpha 137, bravo 246",
    b"Second page survives",
    b"zulu-25",
    b"Helvetica",
]

CONTENT_1 = b"""q
0.850 0.150 0.100 rg
20 40 120 50 re f
Q
BT
/F1 16 Tf
0 0 0 rg
1 0 0 1 20 176 Tm
(Encryption verification fixture) Tj
/F1 11 Tf
1 0 0 1 20 154 Tm
(Quarterly report ENC25: alpha 137, bravo 246) Tj
1 0 0 1 20 138 Tm
(Page one of two) Tj
ET
"""

CONTENT_2 = b"""q
0.100 0.300 0.800 rg
20 40 120 50 re f
Q
BT
/F1 14 Tf
0 0 0 rg
1 0 0 1 20 176 Tm
(Second page survives object streams) Tj
/F1 11 Tf
1 0 0 1 20 154 Tm
(Last line marker zulu-25) Tj
ET
"""

OBJ5 = b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>"
OBJ9 = (b"<< /Title (ENC25 outline chapter) /Parent 8 0 R "
        b"/Dest [3 0 R /Fit] >>")
OBJ10 = (b"<< /Type /Annot /Subtype /Text /Rect [262 20 284 42] "
         b"/Contents (ENC25 annotation note) /T (ENC25 annot author) "
         b"/Name /Comment /C [1 0.8 0] >>")
OBJ11 = (b"<< /Title (ENC25 document title) /Author (ENC25 fixture author) "
         b"/Subject (ENC25 strings and contents) "
         b"/Producer (encqa25 offline fixture) >>")

# Objects 5 (font) and 9 (outline item, with its /Title string) live in
# object stream 12: the stream is encrypted as a whole and the strings inside
# it must not be decrypted again. Object 10 (annotation) and object 11
# (document info) stay top-level, so their strings are encrypted one by one
# with the string filter (/StrF).
OBJSTM_MEMBERS = [(5, OBJ5), (9, OBJ9)]

PASSWORDS = {
    "clear.pdf": None,
    "rc4_128_empty.pdf": {"user": "", "owner": "encqa25-rc4-owner"},
    "rc4_128_user.pdf": {"user": "encqa25-rc4-user", "owner": "encqa25-rc4-owner"},
    "aes_128_empty.pdf": {"user": "", "owner": "encqa25-aes-owner"},
    "aes_128_user.pdf": {"user": "encqa25-aes-user", "owner": "encqa25-aes-owner"},
}
ALGORITHM = {
    "clear.pdf": None,
    "rc4_128_empty.pdf": ("RC4", False),
    "rc4_128_user.pdf": ("RC4", False),
    "aes_128_empty.pdf": ("AES", True),
    "aes_128_user.pdf": ("AES", True),
}


def stream_obj(dict_body: bytes, data: bytes) -> bytes:
    return (b"<< " + dict_body + b" /Length " + str(len(data)).encode() + b" >>\nstream\n"
            + data + b"\nendstream")


def build_base() -> bytes:
    """Hand-built PDF 1.7 base: xref stream, one ObjStm, classic top-level objects."""
    out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offsets = {}

    def add(num: int, body: bytes) -> None:
        offsets[num] = len(out)
        out.extend(b"%d 0 obj\n" % num + body + b"\nendobj\n")

    add(1, b"<< /Type /Catalog /Pages 2 0 R /Outlines 8 0 R >>")
    add(2, b"<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>")
    add(3, b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] "
           b"/Resources << /Font << /F1 5 0 R >> >> /Contents 6 0 R "
           b"/Annots [10 0 R] >>")
    add(4, b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] "
           b"/Resources << /Font << /F1 5 0 R >> >> /Contents 7 0 R >>")
    add(6, stream_obj(b"", CONTENT_1))
    add(7, stream_obj(b"", CONTENT_2))
    add(8, b"<< /Type /Outlines /First 9 0 R /Last 9 0 R /Count 1 >>")
    # Annotation 10 is top-level: /Contents and /T are individually encrypted strings.
    add(10, OBJ10)

    # Object stream 12 holds objects 5 and 9 (font dictionary, outline item).
    header = b""
    body = b""
    for num, obj in OBJSTM_MEMBERS:
        header += b"%d %d " % (num, len(body))
        body += obj + b"\n"
    objstm_plain = header + body
    add(12, stream_obj(b"/Type /ObjStm /N %d /First %d /Filter /FlateDecode"
                       % (len(OBJSTM_MEMBERS), len(header)),
                       zlib.compress(objstm_plain)))

    # Object 11 (Info) is top-level and deliberately outside the object stream.
    add(11, OBJ11)

    # Xref stream 13: W [1 3 1], entries for objects 0..13.
    xref_num = 13
    size = 14
    offsets[xref_num] = len(out)
    rows = bytearray()
    rows += bytes([0]) + (0).to_bytes(3, "big") + bytes([255])          # 0: free
    in_stm = {num: idx for idx, (num, _) in enumerate(OBJSTM_MEMBERS)}
    for num in range(1, size):
        if num == xref_num:
            rows += bytes([1]) + offsets[num].to_bytes(3, "big") + bytes([0])
        elif num in in_stm:
            rows += bytes([2]) + (12).to_bytes(3, "big") + bytes([in_stm[num]])
        elif num in offsets:
            rows += bytes([1]) + offsets[num].to_bytes(3, "big") + bytes([0])
        else:
            raise AssertionError("no xref row for object %d" % num)
    file_id = hashlib.md5(b"encqa25-base-fixture").hexdigest().encode()
    xref_body = (b"/Type /XRef /Size 14 /W [1 3 1] /Root 1 0 R /Info 11 0 R "
                 b"/ID [<" + file_id + b"> <" + file_id + b">] /Length " + str(len(rows)).encode())
    add(xref_num, stream_obj(xref_body, bytes(rows)))
    out.extend(b"startxref\n%d\n%%%%EOF\n" % offsets[xref_num])
    return bytes(out)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main() -> int:
    import pikepdf
    import pypdf

    OUT.mkdir(parents=True, exist_ok=True)
    import cryptography

    base = build_base()
    manifest = {"generator": {}, "fixtures": {}, "markers": [m.decode() for m in MARKERS]}
    manifest["generator"] = {
        "writer": "pikepdf %s (libqpdf %s)" % (pikepdf.__version__, pikepdf.__libqpdf_version__),
        "checker": "pypdf %s" % pypdf.__version__,
        "crypto": "cryptography %s" % cryptography.__version__,
        "base_sha256": hashlib.sha256(base).hexdigest(),
        "reproducible": "clear.pdf and rc4_128_*.pdf are byte-identical across runs; "
                        "aes_128_*.pdf use fresh random IV/salt per run, so their "
                        "sha256 changes on regeneration",
    }

    for name, pw in PASSWORDS.items():
        alg = ALGORITHM[name]
        with pikepdf.open(io.BytesIO(base)) as pdf:
            enc = None
            if pw is not None:
                enc = pikepdf.Encryption(owner=pw["owner"], user=pw["user"], R=4,
                                         aes=alg[1], metadata=False)
            dst = OUT / name
            pdf.save(dst, object_stream_mode=pikepdf.ObjectStreamMode.preserve,
                     compress_streams=True, static_id=True, encryption=enc)

        raw = dst.read_bytes()
        clear = pw is None
        record = {"sha256": sha256(dst), "bytes": len(raw), "encrypted": not clear,
                  "algorithm": alg[0] if alg else None, "user_password": "", "owner_password": ""}
        if pw is not None:
            record["user_password"] = pw["user"]
            record["owner_password"] = pw["owner"]
            for m in MARKERS:
                assert m not in raw, (name, "plaintext marker leaked:", m)

        # ---- structure assertions through pypdf (independent reader) ----
        reader = pypdf.PdfReader(str(dst))
        assert reader.is_encrypted == (not clear), name
        if not clear:
            assert reader.decrypt(pw["user"]) == pypdf.PasswordType.USER_PASSWORD, name
        else:
            assert b"/Encrypt" not in raw[-2048:], name
        # Exactly two compressed (type-2) objects, both in one /ObjStm, and an
        # xref stream: the document keeps its object streams.
        comp = {int(k): (int(v[0]), int(v[1])) for k, v in reader.xref_objStm.items()}
        assert len(comp) == 2, (name, comp)
        assert len({stm for stm, _ in comp.values()}) == 1, (name, comp)
        objstm_num = next(iter(comp.values()))[0]
        assert b"/Type /ObjStm" in raw and b"/Type /XRef" in raw, name
        root = reader.trailer["/Root"]
        assert root["/Pages"]["/Count"] == 2, name
        assert len(reader.pages) == 2, name
        page1 = reader.pages[0]
        # Font and outline item are compressed objects: the outline /Title
        # string lives inside the encrypted object stream.
        font_ref = page1["/Resources"].raw_get("/Font").get_object().raw_get("/F1")
        outline_ref = root.raw_get("/Outlines").get_object().raw_get("/First")
        for ref in (font_ref, outline_ref):
            assert isinstance(ref, pypdf.generic.IndirectObject), (name, type(ref))
            assert int(ref.idnum) in comp, (name, ref)
        compressed_nums = sorted(int(r.idnum) for r in (font_ref, outline_ref))
        assert compressed_nums == sorted(comp), (name, compressed_nums, sorted(comp))
        assert str(font_ref.get_object()["/BaseFont"]) == "/Helvetica", name
        assert str(outline_ref.get_object()["/Title"]) == "ENC25 outline chapter", name
        # The annotation dictionary and the document information dictionary
        # stay top-level (not compressed): their strings are encrypted one by
        # one as PDF string objects.
        annot_ref = page1.raw_get("/Annots").get_object()[0]
        info_ref = reader.trailer.raw_get("/Info")
        for label, ref in (("annot", annot_ref), ("info", info_ref)):
            assert isinstance(ref, pypdf.generic.IndirectObject), (name, label, type(ref))
            assert int(ref.idnum) not in comp and int(ref.idnum) != objstm_num, (name, label, ref)
        annot = annot_ref.get_object()
        assert str(annot["/Contents"]) == "ENC25 annotation note", name
        assert str(annot["/T"]) == "ENC25 annot author", name
        info = info_ref.get_object()
        assert str(info["/Title"]) == "ENC25 document title", name
        assert str(info["/Author"]) == "ENC25 fixture author", name
        t1 = page1.extract_text()
        t2 = reader.pages[1].extract_text()
        assert "Encryption verification fixture" in t1 and "bravo 246" in t1, (name, t1)
        assert "Second page survives object streams" in t2 and "zulu-25" in t2, (name, t2)

        if not clear:
            encdict = reader.trailer["/Encrypt"].get_object()
            v = int(encdict["/V"]); r = int(encdict["/R"])
            cf = encdict["/CF"]["/StdCF"]
            cfm = str(cf["/CFM"]); length = int(cf.get("/Length", 0)) or int(encdict.get("/Length", 0))
            assert (v, r) == (4, 4), (name, v, r)
            assert cfm == ("/AESV2" if alg[0] == "AES" else "/V2"), (name, cfm)
            assert length == 16, (name, length)
            assert str(encdict["/StmF"]) == "/StdCF" and str(encdict["/StrF"]) == "/StdCF", name
            permissions = int(encdict["/P"])
            assert -(2 ** 31) <= permissions < 2 ** 31, (name, permissions)
            record["encrypt_dict"] = {"V": v, "R": r, "CFM": cfm[1:], "Length_bits": length * 8,
                                      "StmF": "StdCF", "StrF": "StdCF", "P": permissions}
            # Wrong user password is rejected by the independent reader too.
            wrong = pypdf.PdfReader(str(dst))
            assert wrong.decrypt("definitely-not-the-password") == pypdf.PasswordType.NOT_DECRYPTED, name
        else:
            record["encrypt_dict"] = None

        manifest["fixtures"][name] = record
        pdfinfo = "objstm members %s, Info top-level" % sorted(comp)
        print("wrote %-18s %6d bytes  %-4s %-8s %s" % (
            name, len(raw), "enc" if not clear else "clear",
            (alg[0] if alg else "-"), pdfinfo))

    (OUT / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    print("wrote manifest.json")
    return 0


if __name__ == "__main__":
    sys.exit(main())
