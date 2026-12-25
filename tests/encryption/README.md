# Offline encryption fixtures

Synthetic, project-owned PDFs for verifying standard security handler support
(RC4-128 and AES-128, empty and nonempty user passwords) through the public C
API. They are committed as binary files so `tests/encryption.py` runs offline
with nothing but Python's standard library and the engine's shared library.

No third-party document is included, and nothing here guesses, searches for
or recovers a password: every password below is a published test constant.

## Fixtures

| File | Bytes | Encryption | User password | Owner password (generator only) |
| --- | ---: | --- | --- | --- |
| `clear.pdf` | 1841 | none (control) | none | none |
| `rc4_128_empty.pdf` | 2311 | `/V 4 /R 4`, `/CFM /V2`, 128-bit RC4 | empty | `encqa25-rc4-owner` |
| `rc4_128_user.pdf` | 2311 | `/V 4 /R 4`, `/CFM /V2`, 128-bit RC4 | `encqa25-rc4-user` | `encqa25-rc4-owner` |
| `aes_128_empty.pdf` | 2706 | `/V 4 /R 4`, `/CFM /AESV2`, 128-bit AES | empty | `encqa25-aes-owner` |
| `aes_128_user.pdf` | 2706 | `/V 4 /R 4`, `/CFM /AESV2`, 128-bit AES | `encqa25-aes-user` | `encqa25-aes-owner` |

All four encrypted files use `/StmF /StdCF` and `/StrF /StdCF`,
`/EncryptMetadata false`, permissions `/P -1028` (everything allowed), and an
`/ID` shared with the clear control (static ID).

`manifest.json` records the sha256 and size of every committed file, the
encryption dictionary values read back by pypdf, the generator versions and
the published passwords. `tests/encryption.py` checks every file's sha256
against the manifest before running, so a corrupted or swapped fixture fails
loudly.

## What is inside each PDF

Same content and object layout in all five files; only encryption differs.

- **Pages**: two, 300 x 200 pt. Page 1 paints a red-filled rectangle
  (RGB 0.85, 0.15, 0.10; 20 40 120 50 re f) and three Helvetica text lines:
  `Encryption verification fixture`,
  `Quarterly report ENC25: alpha 137, bravo 246`, `Page one of two`.
  Page 2 paints a blue-filled rectangle (0.10, 0.30, 0.80) and two lines:
  `Second page survives object streams`, `Last line marker zulu-25`.
  The content streams are Flate-compressed and encrypted.
- **Object stream**: one `/ObjStm` holds two compressed (type-2 xref)
  objects: the Helvetica font dictionary and the outline item
  (`/Title (ENC25 outline chapter)`). The `/ObjStm` itself is an encrypted
  stream; the strings inside it must not be decrypted a second time. The
  outline title read back by `bp_get_outlines()` proves both directions:
  the stream was decrypted and the embedded string was left alone.
- **Top-level strings**: the Text annotation on page 1
  (`/Contents (ENC25 annotation note)`, `/T (ENC25 annot author)`) and the
  document information dictionary (`/Title (ENC25 document title)`,
  `/Author (ENC25 fixture author)`, `/Subject (ENC25 strings and contents)`)
  stay outside the object stream, so their strings are encrypted one by one
  with the string filter (`/StrF`). `bp_get_annotations()` exposes the
  annotation author and contents; the Info strings are checked by the
  generator only.
- **Xref stream**: classic `/Type /XRef` stream with `/W [1 3 1]`, `/Root`
  and `/Info` in its dictionary. It is never encrypted.

None of the plaintext markers (`ENC25`, `Quarterly report`, `zulu-25`,
`Helvetica`, the titles, the annotation note) occurs in the raw bytes of any
encrypted fixture; the generator asserts this and the test checks the
decrypted results instead.

## Provenance

The base document is built by hand in `make_fixtures.py` (PDF 1.7 bytes:
catalog, pages, page, font, content streams, outlines, annotation, info,
one object stream, one xref stream). It is then rewritten with a maintained
library so that encryption, object streams and xref streams come from an
implementation independent of this engine:

- writer: **pikepdf 10.0.2** (bundled **libqpdf 12.2.0**, `qpdf` 12.2.0),
  `Pdf.save(..., object_stream_mode=preserve, compress_streams=True,
  static_id=True, encryption=Encryption(owner, user, R=4, aes=..., metadata=False))`;
- checker run inside the generator: **pypdf 6.1.1** with
  **cryptography 51.0.1**: decrypts each file with the published user
  password, rejects a wrong password, confirms three compressed objects in
  one `/ObjStm`, confirms `/Info` is top-level, reads back the outline title,
  annotation contents, Info strings and page text;
- base document sha256: `4bb91e0c654d1daec65b49904e4da1fdcd014d9c9096728ffa88c1e0038ec76a`;
- the generator also asserts that none of the plaintext markers (`ENC25`,
  `Quarterly report`, `Encryption verification fixture`, `alpha 137, bravo
  246`, `Second page survives`, `zulu-25`, `Helvetica`) occurs anywhere in
  the raw bytes of an encrypted file.

Regenerate (needs network for uv to fetch the pinned wheels; the test suite
does not):

```sh
uv run --with pikepdf==10.0.2 --with pypdf==6.1.1 --with cryptography==51.0.1 \
    python3 tests/encryption/make_fixtures.py
```

`clear.pdf` and the two RC4 files are byte-identical across runs. The AES-128
files get a fresh random IV/salt for every encrypted string and stream, so
their bytes and sha256 change on every regeneration: commit the PDFs and the
rewritten `manifest.json` together.

Independent cross-checks made when the committed files were generated:

- **poppler 26.12.0** (`pdfinfo`, `pdftotext`): reports `Encrypted: yes
  (algorithm:RC4)` or `(algorithm:AES)` and 2 pages for the encrypted files,
  `Encrypted: no` for the control; extracts the same text as the control with
  the published user password (or no password for the `_empty` files);
  rejects a wrong password for all four, including the `_empty` files;
- **Ghostscript 10.08.1** (`-sDEVICE=ppmraw -r72`): renders all four
  encrypted files byte-identically to the control (360136-byte PPM) when
  given the published user password, and reports "Password did not work" for
  a wrong password on the `_user` files. (Ghostscript falls back to the empty
  user password on the `_empty` files when a wrong one is supplied, unlike
  qpdf/pypdf/poppler; that is a Ghostscript leniency, not a fixture defect.)
- **pikepdf 10.0.2 / pypdf 6.1.1**: both reject a wrong password on the
  `_empty` files too.

## Running the tests

```sh
make -j                       # build/libkret_pdf_engine.so
python3 tests/encryption.py build/libkret_pdf_engine.so
# or: KRET_PDF_LIB=build/libkret_pdf_engine.so python3 tests/encryption.py
```

Python 3 standard library only (`ctypes`, `hashlib`, `json`); no pip install,
no network. Exit codes: 0 all checks passed, 1 one or more checks failed,
2 setup error.

API contract exercised (see `include/kret_pdf_engine.h`):

```c
bp_doc *bp_open_file_password(const char *path, const char *password,
                              char *err_buf, size_t err_cap);
bp_doc *bp_open_memory_password(const uint8_t *data, size_t len,
                                const char *password, char *err_buf, size_t err_cap);
bp_doc *bp_open_file(const char *path, char *err_buf, size_t err_cap);
bp_doc *bp_open_memory(const uint8_t *data, size_t len, char *err_buf, size_t err_cap);
```

- `NULL` and `""` passwords both mean the empty password.
- The legacy entry points behave as if the empty password was passed.
- A missing or wrong password returns `NULL`, and the error message mentions
  "password" without echoing the supplied or the expected password.

The suite has 50 checks:

1. **Symbols and fixture integrity**: the two password symbols are exported;
   every fixture matches its manifest sha256.
2. **Successful opens with full verification** (30): each open path
   (`bp_open_file_password`, `bp_open_memory_password`, and the legacy
   entry points) for the clear control (with `NULL`, `""`, no password, and a
   nonempty password that must be ignored) and the `_empty` fixtures (no
   password, `NULL`, `""`), plus the `_user` fixtures with their published
   user password. Every successful open must give 2 pages with the 300 x 200
   box; both pages must render **byte-identically** to the clear control,
   with the expected rectangle colour and white background and at least
   1000 ink pixels (so a decrypted-but-blank page cannot pass); text from
   `bp_extract_text_ex` (status OK, flags 0) and `bp_extract_text` must match
   the control and contain the expected lines; the outline title (a string
   inside the encrypted object stream) and the annotation author/contents
   (strings of a top-level object, encrypted one by one) must decrypt;
   `bp_search_text` must find `Quarterly report ENC25`, `bravo 246` (page 0)
   and `zulu-25` (page 1). Memory opens also verify the caller's buffer was
   not modified.
3. **Rejected opens** (18): the `_user` fixtures with no password (legacy
   API), `NULL` and `""`; both `_user` fixtures with a wrong password and
   with a truncated near-miss of the real one; both `_empty` fixtures with a
   wrong nonempty password. Each via file and memory. Every rejection must
   return `NULL`, set a non-empty error containing "password"
   (case-insensitive) and not echo any supplied or expected password.

The published owner passwords are never accepted as an unlock credential by
these tests' expectations; owner-password unlock is not exercised. Only the
fixed wrong passwords in `tests/encryption.py` are used for rejection, and
the fixtures contain no other secrets.

Expected result on a baseline without the feature: the clear-control cases
pass, and the encrypted cases fail (missing symbols, or wrong pixels / a
user-password document opened by the legacy entry point).

## Legacy revision 2 fixtures

`tests/encryption_legacy_r2.py` covers the 40-bit RC4 Standard handler
(`/V 1 /R 2`). Its own fixtures live in `tests/encryption/legacy_r2_fixtures.py`
as base64 text generated with pikepdf 10.0.2 (libqpdf), so applying the patch
needs no binary diff or third-party package. Run it with the built library:

    python3 tests/encryption_legacy_r2.py build/libkret_pdf_engine.so

It exercises empty and explicit user/owner passwords, rejection of wrong
passwords without fallback to the empty password, `/P` copy enforcement
(bit 2 all-permissions and owner sessions exempt), rejection of a tampered
`/P`, `/Length` omitted or stray, signed and unsigned `/P` literals, and the
public empty-user `attiny25_45_85` and `mcp3004_mcp3008` datasheets when the
corpus is present (`KRET_PDF_CORPUS` may point at their directory or at the
repository root).
