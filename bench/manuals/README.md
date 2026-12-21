# Manuals benchmark coordinator

`run.py` is the executable, reproducible coordinator for the manuals benchmark:
a corpus of real technical PDFs (target 100 distinct documents, 1000 distinct
selected pages), measured through `worker.py` (one isolated subprocess per
document, using `libkret_pdf_engine.so`) and scored through
`metrics.compare(pdf_path, page_number, png_path, txt_path)` against the
Poppler reference. Every planned page ends up either measured or in an explicit
failure list: nothing is skipped silently.

Search quality has two separate views. The original `summary.search` keeps its
exact meaning (candidate-derived query, hit presence and latency) so existing
gate results remain comparable. Alongside it, `summary.search_recall` is a
reference-derived recall metric: queries come only from Poppler `pdftotext`
text for the page, never from the candidate engine's own extraction, and the
worker asks the engine's full-document search for them in a pass that runs
after all timed phases. Copy-restricted (`copy:no`) documents are excluded
from reference-query extraction and search, and pages without an eligible
reference query are counted as explicit exclusions, never as misses or zeros.

## Quick start

```sh
bench/manuals/run.py \
  --corpus /path/to/electronics \
  --corpus /path/to/equipment \
  --corpus /path/to/technical \
  --lib /path/to/libkret_pdf_engine.so \
  --output bench/manuals/results
```

`--corpus` may be repeated; every root is walked recursively for `*.pdf`
(case-insensitive, symlinked directories are not followed, symlinked files
are). Without `--output` the report goes to `bench/manuals/results` next to
`run.py`. Re-running the same command resumes: finished documents are reused
and failed ones retried (see Resume and cache).

Preview the plan without loading a library or writing anything:

```sh
bench/manuals/run.py --corpus <DIR> --corpus <DIR> --plan-only
```

`run.py` uses only the Python standard library. It needs `pdfinfo` on `PATH`
(page counts, encryption line, version recorded in the report); `metrics.py`
additionally needs the Poppler command line tools (`pdftoppm`, `pdftotext`),
whose versions are recorded in the report manifest too.
`worker.py` and `metrics.py` are resolved as `run.py` siblings. Progress goes
to stderr; stdout is reserved for `--plan-only` JSON and `--help`.

## CLI reference

| Option | Default | Meaning |
| --- | --- | --- |
| `--corpus DIR` | required (unless `--plan-only`) | Corpus root; repeatable. At least one `--plan-only` needs `--corpus`. |
| `--lib PATH` | none | Engine shared library passed to `worker.py`. Required unless `--plan-only`. Resolved against the caller's cwd. |
| `--output DIR` | `<run.py dir>/results` | Report and resume state directory. Resolved against the caller's cwd. |
| `--target-docs N` | 100 | Distinct documents wanted. |
| `--target-pages N` | 1000 | Distinct measured pages wanted. |
| `--seed N` | 2026 | Seed for sampling documents when the corpus has more usable documents than wanted. |
| `--page-allocation even\|proportional` | `even` | How pages are shared between documents (see Selection). |
| `--jobs N` | 1 | Worker subprocesses run concurrently. Use 1 for clean latency numbers. |
| `--metrics-jobs N` | 4 | Threads running `metrics.compare` in the quality phase. |
| `--timeout S` | 300 | Wall-clock limit per worker invocation, seconds. |
| `--kill-grace S` | 5 | Seconds between SIGTERM and SIGKILL when a worker times out. |
| `--reuse-failures` | off | Keep cached worker failure records and cached compare failures instead of retrying them. |
| `--force` | off | Ignore all cached worker results and quality entries. |
| `--allow-partial` | off | Run even when the corpus cannot supply the targets; the report is marked incomplete and exit code is 1. |
| `--plan-only` | off | Print the selection plan as JSON and exit. Needs no `--lib`, reads nothing into the output directory. |
| `--quiet` | off | Suppress progress lines; errors and the final summary are still handled by exit code and `report.json`. |

Exit codes: `0` benchmark complete (every planned page measured and scored, plan
complete); `1` report written but incomplete (a plan shortfall under
`--allow-partial`, or one or more failed pages, or an interrupted run);
`2` configuration, corpus or target error before any worker ran (message on
stderr, no report written); `130` interrupted (SIGINT; report still written with
the workers that finished).

## Corpus intake

All PDFs under all roots are listed in a stable order (roots in the order
given, then sorted relative paths) and hashed (SHA-256):

- The first file with a given content hash is kept; later files with the same
  bytes are listed in `corpus.duplicates` with `same_as`, so no document is
  ever counted twice.
- Unreadable files (hash failure) are listed in `corpus.unreadable`.
- Each distinct file is probed with `pdfinfo`. Files it cannot open are listed
  in `corpus.unusable` with the error and their hash. They are not measured and
  not silently dropped.
- `pdfinfo`'s `Encrypted:` line is recorded per document as
  `encrypted` (`true`/`false`, `null` when unknown because the probe failed),
  `encryption` (the raw line) and `copy_restricted`. A copy-restricted document
  is one pdfinfo lists as encrypted whose permissions say `copy:no`.
- Encrypted documents stay in the plan and are measured like any other.
  There is no password handling: if a document needs a user password the worker
  fails on it and every one of its pages appears in `failures` with the worker's
  error, counted in the `encrypted` cohort.

## Deterministic selection

Everything below is a pure function of the corpus contents (file hashes and
relative paths), the targets, the seed and the allocation method. Running twice
on the same corpus produces the same plan and the same `plan.selection_sha256`.

**Documents.** Usable documents are the candidates (sorted by relative path).
If the corpus has more candidates than wanted, candidates are ranked by
`sha256("<seed>:<content sha256>:<relpath>")` and the first `N` chosen, then
re-sorted by relative path. With no surplus, all candidates are used. Wanted
documents are capped at `min(target_docs, usable_docs, target_pages)`.

**Pages per document** (`allocate_pages(counts, total, allocation)`):

- `even` (default, `even-waterfill-v1`): every document gets the same share,
  `Q = total // D`, and the first `total % D` documents in plan order get one
  extra page. A document with fewer than its quota keeps all its pages; the
  surplus is handed out one page at a time to the document with the fewest
  pages so far that still has unselected pages, until the budget is used or
  every page of every document is selected. With 100 documents of at least 10
  pages and the default targets this is exactly 10 pages per document, 1000 in
  total.
- `proportional` (`proportional-largest-remainder-min1-v1`): each document
  gets at least one page, the remaining budget is shared in proportion to page
  count using largest remainders with ties going to the earlier document, then
  capped at page count and redistributed the same way.

**Which pages** (`stratified_pages(page_count, k)`): with `N = page_count`,
the pages are split into `k` contiguous strata. For `j = 0 .. k-1`, the
0-based half-open stratum is `[s_j, e_j)`, of size `m_j`, and the selected
1-based page is its lower median:

$$ s_j = \left\lfloor \frac{j\,N}{k} \right\rfloor, \qquad e_j = \left\lfloor \frac{(j+1)\,N}{k} \right\rfloor, \qquad m_j = e_j - s_j $$

$$ p_j = 1 + s_j + \left\lfloor \frac{m_j - 1}{2} \right\rfloor $$

Stratum sizes are equal or differ by one, so `p_j` is the lower middle page of
each stratum (for a one-page stratum, `1 + s_j`). This is exactly the formula
in `run.py`'s `stratified_pages`. With `k = N` every page is selected,
including the first and last; smaller `k` samples the lower median of each
stratum. Pages are unique, strictly increasing and checked (in range, unique
by `(sha256, page)`).

The plan also records doc ids (`d000`, `d001`, ... in plan order), each
document's chosen pages, and `plan.pages_per_doc` (`min`, `max`, `even`).

## Worker contract and isolation

For each planned document `run.py` invokes, via Python subprocess:

```
python  <worker.py>  <LIB>  <PDF absolute path>  <comma-separated 1-based pages>  <OUTDIR>
```

with `OUTDIR = <output>/work/<doc id>/worker`, `cwd = OUTDIR` (cleaned before
each fresh run), `start_new_session=True`, relative `PYTHONPATH` entries
removed, `PYTHONDONTWRITEBYTECODE=1`, and `BP_MANUAL_RENDER_ONLY` removed from
the inherited environment. For copy-restricted (`copy:no`) documents the
variable is set to `1` for that invocation only; every other document runs
without it. The worker writes `OUTDIR/result.json`, `OUTDIR/<page>.png` and
(unless render-only) `OUTDIR/<page>.txt`.

`result.json` is validated field by field. What is accepted:

- Top level: `pages` list; `peak_mib` a positive number; `open_ms` null or a
  non-negative number, and non-null whenever at least one page was measured.
- A full (non render-only) page: `render_ms`, `extract_ms`, `repeat_ms`
  non-negative finite numbers; no `error`; `search_ms` either a non-negative
  number with an integer `search_hits >= 0`, or null for a page without a
  searchable token (see below). `text_skipped: true` is rejected: only
  copy-restricted documents run render-only.
- A render-only page (copy-restricted document): `render_ms` and `repeat_ms`
  numbers, `text_skipped: true`, and `extract_ms`, `search_ms`, `search_hits`,
  `search_target_hits` all null. A numeric score for an unmeasured text phase
  is rejected as a contract violation, never averaged in.

**Independent reference search (optional file).** For a full (not
render-only) document the coordinator may stage
`worker/reference-queries.json` inside the document's `worker/` output folder
with `{"pages": {"<n>": ["term", ...]}}` before starting the worker; the terms
are derived by `metrics.derive_reference_queries` from Poppler reference text
and the file is deleted as soon as the worker exits. The file is optional, so
a worker invoked without it behaves exactly as before. When present, the
worker runs `bp_search_text` for each staged term **after** the normal page
loop and second render pass, so the existing `search_ms`/`search_hits` fields
and their timing/order are untouched, and adds
`"reference_search": {"pages": {"<n>": {"queries", "found", "missed",
"inconclusive", "errors"}}}` to `result.json`. Outcomes are one per query:
`found` (at least one hit on that page), `missed` (rc 0, no target hit, not
hit-capped), `inconclusive` (the 1000-hit cap was reached before the target
page, so the target may lie beyond the cap) or `errors` (nonzero rc or an
exception). Query terms are not written to `result.json` or the report.
Render-only documents never read the file, never run reference searches and
must not carry `reference_search`; a render-only result that does is rejected
as `invalid_result`.

**Search not applicable.** Blank and image-only scan pages produce no
searchable token, so the stored search is skipped and the worker reports
`search_ms: null` with no error (`search_term` null/empty, `search_rc` null or
0, `search_hits` null or 0). This is valid and the page stays fully measured:
render, repeated render, extraction and `metrics.compare` all run and are
reported. The page record carries `search_na: true`, `search_ms: null` and
`search_hits: null`; it is excluded from search latency and hit statistics
(never counted as a zero) and counted in `summary.search.pages_not_applicable`.
`search_ms: null` together with a search term, a nonzero `search_rc`, positive
hits or a malformed hit count is still `invalid_page`.

**Timeouts.** Each worker runs in its own process group (`start_new_session`).
On timeout the group receives SIGTERM, then SIGKILL after `--kill-grace`
seconds; the coordinator waits for it to disappear and never blocks on pipes
held by surviving descendants. A timed-out document is recorded as
`worker_status: "timeout"`, all its planned pages are `not_run` failures with
stage `doc` and reason `timeout`, and the benchmark continues with the next
document.

**Process failures.** Worker exit code is not trusted on its own: exit 0
without `result.json` is `missing_result`; non-zero exit with no valid result is
`worker_failed` (stderr tail included); unparseable or structurally wrong JSON
is `invalid_result`; a non-zero exit that still produced a valid `result.json`
is accepted with a warning in the doc record. A per-page `error` in a valid
result becomes that page's failure (`worker_error`) with the worker's message
verbatim; planned pages absent from result.json become `missing_page`, and
repeated page entries become `duplicate_page`. Unrequested pages are ignored
with a warning.

## Quality phase and missing glyphs

After all worker subprocesses finish, `metrics.compare(pdf_path, page_number,
png_path, txt_path)` runs for every measured page (pages with a worker error,
a missing page or a doc-level failure are not scored). It is imported from the
sibling `metrics.py` once per run and called with those four positional
arguments, concurrently across `--metrics-jobs` threads. Staged worker output
is only read (PNG for every measured page, TXT for full pages); reference
rendering is left to `metrics.py`.

The returned JSON dict must carry finite numbers `mae` and `missing_glyphs`
and either a finite `cer` or `None` with `"ok": true` (the text comparison was
not applicable, as for copy-restricted documents); `missing_glyphs` must be a
non-negative integer. A raised exception, `"ok": false`, null-instead-of-number
metrics, non-JSON returns or malformed values make that page `metrics_error`
with reason `compare_error`, `compare_metrics_null` or `invalid_metrics`; the
page keeps its latency and artifact paths, contributes nothing to quality
statistics, and is listed in `failures` with the error text. A measured page
whose PNG or TXT is missing on disk is `metrics_error` / `artifacts_missing`.

Quality summary: `summary.quality.mae` and `missing_glyphs` cover all scored
pages; `cer` covers scored pages with a numeric CER; `missing_glyphs` adds
`sum` and `pages_with_missing`. Latency statistics include every measured page
even when its compare failed.

## Resume and cache

State lives under `<output>/work/<doc id>/`: `worker/` (the staged worker
output: `result.json`, `N.png`, `N.txt`), `worker.stdout.log`,
`worker.stderr.log` and `state.json` (the worker result parsed into the
contract, the per-page quality entries including failed compares with the
artifact paths needed to retry them, the document's reference-query exclusion
metadata (reasons only, never query terms), and the document's `complete`
flag). State schema is version 2 (reference recall metadata added).
`report.json` is rewritten atomically at the end of every run.

Each document has a fingerprint over everything that can change its numbers:
its content hash, relative path, size, planned pages, the selection and
allocation methods, the state schema version, the SHA-256 of the engine
library, `worker.py` and `metrics.py`, the reference tool version strings
(recorded from `pdfinfo` and the Poppler tools), `--jobs`, the render-only
policy, the Python executable and version, and the platform. A state whose
fingerprint does not match is ignored and the document is measured again. File
mtimes are never used, so touching a script changes nothing and rebuilding a
byte-identical library changes nothing; changing any byte of the library,
`worker.py` or `metrics.py` invalidates every document that depends on it.
`run.py`'s own hash is recorded in the report manifest but is not a fingerprint
input: coordinator changes that alter stored state bump the state schema
version instead.

Without `--force`, for each planned document:

1. No valid state, or fingerprint mismatch: the worker runs from scratch (old
   `worker/` output and state are removed first, so an interrupted rerun cannot
   be mistaken for a finished one) and every measured page is compared again.
2. Valid state whose every planned page was measured: the worker is reused. A
   non-render-only page still needs its PNG on disk, and a full page its TXT;
   if an artifact vanished the worker is run again. Quality entries are reused
   per page; missing entries are computed; a page whose previous compare failed
   is retried, unless `--reuse-failures` is given, in which case the failure is
   kept.
3. Valid state with failed or partial worker output: the worker is retried
   from scratch, unless `--reuse-failures` is given, in which case the failure
   record is kept as-is and no worker or compare is run for it.

`--force` ignores cached state everywhere (it is overwritten as new results
land). Changing `--metrics-jobs`, `--timeout`, `--kill-grace`, `--output` or
`--quiet` does not invalidate cached measurements; changing `--jobs` does,
because workers are timed under that concurrency. Changing targets, seed or
allocation changes the planned pages or the allocation method and therefore
the fingerprint of the affected documents.

## Report (`<output>/report.json`)

Schema `bestpdf-manuals-bench/v1`, strict JSON (no NaN or Infinity; missing
numbers are `null`). Written for complete and incomplete runs alike, including
runs where every document failed.

Top level:

- `schema`, `complete` (plan complete and every planned page measured and
  scored), `plan_complete`, `all_pages_ok`, `generated_at`, `started_at`,
  `duration_s`, `environment` (python, platform, machine, cpu count) and
  `config` (the effective options and resolved tool paths).
- `corpus`: `roots`, `pdfs_found`, `distinct_docs`, `usable_docs`,
  `available_pages`, `content_sha256`, `duplicates`, `unreadable`, `unusable`,
  `walk_errors`, `encrypted_docs`, `copy_restricted_docs`,
  `encryption_unknown_docs`.
- `plan`: `target_docs`, `target_pages`, `docs_selected`, `pages_selected`,
  `docs_shortfall`, `pages_shortfall`, `complete`, `page_selection`
  (`method`, `allocation`), `doc_selection` (`method`, `seed`, `candidates`,
  `chosen`), `pages_per_doc`, `short_docs_below_even_share`,
  `selection_sha256`.
- `docs`: one record per planned document, in plan order: `id`, `relpath`,
  `sha256`, `fingerprint`, `page_count`, `pages_planned`, `encrypted`,
  `encryption`, `copy_restricted`, `worker_env` (`{"BP_MANUAL_RENDER_ONLY":
  "1"}` for copy-restricted documents, `{}` otherwise), `worker_status`,
  `returncode`, `timed_out`, `timeout_s`, `duration_ms`, `open_ms`,
  `peak_mib`, `error`, `stderr_tail`, `complete`, `warnings`, `cache`
  (`worker_reused`, `failure_record_reused`, `quality_entries_computed`,
  `quality_entries_reused`) and `pages`.
- `pages`: exactly the planned pages, ascending. Each has `page`, `status`
  (`ok`, `metrics_error`, `worker_error`, `missing_page`, `duplicate_page`,
  `invalid_page`, `not_run`), `stage` (`worker`, `metrics` or `doc`; null when
  ok), `reason` (the failure code; null when ok), `error` (worker message or
  coordinator explanation, null when ok), `render_ms`, `extract_ms`,
  `search_ms`, `repeat_ms` (second render of the same page: repeated
  navigation), `repeat_x` (`repeat_ms / render_ms`), `search_hits`,
  `text_skipped` (true only on render-only pages), `search_na`, `ref_queries`,
  `ref_found`, `ref_missed`, `ref_inconclusive`, `ref_errors`, `ref_excluded`,
  `mae`, `cer`, `missing_glyphs`, `quality_error`, `png` and `txt` (paths
  relative to `<output>`, null when not produced). The `ref_*` counts are
  non-null only when a reference-query search ran for that page;
  `ref_excluded` is a reason string when it did not (table below).
- `failures`: the flat, explicit list of every planned page that is not `ok`:
  `doc`, `relpath`, `page`, `stage`, `reason`, `error`, `encrypted`,
  `copy_restricted`. Pages of a document that never produced a result appear
  once per planned page with stage `doc` and the document-level reason
  (`timeout`, `worker_failed`, `missing_result`, `invalid_result`).
- `summary`: totals and statistics, described below.
- `manifest`: hashes for reproducibility.

`summary` fields: `docs_planned`, `docs_complete`, `docs_incomplete`,
`docs_worker_failed` (worker status not `ok`), `docs_measured` (at least one
page measured); `pages_planned` = `pages_ok` + `pages_metrics_failed` +
`pages_failed`, with `pages_measured` = `pages_ok` + `pages_metrics_failed`;
`failures_total` = `len(failures)` split by `failures_by_stage` (`doc`,
`worker`, `metrics`) and `failures_by_reason`; `warnings_total`; `resume`
(`workers_run`, `workers_reused`, `quality_entries_computed`,
`quality_entries_reused`, `failure_records_reused`, where the last counts
documents whose cached failure record was kept, a subset of
`workers_reused` under `--reuse-failures`).

Latency (`summary.latency_ms`): for `open`, `render`, `extract`, `search`,
`repeat` and `repeat_over_render`, either `null` (nothing measured; never a
zero) or `{n, min, mean, p50, p90, p95, p99, max}` in milliseconds, with
`p50`…`p99` by linear interpolation between closest ranks. `open` is per
document (`n` = documents with measured pages), the others are per page.
`render`, `repeat` and `repeat_over_render` cover every measured page; the
text phases cover full pages only (copy-restricted pages are excluded, and
pages with `search_na` are excluded from `search`). `summary.peak_mib` is the
same distribution of workers' reported `peak_mib` over documents with measured
pages.

`summary.quality`: `mae`, `cer`, `missing_glyphs` as above. `summary.search`:
`pages_measured` (pages with a numeric search result), `pages_not_applicable`,
`pages_with_hits`, `total_hits` and `hits` (distribution of `search_hits` per
measured search); `hits` and `total_hits` are null when no search was measured.

`summary.search_recall` (independent recall, separate from `hit_rate`):
`queries_issued` = `queries_found` + `queries_missed` + `queries_inconclusive`
+ `queries_errored`; `queries_evaluated` = `queries_found` + `queries_missed`
(definitive outcomes only); `recall` = `queries_found / queries_evaluated`
(rounded to 4 decimals, `null` when nothing was evaluated). At page level
`pages_planned` = `pages_evaluated` + `pages_not_evaluated`,
`pages_with_any_found` counts evaluated pages with at least one found query,
and `page_recall` = `pages_with_any_found / pages_evaluated` (`null` when no
page was evaluated). `excluded_by_reason` counts every page not evaluated:
`copy_restricted` (copy:no document, render-only, never text-extracted),
`copy_permission_unknown` (permission bits could not be read, extraction
refused), `no_reference_text` (blank/scanned page or empty Poppler text),
`no_reference_query` (text has no token of at least 4 characters with a
letter), `reference_text_error` (pdftotext failed/timed out),
`reference_query_error` (derivation or staged terms malformed),
`reference_query_unavailable` (metrics helper missing),
`page_not_measured` (worker page failed), `no_evaluable_query` (all queries
inconclusive or errored) and `recall_not_measured` (measured page had no
reference-search result, e.g. a worker without the optional file). Summing
`excluded_by_reason` gives `pages_not_evaluated`. Inconclusive, errored and
excluded queries/pages never enter the recall denominator.

`summary.cohorts`: the same accounting computed separately for `encrypted`
(documents pdfinfo reports encrypted), `unencrypted` and `unknown`
(encryption could not be determined), each `null` when no planned document
belongs to it. Every cohort carries doc/page/failure counts, `failures_by_stage
and `failures_by_reason`, `latency_ms`, `peak_mib`, `quality`, `search`,
`search_recall`, `warnings_total` and `resume`; cohort totals add up to the
overall summary.
Encrypted and unencrypted documents therefore have separate failure and quality
statistics, and render-only pages never dilute the text statistics of either.

`manifest`: `state_schema`, `corpus_sha256` (= `corpus.content_sha256`,
independent of the chosen subset), `plan_sha256` (= `plan.selection_sha256`),
`inputs` (`lib_sha256`, `worker_sha256`, `metrics_sha256`,
`coordinator_sha256`, `reference` with the version string of each Poppler tool
used (`pdfinfo`, `pdftoppm`, `pdftotext`), `python`, `platform` system and
machine, `jobs`, `allocation_method`, `render_only_policy`,
`reference_query_policy` with `source`, `max_queries_per_page`,
`min_token_length` and `max_token_length`) and `fingerprints`
(document id to fingerprint). Two runs over the same corpus
with the same tools produce identical `corpus`, `plan`, `manifest`, planned
pages and quality numbers, regardless of the output directory, the clock or
`--metrics-jobs`.

## Verification

The coordinator is tested in three layers. `test_metrics.py` and
`test_search_recall.py` live next to the scripts and run with
`python3 bench/manuals/test_metrics.py` and
`python3 bench/manuals/test_search_recall.py` (standard library `unittest`;
Poppler/Ghostscript cases skip when those tools are missing):

1. Unit tests of the pure functions: stratified page selection and all
   allocation/waterfall cases, plan determinism and doc sampling, percentile
   interpolation, `summary`/cohort accounting, `metrics.compare` result
   normalisation and unmeasured-phase handling, worker `result.json`
   validation (including render-only and search-not-applicable pages), timeout
   and stderr tail helpers, reference-query token derivation and Poppler query
   staging, copy:no refusal without running pdftotext, recall/exclusion
   accounting and its invariants, worker query-file validation and reference
   pass aggregation, and render-only guards that keep reference queries and
   `reference_search` out of copy-restricted runs.
2. CLI tests of a copy of `run.py` against fake `worker.py`/`metrics.py`/
   `pdfinfo` fixtures: happy path, encrypted/copy-restricted cohorts, blank
   scan pages, timeout with surviving process groups, worker crashes and
   partial results, compare failures, resume, `--reuse-failures`, `--force`,
   cache invalidation when any tool hash changes, `--allow-partial`,
   duplicates, unusable PDFs and configuration errors.
3. A full real run over the 100-document corpus with the engine library, real
   `worker.py` and real `metrics.py`, including a resume with no worker run.

To re-check a real run yourself: run the quick-start command, run it a second
time (the summary should show `workers_run: 0` and reused quality entries), and
inspect `summary`, `failures` and `manifest` in `report.json`.

## Limits

- Encrypted PDFs that need a user password are expected to fail in the worker
  and are reported as such; there is no password support.
- Worker timing comes from the worker's own `result.json`; the coordinator
  checks values are finite and non-negative but does not re-time phases.
- Reference recall compares Poppler `pdftotext` page tokens with the engine's
  own search; tokenisation, ligature or reading-order differences between the
  two text layers are part of what it measures. Queries are reference tokens
  only (not candidate terms), and the recall pass runs after the timed phases
  so it cannot warm caches for or change the existing latency metrics.
- `metrics.compare` runs in threads of one process, so `--metrics-jobs` trades
  reference-render concurrency for a single imported `metrics` module; the
  reference renderer itself runs as external processes.
- `--jobs > 1` shortens wall time but workers then share CPU and memory
  bandwidth; latency percentiles are representative only with `--jobs 1` on an
  otherwise idle machine.
