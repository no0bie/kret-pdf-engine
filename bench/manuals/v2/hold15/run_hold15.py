#!/usr/bin/env python3
"""Separately runnable held-out regression for specification-cell association.

This directory carries an independent, frozen held-out cohort (``hold15``):
28 hand-verified cells from 4 v2 documents / 5 pages that are disjoint from
the original 49-cell ``spec-ground-truth.json``.  The ground truth and the
recorded word boxes are byte-frozen here and the original ground truth is
never read or modified by this runner.

Offline (default) scores the frozen word boxes with the lookup in the parent
directory and requires the frozen metrics below exactly.  With ``--lib`` (and
optionally ``--corpus``) it extracts the same pages live through
``bp_extract_char_quads`` and requires the same frozen metrics.

Commands
--------
  python3 bench/manuals/v2/hold15/run_hold15.py
  python3 bench/manuals/v2/hold15/run_hold15.py --check
  python3 bench/manuals/v2/hold15/run_hold15.py --json /tmp/hold15-report.json
  python3 bench/manuals/v2/hold15/run_hold15.py --lib build/libkret_pdf_engine.so \
      --corpus bench/manuals/corpus

Exit codes: 0 frozen regression passed; 1 frozen file, validation or metric
mismatch; 2 usage or missing live inputs.
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
V2 = HERE.parent
ROOT = V2.parents[2]
SCRIPT = V2 / "spec_benchmark.py"
DEFAULT_CORPUS = ROOT / "bench" / "manuals" / "corpus"

GT_PATH = HERE / "spec-ground-truth-hold15.json"
REC_PATH = HERE / "spec-spans-hold15-20d9738.json"

FROZEN_SHA256 = {
    GT_PATH.name: "2de0eaf32e8d588c28f3f982128f0f6274ad80322c34381b86bb7c797302cddd",
    REC_PATH.name: "b2451287724fd38ad3b3fa80ce6c1bed4678c45f1f9ab8594663c6a829d1728c",
}

# Frozen result of the held-out cohort.  Every value was verified from the
# rendered pages and stays pinned: a change in any field is a regression.
EXPECTED_METRICS = {
    "cases": 28,
    "documents": 4,
    "pages": 5,
    "row_located": 28,
    "header_located": 28,
    "value_correct": 28,
    "unit_correct": 28,
    "value_unit_correct": 28,
    "association_correct": 28,
    "value_accuracy": 1.0,
    "unit_accuracy": 1.0,
    "value_unit_accuracy": 1.0,
    "association_accuracy": 1.0,
    "wrong_row_controls": 28,
    "wrong_row_rejected": 28,
    "wrong_row_false_accepts": 0,
    "wrong_row_probe_recovered": 28,
    "wrong_header_controls": 23,
    "wrong_header_rejected": 23,
    "wrong_header_false_accepts": 0,
    "wrong_header_probe_recovered": 23,
    "controls_ok": True,
}

EXPECTED_BY_DOC = {
    "electronics/nxp_pcf8574_datasheet.pdf": {
        "cases": 10, "association_correct": 10, "pages": [16, 17],
    },
    "electronics/stmicroelectronics_lis3dh_datasheet.pdf": {
        "cases": 5, "association_correct": 5, "pages": [12],
    },
    "electronics/texas-instruments_drv8825_datasheet.pdf": {
        "cases": 9, "association_correct": 9, "pages": [6],
    },
    "electronics/texas-instruments_ne555_datasheet.pdf": {
        "cases": 4, "association_correct": 4, "pages": [5],
    },
}


def _load_benchmark():
    if str(V2) not in sys.path:
        sys.path.insert(0, str(V2))
    name = "spec_benchmark_hold15"
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, SCRIPT)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 16), b""):
            digest.update(chunk)
    return digest.hexdigest()


def verify_frozen() -> list[str]:
    problems: list[str] = []
    for name, expected in FROZEN_SHA256.items():
        path = HERE / name
        if not path.is_file():
            problems.append(f"missing frozen file {name}")
            continue
        actual = file_sha256(path)
        if actual != expected:
            problems.append(f"{name} sha256 {actual} != frozen {expected}")
    return problems


def load_offline_report():
    """Validate the frozen files and score the recorded word boxes offline."""
    problems = verify_frozen()
    if problems:
        raise ValueError("; ".join(problems))
    sb = _load_benchmark()
    ground_truth = json.loads(GT_PATH.read_text(encoding="utf-8"))
    recorded = json.loads(REC_PATH.read_text(encoding="utf-8"))
    validation = sb.validate_ground_truth(ground_truth) + sb.validate_recorded(recorded, ground_truth)
    if validation:
        raise ValueError("; ".join(validation))
    pages = {
        (page["doc"], int(page["page"])): sb.recorded_words_to_boxes(page["words"])
        for page in recorded["pages"]
    }
    report = sb.score(ground_truth, pages)
    report["source"] = f"recorded words, engine {recorded.get('engine_commit', '?')} ({REC_PATH.name})"
    report["recorded_engine_commit"] = recorded.get("engine_commit")
    return sb, report


def load_live_report(lib_path: Path, corpus: Path):
    """Validate the frozen files and score live extraction from the corpus."""
    problems = verify_frozen()
    if problems:
        raise ValueError("; ".join(problems))
    sb = _load_benchmark()
    ground_truth = json.loads(GT_PATH.read_text(encoding="utf-8"))
    validation = sb.validate_ground_truth(ground_truth)
    if validation:
        raise ValueError("; ".join(validation))
    lib = sb.load_engine(lib_path)
    pages = sb.extract_pages_live(lib, corpus, ground_truth)
    report = sb.score(ground_truth, pages)
    report["source"] = f"live bp_extract_char_quads, {lib_path.name}"
    report["recorded_engine_commit"] = "working-tree"
    return sb, report


def check_frozen_report(report: dict) -> list[str]:
    mismatches: list[str] = []
    metrics = report.get("metrics", {})
    for key, expected in EXPECTED_METRICS.items():
        if metrics.get(key) != expected:
            mismatches.append(f"metric {key}: {metrics.get(key)!r} != frozen {expected!r}")
    if report.get("failures"):
        mismatches.append(f"uncovered failures: {report['failures']}")
    by_doc = report.get("by_doc", {})
    if set(by_doc) != set(EXPECTED_BY_DOC):
        mismatches.append(f"by_doc keys {sorted(by_doc)} != frozen {sorted(EXPECTED_BY_DOC)}")
    for doc, frozen in EXPECTED_BY_DOC.items():
        got = by_doc.get(doc, {})
        for key, expected in frozen.items():
            if got.get(key) != expected:
                mismatches.append(f"by_doc {doc} {key}: {got.get(key)!r} != frozen {expected!r}")
    return mismatches


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Frozen held-out (hold15) specification association regression.")
    parser.add_argument("--lib", default=None,
                        help="libkret_pdf_engine.so for live extraction (default: frozen offline words)")
    parser.add_argument("--corpus", default=str(DEFAULT_CORPUS),
                        help="corpus root holding <category>/<pdf> (live mode)")
    parser.add_argument("--json", default=None, metavar="PATH", help="write the JSON report to PATH")
    parser.add_argument("--check", action="store_true",
                        help="validate the frozen files and ground truth, print nothing else, and exit")
    parser.add_argument("--quiet", action="store_true", help="suppress the text summary")
    args = parser.parse_args(argv)

    problems = verify_frozen()
    if problems:
        for problem in problems:
            print(f"hold15 frozen: {problem}", file=sys.stderr)
        return 1
    if args.check:
        try:
            sb = _load_benchmark()
            ground_truth = json.loads(GT_PATH.read_text(encoding="utf-8"))
            recorded = json.loads(REC_PATH.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            print(f"hold15 frozen: cannot read: {exc}", file=sys.stderr)
            return 1
        validation = sb.validate_ground_truth(ground_truth) + sb.validate_recorded(recorded, ground_truth)
        if validation:
            for problem in validation:
                print(f"hold15 frozen: {problem}", file=sys.stderr)
            return 1
        if not args.quiet:
            print(f"hold15 frozen gold OK: {len(ground_truth['cases'])} cases, "
                  f"{len(recorded['pages'])} frozen pages, sha256 pinned")
        return 0

    try:
        if args.lib:
            lib_path = Path(args.lib)
            corpus = Path(args.corpus)
            if not lib_path.is_file():
                print(f"hold15: engine library not found: {lib_path}", file=sys.stderr)
                return 2
            if not corpus.is_dir():
                print(f"hold15: corpus directory not found: {corpus}", file=sys.stderr)
                return 2
            sb, report = load_live_report(lib_path, corpus)
        else:
            sb, report = load_offline_report()
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"hold15: {exc}", file=sys.stderr)
        return 1

    consistency = sb.report_metrics(report)
    if consistency["mismatches"]:
        print(f"hold15: internal metric mismatch: {consistency['mismatches']}", file=sys.stderr)
        return 2
    mismatches = check_frozen_report(report)
    if not args.quiet:
        sb._print_summary(report, report["source"])
        if mismatches:
            for mismatch in mismatches:
                print(f"FROZEN MISMATCH: {mismatch}")
        else:
            print("hold15 frozen regression: PASS (metrics identical to frozen gold)")
    if args.json:
        out_path = Path(args.json)
        out_path.write_text(json.dumps(report, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
        if not args.quiet:
            print(f"wrote report to {out_path}")
    return 0 if not mismatches else 1


if __name__ == "__main__":
    raise SystemExit(main())
