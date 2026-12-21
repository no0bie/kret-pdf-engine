#!/usr/bin/env python3
"""Regression tests for tests/manual_matrix.py harness accounting.

Covers two harness fixes:
  * both Arena unittest suites (test_arena_local.py, test_arena_provision.py)
    are invoked without a shared-library positional argument, while ordinary
    feature scripts still receive it;
  * a manual_real.py run is accepted by the gate only when every failure is an
    explicit user-approved known encrypted-only case confirmed Encrypted: yes
    by pdfinfo, and every other failure mode stays a failure.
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


def load_matrix():
    spec = importlib.util.spec_from_file_location("manual_matrix_for_tests", TESTS / "manual_matrix.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


mm = load_matrix()


def make_case(name, status="PASS", classification="unencrypted", encrypted=False, *, errors=None):
    return {
        "name": name,
        "status": status,
        "errors": errors or [],
        "kind": "cropbox",
        "pdf": f"technical/{name}.pdf",
        "found_in_manual_real_cases": True,
        "encrypted": encrypted,
        "encryption": "yes (RC4)" if encrypted is True else ("no" if encrypted is False else None),
        "pdf_exists": True,
        "classification": classification,
    }


def make_manual_real_record(cases, *, rc=1, ok=False, status="FAIL", timed_out=False,
                            traceback=False, seen=None, total=None, duplicates=None):
    summary = {
        "cases_seen": len(cases) if seen is None else seen,
        "cases_total_in_manual_real": len(cases) if total is None else total,
        "unsupported-encrypted": {"passed": 0, "failed": 0, "names": []},
        "unencrypted": {"passed": 0, "failed": 0, "names": []},
        "unknown": {"passed": 0, "failed": 0, "names": []},
    }
    for c in cases:
        cls = c["classification"]
        failed = c["status"] != "PASS"
        summary[cls]["passed" if not failed else "failed"] += 1
        summary[cls]["names"].append(c["name"])
    summary["failed_unsupported_encrypted_cases"] = [
        c["name"] for c in cases
        if c["status"] != "PASS" and c["classification"] == "unsupported-encrypted"
    ]
    summary["failed_unencrypted_cases"] = [
        c["name"] for c in cases
        if c["status"] != "PASS" and c["classification"] == "unencrypted"
    ]
    summary["failed_unknown_cases"] = [
        c["name"] for c in cases
        if c["status"] != "PASS" and c["classification"] == "unknown"
    ]
    summary["duplicate_cases"] = list(duplicates or [])
    enc = {
        "source": "pdfinfo-metadata+manual_real-cases",
        "cases": cases,
        "summary": summary,
    }
    tr = {
        "test": "manual_real.py",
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


class TestKnownEncryptedOnlyExclusions(unittest.TestCase):
    def test_allowlist_is_the_two_user_approved_cropbox_cases(self):
        self.assertEqual(set(mm.KNOWN_ENCRYPTED_ONLY_EXCLUSIONS),
                         {"cropbox_lumix_cautions_p10", "cropbox_hioki_options_p10"})
        spec = importlib.util.spec_from_file_location("manual_real_for_matrix_tests",
                                                      TESTS / "manual_real.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        case_names = {c["name"] for c in mod.CASES}
        self.assertTrue(set(mm.KNOWN_ENCRYPTED_ONLY_EXCLUSIONS) <= case_names)

    def test_only_known_encrypted_failures_are_accounted_and_raw_status_kept(self):
        cases = [
            make_case("cropbox_lumix_cautions_p10", "FAIL", "unsupported-encrypted", True,
                      errors=["error: bp_open_file failed: encrypted"]),
            make_case("cropbox_hioki_options_p10", "FAIL", "unsupported-encrypted", True,
                      errors=["error: bp_open_file failed: encrypted"]),
            make_case("hist_1865_bourne_p15", "PASS", "unencrypted", False),
        ]
        tr = make_manual_real_record(cases, rc=1, ok=False)
        acct = tr["known_encrypted_only_exclusions"]
        self.assertTrue(acct["applied"], acct)
        self.assertEqual(sorted(c["name"] for c in acct["accepted_cases"]),
                         ["cropbox_hioki_options_p10", "cropbox_lumix_cautions_p10"])
        self.assertTrue(all(c["raw_status"] == "FAIL" for c in acct["accepted_cases"]))
        self.assertTrue(all("accepted by user" in c["reason"] for c in acct["accepted_cases"]))
        self.assertFalse(tr["ok"])
        self.assertEqual(tr["status"], "FAIL")
        self.assertEqual(tr["returncode"], 1)
        self.assertTrue(all(c["status"] == "FAIL" for c in tr["encryption"]["cases"][:2]))
        self.assertTrue(mm.feature_run_accepted(tr))

    def test_unencrypted_failure_is_never_excluded(self):
        cases = [
            make_case("cropbox_lumix_cautions_p10", "FAIL", "unsupported-encrypted", True),
            make_case("hist_1865_bourne_p15", "FAIL", "unencrypted", False),
        ]
        tr = make_manual_real_record(cases)
        self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
        self.assertIn("hist_1865_bourne_p15", tr["known_encrypted_only_exclusions"]["unexpected_failed_cases"])
        self.assertFalse(mm.feature_run_accepted(tr))

    def test_unknown_encryption_failure_is_never_excluded(self):
        cases = [
            make_case("cropbox_lumix_cautions_p10", "FAIL", "unsupported-encrypted", True),
            make_case("hist_1908_schon_p60", "FAIL", "unknown", None),
        ]
        tr = make_manual_real_record(cases)
        self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
        self.assertIn("hist_1908_schon_p60", tr["known_encrypted_only_exclusions"]["unexpected_failed_cases"])
        self.assertFalse(mm.feature_run_accepted(tr))

    def test_unlisted_encrypted_failure_is_never_excluded(self):
        cases = [
            make_case("cropbox_lumix_cautions_p10", "FAIL", "unsupported-encrypted", True),
            make_case("cropbox_new_case_p1", "FAIL", "unsupported-encrypted", True),
        ]
        tr = make_manual_real_record(cases)
        self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
        self.assertIn("cropbox_new_case_p1", tr["known_encrypted_only_exclusions"]["unexpected_failed_cases"])
        self.assertFalse(mm.feature_run_accepted(tr))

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

    def test_missing_pdfinfo_confirmation_or_probe_error_is_never_excluded(self):
        for override in ({"encrypted": False, "classification": "unencrypted"},
                         {"encrypted": None, "classification": "unknown"},
                         {"probe_error": "pdfinfo failed"}):
            with self.subTest(override=override):
                case = make_case("cropbox_lumix_cautions_p10", "FAIL", "unsupported-encrypted", True)
                case.update(override)
                tr = make_manual_real_record([case])
                self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])
                self.assertFalse(mm.feature_run_accepted(tr))
        case = make_case("cropbox_lumix_cautions_p10", "FAIL", "unsupported-encrypted", True)
        case["pdf_exists"] = False
        tr = make_manual_real_record([case])
        self.assertFalse(tr["known_encrypted_only_exclusions"]["applied"])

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


if __name__ == "__main__":
    # manual_matrix.py passes a shared-library positional argument to ordinary
    # scripts; this unittest suite intentionally ignores it.
    unittest.main(argv=[sys.argv[0]])
