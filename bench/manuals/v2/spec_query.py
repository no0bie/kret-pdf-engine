#!/usr/bin/env python3
"""Query one printed specification cell of a real PDF manual.

Ask a PDF page a plain question: *what does row R print under column C?*  The
page is read live through ``libkret_pdf_engine`` (``bp_extract_char_quads``),
its glyph geometry is turned into word boxes by the reusable ``spec_lookup``
module, and the answer is the printed value with its bound unit plus the word
boxes that prove it.  Nothing here reads ground truth, benchmark cases or
per-document tables: any text-based PDF and any printed row/column anchors
work.

Encrypted PDFs
--------------
Without a password option the CLI keeps the legacy ``bp_open_file`` open,
which attempts the empty password: unencrypted PDFs and encrypted PDFs whose
user password is empty work normally, and any other encrypted PDF is refused
with ``encrypted_pdf``.  An engine library that does not export
``bp_open_file_password`` has no decryption path, so default mode refuses any
encrypted file before extraction.  ``--ask-password`` prompts on the
controlling terminal with echo disabled; ``--password-stdin`` reads one line
from a pipe or file and refuses a terminal.  Both pass the secret only to
``bp_open_file_password(path, password, error, capacity)`` and need an engine
library that exports it (``password_unsupported`` otherwise).

No option takes the password as an argument value: the secret is never placed
in argv or shell history, is never echoed, and is never written to stdout,
JSON, reports or error messages (the engine's own error names "password"
without echoing the supplied or expected secret).  This tool never guesses,
searches for or recovers a password; only a valid user or owner password of
the document can open it.  Permissions are enforced by the engine and never
bypassed here: a PDF opened as a user session (the default empty-password
open included) whose ``/P`` flags withhold copying or extracting text (bit 5
and bit 2 both clear) is not extracted; the query returns
``extraction_failed`` (exit 2) with no result, evidence or page text.

Optional ``--condition TEXT`` requires a unique, contiguous printed test
condition in the selected parameter's geometry group (from that parameter row
to the next parameter row). Missing or repeated matches are refused as
``missing_condition`` or ``ambiguous_condition``. No answer or reference data
is used to pick a condition.

Coordinates are normalised top-down page coordinates ``[x0, y0, x1, y1]`` in
``[0, 1]`` (the engine's char-quad space); each evidence item lists its words
with their boxes and a union ``box``.  The evidence carries the matched header
anchor, the row anchor (also when the label wraps over two printed lines), the
cell words and the unit word(s), with the unit's source: ``cell`` (printed
next to or attached to the number), ``unit_column`` (the row's cell under the
header's Unit/Units column) or ``merged_unit_cell`` (a unit centred over
several rows).  The page's CropBox in PDF user units and its rotation are
reported under ``evidence.page`` as metadata.

Answers
-------
``status: "ok"`` (exit 0) only when one row, one table section and exactly one
quantity with a bound unit were found.  Otherwise the query refuses with a
machine-readable ``reason_code`` and ``status: "refused"`` (exit 1):

* ``missing_header`` / ``missing_row`` / ``empty_cell``: an anchor or cell is
  not printed on the page;
* ``dash_cell`` / ``missing_value``: no printed number in the cell;
* ``ambiguous_row`` / ``ambiguous_header``: more than one row, header hit or
  table section on the page answers the question;
* ``ambiguous_value``: the cell prints more than one number (a range or a
  pair of limits), so there is no single value;
* ``missing_unit``: a value is printed but no unit can be bound to it.

Usage errors (bad arguments, missing library or PDF, unreadable PDF, encrypted
PDF without a usable password, missing password support, page out of range,
truncated extraction, copy-restricted extraction) return ``status: "error"``
with exit 2.  ``--json`` prints the same JSON to stdout or writes it to a
file.

Commands
--------
  python3 bench/manuals/v2/spec_query.py PDF --page 3 --row "Dropout voltage" \\
      --column Max
  python3 bench/manuals/v2/spec_query.py PDF --page 5 --row "Common-mode rejection ratio" \\
      --column MIN --condition "fCM = 60Hz"
  python3 bench/manuals/v2/spec_query.py PDF --page 46 --row "600.0 mV" \\
      --column Resolution --json
  python3 bench/manuals/v2/spec_query.py PDF --page 38 --row "Supply voltage" \\
      --column Max --lib build/libkret_pdf_engine.so --json answer.json
  python3 bench/manuals/v2/spec_query.py PDF --page 3 --row "Dropout voltage" \\
      --column Max --ask-password
  secret-source | python3 bench/manuals/v2/spec_query.py PDF --page 3 \\
      --row "Dropout voltage" --column Max --password-stdin

Exit codes: 0 answer found; 1 refused (missing, ambiguous, dash, no value or
no unit); 2 usage, configuration, PDF, password, page or extraction error.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import spec_lookup  # noqa: E402
import spec_pdf  # noqa: E402

SCHEMA = "bestpdf-spec-query/v1"
ENV_LIB = "KRET_PDF_ENGINE_LIB"
ENV_LIB_ALIASES = ("KRET_PDF_LIB",)
DEFAULT_LIB_NAMES = ("libkret_pdf_engine.so", "libkret_pdf_engine.dylib",
                     "libkret_pdf_engine.dll")
# Trailer / xref-stream entry of an encrypted PDF.  Default mode uses it to
# refuse encrypted files up front on an engine without bp_open_file_password,
# and to name an empty-password open failure ``encrypted_pdf``.  Whether text
# may be extracted is decided by the engine's ``/P`` check, never by this
# marker.
_ENCRYPT_RE = re.compile(rb"/Encrypt\s*(?:\d+\s+\d+\s+R|<<)")


def default_library() -> Path | None:
    """Library from $KRET_PDF_ENGINE_LIB, else the repository's build/ output."""
    for name in (ENV_LIB,) + ENV_LIB_ALIASES:
        env = os.environ.get(name)
        if env:
            return Path(env)
    for name in DEFAULT_LIB_NAMES:
        candidate = ROOT / "build" / name
        if candidate.is_file():
            return candidate
    return None


def encryption_marker(pdf_path: str | os.PathLike) -> bool:
    """True when the file tail carries a PDF /Encrypt trailer or xref entry."""
    path = Path(pdf_path)
    size = path.stat().st_size
    window = 8 * 1024 * 1024
    with open(path, "rb") as handle:
        start = max(0, size - window)
        handle.seek(start)
        chunk = handle.read()
    if start > 0:
        # Keep a partial match at the window seam from hiding the entry.
        handle = open(path, "rb")
        try:
            handle.seek(start - 64)
            chunk = handle.read(64) + chunk
        finally:
            handle.close()
    return bool(_ENCRYPT_RE.search(chunk))


class PasswordError(RuntimeError):
    """A password could not be read securely; the message never holds it."""


def _validated_password(secret: bytearray) -> bytearray:
    """Reject NUL (the C API takes a NUL-terminated string); keep spaces."""
    if b"\x00" in secret:
        secret[:] = b"\x00" * len(secret)
        raise PasswordError("the password contains a NUL byte, which the engine cannot accept")
    return secret


def read_password_tty(prompt: str = "PDF password (not echoed): ") -> bytearray:
    """Read one password line from the controlling terminal without echo.

    The prompt is written to /dev/tty, never to stdout, so ``--json`` stays
    clean.  There is no fallback to a plain stdin read: without a terminal
    this raises PasswordError and the caller should use --password-stdin.
    """
    try:
        import termios
    except ImportError as exc:  # non-POSIX platform
        raise PasswordError("--ask-password needs a POSIX terminal; use --password-stdin "
                            "to read the password from a pipe or file") from exc
    try:
        fd = os.open("/dev/tty", os.O_RDWR | getattr(os, "O_NOCTTY", 0))
    except OSError as exc:
        raise PasswordError("--ask-password found no controlling terminal; use "
                            "--password-stdin to read the password from a pipe or file") from exc
    try:
        try:
            restore = termios.tcgetattr(fd)
            quiet = list(restore)
            quiet[3] &= ~(termios.ECHO | getattr(termios, "ECHONL", 0))
            termios.tcsetattr(fd, termios.TCSAFLUSH, quiet)
        except termios.error as exc:
            raise PasswordError("--ask-password cannot configure the terminal; use "
                                "--password-stdin to read the password from a pipe or file") from exc
        secret = bytearray()
        shown = False
        try:
            os.write(fd, prompt.encode("utf-8", "replace"))
            shown = True
            while True:
                char = os.read(fd, 1)
                if not char:
                    raise PasswordError("end of input while reading the password from the "
                                        "terminal; nothing was opened")
                if char in (b"\n", b"\r"):
                    break
                secret.extend(char)
        except OSError as exc:
            secret[:] = b"\x00" * len(secret)
            raise PasswordError("cannot read the password from the terminal: "
                                f"{exc.strerror or 'I/O error'}") from exc
        except BaseException:
            secret[:] = b"\x00" * len(secret)
            raise
        finally:
            try:
                termios.tcsetattr(fd, termios.TCSADRAIN, restore)
            except termios.error:
                pass
            if shown:
                try:
                    os.write(fd, b"\n")
                except OSError:
                    pass
        return _validated_password(secret)
    finally:
        os.close(fd)


def read_password_stdin(stream=None) -> bytearray:
    """Read one password line from stdin without echoing or logging it.

    Only the first line is consumed; a trailing LF or CRLF is removed and all
    other bytes (including spaces) are kept.  A terminal is refused because it
    would echo typed input: use --ask-password there instead.
    """
    if stream is None:
        stdin = sys.stdin
        try:
            interactive = stdin is None or stdin.isatty()
        except (AttributeError, ValueError):
            interactive = True
        if interactive:
            raise PasswordError("--password-stdin reads the password from a pipe or file, "
                                "not a terminal; use --ask-password so it is not echoed")
        stream = getattr(stdin, "buffer", stdin)
    try:
        raw = stream.readline()
    except OSError as exc:
        raise PasswordError("cannot read the password from stdin: "
                            f"{exc.strerror or 'I/O error'}") from exc
    if isinstance(raw, str):
        raw = raw.encode("utf-8")
    if raw.endswith(b"\n"):
        raw = raw[:-1]
        if raw.endswith(b"\r"):
            raw = raw[:-1]
    return _validated_password(bytearray(raw))


def _query_block(pdf: str, page: int, row: str, column: str,
                 condition: str | None = None) -> dict:
    query = {"pdf": pdf, "page": page, "row": row, "column": column}
    if condition is not None:
        query["condition"] = condition
    return query


def _error(query: dict, code: str, message: str, **extra) -> dict:
    report = {"schema": SCHEMA, "status": "error", "reason_code": code,
              "reasons": [message], "query": query}
    report.update(extra)
    return report


def _refused(query: dict, code: str, reasons: list[str], evidence: dict,
             extraction: dict, pairs: list | None = None, cell: str | None = None) -> dict:
    report = {"schema": SCHEMA, "status": "refused", "reason_code": code,
              "reasons": reasons or [code], "query": query, "result": None,
              "evidence": evidence, "extraction": extraction}
    if pairs:
        report["candidate_pairs"] = pairs
    if cell is not None:
        report["cell"] = cell
    return report


def _evidence(ex: dict, page: dict, row: str, column: str, unit: str | None,
              ex_evidence: dict | None = None) -> dict:
    raw = ex_evidence if ex_evidence is not None else (ex.get("evidence") or {})
    evidence: dict = {
        "coordinates": raw.get("coordinates", spec_lookup.COORDINATES),
        "page": page,
    }
    for name in ("header", "row", "cell", "unit"):
        item = raw.get(name)
        evidence[name] = dict(item) if item is not None else None
    if evidence["header"] is not None:
        evidence["header"]["anchor"] = column
    if evidence["row"] is not None:
        evidence["row"]["anchor"] = row
    if evidence["cell"] is not None:
        evidence["cell"]["kind"] = ex.get("cell_kind")
    if evidence["unit"] is not None:
        evidence["unit"]["canonical"] = unit
        evidence["unit"]["printed_unit"] = ex.get("unit_cell", "")
    return evidence


def _page_block(doc: spec_pdf.Document, page: int, page_count: int) -> dict:
    box = doc.page_box(page)
    block: dict = {"number": page, "index": page - 1, "page_count": page_count}
    if box is not None:
        block["crop_box"] = {key: round(float(box[key]), 6) for key in ("x0", "y0", "x1", "y1")}
        block["crop_box_units"] = "PDF user units"
        block["rotate"] = box["rotate"]
        block["user_unit"] = box["user_unit"]
    return block


def _classify(ex: dict, row: str, column: str) -> tuple[str, str, list[str], list]:
    """Map a spec_lookup result to (status, reason_code, reasons, pairs)."""
    reasons = list(ex.get("reasons") or [])
    pairs = ex.get("pairs") or []
    if not ex.get("row_located") or not ex.get("header_located"):
        code = ex.get("failure") or "missing_anchor"
        if code not in ("missing_header", "missing_row", "empty_cell"):
            code = "missing_anchor"
        return "refused", code, reasons, pairs
    if not ex.get("row_unique"):
        if not reasons:
            reasons.append(f"row anchor {row!r} does not identify one row in column {column!r}")
        return "refused", "ambiguous_row", reasons, pairs
    sections = int(ex.get("header_candidates_with_content", 1) or 0)
    if not ex.get("header_unique") or sections > 1:
        if sections > 1:
            reasons.append(f"header anchor {column!r} matches {sections} table sections "
                           "with row content on this page")
        if not reasons:
            reasons.append(f"header anchor {column!r} does not identify one column")
        return "refused", "ambiguous_header", reasons, pairs
    if len(pairs) > 1:
        reasons.append(f"cell {ex.get('cell', '')!r} prints {len(pairs)} quantities {pairs}; "
                       "a single value is ambiguous")
        return "refused", "ambiguous_value", reasons, pairs
    if not pairs:
        if ex.get("cell_kind") == "dash":
            reasons.append(f"cell {ex.get('cell', '')!r} is a dash-only placeholder "
                           "(no printed value)")
            return "refused", "dash_cell", reasons, pairs
        reasons.append(f"no number parsed from cell {ex.get('cell', '')!r}")
        return "refused", "missing_value", reasons, pairs
    if pairs[0][1] is None:
        reasons.append(f"value {pairs[0][0]} in cell {ex.get('cell', '')!r} has no printed "
                       "or unit-column unit to bind to it")
        return "refused", "missing_unit", reasons, pairs
    return "ok", None, reasons, pairs


def query_page(words: list[dict], page: dict, row: str, column: str,
               ex_evidence: dict | None = None,
               condition: str | None = None) -> dict:
    """Answer one lookup on already-extracted page word boxes (no PDF needed).

    This is the pure entry point: ``words`` are word boxes from
    ``spec_lookup.words_from_quads`` or ``recorded_words_to_boxes`` and
    ``page`` is the evidence page block (number, index, page_count...).
    """
    if condition is None:
        ex = spec_lookup.extract_quantity(words, row, column)
    else:
        ex = spec_lookup.extract_quantity_conditioned(words, row, column, condition)
    status, code, reasons, pairs = _classify(ex, row, column)
    condition_ev = ex.get("condition")
    if condition_ev is not None and condition_ev["status"] != "unique":
        status = "refused"
        code = "missing_condition" if condition_ev["status"] == "absent" else "ambiguous_condition"
        reasons = [f"condition {condition!r} has {condition_ev['status']} association "
                   "within the selected parameter group"]
    if condition is not None and not ex.get("row_located"):
        condition_ev = {"anchor": condition, "status": "absent", "matches": []}
        status, code = "refused", "missing_condition"
        reasons = [f"condition {condition!r} cannot be associated without a located parameter row"]
    unit = pairs[0][1] if status == "ok" else None
    evidence = _evidence(ex, page, row, column, unit, ex_evidence)
    base = {"schema": SCHEMA, "status": status, "query": {
        "pdf": page.get("pdf"), "page": page.get("number"), "row": row, "column": column}}
    if condition is not None:
        base["query"]["condition"] = condition
        evidence["condition"] = condition_ev
    if status == "ok":
        return {
            "schema": SCHEMA, "status": "ok", "query": base["query"],
            "result": {"value": pairs[0][0], "unit": pairs[0][1],
                       "cell": ex.get("cell", ""), "pairs": pairs,
                       "unit_from_merged_cell": bool(ex.get("unit_from_merged_cell"))},
            "evidence": evidence, "reasons": reasons,
        }
    report = _refused(base["query"], code, reasons, evidence,
                      {"status": "complete", "flags": 0}, pairs, ex.get("cell", ""))
    return report


def query_pdf(lib, pdf_path: str, page: int, row: str, column: str,
              password: bytes | bytearray | None = None,
              condition: str | None = None) -> tuple[dict, int]:
    """Run one live PDF query; return (report, exit_code).

    ``password`` is ``None`` for the legacy empty-password open (the default)
    or a bytes-like secret passed only to ``bp_open_file_password``.  It is
    never copied into the query block, report, reasons or error text.
    """
    query = _query_block(pdf_path, page, row, column, condition)
    try:
        doc = spec_pdf.Document(lib, pdf_path, password=password)
    except (spec_pdf.EngineError, OSError) as exc:
        return _error(query, "pdf_open_failed", str(exc)), 2
    with doc:
        page_count = doc.page_count
        if page_count <= 0:
            return _error(query, "empty_pdf", "the PDF reports no pages"), 2
        if page < 1 or page > page_count:
            return _error(query, "page_out_of_range",
                          f"page {page} is outside 1..{page_count}", page_count=page_count), 2
        page_meta = _page_block(doc, page, page_count)
        try:
            extracted = doc.char_quads(page)
        except spec_pdf.EngineError as exc:
            return _error(query, "extraction_failed", str(exc)), 2
    status = extracted["status"]
    flags = extracted["flags"]
    quads = extracted["quads"]
    extraction = {"status": "complete" if status == 0 else "truncated",
                  "flags": flags, "clusters": len(quads)}
    if status != 0:
        return _refused(query, "truncated_extraction",
                        [f"page {page} extraction stopped at an engine budget "
                         f"(flags {flags}); the page is not known to be complete"],
                        {"coordinates": spec_lookup.COORDINATES, "page": page_meta,
                         "header": None, "row": None, "cell": None, "unit": None},
                        extraction), 2
    words = spec_lookup.words_from_quads(quads)
    if condition is None:
        ex = spec_lookup.extract_quantity(words, row, column)
    else:
        ex = spec_lookup.extract_quantity_conditioned(words, row, column, condition)
    klass, code, reasons, pairs = _classify(ex, row, column)
    condition_ev = ex.get("condition")
    if condition_ev is not None and condition_ev["status"] != "unique":
        klass = "refused"
        code = "missing_condition" if condition_ev["status"] == "absent" else "ambiguous_condition"
        reasons = [f"condition {condition!r} has {condition_ev['status']} association "
                   "within the selected parameter group"]
    if condition is not None and not ex.get("row_located"):
        condition_ev = {"anchor": condition, "status": "absent", "matches": []}
        klass, code = "refused", "missing_condition"
        reasons = [f"condition {condition!r} cannot be associated without a located parameter row"]
    unit = pairs[0][1] if klass == "ok" else None
    evidence = _evidence(ex, page_meta, row, column, unit)
    if condition_ev is not None:
        evidence["condition"] = condition_ev
    report: dict = {"schema": SCHEMA, "status": klass, "query": query}
    if klass == "ok":
        report["result"] = {"value": pairs[0][0], "unit": pairs[0][1],
                            "cell": ex.get("cell", ""), "pairs": pairs,
                            "unit_from_merged_cell": bool(ex.get("unit_from_merged_cell"))}
        report["evidence"] = evidence
        report["reasons"] = reasons
        report["extraction"] = extraction
        return report, 0
    report["reason_code"] = code
    report["reasons"] = reasons or [code]
    report["result"] = None
    report["evidence"] = evidence
    report["extraction"] = extraction
    if pairs:
        report["candidate_pairs"] = pairs
    report["cell"] = ex.get("cell", "")
    return report, 1


def _box_text(box: list | None) -> str:
    if not box:
        return "none"
    return "[" + ", ".join(f"{value:.4f}" for value in box) + "]"


def format_human(report: dict) -> str:
    """Short human summary of a query report (stdout text mode)."""
    query = report.get("query") or {}
    where = f"{query.get('pdf')} page {query.get('page')}"
    status = report.get("status")
    if status == "ok":
        result = report["result"]
        evidence = report.get("evidence") or {}
        lines = [f"{where}: {query.get('row')!r} under {query.get('column')!r} = "
                 f"{result['value']} {result['unit']}"]
        unit_ev = evidence.get("unit") or {}
        lines.append(f"  cell {result['cell']!r}; unit {result['unit']!r} "
                     f"from {unit_ev.get('source') or 'unknown'}")
        for name in ("header", "row", "cell", "unit"):
            item = evidence.get(name)
            if item:
                lines.append(f"  {name} {item.get('text')!r} box {_box_text(item.get('box'))}")
        lines.append(f"  coordinates: {evidence.get('coordinates')}")
        return "\n".join(lines)
    if status == "refused":
        lines = [f"{where}: refused ({report.get('reason_code')})"]
        lines.extend(f"  {reason}" for reason in report.get("reasons") or [])
        evidence = report.get("evidence") or {}
        for name in ("header", "row", "cell", "unit"):
            item = evidence.get(name)
            if item:
                lines.append(f"  {name} {item.get('text')!r} box {_box_text(item.get('box'))}")
        return "\n".join(lines)
    lines = [f"{where}: error ({report.get('reason_code')})"]
    lines.extend(f"  {reason}" for reason in report.get("reasons") or [])
    return "\n".join(lines)


def emit(report: dict, json_dest: str | None) -> None:
    text = json.dumps(report, ensure_ascii=False, indent=1)
    if json_dest == "-":
        print(text)
    elif json_dest:
        path = Path(json_dest)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text + "\n", encoding="utf-8")
    else:
        print(format_human(report))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Query one printed specification cell (value+unit with evidence boxes) "
                    "of a PDF manual by page, row label and column header.",
        epilog="Exit 0: answer found. Exit 1: refused (missing anchor/cell/value/unit or "
               "ambiguous row/header/value). Exit 2: usage, PDF, library, password, page or "
               "extraction error. Use PDF as the positional argument or --pdf; --column may "
               "also be written --header. Encrypted PDFs open with the empty password by "
               "default; --ask-password prompts with echo disabled and --password-stdin "
               "reads one line from a pipe or file. No option accepts the password as an "
               "argument value. Coordinates in the output are normalised top-down "
               "[x0, y0, x1, y1] in [0, 1].")
    parser.add_argument("pdf", nargs="?", help="path to a PDF manual")
    parser.add_argument("--pdf", dest="pdf_opt", default=None, help="PDF path (instead of positional)")
    parser.add_argument("--page", type=int, required=True, help="1-based page number")
    parser.add_argument("--row", required=True, help="printed row label (anchor) to match")
    parser.add_argument("--column", "--header", dest="column", required=True,
                        help="printed column header (anchor) to match")
    parser.add_argument("--condition", default=None,
                        help="require one uniquely associated printed test condition")
    parser.add_argument("--lib", default=None,
                        help=f"libkret_pdf_engine shared library (default: ${ENV_LIB} or build/)")
    parser.add_argument("--json", nargs="?", const="-", default=None, metavar="PATH",
                        help="print machine-readable JSON to stdout (no PATH or PATH '-') "
                             "or write it to PATH")
    password_mode = parser.add_mutually_exclusive_group()
    password_mode.add_argument("--ask-password", action="store_true",
                               help="prompt on the terminal for the PDF password without "
                                    "echoing it (the password is never an argument value)")
    password_mode.add_argument("--password-stdin", action="store_true",
                               help="read the PDF password as one line from stdin (pipe or "
                                    "file, not a terminal); it is neither echoed nor logged")
    args = parser.parse_args(argv)

    pdf_arg = args.pdf_opt if args.pdf_opt is not None else args.pdf
    if args.pdf and args.pdf_opt and args.pdf != args.pdf_opt:
        parser.error("give the PDF either positionally or with --pdf, not two different paths")
    query = _query_block(pdf_arg or "", args.page, args.row, args.column, args.condition)

    def finish(report: dict, code: int) -> int:
        emit(report, args.json)
        return code

    if not pdf_arg:
        return finish(_error(query, "missing_pdf", "no PDF path given"), 2)
    if args.page < 1:
        return finish(_error(query, "invalid_page", "page numbers are 1-based"), 2)
    if not args.row.strip() or not args.column.strip() or (args.condition is not None and not args.condition.strip()):
        return finish(_error(query, "empty_anchor", "--row, --column and --condition (when supplied) must not be empty"), 2)
    pdf_path = Path(pdf_arg)
    if not pdf_path.is_file():
        return finish(_error(query, "pdf_not_found", f"PDF not found: {pdf_arg}"), 2)
    lib_path = Path(args.lib) if args.lib else default_library()
    if lib_path is None or not lib_path.is_file():
        message = (f"engine library not found: {lib_path}" if lib_path is not None
                   else f"engine library not found (pass --lib PATH or set ${ENV_LIB}; "
                        f"looked in {ROOT / 'build'})")
        return finish(_error(query, "library_not_found", message), 2)
    try:
        lib = spec_pdf.load_engine(lib_path)
    except OSError as exc:
        return finish(_error(query, "library_load_failed",
                             f"cannot load {lib_path}: {exc}"), 2)
    supports_password = bool(spec_pdf.password_open_available(lib))
    wants_password = bool(args.ask_password or args.password_stdin)
    password: bytearray | None = None
    if wants_password:
        if not supports_password:
            return finish(_error(query, "password_unsupported",
                                 f"{lib_path} does not export bp_open_file_password; "
                                 "password-protected PDFs need an engine built with "
                                 "encryption support"), 2)
        try:
            password = (read_password_tty() if args.ask_password
                        else read_password_stdin())
        except PasswordError as exc:
            return finish(_error(query, "password_input_failed", str(exc)), 2)
        except KeyboardInterrupt:
            return finish(_error(query, "password_input_failed",
                                 "password entry was cancelled"), 2)
    elif not supports_password:
        # A legacy engine has no decryption path at all, so opening an
        # encrypted file would only extract ciphertext: refuse it up front.
        try:
            marker = encryption_marker(pdf_path)
        except OSError as exc:
            return finish(_error(query, "pdf_unreadable", f"cannot read {pdf_arg}: {exc}"), 2)
        if marker:
            return finish(_error(query, "encrypted_pdf",
                                 "the PDF is encrypted and the engine library does not export "
                                 "bp_open_file_password, so it has no decryption support; use a "
                                 "library built with encrypted-PDF support"), 2)
    try:
        try:
            report, code = query_pdf(lib, pdf_arg, args.page, args.row, args.column,
                                     password=password, condition=args.condition)
        except (spec_pdf.EngineError, OSError, ValueError) as exc:
            report, code = _error(query, "query_failed", str(exc)), 2
    finally:
        # Best-effort wipe of our copy; the query call has already returned.
        if password is not None:
            password[:] = b"\x00" * len(password)
    if password is None and report.get("reason_code") == "pdf_open_failed":
        try:
            marker = encryption_marker(pdf_path)
        except OSError:
            marker = False
        if marker:
            report["reason_code"] = "encrypted_pdf"
            report["reasons"] = list(report.get("reasons") or []) + [
                "the PDF is encrypted and did not open with the empty user password; "
                "use --ask-password for a hidden prompt or --password-stdin to read "
                "the password from a pipe or file"]
    return finish(report, code)


if __name__ == "__main__":
    sys.exit(main())
