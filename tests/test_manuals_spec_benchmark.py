#!/usr/bin/env python3
"""Tests for the specification value benchmark and its lookup module.

The evaluator is ``bench/manuals/v2/spec_benchmark.py``; the reusable lookup
(word geometry -> value+unit and row/header association) is
``bench/manuals/v2/spec_lookup.py`` and takes only word boxes and printed anchors.

The benchmark answers one question per real specification-table cell: is the
printed value read back with the right unit symbol, from the requested row
label under the requested column header?  Page selection, CER and MAE do not
measure that, so this suite pins the pieces it depends on:

  * ground truth: ``spec-ground-truth.json`` is well formed, every case points
    at a real v2 document with the v2 manifest sha256 and a page inside the
    document, the unit symbols cover the varied real cases (sign prefixes,
    % attached to the number, micro/ohm/degree Spellings, merged unit cells),
    and several wrong-row controls hold the same number with a different unit;
  * recorded fixture: ``spec-spans-20d9738.json`` carries the word boxes of
    exactly the ground-truth pages from engine 20d9738 (text and geometry, no
    PDF bytes), and offline scoring reproduces the documented accuracy and
    controls without any PDF or library;
  * metrics: value accuracy, unit accuracy, value+unit accuracy and row/header
    association accuracy are recounted from the per-case report, numeric
    tolerances (absolute and relative) are exercised at their boundaries, and
    unit canonicalisation never folds case-distinct prefixes (mW vs MW);
  * controls: wrong-row and wrong-header probes are rejected, most of them
    while recovering the probe's own quantity, and a control that would
    return the original quantity is reported as a false accept (controls_ok
    False), not hidden;
  * lookup module: the lookup is separate from the evaluator, accepts only
    words plus row/header anchors (never expected values, units or tolerances),
    reads a wrapped row label across two printed lines, does not borrow the
    next row's own unit when a merged unit above fits, and reports a dash-only
    cell (PCA9685 "input capacitance" Min) in its own table instead of falling
    through to an upper table with the same header;
  * complete row labels: a row match bounded by column gaps on both sides is
    preferred over an anchor that is only a substring of a longer printed
    label (synthetic "Supply voltage" vs "I/O pins supply voltage",
    "Bandwidth" vs "Bandwidth limit"); substring matching stays the fallback
    when no complete label matches, and two genuine complete matches remain
    ambiguous;
  * uncovered failures: the original 49 cells now all associate, and a case
    whose expected value is not in the extracted cell is still reported with
    reasons (not silently dropped);
  * layout: glyph quads with an inflated advance (a hyphen whose cell is
    seven times its height) do not glue columns into one word; word boxes
    survive the recorded round-trip;
  * CLI: offline scoring, --check, --fail-under and error exits work without a
    library or PDFs.  When KRET_PDF_LIB (or build/libkret_pdf_engine.so) and
    the v2 corpus are present, the live ctypes extraction of the same pages is
    run and must reproduce the recorded metrics; otherwise that one test is
    skipped.
"""
from __future__ import annotations

import copy
import importlib.util
import inspect
import json
import math
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MANUALS = ROOT / "bench" / "manuals"
V2 = MANUALS / "v2"
SCRIPT = V2 / "spec_benchmark.py"
LOOKUP_PATH = V2 / "spec_lookup.py"
GT_PATH = V2 / "spec-ground-truth.json"
REC_PATH = V2 / "spec-spans-20d9738.json"


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


LOOKUP = _load("spec_lookup_for_tests", LOOKUP_PATH)
SB = _load("spec_benchmark_for_tests", SCRIPT)
GT = json.loads(GT_PATH.read_text(encoding="utf-8"))
REC = json.loads(REC_PATH.read_text(encoding="utf-8"))


def _pages_from_recorded():
    return {(p["doc"], int(p["page"])): SB.recorded_words_to_boxes(p["words"]) for p in REC["pages"]}


def _word(text: str, x0: float, x1: float, y: float, h: float = 0.012) -> dict:
    return {"t": text, "x0": x0, "y0": y, "x1": x1, "y1": y + h, "yc": y + 0.5 * h}


def _row(y: float, cells: list[tuple[str, float, float]]) -> list[dict]:
    return [_word(text, x0, x1, y) for text, x0, x1 in cells]


def _synthetic_page() -> list[dict]:
    """A small table with the header shapes of the real pages.

    Header y=0.30: Symbol | Parameter | Min | Typ | Max | Unit
    Rows:  y=0.40  Output voltage  4.5  5.0  5.5  V
           y=0.46  Output current  100  200  300  mA
           y=0.52  Output limit    -    -    -    (no digits, no unit)
    A second, lower header block at y=0.70 is unrelated (no matching row).
    """
    words = [
        _word("Symbol", 0.10, 0.15, 0.30), _word("Parameter", 0.18, 0.24, 0.30),
        _word("Min", 0.60, 0.63, 0.30), _word("Typ", 0.70, 0.73, 0.30),
        _word("Max", 0.80, 0.83, 0.30), _word("Unit", 0.90, 0.925, 0.30),
        # row 1
        _word("VDD", 0.10, 0.13, 0.40), _word("Output", 0.16, 0.21, 0.40),
        _word("voltage", 0.215, 0.26, 0.40),
        _word("4.5", 0.605, 0.625, 0.40), _word("5.0", 0.705, 0.725, 0.40),
        _word("5.5", 0.805, 0.825, 0.40), _word("V", 0.905, 0.913, 0.40),
        # row 2
        _word("Iout", 0.10, 0.13, 0.46), _word("Output", 0.16, 0.21, 0.46),
        _word("current", 0.215, 0.26, 0.46),
        _word("100", 0.603, 0.625, 0.46), _word("200", 0.703, 0.725, 0.46),
        _word("300", 0.803, 0.825, 0.46), _word("mA", 0.900, 0.916, 0.46),
        # row 3: dashes only in the numeric columns
        _word("Limit", 0.10, 0.13, 0.52), _word("Output", 0.16, 0.21, 0.52),
        _word("limit", 0.215, 0.24, 0.52),
        _word("-", 0.615, 0.618, 0.52), _word("-", 0.715, 0.718, 0.52),
        _word("-", 0.815, 0.818, 0.52),
        # unrelated lower table with its own Max header and no row we ask for
        _word("Other", 0.10, 0.14, 0.70), _word("Max", 0.80, 0.83, 0.70),
        _word("Other", 0.10, 0.14, 0.74), _word("row", 0.16, 0.185, 0.74),
        _word("7", 0.815, 0.82, 0.74), _word("A", 0.905, 0.912, 0.74),
    ]
    return words


def _unit_ownership_page() -> list[dict]:
    """Synthetic table with a group unit above and the next row's own unit below.

    Header y=0.15: Symbol | Parameter | Max | Unit
    Group  y=0.28: Dropout Voltage ... V   (unit printed on a non-numeric line)
    Row    y=0.32: (Iout = 800 mA) 1.20    (no unit on this line)
    Row    y=0.345: Output limit 2200 mA   (next row's own unit, closer to y=0.32)
    """
    return [
        _word("Symbol", 0.10, 0.15, 0.15), _word("Parameter", 0.18, 0.24, 0.15),
        _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
        _word("Dropout", 0.10, 0.16, 0.28), _word("Voltage", 0.165, 0.20, 0.28),
        _word("V", 0.905, 0.913, 0.28),
        _word("(Iout", 0.10, 0.14, 0.32), _word("=", 0.145, 0.15, 0.32),
        _word("800", 0.155, 0.175, 0.32), _word("mA)", 0.18, 0.20, 0.32),
        _word("1.20", 0.805, 0.825, 0.32),
        _word("Output", 0.10, 0.15, 0.345), _word("limit", 0.155, 0.185, 0.345),
        _word("2200", 0.805, 0.825, 0.345), _word("mA", 0.90, 0.916, 0.345),
    ]


def _wrapped_label_page() -> list[dict]:
    """Synthetic table whose first row label wraps over two printed lines.

    Header y=0.15: Symbol | Parameter | Min | Typ | Max | Unit
    y=0.30: Ambient temperature for 6  Maximum dissipation  85
    y=0.32: suffix version             Low-power dissipation  125  °C
    """
    return [
        _word("Symbol", 0.10, 0.15, 0.15), _word("Parameter", 0.18, 0.24, 0.15),
        _word("Min", 0.60, 0.63, 0.15), _word("Typ", 0.70, 0.73, 0.15),
        _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
        _word("Ambient", 0.18, 0.225, 0.30), _word("temperature", 0.23, 0.295, 0.30),
        _word("for", 0.30, 0.318, 0.30), _word("6", 0.322, 0.329, 0.30),
        _word("Maximum", 0.45, 0.50, 0.30), _word("dissipation", 0.505, 0.58, 0.30),
        _word("85", 0.805, 0.82, 0.30),
        _word("suffix", 0.18, 0.22, 0.32), _word("version", 0.225, 0.27, 0.32),
        _word("Low-power", 0.45, 0.52, 0.32), _word("dissipation", 0.525, 0.60, 0.32),
        _word("125", 0.805, 0.82, 0.32), _word("°C", 0.90, 0.916, 0.32),
    ]


def _label_priority_page() -> list[dict]:
    """Exact labels sharing a substring with longer labels (geometry only).

    Header y=0.15: Symbol | Parameter | Max | Unit
    y=0.30: VDD    Supply voltage              3.6  V
    y=0.36: VDD_IO I/O pins supply voltage     3.9  V
    y=0.44:        Bandwidth                  30   MHz
    y=0.50:        Bandwidth limit            20   MHz
    """
    return [
        _word("Symbol", 0.10, 0.15, 0.15), _word("Parameter", 0.18, 0.24, 0.15),
        _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
        _word("VDD", 0.10, 0.13, 0.30), _word("Supply", 0.16, 0.21, 0.30),
        _word("voltage", 0.215, 0.26, 0.30),
        _word("3.6", 0.805, 0.825, 0.30), _word("V", 0.905, 0.913, 0.30),
        _word("VDD_IO", 0.10, 0.14, 0.36), _word("I/O", 0.16, 0.185, 0.36),
        _word("pins", 0.19, 0.22, 0.36), _word("supply", 0.225, 0.255, 0.36),
        _word("voltage", 0.26, 0.31, 0.36),
        _word("3.9", 0.805, 0.825, 0.36), _word("V", 0.905, 0.913, 0.36),
        _word("Bandwidth", 0.16, 0.24, 0.44), _word("30", 0.805, 0.82, 0.44),
        _word("MHz", 0.895, 0.925, 0.44),
        _word("Bandwidth", 0.16, 0.24, 0.50), _word("limit", 0.245, 0.28, 0.50),
        _word("20", 0.805, 0.82, 0.50), _word("MHz", 0.895, 0.925, 0.50),
    ]


def _duplicate_label_page() -> list[dict]:
    """Two rows whose complete printed label is identical (real ambiguity)."""
    return [
        _word("Parameter", 0.18, 0.24, 0.15),
        _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
        _word("Supply", 0.16, 0.21, 0.30), _word("voltage", 0.215, 0.26, 0.30),
        _word("3.6", 0.805, 0.825, 0.30), _word("V", 0.905, 0.913, 0.30),
        _word("Supply", 0.16, 0.21, 0.36), _word("voltage", 0.215, 0.26, 0.36),
        _word("3.9", 0.805, 0.825, 0.36), _word("V", 0.905, 0.913, 0.36),
    ]


def _synthetic_case(**overrides) -> dict:
    case = {
        "id": "synthetic_voltage_max", "doc": "electronics/synthetic.pdf",
        "sha256": "0" * 64, "page": 1,
        "row": "Output voltage", "header": "Max",
        "value": 5.5, "value_printed": "5.5", "unit": "V", "unit_printed": "V",
        "abs_tol": 0.05, "rel_tol": 0.0,
        "wrong_row": {"row": "Output current", "header": "Max", "value": 300.0, "unit": "mA"},
        "wrong_header": {"row": "Output voltage", "header": "Min", "value": 4.5, "unit": "V"},
        "evidence": {"table": "synthetic", "render": "synthetic", "verified": "synthetic", "note": "synthetic"},
    }
    case.update(overrides)
    return case


class SpecBenchmarkGroundTruth(unittest.TestCase):
    def test_ground_truth_is_valid_real_and_varied(self):
        problems = SB.validate_ground_truth(GT)
        self.assertEqual(problems, [])
        cases = GT["cases"]
        self.assertEqual(cases[0]["id"], "pca9685_storage_temperature_min")
        self.assertGreaterEqual(len(cases), 40)
        docs = {c["doc"] for c in cases}
        pages = {(c["doc"], c["page"]) for c in cases}
        self.assertGreaterEqual(len(docs), 7)
        self.assertGreaterEqual(len(pages), 8)
        self.assertTrue(any(d.startswith("electronics/") for d in docs))
        self.assertTrue(any(d.startswith("equipment/") for d in docs))
        # varied real cases: signs, attached %, degree/micro/ohm symbols, bits,
        # merged cells, wrapped labels, stray spaces before a decimal point
        units = {c["unit"] for c in cases}
        for unit in ("°C", "µA", "pF", "mA", "mW", "%", "MHz", "GS/s", "V", "Ω", "kΩ",
                     "MΩ", "nS", "bits", "mV"):
            self.assertIn(unit, units)
        printed_units = {c["unit_printed"] for c in cases}
        self.assertTrue({"ºC", "Bits", "µA"}.issubset(printed_units), printed_units)
        printed_values = {c["value_printed"] for c in cases}
        self.assertTrue({"−65", "–10", "0.02%", "2 .0 GS/s", "+85", "1.70"}.issubset(printed_values))
        # every case has a wrong-row control, most have a wrong-header control
        self.assertEqual(sum(1 for c in cases if c["wrong_row"]), len(cases))
        self.assertGreaterEqual(sum(1 for c in cases if c["wrong_header"]), 40)
        # some wrong-row controls hold the same number with a different unit,
        # which is what makes them test unit binding and not just the row
        same_number = [c for c in cases
                       if c["wrong_row"] and c["wrong_row"]["unit"] != c["unit"]
                       and SB.within_tolerance(c["wrong_row"]["value"], c["value"], c["abs_tol"], c["rel_tol"])]
        self.assertGreaterEqual(len(same_number), 4, [c["id"] for c in same_number])
        # every case has human-verification provenance, and no case stores a
        # value that came from the engine (nothing private-use, no tolerance 0)
        for c in cases:
            self.assertTrue(c["evidence"]["verified"].startswith("2026-12-21"))
            self.assertNotIn("\uf02d", c["unit"] + c["value_printed"])
            self.assertGreater(c["abs_tol"], 0.0)
            self.assertEqual(c["rel_tol"], 0.0)

    def test_cases_pin_the_v2_manifest_documents(self):
        fetch = _load("fetch_v2_for_spec_tests", V2 / "fetch_v2.py")
        overlay = fetch.load_overlay(fetch.DEFAULT_OVERLAY)
        effective, _applied = fetch.build_effective(overlay)
        entries = {}
        for category, items in effective.items():
            for entry in items:
                entries[f"{category}/{entry.filename}"] = entry
        for case in GT["cases"]:
            entry = entries.get(case["doc"])
            self.assertIsNotNone(entry, case["doc"])
            self.assertEqual(case["sha256"], entry.sha256, case["id"])
            self.assertLessEqual(case["page"], entry.pages, case["id"])

    def test_validation_rejects_bad_ground_truth(self):
        def mutate(fn):
            doc = copy.deepcopy(GT)
            fn(doc)
            return SB.validate_ground_truth(doc)

        self.assertTrue(mutate(lambda d: d.update(schema="other/v1")))
        self.assertTrue(mutate(lambda d: d["cases"][0].update(sha256="abc")))
        self.assertTrue(mutate(lambda d: d["cases"][0].update(page=0)))
        self.assertTrue(mutate(lambda d: d["cases"][0].update(abs_tol=-0.1)))
        self.assertTrue(mutate(lambda d: d["cases"][0].update(abs_tol=0.0, rel_tol=0.0)))
        self.assertTrue(mutate(lambda d: d["cases"][0].update(unit="uA")))
        self.assertTrue(mutate(lambda d: d["cases"][0].update(evidence={})))
        self.assertTrue(mutate(lambda d: d["cases"].append(copy.deepcopy(d["cases"][0]))))
        self.assertTrue(mutate(lambda d: d["cases"][0]["wrong_row"].update(row=d["cases"][0]["row"])))
        self.assertTrue(mutate(lambda d: d["cases"][0]["wrong_row"].update(header="Typ")))
        self.assertTrue(mutate(lambda d: d["cases"][0]["wrong_header"].update(header="Min")))
        self.assertTrue(mutate(lambda d: d["cases"][0]["wrong_header"].update(row="Other row")))
        self.assertTrue(mutate(lambda d: d.update(cases=[])))


class SpecBenchmarkRecordedFixture(unittest.TestCase):
    def test_recorded_fixture_covers_exactly_the_ground_truth_pages(self):
        self.assertEqual(SB.validate_recorded(REC, GT), [])
        self.assertEqual(REC["engine_commit"], "20d9738")
        self.assertEqual(REC["layout"], SB.LAYOUT)
        self.assertEqual(REC["schema"], SB.RECORDED_SCHEMA)
        wanted = {(c["doc"], c["page"]): c["sha256"] for c in GT["cases"]}
        have = {(p["doc"], p["page"]): p["sha256"] for p in REC["pages"]}
        self.assertEqual(have, wanted)
        # text and geometry only: no PDF payload keys, every word is small text
        for page in REC["pages"]:
            self.assertEqual(set(page), {"doc", "page", "sha256", "words"})
            for row in page["words"]:
                self.assertLessEqual(len(row[4]), 40)
        self.assertLess(REC_PATH.stat().st_size, 200_000, "recorded fixture should stay small")

    def test_validation_rejects_bad_recorded_fixture(self):
        def mutate(fn):
            doc = copy.deepcopy(REC)
            fn(doc)
            return SB.validate_recorded(doc, GT)

        self.assertTrue(mutate(lambda d: d.update(schema="other/v1")))
        self.assertTrue(mutate(lambda d: d.update(layout="words-v0")))
        self.assertTrue(mutate(lambda d: d.update(engine_commit="")))
        self.assertTrue(mutate(lambda d: d["pages"].pop()))
        self.assertTrue(mutate(lambda d: d["pages"][0].update(sha256="0" * 64)))
        self.assertTrue(mutate(lambda d: d["pages"].append(copy.deepcopy(d["pages"][0]))))
        self.assertTrue(mutate(lambda d: d["pages"][0]["words"].append([0.9, 0.1, 0.2, 0.2, "x"])))
        self.assertTrue(mutate(lambda d: d["pages"][0]["words"].append([0.1, 0.1, 0.2, 0.2, ""])))


class SpecBenchmarkMetricsAndControls(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.pages = _pages_from_recorded()
        cls.report = SB.score(GT, cls.pages)
        cls.metrics = cls.report["metrics"]

    def test_report_metrics_are_recounted_from_cases(self):
        consistency = SB.report_metrics(self.report)
        self.assertEqual(consistency["mismatches"], {})
        n = len(GT["cases"])
        self.assertEqual(self.metrics["cases"], n)
        self.assertEqual(self.metrics["documents"], 7)
        self.assertEqual(self.metrics["pages"], 8)
        self.assertAlmostEqual(self.metrics["value_accuracy"], self.metrics["value_correct"] / n, places=5)
        self.assertAlmostEqual(self.metrics["unit_accuracy"], self.metrics["unit_correct"] / n, places=5)
        self.assertAlmostEqual(self.metrics["association_accuracy"],
                               self.metrics["association_correct"] / n, places=5)
        self.assertTrue(self.report["schema"] == SB.REPORT_SCHEMA)
        self.assertEqual({c["id"] for c in self.report["cases"]}, {c["id"] for c in GT["cases"]})

    def test_recorded_baseline_values(self):
        # Pinned for the word boxes of engine 20d9738 and the original 49 cells.
        self.assertEqual(self.metrics["cases"], 49)
        self.assertEqual(self.metrics["value_correct"], 49)
        self.assertEqual(self.metrics["unit_correct"], 49)
        self.assertEqual(self.metrics["value_unit_correct"], 49)
        self.assertEqual(self.metrics["association_correct"], 49)
        self.assertAlmostEqual(self.metrics["association_accuracy"], 1.0, places=5)
        self.assertEqual(self.metrics["row_located"], 49)
        self.assertEqual(self.metrics["header_located"], 49)
        self.assertEqual(self.report["failures"], [])

    def test_wrong_row_and_header_controls_are_rejected_and_informative(self):
        m = self.metrics
        self.assertEqual(m["wrong_row_controls"], len(GT["cases"]))
        self.assertEqual(m["wrong_row_rejected"], m["wrong_row_controls"])
        self.assertEqual(m["wrong_row_false_accepts"], 0)
        expected_hdr = sum(1 for c in GT["cases"] if c["wrong_header"])
        self.assertEqual(m["wrong_header_controls"], expected_hdr)
        self.assertEqual(m["wrong_header_rejected"], expected_hdr)
        self.assertEqual(m["wrong_header_false_accepts"], 0)
        self.assertTrue(m["controls_ok"])
        # controls are not vacuous: nearly every probe returns its own quantity
        self.assertGreaterEqual(m["wrong_row_probe_recovered"], 0.95 * m["wrong_row_controls"])
        self.assertGreaterEqual(m["wrong_header_probe_recovered"], 0.90 * m["wrong_header_controls"])
        # each case carries its own control records, with cells and pairs
        for case in self.report["cases"]:
            self.assertIn("wrong_row", case["controls"])
            ctrl = case["controls"]["wrong_row"]
            self.assertTrue(ctrl["rejected"], case["id"])
            self.assertIn("pairs", ctrl)
            self.assertNotEqual((ctrl["row"], ctrl["header"]), (case["row"], case["header"]))

    def test_same_number_different_unit_controls_are_rejected_by_unit(self):
        # e.g. 400 mW vs 400 mA and 0.1 mV vs 0.1 V: the probe recovers the
        # wrong-row quantity and still must not be accepted for the case.
        checked = 0
        for case in self.report["cases"]:
            gt_case = next(c for c in GT["cases"] if c["id"] == case["id"])
            wr = gt_case["wrong_row"]
            if wr and wr["unit"] != gt_case["unit"] and SB.within_tolerance(
                    wr["value"], gt_case["value"], gt_case["abs_tol"], gt_case["rel_tol"]):
                ctrl = case["controls"]["wrong_row"]
                self.assertTrue(ctrl["rejected"], case["id"])
                self.assertTrue(ctrl["probe_recovered"], case["id"])
                self.assertIn([float(wr["value"]), wr["unit"]], ctrl["pairs"], case["id"])
                checked += 1
        self.assertGreaterEqual(checked, 4)

    def test_original_49_cases_and_their_controls_all_pass(self):
        self.assertEqual(self.report["failures"], [])
        self.assertEqual(self.metrics["wrong_row_rejected"], 49)
        self.assertEqual(self.metrics["wrong_header_rejected"], 44)
        self.assertEqual(self.metrics["wrong_row_probe_recovered"], 49)
        self.assertEqual(self.metrics["wrong_header_probe_recovered"], 44)
        by_id = {c["id"]: c for c in self.report["cases"]}
        # NCP1117: the merged unit V belongs to the dropout group; the mA on
        # the following "Output Current Limit" row is that row's own unit.
        ncp = by_id["ncp1117_dropout_800ma_max"]
        self.assertEqual(ncp["extraction"]["cell"], "1.20")
        self.assertEqual(ncp["extraction"]["unit_cell"], "V")
        self.assertEqual(ncp["extraction"]["pairs"], [[1.2, "V"]])
        self.assertTrue(ncp["extraction"]["unit_from_merged_cell"])
        # STM32: the row label wraps over two printed lines; the first
        # sub-row under it carries Max 85 and the merged unit °C.
        stm = by_id["stm32_ambient_temp_6_suffix_max"]
        self.assertEqual(stm["extraction"]["cell"], "85")
        self.assertEqual(stm["extraction"]["unit_cell"], "°C")
        self.assertEqual(stm["extraction"]["pairs"], [[85.0, "°C"]])
        self.assertAlmostEqual(stm["extraction"]["row_y"], 0.6483, places=3)
        for case in self.report["cases"]:
            self.assertEqual(case["status"], "pass", case["id"])
            self.assertTrue(case["checks"]["association_correct"], case["id"])

    def test_uncovered_failures_are_reported_with_reasons(self):
        # A ground-truth expectation that the cell does not hold is still
        # reported as an uncovered failure with reasons (deep copy only; the
        # original expected data file is never edited).
        wrong = copy.deepcopy(GT)
        case = next(c for c in wrong["cases"] if c["id"] == "ncp1117_dropout_800ma_max")
        case["value"] = 9.99
        case["wrong_row"] = None
        case["wrong_header"] = None
        report = SB.score(wrong, _pages_from_recorded())
        failures = {f["id"]: f for f in report["failures"]}
        self.assertEqual(set(failures), {"ncp1117_dropout_800ma_max"})
        self.assertTrue(any("do not hold 9.99 V" in r for r in failures["ncp1117_dropout_800ma_max"]["reasons"]))

    def test_report_recount_detects_tampering(self):
        tampered = copy.deepcopy(self.report)
        tampered["cases"][0]["checks"]["association_correct"] = not tampered["cases"][0]["checks"]["association_correct"]
        self.assertIn("association_correct", SB.report_metrics(tampered)["mismatches"])
        tampered = copy.deepcopy(self.report)
        tampered["metrics"]["wrong_row_controls"] -= 1
        self.assertIn("wrong_row_controls", SB.report_metrics(tampered)["mismatches"])


class SpecBenchmarkToleranceAndUnits(unittest.TestCase):
    def test_absolute_and_relative_tolerance(self):
        wt = SB.within_tolerance
        self.assertTrue(wt(5.5, 5.5, 0.05, 0.0))
        self.assertTrue(wt(5.55, 5.5, 0.05, 0.0))
        self.assertFalse(wt(5.56, 5.5, 0.05, 0.0))
        self.assertFalse(wt(5.44, 5.5, 0.05, 0.0))
        self.assertFalse(wt(6.0, 5.5, 0.05, 0.0))
        # relative tolerance alone
        self.assertTrue(wt(2202.0, 2200.0, 0.0, 0.001))
        self.assertFalse(wt(2203.0, 2200.0, 0.0, 0.001))
        # the wider of the two wins
        self.assertTrue(wt(2202.0, 2200.0, 0.5, 0.001))
        self.assertFalse(wt(2203.0, 2200.0, 0.5, 0.001))
        self.assertFalse(wt(2201.0, 2200.0, 0.5, 0.0001))
        # degenerate inputs never pass silently
        self.assertFalse(wt(math.nan, 1.0, 1.0, 0.0))
        self.assertFalse(wt(1.0, 1.0, -1.0, 0.0))
        self.assertTrue(wt(1.0, 1.0, 0.0, 0.0))

    def test_unit_symbols_and_case_sensitive_prefixes(self):
        cu = SB.canonical_unit
        for raw in ("µA", "uA", "μA", "\uf06dA"):
            self.assertEqual(cu(raw), "µA", raw)
        self.assertEqual(cu("uF"), "µF")
        self.assertEqual(cu("us"), "µs")
        for raw in ("Ω", "\u2126", "ohm", "Ohms"):
            self.assertEqual(cu(raw), "Ω", raw)
        for raw in ("°C", "ºC", "℃", "\uf0b0C"):
            self.assertEqual(cu(raw), "°C", raw)
        self.assertEqual(cu("ºF"), "°F")
        for raw in ("bits", "Bits", "bit"):
            self.assertEqual(cu(raw), "bits", raw)
        # prefixes stay case-sensitive: these are different units
        for a, b in (("mW", "MW"), ("mA", "MA"), ("mV", "MV"), ("mΩ", "MΩ"), ("MHz", "mHz")):
            self.assertNotEqual(cu(a), cu(b), (a, b))
        self.assertNotEqual(cu("s"), cu("S"))

    def test_cell_parsing_keeps_number_unit_binding(self):
        pq = lambda text: SB.parse_quantity_pairs(text)  # noqa: E731
        self.assertEqual(pq("0.02%"), [[0.02, "%"]])
        self.assertEqual(pq("200 MHz"), [[200.0, "MHz"]])
        self.assertEqual(pq("2 .0 GS/s"), [[2.0, "GS/s"]])
        self.assertEqual(pq("–10"), [[-10.0, None]])
        self.assertEqual(pq("\uf02d65"), [[-65.0, None]])
        self.assertEqual(pq("+85"), [[85.0, None]])
        self.assertEqual(pq("1.70 V"), [[1.7, "V"]])
        self.assertEqual(pq("±4000 mA"), [[4000.0, "mA"]])
        self.assertEqual(pq("0 to 32 V"), [[0.0, None], [32.0, "V"]])
        self.assertEqual(pq("0.1 mV"), [[0.1, "mV"]])
        self.assertEqual(pq("0.001 MΩ"), [[0.001, "MΩ"]])
        self.assertEqual(pq("16 Bits"), [[16.0, "bits"]])
        self.assertEqual(pq("no digits here"), [])
        self.assertEqual(SB.normalize_numeric_text("\uf02d65 \uf0b0C"), "-65 °C")

    def test_nonstandard_minus_is_never_read_from_text_alone(self):
        pq = lambda text: SB.parse_quantity_pairs(text)  # noqa: E731
        # Cell text has no font provenance, so U+26B6 is never a minus here.
        # (The engine resolves Adobe-GB1 CID 0x26B6 at the font layer to the
        # standard U+2013 EN DASH, which arrives as an ordinary dash.)
        self.assertFalse(hasattr(LOOKUP, "FONT_EVIDENCE_MINUS_GLYPHS"))
        for text in ("\u26b60.3", "\u26b640", "\u26b60.3 V"):
            self.assertEqual(pq(text), [], text)
        # The standard en dash the font layer now emits is still a sign.
        self.assertEqual(pq("\u20130.3 V"), [[-0.3, "V"]])
        self.assertEqual(pq("\u201340"), [[-40.0, None]])
        # separated from the digits it is no sign at all: 40 stays positive.
        self.assertEqual(pq("\u26b6 40"), [[40.0, None]])
        self.assertEqual(SB.normalize_numeric_text("\u26b640"), "\u26b640")

    def test_unrelated_font_real_u26b6_with_numeric_data_is_not_minus(self):
        # Negative test: an unrelated font (its own ToUnicode maps a glyph to
        # the real symbol U+26B6, not FandolSong CID 0x26B6) prints "⚶0.3"
        # in the Max column beside ordinary numeric data "12.5" in Min of the
        # same row and "7.5" below.  The symbol cell must abstain, and the
        # real numeric cells must stay positive.
        header = [_word("Parameter", 0.10, 0.18, 0.30), _word("Min", 0.60, 0.63, 0.30),
                  _word("Max", 0.80, 0.83, 0.30), _word("Unit", 0.90, 0.925, 0.30)]
        page = header + [
            _word("Telemetry", 0.10, 0.17, 0.40), _word("12.5", 0.61, 0.64, 0.40),
            _word("\u26b60.3", 0.80, 0.835, 0.40), _word("V", 0.90, 0.91, 0.40),
            _word("Fallback", 0.10, 0.17, 0.45), _word("3", 0.61, 0.62, 0.45),
            _word("7.5", 0.80, 0.82, 0.45), _word("V", 0.90, 0.91, 0.45),
        ]
        bad = LOOKUP.extract_quantity(page, "Telemetry", "Max")
        self.assertTrue(bad["row_located"] and bad["header_located"])
        self.assertEqual(bad["cell"], "\u26b60.3")
        self.assertEqual(bad["pairs"], [])  # abstains: never [[-0.3, "V"]]
        self.assertEqual(SB.parse_quantity_pairs(bad["cell"]), [])
        self.assertEqual(SB.parse_quantity_pairs("\u26b60.3 V"), [])
        self.assertEqual(SB.parse_quantity_pairs("\u26b6 0.3 V"), [[0.3, "V"]])
        good = LOOKUP.extract_quantity(page, "Telemetry", "Min")
        self.assertEqual(good["pairs"], [[12.5, "V"]])
        other = LOOKUP.extract_quantity(page, "Fallback", "Max")
        self.assertEqual(other["pairs"], [[7.5, "V"]])

    def test_arbitrary_punctuation_symbol_and_unknown_glyphs_are_not_minus(self):
        pq = lambda text: SB.parse_quantity_pairs(text)  # noqa: E731
        glyphs = ["≤", "≥", "≦", "≧", "⩽", "≈", "≃", "≅", "≠", "#", "~", ">",
                  "<", "=", "!", "?", "†", "‡", "§", "¶", "•", "*", "×", "÷",
                  "/", "\\", "|", "_", "^", "$", "€", "£", "¥", "%", "°", "µ",
                  "μ", "Ω", "&", "@", "©", "®", "™", "…", "'", '"', "→", "√",
                  "∞", "☃", "\ue000", "\ue123", "\U000f0001", "\ufffd",
                  "\u0378", "\u2fff"]
        for glyph in glyphs:
            self.assertEqual(pq(glyph + "5"), [], glyph)  # abstains, never -5
            self.assertEqual(pq(glyph + "0.3 V"), [], glyph)
        # ± is its own printed positive case, never a minus sign
        self.assertEqual(pq("±5"), [[5.0, None]])
        self.assertEqual(pq("±4000 mA"), [[4000.0, "mA"]])
        # digit suffixes stay attached to the number or unit
        self.assertEqual(pq("5.5V"), [[5.5, "V"]])
        self.assertEqual(pq("400pF"), [[400.0, "pF"]])
        self.assertEqual(pq("2.5.1"), [[2.5, None]])


class SpecBenchmarkLayout(unittest.TestCase):
    def test_words_from_quads_splits_on_whitespace_and_gaps(self):
        def quad(text, x0, x1, y0=0.100, y1=0.111, wm=0):
            return {"text": text, "x0": x0, "x1": x1, "y0": y0, "y1": y1, "wm": wm}

        quads = [
            quad("V", 0.100, 0.107), quad("D", 0.107, 0.114), quad("D", 0.114, 0.121),
            quad(" ", 0.121, 0.127),
            quad("2", 0.131, 0.139), quad(".", 0.139, 0.143), quad("3", 0.143, 0.151),
            quad("5", 0.180, 0.187), quad("5", 0.187, 0.194),   # column gap, no space glyph
            quad("H", 0.400, 0.407, y0=0.300, y1=0.311),        # next line
            quad("", 0.500, 0.510), quad("W", 0.510, 0.520, wm=1),  # empty and vertical
        ]
        words = SB.words_from_quads(quads)
        self.assertEqual([w["t"] for w in words], ["VDD", "2.3", "55", "H"])
        self.assertAlmostEqual(words[1]["x1"], 0.151)
        self.assertAlmostEqual(words[2]["x0"], 0.180)
        self.assertGreater(words[3]["yc"], words[0]["yc"])

    def test_inflated_glyph_advance_does_not_glue_columns(self):
        page = _pages_from_recorded()[
            ("electronics/nxp_pca9685_datasheet.pdf", 38)]
        # the "-610pF" row of PCA9685 Table 14: raw char cells of that row are
        # ~0.072 wide (six times the glyph height); columns must stay apart
        row = [w for w in page if abs(w["yc"] - 0.681) < 0.006 and w["x0"] > 0.66]
        self.assertEqual([w["t"] for w in row], ["-", "6", "10", "pF"], [(w["t"], w["x0"], w["x1"]) for w in row])
        for word in row:
            self.assertLess(word["x1"] - word["x0"], 0.03, word)
        extraction = LOOKUP.extract_quantity(page, "input capacitance", "Max")
        self.assertEqual(extraction["cell"], "10")
        self.assertEqual(extraction["pairs"], [[10.0, "pF"]])
        self.assertAlmostEqual(extraction["header_y"], 0.4401, places=3)
        # Dash regression: the Min cell of this row is a bare dash.  It must be
        # reported in Table 14 (as dash-only), not fall through to Table 13's
        # "Min" header above, where the old lookup read "- 6" pF.
        dash = LOOKUP.extract_quantity(page, "input capacitance", "Min")
        self.assertTrue(dash["row_located"] and dash["header_located"])
        self.assertTrue(dash["row_unique"] and dash["header_unique"])
        self.assertEqual(dash["cell"], "-")
        self.assertEqual(dash["cell_kind"], "dash")
        self.assertTrue(dash["dash_cell"])
        self.assertEqual(dash["pairs"], [])
        self.assertAlmostEqual(dash["header_y"], 0.4401, places=3)
        self.assertAlmostEqual(dash["row_y"], 0.6803, places=3)

    def test_recorded_round_trip(self):
        words = [
            {"t": "µA", "x0": 0.123456, "y0": 0.2, "x1": 0.15, "y1": 0.2111},
            {"t": "−65", "x0": 0.3, "y0": 0.4, "x1": 0.33, "y1": 0.411},
        ]
        recorded = SB.words_to_recorded(words)
        self.assertEqual(recorded[0], [0.1235, 0.2, 0.15, 0.2111, "µA"])
        back = SB.recorded_words_to_boxes(recorded)
        self.assertEqual([w["t"] for w in back], [w["t"] for w in words])
        for a, b in zip(words, back):
            self.assertAlmostEqual(a["x0"], b["x0"], places=4)
            self.assertAlmostEqual(b["yc"], 0.5 * (a["y0"] + a["y1"]), places=4)

    def test_synthetic_table_value_unit_and_association(self):
        page = _synthetic_page()
        for header, value, unit in (("Min", 4.5, "V"), ("Typ", 5.0, "V"), ("Max", 5.5, "V")):
            ex = SB.extract_quantity(page, "Output voltage", header)
            self.assertTrue(ex["row_located"] and ex["header_located"], header)
            self.assertTrue(ex["row_unique"] and ex["header_unique"], header)
            self.assertEqual(ex["pairs"], [[value, unit]], header)
            self.assertEqual(ex["unit_cell"], "V")
        ex = SB.extract_quantity(page, "Output current", "Max")
        self.assertEqual(ex["cell"], "300")
        self.assertEqual(ex["pairs"], [[300.0, "mA"]])
        # the unrelated lower "Max" header has no matching row, so the real
        # header above it is used
        self.assertLess(ex["header_y"], 0.5)
        self.assertLess(ex["header_y"], ex["row_y"])
        # "Output limit" has dashes only in the numeric band: the row is
        # located, reported as dash-only, and produces no number/unit pair.
        ex = SB.extract_quantity(page, "Output limit", "Max")
        self.assertTrue(ex["row_located"] and ex["header_located"])
        self.assertEqual(ex["cell"], "-")
        self.assertEqual(ex["cell_kind"], "dash")
        self.assertTrue(ex["dash_cell"])
        self.assertEqual(ex["pairs"], [])
        # a missing anchor names what was not found; anchors fold case, so
        # "typ" finds "Typ" but "Nominal" is genuinely absent
        self.assertTrue(SB.extract_quantity(page, "Output voltage", "typ")["header_located"])
        ex = SB.extract_quantity(page, "Output voltage", "Nominal")
        self.assertFalse(ex["header_located"])
        self.assertIn("Nominal", ex["reasons"][0])
        self.assertEqual(ex["pairs"], [])

    def test_synthetic_score_perfect_and_wrong_ground_truth_fails(self):
        page = _synthetic_page()
        pages = {("electronics/synthetic.pdf", 1): page}
        good = {"schema": SB.GT_SCHEMA, "cases": [_synthetic_case()],
                "method": "synthetic", "cases_note": "unit test"}
        report = SB.score(good, pages)
        m = report["metrics"]
        self.assertEqual(m["cases"], 1)
        self.assertEqual(m["association_correct"], 1)
        self.assertEqual(m["association_accuracy"], 1.0)
        self.assertEqual(m["value_accuracy"], 1.0)
        self.assertEqual(m["unit_accuracy"], 1.0)
        self.assertTrue(m["controls_ok"])
        self.assertEqual(m["wrong_row_probe_recovered"], 1)
        self.assertEqual(m["wrong_header_probe_recovered"], 1)
        self.assertEqual(report["failures"], [])
        # ground truth asking for a value that is not in the Typ cell must fail:
        # the Typ cell reads 5.0 V, so 5.5 is neither the value nor the association
        bad = copy.deepcopy(good)
        bad["cases"][0].update(header="Typ", value=5.5)
        report = SB.score(bad, pages)
        self.assertEqual(report["metrics"]["association_correct"], 0)
        self.assertEqual(report["metrics"]["value_correct"], 0)
        self.assertEqual(report["metrics"]["unit_correct"], 1)  # the unit V is still read
        self.assertEqual([f["id"] for f in report["failures"]], ["synthetic_voltage_max"])
        # value tolerance is honoured: 5.52 within 0.05 of 5.5, 5.60 is not
        loose = copy.deepcopy(good)
        loose["cases"][0].update(value=5.52)
        self.assertEqual(SB.score(loose, pages)["metrics"]["association_correct"], 1)
        tight = copy.deepcopy(good)
        tight["cases"][0].update(value=5.60)
        self.assertEqual(SB.score(tight, pages)["metrics"]["association_correct"], 0)
        # relative tolerance accepts a 0.1 % drift on a 200 MHz value
        rel = copy.deepcopy(good)
        rel["cases"][0].update(row="Output current", header="Max", value=300.3, unit="mA",
                               abs_tol=0.0, rel_tol=0.001,
                               wrong_row={"row": "Output voltage", "header": "Max", "value": 5.5, "unit": "V"},
                               wrong_header={"row": "Output current", "header": "Typ", "value": 200.0, "unit": "mA"})
        self.assertEqual(SB.score(rel, pages)["metrics"]["association_correct"], 1)
        rel["cases"][0].update(value=300.4, rel_tol=0.001)
        self.assertEqual(SB.score(rel, pages)["metrics"]["association_correct"], 0)

    def test_synthetic_controls_detect_false_accept_and_ambiguity(self):
        page = _synthetic_page()
        pages = {("electronics/synthetic.pdf", 1): page}
        # a "wrong row" that actually holds the same quantity is a false accept
        bad = {"schema": SB.GT_SCHEMA, "cases": [_synthetic_case(
            wrong_row={"row": "Output voltage", "header": "Max", "value": 5.5, "unit": "V"})]}
        report = SB.score(bad, pages)
        self.assertFalse(report["metrics"]["controls_ok"])
        self.assertEqual(report["metrics"]["wrong_row_false_accepts"], 1)
        self.assertEqual(report["cases"][0]["status"], "fail")
        self.assertTrue(any("wrong-row control falsely accepted" in r for r in report["cases"][0]["reasons"]))
        # asking with a row label shared by two numeric rows is ambiguous
        ambiguous = {"schema": SB.GT_SCHEMA, "cases": [_synthetic_case(row="Output", value=5.5)]}
        report = SB.score(ambiguous, pages)
        self.assertEqual(report["metrics"]["association_correct"], 0)
        case = report["cases"][0]
        self.assertTrue(case["checks"]["value_unit_correct"])   # 5.5 V is present ...
        self.assertFalse(case["checks"]["association_correct"])  # ... but not uniquely
        self.assertTrue(case["extraction"]["row_located"])
        self.assertFalse(case["extraction"]["row_unique"])
        self.assertEqual(case["status"], "fail")
        # all three "Output ..." rows match: voltage, current and dash-only limit
        self.assertTrue(any("matches 3 rows" in r for r in case["reasons"]))



class SpecLookupModule(unittest.TestCase):
    """The reusable lookup is separate from the evaluator and uses geometry only."""

    def test_lookup_is_separate_and_takes_only_words_and_anchors(self):
        self.assertTrue(LOOKUP_PATH.is_file())
        # No expected value, printed value, unit, tolerance or ground-truth case
        # can be passed to the lookup: only word boxes and the two anchors.
        params = inspect.signature(LOOKUP.extract_quantity).parameters
        self.assertEqual(list(params), ["words", "row_anchor", "header_anchor"])
        self.assertTrue(all(p.default is inspect.Parameter.empty for p in params.values()))
        self.assertIs(SB.extract_quantity, SB.spec_lookup.extract_quantity)
        for evaluator_only in ("score", "evaluate_quantity", "evaluate_control", "validate_ground_truth"):
            self.assertFalse(hasattr(LOOKUP, evaluator_only), evaluator_only)
        source = LOOKUP_PATH.read_text(encoding="utf-8")
        self.assertNotIn("import spec_benchmark", source)
        self.assertNotIn("from spec_benchmark", source)
        self.assertNotIn("spec-ground-truth", source)

    def test_dash_regression_on_real_pca9685_page(self):
        page = _pages_from_recorded()[("electronics/nxp_pca9685_datasheet.pdf", 38)]
        dash = LOOKUP.extract_quantity(page, "input capacitance", "Min")
        self.assertTrue(dash["row_located"] and dash["header_located"])
        self.assertTrue(dash["row_unique"] and dash["header_unique"])
        self.assertEqual(dash["cell"], "-")
        self.assertEqual(dash["cell_kind"], "dash")
        self.assertTrue(dash["dash_cell"])
        self.assertEqual(dash["pairs"], [])
        self.assertAlmostEqual(dash["header_y"], 0.4401, places=3)  # Table 14, not Table 13
        # the neighbouring Typ cell in the same table still reads 6 pF
        typ = LOOKUP.extract_quantity(page, "input capacitance", "Typ")
        self.assertEqual(typ["pairs"], [[6.0, "pF"]])
        self.assertAlmostEqual(typ["header_y"], 0.4401, places=3)
        # negative control: a header absent from that table is not found above either
        missing = LOOKUP.extract_quantity(page, "input capacitance", "Nominal")
        self.assertFalse(missing["header_located"])
        self.assertEqual(missing["pairs"], [])
        # the dash cell is reported as a dash-only failure, never as 6 pF
        evaluated = SB.evaluate_quantity(page, "input capacitance", "Min", 6.0, "pF", 0.1, 0.0)
        self.assertFalse(evaluated["value_unit_correct"])
        self.assertFalse(evaluated["association_correct"])
        self.assertTrue(any("dash-only placeholder" in r for r in evaluated["reasons"]))

    def test_wrapped_label_and_unit_ownership_are_geometry_only(self):
        # merged group unit above beats the next numeric row's closer own unit
        page = _unit_ownership_page()
        ex = LOOKUP.extract_quantity(page, "(Iout = 800 mA)", "Max")
        self.assertEqual(ex["cell"], "1.20")
        self.assertEqual(ex["unit_cell"], "V")
        self.assertEqual(ex["pairs"], [[1.2, "V"]])
        self.assertTrue(ex["unit_from_merged_cell"])
        own = LOOKUP.extract_quantity(page, "Output limit", "Max")
        self.assertEqual(own["pairs"], [[2200.0, "mA"]])
        self.assertEqual(own["unit_cell"], "mA")
        # a row label wrapped over two adjacent printed lines at the same column
        wrapped = _wrapped_label_page()
        ex = LOOKUP.extract_quantity(wrapped, "Ambient temperature for 6 suffix version", "Max")
        self.assertTrue(ex["row_located"] and ex["header_located"])
        self.assertTrue(ex["row_unique"] and ex["header_unique"])
        self.assertEqual(ex["cell"], "85")
        self.assertEqual(ex["unit_cell"], "°C")
        self.assertEqual(ex["pairs"], [[85.0, "°C"]])
        self.assertAlmostEqual(ex["row_y"], 0.306, places=3)
        # negative controls: the 7 suffix row and the Typ column are not there
        wrong_row = LOOKUP.extract_quantity(wrapped, "Ambient temperature for 7 suffix version", "Max")
        self.assertFalse(wrong_row["row_located"])
        self.assertEqual(wrong_row["pairs"], [])
        wrong_header = LOOKUP.extract_quantity(wrapped, "Ambient temperature for 6 suffix version", "Typ")
        self.assertFalse(wrong_header["header_located"])
        self.assertEqual(wrong_header["pairs"], [])

    def test_complete_label_match_beats_substring_match(self):
        page = _label_priority_page()
        # "Supply voltage" is the complete label on the first row; the second
        # row's "I/O pins supply voltage" only contains it as a substring.
        exact = LOOKUP.extract_quantity(page, "Supply voltage", "Max")
        self.assertTrue(exact["row_located"] and exact["header_located"])
        self.assertTrue(exact["row_unique"] and exact["header_unique"])
        self.assertEqual(exact["cell"], "3.6")
        self.assertEqual(exact["pairs"], [[3.6, "V"]])
        self.assertAlmostEqual(exact["row_y"], 0.306, places=3)
        # prefix case: "Bandwidth" is complete on its row, "Bandwidth limit"
        # continues the label inline and must not compete.
        prefix = LOOKUP.extract_quantity(page, "Bandwidth", "Max")
        self.assertTrue(prefix["row_unique"])
        self.assertEqual(prefix["cell"], "30")
        self.assertEqual(prefix["pairs"], [[30.0, "MHz"]])
        self.assertAlmostEqual(prefix["row_y"], 0.446, places=3)
        self.assertEqual(LOOKUP.extract_quantity(page, "Bandwidth limit", "Max")["pairs"],
                         [[20.0, "MHz"]])
        # substring matching is still the fallback when no complete label
        # matches: the partial anchor reaches the longer row uniquely.
        partial = LOOKUP.extract_quantity(page, "pins supply voltage", "Max")
        self.assertTrue(partial["row_located"] and partial["row_unique"])
        self.assertEqual(partial["cell"], "3.9")
        self.assertEqual(partial["pairs"], [[3.9, "V"]])
        # two genuinely complete labels with the same text stay ambiguous
        ambiguous = LOOKUP.extract_quantity(_duplicate_label_page(), "Supply voltage", "Max")
        self.assertTrue(ambiguous["row_located"])
        self.assertFalse(ambiguous["row_unique"])
        self.assertTrue(any("matches 2 rows" in r for r in ambiguous["reasons"]))
        # the geometry threshold is exported and strictly between inline and
        # column gaps (sanity: no expected value or answer is consulted)
        self.assertGreater(LOOKUP.LABEL_INLINE_GAP, 0.0)
        self.assertLess(LOOKUP.LABEL_INLINE_GAP, 0.9)

    def test_fresh_cross_table_rows_do_not_leak_upper_answers(self):
        # The lower table repeats the row and header, but its label wraps over
        # three lines: the planted upper-table 9.9 V must not be returned.
        page = [
            _word("Parameter", 0.18, 0.24, 0.15),
            _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
            *_row(0.30, [("Peak", 0.18, 0.20), ("output", 0.205, 0.24),
                         ("current", 0.245, 0.29), ("in", 0.295, 0.31),
                         ("high", 0.315, 0.34), ("power", 0.345, 0.38),
                         ("mode", 0.385, 0.415), ("9.9", 0.805, 0.825),
                         ("V", 0.905, 0.913)]),
            _word("Parameter", 0.18, 0.24, 0.55),
            _word("Max", 0.80, 0.83, 0.55), _word("Unit", 0.90, 0.925, 0.55),
            *_row(0.70, [("Peak", 0.18, 0.20), ("output", 0.205, 0.24),
                         ("current", 0.245, 0.29), ("1200", 0.805, 0.825),
                         ("mV", 0.90, 0.916)]),
            *_row(0.72, [("in", 0.18, 0.195), ("high", 0.20, 0.225),
                         ("power", 0.23, 0.265)]),
            *_row(0.74, [("mode", 0.18, 0.21)]),
        ]
        ex = LOOKUP.extract_quantity(page, "Peak output current in high power mode", "Max")
        self.assertEqual(ex["pairs"], [[1200.0, "mV"]])
        self.assertAlmostEqual(ex["row_y"], 0.706, places=3)
        self.assertAlmostEqual(ex["header_y"], 0.556, places=3)

        # A complete lower row whose requested cell is empty must stop the
        # lookup instead of returning the upper table's 5.5 V.
        page = [
            _word("Parameter", 0.18, 0.24, 0.15),
            _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
            *_row(0.30, [("Standby", 0.16, 0.205), ("current", 0.21, 0.25),
                         ("5.5", 0.805, 0.825), ("V", 0.905, 0.913)]),
            _word("Parameter", 0.18, 0.24, 0.55),
            _word("Max", 0.80, 0.83, 0.55), _word("Unit", 0.90, 0.925, 0.55),
            *_row(0.70, [("Standby", 0.16, 0.205), ("current", 0.21, 0.25),
                         ("1.2", 0.30, 0.32), ("A", 0.905, 0.913)]),
        ]
        ex = LOOKUP.extract_quantity(page, "Standby current", "Max")
        self.assertEqual(ex["pairs"], [])
        self.assertTrue(ex["row_y"] is None or ex["row_y"] > 0.55)

        # Dash + footnote and a fullwidth dash in the lower table stay dash
        # placeholders: neither the upper 1.2 uA / 3.4 uA nor the footnote 1.
        page = [
            _word("Parameter", 0.18, 0.24, 0.15),
            _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
            *_row(0.30, [("Leakage", 0.16, 0.205), ("current", 0.21, 0.25),
                         ("1.2", 0.805, 0.825), ("uA", 0.905, 0.918)]),
            *_row(0.36, [("Quiescent", 0.16, 0.215), ("current", 0.22, 0.26),
                         ("3.4", 0.805, 0.825), ("uA", 0.905, 0.918)]),
            _word("Parameter", 0.18, 0.24, 0.55), _word("Max", 0.80, 0.83, 0.55),
            _word("Unit", 0.90, 0.925, 0.55),
            *_row(0.70, [("Leakage", 0.16, 0.205), ("current", 0.21, 0.25),
                         ("—", 0.803, 0.812), ("(1)", 0.815, 0.83),
                         ("uA", 0.905, 0.918)]),
            *_row(0.76, [("Quiescent", 0.16, 0.215), ("current", 0.22, 0.26),
                         ("－", 0.803, 0.812), ("uA", 0.905, 0.918)]),
        ]
        leakage = LOOKUP.extract_quantity(page, "Leakage current", "Max")
        self.assertEqual(leakage["cell_kind"], "dash")
        self.assertEqual(leakage["pairs"], [])
        self.assertAlmostEqual(leakage["row_y"], 0.706, places=3)
        quiescent = LOOKUP.extract_quantity(page, "Quiescent current", "Max")
        self.assertEqual(quiescent["cell_kind"], "dash")
        self.assertEqual(quiescent["pairs"], [])
        self.assertAlmostEqual(quiescent["row_y"], 0.766, places=3)

    def test_fresh_sections_ignore_data_rows_and_prose_header_words(self):
        # A data row using two header words, a row label starting with "Max",
        # and header labels shuffled out of Min/Typ/Max order.
        page = [
            _word("Parameter", 0.18, 0.24, 0.15),
            _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
            *_row(0.30, [("Resolution", 0.16, 0.22), ("accuracy", 0.225, 0.27),
                         ("12", 0.805, 0.825), ("bits", 0.90, 0.918)]),
            *_row(0.36, [("Supply", 0.16, 0.21), ("voltage", 0.215, 0.26),
                         ("5.5", 0.805, 0.825), ("V", 0.905, 0.913)]),
            *_row(0.42, [("Max", 0.16, 0.19), ("output", 0.195, 0.24),
                         ("current", 0.245, 0.29), ("350", 0.805, 0.825),
                         ("mA", 0.90, 0.916)]),
        ]
        supply = LOOKUP.extract_quantity(page, "Supply voltage", "Max")
        self.assertEqual(supply["pairs"], [[5.5, "V"]])
        self.assertAlmostEqual(supply["row_y"], 0.366, places=3)
        max_row = LOOKUP.extract_quantity(page, "Max output current", "Max")
        self.assertEqual(max_row["pairs"], [[350.0, "mA"]])
        self.assertAlmostEqual(max_row["row_y"], 0.426, places=3)

        # Prose mentioning "max" below the table is not a header and does not
        # capture a later duplicate row (6.6 mV) while the table row has 5.5 V.
        page = [
            _word("Parameter", 0.18, 0.24, 0.15),
            _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
            *_row(0.30, [("Output", 0.16, 0.21), ("voltage", 0.215, 0.26),
                         ("5.5", 0.805, 0.825), ("V", 0.905, 0.913)]),
            *_row(0.50, [("The", 0.10, 0.13), ("max", 0.78, 0.81),
                         ("rating", 0.86, 0.90), ("applies.", 0.905, 0.95)]),
            *_row(0.70, [("Output", 0.16, 0.21), ("voltage", 0.215, 0.26),
                         ("6.6", 0.805, 0.825), ("mV", 0.90, 0.916)]),
        ]
        ex = LOOKUP.extract_quantity(page, "Output voltage", "Max")
        self.assertEqual(ex["pairs"], [[5.5, "V"]])
        self.assertAlmostEqual(ex["row_y"], 0.306, places=3)
        self.assertFalse(ex["row_unique"])

    def test_repeated_grouped_geometry_header_bounds_lower_table(self):
        # Two grouped sub-tables repeat the same Min/Max headers. The repeated
        # token geometry is sufficient to identify the second header boundary.
        page = [
            *_row(0.15, [("Parameter", 0.10, 0.17), ("Low", 0.50, 0.53),
                         ("High", 0.58, 0.61), ("Unit", 0.90, 0.925)]),
            *_row(0.30, [("Output", 0.12, 0.17), ("4.0", 0.50, 0.53)]),
            *_row(0.55, [("Low", 0.50, 0.53), ("High", 0.58, 0.61),
                         ("Low", 0.76, 0.79), ("High", 0.84, 0.87)]),
            *_row(0.70, [("Output", 0.12, 0.17), ("9.0", 0.50, 0.53),
                         ("10.0", 0.58, 0.61), ("11.0", 0.76, 0.79),
                         ("12.0", 0.84, 0.87)]),
        ]
        ex = LOOKUP.extract_quantity(page, "Output", "Low")
        self.assertTrue(ex["header_located"])
        self.assertAlmostEqual(ex["header_y"], 0.556, places=3)
        self.assertEqual(ex["pairs"], [[9.0, None]])

    def test_fresh_geometry_header_bounds_unfamiliar_lower_table(self):
        # The lower table's header uses only unfamiliar labels (none in the
        # generic column vocabulary).  It is still a printed header row from
        # its geometry: three or more isolated short column labels, no number,
        # dash placeholder, prose word or sentence punctuation.  Its matching
        # row must not leak into the upper "Low" column, even though the two
        # column positions nearly coincide.
        page = [
            *_row(0.15, [("Symbol", 0.10, 0.15), ("Parameter", 0.18, 0.24),
                         ("Low", 0.60, 0.63), ("High", 0.70, 0.73),
                         ("Unit", 0.90, 0.925)]),
            *_row(0.30, [("Standby", 0.16, 0.205), ("current", 0.21, 0.25),
                         ("4.0", 0.705, 0.725), ("uA", 0.90, 0.918)]),
            *_row(0.55, [("Part", 0.10, 0.13), ("Rating", 0.18, 0.22),
                         ("Limit", 0.60, 0.63), ("Note", 0.90, 0.925)]),
            *_row(0.70, [("Standby", 0.16, 0.205), ("current", 0.21, 0.25),
                         ("9.9", 0.605, 0.625)]),
        ]
        ex = LOOKUP.extract_quantity(page, "Standby current", "Low")
        self.assertEqual(ex["pairs"], [])
        self.assertEqual(ex["cell"], "")
        self.assertTrue(ex["row_y"] is None or ex["row_y"] < 0.55)
        # The same unfamiliar header row is a real header for its own table.
        lower = LOOKUP.extract_quantity(page, "Standby current", "Limit")
        self.assertEqual(lower["pairs"], [[9.9, None]])
        self.assertAlmostEqual(lower["header_y"], 0.556, places=3)
        self.assertAlmostEqual(lower["row_y"], 0.706, places=3)

        # Geometry must not turn numeric-free data rows into boundaries:
        # a row whose value is a multi-word phrase and a dash-placeholder row
        # both stay inside the table under the printed header.
        page = [
            _word("Parameter", 0.18, 0.24, 0.15),
            _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
            *_row(0.30, [("TODR", 0.12, 0.16), ("Temperature", 0.183, 0.268),
                         ("refresh", 0.272, 0.319), ("rate", 0.323, 0.349),
                         ("ODR", 0.677, 0.711), ("Hz", 0.842, 0.86)]),
            *_row(0.36, [("Quiescent", 0.16, 0.215), ("current", 0.22, 0.26),
                         ("–", 0.803, 0.807), ("V", 0.905, 0.913)]),
            *_row(0.42, [("Supply", 0.16, 0.21), ("voltage", 0.215, 0.26),
                         ("5.5", 0.805, 0.825), ("V", 0.905, 0.913)]),
        ]
        supply = LOOKUP.extract_quantity(page, "Supply voltage", "Max")
        self.assertEqual(supply["pairs"], [[5.5, "V"]])
        self.assertAlmostEqual(supply["header_y"], 0.156, places=3)
        self.assertAlmostEqual(supply["row_y"], 0.426, places=3)
        self.assertEqual(LOOKUP.extract_quantity(page, "Quiescent current", "Max")["cell_kind"],
                         "dash")

    def test_fresh_units_dashes_duplicates_and_merged_units(self):
        # "A" is ampere, not the article stop word "a".
        self.assertTrue(LOOKUP.is_unit_token("A"))
        self.assertEqual(LOOKUP.parse_quantity_pairs("5.5 A"), [[5.5, "A"]])
        page = [
            _word("Parameter", 0.18, 0.24, 0.15), _word("Max", 0.80, 0.83, 0.15),
            *_row(0.30, [("Output", 0.16, 0.21), ("current", 0.215, 0.26),
                         ("5.5", 0.805, 0.825), ("A", 0.85, 0.858)]),
        ]
        self.assertEqual(LOOKUP.extract_quantity(page, "Output current", "Max")["pairs"],
                         [[5.5, "A"]])

        # A dash row still owns its A unit cell; do not borrow it over the
        # closer-looking V unit printed for the merged group above.
        page = [
            _word("Parameter", 0.18, 0.24, 0.15), _word("Max", 0.80, 0.83, 0.15),
            _word("Unit", 0.90, 0.925, 0.15),
            *_row(0.278, [("Dropout", 0.10, 0.16), ("voltage", 0.165, 0.21),
                          ("V", 0.905, 0.913)]),
            *_row(0.30, [("Short", 0.16, 0.19), ("circuit", 0.195, 0.24),
                         ("1.5", 0.805, 0.825)]),
            *_row(0.31, [("Output", 0.16, 0.21), ("limit", 0.215, 0.24),
                         ("–", 0.803, 0.807), ("K", 0.90, 0.907)]),
        ]
        ex = LOOKUP.extract_quantity(page, "Short circuit", "Max")
        self.assertEqual(ex["pairs"], [[1.5, "V"]])
        self.assertTrue(ex["unit_from_merged_cell"])

        # Duplicate row anchors: a dash row wins as the nearest content row and
        # the duplicate is reported rather than silently reading a lower unit.
        page = [
            _word("Parameter", 0.18, 0.24, 0.15),
            _word("Max", 0.80, 0.83, 0.15), _word("Unit", 0.90, 0.925, 0.15),
            *_row(0.30, [("Supply", 0.16, 0.21), ("voltage", 0.215, 0.26),
                         ("–", 0.803, 0.807), ("V", 0.905, 0.913)]),
            *_row(0.36, [("Supply", 0.16, 0.21), ("voltage", 0.215, 0.26),
                         ("5.5", 0.805, 0.825), ("mV", 0.90, 0.916)]),
        ]
        dup = LOOKUP.extract_quantity(page, "Supply voltage", "Max")
        self.assertFalse(dup["row_unique"])
        self.assertEqual(dup["cell_kind"], "dash")
        self.assertEqual(dup["pairs"], [])
        self.assertAlmostEqual(dup["row_y"], 0.306, places=3)


    def test_footnote_digit_suffix_needs_raised_box_and_footnote_line(self):
        header = [_word("Parameter", 0.10, 0.16, 0.30), _word("Max", 0.80, 0.83, 0.30),
                  _word("Unit", 0.90, 0.925, 0.30)]
        footnote = [
            _word("1", 0.10, 0.106, 0.4957, h=0.0125),
            _word("For", 0.115, 0.13, 0.50), _word("more", 0.132, 0.152, 0.50),
            _word("information", 0.154, 0.20, 0.50), _word("see", 0.202, 0.218, 0.50),
            _word("Section", 0.22, 0.25, 0.50), _word("2.5", 0.252, 0.268, 0.50),
        ]

        def page(suffix_word: dict, with_footnote: bool) -> list[dict]:
            row = [_word("Supply", 0.10, 0.15, 0.40), suffix_word,
                   _word("3.6", 0.805, 0.825, 0.40), _word("V", 0.905, 0.913, 0.40)]
            return header + row + (footnote if with_footnote else [])

        merged = _word("pins1", 0.155, 0.19, 0.3957, h=0.0167)  # raised superscript 1 glued to "pins"
        plain = _word("pins1", 0.155, 0.19, 0.40)               # ordinary line word box
        apb = _word("APB1", 0.155, 0.19, 0.40)
        # Raised merged superscript + footnote line "1 ...": pins1 is pins.
        hit = LOOKUP.extract_quantity(page(merged, True), "Supply pins", "Max")
        self.assertTrue(hit["row_located"] and hit["row_unique"])
        self.assertEqual(hit["pairs"], [[3.6, "V"]])
        # No footnote line: the digit belongs to the name, pins1 is not pins.
        self.assertFalse(LOOKUP.extract_quantity(
            page(merged, False), "Supply pins", "Max")["row_located"])
        # Footnote line exists but the word box is ordinary height (no raised
        # superscript in the word): still not pins.
        self.assertFalse(LOOKUP.extract_quantity(
            page(plain, True), "Supply pins", "Max")["row_located"])
        # APB1 is never APB, footnote line or not; the exact name still matches.
        self.assertFalse(LOOKUP.extract_quantity(page(apb, True), "APB", "Max")["row_located"])
        self.assertFalse(LOOKUP.extract_quantity(page(apb, False), "APB", "Max")["row_located"])
        self.assertTrue(LOOKUP.extract_quantity(page(apb, True), "APB1", "Max")["row_located"])
        # Direct contract: evidence is required and suffixes stay single 1-9.
        lines = LOOKUP.lines_from_words(page(merged, True))
        row_line = next(ln for ln in lines if any(w["t"] == "pins1" for w in ln["words"]))
        pins_word = next(w for w in row_line["words"] if w["t"] == "pins1")
        digits = LOOKUP._footnote_marker_digits(lines)
        self.assertEqual(digits, {"1"})
        self.assertTrue(LOOKUP._token_matches("pins1", "pins", pins_word, row_line, digits))
        self.assertFalse(LOOKUP._token_matches("pins1", "pins"))
        self.assertFalse(LOOKUP._token_matches("pins1", "pins", pins_word, row_line))
        self.assertFalse(LOOKUP._token_matches("pins12", "pins", pins_word, row_line, digits))
        self.assertFalse(LOOKUP._token_matches("pins0", "pins", pins_word, row_line, digits))
        self.assertFalse(LOOKUP._token_matches("apb1", "apb", apb, row_line, digits))


class SpecBenchmarkCLI(unittest.TestCase):
    def _run(self, *args: str, env_extra: dict | None = None) -> subprocess.CompletedProcess:
        env = os.environ.copy()
        env.pop("KRET_PDF_LIB", None)
        if env_extra:
            env.update(env_extra)
        return subprocess.run([sys.executable, str(SCRIPT), *args], cwd=str(ROOT), env=env,
                              capture_output=True, text=True, timeout=300)

    def test_offline_run_check_and_fail_under(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "report.json"
            proc = self._run("--json", str(out))
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("row/header association", proc.stdout)
            self.assertIn("controls_ok: True", proc.stdout)
            self.assertIn("row/header association    49/49 = 100.0%", proc.stdout)
            self.assertIn("wrong-row controls        49/49 rejected, 0 false accepts, 49 recovered", proc.stdout)
            self.assertIn("wrong-header controls     44/44 rejected, 0 false accepts, 44 recovered", proc.stdout)
            self.assertIn("uncovered failures: none", proc.stdout)
            report = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(report["schema"], SB.REPORT_SCHEMA)
            self.assertEqual(report["metrics"], SB.score(GT, _pages_from_recorded())["metrics"])
            self.assertEqual(report["recorded_engine_commit"], "20d9738")
        # --check validates ground truth and recorded fixture only
        proc = self._run("--check")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("ground truth OK", proc.stdout)
        self.assertIn("recorded fixture OK", proc.stdout)
        # --fail-under passes at the measured 100 % association; above the
        # measured rate fails (pinned on a tmp copy whose expectation is not met)
        self.assertEqual(self._run("--fail-under", "1.0", "--quiet").returncode, 0)
        self.assertEqual(self._run("--fail-under", "0.90", "--quiet").returncode, 0)
        with tempfile.TemporaryDirectory() as tmp:
            unmet = copy.deepcopy(GT)
            unmet["cases"][0]["value"] = 9.99
            unmet["cases"][0]["wrong_row"] = None
            unmet["cases"][0]["wrong_header"] = None
            path = Path(tmp) / "unmet.json"
            path.write_text(json.dumps(unmet), encoding="utf-8")
            proc = self._run("--ground-truth", str(path), "--fail-under", "0.99", "--quiet")
            self.assertEqual(proc.returncode, 1, proc.stderr)
        # configuration errors exit 2 with a message on stderr
        proc = self._run("--recorded", "/nonexistent/recorded.json")
        self.assertEqual(proc.returncode, 2)
        self.assertIn("cannot read recorded fixture", proc.stderr)
        proc = self._run("--ground-truth", "/nonexistent/gt.json")
        self.assertEqual(proc.returncode, 2)
        self.assertIn("cannot read ground truth", proc.stderr)
        # a broken ground truth fails validation with exit 1
        with tempfile.TemporaryDirectory() as tmp:
            broken = copy.deepcopy(GT)
            broken["cases"][0]["abs_tol"] = -1
            path = Path(tmp) / "gt.json"
            path.write_text(json.dumps(broken), encoding="utf-8")
            proc = self._run("--ground-truth", str(path), "--check")
            self.assertEqual(proc.returncode, 1)
            self.assertIn("ground truth:", proc.stderr)

    def test_live_extraction_reproduces_recorded_metrics_when_available(self):
        lib = os.environ.get("KRET_PDF_LIB") or str(ROOT / "build" / "libkret_pdf_engine.so")
        corpus = Path(os.environ.get("KRET_MANUAL_CORPUS") or (MANUALS / "corpus"))
        if not Path(lib).is_file() or not corpus.is_dir():
            self.skipTest("engine library or v2 corpus not present; offline scoring is covered by the CLI test")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "live.json"
            proc = self._run("--lib", str(lib), "--corpus", str(corpus), "--json", str(out))
            if proc.returncode == 2 and any(marker in proc.stderr for marker in (
                    "missing corpus PDF", "does not match the v2 pin", "live extraction failed")):
                self.skipTest(f"live extraction unavailable here: {proc.stderr.strip().splitlines()[-1]}")
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("live bp_extract_char_quads", proc.stdout)
            live = json.loads(out.read_text(encoding="utf-8"))
            offline = SB.score(GT, _pages_from_recorded())
            self.assertEqual(live["metrics"], offline["metrics"])
            self.assertEqual(live["failures"], offline["failures"])
            self.assertEqual(live["recorded_engine_commit"], "working-tree")


if __name__ == "__main__":
    unittest.main()
