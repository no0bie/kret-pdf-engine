#!/usr/bin/env python3
"""Live glyph-geometry access for specification lookup through libkret_pdf_engine.

Thin ctypes layer used by the user-facing ``spec_query.py`` CLI and by the
benchmark's live mode.  It opens a PDF, reports its page count and page boxes,
and returns the character quad clusters of one 1-based page, which
``spec_lookup.words_from_quads`` turns into word boxes.  No PDF text is cached
or recorded here, and nothing in this module knows about ground truth.

By default ``Document`` opens through the historical ``bp_open_file`` entry
point, which attempts the empty password.  ``Document(..., password=...)``
uses ``bp_open_file_password`` when the engine exports it; the password is
held only in the call and is never stored on the document, logged or reported.
"""

from __future__ import annotations

import ctypes
import os


class EngineError(RuntimeError):
    """The engine could not open a PDF or extract the requested page."""


class _CharQuad(ctypes.Structure):
    _fields_ = [
        ("x", ctypes.c_double * 4), ("y", ctypes.c_double * 4),
        ("x0", ctypes.c_double), ("y0", ctypes.c_double),
        ("x1", ctypes.c_double), ("y1", ctypes.c_double),
        ("font_size", ctypes.c_double),
        ("text_start", ctypes.c_uint32), ("text_len", ctypes.c_uint32),
        ("codepoint_count", ctypes.c_uint32), ("flags", ctypes.c_uint32),
        ("writing_mode", ctypes.c_uint8), ("reserved", ctypes.c_uint8 * 7),
    ]


class _CharPage(ctypes.Structure):
    _fields_ = [
        ("text", ctypes.c_void_p), ("text_len", ctypes.c_size_t),
        ("quads", ctypes.POINTER(_CharQuad)), ("quad_count", ctypes.c_int),
    ]


class _ExtractReport(ctypes.Structure):
    _fields_ = [("status", ctypes.c_int), ("flags", ctypes.c_uint)]


class _PageBox(ctypes.Structure):
    _fields_ = [
        ("x0", ctypes.c_double), ("y0", ctypes.c_double),
        ("x1", ctypes.c_double), ("y1", ctypes.c_double),
        ("user_unit", ctypes.c_double), ("rotate", ctypes.c_int),
    ]


def load_engine(lib_path: str | os.PathLike):
    """Open libkret_pdf_engine and bind the symbols used for live extraction."""
    lib = ctypes.CDLL(str(lib_path))
    lib.bp_open_file.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_open_file.restype = ctypes.c_void_p
    # Optional entry point: a library built without decryption does not export
    # it, and the legacy empty-password open must keep working there.
    password_open = getattr(lib, "bp_open_file_password", None)
    if password_open is not None:
        password_open.argtypes = [
            ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t,
        ]
        password_open.restype = ctypes.c_void_p
    lib._bp_open_file_password = password_open
    lib.bp_close.argtypes = [ctypes.c_void_p]
    lib.bp_close.restype = None
    lib.bp_page_count.argtypes = [ctypes.c_void_p]
    lib.bp_page_count.restype = ctypes.c_int
    lib.bp_page_info.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(_PageBox)]
    lib.bp_page_info.restype = ctypes.c_int
    lib.bp_extract_char_quads.argtypes = [
        ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.POINTER(_CharPage)),
        ctypes.POINTER(_ExtractReport),
    ]
    lib.bp_extract_char_quads.restype = ctypes.c_int
    lib.bp_free_char_quads.argtypes = [ctypes.POINTER(_CharPage)]
    lib.bp_free_char_quads.restype = None
    return lib


def password_open_available(lib) -> bool:
    """True when the loaded engine exports ``bp_open_file_password``."""
    return getattr(lib, "_bp_open_file_password", None) is not None


class Document:
    """One open PDF; use as a context manager so bp_close always runs.

    ``password`` is ``None`` for the legacy empty-password open (the default)
    or a bytes-like secret passed only to ``bp_open_file_password``.
    """

    def __init__(self, lib, pdf_path: str | os.PathLike,
                 password: bytes | bytearray | None = None):
        self.lib = lib
        self.pdf_path = os.fsencode(str(pdf_path))
        error = ctypes.create_string_buffer(1024)
        if password is None:
            # Default: legacy entry point, which attempts the empty password.
            self._doc = lib.bp_open_file(self.pdf_path, error, len(error))
        else:
            opener = getattr(lib, "_bp_open_file_password", None)
            if opener is None:
                raise EngineError(
                    "the engine library does not export bp_open_file_password; "
                    "a build with encrypted-PDF support is required for a password")
            # ctypes copies the secret into this NUL-terminated buffer; the
            # buffer is wiped right after the engine checks the password.  The
            # secret never appears in argv, output, reports or error text.
            secret = ctypes.create_string_buffer(bytes(password))
            try:
                self._doc = opener(self.pdf_path,
                                   ctypes.cast(secret, ctypes.c_char_p),
                                   error, len(error))
            finally:
                ctypes.memset(secret, 0, len(secret))
        if not self._doc:
            detail = error.value.decode("utf-8", "replace") or "unknown error"
            raise EngineError(f"cannot open {os.fsdecode(self.pdf_path)}: {detail}")

    def __enter__(self) -> "Document":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def close(self) -> None:
        if getattr(self, "_doc", None):
            self.lib.bp_close(self._doc)
            self._doc = None

    @property
    def page_count(self) -> int:
        return int(self.lib.bp_page_count(self._doc))

    def page_box(self, page: int) -> dict | None:
        """CropBox (fallback MediaBox) of one 1-based page, in PDF user units."""
        if page < 1:
            raise ValueError("page numbers are 1-based")
        box = _PageBox()
        if self.lib.bp_page_info(self._doc, page - 1, ctypes.byref(box)) != 0:
            return None
        return {"x0": box.x0, "y0": box.y0, "x1": box.x1, "y1": box.y1,
                "user_unit": box.user_unit, "rotate": int(box.rotate)}

    def char_quads(self, page: int) -> dict:
        """Character quads of one 1-based page plus the engine's completion report."""
        if page < 1:
            raise ValueError("page numbers are 1-based")
        char_page = ctypes.POINTER(_CharPage)()
        report = _ExtractReport()
        status = self.lib.bp_extract_char_quads(
            self._doc, page - 1, ctypes.byref(char_page), ctypes.byref(report))
        quads: list[dict] = []
        try:
            if status not in (0, 1):  # OK or TRUNCATED (0/1); INVALID/ALLOC are negative
                raise EngineError(
                    f"bp_extract_char_quads status {status} on "
                    f"{os.fsdecode(self.pdf_path)} p{page}")
            if not char_page:
                raise EngineError(
                    f"bp_extract_char_quads returned no page for "
                    f"{os.fsdecode(self.pdf_path)} p{page}")
            cp = char_page.contents
            buf = ctypes.string_at(cp.text, cp.text_len) if cp.text and cp.text_len else b""
            for i in range(cp.quad_count):
                q = cp.quads[i]
                text = buf[q.text_start:q.text_start + q.text_len].decode("utf-8", "replace")
                quads.append({
                    "text": text, "x0": q.x0, "y0": q.y0, "x1": q.x1, "y1": q.y1,
                    "fs": q.font_size, "wm": q.writing_mode, "flags": q.flags,
                })
        finally:
            if char_page:
                self.lib.bp_free_char_quads(char_page)
        return {"quads": quads, "status": int(status), "flags": int(report.flags)}


def extract_char_quads(lib, pdf_path: str | os.PathLike, page: int) -> list[dict]:
    """Return the character clusters of one 1-based page as plain dicts."""
    with Document(lib, pdf_path) as doc:
        return doc.char_quads(page)["quads"]


__all__ = ["EngineError", "Document", "load_engine", "extract_char_quads",
           "password_open_available"]
