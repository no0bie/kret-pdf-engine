# blind36 specification association suite

A standalone 40-case cohort from pages 5 and 6 of the Texas Instruments ADS1115 data sheet, with no exact row/header/page cell overlap with the original 49-case specification gold. Gold was transcribed from independent Poppler `pdftotext -layout` output, cross-checked against `pdftotext -bbox-layout`, and frozen before live scoring. Evidence and the corpus PDF SHA-256 pin are in `evidence/`.

Run live using an existing build and corpus:

```sh
python3 bench/manuals/v2/blind36/run_blind36.py \
  --lib build/libkret_pdf_engine.so --corpus bench/manuals/corpus \
  --json bench/manuals/v2/blind36/results/first-score.json
```

Replay the saved extracted word boxes without an engine:

```sh
python3 bench/manuals/v2/blind36/run_blind36.py \
  --json bench/manuals/v2/blind36/results/replay.json
```

Run suite tests with `python3 tests/test_manuals_spec_blind36.py -v`. The committed first score is raw, has no acceptance threshold, and must not be rewritten during ordinary replay. First live result: 17/40 value+unit and row/header associations. The evaluator's existing control fields are null for these new cases, so the raw report explicitly has 0/0 controls, not evidence that controls pass.
