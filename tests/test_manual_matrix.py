#!/usr/bin/env python3
"""Regression tests for tests/manual_matrix.py harness accounting.

Covers:
  * both Arena unittest suites (test_arena_local.py, test_arena_provision.py)
    are invoked without a shared-library positional argument, while ordinary
    feature scripts still receive it;
  * manual_real encrypted cases are classified by pdfinfo: RC4/AES cases the
    engine now decrypts (supported-encrypted) are required and their PASS is a
    real success; unsupported-encrypted and unknown cases are never counted as
    successes;
  * KNOWN_ENCRYPTED_ONLY_EXCLUSIONS is empty (the Hioki/Lumix entries are
    obsolete), so no manual_real.py failure is accepted by the gate; every
    other failure mode also stays a failure;
  * every static link line includes the unconditional OpenSSL -lcrypto.
"""
from __future__ import annotations

import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
TESTS = ROOT / "tests"

OBSOLETE_ENCRYPTED_CASES = ("cropbox_lumix_cautions_p10", "cropbox_hioki_options_p10")


def load_matrix():
    spec = importlib.util.spec_from_file_location("manual_matrix_for_tests", TESTS / "manual_matrix.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def load_manual_real():
    spec = importlib.util.spec_from_file_location("manual_real_for_matrix_tests",
                                                  TESTS / "manual_real.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


mm = load_matrix()


def make_case(name, status="PASS", classification="unencrypted", encrypted=False, *,
              errors=None, encryption=None):
    if encryption is None:
        encryption = "yes (RC4)" if encrypted is True else ("no" if encrypted is False else None)
    return {
        "name": name,
        "status": status,
        "errors": errors or [],
        "kind": "cropbox",
        "pdf": f"technical/{name}.pdf",
        "found_in_manual_real_cases": True,
        "encrypted": encrypted,
        "encryption": encryption,
        "pdf_exists": True,
        "classification": classification,
    }


def make_manual_real_record(cases, *, rc=1, ok=False, status="FAIL", timed_out=False,
                            traceback=False, seen=None, total=None, duplicates=None):
    summary = {
        "cases_seen": len(cases) if seen is None else seen,
        "cases_total_in_manual_real": len(cases) if total is None else total,
        "supported-encrypted": {"passed": 0, "failed": 0, "names": []},
        "unsupported-encrypted": {"passed": 0, "failed": 0, "names": []},
        "unencrypted": {"passed": 0, "failed": 0, "names": []},
        "unknown": {"passed": 0, "failed": 0, "names": []},
    }
    for c in cases:
        cls = c["classification"]
        failed = c["status"] != "PASS"
        summary[cls]["passed" if not failed else "failed"] += 1
        summary[cls]["names"].append(c["name"])
    for cls, key in (("supported-encrypted", "failed_supported_encrypted_cases"),
                     ("unsupported-encrypted", "failed_unsupported_encrypted_cases"),
                     ("unencrypted", "failed_unencrypted_cases"),
                     ("unknown", "failed_unknown_cases")):
        summary[key] = [
            c["name"] for c in cases
            if c["status"] != "PASS" and c["classification"] == cls
        ]
    summary["duplicate_cases"] = list(duplicates or [])
    enc = {
        "source": "pdfinfo-metadata+manual_real-cases",
        "cases": cases,
        "summary": summary,
    }
    tr = {
        "test": "manual_real.py",
        "config": "make-all-on",
        "required": True,
        "ok": ok,
        "status": status,
        "returncode": rc,
        "timed_out": timed_out,
        "traceback": traceback,
        "encryption": enc,
    }
    tr["known_encrypted_only_exclusions"] = mm.known_encrypted_only_exclusion_accounting(tr)
    return tr


class TestArenaSuiteInvocation(unittest.TestCase):
    def test_both_arena_suites_are_discovered_as_scripts(self):
        scripts, _c_tests, _ignored = mm.discover_feature_tests(TESTS)
        names = {p.name for p in scripts}
        self.assertEqual(mm.ARENA_UNITTEST_SUITES, {"test_arena_local.py", "test_arena_provision.py"})
        for suite in sorted(mm.ARENA_UNITTEST_SUITES):
            self.assertIn(suite, names)
            self.assertTrue((TESTS / suite).is_file(), suite)

    def test_arena_suites_invoked_without_lib_argument(self):
        cfg = {"config": "make-all-on", "mode": "on"}
        with tempfile.TemporaryDirectory() as d:
            scratch = Path(d)
            shared = scratch / "libkret_pdf_engine.so"
            for suite in sorted(mm.ARENA_UNITTEST_SUITES):
                with self.subTest(suite=suite):
                    fake = {"cmd": [], "rc": 0, "stdout": "OK\n", "stderr": "",
                            "duration_s": 0.01, "timed_out": False, "log": None}
                    with patch.object(mm, "run_cmd", return_value=fake) as run:
                        tr = mm.run_script_test(
                            TESTS / suite, cfg, shared, scratch=scratch, font_path=None,
                            required=True, corpus_version="v2",
                        )
                    cmd = run.call_args.args[0]
                    self.assertEqual(cmd, [sys.executable, str(TESTS / suite)])
                    self.assertNotIn(str(shared), cmd)
                    self.assertEqual(run.call_args.kwargs["env"]["KRET_PDF_LIB"], str(shared))
                    self.assertFalse(tr["lib_arg_passed"])
                    self.assertEqual(tr["invocation"], "arena-unittest-suite-no-lib-arg")
                    self.assertTrue(tr["ok"])

    def test_plain_unittest_suites_get_no_lib_argument(self):
        # test_manuals_selection_ground_truth.py is a unittest module, not a
        # shared-library script: a positional .so path makes unittest look it
        # up as a test attribute and abort.  Invoke it properly, with
        # KRET_PDF_LIB exported, and likewise any future plain unittest suite.
        cfg = {"config": "make-all-on", "mode": "on"}
        with tempfile.TemporaryDirectory() as d:
            scratch = Path(d)
            shared = scratch / "libkret_pdf_engine.so"
            for suite in ("test_manuals_selection_ground_truth.py",):
                script = TESTS / suite
                self.assertTrue(script.is_file(), suite)
                self.assertTrue(mm.is_unittest_suite(script), suite)
                fake = {"cmd": [], "rc": 0, "stdout": "OK\n", "stderr": "",
                        "duration_s": 0.01, "timed_out": False, "log": None}
                with patch.object(mm, "run_cmd", return_value=fake) as run:
                    tr = mm.run_script_test(
                        script, cfg, shared, scratch=scratch, font_path=None,
                        required=True, corpus_version="v2",
                    )
                cmd = run.call_args.args[0]
                self.assertEqual(cmd, [sys.executable, str(script)])
                self.assertNotIn(str(shared), cmd)
                self.assertEqual(run.call_args.kwargs["env"]["KRET_PDF_LIB"], str(shared))
                self.assertFalse(tr["lib_arg_passed"])
                self.assertEqual(tr["invocation"], "unittest-suite-no-lib-arg")
                self.assertTrue(tr["ok"])
        # Ordinary feature scripts are still invoked with the shared library.
        for name in ("manual_real.py", "layout.py", "vertical_render.py", "embedded_cff.py"):
            self.assertFalse(mm.is_unittest_suite(TESTS / name), name)
        self.assertTrue(mm.is_unittest_suite(TESTS / "test_manual_matrix.py"))

    def test_ordinary_script_still_receives_lib_and_corpus_version(self):
        cfg = {"config": "make-all-on", "mode": "on"}
        with tempfile.TemporaryDirectory() as d:
            scratch = Path(d)
            shared = scratch / "libkret_pdf_engine.so"
            fake = {"cmd": [], "rc": 0, "stdout": "OK\n", "stderr": "",
                    "duration_s": 0.01, "timed_out": False, "log": None}
            with patch.object(mm, "run_cmd", return_value=fake) as run:
                tr = mm.run_script_test(
                    TESTS / "manual_real.py", cfg, shared, scratch=scratch,
                    font_path=None, required=True, corpus_version="v2",
                )
            cmd = run.call_args.args[0]
            self.assertEqual(cmd, [sys.executable, str(TESTS / "manual_real.py"),
                                   str(shared), "--corpus-version", "v2"])
            self.assertTrue(tr["lib_arg_passed"])
            self.assertEqual(tr["invocation"], "shared-library-script")


class TestEncryptionClassification(unittest.TestCase):
    """classification of manual_real cases from pdfinfo Encrypted: values."""

    CASES = {
        "cropbox_lumix_cautions_p10": {"kind": "cropbox", "rel": "equipment/lumix.pdf",
                                       "pdf": "equipment/lumix.pdf", "note": None},
        "cropbox_hioki_options_p10": {"kind": "cropbox", "rel": "equipment/hioki.pdf",
                                      "pdf": "equipment/hioki.pdf", "note": None},
        "cropbox_aes256_p10": {"kind": "cropbox", "rel": "equipment/aes256.pdf",
                               "pdf": "equipment/aes256.pdf", "note": None},
        "cropbox_locked_p10": {"kind": "cropbox", "rel": "equipment/locked.pdf",
                               "pdf": "equipment/locked.pdf", "note": None},
        "hist_1865_bourne_p15": {"kind": "hist", "rel": "technical/bourne.pdf",
                                 "pdf": "technical/bourne.pdf", "note": None},
        "hist_1908_schon_p60": {"kind": "hist", "rel": "technical/schon.pdf",
                                "pdf": "technical/schon.pdf", "note": None},
    }
    PROBES = {
        "equipment/lumix.pdf": ("yes (print:yes copy:no change:no addNotes:no algorithm:RC4)", True, None),
        "equipment/hioki.pdf": ("yes (print:yes copy:yes change:no addNotes:no algorithm:AES)", True, None),
        "equipment/aes256.pdf": ("yes (print:yes copy:yes change:yes addNotes:yes algorithm:AES-256)", True, None),
        "equipment/locked.pdf": ("yes (print:yes copy:no change:no addNotes:no algorithm:AES)", True,
                                 "Command Line Error: Incorrect password"),
        "technical/bourne.pdf": ("no", False, None),
        "technical/schon.pdf": (None, None, "pdfinfo: not found or missing local PDF"),
    }

    def run_classify(self, stdout):
        def fake_probe(pdf):
            encryption, encrypted, error = self.PROBES[pdf]
            return {"exists": error is None, "encrypted": encrypted, "encryption": encryption,
                    "pages": 10, "error": error}
        with patch.object(mm, "manual_real_case_table", return_value=(self.CASES, None)), \
                patch.object(mm, "probe_pdfinfo_encryption", side_effect=fake_probe):
            return mm.classify_manual_real_encryption(stdout, "", TESTS)

    def test_classification_matches_engine_support(self):
        stdout = "\n".join([
            "[PASS] cropbox_lumix_cautions_p10 cropbox page=10",
            "[FAIL] cropbox_hioki_options_p10 cropbox page=10",
            "error: mae too high",
            "[PASS] cropbox_aes256_p10 cropbox page=10",
            "[PASS] cropbox_locked_p10 cropbox page=10",
            "[PASS] hist_1865_bourne_p15 hist page=15",
            "[FAIL] hist_1908_schon_p60 hist page=60",
        ])
        cls = self.run_classify(stdout)
        by_name = {c["name"]: c for c in cls["cases"]}
        self.assertEqual(by_name["cropbox_lumix_cautions_p10"]["classification"], "supported-encrypted")
        self.assertEqual(by_name["cropbox_hioki_options_p10"]["classification"], "supported-encrypted")
        self.assertEqual(by_name["cropbox_aes256_p10"]["classification"], "unsupported-encrypted")
        self.assertEqual(by_name["cropbox_locked_p10"]["classification"], "unsupported-encrypted")
        self.assertEqual(by_name["hist_1865_bourne_p15"]["classification"], "unencrypted")
        self.assertEqual(by_name["hist_1908_schon_p60"]["classification"], "unknown")
        s = cls["summary"]
        self.assertEqual(s["supported-encrypted"]["passed"], 1)
        self.assertEqual(s["supported-encrypted"]["failed"], 1)
        self.assertEqual(s["failed_supported_encrypted_cases"], ["cropbox_hioki_options_p10"])
        self.assertEqual(s["unsupported-encrypted"]["passed"], 2)
        self.assertEqual(s["failed_unsupported_encrypted_cases"], [])
        self.assertEqual(s["failed_unencrypted_cases"], [])
        self.assertEqual(s["failed_unknown_cases"], ["hist_1908_schon_p60"])


class TestKnownEncryptedOnlyExclusions(unittest.TestCase):
    def test_obsolete_encrypted_exclusions_are_gone_and_cases_still_required(self):
        self.assertEqual(mm.KNOWN_ENCRYPTED_ONLY_EXCLUSIONS, {})
        mod = load_manual_real()
        case_names = {c["name"] for c in mod.CASES}
        for name in OBSOLETE_ENCRYPTED_CASES:
            self.assertIn(name, case_names, name)
        self.assertFalse(set(OBSOLETE_ENCRYPTED_CASES) & set(mm.KNOWN_ENCRYPTED_ONLY_EXCLUSIONS))

    def test_supported_encrypted_pass_is_a_real_success(self):
        cases = [
            make_case("cropbox_lumix_cautions_p10", "PASS", "supported-encrypted", True,
                      encryption="yes (print:yes copy:no change:no addNotes:no algorithm:RC4)"),
            make_case("cropbox_hioki_options_p10", "PASS", "supported-encrypted", True,
                      encryption="yes (print:yes copy:yes change:no addNotes:no algorithm:AES)"),
            make_case("hist_1865_bourne_p15", "PASS", "unencrypted", False),
        ]
        tr = make_manual_real_record(cases, rc=0, ok=True, status="PASS")
        self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
        self.assertTrue(mm.feature_run_accepted(tr))
        ub = mm.build_unencrypted_breakdown([tr])
        self.assertEqual(ub["cases"]["supported_encrypted"], {"passed": 2, "failed": 0})
        self.assertEqual(ub["cases"]["unencrypted"], {"passed": 1, "failed": 0})
        self.assertEqual(ub["encrypted_counted_as_successes"], 2)
        self.assertEqual(ub["unencrypted_counted_as_successes"], 1)
        self.assertEqual(ub["counted_as_successes"], 3)
        self.assertEqual(sorted(ub["distinct"]["supported_encrypted_cases_passed_in_every_run"]),
                         sorted(OBSOLETE_ENCRYPTED_CASES))
        self.assertEqual(ub["distinct"]["supported_encrypted_cases_failed_in_any_run"], [])
        summary = mm.build_manual_real_case_summary([tr], ub, "v2")
        self.assertEqual(summary["total"], {"passed": 3, "failed": 0, "runs": 1})
        self.assertEqual(summary["supported_encrypted"], {
            "passed": 2, "failed": 0, "distinct_passed_in_every_run": 2, "distinct_total": 2,
        })
        self.assertEqual(summary["unencrypted"]["passed"], 1)

    def test_failing_supported_encrypted_cases_are_not_excluded(self):
        cases = [
            make_case("cropbox_lumix_cautions_p10", "FAIL", "supported-encrypted", True, errors=["error: mae 30 exceeds limit"]),
            make_case("cropbox_hioki_options_p10", "FAIL", "supported-encrypted", True),
            make_case("hist_1865_bourne_p15", "PASS", "unencrypted", False),
        ]
        tr = make_manual_real_record(cases, rc=1, ok=False)
        acct = tr["known_encrypted_only_exclusions"]
        self.assertFalse(acct["applied"], acct)
        self.assertEqual(sorted(acct["unexpected_failed_cases"]), sorted(OBSOLETE_ENCRYPTED_CASES))
        self.assertFalse(mm.feature_run_accepted(tr))
        self.assertEqual(tr["status"], "FAIL")
        self.assertEqual(tr["returncode"], 1)
        self.assertTrue(all(c["status"] == "FAIL" for c in tr["encryption"]["cases"][:2]))
        ub = mm.build_unencrypted_breakdown([tr])
        self.assertEqual(ub["cases"]["supported_encrypted"], {"passed": 0, "failed": 2})
        self.assertEqual(ub["encrypted_counted_as_successes"], 0)
        self.assertEqual(ub["counted_as_successes"], 1)
        self.assertEqual(sorted(ub["distinct"]["supported_encrypted_cases_failed_in_any_run"]),
                         sorted(OBSOLETE_ENCRYPTED_CASES))

    def test_no_failure_is_excluded_with_empty_allowlist(self):
        variants = [
            [make_case("cropbox_lumix_cautions_p10", "FAIL", "unsupported-encrypted", True)],
            [make_case("cropbox_new_case_p1", "FAIL", "unsupported-encrypted", True)],
            [make_case("hist_1865_bourne_p15", "FAIL", "unencrypted", False)],
            [make_case("hist_1908_schon_p60", "FAIL", "unknown", None)],
            [make_case("cropbox_hioki_options_p10", "FAIL", "supported-encrypted", True)],
        ]
        for cases in variants:
            with self.subTest(cases=[c["name"] for c in cases]):
                tr = make_manual_real_record(cases)
                self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
                self.assertFalse(mm.feature_run_accepted(tr))

    def test_unencrypted_supported_and_unknown_failures_stay_required(self):
        cases = [
            make_case("cropbox_lumix_cautions_p10", "FAIL", "supported-encrypted", True),
            make_case("hist_1865_bourne_p15", "FAIL", "unencrypted", False),
            make_case("hist_1908_schon_p60", "FAIL", "unknown", None),
        ]
        tr = make_manual_real_record(cases)
        self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
        self.assertFalse(mm.feature_run_accepted(tr))
        self.assertEqual(set(tr["known_encrypted_only_exclusions"]["unexpected_failed_cases"]),
                         {"cropbox_lumix_cautions_p10", "hist_1865_bourne_p15", "hist_1908_schon_p60"})

    def test_preflight_rc2_and_crash_are_never_excluded(self):
        cases = [make_case("cropbox_lumix_cautions_p10", "FAIL", "unsupported-encrypted", True)]
        for rc in (2, 3, -999):
            with self.subTest(rc=rc):
                tr = make_manual_real_record(cases, rc=rc)
                self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
                self.assertFalse(mm.feature_run_accepted(tr))
        tr = make_manual_real_record(cases, rc=1, traceback=True)
        self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
        self.assertFalse(mm.feature_run_accepted(tr))

    def test_truncated_duplicate_or_inconsistent_report_is_never_excluded(self):
        cases = [make_case("cropbox_lumix_cautions_p10", "FAIL", "unsupported-encrypted", True)]
        for kwargs in ({"total": 13}, {"seen": 1, "total": 13}, {"duplicates": ["cropbox_lumix_cautions_p10"]}):
            with self.subTest(kwargs=kwargs):
                tr = make_manual_real_record(cases, **kwargs)
                self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
                self.assertFalse(mm.feature_run_accepted(tr))

    def test_unsupported_or_unknown_printed_pass_is_not_counted_as_success(self):
        cases = [
            make_case("cropbox_aes256_p10", "PASS", "unsupported-encrypted", True,
                      encryption="yes (print:yes algorithm:AES-256)"),
            make_case("hist_1908_schon_p60", "PASS", "unknown", None),
            make_case("hist_1865_bourne_p15", "PASS", "unencrypted", False),
        ]
        tr = make_manual_real_record(cases, rc=0, ok=True, status="PASS")
        ub = mm.build_unencrypted_breakdown([tr])
        self.assertEqual(ub["counted_as_successes"], 1)
        self.assertEqual(ub["encrypted_counted_as_successes"], 0)
        self.assertEqual(ub["cases"]["unsupported_encrypted_not_counted"],
                         {"printed_pass_not_counted": 1, "failed": 0})
        self.assertEqual(ub["cases"]["unknown_not_counted"],
                         {"printed_pass_not_counted": 1, "failed": 0})
        self.assertEqual(ub["distinct"]["encrypted_cases_printed_pass_not_counted"],
                         ["cropbox_aes256_p10"])

    def test_passing_manual_real_is_a_normal_pass(self):
        cases = [make_case("hist_1865_bourne_p15", "PASS", "unencrypted", False)]
        tr = make_manual_real_record(cases, rc=0, ok=True, status="PASS")
        self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
        self.assertTrue(mm.feature_run_accepted(tr))

    def test_non_manual_real_is_not_accounted(self):
        tr = {"test": "other.py", "ok": False, "status": "FAIL", "returncode": 1,
              "encryption": {"source": "test-output-scan"}}
        self.assertFalse(mm.known_encrypted_only_exclusion_accounting(tr)["applied"])
        self.assertFalse(mm.feature_run_accepted(tr))


class TestLinkLibs(unittest.TestCase):
    def test_libcrypto_is_linked_in_every_configuration(self):
        on = mm.link_libs("on", ["-lfreetype", "-lopenjp2", "-ljbig2dec", "-llcms2"])
        off = mm.link_libs("off", ["-lfreetype", "-lopenjp2", "-ljbig2dec", "-llcms2"])
        for libs in (on, off):
            self.assertIn("-lcrypto", libs)
            self.assertEqual(libs.count("-lcrypto"), 1)
            for required in ("-lz", "-lm"):
                self.assertIn(required, libs)
        self.assertEqual(on[:4], ["-lfreetype", "-lopenjp2", "-ljbig2dec", "-llcms2"])
        self.assertEqual(off[:3], ["-lz", "-lm", "-lcrypto"])
        self.assertTrue(set(off[3:]) <= {"-lpthread"}, off)


if __name__ == "__main__":
    # manual_matrix.py passes a shared-library positional argument to ordinary
    # scripts; this unittest suite intentionally ignores it.
    unittest.main(argv=[sys.argv[0]])
