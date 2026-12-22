#!/usr/bin/env python3
"""Standalone blind36 specification-cell benchmark.

Uses the shared spec_benchmark evaluator, but its independently transcribed
and frozen gold/recorded pages live only under blind36. Live scoring:
  python3 bench/manuals/v2/blind36/run_blind36.py --lib build/libkret_pdf_engine.so --corpus bench/manuals/corpus --json bench/manuals/v2/blind36/results/first-score.json
Offline replay uses the recorded live word boxes. No expected result is baked
into the runner: raw results are preserved whether they pass or fail.
"""
from __future__ import annotations
import argparse, hashlib, importlib.util, json, sys
from pathlib import Path
HERE=Path(__file__).resolve().parent
V2=HERE.parent
ROOT=V2.parents[2]
SCRIPT=V2/'spec_benchmark.py'
GT_PATH=HERE/'spec-ground-truth-blind36.json'
REC_PATH=HERE/'spec-spans-blind36.json'
DEFAULT_CORPUS=ROOT/'bench/manuals/corpus'

def benchmark():
    if str(V2) not in sys.path: sys.path.insert(0,str(V2))
    spec=importlib.util.spec_from_file_location('spec_benchmark_blind36',SCRIPT)
    mod=importlib.util.module_from_spec(spec);sys.modules[spec.name]=mod;spec.loader.exec_module(mod);return mod

def main(argv=None):
    ap=argparse.ArgumentParser(description='Run the frozen blind36 association suite')
    ap.add_argument('--lib');ap.add_argument('--corpus',default=str(DEFAULT_CORPUS));ap.add_argument('--json',default=None)
    args=ap.parse_args(argv);sb=benchmark()
    try:
        gt=json.loads(GT_PATH.read_text(encoding='utf-8'))
        freeze=json.loads((HERE/'evidence'/'freeze.json').read_text(encoding='utf-8'))
        actual=hashlib.sha256(GT_PATH.read_bytes()).hexdigest()
        if actual != freeze.get('gold_sha256'):
            raise ValueError(f'gold sha256 {actual} differs from frozen {freeze.get("gold_sha256")}')
        errors=sb.validate_ground_truth(gt)
        if errors: raise ValueError('; '.join(errors))
        if args.lib:
            lib=Path(args.lib);corpus=Path(args.corpus)
            if not lib.is_file(): raise FileNotFoundError(f'engine library not found: {lib}')
            pages=sb.extract_pages_live(sb.load_engine(lib),corpus,gt)
            rec=sb.build_recorded(pages,gt,'live-first-score')
            REC_PATH.write_text(json.dumps(rec,ensure_ascii=False,indent=1)+'\n',encoding='utf-8')
            source=f'live bp_extract_char_quads, {lib.name}'
        else:
            if not REC_PATH.is_file(): raise FileNotFoundError(f'recorded fixture missing: {REC_PATH}; run once with --lib')
            rec=json.loads(REC_PATH.read_text(encoding='utf-8'))
            errors=sb.validate_recorded(rec,gt)
            if errors: raise ValueError('; '.join(errors))
            pages={(x['doc'],int(x['page'])):sb.recorded_words_to_boxes(x['words']) for x in rec['pages']}
            source=f'recorded words ({REC_PATH.name})'
        report=sb.score(gt,pages);report['source']=source;report['recorded_engine_commit']=rec.get('engine_commit')
        check=sb.report_metrics(report)
        if check['mismatches']: raise ValueError(f'internal metric mismatch: {check["mismatches"]}')
        if args.json:
            out=Path(args.json);out.parent.mkdir(parents=True,exist_ok=True);out.write_text(json.dumps(report,ensure_ascii=False,indent=1)+'\n',encoding='utf-8')
        sb._print_summary(report,source)
        print('blind36 raw score recorded; no pass/fail threshold declared')
        return 0
    except (OSError,ValueError,RuntimeError) as e:
        print(f'blind36: {e}',file=sys.stderr);return 1
if __name__=='__main__': raise SystemExit(main())
