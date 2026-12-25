# Explicit specification condition lookup verification

**Base:** `2a39000` (`feat/manuals`). The verified follow-up is limited to `bench/manuals/v2/spec_lookup.py`, `bench/manuals/v2/spec_query.py`, and this report. Unrelated worktree changes were preserved and are not included.

## Condition API contract

`spec_lookup.extract_quantity(words, row_anchor, header_anchor)` remains a strict three-argument function for the geometry-only lookup. Condition-sensitive lookup is exposed separately as `extract_quantity_conditioned(words, row_anchor, header_anchor, condition)`. `spec_query` dispatches to the three-argument function when no condition is requested, and to the conditioned function otherwise. The conditioned function obtains a unique matched printed condition line, clears the base row's pairs/evidence, and binds the returned number and cell evidence to a numeric token in the selected column band. A numeric token outside the requested column cannot be returned as the conditioned value.

## Verification

The shared engine library was reused from `/tmp/kret-no0bie/-home-no0bie-.kret-projects-bestpdf/e70fea9b-71ae-40d8-b0d5-a6090342252a/verify-condition/build/libkret_pdf_engine.so`; the explicit corpus was `bench/manuals/corpus`.

- `python3 -m unittest -v tests.test_manuals_spec_query tests.test_manuals_spec_benchmark tests.test_manuals_spec_hold15 tests.test_manuals_spec_blind18 tests.test_manuals_spec_blind36`: **100 tests passed**. This includes the benchmark guard that asserts the exact three-parameter signature.
- ADS1115 p5 CMRR TYP live conditioned query `fCM = 60Hz`: **105 dB**, exit 0. Evidence cell is `105` on the unique matched condition line.
- ADS1115 p5 CMRR TYP live baseline query: **90 dB**; the printed DC row gives 90 dB. The condition-specific 60 Hz and 50 Hz continuation rows each give 105 dB. (The printed DC text is integrated on the main row line, not a separate condition continuation accepted by the condition matcher.)
- CLI query with explicit library and condition flags: **PASS**, exit 0, JSON at `verify-condition/cli-60hz-final.json`.
- Live original suite: **49/49** value+unit and row/header associations. Wrong-row controls **49/49 rejected, 0 false accepts**; wrong-header controls **44/44 rejected, 0 false accepts**; controls OK.
- Live hold15: **28/28** value+unit and associations. Wrong-row controls **28/28 rejected, 0 false accepts**; wrong-header controls **23/23 rejected, 0 false accepts**; controls OK.
- Live blind18: **30/30** value+unit and associations. Wrong-row controls **30/30 rejected, 0 false accepts**; wrong-header controls **30/30 rejected, 0 false accepts**; controls OK. Wrong-row probe quantities were recovered for 24/30.
- Live blind36: **17/40** value+unit and associations (42.5%). Wrong-row controls **39/39 rejected, 0 false accepts**; wrong-header controls **19/20 rejected, 1 false accept**; controls not OK. This is recorded as an observed limitation, not claimed fixed by this patch.

Live JSON and logs are in `/tmp/kret-no0bie/-home-no0bie-.kret-projects-bestpdf/e70fea9b-71ae-40d8-b0d5-a6090342252a/verify-condition/`. No benchmark fixtures were modified. No push was made.
