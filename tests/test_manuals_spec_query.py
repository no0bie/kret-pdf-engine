#!/usr/bin/env python3
"""Tests for the user-facing specification cell query CLI.

The CLI is ``bench/manuals/v2/spec_query.py``.  It answers one question on a
real PDF page, using only the reusable ``spec_lookup``:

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
    missing library, page < 1, empty anchors, `--json PATH` writing), the
    password flags (no value taken, mutually exclusive), the stdin password
    reader (line endings, preserved spaces, NUL rejection) and the
    ``password_unsupported`` error before any prompt;
  * live queries through ``bp_extract_char_quads`` on independent unencrypted
    manuals (NCP1117, STM32F103, ADS1115, ADXL345 and LM317, the last two not in
    any ground truth), plus live refusals (dash cell, missing row), a page out
    of range, and subprocess JSON output.  The live class is skipped when the
    engine library or corpus is absent;
  * encrypted PDFs split by what the documented default open allows: an
    encrypted manual whose user password is empty and whose permissions allow
    copying answers normally without a password option (empty-password
    authorized success, MCP3004/MCP3008); an encrypted PDF that needs a
    non-empty user password is refused with ``encrypted_pdf`` (protected
    denied); and a PDF opened as a user session whose ``/P`` flags withhold
    copying is refused at extraction with ``extraction_failed`` and no result,
    evidence or copied text (no-copy denied, checked on copy-restricted public
    manuals and on the published revision-2 fixture);
  * encrypted PDFs on the project's own ``tests/encryption/`` fixtures when
    the engine exports ``bp_open_file_password``: legacy empty-password opens
    for clear and ``_empty`` fixtures, ``encrypted_pdf`` refusals for the
    ``_user`` fixtures, the same authorized/protected/no-copy split on the
    published revision-2 fixtures (``legacy_r2_fixtures.py``),
    ``--password-stdin`` with the published user passwords only,
    ``--ask-password`` through a pseudo-terminal, wrong-password and
    no-terminal errors, and checks that the secret never reaches argv,
    stdout, stderr or the terminal echo.  Skipped without the fixtures or the
    password entry point.
"""
from __future__ import annotations

import base64
import contextlib
import hashlib
import importlib.util
import io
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
ENCRYPTION_FIXTURES = ROOT / "tests" / "encryption"
WRONG_PASSWORD = b"not-a-password-for-this-fixture"
# Published in tests/encryption/legacy_r2_fixtures.py (docstring) and
# tests/encryption_legacy_r2.py; only this fixed user password is ever
# supplied to the revision-2 fixtures.
R2_USER_PASSWORD = b"r2-user-29"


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

    def test_condition_unique_absent_ambiguous_and_group_boundary(self):
        rows = table(0.15, [("Common mode rejection", {"Min": "80", "Unit": "dB"})])
        rows += _phrase(0.36, 0.245, 0.58, "fCM = 60Hz")
        ok = QUERY.query_page(LOOKUP.recorded_words_to_boxes(rows), PAGE,
                              "Common mode rejection", "Min", condition="fCM = 60Hz")
        self.assertEqual(ok["status"], "ok")
        self.assertEqual(ok["result"]["value"], 80.0)
        self.assertEqual(ok["evidence"]["condition"]["status"], "unique")

        absent = QUERY.query_page(LOOKUP.recorded_words_to_boxes(rows), PAGE,
                                  "Common mode rejection", "Min", condition="fCM = 50Hz")
        self.assertEqual(absent["reason_code"], "missing_condition")
        rows_ambig = rows + _phrase(0.36, 0.270, 0.58, "fCM = 60Hz")
        ambig = QUERY.query_page(LOOKUP.recorded_words_to_boxes(rows_ambig), PAGE,
                                 "Common mode rejection", "Min", condition="fCM = 60Hz")
        self.assertEqual(ambig["reason_code"], "ambiguous_condition")

        # A later parameter label closes the association group.
        rows_boundary = table(0.15, [("Common mode rejection", {"Max": "90", "Unit": "dB"})])
        rows_boundary += _phrase(0.04, 0.27, 0.30, "Next parameter")
        rows_boundary += _phrase(0.36, 0.30, 0.58, "fCM = 60Hz")
        boundary = QUERY.query_page(LOOKUP.recorded_words_to_boxes(rows_boundary), PAGE,
                                    "Common mode rejection", "Max", condition="fCM = 60Hz")
        self.assertEqual(boundary["reason_code"], "missing_condition")

    def test_condition_line_numeric_binding_is_exact(self):
        rows = table(0.15, [("Response", {"Typ": "90", "Unit": "dB"})])
        rows += _phrase(0.36, 0.245, 0.54, "fCM = 60Hz")
        rows += _phrase(0.60, 0.245, 0.65, "120")
        report = QUERY.query_page(LOOKUP.recorded_words_to_boxes(rows), PAGE,
                                  "Response", "Typ", condition="fCM = 60Hz")
        self.assertEqual(report["status"], "ok")
        self.assertEqual(report["result"]["value"], 120.0)
        self.assertEqual(report["evidence"]["cell"]["text"], "120")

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

    def test_password_options_take_no_value_and_are_exclusive(self):
        proc = self._run("whatever.pdf", "--page", "1", "--row", "X", "--column", "Y",
                         "--ask-password", "--password-stdin")
        self.assertEqual(proc.returncode, 2)
        self.assertEqual(proc.stdout, "")
        self.assertIn("not allowed with argument", proc.stderr)
        helped = self._run("--help")
        self.assertEqual(helped.returncode, 0)
        self.assertIn("--ask-password", helped.stdout)
        self.assertIn("--password-stdin", helped.stdout)
        self.assertIn("--condition", helped.stdout)
        # There is deliberately no option that accepts a password value.
        self.assertNotIn("--password ", helped.stdout)
        self.assertNotIn("--password=", helped.stdout)
        for line in helped.stdout.splitlines():
            stripped = line.strip()
            if stripped.startswith("--password"):
                self.assertEqual(stripped.split()[0], "--password-stdin")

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

    def test_ads1115_60hz_exact_value_on_condition_line(self):
        pdf = CORPUS / "electronics/texas-instruments_ads1115_datasheet.pdf"
        report, code = QUERY.query_pdf(self.lib, str(pdf), 5,
                                       "Common-mode rejection ratio", "TYP",
                                       condition="fCM = 60Hz")
        self.assertEqual(code, 0, report.get("reasons"))
        self.assertEqual(report["result"]["value"], 105.0)
        self.assertEqual(report["result"]["unit"], "dB")
        self.assertEqual(report["result"]["cell"], "105")
        self.assertEqual(report["evidence"]["cell"]["text"], "105")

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

    def test_encrypted_empty_password_pdf_opens_by_default(self):
        # Empty-password authorized success, as documented: the default open
        # attempts the empty user password.  This public legacy R2 manual has an
        # empty user password and /P allows copying, so it answers without any
        # password option (it is not a protected PDF to refuse).
        encrypted = CORPUS / "electronics/microchip_mcp3004_mcp3008_datasheet.pdf"
        if not encrypted.is_file():
            self.skipTest("encrypted corpus PDF not present")
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), str(encrypted), "--page", "3",
             "--row", "Resolution", "--column", "Typ", "--lib", str(LIB), "--json"],
            text=True, capture_output=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        report = json.loads(proc.stdout)
        self.assertEqual(report["status"], "ok")
        self.assertEqual(report["result"]["value"], 10.0)
        self.assertEqual(report["result"]["unit"], "bits")
        self.assertEqual(report["result"]["cell"], "10")
        self.assertEqual(report["evidence"]["page"]["page_count"], 40)
        self.assertEqual(report["extraction"]["status"], "complete")
        self.assertEqual(report["extraction"]["flags"], 0)
        self.assertEqual(report["query"], {
            "pdf": str(encrypted), "page": 3, "row": "Resolution", "column": "Typ"})

    def test_copy_restricted_encrypted_pdfs_deny_text_extraction(self):
        # No-copy denied: these public manuals open with the empty user
        # password, but their /P flags clear the copy/extract bit (bit 5 and
        # bit 2 both clear).  The engine withholds the text, so the CLI reports
        # extraction_failed (exit 2) with no result, evidence or copied text
        # instead of bypassing the permission.
        restricted = (
            "equipment/brother-ql-810w-ql-820nwb-users-guide.pdf",  # RC4-128, /P -1340
            "equipment/dji-mavic-3-user-manual.pdf",                 # AES-128, /P -1052
        )
        missing = [name for name in restricted if not (CORPUS / name).is_file()]
        if missing:
            self.skipTest("copy-restricted corpus PDFs not present: " + ", ".join(missing))
        for name in restricted:
            with self.subTest(pdf=name):
                proc = subprocess.run(
                    [sys.executable, str(SCRIPT), str(CORPUS / name), "--page", "1",
                     "--row", "Specifications", "--column", "Value",
                     "--lib", str(LIB), "--json"],
                    text=True, capture_output=True, timeout=60)
                self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
                report = json.loads(proc.stdout)
                self.assertEqual(report["status"], "error")
                self.assertEqual(report["reason_code"], "extraction_failed")
                self.assertNotIn("result", report)
                self.assertNotIn("evidence", report)
                self.assertNotIn("extraction", report)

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


class PasswordInputTests(unittest.TestCase):
    def test_stdin_password_reads_one_line_and_keeps_spaces(self):
        self.assertEqual(QUERY.read_password_stdin(io.BytesIO(b"secret\n")), b"secret")
        self.assertEqual(QUERY.read_password_stdin(io.BytesIO(b"secret\r\n")), b"secret")
        self.assertEqual(QUERY.read_password_stdin(io.BytesIO(b"  pa ss  ")), b"  pa ss  ")
        self.assertEqual(QUERY.read_password_stdin(io.BytesIO(b"first\nsecond\n")), b"first")
        self.assertEqual(QUERY.read_password_stdin(io.BytesIO(b"\n")), b"")
        self.assertEqual(QUERY.read_password_stdin(io.BytesIO(b"")), b"")
        self.assertIsInstance(QUERY.read_password_stdin(io.BytesIO(b"x\n")), bytearray)

    def test_stdin_password_rejects_nul_without_echoing_it(self):
        with self.assertRaises(QUERY.PasswordError) as caught:
            QUERY.read_password_stdin(io.BytesIO(b"abc\x00def\n"))
        message = str(caught.exception)
        self.assertIn("NUL", message)
        self.assertNotIn("abc", message)
        self.assertNotIn("def", message)

    def test_password_mode_without_engine_symbol_fails_before_prompting(self):
        original_loader = QUERY.spec_pdf.load_engine
        original_reader = QUERY.read_password_tty
        prompted = []

        class FakeLib:
            pass

        QUERY.spec_pdf.load_engine = lambda path: FakeLib()
        QUERY.read_password_tty = lambda *a, **k: prompted.append(True) or bytearray(b"x")
        try:
            with tempfile.TemporaryDirectory() as tmp:
                pdf = Path(tmp) / "dummy.pdf"
                pdf.write_bytes(b"%PDF-1.4\n%%EOF\n")
                lib = Path(tmp) / "legacy.so"
                lib.write_bytes(b"not a shared library")
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    code = QUERY.main([str(pdf), "--page", "1", "--row", "X", "--column", "Y",
                                       "--lib", str(lib), "--ask-password", "--json"])
            report = json.loads(out.getvalue())
            self.assertEqual(code, 2)
            self.assertEqual(report["status"], "error")
            self.assertEqual(report["reason_code"], "password_unsupported")
            self.assertEqual(prompted, [])
        finally:
            QUERY.spec_pdf.load_engine = original_loader
            QUERY.read_password_tty = original_reader


def _password_inputs():
    manifest = ENCRYPTION_FIXTURES / "manifest.json"
    lib = library_path()
    if lib is None or not manifest.is_file():
        return None, None, None
    try:
        fixtures = json.loads(manifest.read_text(encoding="utf-8")).get("fixtures")
    except (OSError, ValueError):
        return None, None, None
    if not isinstance(fixtures, dict):
        return None, None, None
    return lib, ENCRYPTION_FIXTURES, fixtures


PW_LIB, PW_FIXTURES, PW_FIXTURES_INFO = _password_inputs()


@unittest.skipUnless(PW_LIB is not None, "encrypted fixtures or engine library not present")
class EncryptedPdfCliTests(unittest.TestCase):
    """CLI password modes on the project's published encrypted fixtures."""

    @classmethod
    def setUpClass(cls):
        cls.lib = PDF.load_engine(PW_LIB)
        if not PDF.password_open_available(cls.lib):
            raise unittest.SkipTest("engine library does not export bp_open_file_password")
        cls.user_passwords = {
            name: (info.get("user_password") or "").encode("utf-8")
            for name, info in PW_FIXTURES_INFO.items()
        }

    def _cmd(self, name, *extra):
        return [sys.executable, str(SCRIPT), str(PW_FIXTURES / name),
                "--page", "1", "--row", "Quarterly report ENC25", "--column", "alpha",
                "--lib", str(PW_LIB), *extra]

    def _run(self, name, *extra, input_bytes=None):
        return subprocess.run(self._cmd(name, *extra), input=input_bytes,
                              capture_output=True, timeout=60)

    def _report(self, proc):
        return json.loads(proc.stdout.decode("utf-8"))

    def _assert_secret_absent(self, secret, *blobs):
        if not secret:
            return
        for blob in blobs:
            self.assertNotIn(secret, blob)

    def _assert_opened(self, report):
        self.assertIn(report["status"], ("ok", "refused"), report.get("reasons"))
        self.assertEqual(report["evidence"]["page"]["page_count"], 2)
        self.assertEqual(report["extraction"]["status"], "complete")
        self.assertEqual(report["extraction"]["flags"], 0)

    def test_default_open_accepts_clear_and_empty_password_fixtures(self):
        # Empty-password authorized success: the unencrypted control and the
        # encrypted fixtures whose user password is empty open and extract
        # normally with the default open, without any password option.
        for name in ("clear.pdf", "rc4_128_empty.pdf", "aes_128_empty.pdf"):
            with self.subTest(name=name):
                proc = self._run(name, "--json")
                self.assertIn(proc.returncode, (0, 1), proc.stdout + proc.stderr)
                self._assert_opened(self._report(proc))

    def test_default_open_refuses_user_password_fixtures(self):
        # Protected denied: a non-empty user password cannot be tried by the
        # default open, so these are refused with encrypted_pdf (exit 2) and a
        # reason pointing at both password options, without echoing a secret.
        for name in ("rc4_128_user.pdf", "aes_128_user.pdf"):
            with self.subTest(name=name):
                secret = self.user_passwords[name]
                proc = self._run(name, "--json")
                self.assertEqual(proc.returncode, 2)
                report = self._report(proc)
                self.assertEqual(report["status"], "error")
                self.assertEqual(report["reason_code"], "encrypted_pdf")
                hint = " ".join(report["reasons"])
                self.assertIn("--ask-password", hint)
                self.assertIn("--password-stdin", hint)
                self._assert_secret_absent(secret, proc.stdout, proc.stderr)

    def test_password_stdin_opens_user_fixtures_without_logging_the_secret(self):
        endings = {"rc4_128_user.pdf": b"\n", "aes_128_user.pdf": b"\r\n"}
        for name in ("rc4_128_user.pdf", "aes_128_user.pdf"):
            secret = self.user_passwords[name]
            self.assertTrue(secret, "manifest has no published user password for " + name)
            with self.subTest(name=name):
                cmd = self._cmd(name, "--password-stdin", "--json")
                text_secret = secret.decode("utf-8")
                for part in cmd:
                    self.assertNotIn(text_secret, part)
                proc = subprocess.run(cmd, input=secret + endings[name],
                                      capture_output=True, timeout=60)
                self.assertIn(proc.returncode, (0, 1), proc.stdout + proc.stderr)
                report = self._report(proc)
                self._assert_opened(report)
                self.assertNotIn("password", report["query"])
                self._assert_secret_absent(secret, proc.stdout, proc.stderr)

    def test_password_stdin_empty_line_means_empty_password(self):
        for name in ("rc4_128_empty.pdf", "aes_128_empty.pdf"):
            with self.subTest(name=name):
                proc = self._run(name, "--password-stdin", "--json", input_bytes=b"\n")
                self.assertIn(proc.returncode, (0, 1), proc.stdout + proc.stderr)
                self._assert_opened(self._report(proc))

    def test_password_stdin_wrong_password_is_error_without_echo(self):
        for name in ("rc4_128_user.pdf", "aes_128_user.pdf"):
            with self.subTest(name=name):
                proc = self._run(name, "--password-stdin", "--json",
                                 input_bytes=WRONG_PASSWORD + b"\n")
                self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
                report = self._report(proc)
                self.assertEqual(report["status"], "error")
                self.assertEqual(report["reason_code"], "pdf_open_failed")
                self.assertIn("password", " ".join(report["reasons"]).lower())
                self._assert_secret_absent(WRONG_PASSWORD, proc.stdout, proc.stderr)
                self._assert_secret_absent(self.user_passwords[name], proc.stdout, proc.stderr)

    def test_password_stdin_refuses_a_terminal(self):
        import pty
        master, slave = pty.openpty()
        try:
            proc = subprocess.run(
                self._cmd("aes_128_user.pdf", "--password-stdin", "--json"),
                stdin=slave, capture_output=True, timeout=60)
        finally:
            os.close(slave)
            os.close(master)
        self.assertEqual(proc.returncode, 2)
        self.assertEqual(proc.stderr, b"")
        report = self._report(proc)
        self.assertEqual(report["reason_code"], "password_input_failed")
        self.assertIn("--ask-password", " ".join(report["reasons"]))

    def _run_ask_password(self, name, secret):
        import fcntl
        import pty
        import select
        import termios
        import time
        master, slave = pty.openpty()

        def attach_controlling_terminal():
            os.setsid()
            fcntl.ioctl(0, termios.TIOCSCTTY, 0)

        proc = subprocess.Popen(
            self._cmd(name, "--ask-password", "--json"), stdin=slave,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            preexec_fn=attach_controlling_terminal, close_fds=True)
        os.close(slave)
        tty = bytearray()
        sent = False
        deadline = time.monotonic() + 60
        try:
            while time.monotonic() < deadline:
                ready, _, _ = select.select([master], [], [], 0.1)
                if ready:
                    try:
                        chunk = os.read(master, 4096)
                    except OSError:
                        chunk = b""
                    if chunk:
                        tty.extend(chunk)
                        if not sent and b"password" in bytes(tty).lower():
                            os.write(master, secret + b"\n")
                            sent = True
                        continue
                if proc.poll() is not None:
                    break
            if proc.poll() is None:
                proc.kill()
            stdout, stderr = proc.communicate(timeout=30)
        finally:
            os.close(master)
        return proc.returncode, bytes(tty), stdout, stderr

    def test_ask_password_pty_opens_fixtures_without_echo(self):
        for name in ("rc4_128_user.pdf", "aes_128_user.pdf"):
            secret = self.user_passwords[name]
            self.assertTrue(secret, "manifest has no published user password for " + name)
            with self.subTest(name=name):
                code, tty, stdout, stderr = self._run_ask_password(name, secret)
                self.assertIn(code, (0, 1), stdout + stderr)
                self.assertEqual(tty.count(b"PDF password"), 1)
                self.assertNotIn(secret, tty)
                self.assertEqual(stderr, b"")
                report = json.loads(stdout.decode("utf-8"))
                self.assertEqual(report["schema"], QUERY.SCHEMA)
                self._assert_opened(report)
                self._assert_secret_absent(secret, stdout, stderr)

    def test_ask_password_pty_wrong_password_is_not_echoed(self):
        name = "aes_128_user.pdf"
        secret = self.user_passwords[name]
        self.assertTrue(secret)
        code, tty, stdout, stderr = self._run_ask_password(name, WRONG_PASSWORD)
        self.assertEqual(code, 2, stdout + stderr)
        report = json.loads(stdout.decode("utf-8"))
        self.assertEqual(report["status"], "error")
        self.assertEqual(report["reason_code"], "pdf_open_failed")
        self.assertIn("password", " ".join(report["reasons"]).lower())
        self.assertNotIn(WRONG_PASSWORD, tty)
        self._assert_secret_absent(WRONG_PASSWORD, stdout, stderr)
        self._assert_secret_absent(secret, tty, stdout, stderr)

    def test_ask_password_without_a_terminal_fails_without_reading_stdin(self):
        proc = subprocess.run(
            self._cmd("aes_128_user.pdf", "--ask-password", "--json"),
            stdin=subprocess.DEVNULL, capture_output=True, timeout=60,
            start_new_session=True)
        self.assertEqual(proc.returncode, 2)
        self.assertEqual(proc.stderr, b"")
        report = self._report(proc)
        self.assertEqual(report["status"], "error")
        self.assertEqual(report["reason_code"], "password_input_failed")
        self.assertIn("--password-stdin", " ".join(report["reasons"]))


def _r2_inputs():
    """Decode the project's published revision-2 fixtures, or (None, None).

    The fixtures are embedded as base64 in tests/encryption/legacy_r2_fixtures.py
    and protected by their published SHA-256 digests.  They are the same
    fixtures tests/encryption_legacy_r2.py uses; no third-party module and no
    password other than the published empty and user passwords is involved.
    """
    helper = ENCRYPTION_FIXTURES / "legacy_r2_fixtures.py"
    lib = library_path()
    if lib is None or not helper.is_file():
        return None, None
    spec = importlib.util.spec_from_file_location("legacy_r2_fixtures", helper)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    fixtures = {}
    for name, encoded in module.FIXTURE_B64.items():
        data = base64.b64decode(encoded, validate=True)
        if hashlib.sha256(data).hexdigest() != module.FIXTURE_SHA256[name]:
            raise AssertionError(f"published R2 fixture {name} does not match its digest")
        fixtures[name] = data
    return lib, fixtures


R2_LIB, R2_BYTES = _r2_inputs()


@unittest.skipUnless(R2_LIB is not None,
                     "published R2 fixtures or engine library not present")
class LegacyR2EncryptedPdfCliTests(unittest.TestCase):
    """CLI on the published revision-2 (/V 1 /R 2) encrypted fixtures.

    Splits the default-open cases by what the documentation promises: an
    empty user password opens and extracts when /P allows copying (authorized
    success), a non-empty user password is refused with ``encrypted_pdf``
    (protected denied), and a user session whose /P withholds copying is
    denied extraction with no text (no-copy denied).  Only the published
    passwords are used; the CLI never guesses or recovers a password.
    """

    @classmethod
    def setUpClass(cls):
        cls.lib = PDF.load_engine(R2_LIB)
        if not PDF.password_open_available(cls.lib):
            raise unittest.SkipTest("engine library does not export bp_open_file_password")
        cls.tmp = tempfile.TemporaryDirectory(prefix="spec-query-r2-")
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.dir = Path(cls.tmp.name)
        for name, data in R2_BYTES.items():
            (cls.dir / name).write_bytes(data)

    def _run(self, name, *extra, input_bytes=None):
        cmd = [sys.executable, str(SCRIPT), str(self.dir / name),
               "--page", "1", "--row", "Legacy R2 page", "--column", "No such column",
               "--lib", str(R2_LIB), "--json", *extra]
        proc = subprocess.run(cmd, input=input_bytes, capture_output=True, timeout=60)
        return proc, json.loads(proc.stdout.decode("utf-8"))

    def _assert_opened(self, report):
        # These fixtures print one line, so the lookup runs and refuses with
        # missing_header: proof that open and extraction both succeeded.
        self.assertEqual(report["status"], "refused")
        self.assertEqual(report["reason_code"], "missing_header")
        self.assertEqual(report["evidence"]["page"]["page_count"], 2)
        self.assertEqual(report["extraction"]["status"], "complete")
        self.assertEqual(report["extraction"]["flags"], 0)

    def test_empty_password_fixtures_open_by_default(self):
        # Empty-password authorized success on revision 2: both fixtures whose
        # user password is empty (owner password empty or set) open and extract
        # with the default open, whose empty-password session /P allows copying.
        for name in ("r2_empty_empty.pdf", "r2_empty_owner.pdf"):
            with self.subTest(name=name):
                proc, report = self._run(name)
                self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
                self._assert_opened(report)

    def test_protected_fixture_is_refused_by_default(self):
        # Protected denied: r2_user.pdf needs a non-empty user password, so the
        # default open (empty password only) is refused with encrypted_pdf
        # before extraction and points at both password options.
        proc, report = self._run("r2_user.pdf")
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertEqual(report["status"], "error")
        self.assertEqual(report["reason_code"], "encrypted_pdf")
        hint = " ".join(report["reasons"])
        self.assertIn("--ask-password", hint)
        self.assertIn("--password-stdin", hint)
        self.assertNotIn("result", report)
        self.assertNotIn(R2_USER_PASSWORD, proc.stdout)
        self.assertNotIn(R2_USER_PASSWORD, proc.stderr)

    def test_copy_restricted_fixture_denies_extraction_to_its_user(self):
        # No-copy denied: the published user password opens r2_user_copy_no.pdf
        # (authorized user session), but /P clears the copy/extract bit, so the
        # engine withholds the page text and the CLI returns extraction_failed
        # with no result, evidence or copied text.  Without that check the same
        # lookup would have run and refused with missing_header.
        proc, report = self._run("r2_user_copy_no.pdf", "--password-stdin",
                                 input_bytes=R2_USER_PASSWORD + b"\n")
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertEqual(report["status"], "error")
        self.assertEqual(report["reason_code"], "extraction_failed")
        self.assertNotIn("result", report)
        self.assertNotIn("evidence", report)
        self.assertNotIn(b"ALPHA-2741", proc.stdout)
        self.assertNotIn(R2_USER_PASSWORD, proc.stdout)
        self.assertNotIn(R2_USER_PASSWORD, proc.stderr)


if __name__ == "__main__":
    unittest.main()
