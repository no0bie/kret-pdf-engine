# Explicit specification condition lookup verification

**Base:** `f411bb82780a26569db32f9d61a04397267b22ad` (`feat/manuals`). The change below is a follow-up to that commit. **Scope committed:** `bench/manuals/v2/spec_lookup.py`, `tests/test_manuals_spec_query.py`, this report. No benchmark implementation, gold, fixture, or unrelated worktree changes are included.

## Correction and evidence

Condition lookup now obtains the unique matched line using the unrounded geometry, then binds the returned number and cell evidence to a numeric token in the selected column band. It clears the base row's pairs/evidence before looking for condition-specific data, so it cannot return a stale row value when a condition line prints a different-column number or no usable value. A single numeric candidate is required. The unit is inherited only from the selected row's already-supported unit binding. Row-wide condition labels without a numeric continuation may retain their row value; a numeric token outside the requested column cannot.

The shipped ADS1115 PDF was inspected independently (Poppler layout and rendered p5, preserved from earlier verification). It prints 90 dB on the DC line and 105 under TYP on each 60 Hz and 50 Hz continuation line. The final live query evidence for the 60 Hz and 50 Hz results points to `105` on the matched continuation line, not the earlier `90` row token.

## Verification

Clean archived engine source at `f411bb8` was extracted and built with `make shared` at `/tmp/kret-no0bie/-home-no0bie-.kret-projects-bestpdf/e70fea9b-71ae-40d8-b0d5-a6090342252a/verify-condition`. Build exit code was 0. `nm -D` verified exports `bp_open_file`, `bp_open_file_password`, and `bp_extract_char_quads`. Verification environment used `KRET_PDF_ENGINE_LIB` and `KRET_PDF_LIB` pointing to that shared library, and `KRET_MANUAL_CORPUS` pointing to the existing `bench/manuals/corpus`.

| Check | Result |
|---|---|
| `python3 -m unittest -v tests.test_manuals_spec_query` | PASS, 39 tests, including synthetic unique/absent/ambiguous/group-boundary cases, ADS1115 live positive, independent manuals, CLI JSON and encryption cases |
| ADS1115 p5, CMRR TYP, `fCM = 60Hz` | PASS, `105 dB`, cell and evidence `105` |
| ADS1115 p5, CMRR TYP, `fCM = 50Hz` | PASS, `105 dB`, cell and evidence `105` |
| ADS1115 p5, CMRR TYP, condition `At DC` | PASS, `90 dB` |
| ADS1115 condition requested under MIN | Correct refusal, exit 1, `missing_condition` (condition is not printed in that selected column's row group) |
| CLI 60 Hz JSON query | PASS, exit 0; saved at `verify-condition/results/cli-60hz.json` |
| Live v2 spec comparison | PASS, 49/49 associated, 49/49 wrong-row controls rejected, 44/44 wrong-header controls rejected, controls OK |
| Live blind36 | Completed, raw results saved. **Not a pass:** 17/40 association-correct (42.5%); 1/20 wrong-header control falsely accepted, controls not OK. This is recorded as a pre-existing/observed weakness, not claimed fixed by this condition change. |
| `tests.test_manuals_spec_benchmark` | 35 pass, 1 fail because an existing guard asserts `extract_quantity` has exactly three parameters; condition support intentionally adds the optional `condition` parameter. No benchmark test or benchmark source was edited. |
| Requested prior 107-case live run | **Not run.** The available v2 comparison performed here is 49 cases, not a 107-case assay. |

Logs and reports are under `/tmp/kret-no0bie/-home-no0bie-.kret-projects-bestpdf/e70fea9b-71ae-40d8-b0d5-a6090342252a/verify-condition/`. No benchmark fixtures were modified. No push was made.
