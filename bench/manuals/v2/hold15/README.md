# Held-out specification cohort (`hold15`)

An independent, frozen regression cohort for the specification-cell lookup in
`../spec_lookup.py`. It is disjoint from the original 49-cell
`../spec-ground-truth.json` (different documents, pages and cells) and the
original ground truth is never modified or read by this regression.

## Frozen files

| File | SHA-256 | Contents |
| --- | --- | --- |
| `spec-ground-truth-hold15.json` | `2de0eaf32e8d588c28f3f982128f0f6274ad80322c34381b86bb7c797302cddd` | 28 hand-verified cells from 4 v2 documents / 5 pages, with wrong-row and wrong-header controls |
| `spec-spans-hold15-20d9738.json` | `b2451287724fd38ad3b3fa80ce6c1bed4678c45f1f9ab8594663c6a829d1728c` | Word boxes of exactly those 5 pages from engine `20d9738` (text and geometry only) |

The gold was transcribed from rendered pages (120 dpi whole pages, 170–200 dpi
crops), not from engine output. Documents and pages:

| Document (v2) | Page(s) | Cases |
| --- | --- | --- |
| `electronics/nxp_pcf8574_datasheet.pdf` | 16, 17 | 10 |
| `electronics/stmicroelectronics_lis3dh_datasheet.pdf` | 12 | 5 |
| `electronics/texas-instruments_drv8825_datasheet.pdf` | 6 | 9 |
| `electronics/texas-instruments_ne555_datasheet.pdf` | 5 | 4 |

## Frozen result

| Measure | Result |
| --- | --- |
| value accuracy | 28/28 = 100.0% |
| unit accuracy | 28/28 = 100.0% |
| value+unit accuracy | 28/28 = 100.0% |
| row/header association | 28/28 = 100.0% |
| wrong-row controls | 28/28 rejected, 0 false accepts, 28 recovered the probe's own quantity |
| wrong-header controls | 23/23 rejected, 0 false accepts, 23 recovered the probe's own quantity |
| controls_ok | true |

`run_hold15.py` exits non-zero if any frozen file hash, validation rule or
metric differs from this table, so the cohort cannot silently drift.

## Commands (run from the repository root)

```sh
# Frozen offline regression (no PDFs, no library):
python3 bench/manuals/v2/hold15/run_hold15.py

# Validate the frozen gold + recorded fixture only:
python3 bench/manuals/v2/hold15/run_hold15.py --check

# Machine-readable report:
python3 bench/manuals/v2/hold15/run_hold15.py --json /tmp/hold15-report.json

# Live extraction of the same 5 pages through bp_extract_char_quads:
python3 bench/manuals/v2/hold15/run_hold15.py \
  --lib build/libkret_pdf_engine.so --corpus bench/manuals/corpus

# Separately runnable unittest suite (live test skips when library/corpus absent):
python3 tests/test_manuals_spec_hold15.py
```

The original 49-cell benchmark and its commands are unchanged; they live one
directory up in `../README.md` and `tests/test_manuals_spec_benchmark.py`.
