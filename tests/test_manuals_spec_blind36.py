#!/usr/bin/env python3
"""Frozen-data and runnable CLI checks for the blind36 suite."""
from __future__ import annotations
import hashlib, importlib.util, json, subprocess, sys, tempfile, unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
SUITE=ROOT/'bench/manuals/v2/blind36'
GOLD=SUITE/'spec-ground-truth-blind36.json'
RUNNER=SUITE/'run_blind36.py'
GOLD_SHA='250fbceaf06137f7673784dcb3e0283cb9f19c4399e2a7638533941de82c373b'

def sha(path): return hashlib.sha256(path.read_bytes()).hexdigest()
def load_benchmark():
    p=ROOT/'bench/manuals/v2/spec_benchmark.py'
    spec=importlib.util.spec_from_file_location('blind36_test_spec_benchmark',p)
    mod=importlib.util.module_from_spec(spec);sys.modules[spec.name]=mod;spec.loader.exec_module(mod);return mod

class Blind36(unittest.TestCase):
    def test_gold_is_frozen_and_has_40_unique_cells(self):
        self.assertEqual(sha(GOLD),GOLD_SHA)
        gt=json.loads(GOLD.read_text(encoding='utf-8'))
        self.assertEqual(gt['suite'],'blind36')
        self.assertEqual(len(gt['cases']),40)
        self.assertEqual(len({(c['doc'],c['page'],c['row'],c['header']) for c in gt['cases']}),40)
        old=json.loads((ROOT/'bench/manuals/v2/spec-ground-truth.json').read_text(encoding='utf-8'))['cases']
        oldkeys={(c['doc'],c['page'],c['row'],c['header']) for c in old}
        self.assertFalse(any((c['doc'],c['page'],c['row'],c['header']) in oldkeys for c in gt['cases']))
        self.assertTrue(all(c['value_printed'] and c['unit_printed'] for c in gt['cases']))
        self.assertEqual(load_benchmark().validate_ground_truth(gt),[])
        freeze=json.loads((SUITE/'evidence/freeze.json').read_text(encoding='utf-8'))
        self.assertEqual(freeze['gold_sha256'],GOLD_SHA)
        self.assertEqual(freeze['cases'],40)

    def test_poppler_independent_evidence_and_pdf_pin(self):
        evidence=SUITE/'evidence/poppler'
        self.assertTrue((evidence/'ads1115-p5-p6-layout.txt').is_file())
        self.assertTrue((evidence/'ads1115-p5-p6-bbox.html').is_file())
        text=(evidence/'ads1115-p5-p6-layout.txt').read_text(encoding='utf-8')
        for required in ('Electrical Characteristics','Timing Requirements: I2C','0.7 VDD','3.4'):
            self.assertIn(required,text)
        self.assertEqual(json.loads((SUITE/'evidence/freeze.json').read_text())['corpus_pdf_sha256'],
                         'eefff4d412ce2dcd7e659f47238edc9b2fa02e5971f2625af730502033701834')

    def test_raw_first_score_is_consistent_and_kept(self):
        report=json.loads((SUITE/'results/first-score.json').read_text(encoding='utf-8'))
        self.assertEqual(report['metrics']['cases'],40)
        self.assertEqual(report['metrics']['value_unit_correct'],17)
        self.assertEqual(report['metrics']['association_correct'],17)
        self.assertEqual(len(report['failures']),23)
        self.assertEqual(report['source'],'live bp_extract_char_quads, libkret_pdf_engine.so')
        self.assertEqual(load_benchmark().report_metrics(report)['mismatches'],{})

    def test_generic_unit_and_header_geometry_regressions(self):
        lookup=load_benchmark().spec_lookup
        self.assertEqual(lookup.parse_quantity_pairs('0.7 VDD'),[[0.7,'VDD']])
        # A rail designator binds as attached context, not as the physical V unit.
        self.assertFalse(any(unit=='V' for _,unit in lookup.parse_quantity_pairs('0.7 VDD')))
        # Multi-level grouped headers with two disjoint labels and a
        # hyphenated mode end the prior section without familiar vocabulary.
        words=[]
        for text,x0,x1,y in [('FAST',.2,.24,.2),('MODE',.245,.28,.2),
                            ('HIGH-SPEED',.5,.58,.2),('MODE',.585,.62,.2),
                            ('MIN',.53,.56,.22),('MAX',.60,.63,.22),
                            ('1',.53,.54,.24)]:
            words.append({'t':text,'x0':x0,'x1':x1,'y0':y,'y1':y+.01})
        lines=lookup.lines_from_words(words)
        self.assertTrue(lookup._looks_like_header(lines[0]))
        self.assertTrue(lookup._looks_like_header(lines[1]))

    def test_offline_runner_replays_raw_result(self):
        with tempfile.TemporaryDirectory() as td:
            out=Path(td)/'replay.json'
            p=subprocess.run([sys.executable,str(RUNNER),'--json',str(out)],cwd=ROOT,text=True,capture_output=True)
            self.assertEqual(p.returncode,0,p.stderr)
            report=json.loads(out.read_text(encoding='utf-8'))
            self.assertEqual(report['metrics']['cases'],40)
            self.assertEqual(report['metrics']['association_correct'],17)
            self.assertEqual(report['metrics']['wrong_row_controls'],39)
            self.assertEqual(report['metrics']['wrong_header_controls'],20)
            self.assertEqual(report['metrics']['wrong_header_false_accepts'],1)
            self.assertIn('controls_ok',report['metrics'])
            self.assertTrue(all('probe_source' in c for case in report['cases']
                                for c in case['controls'].values()))

if __name__=='__main__': unittest.main(verbosity=2)
