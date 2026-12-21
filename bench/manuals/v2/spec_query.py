#!/usr/bin/env python3
"""Query one printed specification cell of a real unencrypted PDF manual.

Ask a PDF page a plain question: *what does row R print under column C?*  The
page is read live through ``libkret_pdf_engine`` (``bp_extract_char_quads``),
its glyph geometry is turned into word boxes by the reusable ``spec_lookup``
module, and the answer is the printed value with its bound unit plus the word
boxes that prove it.  Nothing here reads ground truth, benchmark cases or
per-document tables: any unencrypted PDF and any printed row/column anchors
work.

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
PDF, page out of range, truncated extraction) return ``status: "error"`` with
exit 2.  ``--json`` prints the same JSON to stdout or writes it to a file.

Commands
--------
  python3 bench/manuals/v2/spec_query.py PDF --page 3 --row "Dropout voltage" \\
      --column Max
  python3 bench/manuals/v2/spec_query.py PDF --page 46 --row "600.0 mV" \\
      --column Resolution --json
  python3 bench/manuals/v2/spec_query.py PDF --page 38 --row "Supply voltage" \\
      --column Max --lib build/libkret_pdf_engine.so --json answer.json

Exit codes: 0 answer found; 1 refused (missing, ambiguous, dash, no value or
no unit); 2 usage, configuration, PDF, page or extraction error.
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
# Trailer / xref-stream entry of an encrypted PDF.  This tool reads only
# unencrypted documents; the engine has no decryption support.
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


def _query_block(pdf: str, page: int, row: str, column: str) -> dict:
    return {"pdf": pdf, "page": page, "row": row, "column": column}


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
               ex_evidence: dict | None = None) -> dict:
    """Answer one lookup on already-extracted page word boxes (no PDF needed).

    This is the pure entry point: ``words`` are word boxes from
    ``spec_lookup.words_from_quads`` or ``recorded_words_to_boxes`` and
    ``page`` is the evidence page block (number, index, page_count...).
    """
    ex = spec_lookup.extract_quantity(words, row, column)
    status, code, reasons, pairs = _classify(ex, row, column)
    unit = pairs[0][1] if status == "ok" else None
    evidence = _evidence(ex, page, row, column, unit, ex_evidence)
    base = {"schema": SCHEMA, "status": status, "query": {
        "pdf": page.get("pdf"), "page": page.get("number"), "row": row, "column": column}}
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


def query_pdf(lib, pdf_path: str, page: int, row: str, column: str) -> tuple[dict, int]:
    """Run one live PDF query; return (report, exit_code)."""
    query = _query_block(pdf_path, page, row, column)
    try:
        doc = spec_pdf.Document(lib, pdf_path)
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
    ex = spec_lookup.extract_quantity(words, row, column)
    klass, code, reasons, pairs = _classify(ex, row, column)
    unit = pairs[0][1] if klass == "ok" else None
    evidence = _evidence(ex, page_meta, row, column, unit)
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
                    "of an unencrypted PDF manual by page, row label and column header.",
        epilog="Exit 0: answer found. Exit 1: refused (missing anchor/cell/value/unit or "
               "ambiguous row/header/value). Exit 2: usage, PDF, library, page or extraction "
               "error. Use PDF as the positional argument or --pdf; --column may also be "
               "written --header. Coordinates in the output are normalised top-down "
               "[x0, y0, x1, y1] in [0, 1].")
    parser.add_argument("pdf", nargs="?", help="path to an unencrypted PDF manual")
    parser.add_argument("--pdf", dest="pdf_opt", default=None, help="PDF path (instead of positional)")
    parser.add_argument("--page", type=int, required=True, help="1-based page number")
    parser.add_argument("--row", required=True, help="printed row label (anchor) to match")
    parser.add_argument("--column", "--header", dest="column", required=True,
                        help="printed column header (anchor) to match")
    parser.add_argument("--lib", default=None,
                        help=f"libkret_pdf_engine shared library (default: ${ENV_LIB} or build/)")
    parser.add_argument("--json", nargs="?", const="-", default=None, metavar="PATH",
                        help="print machine-readable JSON to stdout (no PATH or PATH '-') "
                             "or write it to PATH")
    args = parser.parse_args(argv)

    pdf_arg = args.pdf_opt if args.pdf_opt is not None else args.pdf
    if args.pdf and args.pdf_opt and args.pdf != args.pdf_opt:
        parser.error("give the PDF either positionally or with --pdf, not two different paths")
    query = _query_block(pdf_arg or "", args.page, args.row, args.column)

    def finish(report: dict, code: int) -> int:
        emit(report, args.json)
        return code

    if not pdf_arg:
        return finish(_error(query, "missing_pdf", "no PDF path given"), 2)
    if args.page < 1:
        return finish(_error(query, "invalid_page", "page numbers are 1-based"), 2)
    if not args.row.strip() or not args.column.strip():
        return finish(_error(query, "empty_anchor", "--row and --column must not be empty"), 2)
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
        marker = encryption_marker(pdf_path)
    except OSError as exc:
        return finish(_error(query, "pdf_unreadable", f"cannot read {pdf_arg}: {exc}"), 2)
    if marker:
        return finish(_error(query, "encrypted_pdf",
                             "the PDF is encrypted; this query supports unencrypted PDFs only"), 2)
    try:
        lib = spec_pdf.load_engine(lib_path)
    except OSError as exc:
        return finish(_error(query, "library_load_failed",
                             f"cannot load {lib_path}: {exc}"), 2)
    try:
        report, code = query_pdf(lib, pdf_arg, args.page, args.row, args.column)
    except (spec_pdf.EngineError, OSError, ValueError) as exc:
        report, code = _error(query, "query_failed", str(exc)), 2
    return finish(report, code)


if __name__ == "__main__":
    sys.exit(main())
