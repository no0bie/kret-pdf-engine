#!/usr/bin/env python3
"""Separately runnable blinded (blind18) regression tests for the spec lookup.

Run alone with::

    python3 tests/test_manuals_spec_blind18.py

The cohort in ``bench/manuals/v2/blind18/`` is an independent, frozen, blinded
set of 30 hand-transcribed specification cells on 5 pages of 5 v2 documents,
disjoint from the original 49-cell ground truth and from hold15.  Unlike the
other two suites, its frozen ORIGINAL result on clean c4a1efa is a failing
baseline: 21/30 value+unit, 19/30 association, 11 uncovered failures, both
control kinds 30/30 rejected with zero false accepts.  This suite pins:

  * the frozen gold, frozen word-box fixture and provenance files by SHA-256;
  * the frozen failing result exactly (metrics, per-document table and the
    exact uncovered-failure list, reasons included), so an accidental change
    in either direction is caught;
  * that every case has both a real wrong-row and a real wrong-header control
    (no nulls) and that both are rejected with zero false accepts;
  * that the gold tolerance is half a unit in the last printed place;
  * that the cohort is disjoint from the other two suites, whose pins are
    unchanged;
  * the standalone runner CLI, offline, and live extraction when a library
    and the v2 corpus are present (skipped otherwise).
"""
from __future__ import annotations

import copy
import hashlib
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BLIND18 = ROOT / "bench" / "manuals" / "v2" / "blind18"
RUNNER_PATH = BLIND18 / "run_blind18.py"
GT_PATH = BLIND18 / "spec-ground-truth-blind18.json"
REC_PATH = BLIND18 / "spec-spans-blind18-c4a1efa.json"
ORIGINAL_GT = ROOT / "bench" / "manuals" / "v2" / "spec-ground-truth.json"
HOLD15_GT = ROOT / "bench" / "manuals" / "v2" / "hold15" / "spec-ground-truth-hold15.json"

# Unchanged pins of the other suites at c4a1efa.
ORIGINAL_GT_SHA256 = "5a0b9b64f4f064c435cca6cbc4a8d5b3307fb784bb60dc458f2dd4aa371c906e"
HOLD15_GT_SHA256 = "2de0eaf32e8d588c28f3f982128f0f6274ad80322c34381b86bb7c797302cddd"

# blind18 frozen pins.
GT_SHA256 = "4984930f4e33c1071c337df91284c12c09d02eb303c14cfc85e6ff6a340a12d8"
REC_SHA256 = "73d1f31a2890a91a36b437161b5f7df78438ce335336caf72b32bf849bba5a51"


def _load_runner():
    spec = importlib.util.spec_from_file_location("run_blind18_for_tests", RUNNER_PATH)
    module = importlib.util.module_from_spec(spec)
    sys.modules["run_blind18_for_tests"] = module
    spec.loader.exec_module(module)
    return module


RUN = _load_runner()


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Blind18FrozenBaseline(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sb, cls.report = RUN.load_offline_report()
        cls.cases = {case["id"]: case for case in cls.report["cases"]}
        cls.gold = json.loads(GT_PATH.read_text(encoding="utf-8"))
        cls.gold_cases = {case["id"]: case for case in cls.gold["cases"]}

    def test_frozen_gold_fixture_and_evidence_are_pinned(self):
        self.assertEqual(_sha256(GT_PATH), GT_SHA256)
        self.assertEqual(_sha256(REC_PATH), REC_SHA256)
        self.assertEqual(_sha256(GT_PATH), RUN.FROZEN_SHA256[GT_PATH.name])
        self.assertEqual(_sha256(REC_PATH), RUN.FROZEN_SHA256[REC_PATH.name])
        self.assertEqual(RUN.verify_frozen(), [])
        self.assertGreaterEqual(len(RUN.FROZEN_SHA256), 12)
        recorded = json.loads(REC_PATH.read_text(encoding="utf-8"))
        self.assertEqual(self.gold["schema"], "bestpdf-spec-ground-truth/v1")
        self.assertEqual(len(self.gold["cases"]), 30)
        self.assertEqual(len(set(self.gold_cases)), 30)
        self.assertEqual(len(recorded["pages"]), 5)
        self.assertEqual(recorded["layout"], "words-v1")
        self.assertEqual(recorded["engine_commit"], "c4a1efa")
        self.assertEqual(self.gold["selection"]["protocol_sha256"],
                         RUN.FROZEN_SHA256["evidence/protocol/protocol.md"])

    def test_gold_and_controls_are_real_and_frozen_before_scoring(self):
        freeze = json.loads((BLIND18 / "evidence" / "freeze.json").read_text(encoding="utf-8"))
        self.assertEqual(freeze["sha256"]["spec-ground-truth-blind18.json"], GT_SHA256)
        self.assertEqual(freeze["cases"], 30)
        self.assertIn("BEFORE the first scoring run", freeze["note"])
        for case_id, case in self.gold_cases.items():
            with self.subTest(case=case_id):
                wr, wh = case["wrong_row"], case["wrong_header"]
                self.assertIsNotNone(wr)
                self.assertIsNotNone(wh)
                self.assertNotEqual(wr["row"], case["row"])
                self.assertEqual(wr["header"], case["header"])
                self.assertEqual(wh["row"], case["row"])
                self.assertNotEqual(wh["header"], case["header"])
                for probe, name in ((wr, "wrong_row"), (wh, "wrong_header")):
                    self.assertIsInstance(probe["value"], (int, float))
                    self.assertTrue(probe["unit"])
                    differs = (probe["unit"] != case["unit"]
                               or abs(probe["value"] - case["value"]) > case["abs_tol"])
                    self.assertTrue(differs, f"{case_id} {name} has the case's own quantity")

    def test_tolerance_is_half_a_unit_in_the_last_printed_place(self):
        for case in self.gold["cases"]:
            printed = case["value_printed"].replace("\u2212", "-")
            m = re.search(r"(\d+)\.(\d+)", printed)
            decimals = len(m.group(2)) if m else 0
            self.assertEqual(case["abs_tol"], 0.5 * 10 ** -decimals, case["id"])
            self.assertEqual(case["rel_tol"], 0.0, case["id"])

    def test_cohort_is_disjoint_from_both_other_suites(self):
        blind_docs = {case["doc"] for case in self.gold["cases"]}
        blind_ids = set(self.gold_cases)
        original = json.loads(ORIGINAL_GT.read_text(encoding="utf-8"))
        hold15 = json.loads(HOLD15_GT.read_text(encoding="utf-8"))
        for other in (original, hold15):
            other_docs = {case["doc"] for case in other["cases"]}
            other_ids = {case["id"] for case in other["cases"]}
            self.assertEqual(blind_docs & other_docs, set())
            self.assertEqual(blind_ids & other_ids, set())
        self.assertEqual(len(blind_docs), 5)
        self.assertEqual(_sha256(ORIGINAL_GT), ORIGINAL_GT_SHA256)
        self.assertEqual(_sha256(HOLD15_GT), HOLD15_GT_SHA256)

    def test_offline_regression_matches_frozen_failing_baseline_exactly(self):
        self.assertEqual(self.report["metrics"], RUN.EXPECTED_METRICS)
        self.assertEqual(self.report["failures"], RUN.EXPECTED_FAILURES)
        self.assertEqual(len(self.report["failures"]), 11)
        self.assertEqual(RUN.check_frozen_report(self.report), [])
        self.assertTrue(self.report["metrics"]["controls_ok"])
        self.assertEqual(self.report["metrics"]["association_correct"], 19)
        self.assertEqual(self.report["metrics"]["value_unit_correct"], 21)
        self.assertEqual(self.report["metrics"]["value_correct"], 22)
        self.assertIn("recorded words", self.report["source"])
        cm = self.sb.report_metrics(self.report)
        self.assertFalse(cm["mismatches"])

    def test_frozen_tampering_is_detected(self):
        mutated = copy.deepcopy(self.report)
        mutated["metrics"]["association_correct"] = 20
        self.assertTrue(any("association_correct" in m
                            for m in RUN.check_frozen_report(mutated)))
        mutated = copy.deepcopy(self.report)
        mutated["failures"] = mutated["failures"][:-1]
        self.assertTrue(any("uncovered failures" in m
                            for m in RUN.check_frozen_report(mutated)))
        mutated = copy.deepcopy(self.report)
        mutated["failures"][0]["reasons"] = ["different reason"]
        self.assertTrue(any("uncovered failures" in m
                            for m in RUN.check_frozen_report(mutated)))
        mutated = copy.deepcopy(self.report)
        doc = "electronics/texas-instruments_lm358_datasheet.pdf"
        mutated["by_doc"][doc]["association_correct"] = 1
        self.assertTrue(any("by_doc" in m for m in RUN.check_frozen_report(mutated)))
        # An improvement is a mismatch too: the baseline is pinned as-is.
        mutated = copy.deepcopy(self.report)
        mutated["metrics"]["wrong_row_probe_recovered"] = 16
        self.assertTrue(any("wrong_row_probe_recovered" in m
                            for m in RUN.check_frozen_report(mutated)))

    def test_every_case_has_both_real_controls_and_zero_false_accepts(self):
        wrong_row = wrong_header = 0
        for case_id, case in self.cases.items():
            controls = case["controls"]
            for kind in ("wrong_row", "wrong_header"):
                with self.subTest(case=case_id, control=kind):
                    probe = controls.get(kind)
                    self.assertIsNotNone(probe)
                    self.assertTrue(probe["rejected"])
                    self.assertFalse(probe["false_accept"])
            wrong_row += 1
            wrong_header += 1
        self.assertEqual(wrong_row, 30)
        self.assertEqual(wrong_header, 30)
        metrics = self.report["metrics"]
        self.assertEqual(metrics["wrong_row_controls"], 30)
        self.assertEqual(metrics["wrong_header_controls"], 30)
        self.assertEqual(metrics["wrong_row_false_accepts"], 0)
        self.assertEqual(metrics["wrong_header_false_accepts"], 0)
        self.assertEqual(metrics["wrong_row_probe_recovered"], 15)
        self.assertEqual(metrics["wrong_header_probe_recovered"], 21)

    def test_frozen_baseline_behaviour_is_pinned_case_by_case(self):
        # What passes on c4a1efa and what fails, frozen as observed.
        passed = {cid for cid, case in self.cases.items() if case["status"] == "pass"}
        failed = {cid for cid, case in self.cases.items() if case["status"] == "fail"}
        self.assertEqual(passed | failed, set(self.cases))
        self.assertEqual(len(passed), 19)
        self.assertEqual(failed, {f["id"] for f in RUN.EXPECTED_FAILURES})
        self.assertEqual(
            passed,
            {
                "esp32c3_input_power_pins_max", "esp32c3_tstore_max",
                "esp32c3_vdda_vdd3p3_vdd3p3_rtc_min", "esp32c3_vdd_spi_as_input_min",
                "vl53l0x_fi2c_minimum", "vl53l0x_fi2c_maximum",
                "vl53l0x_thd_dat_minimum", "vl53l0x_thd_dat_maximum",
                "lm358_storage_temperature_tstg_min", "lm358_storage_temperature_tstg_max",
                "max30102_power_supply_voltage_min", "max30102_power_supply_voltage_typ",
                "max30102_power_supply_voltage_max",
                "max30102_supply_current_in_shutdown_typ",
                "max30102_supply_current_in_shutdown_max",
                "esp32s3_tstore_max", "esp32s3_vdda_vdd3p3_min",
                "esp32s3_vdd3p3_rtc_min", "esp32s3_vdd_spi_as_input_min",
            })
        # The merged pF unit cell of VL53L0X CL is shadowed by the footnote
        # word "Refer": value 400 is right, unit and association are not.
        cl = self.cases["vl53l0x_cl_maximum"]
        self.assertEqual(cl["extraction"]["pairs"], [[400.0, "Refer"]])
        self.assertTrue(cl["extraction"]["unit_from_merged_cell"])
        self.assertTrue(cl["checks"]["value_correct"])
        self.assertFalse(cl["checks"]["unit_correct"])
        self.assertFalse(cl["checks"]["association_correct"])
        # MAX30102 two-line label with values on its second line: not located.
        for col in ("MIN", "TYP", "MAX"):
            cid = f"max30102_led_supply_voltage_vled_to_pgnd_{col.lower()}"
            self.assertFalse(self.cases[cid]["extraction"]["row_located"])
            self.assertFalse(self.cases[cid]["extraction"]["header_located"])
        # Espressif minus sign arrives as a private-use glyph in the cell.
        self.assertEqual(self.cases["esp32c3_tstore_min"]["extraction"]["cell"], "\u26b640")
        self.assertEqual(self.cases["esp32s3_tstore_min"]["extraction"]["cell"], "\u26b640")
        # The same table's positive twin passes, so the page is readable.
        self.assertEqual(self.cases["esp32c3_tstore_max"]["status"], "pass")
        self.assertEqual(self.cases["esp32c3_tstore_max"]["extraction"]["pairs"], [[150.0, "\u00b0C"]])

    def test_runner_cli_is_separately_runnable(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "blind18.json"
            proc = subprocess.run(
                [sys.executable, str(RUNNER_PATH), "--json", str(out)],
                cwd=str(ROOT), capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("cases: 30 from 5 pages in 5 v2 documents", proc.stdout)
            self.assertIn("value+unit accuracy       21/30 = 70.0%", proc.stdout)
            self.assertIn("row/header association    19/30 = 63.3%", proc.stdout)
            self.assertIn("wrong-row controls        30/30 rejected, 0 false accepts, 15 recovered",
                          proc.stdout)
            self.assertIn("wrong-header controls     30/30 rejected, 0 false accepts, 21 recovered",
                          proc.stdout)
            self.assertIn("controls_ok: True", proc.stdout)
            self.assertIn("uncovered failures (11):", proc.stdout)
            self.assertIn("blind18 frozen baseline: MATCH", proc.stdout)
            report = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(report["metrics"], RUN.EXPECTED_METRICS)
        proc = subprocess.run(
            [sys.executable, str(RUNNER_PATH), "--check"],
            cwd=str(ROOT), capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("blind18 frozen gold OK: 30 cases, 5 frozen pages", proc.stdout)

    def test_live_extraction_reproduces_frozen_baseline_when_available(self):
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
        self.assertEqual(report["failures"], RUN.EXPECTED_FAILURES)
        self.assertEqual(RUN.check_frozen_report(report), [])
        self.assertIn("live bp_extract_char_quads", report["source"])


if __name__ == "__main__":
    unittest.main()
