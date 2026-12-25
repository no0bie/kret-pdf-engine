#!/usr/bin/env python3
"""Tests for independent reference-query search recall and copy rights.

Covers the new pieces without needing the engine library:
* metrics.reference_query_terms / derive_reference_queries (Poppler side,
  permission gate, exclusions) are in test_metrics.py;
* here: coordinator query staging, worker result parsing, exclusion and
  recall aggregation, worker query-file loading and reference pass, and the
  copy:no guard rails that keep text/search out of render-only runs.
"""

from __future__ import annotations

import json
import os
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import run  # noqa: E402
import worker  # noqa: E402


def full_page_entry(page, **extra):
    entry = {
        "page": page,
        "error": None,
        "render_ms": 2.0,
        "extract_ms": 1.0,
        "repeat_ms": 2.0,
        "search_ms": 1.0,
        "search_rc": 0,
        "search_term": "candidate",
        "search_hits": 3,
        "search_target_hits": 1,
        "text_skipped": False,
    }
    entry.update(extra)
    return entry


def render_only_page_entry(page):
    return {
        "page": page,
        "error": None,
        "render_ms": 2.0,
        "repeat_ms": 2.0,
        "extract_ms": None,
        "search_ms": None,
        "search_hits": None,
        "search_target_hits": None,
        "text_skipped": True,
    }


def worker_raw(pages, ref=None, render_only=False):
    raw = {
        "open_ms": 0.5,
        "peak_mib": 20.0,
        "text_skipped": bool(render_only),
        "pages": pages,
    }
    if ref is not None:
        raw["reference_search"] = ref
    return raw


def run_ok():
    return {"returncode": 0, "timed_out": False, "duration_ms": 5.0, "stderr_tail": "", "aborted": False}


def parse_raw(raw, planned, render_only=False):
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "result.json")
        with open(path, "w", encoding="utf-8") as fh:
            json.dump(raw, fh)
        return run.parse_worker_result(path, planned, run_ok(), 10.0, render_only=render_only)


def make_doc(pages=(1, 2, 3), copy_restricted=False, doc_id="d1"):
    return {
        "id": doc_id,
        "relpath": doc_id + ".pdf",
        "path": "/nonexistent/" + doc_id + ".pdf",
        "sha256": "0" * 64,
        "size_bytes": 10,
        "page_count": max(pages),
        "encrypted": bool(copy_restricted),
        "copy_restricted": copy_restricted,
        "pages": list(pages),
    }


def ok_quality(pages):
    return {str(page): {"mae": 0.0, "cer": 0.0, "missing_glyphs": 0} for page in pages}


class CoordinatorRecallParsingTests(unittest.TestCase):

    def test_valid_reference_search_is_parsed_and_summarised(self):
        raw = worker_raw(
            [full_page_entry(1), full_page_entry(2)],
            ref={"pages": {
                "1": {"queries": 3, "found": 2, "missed": 1, "inconclusive": 0, "errors": 0},
                "2": {"queries": 2, "found": 0, "missed": 0, "inconclusive": 1, "errors": 1},
            }},
        )
        worker_rec = parse_raw(raw, [1, 2])
        self.assertEqual(worker_rec["worker_status"], "ok")
        self.assertEqual(worker_rec["reference_search"]["pages"]["1"]["found"], 2)
        doc = make_doc([1, 2])
        state = {
            "worker": worker_rec,
            "quality": ok_quality([1, 2]),
            "recall": {"doc_excluded": None, "pages": {"1": {"excluded": None}, "2": {"excluded": None}}},
        }
        records = run.build_page_records(doc, state)
        self.assertEqual((records[0]["ref_queries"], records[0]["ref_found"]), (3, 2))
        summary = run.summarize_search_recall([{"pages": records}])
        self.assertEqual(summary["queries_issued"], 5)
        self.assertEqual(summary["queries_evaluated"], 3)       # found + missed only
        self.assertEqual(summary["queries_found"], 2)
        self.assertEqual(summary["queries_missed"], 1)
        self.assertEqual(summary["queries_inconclusive"], 1)    # excluded from denominator
        self.assertEqual(summary["queries_errored"], 1)         # excluded from denominator
        self.assertEqual(summary["recall"], 0.6667)
        self.assertEqual(summary["pages_evaluated"], 1)         # page 2 had no definitive query
        self.assertEqual(summary["page_recall"], 1.0)
        self.assertEqual(summary["excluded_by_reason"], {"no_evaluable_query": 1})
        self.assertEqual(summary["pages_evaluated"] + summary["pages_not_evaluated"], 2)

    def test_render_only_result_may_not_carry_reference_search(self):
        raw = worker_raw(
            [render_only_page_entry(1)],
            ref={"pages": {"1": {"queries": 1, "found": 1, "missed": 0, "inconclusive": 0, "errors": 0}}},
            render_only=True,
        )
        worker_rec = parse_raw(raw, [1], render_only=True)
        self.assertEqual(worker_rec["worker_status"], "invalid_result")
        self.assertIn("copy-restricted", worker_rec["error"])
        self.assertIn("reference_search", worker_rec["error"])

    def test_render_only_pages_are_excluded_from_recall(self):
        worker_rec = parse_raw(worker_raw([render_only_page_entry(1)], render_only=True), [1], render_only=True)
        self.assertEqual(worker_rec["worker_status"], "ok")
        doc = make_doc([1], copy_restricted=True)
        state = {"worker": worker_rec, "quality": {"1": {"mae": 0.0, "cer": None, "missing_glyphs": 0}},
                 "recall": {"doc_excluded": "copy_restricted", "pages": {}}}
        records = run.build_page_records(doc, state)
        self.assertEqual(records[0]["ref_excluded"], "copy_restricted")
        self.assertIsNone(records[0]["ref_queries"])
        summary = run.summarize_search_recall([{"pages": records}])
        self.assertEqual(summary["excluded_by_reason"], {"copy_restricted": 1})
        self.assertIsNone(summary["recall"])
        self.assertIsNone(summary["page_recall"])
        self.assertEqual(summary["queries_issued"], 0)

    def test_malformed_or_unrequested_reference_counts_are_ignored_with_warnings(self):
        raw = worker_raw(
            [full_page_entry(1), full_page_entry(2)],
            ref={"pages": {
                "1": {"queries": 2, "found": 1, "missed": 0, "inconclusive": 0, "errors": 0},  # sum mismatch
                "2": {"queries": 1, "found": -1, "missed": 2, "inconclusive": 0, "errors": 0},  # negative
                "9": {"queries": 1, "found": 1, "missed": 0, "inconclusive": 0, "errors": 0},  # unrequested
            }},
        )
        worker_rec = parse_raw(raw, [1, 2])
        self.assertEqual(worker_rec["worker_status"], "ok")
        self.assertEqual(worker_rec["reference_search"]["pages"], {})
        self.assertTrue(any("do not add up" in w for w in worker_rec["warnings"]))
        self.assertTrue(any("non-negative integers" in w for w in worker_rec["warnings"]))
        self.assertTrue(any("unrequested page 9" in w for w in worker_rec["warnings"]))
        doc = make_doc([1, 2])
        state = {"worker": worker_rec, "quality": ok_quality([1, 2]),
                 "recall": {"doc_excluded": None, "pages": {}}}
        records = run.build_page_records(doc, state)
        self.assertEqual([r["ref_excluded"] for r in records], ["recall_not_measured", "recall_not_measured"])

    def test_missing_recall_block_is_not_counted_as_a_miss(self):
        raw = worker_raw([full_page_entry(1)])
        worker_rec = parse_raw(raw, [1])
        self.assertIsNone(worker_rec["reference_search"])
        doc = make_doc([1])
        state = {"worker": worker_rec, "quality": ok_quality([1]),
                 "recall": {"doc_excluded": None, "pages": {"1": {"excluded": None}}}}
        records = run.build_page_records(doc, state)
        self.assertEqual(records[0]["ref_excluded"], "recall_not_measured")
        summary = run.summarize_search_recall([{"pages": records}])
        self.assertEqual(summary["queries_issued"], 0)
        self.assertEqual(summary["recall"], None)
        self.assertEqual(summary["excluded_by_reason"], {"recall_not_measured": 1})

    def test_recall_summary_exclusion_reasons_and_invariants(self):
        def page(status, **fields):
            base = {"status": status}
            base.update(fields)
            return base
        doc = {"pages": [
            page("ok", ref_excluded=None, ref_queries=2, ref_found=1, ref_missed=1,
                 ref_inconclusive=0, ref_errors=0),
            page("ok", ref_excluded="copy_restricted"),
            page("metrics_error", ref_excluded=None, ref_queries=1, ref_found=0, ref_missed=0,
                 ref_inconclusive=0, ref_errors=1),
            page("not_run", ref_excluded="page_not_measured"),
            page("ok", ref_excluded=None, ref_queries=0, ref_found=0, ref_missed=0,
                 ref_inconclusive=0, ref_errors=0),
        ]}
        summary = run.summarize_search_recall([doc])
        self.assertEqual(summary["pages_planned"], 5)
        self.assertEqual(summary["pages_evaluated"], 1)
        self.assertEqual(summary["pages_with_any_found"], 1)
        self.assertEqual(summary["pages_not_evaluated"], 4)
        self.assertEqual(summary["excluded_by_reason"], {
            "copy_restricted": 1,
            "no_evaluable_query": 1,
            "page_not_measured": 1,
            "recall_not_measured": 1,
        })
        self.assertEqual(sum(summary["excluded_by_reason"].values()), summary["pages_not_evaluated"])
        self.assertEqual(summary["queries_issued"], 3)
        self.assertEqual(summary["queries_issued"],
                         summary["queries_found"] + summary["queries_missed"]
                         + summary["queries_inconclusive"] + summary["queries_errored"])
        self.assertAlmostEqual(summary["recall"], 0.5)


class CoordinatorQueryStagingTests(unittest.TestCase):

    def cfg_with(self, derive):
        return {"derive_reference_queries": derive}

    def test_copy_restricted_document_never_derives_or_stages_queries(self):
        called = []
        def derive(*args, **kwargs):
            called.append(True)
            return {"permitted": True, "pages": {}}
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, run.REFERENCE_QUERY_FILE)
            meta = run._prepare_reference_queries(make_doc(copy_restricted=True), self.cfg_with(derive), path)
            self.assertEqual(meta["doc_excluded"], "copy_restricted")
            self.assertEqual(called, [])
            self.assertFalse(os.path.exists(path))

    def test_permission_refusals_from_metrics_are_enforced(self):
        for permitted, reason in ((False, "copy_restricted"), (None, "copy_permission_unknown")):
            def derive(pdf, pages, _permitted=permitted):
                return {"permitted": _permitted, "pages": {str(p): {"queries": ["secretword"], "excluded": None}
                                                           for p in pages}}
            with tempfile.TemporaryDirectory() as tmp:
                path = os.path.join(tmp, run.REFERENCE_QUERY_FILE)
                meta = run._prepare_reference_queries(make_doc([1]), self.cfg_with(derive), path)
                self.assertEqual(meta["doc_excluded"], reason)
                self.assertFalse(os.path.exists(path))

    def test_missing_helper_or_exception_is_recorded_not_raised(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, run.REFERENCE_QUERY_FILE)
            meta = run._prepare_reference_queries(make_doc([1]), self.cfg_with(None), path)
            self.assertEqual(meta["doc_excluded"], "reference_query_unavailable")
            def boom(*args, **kwargs):
                raise RuntimeError("pdftotext exploded")
            meta = run._prepare_reference_queries(make_doc([1]), self.cfg_with(boom), path)
            self.assertEqual(meta["doc_excluded"], "reference_query_error")
            self.assertIn("pdftotext exploded", meta["error"])
            self.assertFalse(os.path.exists(path))

    def test_queries_are_staged_for_worker_but_not_kept_in_recall_metadata(self):
        def derive(pdf, pages):
            return {
                "permitted": True,
                "pages": {
                    "1": {"queries": ["calibration", "turbine"], "excluded": None, "error": None},
                    "2": {"queries": [], "excluded": "no_reference_text", "error": None},
                    "3": {"queries": [], "excluded": "no_reference_query", "error": None},
                },
            }
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, run.REFERENCE_QUERY_FILE)
            meta = run._prepare_reference_queries(make_doc([1, 2, 3]), self.cfg_with(derive), path)
            self.assertIsNone(meta["doc_excluded"])
            self.assertNotIn("calibration", json.dumps(meta))
            self.assertEqual(meta["pages"]["1"], {"excluded": None, "error": None})
            self.assertEqual(meta["pages"]["2"]["excluded"], "no_reference_text")
            self.assertEqual(meta["pages"]["3"]["excluded"], "no_reference_query")
            with open(path, encoding="utf-8") as fh:
                staged = json.load(fh)
            self.assertEqual(staged, {"pages": {"1": ["calibration", "turbine"]}})

    def test_malformed_helper_output_is_excluded(self):
        def derive(pdf, pages):
            return {"permitted": True, "pages": {"1": {"queries": ["okword", None, ""], "excluded": None}}}
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, run.REFERENCE_QUERY_FILE)
            meta = run._prepare_reference_queries(make_doc([1, 2]), self.cfg_with(derive), path)
            self.assertEqual(meta["pages"]["1"]["excluded"], None)  # valid terms kept, junk dropped
            self.assertEqual(meta["pages"]["2"]["excluded"], "reference_query_error")
            with open(path, encoding="utf-8") as fh:
                self.assertEqual(json.load(fh), {"pages": {"1": ["okword"]}})


class WorkerReferenceSearchTests(unittest.TestCase):

    def test_load_reference_queries(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertIsNone(worker.load_reference_queries(tmp))
            path = os.path.join(tmp, worker.REFERENCE_QUERY_FILE)
            with open(path, "w", encoding="utf-8") as fh:
                json.dump({"pages": {"1": ["calibration"], "3": ["turbine", "rotor"]}}, fh)
            self.assertEqual(worker.load_reference_queries(tmp), {1: ["calibration"], 3: ["turbine", "rotor"]})
            for bad in (
                {"pages": {"0": ["abc"]}},
                {"pages": {"x": ["abc"]}},
                {"pages": {"1": []}},
                {"pages": {"1": ["x"] * (worker.MAX_REFERENCE_QUERIES_PER_PAGE + 1)}},
                {"pages": {"1": ["x" * (worker.MAX_REFERENCE_QUERY_CHARS + 1)]}},
                {"pages": {"1": [1]}},
                {"nope": {}},
            ):
                with open(path, "w", encoding="utf-8") as fh:
                    json.dump(bad, fh)
                with self.assertRaises(ValueError, msg=repr(bad)):
                    worker.load_reference_queries(tmp)

    def test_summarize_reference_outcomes(self):
        counts = worker.summarize_reference_outcomes(["found", "found", "miss", "inconclusive", "error"])
        self.assertEqual(counts, {"queries": 5, "found": 2, "missed": 1, "inconclusive": 1, "errors": 1})
        with self.assertRaises(ValueError):
            worker.summarize_reference_outcomes(["weird"])

    def test_search_error_rc_is_an_error_outcome(self):
        class FakeLib:
            def bp_search_text(self, *args):
                return -2
            def bp_free_search_hits(self, ptr):
                raise AssertionError("no hits to free")
        self.assertEqual(worker.search_reference_term(FakeLib(), None, 0, "term"), "error")

    def test_run_reference_search_aggregates_only_planned_measured_pages(self):
        entries = [
            {"page": 1, "error": None},
            {"page": 2, "error": "render failed"},
            {"page": 3, "error": None},
        ]
        calls = []
        def fake_search(lib, doc, page_idx, term):
            calls.append((page_idx, term))
            if term == "boom":
                raise RuntimeError("bad search")
            return "found" if term != "other" else "miss"
        with mock.patch.object(worker, "search_reference_term", side_effect=fake_search):
            res = worker.run_reference_search(None, None, 3, entries, {
                1: ["alpha", "other"], 2: ["ignored"], 3: ["boom", "alpha"], 9: ["outofrange"],
            })
        self.assertEqual(calls, [(0, "alpha"), (0, "other"), (2, "boom"), (2, "alpha")])
        self.assertEqual(res["pages"]["1"], {"queries": 2, "found": 1, "missed": 1, "inconclusive": 0, "errors": 0})
        self.assertEqual(res["pages"]["3"], {"queries": 2, "found": 1, "missed": 0, "inconclusive": 0, "errors": 1})
        self.assertNotIn("2", res["pages"])
        self.assertNotIn("9", res["pages"])

    def test_render_only_run_never_reads_reference_query_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            with open(os.path.join(tmp, worker.REFERENCE_QUERY_FILE), "w", encoding="utf-8") as fh:
                json.dump({"pages": {"1": ["hiddenword"]}}, fh)
            with mock.patch.object(worker, "load_reference_queries",
                                   side_effect=AssertionError("render-only must not read reference queries")), \
                 mock.patch.object(worker, "load_library", side_effect=RuntimeError("no library")):
                result = worker.run_benchmark("lib", "pdf", [1], tmp, render_only=True)
            self.assertTrue(result["text_skipped"])
            self.assertNotIn("reference_search", result)


if __name__ == "__main__":
    unittest.main(verbosity=2)
