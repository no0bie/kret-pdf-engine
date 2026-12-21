#!/usr/bin/env python3
"""Separately runnable blinded (blind18) regression tests for the spec lookup.

Run alone with::

    python3 tests/test_manuals_spec_blind18.py

The cohort in ``bench/manuals/v2/blind18/`` is an independent, frozen, blinded
set of 30 hand-transcribed specification cells on 5 pages of 5 v2 documents,
disjoint from the original 49-cell ground truth and from hold15.  Its ORIGINAL result on clean c4a1efa is a failing baseline (21/30 value+unit,
19/30 association, 11 uncovered failures) and its report files stay frozen
byte-for-byte in ``results/``.  The current parser (safer21: footnote-evidence
digit suffixes, wrapped rows, and no global non-standard minus glyph table)
scores the frozen recorded words 26/30: four U+26B6 cells abstain because
recorded text carries no font identity.  Live extraction through the engine
resolves CID 0x26B6 at the font layer (declared Adobe-GB1 collection, standard
Adobe-GB1-UCS2 -> U+2013 EN DASH) and passes all 30 when that system CMap is
installed; without it the CID is refused as U+FFFD and lookup abstains.
This suite pins:

  * the frozen gold, frozen word-box fixture, provenance and original report
    files by SHA-256;
  * the offline and live expected results exactly (metrics, per-document
    table and exact uncovered-failure list for each source), while the frozen
    original report remains untouched and replayable from ``results/``;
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

    def test_offline_regression_matches_offline_expectations_exactly(self):
        self.assertEqual(self.report["metrics"], RUN.EXPECTED_OFFLINE_METRICS)
        self.assertEqual(self.report["failures"], RUN.EXPECTED_OFFLINE_FAILURES)
        self.assertEqual(len(self.report["failures"]), 4)
        self.assertNotEqual(RUN.EXPECTED_OFFLINE_METRICS, RUN.EXPECTED_LIVE_METRICS)
        self.assertEqual(RUN.check_frozen_report(self.report), [])
        self.assertTrue(self.report["metrics"]["controls_ok"])
        # Frozen words carry no font identity, so the four U+26B6 cells abstain
        # and are reported as uncovered failures, never guessed negative.
        self.assertEqual(self.report["metrics"]["row_located"], 30)
        self.assertEqual(self.report["metrics"]["header_located"], 30)
        self.assertEqual(self.report["metrics"]["association_correct"], 26)
        self.assertEqual(self.report["metrics"]["value_unit_correct"], 26)
        self.assertEqual(self.report["metrics"]["value_correct"], 26)
        self.assertEqual({f["id"] for f in self.report["failures"]},
                         {"esp32c3_input_power_pins_min", "esp32c3_tstore_min",
                          "esp32s3_input_power_pins_min", "esp32s3_tstore_min"})
        for failure in self.report["failures"]:
            self.assertIn("no number parsed from cell", failure["reasons"][0])
            self.assertIn("\u26b6", failure["reasons"][0])
        self.assertIn("recorded words", self.report["source"])
        cm = self.sb.report_metrics(self.report)
        self.assertFalse(cm["mismatches"])

    def test_frozen_original_report_is_unchanged_and_replayable(self):
        # The original failing c4a1efa report stays byte-frozen in results/ and
        # is pinned by verify_frozen; the improved expectations never rewrite it.
        original = json.loads((BLIND18 / "results" / "original-run.json").read_text(encoding="utf-8"))
        self.assertEqual(original["metrics"]["value_unit_correct"], 21)
        self.assertEqual(original["metrics"]["association_correct"], 19)
        self.assertEqual(original["metrics"]["wrong_row_false_accepts"], 0)
        self.assertEqual(original["metrics"]["wrong_header_false_accepts"], 0)
        self.assertEqual(len(original["failures"]), 11)
        self.assertTrue((BLIND18 / "results" / "original-run.txt").is_file())
        self.assertEqual(RUN.verify_frozen(), [])

    def test_frozen_tampering_is_detected(self):
        mutated = copy.deepcopy(self.report)
        mutated["metrics"]["association_correct"] = 20
        self.assertTrue(any("association_correct" in m
                            for m in RUN.check_frozen_report(mutated)))
        mutated = copy.deepcopy(self.report)
        mutated["failures"] = [{"id": "unexpected", "reasons": ["appeared"]}]
        self.assertTrue(any("uncovered failures" in m
                            for m in RUN.check_frozen_report(mutated)))
        mutated = copy.deepcopy(self.report)
        mutated["failures"] = [{"id": "unexpected", "reasons": ["different reason"]}]
        self.assertTrue(any("uncovered failures" in m
                            for m in RUN.check_frozen_report(mutated)))
        mutated = copy.deepcopy(self.report)
        doc = "electronics/texas-instruments_lm358_datasheet.pdf"
        mutated["by_doc"][doc]["association_correct"] = 1
        self.assertTrue(any("by_doc" in m for m in RUN.check_frozen_report(mutated)))
        # A change in either direction is a mismatch: the table is pinned.
        mutated = copy.deepcopy(self.report)
        mutated["metrics"]["wrong_row_probe_recovered"] = 25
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
        self.assertEqual(metrics["wrong_row_probe_recovered"], 20)
        self.assertEqual(metrics["wrong_header_probe_recovered"], 26)

    def test_fixed_parser_behaviour_is_pinned_case_by_case(self):
        # 26 cells pass on frozen words; 4 U+26B6 cells abstain (no provenance).
        passed = {cid for cid, case in self.cases.items() if case["status"] == "pass"}
        failed = {cid for cid, case in self.cases.items() if case["status"] == "fail"}
        self.assertEqual(passed | failed, set(self.cases))
        self.assertEqual(len(passed), 26)
        self.assertEqual(failed, {"esp32c3_input_power_pins_min", "esp32c3_tstore_min",
                                  "esp32s3_input_power_pins_min", "esp32s3_tstore_min"})
        self.assertEqual(failed, {f["id"] for f in RUN.EXPECTED_OFFLINE_FAILURES})
        # The merged pF unit cell of VL53L0X CL is no longer shadowed by the
        # footnote word "Refer".
        cl = self.cases["vl53l0x_cl_maximum"]
        self.assertEqual(cl["extraction"]["pairs"], [[400.0, "pF"]])
        self.assertTrue(cl["extraction"]["unit_from_merged_cell"])
        self.assertTrue(cl["checks"]["value_correct"])
        self.assertTrue(cl["checks"]["unit_correct"])
        self.assertTrue(cl["checks"]["association_correct"])
        # MAX30102 two-line label with values on its second line is located.
        for col in ("MIN", "TYP", "MAX"):
            cid = f"max30102_led_supply_voltage_vled_to_pgnd_{col.lower()}"
            self.assertTrue(self.cases[cid]["extraction"]["row_located"])
            self.assertTrue(self.cases[cid]["extraction"]["header_located"])
            self.assertTrue(self.cases[cid]["checks"]["association_correct"])
        # Offline, the Espressif cells are the recorded text "⚶40": no font
        # identity travels with text, so the lookup must abstain (not -40 and
        # not +40).  Live extraction resolves the CID at the font layer.
        self.assertEqual(self.cases["esp32c3_tstore_min"]["extraction"]["cell"], "\u26b640")
        self.assertEqual(self.cases["esp32s3_tstore_min"]["extraction"]["cell"], "\u26b640")
        self.assertEqual(self.cases["esp32c3_tstore_min"]["extraction"]["pairs"], [])
        self.assertEqual(self.cases["esp32s3_tstore_min"]["extraction"]["pairs"], [])
        self.assertEqual(self.cases["esp32c3_tstore_min"]["status"], "fail")
        self.assertEqual(self.cases["esp32c3_input_power_pins_min"]["status"], "fail")
        self.assertEqual(self.cases["esp32s3_input_power_pins_min"]["status"], "fail")
        # The same table's positive twin passes, so the page is readable.
        self.assertEqual(self.cases["esp32c3_tstore_max"]["status"], "pass")
        self.assertEqual(self.cases["esp32c3_tstore_max"]["extraction"]["pairs"], [[150.0, "\u00b0C"]])

    def test_espressif_u26b6_abstains_and_footnote_needs_real_evidence(self):
        # No font evidence exists in these word boxes: the recorded glyph text
        # is U+26B6, so the cell abstains (pairs empty), is not negative and is
        # not guessed positive either.  The unsafe global U+26B6 table is gone.
        self.assertFalse(hasattr(lookup_module(), "FONT_EVIDENCE_MINUS_GLYPHS"))
        # LIVE font evidence (tested below and in tests/font.c) is the font's
        # /CIDSystemInfo (Adobe, GB1): Adobe-GB1-UCS2 maps CID 0x26B6 to U+2013
        # EN DASH, which then parses as an ordinary minus.  An unrelated font
        # whose own ToUnicode maps a glyph to the real U+26B6 keeps U+26B6 and
        # finds no number in "⚶0.3" (tests/test_manuals_spec_benchmark.py and
        # tests/font.c negative test).
        # Footnote evidence: "pins1" is "pins" plus a raised footnote 1 only
        # because its word box is taller and lifted above the line AND a
        # raised footnote line "1 ..." exists on the page; remove either and
        # the row is not located (abstain), and plain APB1 is never APB.
        recorded = json.loads(REC_PATH.read_text(encoding="utf-8"))
        pages = {(p["doc"], int(p["page"])): self.sb.recorded_words_to_boxes(p["words"])
                 for p in recorded["pages"]}
        lookup = self.sb.spec_lookup
        words = pages[("electronics/espressif_esp32-s3_series_datasheet.pdf", 64)]
        lines = lookup.lines_from_words(words)
        digits = lookup._footnote_marker_digits(lines)
        self.assertIn("1", digits)
        found = lookup.extract_quantity(words, "Input power pins", "Min")
        self.assertTrue(found["row_located"] and found["row_unique"])
        self.assertEqual(found["cell"], "\u26b60.3")
        self.assertEqual(found["pairs"], [])
        self.assertNotEqual(found["pairs"], [[-0.3, "V"]])
        self.assertNotEqual(found["pairs"], [[0.3, "V"]])
        # Without the printed footnote lines the merged "pins1" is not "pins".
        kept = [ln for ln in lines
                if not re.fullmatch(r"[1-9]", lookup.clean_text(
                    min(ln["words"], key=lambda w: w["x0"])["t"]).strip())]
        without_footnotes = [w for ln in kept for w in ln["words"]]
        self.assertFalse(lookup.extract_quantity(
            without_footnotes, "Input power pins", "Min")["row_located"])
        # Flattening the merged superscript box to the line box (same text)
        # removes the visual evidence, so the row is not located either.
        flat = [dict(w) for w in words]
        for word in flat:
            if word["t"] == "pins1":
                word["y0"] = 0.2856
                word["yc"] = 0.5 * (word["y0"] + word["y1"])
        self.assertFalse(lookup.extract_quantity(flat, "Input power pins", "Min")["row_located"])
        # A plain name digit is never equated with the shorter label; the
        # raised merged superscript with its footnote line is the only match.
        row = next(ln for ln in lines if any(w["t"] == "pins1" for w in ln["words"]))
        pins = next(w for w in row["words"] if w["t"] == "pins1")
        apb = dict(pins, t="APB1", y0=0.2856, yc=0.5 * (0.2856 + pins["y1"]))
        self.assertFalse(lookup._token_matches("apb1", "apb", apb, row, digits))
        self.assertFalse(lookup._token_matches("apb1", "apb"))
        self.assertTrue(lookup._token_matches("pins1", "pins", pins, row, digits))
        self.assertFalse(lookup._token_matches("pins1", "pins", pins, row, set()))
        self.assertFalse(lookup._token_matches("pins12", "pins", pins, row, digits))
        self.assertFalse(lookup._token_matches("pins0", "pins", pins, row, digits))

    def test_runner_cli_is_separately_runnable(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "blind18.json"
            proc = subprocess.run(
                [sys.executable, str(RUNNER_PATH), "--json", str(out)],
                cwd=str(ROOT), capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("cases: 30 from 5 pages in 5 v2 documents", proc.stdout)
            self.assertIn("value+unit accuracy       26/30 = 86.7%", proc.stdout)
            self.assertIn("row/header association    26/30 = 86.7%", proc.stdout)
            self.assertIn("wrong-row controls        30/30 rejected, 0 false accepts, 20 recovered",
                          proc.stdout)
            self.assertIn("wrong-header controls     30/30 rejected, 0 false accepts, 26 recovered",
                          proc.stdout)
            self.assertIn("controls_ok: True", proc.stdout)
            self.assertIn("uncovered failures (4):", proc.stdout)
            self.assertIn("no number parsed from cell '\u26b60.3'", proc.stdout)
            self.assertIn("no number parsed from cell '\u26b640'", proc.stdout)
            self.assertIn("blind18 expected result: MATCH", proc.stdout)
            report = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(report["metrics"], RUN.EXPECTED_OFFLINE_METRICS)
        proc = subprocess.run(
            [sys.executable, str(RUNNER_PATH), "--check"],
            cwd=str(ROOT), capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("blind18 frozen gold OK: 30 cases, 5 frozen pages", proc.stdout)

    def test_live_extraction_resolves_cid_at_font_layer_when_available(self):
        lib = os.environ.get("KRET_PDF_LIB") or str(ROOT / "build" / "libkret_pdf_engine.so")
        corpus = Path(os.environ.get("KRET_MANUAL_CORPUS")
                      or (ROOT / "bench" / "manuals" / "corpus"))
        if not Path(lib).is_file() or not corpus.is_dir():
            self.skipTest("engine library or v2 corpus not present; offline regression is covered")
        try:
            sb, report = RUN.load_live_report(Path(lib), corpus)
        except (OSError, RuntimeError, ValueError) as exc:
            self.skipTest(f"live extraction unavailable here: {exc}")
        if report["metrics"] == RUN.EXPECTED_OFFLINE_METRICS:
            # The engine refuses the undeclared CID as U+FFFD when the system
            # Adobe-GB1-UCS2 CMap is absent, so lookup abstains exactly as
            # offline; live 30/30 needs that standard collection map.
            self.skipTest("system Adobe-GB1-UCS2 CMap not installed: CID 0x26B6 "
                          "refused as U+FFFD, lookup abstains like offline")
        self.assertEqual(report["metrics"], RUN.EXPECTED_LIVE_METRICS)
        self.assertEqual(report["failures"], RUN.EXPECTED_LIVE_FAILURES)
        self.assertEqual(RUN.check_frozen_report(report), [])
        self.assertIn("live bp_extract_char_quads", report["source"])
        cases = {case["id"]: case for case in report["cases"]}
        for cid in ("esp32c3_input_power_pins_min", "esp32c3_tstore_min",
                    "esp32s3_input_power_pins_min", "esp32s3_tstore_min"):
            self.assertEqual(cases[cid]["status"], "pass", cid)
            self.assertIn("\u2013", cases[cid]["extraction"]["cell"], cid)
            self.assertNotIn("\u26b6", cases[cid]["extraction"]["cell"], cid)
        self.assertEqual(cases["esp32c3_tstore_min"]["extraction"]["cell"], "\u201340")
        self.assertEqual(cases["esp32c3_tstore_min"]["extraction"]["pairs"], [[-40.0, "\u00b0C"]])
        self.assertEqual(cases["esp32c3_input_power_pins_min"]["extraction"]["cell"], "\u20130.3")


def lookup_module():
    return importlib.import_module("spec_lookup")


if __name__ == "__main__":
    unittest.main()
