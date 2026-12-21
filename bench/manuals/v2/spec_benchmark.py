#!/usr/bin/env python3
"""Specification value benchmark for the real v2 manuals (value+unit, row/header association).

The manuals benchmark measures page selection, character error rate (CER) and
mean absolute error (MAE) over whole pages.  None of those say whether a
numeric specification printed in a table can be read back together with the
row it belongs to, the column header it sits under and the unit symbol printed
next to it.  This benchmark measures exactly that on a small set of real
v2 manual pages whose ground truth was transcribed from the rendered pages
(see ``spec-ground-truth.json`` and the "Spec benchmark" section of README.md).

For every ground-truth case the answer is a triple (row anchor, column header
anchor, expected value with unit).  This file is the evaluator: it loads the
ground truth and word boxes, scores answers, runs controls and drives the CLI.
The lookup itself is the reusable ``spec_lookup.py`` module next to it; it sees
only word boxes and the two printed anchors, never expected values, units or
tolerances.

  * the page layout comes from ``bp_extract_char_quads`` (live mode) or from
    the recorded word boxes of engine commit 20d9738 (offline mode); glyph
    boxes, not the glued span boxes of ``bp_extract_text``, are needed because
    a span in a table row often covers the row label and several columns;
  * header candidates are lines whose words contain the header anchor as a
    contiguous token sequence.  A header owns only its own table section: the
    next header row ends that section, so a blank or dash cell in a lower
    table cannot fall through to an upper table with the same column name;
  * within the section, the lowest candidate with the row anchor and a cell
    in the header's column band wins.  The row anchor may be printed on one
    line or wrapped over two adjacent lines at the same column; a cell that
    holds a number is a value, a cell that holds only a dash is reported as a
    distinct dash-only answer, and an empty cell is not row content.  A row
    whose anchor is the complete printed label (column gaps around the match)
    wins over an anchor that is only a substring of a longer label, with
    substring matching kept as the fallback.  The band is bounded by the
    midpoints to the neighbouring header words;
  * the cell is the text of the row's words whose centre falls in that band;
  * the quantity is the number in that cell plus the unit attached to it in
    the cell, or, when the table keeps units in a separate "Unit" column, the
    unit printed for that row in the unit column.  A unit cell merged over
    several rows is read from its printed line; a unit printed on another
    numeric row is penalised, so the next row's own unit (NCP1117 "mA") is not
    borrowed when a merged unit above it (NCP1117 "V") fits;
  * value match uses ``abs_tol`` and ``rel_tol`` declared per case; unit match
    uses a canonical unit symbol, normalising micro/ohm/degree spellings,
    private-use glyph codes and the plural "Bits"/"bits" only.  Scale prefixes
    stay case-sensitive (mW != MW, mA != MA);
  * association is correct only when the value+unit pair was extracted from
    the requested row label under the requested column header, both anchors
    located uniquely.

Each case also carries negative controls: the same page asked with a different
row (same column) and, when the table has another numeric column for that row,
with a different column header.  A control is *rejected* when the extractor
does not return the original case's value+unit for the wrong probe; a rejected
control is what proves the association is doing work rather than finding a
number somewhere on the page.  A false acceptance fails ``controls_ok``.

Modes
-----
Offline (default, no PDFs, no engine library): score the word boxes recorded
from engine 20d9738 in ``spec-spans-20d9738.json`` against the ground truth.
That file only holds text and boxes of the table pages, never PDF bytes.

Live: ``--lib build/libkret_pdf_engine.so --corpus bench/manuals/corpus`` opens
the real v2 PDFs, verifies each page's document sha256 against the v2 pin,
extracts the character quads of the ground-truth pages and scores them.
``--write-recorded PATH`` saves the word boxes extracted live in the same
format so a later commit can refresh the fixture deliberately.

Commands
--------
  python3 bench/manuals/v2/spec_benchmark.py
  python3 bench/manuals/v2/spec_benchmark.py --check
  python3 bench/manuals/v2/spec_benchmark.py --json /tmp/spec-report.json
  python3 bench/manuals/v2/spec_benchmark.py --lib build/libkret_pdf_engine.so \
      --corpus bench/manuals/corpus

Exit codes: 0 measurement complete (and --fail-under met); 1 check failed, a
corpus PDF or library is missing or does not match its pin, live extraction
failed, or --fail-under was not met; 2 configuration or consistency error.
"""

from __future__ import annotations

import argparse
import ctypes
import datetime
import hashlib
import json
import math
import os
import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
DEFAULT_GROUND_TRUTH = HERE / "spec-ground-truth.json"
DEFAULT_RECORDED = HERE / "spec-spans-20d9738.json"
DEFAULT_CORPUS = HERE.parent / "corpus"

GT_SCHEMA = "bestpdf-spec-ground-truth/v1"
RECORDED_SCHEMA = "bestpdf-spec-spans/v1"
REPORT_SCHEMA = "bestpdf-spec-benchmark/v1"
RECORDED_ENGINE_COMMIT = "20d9738"

# The lookup pipeline (word geometry, value+unit parsing, row/header association)
# lives in its own reusable module.  It receives only word boxes and the two
# printed anchors, never expected values, units or tolerances.  The names are
# re-exported here so existing callers and tests can keep importing them from
# the evaluator.
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import spec_lookup  # noqa: E402

LAYOUT = spec_lookup.LAYOUT
clean_text = spec_lookup.clean_text
fold_token = spec_lookup.fold_token
canonical_unit = spec_lookup.canonical_unit
is_unit_token = spec_lookup.is_unit_token
normalize_numeric_text = spec_lookup.normalize_numeric_text
parse_quantity_pairs = spec_lookup.parse_quantity_pairs
words_from_quads = spec_lookup.words_from_quads
recorded_words_to_boxes = spec_lookup.recorded_words_to_boxes
words_to_recorded = spec_lookup.words_to_recorded
lines_from_words = spec_lookup.lines_from_words
extract_quantity = spec_lookup.extract_quantity
MERGED_UNIT_WINDOW = spec_lookup.MERGED_UNIT_WINDOW


def within_tolerance(got: float, expected: float, abs_tol: float, rel_tol: float) -> bool:
    """Value match: pass when |got-expected| <= max(abs_tol, rel_tol*|expected|)."""
    if not (isinstance(got, (int, float)) and isinstance(expected, (int, float))):
        return False
    if not (math.isfinite(got) and math.isfinite(expected)):
        return False
    if abs_tol < 0 or rel_tol < 0:
        return False
    limit = max(float(abs_tol), float(rel_tol) * abs(float(expected)))
    return abs(float(got) - float(expected)) <= limit + 1e-12


# ---------------------------------------------------------------------------
# Scoring
# ---------------------------------------------------------------------------

def _pairs_match(pairs: list, value: float, unit: str, abs_tol: float, rel_tol: float) -> bool:
    wanted_unit = canonical_unit(unit)
    for pair in pairs:
        number, got_unit = pair[0], pair[1]
        if got_unit is None:
            continue
        if within_tolerance(number, value, abs_tol, rel_tol) and canonical_unit(str(got_unit)) == wanted_unit:
            return True
    return False


def evaluate_quantity(words: list[dict], row: str, header: str, value: float, unit: str,
                      abs_tol: float, rel_tol: float) -> dict:
    """Run one (row, header) question and check it against value/unit."""
    extraction = extract_quantity(words, row, header)
    pairs = extraction["pairs"]
    value_ok = any(within_tolerance(p[0], value, abs_tol, rel_tol) for p in pairs)
    unit_ok = any(p[1] is not None and canonical_unit(str(p[1])) == canonical_unit(unit) for p in pairs)
    bound_ok = _pairs_match(pairs, value, unit, abs_tol, rel_tol)
    association = bool(bound_ok and extraction["row_located"] and extraction["header_located"]
                       and extraction["row_unique"] and extraction["header_unique"])
    reasons = list(extraction["reasons"])
    if not extraction["row_located"] or not extraction["header_located"]:
        pass  # reasons already carry the missing anchor
    elif not pairs and extraction.get("cell_kind") == "dash":
        reasons.append(f"cell {extraction['cell']!r} is a dash-only placeholder (no printed value)")
    elif not pairs:
        reasons.append(f"no number parsed from cell {extraction['cell']!r}")
    elif not bound_ok:
        reasons.append(
            f"cell {extraction['cell']!r}: pairs {pairs} do not hold {value} {unit} "
            f"(abs_tol {abs_tol}, rel_tol {rel_tol})"
        )
    return {
        "value_correct": value_ok, "unit_correct": unit_ok, "value_unit_correct": bound_ok,
        "association_correct": association, "extraction": extraction,
        "reasons": [] if association else reasons,
    }


def evaluate_control(words: list[dict], probe: dict, original: dict) -> dict:
    """Ask the wrong row/header probe; it must not return the original quantity."""
    row = probe.get("row", original["row"])
    header = probe.get("header", original["header"])
    extraction = extract_quantity(words, row, header)
    pairs = extraction["pairs"]
    matches_original = _pairs_match(pairs, original["value"], original["unit"],
                                    original["abs_tol"], original["rel_tol"])
    recovered = None
    if "value" in probe and probe.get("unit") is not None:
        recovered = _pairs_match(pairs, float(probe["value"]), str(probe["unit"]),
                                 original["abs_tol"], original["rel_tol"])
    return {
        "row": row, "header": header, "rejected": not matches_original,
        "false_accept": matches_original, "probe_recovered": recovered,
        "pairs": pairs, "cell": extraction["cell"],
    }


def score(ground_truth: dict, pages: dict[tuple[str, int], list[dict]]) -> dict:
    """Score every ground-truth case against the word boxes of its page.

    ``pages`` maps (doc, page) to word boxes (see ``words_from_quads`` and
    ``recorded_words_to_boxes``).  Returns the full report (schema
    ``bestpdf-spec-benchmark/v1``) with per-case results, controls, per-document
    and overall accuracy, and the list of uncovered failures.
    """
    case_reports = []
    totals = {
        "cases": 0, "row_located": 0, "header_located": 0, "value_correct": 0,
        "unit_correct": 0, "value_unit_correct": 0, "association_correct": 0,
        "wrong_row_controls": 0, "wrong_row_rejected": 0, "wrong_row_false_accepts": 0,
        "wrong_row_probe_recovered": 0, "wrong_header_controls": 0,
        "wrong_header_rejected": 0, "wrong_header_false_accepts": 0,
        "wrong_header_probe_recovered": 0,
    }
    by_doc: dict[str, dict] = {}
    failures = []
    for case in ground_truth["cases"]:
        key = (case["doc"], int(case["page"]))
        if key not in pages:
            raise ValueError(f"no word boxes for {key} (case {case['id']})")
        words = pages[key]
        result = evaluate_quantity(words, case["row"], case["header"], float(case["value"]),
                                   case["unit"], float(case["abs_tol"]), float(case["rel_tol"]))
        controls = {}
        reasons = list(result["reasons"])
        if case.get("wrong_row"):
            control = evaluate_control(words, case["wrong_row"], case)
            controls["wrong_row"] = control
            totals["wrong_row_controls"] += 1
            totals["wrong_row_rejected"] += int(control["rejected"])
            totals["wrong_row_false_accepts"] += int(control["false_accept"])
            totals["wrong_row_probe_recovered"] += int(bool(control["probe_recovered"]))
            if control["false_accept"]:
                reasons.append(f"wrong-row control falsely accepted: "
                               f"{case['wrong_row'].get('row')!r} returned the original quantity")
        if case.get("wrong_header"):
            control = evaluate_control(words, case["wrong_header"], case)
            controls["wrong_header"] = control
            totals["wrong_header_controls"] += 1
            totals["wrong_header_rejected"] += int(control["rejected"])
            totals["wrong_header_false_accepts"] += int(control["false_accept"])
            totals["wrong_header_probe_recovered"] += int(bool(control["probe_recovered"]))
            if control["false_accept"]:
                reasons.append(f"wrong-header control falsely accepted: "
                               f"{case['wrong_header'].get('header')!r} returned the original quantity")
        ok = result["association_correct"] and not reasons
        totals["cases"] += 1
        for name in ("row_located", "header_located"):
            totals[name] += int(result["extraction"][name])
        for name in ("value_correct", "unit_correct", "value_unit_correct", "association_correct"):
            totals[name] += int(result[name])
        doc_key = case["doc"]
        doc = by_doc.setdefault(doc_key, {"cases": 0, "association_correct": 0,
                                          "value_unit_correct": 0,
                                          "wrong_row_controls": 0, "wrong_row_false_accepts": 0,
                                          "wrong_header_controls": 0,
                                          "wrong_header_false_accepts": 0, "pages": []})
        doc["cases"] += 1
        doc["association_correct"] += int(result["association_correct"])
        doc["value_unit_correct"] += int(result["value_unit_correct"])
        if case["page"] not in doc["pages"]:
            doc["pages"].append(case["page"])
        for kind in ("wrong_row", "wrong_header"):
            if kind in controls:
                doc[f"{kind}_controls"] += 1
                doc[f"{kind}_false_accepts"] += int(controls[kind]["false_accept"])
        case_report = {
            "id": case["id"], "doc": case["doc"], "page": case["page"],
            "row": case["row"], "header": case["header"],
            "expected": {"value": case["value"], "unit": case["unit"],
                         "value_printed": case.get("value_printed", ""),
                         "unit_printed": case.get("unit_printed", ""),
                         "abs_tol": case["abs_tol"], "rel_tol": case["rel_tol"]},
            "extraction": result["extraction"],
            "checks": {name: result[name] for name in
                       ("value_correct", "unit_correct", "value_unit_correct", "association_correct")},
            "controls": controls,
            "status": "pass" if ok else "fail",
            "reasons": reasons,
        }
        case_reports.append(case_report)
        if not ok:
            failures.append({"id": case["id"], "doc": case["doc"], "page": case["page"],
                             "reasons": reasons or ["association not unique or not correct"]})

    n = totals["cases"]

    def rate(name: str) -> float:
        return round(totals[name] / n, 6) if n else 0.0

    metrics = {
        "cases": n,
        "documents": len(by_doc),
        "pages": len({(c["doc"], c["page"]) for c in ground_truth["cases"]}),
        "row_located": totals["row_located"],
        "header_located": totals["header_located"],
        "value_correct": totals["value_correct"],
        "unit_correct": totals["unit_correct"],
        "value_unit_correct": totals["value_unit_correct"],
        "association_correct": totals["association_correct"],
        "value_accuracy": rate("value_correct"),
        "unit_accuracy": rate("unit_correct"),
        "value_unit_accuracy": rate("value_unit_correct"),
        "association_accuracy": rate("association_correct"),
        "wrong_row_controls": totals["wrong_row_controls"],
        "wrong_row_rejected": totals["wrong_row_rejected"],
        "wrong_row_false_accepts": totals["wrong_row_false_accepts"],
        "wrong_row_probe_recovered": totals["wrong_row_probe_recovered"],
        "wrong_header_controls": totals["wrong_header_controls"],
        "wrong_header_rejected": totals["wrong_header_rejected"],
        "wrong_header_false_accepts": totals["wrong_header_false_accepts"],
        "wrong_header_probe_recovered": totals["wrong_header_probe_recovered"],
        "controls_ok": (totals["wrong_row_false_accepts"] == 0
                        and totals["wrong_header_false_accepts"] == 0),
    }
    return {
        "schema": REPORT_SCHEMA,
        "created": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "ground_truth_schema": ground_truth.get("schema"),
        "metrics": metrics,
        "by_doc": by_doc,
        "cases": case_reports,
        "failures": failures,
    }


# ---------------------------------------------------------------------------
# Ground-truth and recorded-fixture validation
# ---------------------------------------------------------------------------

_SHA_RE = re.compile(r"^[0-9a-f]{64}$")
_GT_KEYS = ("id", "doc", "sha256", "page", "row", "header", "value", "value_printed",
            "unit", "unit_printed", "abs_tol", "rel_tol", "evidence")
_EVIDENCE_KEYS = ("table", "render", "verified", "note")


def _is_number(value) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def validate_ground_truth(ground_truth: dict) -> list[str]:
    """Structural and self-consistency checks on the ground-truth document."""
    problems: list[str] = []
    if not isinstance(ground_truth, dict):
        return ["ground truth is not a JSON object"]
    if ground_truth.get("schema") != GT_SCHEMA:
        problems.append(f"schema is {ground_truth.get('schema')!r}, expected {GT_SCHEMA!r}")
    for key in ("method", "cases"):
        if not ground_truth.get(key):
            problems.append(f"missing {key!r}")
    cases = ground_truth.get("cases")
    if not isinstance(cases, list) or not cases:
        return problems + ["cases must be a non-empty list"]
    seen = set()
    for i, case in enumerate(cases):
        where = f"cases[{i}]"
        if not isinstance(case, dict):
            problems.append(f"{where}: not an object")
            continue
        missing = [k for k in _GT_KEYS if k not in case]
        if missing:
            problems.append(f"{where}: missing {missing}")
            continue
        case_id = case["id"]
        where = f"case {case_id!r}"
        if not isinstance(case_id, str) or not case_id:
            problems.append(f"{where}: bad id")
        elif case_id in seen:
            problems.append(f"{where}: duplicate id")
        seen.add(case_id)
        doc = case["doc"]
        if not (isinstance(doc, str) and doc.endswith(".pdf") and "/" in doc and ".." not in doc):
            problems.append(f"{where}: doc must be '<category>/<file>.pdf'")
        if not isinstance(case["sha256"], str) or not _SHA_RE.match(case["sha256"]):
            problems.append(f"{where}: sha256 is not 64 lowercase hex")
        if not isinstance(case["page"], int) or isinstance(case["page"], bool) or case["page"] < 1:
            problems.append(f"{where}: page must be a positive integer")
        for key in ("row", "header", "unit", "value_printed", "unit_printed"):
            if not isinstance(case[key], str) or not case[key].strip():
                problems.append(f"{where}: {key} must be a non-empty string")
        if not _is_number(case["value"]):
            problems.append(f"{where}: value must be a finite number")
        for key in ("abs_tol", "rel_tol"):
            if not _is_number(case[key]) or case[key] < 0:
                problems.append(f"{where}: {key} must be a non-negative number")
        if _is_number(case["abs_tol"]) and _is_number(case["rel_tol"]) and case["abs_tol"] + case["rel_tol"] <= 0:
            problems.append(f"{where}: abs_tol and rel_tol cannot both be zero")
        if canonical_unit(case["unit"]) != case["unit"]:
            problems.append(f"{where}: unit {case['unit']!r} is not in canonical form")
        evidence = case["evidence"]
        if not isinstance(evidence, dict):
            problems.append(f"{where}: evidence must be an object")
        else:
            for key in _EVIDENCE_KEYS:
                if not isinstance(evidence.get(key), str) or not evidence[key].strip():
                    problems.append(f"{where}: evidence.{key} missing")
        for kind in ("wrong_row", "wrong_header"):
            probe = case.get(kind)
            if probe is None:
                continue
            if not isinstance(probe, dict):
                problems.append(f"{where}: {kind} must be an object or null")
                continue
            for key in ("row", "header", "value", "unit"):
                if key not in probe:
                    problems.append(f"{where}: {kind} missing {key!r}")
            if "value" in probe and not _is_number(probe["value"]):
                problems.append(f"{where}: {kind}.value must be a finite number")
            if "unit" in probe and canonical_unit(str(probe["unit"])) != probe["unit"]:
                problems.append(f"{where}: {kind}.unit is not canonical")
            if kind == "wrong_row":
                if fold_token(str(probe.get("row", ""))) == fold_token(case["row"]):
                    problems.append(f"{where}: wrong_row.row equals the case row")
                if probe.get("header") != case["header"]:
                    problems.append(f"{where}: wrong_row must keep the case header")
            else:
                if fold_token(str(probe.get("header", ""))) == fold_token(case["header"]):
                    problems.append(f"{where}: wrong_header.header equals the case header")
                if fold_token(str(probe.get("row", ""))) != fold_token(case["row"]):
                    problems.append(f"{where}: wrong_header must keep the case row")
    return problems


def validate_recorded(recorded: dict, ground_truth: dict | None = None) -> list[str]:
    """Checks on a recorded word-box fixture (schema, layout, page pins)."""
    problems: list[str] = []
    if not isinstance(recorded, dict):
        return ["recorded fixture is not a JSON object"]
    if recorded.get("schema") != RECORDED_SCHEMA:
        problems.append(f"schema is {recorded.get('schema')!r}, expected {RECORDED_SCHEMA!r}")
    if recorded.get("layout") != LAYOUT:
        problems.append(f"layout is {recorded.get('layout')!r}, expected {LAYOUT!r}")
    if not isinstance(recorded.get("engine_commit"), str) or not recorded["engine_commit"]:
        problems.append("engine_commit missing")
    pages = recorded.get("pages")
    if not isinstance(pages, list) or not pages:
        return problems + ["pages must be a non-empty list"]
    index: dict[tuple[str, int], dict] = {}
    for i, page in enumerate(pages):
        where = f"pages[{i}]"
        if not isinstance(page, dict):
            problems.append(f"{where}: not an object")
            continue
        doc, number, sha = page.get("doc"), page.get("page"), page.get("sha256")
        if not isinstance(doc, str) or not isinstance(number, int):
            problems.append(f"{where}: doc/page missing or wrong type")
            continue
        if not isinstance(sha, str) or not _SHA_RE.match(sha):
            problems.append(f"{where}: sha256 is not 64 lowercase hex")
        if (doc, number) in index:
            problems.append(f"{where}: duplicate page {doc} p{number}")
        index[(doc, number)] = page
        words = page.get("words")
        if not isinstance(words, list) or not words:
            problems.append(f"{where}: words must be a non-empty list")
            continue
        for j, row in enumerate(words):
            ok = (isinstance(row, list) and len(row) == 5 and all(_is_number(v) for v in row[:4])
                  and isinstance(row[4], str) and row[4] != ""
                  and 0.0 <= row[0] <= row[2] <= 1.0 and 0.0 <= row[1] <= row[3] <= 1.0)
            if not ok:
                problems.append(f"{where}: words[{j}] is not [x0,y0,x1,y1,text] inside [0,1]")
                break
    if ground_truth is not None:
        for case in ground_truth.get("cases", []):
            key = (case.get("doc"), case.get("page"))
            page = index.get(key)
            if page is None:
                problems.append(f"missing recorded page {key[0]} p{key[1]} (case {case.get('id')})")
            elif page.get("sha256") != case.get("sha256"):
                problems.append(f"recorded sha256 for {key[0]} p{key[1]} does not match the case pin")
    return problems


def report_metrics(report: dict) -> dict:
    """Recount the report's headline metrics from per-case entries (consistency check)."""
    cases = report.get("cases", [])
    metrics = report.get("metrics", {})
    recount = {
        "cases": len(cases),
        "value_correct": sum(int(c["checks"]["value_correct"]) for c in cases),
        "unit_correct": sum(int(c["checks"]["unit_correct"]) for c in cases),
        "value_unit_correct": sum(int(c["checks"]["value_unit_correct"]) for c in cases),
        "association_correct": sum(int(c["checks"]["association_correct"]) for c in cases),
        "wrong_row_controls": sum(int("wrong_row" in c["controls"]) for c in cases),
        "wrong_row_false_accepts": sum(int(c["controls"].get("wrong_row", {}).get("false_accept", False))
                                       for c in cases),
        "wrong_header_controls": sum(int("wrong_header" in c["controls"]) for c in cases),
        "wrong_header_false_accepts": sum(
            int(c["controls"].get("wrong_header", {}).get("false_accept", False)) for c in cases),
    }
    mismatches = {k: (metrics.get(k), v) for k, v in recount.items() if metrics.get(k) != v}
    return {"recount": recount, "mismatches": mismatches}


# ---------------------------------------------------------------------------
# Live extraction through libkret_pdf_engine (ctypes)
# ---------------------------------------------------------------------------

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


def load_engine(lib_path: str | os.PathLike):
    """Open libkret_pdf_engine and bind the three symbols this benchmark uses."""
    lib = ctypes.CDLL(str(lib_path))
    lib.bp_open_file.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_open_file.restype = ctypes.c_void_p
    lib.bp_close.argtypes = [ctypes.c_void_p]
    lib.bp_close.restype = None
    lib.bp_extract_char_quads.argtypes = [
        ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.POINTER(_CharPage)),
        ctypes.POINTER(_ExtractReport),
    ]
    lib.bp_extract_char_quads.restype = ctypes.c_int
    lib.bp_free_char_quads.argtypes = [ctypes.POINTER(_CharPage)]
    lib.bp_free_char_quads.restype = None
    return lib


def extract_char_quads(lib, pdf_path: str | os.PathLike, page: int) -> list[dict]:
    """Return the character clusters of one 1-based page as plain dicts."""
    if page < 1:
        raise ValueError("page numbers are 1-based")
    error = ctypes.create_string_buffer(1024)
    doc = lib.bp_open_file(os.fsencode(str(pdf_path)), error, len(error))
    if not doc:
        raise RuntimeError(f"cannot open {pdf_path}: {error.value.decode('utf-8', 'replace')}")
    try:
        char_page = ctypes.POINTER(_CharPage)()
        report = _ExtractReport()
        status = lib.bp_extract_char_quads(doc, page - 1, ctypes.byref(char_page), ctypes.byref(report))
        quads: list[dict] = []
        try:
            if status not in (0, 1):  # OK or TRUNCATED (0/1); INVALID/ALLOC are negative
                raise RuntimeError(f"bp_extract_char_quads status {status} on {pdf_path} p{page}")
            if not char_page:
                raise RuntimeError(f"bp_extract_char_quads returned no page for {pdf_path} p{page}")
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
                lib.bp_free_char_quads(char_page)
        return quads
    finally:
        lib.bp_close(doc)


def file_sha256(path: str | os.PathLike) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def extract_pages_live(lib, corpus: Path, ground_truth: dict, log=None) -> dict[tuple[str, int], list[dict]]:
    """Extract word boxes for every (doc, page) the ground truth needs.

    Each PDF's sha256 is checked against the ground-truth pin (the v2 manifest
    hash) before extraction, so a drifted corpus fails loudly instead of being
    scored as if it were the pinned document.
    """
    pages: dict[tuple[str, int], list[dict]] = {}
    for doc, page, sha in sorted({(c["doc"], int(c["page"]), c["sha256"])
                                  for c in ground_truth["cases"]}):
        pdf = corpus / doc
        if not pdf.is_file():
            raise FileNotFoundError(f"missing corpus PDF: {pdf} (run bench/manuals/v2/fetch_v2.py)")
        actual = file_sha256(pdf)
        if actual != sha:
            raise ValueError(f"{pdf}: sha256 {actual[:16]}... does not match the v2 pin {sha[:16]}...")
        quads = extract_char_quads(lib, pdf, page)
        pages[(doc, page)] = words_from_quads(quads)
        if log:
            log(f"  extracted {doc} p{page}: {len(quads)} clusters -> {len(pages[(doc, page)])} words")
    return pages


def build_recorded(pages: dict[tuple[str, int], list[dict]], ground_truth: dict,
                   engine_commit: str) -> dict:
    """Assemble the recorded word-box fixture for the ground-truth pages."""
    pins = {(c["doc"], int(c["page"])): c["sha256"] for c in ground_truth["cases"]}
    return {
        "schema": RECORDED_SCHEMA,
        "layout": LAYOUT,
        "engine_commit": engine_commit,
        "corpus": "v2 (bench/manuals/<category>.json + bench/manuals/v2/overlay.json)",
        "notes": ("Word boxes (text, normalised top-down [x0,y0,x1,y1]) reconstructed from "
                  "bp_extract_char_quads with the layout pipeline in spec_lookup.py. "
                  "Text and geometry only: no PDF bytes. Refresh with --lib ... --write-recorded."),
        "pages": [
            {"doc": doc, "page": page, "sha256": pins[(doc, page)],
             "words": words_to_recorded(pages[(doc, page)])}
            for doc, page in sorted(pages)
        ],
    }


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def _load_json(path: Path) -> dict:
    with open(path, "r", encoding="utf-8") as handle:
        return json.load(handle)


def _print_summary(report: dict, source: str, out=None) -> None:
    out = out or sys.stdout
    metrics = report["metrics"]
    print(f"Spec benchmark ({source})", file=out)
    print(f"  cases: {metrics['cases']} from {metrics['pages']} pages in {metrics['documents']} v2 documents, "
          f"rows located {metrics['row_located']}, headers located {metrics['header_located']}", file=out)
    print(f"  value accuracy            {metrics['value_correct']}/{metrics['cases']} "
          f"= {metrics['value_accuracy']:.1%}", file=out)
    print(f"  unit accuracy             {metrics['unit_correct']}/{metrics['cases']} "
          f"= {metrics['unit_accuracy']:.1%}", file=out)
    print(f"  value+unit accuracy       {metrics['value_unit_correct']}/{metrics['cases']} "
          f"= {metrics['value_unit_accuracy']:.1%}", file=out)
    print(f"  row/header association    {metrics['association_correct']}/{metrics['cases']} "
          f"= {metrics['association_accuracy']:.1%}", file=out)
    print(f"  wrong-row controls        {metrics['wrong_row_rejected']}/{metrics['wrong_row_controls']} "
          f"rejected, {metrics['wrong_row_false_accepts']} false accepts, "
          f"{metrics['wrong_row_probe_recovered']} recovered the probe's own quantity", file=out)
    print(f"  wrong-header controls     {metrics['wrong_header_rejected']}/{metrics['wrong_header_controls']} "
          f"rejected, {metrics['wrong_header_false_accepts']} false accepts, "
          f"{metrics['wrong_header_probe_recovered']} recovered the probe's own quantity", file=out)
    print(f"  controls_ok: {metrics['controls_ok']}", file=out)
    print("  by document:", file=out)
    for doc, stats in sorted(report["by_doc"].items()):
        print(f"    {doc}: {stats['association_correct']}/{stats['cases']} associated, "
              f"pages {stats['pages']}", file=out)
    if report["failures"]:
        print(f"  uncovered failures ({len(report['failures'])}):", file=out)
        for failure in report["failures"]:
            print(f"    {failure['id']} ({failure['doc']} p{failure['page']}): "
                  + "; ".join(failure["reasons"]), file=out)
    else:
        print("  uncovered failures: none", file=out)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Value+unit and row/header association benchmark for specification tables "
                    "of the real v2 manuals (ground truth from rendered pages).",
        epilog="Offline by default: scores the recorded word boxes next to this script. "
               "Pass --lib and --corpus to extract the same pages live from the v2 PDFs.")
    parser.add_argument("--ground-truth", default=str(DEFAULT_GROUND_TRUTH),
                        help="ground-truth JSON (default: spec-ground-truth.json next to this script)")
    parser.add_argument("--recorded", default=None,
                        help="recorded word-box fixture (default: spec-spans-20d9738.json next to this script)")
    parser.add_argument("--lib", default=None,
                        help="libkret_pdf_engine.so to extract live through bp_extract_char_quads")
    parser.add_argument("--corpus", default=str(DEFAULT_CORPUS),
                        help="corpus root holding <category>/<pdf> (live mode; default: bench/manuals/corpus)")
    parser.add_argument("--write-recorded", default=None, metavar="PATH",
                        help="live mode: write the extracted word boxes to PATH in recorded format")
    parser.add_argument("--engine-commit", default=None,
                        help="engine commit label stored by --write-recorded (default: git describe of HEAD)")
    parser.add_argument("--json", default=None, metavar="PATH", help="write the JSON report to PATH")
    parser.add_argument("--check", action="store_true",
                        help="validate the ground truth and recorded fixture, print nothing else, and exit")
    parser.add_argument("--fail-under", type=float, default=None, metavar="RATE",
                        help="exit 1 when association_accuracy is below RATE (0..1)")
    parser.add_argument("--quiet", action="store_true", help="suppress the text summary")
    args = parser.parse_args(argv)

    gt_path = Path(args.ground_truth)
    try:
        ground_truth = _load_json(gt_path)
    except (OSError, json.JSONDecodeError) as exc:
        print(f"spec benchmark: cannot read ground truth {gt_path}: {exc}", file=sys.stderr)
        return 2
    problems = validate_ground_truth(ground_truth)
    if problems:
        for problem in problems:
            print(f"ground truth: {problem}", file=sys.stderr)
        return 1
    if args.fail_under is not None and not 0.0 <= args.fail_under <= 1.0:
        print("spec benchmark: --fail-under must be between 0 and 1", file=sys.stderr)
        return 2

    live = args.lib is not None
    recorded = None
    source = ""
    pages: dict[tuple[str, int], list[dict]] = {}
    if live:
        lib_path = Path(args.lib)
        if not lib_path.is_file():
            print(f"spec benchmark: engine library not found: {lib_path}", file=sys.stderr)
            return 2
        corpus = Path(args.corpus)
        if not corpus.is_dir():
            print(f"spec benchmark: corpus directory not found: {corpus}", file=sys.stderr)
            return 2
        log = (lambda msg: print(msg, file=sys.stderr)) if not args.quiet else None
        try:
            lib = load_engine(lib_path)
            pages = extract_pages_live(lib, corpus, ground_truth, log)
        except (OSError, RuntimeError, ValueError) as exc:
            print(f"spec benchmark: live extraction failed: {exc}", file=sys.stderr)
            return 2
        source = f"live bp_extract_char_quads, {lib_path.name}"
        recorded = build_recorded(pages, ground_truth, args.engine_commit or "working-tree")
        if args.write_recorded:
            out_path = Path(args.write_recorded)
            out_path.write_text(json.dumps(recorded, ensure_ascii=False, separators=(",", ":")) + "\n",
                                encoding="utf-8")
            if not args.quiet:
                print(f"wrote {len(recorded['pages'])} recorded pages to {out_path}")
    else:
        recorded_path = Path(args.recorded) if args.recorded else DEFAULT_RECORDED
        try:
            recorded = _load_json(recorded_path)
        except (OSError, json.JSONDecodeError) as exc:
            print(f"spec benchmark: cannot read recorded fixture {recorded_path}: {exc}", file=sys.stderr)
            return 2
        source = f"recorded words, engine {recorded.get('engine_commit', '?')} ({recorded_path.name})"

    recorded_problems = validate_recorded(recorded, ground_truth)
    if recorded_problems:
        for problem in recorded_problems:
            print(f"recorded fixture: {problem}", file=sys.stderr)
        return 1
    if args.check:
        if not args.quiet:
            print(f"ground truth OK: {len(ground_truth['cases'])} cases, "
                  f"{len({(c['doc'], c['page']) for c in ground_truth['cases']})} pages; "
                  f"recorded fixture OK: {len(recorded['pages'])} pages, layout {recorded['layout']}")
        return 0

    if not live:
        for page in recorded["pages"]:
            pages[(page["doc"], int(page["page"]))] = recorded_words_to_boxes(page["words"])

    try:
        report = score(ground_truth, pages)
    except ValueError as exc:
        print(f"spec benchmark: {exc}", file=sys.stderr)
        return 2
    report["source"] = source
    report["recorded_engine_commit"] = recorded.get("engine_commit") if recorded else None
    consistency = report_metrics(report)
    if consistency["mismatches"]:
        print(f"spec benchmark: internal metric mismatch: {consistency['mismatches']}", file=sys.stderr)
        return 2
    if not args.quiet:
        _print_summary(report, source)
    if args.json:
        out_path = Path(args.json)
        out_path.write_text(json.dumps(report, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
        if not args.quiet:
            print(f"wrote report to {out_path}")
    if args.fail_under is not None and report["metrics"]["association_accuracy"] < args.fail_under:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
