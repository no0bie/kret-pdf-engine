#!/usr/bin/env python3
"""Separately runnable blinded regression for specification-cell association (blind18).

This directory carries an independent, frozen, blinded cohort (``blind18``):
30 cells from 5 pages of 5 unencrypted v2 documents that appear in neither
the original 49-cell ``spec-ground-truth.json`` nor ``hold15``.  The ground
truth, the recorded word boxes and every provenance file are byte-frozen here
and the other suites are never read or modified by this runner.

IMPORTANT: the frozen result of this cohort on baseline c4a1efa is a FAILING
baseline, not a green one.  It is the ORIGINAL evaluation, frozen before the
first scoring run and left untouched afterwards: 22/30 values, 21/30
value+unit, 19/30 row/header association, 11 uncovered failures, with both
control kinds 30/30 rejected and zero false accepts.  The runner exits 0 when
the current lookup reproduces that frozen table (metrics, per-document table
and the exact uncovered-failure list).  Any change, including an improvement,
is a deliberate event: update EXPECTED_* here with the reason, never silently.

Offline (default) scores the frozen word boxes with the lookup in the parent
directory.  With ``--lib`` (and optionally ``--corpus``) it extracts the same
pages live through ``bp_extract_char_quads`` and requires the same frozen
result.

Commands
--------
  python3 bench/manuals/v2/blind18/run_blind18.py
  python3 bench/manuals/v2/blind18/run_blind18.py --check
  python3 bench/manuals/v2/blind18/run_blind18.py --json /tmp/blind18-report.json
  python3 bench/manuals/v2/blind18/run_blind18.py --lib build/libkret_pdf_engine.so \
      --corpus bench/manuals/corpus

Exit codes: 0 frozen baseline reproduced; 1 frozen file, validation or metric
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

GT_PATH = HERE / "spec-ground-truth-blind18.json"
REC_PATH = HERE / "spec-spans-blind18-c4a1efa.json"

FROZEN_SHA256 = {
    "spec-ground-truth-blind18.json": "4984930f4e33c1071c337df91284c12c09d02eb303c14cfc85e6ff6a340a12d8",
    "spec-spans-blind18-c4a1efa.json": "73d1f31a2890a91a36b437161b5f7df78438ce335336caf72b32bf849bba5a51",
    "evidence/tables-raw.json": "466c2785fed3558653ef116f03fd22be2df2c975b0551e04a838844922ee64d3",
    "evidence/protocol/protocol.md": "86d4a69cfd46f54bbfaf46eb75130533758e7fbd0528f58ea9c6a95414cd12a7",
    "evidence/protocol/protocol.v1.md": "f8b2d8510c83636f9c9d155092788d474d734b8467a5f58f4dd759ea73e0c2c5",
    "evidence/protocol/protocol.v2.md": "d48998db7bc3320f0ffecbfa6d625fde79b658e857ed705cf64ef9ab06a5158b",
    "evidence/freeze.json": "bd84ea08ccf54942baf09a3730ff1751524e665d722b1af6b489792c97421638",
    "evidence/selection.md": "92a89e3273b70538d7260d82ea8c0d534e6d5aa01d16ac2362a414b7491b830f",
    "evidence/candidate-scan.json": "e5ae841a13f0443799be56190fd68b167a3e6926f728f4613d43d771ce53344a",
    "results/original-run.json": "4a32d15170f88dfabb1ef22a5e6c8d3fffc11d03029ffe048b1102e20c2602d2",
    "results/original-run.txt": "3e12e7b73b2774799ce9122f55697ec3399d37ac274816cb4f3de6de94368d97",
    "results/offline-confirm.txt": "59e0909d20242d64ddb267ddb75bb4bddb64afaa100434a1a5fb7ce8ee00a40c",
}

# Frozen ORIGINAL result of the blind18 cohort on clean c4a1efa.  This is a
# failing baseline: 11 of 30 cells fail.  It is pinned as-is; see README.md
# "Frozen result" for the failure breakdown.
EXPECTED_METRICS = {
    "cases": 30,
    "documents": 5,
    "pages": 5,
    "row_located": 26,
    "header_located": 26,
    "value_correct": 22,
    "unit_correct": 21,
    "value_unit_correct": 21,
    "association_correct": 19,
    "value_accuracy": 0.733333,
    "unit_accuracy": 0.7,
    "value_unit_accuracy": 0.7,
    "association_accuracy": 0.633333,
    "wrong_row_controls": 30,
    "wrong_row_rejected": 30,
    "wrong_row_false_accepts": 0,
    "wrong_row_probe_recovered": 15,
    "wrong_header_controls": 30,
    "wrong_header_rejected": 30,
    "wrong_header_false_accepts": 0,
    "wrong_header_probe_recovered": 21,
    "controls_ok": True,
}

EXPECTED_BY_DOC = {
    "electronics/analog-devices_max30102_datasheet.pdf": {
        "cases": 8, "association_correct": 5, "value_unit_correct": 5,
        "wrong_row_controls": 8, "wrong_row_false_accepts": 0,
        "wrong_header_controls": 8, "wrong_header_false_accepts": 0, "pages": [2],
    },
    "electronics/espressif_esp32-c3_series_datasheet.pdf": {
        "cases": 7, "association_correct": 4, "value_unit_correct": 5,
        "wrong_row_controls": 7, "wrong_row_false_accepts": 0,
        "wrong_header_controls": 7, "wrong_header_false_accepts": 0, "pages": [55],
    },
    "electronics/espressif_esp32-s3_series_datasheet.pdf": {
        "cases": 8, "association_correct": 4, "value_unit_correct": 5,
        "wrong_row_controls": 8, "wrong_row_false_accepts": 0,
        "wrong_header_controls": 8, "wrong_header_false_accepts": 0, "pages": [64],
    },
    "electronics/stmicroelectronics_vl53l0x_datasheet.pdf": {
        "cases": 5, "association_correct": 4, "value_unit_correct": 4,
        "wrong_row_controls": 5, "wrong_row_false_accepts": 0,
        "wrong_header_controls": 5, "wrong_header_false_accepts": 0, "pages": [17],
    },
    "electronics/texas-instruments_lm358_datasheet.pdf": {
        "cases": 2, "association_correct": 2, "value_unit_correct": 2,
        "wrong_row_controls": 2, "wrong_row_false_accepts": 0,
        "wrong_header_controls": 2, "wrong_header_false_accepts": 0, "pages": [4],
    },
}

# The exact uncovered-failure list of the frozen original run, reasons
# included: the failure MODE is part of the frozen result, not just the count.
EXPECTED_FAILURES = [
    {
        "id": "esp32c3_input_power_pins_min",
        "doc": "electronics/espressif_esp32-c3_series_datasheet.pdf",
        "page": 55,
        "reasons": [
            "row anchor 'Input power pins' matches 2 rows with content in that column",
            "no number parsed from cell '\u26b60.3'",
        ],
    },
    {
        "id": "esp32c3_tstore_min",
        "doc": "electronics/espressif_esp32-c3_series_datasheet.pdf",
        "page": 55,
        "reasons": ["no number parsed from cell '\u26b640'"],
    },
    {
        "id": "esp32c3_vdd3p3_cpu_min",
        "doc": "electronics/espressif_esp32-c3_series_datasheet.pdf",
        "page": 55,
        "reasons": ["row anchor 'VDD3P3_CPU' matches 2 rows with content in that column"],
    },
    {
        "id": "vl53l0x_cl_maximum",
        "doc": "electronics/stmicroelectronics_vl53l0x_datasheet.pdf",
        "page": 17,
        "reasons": ["cell '400': pairs [[400.0, 'Refer']] do not hold 400.0 pF (abs_tol 0.5, rel_tol 0.0)"],
    },
    {
        "id": "max30102_led_supply_voltage_vled_to_pgnd_min",
        "doc": "electronics/analog-devices_max30102_datasheet.pdf",
        "page": 2,
        "reasons": ["row anchor 'LED Supply Voltage VLED+ to PGND' not found below header 'MIN' with numeric or dash content in that column"],
    },
    {
        "id": "max30102_led_supply_voltage_vled_to_pgnd_typ",
        "doc": "electronics/analog-devices_max30102_datasheet.pdf",
        "page": 2,
        "reasons": ["row anchor 'LED Supply Voltage VLED+ to PGND' not found below header 'TYP' with numeric or dash content in that column"],
    },
    {
        "id": "max30102_led_supply_voltage_vled_to_pgnd_max",
        "doc": "electronics/analog-devices_max30102_datasheet.pdf",
        "page": 2,
        "reasons": ["row anchor 'LED Supply Voltage VLED+ to PGND' not found below header 'MAX' with numeric or dash content in that column"],
    },
    {
        "id": "esp32s3_input_power_pins_min",
        "doc": "electronics/espressif_esp32-s3_series_datasheet.pdf",
        "page": 64,
        "reasons": ["cell 'pins, see Section 2.5.1': pairs [[2.5, None]] do not hold -0.3 V (abs_tol 0.05, rel_tol 0.0)"],
    },
    {
        "id": "esp32s3_input_power_pins_max",
        "doc": "electronics/espressif_esp32-s3_series_datasheet.pdf",
        "page": 64,
        "reasons": ["row anchor 'Input power pins' not found below header 'Max' with numeric or dash content in that column"],
    },
    {
        "id": "esp32s3_tstore_min",
        "doc": "electronics/espressif_esp32-s3_series_datasheet.pdf",
        "page": 64,
        "reasons": ["no number parsed from cell '\u26b640'"],
    },
    {
        "id": "esp32s3_vdd3p3_cpu_min",
        "doc": "electronics/espressif_esp32-s3_series_datasheet.pdf",
        "page": 64,
        "reasons": ["row anchor 'VDD3P3_CPU' matches 2 rows with content in that column"],
    },
]


def _load_benchmark():
    if str(V2) not in sys.path:
        sys.path.insert(0, str(V2))
    name = "spec_benchmark_blind18"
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
    by_doc = report.get("by_doc", {})
    if set(by_doc) != set(EXPECTED_BY_DOC):
        mismatches.append(f"by_doc keys {sorted(by_doc)} != frozen {sorted(EXPECTED_BY_DOC)}")
    for doc, frozen in EXPECTED_BY_DOC.items():
        got = by_doc.get(doc, {})
        for key, expected in frozen.items():
            if got.get(key) != expected:
                mismatches.append(f"by_doc {doc} {key}: {got.get(key)!r} != frozen {expected!r}")
    failures = report.get("failures", [])
    if failures != EXPECTED_FAILURES:
        mismatches.append(
            f"uncovered failures differ from frozen: got {[f.get('id') for f in failures]} "
            f"expected {[f['id'] for f in EXPECTED_FAILURES]}")
    return mismatches


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Frozen blinded (blind18) specification association cohort; the frozen result is a failing baseline.")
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
            print(f"blind18 frozen: {problem}", file=sys.stderr)
        return 1
    if args.check:
        try:
            sb = _load_benchmark()
            ground_truth = json.loads(GT_PATH.read_text(encoding="utf-8"))
            recorded = json.loads(REC_PATH.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            print(f"blind18 frozen: cannot read: {exc}", file=sys.stderr)
            return 1
        validation = sb.validate_ground_truth(ground_truth) + sb.validate_recorded(recorded, ground_truth)
        if validation:
            for problem in validation:
                print(f"blind18 frozen: {problem}", file=sys.stderr)
            return 1
        if not args.quiet:
            print(f"blind18 frozen gold OK: {len(ground_truth['cases'])} cases, "
                  f"{len(recorded['pages'])} frozen pages, {len(FROZEN_SHA256)} files sha256 pinned")
        return 0

    try:
        if args.lib:
            lib_path = Path(args.lib)
            corpus = Path(args.corpus)
            if not lib_path.is_file():
                print(f"blind18: engine library not found: {lib_path}", file=sys.stderr)
                return 2
            if not corpus.is_dir():
                print(f"blind18: corpus directory not found: {corpus}", file=sys.stderr)
                return 2
            sb, report = load_live_report(lib_path, corpus)
        else:
            sb, report = load_offline_report()
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"blind18: {exc}", file=sys.stderr)
        return 1

    consistency = sb.report_metrics(report)
    if consistency["mismatches"]:
        print(f"blind18: internal metric mismatch: {consistency['mismatches']}", file=sys.stderr)
        return 2
    mismatches = check_frozen_report(report)
    if not args.quiet:
        sb._print_summary(report, report["source"])
        if mismatches:
            for mismatch in mismatches:
                print(f"FROZEN MISMATCH: {mismatch}")
            print("blind18 frozen baseline: MISMATCH")
        else:
            print("blind18 frozen baseline: MATCH (identical to the frozen c4a1efa original run; "
                  "this baseline has 11 uncovered failures and is pinned as-is)")
    if args.json:
        out_path = Path(args.json)
        out_path.write_text(json.dumps(report, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
        if not args.quiet:
            print(f"wrote report to {out_path}")
    return 0 if not mismatches else 1


if __name__ == "__main__":
    raise SystemExit(main())
