# blind18: fresh blinded specification cohort (frozen, failing baseline)

`blind18` is a third, independent specification cohort that is disjoint from
both existing suites: 30 numeric value/unit + row/header association cells on
5 pages of 5 unencrypted v2 documents that appear in neither the original
49-cell `spec-ground-truth.json` nor `hold15`. It was selected and transcribed
under a protocol frozen before any scoring, then scored once on clean
c4a1efa. The result of that first run is frozen here AS IT CAME OUT. It is a
failing baseline (19/30 association, 11 uncovered failures), not a green
suite. No engine code, lookup code, gold or expectation was changed after
seeing it.

## Files

- `spec-ground-truth-blind18.json` (sha256 `4984930f...340a12d8`): frozen gold,
  30 cases, every case with a real `wrong_row` and a real `wrong_header`
  control (no nulls).
- `spec-spans-blind18-c4a1efa.json` (sha256 `73d1f31a...bf849bba5a51`):
  recorded word boxes of the 5 pages, extracted live from a clean
  `git archive c4a1efa` build by `spec_benchmark.py --write-recorded`.
- `run_blind18.py`: separately runnable runner; offline by default, `--lib`
  for live extraction, `--check`, `--json`.
- `evidence/protocol/protocol.md`: the rules frozen before scoring, with two
  pre-freeze amendments; `protocol.v1.md` and `protocol.v2.md` are the earlier
  revisions for audit.
- `evidence/tables-raw.json`: every row of every qualifying table (eligible or
  not) as transcribed from the rendered pages, with the exclusion reason.
- `evidence/selection.md`: candidate pool, all 42 scanned documents, the
  selected five, every excluded cell/row, provenance and tool versions.
- `evidence/candidate-scan.json`: the scan that picked the qualifying pages.
- `evidence/freeze.json`: SHA-256 pins written after validation and before the
  first scoring run.
- `evidence/ocr/`: Tesseract text and TSV of the 450 dpi table crops (second
  witness; the crops themselves were opened and read directly).
- `results/original-run.json` and `results/original-run.txt`: the ORIGINAL
  first scoring run, verbatim, on clean c4a1efa.
- `results/offline-confirm.txt`: offline re-score of the recorded fixture
  (same metrics, run after the original).
- `../../../../tests/test_manuals_spec_blind18.py`: unittest wrapper.

## Cohort

| document | page | cases | association | value+unit |
|---|---:|---:|---:|---:|
| electronics/espressif_esp32-c3_series_datasheet.pdf | 55 | 7 | 4 | 5 |
| electronics/stmicroelectronics_vl53l0x_datasheet.pdf | 17 | 5 | 4 | 4 |
| electronics/texas-instruments_lm358_datasheet.pdf | 4 | 2 | 2 | 2 |
| electronics/analog-devices_max30102_datasheet.pdf | 2 | 8 | 5 | 5 |
| electronics/espressif_esp32-s3_series_datasheet.pdf | 64 | 8 | 4 | 5 |

The five pages carry: ESP32-C3 p55 Table 5-1 (Absolute Maximum Ratings) and
Table 5-2 (Recommended Operating Conditions); VL53L0X p17 Table 4 (I2C timing,
with vertically merged unit cells); LM358 p4 section 5.1 Absolute Maximum
Ratings; MAX30102 p2 Electrical Characteristics; ESP32-S3 p64 Tables 5-1 and
5-2. Two of the five pages (ESP32-C3 p55 and ESP32-S3 p64) carry two stacked
spec tables with identical `Min`/`Max`/`Unit` headers, so the header binding
of 8397adb is exercised blind.

## How the cells were chosen (before scoring)

1. Candidate pool: 100 v2 PDFs minus the 11 documents used by either existing
   suite = 89 unused; unencrypted = 72; in electronics/equipment = 42. Order:
   SHA-256 of relative path, ascending.
2. Per document, the first page whose text layer has a header line with at
   least 3 of {Min, Max, Typ, Typical, Minimum, Maximum, Nominal, Unit, Units}
   and a printed value with a physical unit token.
3. Eligible cell: row label on the value line (or a two-line label whose
   continuation line carries the values), not a label vertically merged over
   condition sub-rows; cell prints exactly one numeric quantity; at least two
   numeric cells in the row; and another row of the same column in the same
   table prints a different quantity (so both controls are real).
4. Row-major order, up to 12 cells per document, documents added in fixed
   order until the total first reaches 30 or more. That happened at exactly
   30 (7 + 5 + 2 + 8 + 8), five documents. The cap never bound.
5. Every exclusion is listed in `evidence/selection.md` and
   `evidence/tables-raw.json`; nothing was dropped for difficulty or for any
   engine result.

Control rule: wrong-row is the first later row of the same table with a cell
in the same column and a DIFFERENT quantity (nearest earlier if none later);
wrong-header is the next column to the right of the same row with a different
printed quantity (nearest left if none). A control identical to the case
quantity was not allowed, because accepting it would be correct extraction,
not a false accept. This rule was amended into the protocol before freeze,
when repeated 3.3 V / 3.6 V values were seen on the rendered pages.

## Frozen result: ORIGINAL run on clean c4a1efa

Command (clean archive, built with `make -j8`):

```
python3 bench/manuals/v2/spec_benchmark.py \
  --ground-truth bench/manuals/v2/blind18/spec-ground-truth-blind18.json \
  --lib build/libkret_pdf_engine.so --corpus bench/manuals/corpus \
  --engine-commit c4a1efa \
  --write-recorded bench/manuals/v2/blind18/spec-spans-blind18-c4a1efa.json \
  --json bench/manuals/v2/blind18/results/original-run.json
```

| metric | frozen value |
|---|---:|
| cases / documents / pages | 30 / 5 / 5 |
| rows located / headers located | 26/30, 26/30 |
| value accuracy | 22/30 = 73.3% |
| unit accuracy | 21/30 = 70.0% |
| value+unit accuracy | 21/30 = 70.0% |
| row/header association | 19/30 = 63.3% |
| wrong-row controls | 30/30 rejected, 0 false accepts, 15 recovered |
| wrong-header controls | 30/30 rejected, 0 false accepts, 21 recovered |
| controls_ok | true |

"Recovered" means the control probe returned the probe's own printed
quantity; the other controls were rejected without recovering their own
quantity. Both are rejected with zero false accepts.

### The 11 uncovered failures (frozen as-is)

| cell | what the engine returned | failure class |
|---|---|---|
| esp32c3_input_power_pins_min | anchor matched 2 rows; cell `⚶0.3` gave no number | footnote duplicates row; minus glyph not parsed |
| esp32c3_tstore_min | cell `⚶40` gave no number | minus glyph not parsed |
| esp32c3_vdd3p3_cpu_min | value 3.0 V correct, association wrong: anchor matched 2 rows | footnote duplicates row |
| esp32s3_input_power_pins_min | cell taken from footnote `pins, see Section 2.5.1` -> (2.5, None) | footnote inside column band |
| esp32s3_input_power_pins_max | row anchor not found below `Max` | footnote inside column band |
| esp32s3_tstore_min | cell `⚶40` gave no number | minus glyph not parsed |
| esp32s3_vdd3p3_cpu_min | value 3.0 V correct, association wrong: anchor matched 2 rows | footnote duplicates row |
| vl53l0x_cl_maximum | value 400 right, unit taken as `Refer`, so pairs `[[400.0, 'Refer']]` | merged unit cell reads footnote word below table instead of `pF` |
| max30102_led_supply_voltage_vled_to_pgnd_min | row anchor not found below `MIN` | two-line label with values on second line |
| max30102_led_supply_voltage_vled_to_pgnd_typ | row anchor not found below `TYP` | two-line label with values on second line |
| max30102_led_supply_voltage_vled_to_pgnd_max | row anchor not found below `MAX` | two-line label with values on second line |

Failure classes in short: (1) the Espressif PDFs print a minus sign that the
engine text exposes as a private-use glyph (`⚶`, U+26B6) which the lookup
does not parse (3 cells); (2) footnotes below an Espressif table fall inside a
column band or repeat the row anchor, so the row is ambiguous or the footnote
text is taken as the cell (5 cells); (3) VL53L0X's merged `pF` unit cell is
shadowed by the `Refer to the I2C specification...` footnote below the table
(1 cell); (4) the MAX30102 row label wraps onto two lines with the numbers on
the second line, and the anchor is not resolved (3 cells). Each is a real gap
on a real datasheet layout; none was worked around in the gold.

The frozen runner therefore exits 0 when these exact numbers, this exact
per-document table and this exact failure list (ids and reasons) come back.
A different result, even a better one, is a `FROZEN MISMATCH` until the
expectations in `run_blind18.py` are deliberately updated.

## Current expectations after safer21 (deliberate update)

The original failing report above stays frozen and byte-pinned.  The current
parser keeps the footnote, wrapped-row and wrapped-label fixes and removes
safe20's unsafe global `U+26B6 -> minus` table.  Because the recorded word
boxes are text and geometry only, they carry no font identity: the four
Espressif cells whose frozen text is `⚶0.3` or `⚶40` are refused (abstain).
So the **offline** expectations are 26/30 value+unit and association, 30/30
rows and headers located, both controls 30/30 rejected with zero false
accepts, and exactly four uncovered failures (`esp32c3_input_power_pins_min`,
`esp32c3_tstore_min`, `esp32s3_input_power_pins_min`, `esp32s3_tstore_min`).
Offline provenance cannot establish the font, and the lookup never guesses
it.  This is the deliberate limit of offline evidence, not a missing rewrite.

With `--lib`, **live** extraction reads the PDF fonts.  `/F9` and `/F11` are
Identity-H, no ToUnicode, `/CIDSystemInfo (Adobe, GB1)`; the engine resolves
CID 0x26B6 through the system `Adobe-GB1-UCS2` CMap to U+2013 EN DASH, so the
cells arrive as "–0.3" and "–40" and the **live** expectations are 30/30 with
no uncovered failure.  If that standard CMap is not installed, the engine
refuses the CID as U+FFFD, the lookup abstains, and live equals offline
26/30; the live unittest skips in that case and the runner reports the
mismatch rather than inventing a sign.  An unrelated font that prints the
real U+26B6 keeps it: the negative test in `tests/font.c` extracts a ToUnicode
mapping to U+26B6 unchanged, and the lookup tests pin that `⚶0.3` beside
numeric data `12.5`/`7.5` in the same table abstains while the numbers parse.

## Commands

```
python3 bench/manuals/v2/blind18/run_blind18.py            # offline, recorded words
python3 bench/manuals/v2/blind18/run_blind18.py --check    # frozen file pins + gold validation
python3 bench/manuals/v2/blind18/run_blind18.py --json /tmp/blind18-report.json
python3 bench/manuals/v2/blind18/run_blind18.py --lib build/libkret_pdf_engine.so \
    --corpus bench/manuals/corpus                          # live extraction
python3 tests/test_manuals_spec_blind18.py                 # unittest wrapper
```

## Provenance

- Engine baseline: clean `git archive c4a1efa`
  (`c4a1efae92a10d146dbd87008ca96b1f16ecbc1d`) extracted outside the working
  tree, `make -j8` rc=0; the recorded fixture and the original report come
  from that library. No root file was edited by the blind18 work.
- Transcription: pages rendered with Poppler `pdftoppm` 26.12.0 at 300 dpi and
  table crops at 450 dpi; `pdftotext -bbox` word boxes used to locate rows and
  the grid-rule pixel analysis to resolve merged unit cells; Tesseract 5.5.3
  text/TSV as second witness (`evidence/ocr/`); the crop images were opened
  and read directly for every gold value, unit, row label and column header.
  PNG crops stay in the blind18 session scratch (`evidence/render/`,
  `render450/`) and are not in this diff; `evidence.render` in each case
  records the render command and crop names.
- Gold and fixture were SHA-256 pinned in `evidence/freeze.json` after schema
  validation and before the first scoring run. The original report is
  `results/original-run.json`; an offline re-score of the fixture matches it
  (`results/offline-confirm.txt`).
- Pins of the five PDFs are the v2 effective manifest SHA-256 values, checked
  against `bench/manuals/corpus` at transcription time.
