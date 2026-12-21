#!/usr/bin/env python3
"""Tests for the user-facing specification cell query CLI.

The CLI is ``bench/manuals/v2/spec_query.py``.  It answers one question on a
real unencrypted PDF page, using only the reusable ``spec_lookup``:

    spec_query.py PDF --page N --row "printed row label" --column "printed header"

Successful reports carry the value, its bound unit, the evidence boxes of the
matched header anchor, row anchor, cell and unit, and the page coordinate
metadata.  Missing anchors/cells/units and ambiguous rows, headers or
multi-quantity cells are refused with a machine-readable ``reason_code`` and
non-zero exit; the CLI never reads ground truth or benchmark fixtures.

This suite covers:

  * pure ``query_page`` on synthetic word geometry: value+unit, unit-column
    and cell-attached unit evidence boxes, coordinate bounds, wrapped label
    evidence, missing row/header, dash-only cell, missing unit, ambiguous row,
    ambiguous table section and multi-quantity cell refusals;
  * CLI argument and I/O errors without needing a library (missing PDF,
    missing library, page < 1, empty anchors, `--json PATH` writing);
  * live queries through ``bp_extract_char_quads`` on independent unencrypted
    manuals (NCP1117, STM32F103, ADS1115, ADXL345 and LM317, the last two not in
    any ground truth), plus live refusals (dash cell, missing row), an
    encrypted PDF refused with ``encrypted_pdf``, a page out of range, and
    subprocess JSON output.  The live class is skipped when the engine library
    or corpus is absent.
"""
from __future__ import annotations

import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
V2 = ROOT / "bench" / "manuals" / "v2"
CORPUS = ROOT / "bench" / "manuals" / "corpus"
SCRIPT = V2 / "spec_query.py"


def _load(name: str):
    spec = importlib.util.spec_from_file_location(name, V2 / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


LOOKUP = _load("spec_lookup")
QUERY = _load("spec_query")
PDF = QUERY.spec_pdf  # same module object the CLI uses


def library_path() -> Path | None:
    env = os.environ.get("KRET_PDF_ENGINE_LIB") or os.environ.get("KRET_PDF_LIB")
    candidates = [Path(env)] if env else []
    candidates += [ROOT / "build" / "libkret_pdf_engine.so",
                   ROOT / "build" / "libkret_pdf_engine.dylib"]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def _phrase(x0: float, y: float, x1: float, text: str, height: float = 0.02) -> list:
    """Word boxes for a phrase, each whitespace-separated word its own box."""
    words = text.split()
    gap = 0.004
    width = (x1 - x0 - gap * (len(words) - 1)) / len(words)
    rows = []
    for i, word in enumerate(words):
        start = x0 + i * (width + gap)
        rows.append([start, y, start + width, y + height, word])
    return rows


HEADERS = (("Parameter", 0.04, 0.15), ("Min", 0.45, 0.50), ("Typ", 0.60, 0.65),
           ("Max", 0.75, 0.80), ("Unit", 0.90, 0.95))


def table(top: float, rows: list, headers=HEADERS, dy: float = 0.06) -> list:
    """Printed rows [word rows] for a simple table with the given data rows."""
    out = []
    for text, x0, x1 in headers:
        out += _phrase(x0, top, x1, text)
    for i, (label, values) in enumerate(rows):
        y = top + dy * (i + 1)
        out += _phrase(0.04, y, 0.30, label)
        for column, text in values.items():
            x0, x1 = [(a, b) for name, a, b in headers if name == column][0]
            out += _phrase(x0, y, x1, text)
    return out


PAGE = {"number": 4, "index": 3, "page_count": 9, "pdf": "synthetic.pdf"}


def ask(rows: list, row: str, column: str, page: dict = PAGE) -> dict:
    words = LOOKUP.recorded_words_to_boxes(rows)
    return QUERY.query_page(words, page, row, column)


GREY = " ".join(["The quick brown fox jumps over the lazy dog near the table."] * 4)


class SyntheticLookupTests(unittest.TestCase):
    def test_ok_returns_value_unit_and_all_evidence_boxes(self):
        report = ask(table(0.15, [("Output voltage", {"Max": "3.3", "Unit": "V"})]),
                    "Output voltage", "Max")
        self.assertEqual(report["status"], "ok")
        self.assertEqual(report["result"]["value"], 3.3)
        self.assertEqual(report["result"]["unit"], "V")
        ev = report["evidence"]
        self.assertIn("normalized top-down", ev["coordinates"])
        self.assertEqual(ev["page"]["number"], 4)
        self.assertEqual(ev["header"]["anchor"], "Max")
        self.assertEqual(ev["header"]["text"], "Max")
        self.assertEqual(ev["row"]["text"], "Output voltage")
        self.assertEqual(ev["cell"]["text"], "3.3")
        self.assertEqual(ev["unit"]["text"], "V")
        self.assertEqual(ev["unit"]["source"], "unit_column")
        # Every box is normalised, non-empty and ordered, and the union box
        # contains its words' boxes.
        for name in ("header", "row", "cell", "unit"):
            item = ev[name]
            box = item["box"]
            self.assertEqual(len(box), 4)
            self.assertTrue(0.0 <= box[0] < box[2] <= 1.0)
            self.assertTrue(0.0 <= box[1] < box[3] <= 1.0)
            for word in item["words"]:
                wb = word["box"]
                self.assertLessEqual(box[0], wb[0] + 1e-9)
                self.assertLessEqual(box[1], wb[1] + 1e-9)
                self.assertGreaterEqual(box[2], wb[2] - 1e-9)
                self.assertGreaterEqual(box[3], wb[3] - 1e-9)
        # The cell box sits under the header anchor's column band (Max column).
        self.assertGreater(ev["cell"]["box"][0], 0.74)
        self.assertLess(ev["cell"]["box"][2], 0.81)
        self.assertAlmostEqual(ev["header"]["box"][0], 0.75, places=2)
        self.assertGreater(ev["cell"]["box"][1], ev["header"]["box"][1])

    def test_cell_attached_unit_evidence_uses_cell_word(self):
        header = (("Parameter", 0.04, 0.15), ("Typ", 0.60, 0.65))
        report = ask(table(0.15, [("Resolution", {"Typ": "10 bits"})], headers=header),
                     "Resolution", "Typ")
        self.assertEqual(report["status"], "ok")
        self.assertEqual(report["result"]["value"], 10.0)
        self.assertEqual(report["result"]["unit"], "bits")
        ev = report["evidence"]["unit"]
        self.assertEqual(ev["source"], "cell")
        self.assertEqual(ev["text"], "bits")
        self.assertTrue(0.60 <= ev["box"][0] < ev["box"][2] <= 0.65)

    def test_wrapped_row_label_evidence_has_both_printed_lines(self):
        rows = []
        for text, x0, x1 in HEADERS:
            rows += _phrase(x0, 0.15, x1, text)
        rows += _phrase(0.04, 0.21, 0.30, "Ambient temperature for 6")
        rows += _phrase(0.04, 0.235, 0.20, "suffix version")
        rows += _phrase(0.75, 0.21, 0.79, "85")
        rows += _phrase(0.90, 0.21, 0.93, "C")
        report = ask(rows, "Ambient temperature for 6 suffix version", "Max")
        self.assertEqual(report["status"], "ok")
        self.assertEqual(report["result"]["value"], 85.0)
        row_ev = report["evidence"]["row"]
        self.assertEqual(len(row_ev["lines"]), 2)
        self.assertEqual(row_ev["lines"][0]["text"], "Ambient temperature for 6")
        self.assertEqual(row_ev["lines"][1]["text"], "suffix version")
        self.assertLess(row_ev["box"][1], row_ev["lines"][1]["box"][1])

    def test_missing_header_and_row_refuse_clearly(self):
        rows = table(0.15, [("Output voltage", {"Max": "3.3", "Unit": "V"})])
        missing_row = ask(rows, "No such parameter", "Max")
        self.assertEqual(missing_row["status"], "refused")
        self.assertEqual(missing_row["reason_code"], "missing_row")
        self.assertIsNone(missing_row["result"])
        self.assertTrue(missing_row["reasons"])
        missing_header = ask(rows, "Output voltage", "Absent")
        self.assertEqual(missing_header["reason_code"], "missing_header")
        # The page evidence block is still present on refusals.
        self.assertEqual(missing_header["evidence"]["page"]["page_count"], 9)

    def test_dash_cell_refuses_as_dash_not_value(self):
        rows = table(0.15, [("Thermal shutdown", {"Max": "-", "Unit": "C"})])
        report = ask(rows, "Thermal shutdown", "Max")
        self.assertEqual(report["status"], "refused")
        self.assertEqual(report["reason_code"], "dash_cell")
        self.assertEqual(report["cell"], "-")
        self.assertEqual(report["evidence"]["cell"]["text"], "-")

    def test_missing_value_and_missing_unit_refuse(self):
        header = (("Parameter", 0.04, 0.15), ("Typ", 0.60, 0.65))
        no_number = ask(table(0.15, [("Resolution", {"Typ": "see note"})], headers=header),
                        "Resolution", "Typ")
        self.assertEqual(no_number["status"], "refused")
        self.assertEqual(no_number["reason_code"], "empty_cell")
        no_unit = ask(table(0.15, [("Resolution", {"Typ": "10"})], headers=header),
                      "Resolution", "Typ")
        self.assertEqual(no_unit["reason_code"], "missing_unit")
        self.assertIsNone(no_unit["result"])
        self.assertIn("no printed", " ".join(no_unit["reasons"]))

    def test_two_matching_rows_are_ambiguous(self):
        rows = table(0.15, [("Output voltage", {"Max": "3.3", "Unit": "V"}),
                            ("Output voltage", {"Max": "5.0", "Unit": "V"})])
        report = ask(rows, "Output voltage", "Max")
        self.assertEqual(report["status"], "refused")
        self.assertEqual(report["reason_code"], "ambiguous_row")
        self.assertIsNone(report["result"])
        self.assertEqual(report["evidence"]["cell"]["text"], "3.3")  # nearest below header

    def test_two_table_sections_with_same_header_and_row_are_ambiguous(self):
        rows = table(0.10, [("Output voltage", {"Max": "3.3", "Unit": "V"})])
        rows += table(0.50, [("Output voltage", {"Max": "5.0", "Unit": "V"})])
        report = ask(rows, "Output voltage", "Max")
        self.assertEqual(report["status"], "refused")
        self.assertEqual(report["reason_code"], "ambiguous_header")
        self.assertIn("2 table sections", " ".join(report["reasons"]))
        # The lookup still reports its lowest-section answer for benchmark use.
        lookup = LOOKUP.extract_quantity(LOOKUP.recorded_words_to_boxes(rows),
                                        "Output voltage", "Max")
        self.assertEqual(lookup["pairs"][0][0], 5.0)
        self.assertEqual(lookup["header_candidates_with_content"], 2)

    def test_duplicate_header_on_one_line_is_ambiguous(self):
        headers = (("Parameter", 0.04, 0.15), ("Max", 0.40, 0.45), ("Max", 0.75, 0.80))
        rows = table(0.15, [("Output voltage", {"Max": "3.3"})], headers=headers)
        report = ask(rows, "Output voltage", "Max")
        self.assertEqual(report["reason_code"], "ambiguous_header")

    def test_cell_with_two_quantities_is_ambiguous_value(self):
        rows = table(0.15, [("Output voltage", {"Max": "0 to 5 V"})])
        report = ask(rows, "Output voltage", "Max")
        self.assertEqual(report["status"], "refused")
        self.assertEqual(report["reason_code"], "ambiguous_value")
        self.assertIsNone(report["result"])
        self.assertEqual(report["candidate_pairs"], [[0.0, None], [5.0, "V"]])
        self.assertEqual(report["evidence"]["cell"]["text"], "0 to 5 V")

    def test_pure_query_has_no_ground_truth_or_benchmark_imports(self):
        source = (V2 / "spec_query.py").read_text(encoding="utf-8")
        code = "\n".join(line for line in source.splitlines()
                         if not line.lstrip().startswith(("#", '"', "'")))
        self.assertNotIn("spec_benchmark", code)
        self.assertNotIn("ground-truth", code)
        self.assertNotIn("spec-spans", code)
        self.assertIn("spec_lookup", code)


class CliOfflineTests(unittest.TestCase):
    def _run(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, str(SCRIPT), *args],
                              text=True, capture_output=True, timeout=60)

    def test_missing_pdf_is_json_error_exit_2(self):
        proc = self._run("/no/such/manual.pdf", "--page", "1", "--row", "X",
                         "--column", "Y", "--json")
        self.assertEqual(proc.returncode, 2)
        report = json.loads(proc.stdout)
        self.assertEqual(report["status"], "error")
        self.assertEqual(report["reason_code"], "pdf_not_found")
        self.assertEqual(report["schema"], QUERY.SCHEMA)

    def test_missing_library_and_bad_page_are_json_errors(self):
        with tempfile.TemporaryDirectory() as tmp:
            pdf = Path(tmp) / "dummy.pdf"
            pdf.write_bytes(b"%PDF-1.4\n%%EOF\n")
            proc = self._run(str(pdf), "--page", "1", "--row", "X", "--column", "Y",
                             "--lib", str(Path(tmp) / "missing.so"), "--json")
            self.assertEqual(proc.returncode, 2)
            self.assertEqual(json.loads(proc.stdout)["reason_code"], "library_not_found")
        proc = self._run("whatever.pdf", "--page", "0", "--row", "X", "--column", "Y", "--json")
        self.assertEqual(proc.returncode, 2)
        self.assertEqual(json.loads(proc.stdout)["reason_code"], "invalid_page")
        proc = self._run("whatever.pdf", "--page", "1", "--row", " ", "--column", "Y", "--json")
        self.assertEqual(json.loads(proc.stdout)["reason_code"], "empty_anchor")

    def test_pdf_flag_and_header_alias_reach_pdf_check(self):
        proc = self._run("--pdf", "/no/such/manual.pdf", "--page", "2", "--row", "X",
                         "--header", "Max", "--json")
        self.assertEqual(proc.returncode, 2)
        report = json.loads(proc.stdout)
        self.assertEqual(report["query"]["column"], "Max")
        self.assertEqual(report["query"]["page"], 2)
        self.assertEqual(report["reason_code"], "pdf_not_found")


def _live_inputs():
    lib = library_path()
    needed = ["electronics/onsemi_ncp1117_datasheet.pdf",
              "electronics/stmicroelectronics_stm32f103c8_datasheet.pdf",
              "electronics/texas-instruments_ads1115_datasheet.pdf",
              "electronics/analog-devices_adxl345_datasheet.pdf",
              "electronics/onsemi_lm317_datasheet.pdf"]
    if lib is None or not all((CORPUS / name).is_file() for name in needed):
        return None, None
    return lib, needed


LIB, L_NEEDED = _live_inputs()


@unittest.skipUnless(LIB is not None, "engine library or live corpus PDFs not present")
class LivePdfQueryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = PDF.load_engine(LIB)

    def _query(self, doc: str, page: int, row: str, column: str):
        return QUERY.query_pdf(self.lib, str(CORPUS / doc), page, row, column)

    def test_independent_live_manuals_return_value_unit_and_boxes(self):
        # The first two are benchmark documents; ADXL345 and LM317 are not in
        # any ground truth and are queried only through the public CLI logic.
        cases = [
            ("electronics/onsemi_ncp1117_datasheet.pdf", 3, "(Iout = 800 mA)", "Max",
             1.2, "V", "merged_unit_cell"),
            ("electronics/stmicroelectronics_stm32f103c8_datasheet.pdf", 38,
             "Ambient temperature for 6 suffix version", "Max", 85.0, "°C", "merged_unit_cell"),
            ("electronics/texas-instruments_ads1115_datasheet.pdf", 5,
             "Input leakage current", "MIN", -10.0, "µA", "unit_column"),
            ("electronics/analog-devices_adxl345_datasheet.pdf", 4,
             "Operating Voltage Range (VS)", "Max", 3.6, "V", "unit_column"),
            ("electronics/onsemi_lm317_datasheet.pdf", 2,
             "Thermal Shutdown (Note 6)", "Typ", 180.0, "°C", "unit_column"),
        ]
        for doc, page, row, column, value, unit, source in cases:
            with self.subTest(doc=doc, row=row, column=column):
                report, code = self._query(doc, page, row, column)
                self.assertEqual(code, 0, report.get("reasons"))
                self.assertEqual(report["status"], "ok")
                result = report["result"]
                self.assertAlmostEqual(result["value"], value)
                self.assertEqual(result["unit"], unit)
                ev = report["evidence"]
                self.assertEqual(ev["page"]["number"], page)
                self.assertGreater(ev["page"]["page_count"], page)
                self.assertEqual(ev["unit"]["source"], source)
                self.assertEqual(ev["unit"]["canonical"], unit)
                for name in ("header", "row", "cell", "unit"):
                    box = ev[name]["box"]
                    self.assertEqual(len(box), 4)
                    self.assertTrue(0.0 <= box[0] < box[2] <= 1.0, (name, box))
                    self.assertTrue(0.0 <= box[1] < box[3] <= 1.0, (name, box))
                    self.assertTrue(ev[name]["words"], name)
                # Cell box lies to the right of the row label and below header.
                self.assertGreater(ev["cell"]["box"][0], ev["row"]["box"][2])
                self.assertGreater(ev["cell"]["box"][1], ev["header"]["box"][3])

    def test_live_refusals_dash_missing_row_and_page_range(self):
        doc = "electronics/onsemi_lm317_datasheet.pdf"
        dash, code = self._query(doc, 2, "Thermal Shutdown (Note 6)", "Max")
        self.assertEqual(code, 1)
        self.assertEqual(dash["reason_code"], "dash_cell")
        self.assertIsNone(dash["result"])
        self.assertEqual(dash["evidence"]["cell"]["text"], "−")
        missing, code = self._query("electronics/onsemi_ncp1117_datasheet.pdf", 3,
                                    "No such parameter", "Max")
        self.assertEqual(code, 1)
        self.assertEqual(missing["reason_code"], "missing_row")
        self.assertEqual(missing["query"]["page"], 3)
        out_of_range, code = self._query(doc, 999, "Thermal Shutdown (Note 6)", "Typ")
        self.assertEqual(code, 2)
        self.assertEqual(out_of_range["reason_code"], "page_out_of_range")
        self.assertGreater(out_of_range["page_count"], 2)

    def test_encrypted_pdf_is_refused_before_extraction(self):
        encrypted = CORPUS / "electronics/microchip_mcp3004_mcp3008_datasheet.pdf"
        if not encrypted.is_file():
            self.skipTest("encrypted corpus PDF not present")
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), str(encrypted), "--page", "3",
             "--row", "Resolution", "--column", "Typ", "--lib", str(LIB), "--json"],
            text=True, capture_output=True, timeout=60)
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        report = json.loads(proc.stdout)
        self.assertEqual(report["status"], "error")
        self.assertEqual(report["reason_code"], "encrypted_pdf")

    def test_cli_subprocess_json_stdout_and_file(self):
        doc = CORPUS / "electronics/analog-devices_adxl345_datasheet.pdf"
        common = [str(doc), "--page", "4", "--row", "Operating Voltage Range (VS)",
                  "--column", "Max", "--lib", str(LIB)]
        proc = subprocess.run([sys.executable, str(SCRIPT), *common, "--json"],
                              text=True, capture_output=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        report = json.loads(proc.stdout)
        self.assertEqual(report["schema"], "bestpdf-spec-query/v1")
        self.assertEqual(report["status"], "ok")
        self.assertEqual(report["result"]["value"], 3.6)
        self.assertEqual(report["result"]["unit"], "V")
        self.assertEqual(report["evidence"]["cell"]["box"], [0.826514, 0.192693, 0.841845, 0.204625])
        self.assertEqual(report["evidence"]["unit"]["text"], "V")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "answer.json"
            proc = subprocess.run([sys.executable, str(SCRIPT), *common, "--json", str(out)],
                                  text=True, capture_output=True, timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            written = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(written["result"], report["result"])
            self.assertEqual(written["evidence"]["header"]["box"],
                             report["evidence"]["header"]["box"])
        # Human text mode exits 0 and names value+unit and boxes.
        proc = subprocess.run([sys.executable, str(SCRIPT), *common],
                              text=True, capture_output=True, timeout=60)
        self.assertEqual(proc.returncode, 0)
        self.assertIn("3.6 V", proc.stdout)
        self.assertIn("cell '3.6' box", proc.stdout)
        self.assertIn("unit 'V' box", proc.stdout)

    def test_cli_subprocess_refusal_is_json_exit_1(self):
        doc = CORPUS / "electronics/onsemi_lm317_datasheet.pdf"
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), str(doc), "--page", "2", "--row",
             "Thermal Shutdown (Note 6)", "--column", "Max", "--lib", str(LIB), "--json"],
            text=True, capture_output=True, timeout=60)
        self.assertEqual(proc.returncode, 1)
        report = json.loads(proc.stdout)
        self.assertEqual(report["status"], "refused")
        self.assertEqual(report["reason_code"], "dash_cell")
        self.assertEqual(report["evidence"]["cell"]["box"], [0.805651, 0.712602, 0.813285, 0.723208])


if __name__ == "__main__":
    unittest.main()
