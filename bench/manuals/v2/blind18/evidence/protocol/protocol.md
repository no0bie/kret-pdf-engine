# blind18 selection protocol (fixed before any transcription or scoring)

Timestamp: 2026-12-21 21:30 Europe/Madrid. Engine baseline for scoring: clean
commit c4a1efa. No engine output, no spec_benchmark/spec_lookup result, and no
existing suite score was consulted while choosing documents, pages or cells.
pdftotext -layout (poppler, independent of the engine) is used only to locate
pages and enumerate candidate rows; printed values, units, row labels, column
headers and controls are transcribed afterwards from pdftoppm-rendered pages.

## Candidate documents

All 100 v2 corpus PDFs were checked with pdfinfo. Excluded: the 11 documents
used by the original 49-cell suite or hold15 (7 + 4), every encrypted PDF
(pdfinfo `Encrypted: yes`), and the `technical/` category (prose standards).
The remaining 42 unencrypted `electronics/` + `equipment/` documents are
ordered by SHA-256 of their ASCII relative path (stable, content-blind).

Resulting order (first entries): 1 siglent-sds2000x-plus-user-manual,
2 xerox-versalink-c405-user-guide, 3 espressif_esp32-c3_series_datasheet,
4 stmicroelectronics_vl53l0x_datasheet, 5 analog-devices_ad7190_datasheet,
6 texas-instruments_lm358_datasheet, 7 stmicroelectronics_rm0008_reference_manual,
8 analog-devices_max30102_datasheet, 9 espressif_esp32-s3_series_datasheet, ...

## Qualifying page

A page qualifies when, in its pdftotext -layout text, (a) one printed line
contains at least three distinct column-label words from
{Min, Max, Typ, Typical, Minimum, Maximum, Nominal, Unit, Units}
(case-insensitive, trailing dot ignored) and (b) one printed line contains a
number followed within 24 characters by a unit symbol from the fixed unit
vocabulary (V, mV, kV, A, mA, µA, μA, nA, pA, W, mW, µW, nW, kW, Hz, kHz, MHz,
GHz, s, ms, µs, μs, ns, F, pF, nF, µF, μF, mF, H, Ω, kΩ, MΩ, GΩ, mΩ, °C, ºC,
°F, %, ppm, dB, dBi, dBm, LSB, bits, Bytes, bps, Kbps, Mbps, Gbps).
Each document contributes only its FIRST qualifying page.

Qualifying docs in order: #3 p55, #4 p17, #6 p4, #8 p2, #9 p64, #10 p21,
#13 p103, ... (#1, #2, #5, #7 have no qualifying page.)

## Eligible cells on a qualifying page

A cell is eligible when all of these hold, judged from the rendered page:

1. It belongs to a table on that page with a printed header row of column
   labels and a unit cell for the row (the row's own unit cell, or a unit
   cell vertically merged over the rows it serves).
2. Its row has a text row label printed on the same visual line as the value
   (a two-line label whose continuation is on the value line is allowed).
   The label cell is not vertically merged across several value sub-rows.
3. The column header is the printed label above the cell (Min, Max, Typ,
   Typical, Minimum, Maximum, Value, ...); a dash placeholder or empty cell is
   not numeric.
4. The printed cell holds exactly one numeric quantity (sign and decimal
   comma/point allowed) and its unit is printed, either in the same cell or
   in the row's unit cell / merged unit cell.
5. The row prints at least TWO numeric cells (so every eligible cell has a
   real wrong-column partner in its own row, and every row has a real
   wrong-row partner in the same column; see controls). Rows that fail this
   or another rule are listed with their reason in selection.md, never
   silently dropped after scoring.

Cells are taken in printed row-major order. At most 12 eligible cells are
taken from each document. Documents are added in the order above until the
total first reaches 30 or more; the last document is taken complete under the
12-cell cap. No case is later removed or replaced for any reason.

## Gold transcription and tolerance

Gold is transcribed from pdftoppm-rendered pages (PNG, 300 dpi whole page
plus 300/400 dpi table crops under evidence/render) read with Tesseract OCR
(TSV word boxes). Column membership is checked from the rendered x positions
of the value and of the header words. pdftotext is used only to resolve
non-ASCII glyph identity (µ/μ, −, ±, °, Ω). The render command, OCR text and
crop names for each page are recorded in evidence/.

abs_tol = half a unit in the last printed decimal place of the value
(5 -> 0.5, 0.7 -> 0.05, 1.6 -> 0.05, 0.26 -> 0.005, 400 -> 0.5);
rel_tol = 0.0. The canonical unit is the one the lookup/existing gold files
use for that printed symbol.

## Controls

wrong_row: keep the case's column header; take the FIRST printed row AFTER
the case row, within the same table, that also has a numeric cell in that
column (its own printed value and unit). If none follows, take the nearest
preceding such row. It is a real cell of the same column.

wrong_header: keep the case's row; take the NEXT printed numeric column to the
right of the case's column in the same row (its own printed value and unit).
If none, take the nearest numeric column to the left. It is a real cell of
the same row. Both probes are transcribed from the same render as the case.

## Freeze

The gold JSON is written, validated and SHA-256 pinned together with the
recorded word-box fixture before the first scoring run. The first scoring run
on a library built from clean c4a1efa is saved verbatim as
results/original-run.json; its failures are reported, not edited away.

## Amendment 1 (2026-12-21, before any gold was written or any scoring run)

Two clarifications found while transcribing the qualifying pages from the
rendered crops, both fixed before gold exists:

1. Control partners are limited to printed cells whose own quantity DIFFERS
   from the case quantity (a different value outside the case tolerance, or a
   different unit). The rendered pages repeat the same quantity down a column
   and across a row (e.g. 3.0 V in three Min cells of one table); a partner
   with the identical quantity would make a correct extraction look like a
   false accept. The "first after, else nearest before" and "next right, else
   nearest left" rules are unchanged, with this filter applied.
2. Control candidates are every transcribed data row of the same table,
   including rows excluded as cases by the rules above (for example a row
   with only one numeric cell, or a label merged over several sub-rows); the
   probe is the printed numeric cell of that row in the chosen column. Rows
   whose label is merged over several value sub-rows are probed with their
   first printed value in that column.
3. Transcription evidence: the 300/450 dpi crops under evidence/render were
   opened and read directly (image viewing), with Tesseract OCR text/TSV kept
   as a machine-readable second witness and pdftotext -bbox used to record
   word positions and glyph identity. Table rules were read from the render
   (and detected as pixel lines for the VL53L0X merged unit cells).

## Amendment 2 (2026-12-21, before any gold file was frozen and before any scoring run)

Eligibility is decided per CELL, and rule 5 now reads: a cell is eligible
only when its row prints at least two numeric cells AND the same table prints,
in another row of the same column, at least one numeric cell whose quantity
DIFFERS from the cell's quantity (different value outside its tolerance, or
different unit). This guarantees that every gold case has BOTH a real
wrong-row partner (another row, same column, different printed quantity) and
a real wrong-column partner (same row, another numeric column, different
printed quantity); no case has a null control. The repeat-value issue is
real on the rendered pages: the whole Typ and Max columns of the ESP32
Recommended Operating Conditions tables print the same 3.3 V / 3.6 V in every
row, so those cells have no wrong-row control at all and are excluded, with
every one of them listed under excluded_cells in the selection record.
The 12-per-document cap is applied to the cells that survive this rule.
Documents are then added in the fixed order until the total first reaches 30
or more; on these five pages that first happens at exactly 30 (7 + 5 + 2 + 8 + 8),
so the cohort is 30 cells from five documents / five pages.
