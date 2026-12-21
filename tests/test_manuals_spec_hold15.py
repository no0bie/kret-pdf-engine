#!/usr/bin/env python3
"""Separately runnable held-out (hold15) regression tests for the spec lookup.

Run alone with::

    python3 tests/test_manuals_spec_hold15.py

The cohort in ``bench/manuals/v2/hold15/`` is an independent frozen set of 28
hand-verified specification cells on 5 pages of 4 v2 documents, disjoint from
the original 49-cell ground truth.  This suite pins:

  * the frozen gold and frozen word-box fixture by exact SHA-256;
  * the frozen result (28/28 association, wrong-row 28/28 and wrong-header
    23/23 controls rejected with zero false accepts and every probe's own
    quantity recovered);
  * that the two formerly ambiguous LIS3DH "Supply voltage" rows (the exact
    label and the longer "I/O pins supply voltage" label) now associate
    uniquely to the exact row, and the DRV8825 wrong-row probe "Input current"
    still recovers its own quantity;
  * that the original ground truth and its recorded fixture were not changed;
  * the standalone runner CLI, offline, and live extraction when a library
    and the v2 corpus are present (skipped otherwise).
"""
from __future__ import annotations

import copy
import hashlib
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HOLD15 = ROOT / "bench" / "manuals" / "v2" / "hold15"
RUNNER_PATH = HOLD15 / "run_hold15.py"
GT_PATH = HOLD15 / "spec-ground-truth-hold15.json"
REC_PATH = HOLD15 / "spec-spans-hold15-20d9738.json"
ORIGINAL_GT = ROOT / "bench" / "manuals" / "v2" / "spec-ground-truth.json"
ORIGINAL_REC = ROOT / "bench" / "manuals" / "v2" / "spec-spans-20d9738.json"

ORIGINAL_GT_SHA256 = "5a0b9b64f4f064c435cca6cbc4a8d5b3307fb784bb60dc458f2dd4aa371c906e"
ORIGINAL_REC_SHA256 = "2375a43fa661680abdc10ad4238e373d0cb68e4a02437f269fcc82d0559ec719"


def _load_runner():
    spec = importlib.util.spec_from_file_location("run_hold15_for_tests", RUNNER_PATH)
    module = importlib.util.module_from_spec(spec)
    sys.modules["run_hold15_for_tests"] = module
    spec.loader.exec_module(module)
    return module


RUN = _load_runner()


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    digest.update(path.read_bytes())
    return digest.hexdigest()


class Hold15FrozenRegression(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sb, cls.report = RUN.load_offline_report()
        cls.cases = {case["id"]: case for case in cls.report["cases"]}

    def test_frozen_gold_and_fixture_bytes_are_pinned(self):
        self.assertEqual(_sha256(GT_PATH), RUN.FROZEN_SHA256[GT_PATH.name])
        self.assertEqual(_sha256(REC_PATH), RUN.FROZEN_SHA256[REC_PATH.name])
        self.assertEqual(_sha256(GT_PATH),
                         "2de0eaf32e8d588c28f3f982128f0f6274ad80322c34381b86bb7c797302cddd")
        self.assertEqual(_sha256(REC_PATH),
                         "b2451287724fd38ad3b3fa80ce6c1bed4678c45f1f9ab8594663c6a829d1728c")
        gold = json.loads(GT_PATH.read_text(encoding="utf-8"))
        recorded = json.loads(REC_PATH.read_text(encoding="utf-8"))
        self.assertEqual(gold["schema"], "bestpdf-spec-ground-truth/v1")
        self.assertEqual(len(gold["cases"]), 28)
        self.assertEqual(len({case["id"] for case in gold["cases"]}), 28)
        self.assertEqual(len(recorded["pages"]), 5)
        self.assertEqual(recorded["layout"], "words-v1")

    def test_offline_regression_matches_frozen_metrics_exactly(self):
        self.assertEqual(self.report["metrics"], RUN.EXPECTED_METRICS)
        self.assertEqual(self.report["failures"], [])
        self.assertEqual(RUN.check_frozen_report(self.report), [])
        self.assertTrue(self.report["metrics"]["controls_ok"])
        self.assertIn("recorded words", self.report["source"])

    def test_frozen_metric_tampering_is_detected(self):
        mutated = copy.deepcopy(self.report)
        mutated["metrics"]["association_correct"] = 27
        self.assertTrue(any("association_correct" in m
                            for m in RUN.check_frozen_report(mutated)))
        mutated = copy.deepcopy(self.report)
        mutated["failures"] = [{"id": "x"}]
        self.assertTrue(any("uncovered failures" in m
                            for m in RUN.check_frozen_report(mutated)))

    def test_lis3dh_supply_voltage_labels_associate_to_exact_row(self):
        expected = {
            "lis3dh_supply_voltage_min": ("1.71", 1.71),
            "lis3dh_supply_voltage_typ": ("2.5", 2.5),
            "lis3dh_supply_voltage_max": ("3.6", 3.6),
        }
        for case_id, (cell_text, value) in expected.items():
            with self.subTest(case=case_id):
                case = self.cases[case_id]
                extraction = case["extraction"]
                self.assertTrue(extraction["row_located"])
                self.assertTrue(extraction["row_unique"])
                self.assertTrue(extraction["header_located"])
                self.assertTrue(extraction["header_unique"])
                self.assertEqual(extraction["cell"], cell_text)
                self.assertEqual(extraction["unit_cell"], "V")
                self.assertEqual(extraction["pairs"], [[value, "V"]])
                self.assertEqual(extraction["reasons"], [])
                self.assertEqual(case["status"], "pass")

    def test_negative_controls_are_retained_and_rejected(self):
        wrong_row = 0
        wrong_header = 0
        for case_id, case in self.cases.items():
            controls = case["controls"]
            row_probe = controls["wrong_row"]
            self.assertTrue(row_probe["rejected"], case_id)
            self.assertFalse(row_probe["false_accept"], case_id)
            self.assertTrue(row_probe["probe_recovered"], case_id)
            wrong_row += 1
            if controls.get("wrong_header") is not None:
                header_probe = controls["wrong_header"]
                self.assertTrue(header_probe["rejected"], case_id)
                self.assertFalse(header_probe["false_accept"], case_id)
                self.assertTrue(header_probe["probe_recovered"], case_id)
                wrong_header += 1
        self.assertEqual(wrong_row, 28)
        self.assertEqual(wrong_header, 23)
        self.assertEqual(self.report["metrics"]["wrong_row_controls"], 28)
        self.assertEqual(self.report["metrics"]["wrong_header_controls"], 23)
        self.assertEqual(self.report["metrics"]["wrong_row_false_accepts"], 0)
        self.assertEqual(self.report["metrics"]["wrong_header_false_accepts"], 0)
        # DRV8825 wrong-row probe "Input current" is a substring of the later
        # "xVREF input current" row; the exact label row must still win and the
        # probe must recover its own -40 uA rather than the later row's -3 uA.
        probe = self.cases["drv8825_input_low_current_min"]["controls"]["wrong_row"]
        self.assertEqual(probe["pairs"], [[-40.0, "µA"]])
        self.assertTrue(probe["probe_recovered"])
        self.assertFalse(probe["false_accept"])

    def test_original_ground_truth_and_fixture_unchanged(self):
        self.assertEqual(_sha256(ORIGINAL_GT), ORIGINAL_GT_SHA256)
        self.assertEqual(_sha256(ORIGINAL_REC), ORIGINAL_REC_SHA256)
        original = json.loads(ORIGINAL_GT.read_text(encoding="utf-8"))
        self.assertEqual(len(original["cases"]), 49)

    def test_runner_cli_is_separately_runnable(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "hold15.json"
            proc = subprocess.run(
                [sys.executable, str(RUNNER_PATH), "--json", str(out)],
                cwd=str(ROOT), capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("row/header association    28/28 = 100.0%", proc.stdout)
            self.assertIn("wrong-row controls        28/28 rejected, 0 false accepts, 28 recovered",
                          proc.stdout)
            self.assertIn("wrong-header controls     23/23 rejected, 0 false accepts, 23 recovered",
                          proc.stdout)
            self.assertIn("controls_ok: True", proc.stdout)
            self.assertIn("uncovered failures: none", proc.stdout)
            self.assertIn("hold15 frozen regression: PASS", proc.stdout)
            report = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(report["metrics"], RUN.EXPECTED_METRICS)
        proc = subprocess.run(
            [sys.executable, str(RUNNER_PATH), "--check"],
            cwd=str(ROOT), capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("hold15 frozen gold OK", proc.stdout)

    def test_live_extraction_reproduces_frozen_metrics_when_available(self):
        lib = os.environ.get("KRET_PDF_LIB") or str(ROOT / "build" / "libkret_pdf_engine.so")
        corpus = Path(os.environ.get("KRET_MANUAL_CORPUS")
                      or (ROOT / "bench" / "manuals" / "corpus"))
        if not Path(lib).is_file() or not corpus.is_dir():
            self.skipTest("engine library or v2 corpus not present; offline regression is covered")
        try:
            sb, report = RUN.load_live_report(Path(lib), corpus)
        except (OSError, RuntimeError, ValueError) as exc:
            self.skipTest(f"live extraction unavailable here: {exc}")
        self.assertEqual(report["metrics"], RUN.EXPECTED_METRICS)
        self.assertEqual(report["failures"], [])
        self.assertEqual(RUN.check_frozen_report(report), [])
        self.assertIn("live bp_extract_char_quads", report["source"])


if __name__ == "__main__":
    unittest.main()
