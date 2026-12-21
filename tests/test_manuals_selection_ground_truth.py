#!/usr/bin/env python3
"""Ground-truth regression benchmark for the manuals benchmark selection plan.

Acceptance criteria covered (bench/manuals/README.md, "Deterministic
selection", and the verification layers it promises): the 100-document /
1000-page v2 plan must keep choosing the same documents, the same pages per
document, and the same ``selection_sha256``.  Until this file there were no
tests for page allocation, stratified page selection, document sampling or
the plan hash, so the benchmark's page set could drift silently between
engine commits and still be compared as if it were the same benchmark.

The ground truth is the actual v2 harness output recorded in the tracked
reports under ``bench/manuals/v2/``: every report pins
``plan.selection_sha256 = 969193c3...`` and two of them list the 830 selected
pages of the 83 unencrypted documents.  The expected plan is rebuilt here from
the tracked v1 manifests plus the v2 overlay with an independent oracle (no
Poppler, corpus PDFs, engine library or network needed).

Controls:
  * positive: the oracle reconstruction is accepted and equals the recorded
    hash, the recorded page rows, and the real ``run.py`` functions;
  * negative: a single slipped page, the README's printed closed-form page
    formula, a changed seed, and a 9/11 page-allocation swap are all rejected
    by the same checker.
  * when the ignored v2 corpus cache and ``pdfinfo`` are present, the real
    ``run.py --plan-only`` over the 100 PDFs is also checked against the
    recorded fixture.
"""
from __future__ import annotations

import copy
import hashlib
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MANUALS = ROOT / "bench" / "manuals"
V2 = MANUALS / "v2"
CATEGORIES = ("electronics", "equipment", "technical")

TARGET_DOCS = 100
TARGET_PAGES = 1000
SEED = 2026
PLAN_SCHEMA = "bestpdf-manuals-plan/v1"
# Pinned by every tracked v2 report that carries a plan (final-a6ccc51,
# manuals-5173c6d, manuals-5ee7ae4, manuals-97b61f3, manuals-aba77a0,
# manuals-bffa5b7, manuals-e0456a5, results-85ddd72).
V2_SELECTION_SHA256 = "969193c3067e876af41576f7fd5d6ac80b841122caa59e7ab53c786d1e0a8e39"
RECORDED_UNENCRYPTED_DOCS = 83
RECORDED_UNENCRYPTED_PAGES = 830


def _load_run():
    spec = importlib.util.spec_from_file_location("manuals_run_for_selection_tests", MANUALS / "run.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


run = _load_run()


# ---------------------------------------------------------------------------
# Independent oracles
# ---------------------------------------------------------------------------

def oracle_stratified_pages(page_count: int, k: int) -> list[int]:
    """Split 1..N into k near-equal contiguous strata; take the lower median of each."""
    if not (1 <= k <= page_count):
        raise ValueError("need 1 <= k <= page_count")
    pages = []
    for j in range(k):
        start = (j * page_count) // k          # 0-based, inclusive
        end = ((j + 1) * page_count) // k      # 0-based, exclusive
        size = end - start
        pages.append(start + (size - 1) // 2 + 1)
    return pages


def readme_closed_form_pages(page_count: int, k: int) -> list[int]:
    """The closed form printed in bench/manuals/README.md under "Which pages"."""
    return [
        max(1, min(page_count, 1 + ((j + 1) * page_count) // k - page_count // (2 * k)))
        for j in range(k)
    ]


def oracle_allocate_even(page_counts: list[int], total_pages: int) -> list[int]:
    """README "even" allocation: equal share, surplus one page at a time to the fewest-pages doc."""
    doc_count = len(page_counts)
    total = min(total_pages, sum(page_counts))
    share, extra = divmod(total, doc_count)
    alloc = [min(count, share + (1 if i < extra else 0)) for i, count in enumerate(page_counts)]
    surplus = total - sum(alloc)
    while surplus > 0:
        room = [i for i in range(doc_count) if alloc[i] < page_counts[i]]
        if not room:
            break
        chosen = min(room, key=lambda i: (alloc[i], i))
        alloc[chosen] += 1
        surplus -= 1
    return alloc


def oracle_plan_sha256(
    docs: list[dict], target_docs: int = TARGET_DOCS, target_pages: int = TARGET_PAGES, seed: int = SEED
) -> str:
    """Independent implementation of the documented plan.selection_sha256 payload."""
    payload = {
        "schema": PLAN_SCHEMA,
        "targets": {"docs": target_docs, "pages": target_pages},
        "seed": seed,
        "docs": [
            {"relpath": doc["relpath"], "sha256": doc["sha256"], "pages": list(doc["pages"])}
            for doc in docs
        ],
    }
    blob = json.dumps(payload, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode("utf-8")
    return hashlib.sha256(blob).hexdigest()


# ---------------------------------------------------------------------------
# Fixtures: tracked manifests + overlay + recorded v2 reports
# ---------------------------------------------------------------------------

def load_effective_docs() -> list[dict]:
    """Read v1 manifests, verify the overlay pins, apply overrides, sort by relpath."""
    overlay = json.loads((V2 / "overlay.json").read_text(encoding="utf-8"))
    if overlay.get("schema") != "bestpdf-manuals-manifest-overlay/v2" or overlay.get("version") != 2:
        raise AssertionError("unexpected overlay schema/version")
    pins = {entry["category"]: entry for entry in overlay["base"]["manifests"]}
    entries: dict[tuple[str, str], dict] = {}
    for category in CATEGORIES:
        path = MANUALS / f"{category}.json"
        if hashlib.sha256(path.read_bytes()).hexdigest() != pins[category]["sha256"]:
            raise AssertionError(f"base manifest {path.name} does not match its pinned sha256")
        for entry in json.loads(path.read_text(encoding="utf-8")):
            entries[(category, entry["filename"])] = dict(entry)
    for override in overlay["overrides"]:
        key = (override["category"], override["filename"])
        current = entries[key]
        for field in ("url", "sha256", "pages"):
            if current[field] != override["supersedes"][field]:
                raise AssertionError(f"overlay supersedes.{field} does not match v1 for {key}")
        replacement = override["entry"]
        if replacement["filename"] != override["filename"]:
            raise AssertionError(f"overlay changes the filename for {key}")
        for field in ("url", "sha256", "pages", "title"):
            current[field] = replacement[field]
    docs = [
        {"relpath": f"{category}/{filename}", "sha256": entry["sha256"], "page_count": int(entry["pages"])}
        for (category, filename), entry in sorted(entries.items(), key=lambda item: f"{item[0][0]}/{item[0][1]}")
    ]
    if len(docs) != overlay.get("expected_documents"):
        raise AssertionError("effective document count does not match expected_documents")
    return docs


def load_reports() -> dict[str, dict]:
    reports = {}
    for path in sorted(V2.glob("*.json")):
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        if isinstance(data, dict):
            reports[path.name] = data
    return reports


def recorded_plan_hashes(reports: dict[str, dict]) -> dict[str, str]:
    hashes = {}
    for name, data in reports.items():
        plan = data.get("plan")
        if isinstance(plan, dict) and isinstance(plan.get("selection_sha256"), str):
            hashes[name] = plan["selection_sha256"]
    return hashes


def load_recorded_page_rows(reports: dict[str, dict]) -> tuple[dict[str, list[int]], list[str]]:
    """doc id -> sorted planned pages, merged from every tracked report that lists them."""
    merged: dict[str, list[int]] | None = None
    sources = []
    for name, data in reports.items():
        block = data.get("unencrypted_page_verification")
        rows = block.get("page_rows") if isinstance(block, dict) else None
        if not rows:
            continue
        grouped: dict[str, list[int]] = {}
        for row in rows:
            doc_id, page = row[0], int(row[1])
            if isinstance(doc_id, str) and doc_id.startswith("d"):
                grouped.setdefault(doc_id, []).append(page)
        grouped = {doc_id: sorted(pages) for doc_id, pages in grouped.items()}
        if merged is None:
            merged = grouped
        elif grouped != merged:
            raise AssertionError(f"recorded page rows disagree between reports ({name})")
        sources.append(name)
    return (merged or {}, sources)


def make_docs(effective: list[dict], budget: list[int], pick_pages) -> list[dict]:
    docs = []
    for index, (doc, k) in enumerate(zip(effective, budget)):
        docs.append({
            "id": f"d{index:03d}",
            "relpath": doc["relpath"],
            "sha256": doc["sha256"],
            "page_count": doc["page_count"],
            "pages": pick_pages(doc["page_count"], k),
        })
    return docs


# ---------------------------------------------------------------------------
# The acceptance checker shared by positive and negative controls
# ---------------------------------------------------------------------------

def check_plan(
    docs: list[dict],
    expected_hash: str,
    expected_rows: dict[str, list[int]],
    *,
    seed: int = SEED,
    target_docs: int = TARGET_DOCS,
    target_pages: int = TARGET_PAGES,
) -> list[str]:
    """Return every violation of the recorded v2 selection ground truth."""
    errors: list[str] = []
    if len(docs) != target_docs:
        errors.append(f"expected {target_docs} documents, got {len(docs)}")
    ids = [doc.get("id") for doc in docs]
    wanted_ids = [f"d{i:03d}" for i in range(len(docs))]
    if ids != wanted_ids:
        errors.append("document ids are not d000..dNNN in plan order")
    relpaths = [doc["relpath"] for doc in docs]
    if relpaths != sorted(relpaths):
        errors.append("documents are not sorted by relpath")
    if len(set(relpaths)) != len(relpaths):
        errors.append("duplicate document relpaths")
    total_pages = 0
    seen_pages: set[tuple[str, int]] = set()
    for doc in docs:
        doc_id = doc.get("id", "?")
        pages = list(doc.get("pages") or [])
        total_pages += len(pages)
        if not pages:
            errors.append(f"{doc_id}: no pages selected")
        if any(not isinstance(page, int) or isinstance(page, bool) for page in pages):
            errors.append(f"{doc_id}: non-integer page number")
            continue
        if pages != sorted(set(pages)):
            errors.append(f"{doc_id}: pages are not strictly ascending and unique")
        if any(page < 1 or page > doc["page_count"] for page in pages):
            errors.append(f"{doc_id}: page out of range 1..{doc['page_count']}")
        for page in pages:
            key = (doc["sha256"], page)
            if key in seen_pages:
                errors.append(f"{doc_id}: duplicate (sha256, page {page}) across plan")
            seen_pages.add(key)
        recorded = expected_rows.get(doc_id)
        if recorded is not None and pages != recorded:
            errors.append(f"{doc_id}: pages differ from recorded v2 ground truth: got {pages}, expected {recorded}")
    unknown = sorted(set(expected_rows) - set(ids))
    if unknown:
        errors.append(f"recorded ground truth names unknown document ids: {unknown[:5]}")
    if total_pages != target_pages:
        errors.append(f"expected {target_pages} planned pages, got {total_pages}")
    actual_hash = oracle_plan_sha256(docs, target_docs, target_pages, seed)
    if actual_hash != expected_hash:
        errors.append(f"selection_sha256 mismatch: got {actual_hash}, expected {expected_hash}")
    return errors


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

def _v2_corpus_ready() -> bool:
    return bool(shutil.which("pdfinfo")) and all((MANUALS / "corpus" / category).is_dir() for category in CATEGORIES)


class ManualsSelectionGroundTruthTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.effective = load_effective_docs()
        cls.reports = load_reports()
        cls.recorded_hashes = recorded_plan_hashes(cls.reports)
        cls.recorded_rows, cls.page_row_sources = load_recorded_page_rows(cls.reports)
        cls.counts = [doc["page_count"] for doc in cls.effective]
        cls.budget = oracle_allocate_even(cls.counts, TARGET_PAGES)
        cls.docs = make_docs(cls.effective, cls.budget, oracle_stratified_pages)

    def test_fixture_ground_truth_is_present_and_consistent(self):
        self.assertEqual(len(self.effective), TARGET_DOCS)
        self.assertGreaterEqual(len(self.recorded_hashes), 8, self.recorded_hashes)
        self.assertEqual(set(self.recorded_hashes.values()), {V2_SELECTION_SHA256})
        self.assertGreaterEqual(len(self.page_row_sources), 2, self.page_row_sources)
        self.assertEqual(len(self.recorded_rows), RECORDED_UNENCRYPTED_DOCS)
        self.assertEqual(sum(len(pages) for pages in self.recorded_rows.values()), RECORDED_UNENCRYPTED_PAGES)
        by_relpath = {doc["relpath"]: doc["page_count"] for doc in self.effective}
        self.assertEqual(by_relpath["technical/gdb_user_manual.pdf"], 1002)
        self.assertEqual(by_relpath["electronics/onsemi_ncp1117_datasheet.pdf"], 20)
        self.assertEqual(len({doc["sha256"] for doc in self.effective}), TARGET_DOCS)

    def test_positive_control_recorded_v2_plan_is_reproduced(self):
        self.assertEqual(self.budget, [10] * TARGET_DOCS)
        self.assertEqual(oracle_plan_sha256(self.docs), V2_SELECTION_SHA256)
        self.assertEqual(run.plan_sha256(self.docs, TARGET_DOCS, TARGET_PAGES, SEED), V2_SELECTION_SHA256)
        self.assertEqual(check_plan(self.docs, V2_SELECTION_SHA256, self.recorded_rows), [])
        for doc in self.effective:
            k = len(oracle_stratified_pages(doc["page_count"], 10))
            self.assertEqual(k, 10)
            self.assertEqual(
                run.stratified_pages(doc["page_count"], k),
                oracle_stratified_pages(doc["page_count"], k),
                doc["relpath"],
            )
        self.assertEqual(
            run.allocate_pages(self.counts, TARGET_PAGES, "even"),
            oracle_allocate_even(self.counts, TARGET_PAGES),
        )

    def test_positive_control_stratified_oracle_matches_actual_function(self):
        for page_count in range(1, 121):
            for k in range(1, min(page_count, 12) + 1):
                self.assertEqual(
                    run.stratified_pages(page_count, k),
                    oracle_stratified_pages(page_count, k),
                    f"N={page_count} k={k}",
                )
        self.assertEqual(run.stratified_pages(40, 10), [2, 6, 10, 14, 18, 22, 26, 30, 34, 38])
        self.assertEqual(run.stratified_pages(1002, 10), [50, 150, 250, 350, 451, 551, 651, 751, 851, 952])

    def test_negative_control_single_page_slip_is_rejected(self):
        slipped = copy.deepcopy(self.docs)
        slipped[0]["pages"][0] += 1
        errors = check_plan(slipped, V2_SELECTION_SHA256, self.recorded_rows)
        self.assertTrue(errors, "a one-page slip was accepted by the ground-truth checker")
        self.assertTrue(any("d000" in error and "recorded v2 ground truth" in error for error in errors), errors)
        self.assertTrue(any("selection_sha256 mismatch" in error for error in errors), errors)
        self.assertNotEqual(oracle_plan_sha256(slipped), V2_SELECTION_SHA256)

    def test_negative_control_readme_closed_form_is_rejected(self):
        # The closed-form formula printed in README.md ("Which pages") does not
        # describe what the v2 harness actually recorded: it disagrees with the
        # recorded pages on all 100 documents (the 83 covered by page_rows
        # included). A test built from the docs would have caught this; the
        # checker must reject that formula, not silently accept it.
        self.assertNotEqual(readme_closed_form_pages(40, 10), oracle_stratified_pages(40, 10))
        self.assertNotEqual(readme_closed_form_pages(40, 10), run.stratified_pages(40, 10))
        differing = [
            doc["relpath"] for doc in self.effective
            if readme_closed_form_pages(doc["page_count"], 10) != oracle_stratified_pages(doc["page_count"], 10)
        ]
        self.assertEqual(len(differing), TARGET_DOCS, differing[:5])
        documented = make_docs(self.effective, self.budget, readme_closed_form_pages)
        errors = check_plan(documented, V2_SELECTION_SHA256, self.recorded_rows)
        self.assertTrue(errors, "the README closed form was accepted as v2 ground truth")
        row_errors = [error for error in errors if "recorded v2 ground truth" in error]
        self.assertGreaterEqual(len(row_errors), RECORDED_UNENCRYPTED_DOCS, errors[:5])
        self.assertTrue(any("selection_sha256 mismatch" in error for error in errors), errors)

    def test_negative_control_changed_seed_is_rejected(self):
        self.assertNotEqual(oracle_plan_sha256(self.docs, seed=SEED + 1), V2_SELECTION_SHA256)
        errors = check_plan(self.docs, V2_SELECTION_SHA256, self.recorded_rows, seed=SEED + 1)
        self.assertEqual(len(errors), 1, errors)
        self.assertIn("selection_sha256 mismatch", errors[0])

    def test_negative_control_allocation_swap_is_rejected(self):
        swapped_budget = [9, 11] + [10] * (TARGET_DOCS - 2)
        swapped = make_docs(self.effective, swapped_budget, oracle_stratified_pages)
        errors = check_plan(swapped, V2_SELECTION_SHA256, self.recorded_rows)
        self.assertTrue(errors, "a 9/11 page-allocation swap was accepted as v2 ground truth")
        self.assertTrue(any(error.startswith("d000:") and "recorded v2" in error for error in errors), errors)
        self.assertTrue(any(error.startswith("d001:") and "recorded v2" in error for error in errors), errors)
        self.assertTrue(any("selection_sha256 mismatch" in error for error in errors), errors)

    @unittest.skipUnless(_v2_corpus_ready(), "v2 corpus cache or pdfinfo not available")
    def test_real_v2_harness_plan_only_reproduces_recorded_fixture(self):
        command = [sys.executable, str(MANUALS / "run.py")]
        for category in CATEGORIES:
            command += ["--corpus", str(MANUALS / "corpus" / category)]
        command += [
            "--target-docs", str(TARGET_DOCS),
            "--target-pages", str(TARGET_PAGES),
            "--seed", str(SEED),
            "--page-allocation", "even",
            "--plan-only",
        ]
        env = os.environ.copy()
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        proc = subprocess.run(command, capture_output=True, text=True, timeout=600, env=env)
        self.assertEqual(proc.returncode, 0, proc.stderr[-2000:])
        planned = json.loads(proc.stdout)
        self.assertEqual(planned["plan"]["selection_sha256"], V2_SELECTION_SHA256)
        self.assertEqual(planned["plan_sha256"], V2_SELECTION_SHA256)
        self.assertEqual(planned["plan"]["docs_selected"], TARGET_DOCS)
        self.assertEqual(planned["plan"]["pages_selected"], TARGET_PAGES)
        self.assertTrue(planned["plan"]["complete"])
        self.assertEqual(planned["plan"]["pages_per_doc"], {"min": 10, "max": 10, "even": True})
        docs = planned["docs"]
        self.assertEqual([doc["relpath"] for doc in docs], [doc["relpath"] for doc in self.effective])
        for doc in docs:
            oracle = oracle_stratified_pages(doc["page_count"], 10)
            self.assertEqual(doc["pages"], oracle, doc["relpath"])
            recorded = self.recorded_rows.get(doc["id"])
            if recorded is not None:
                self.assertEqual(doc["pages"], recorded, doc["id"])
        self.assertEqual(
            check_plan(
                [
                    {"id": d["id"], "relpath": d["relpath"], "sha256": d["sha256"],
                     "page_count": d["page_count"], "pages": d["pages"]}
                    for d in docs
                ],
                V2_SELECTION_SHA256,
                self.recorded_rows,
            ),
            [],
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
