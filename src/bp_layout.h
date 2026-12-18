/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_LAYOUT_H
#define BP_LAYOUT_H

#include "kret_pdf_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Layout reconstruction and Unicode-aware cross-span search.
 *
 * bp_layout_order() sorts text spans in place into reading order: multi-column
 * regions are read column by column, tables are detected and read row by row,
 * and full-width headings / footers that cross a column gutter split the page
 * into horizontal bands.  Span text pointers are not touched.
 *
 * bp_layout_search() has the same parameters and return convention as
 * bp_search_text().  It never calls bp_search_text(), so bp_search_text() can
 * delegate to it without recursion.  Matches may span several spans in reading
 * order (split words, line breaks, column/table cell boundaries) and are
 * Unicode-aware: UTF-8 is validated, text is case folded (full Unicode case
 * folding), combining diacritical marks and stroked/ligature letters are
 * folded (e-acute matches e, sharp s matches ss, ligature fi matches fi),
 * compatibility forms are handled for fullwidth ASCII, curly apostrophes and
 * dash variants, all Unicode whitespace is collapsed, and a word hyphenated at
 * a line break matches both with and without the hyphen.  Every non-overlapping
 * occurrence on a page is returned in reading order.
 *
 * Incomplete-result reporting (see bp_layout_search_ex):
 *   bp_layout_search() has no hidden page count or wall-clock cap.  It scans
 *   every page of the document.  It returns:
 *     0   every page was scanned and extracted successfully
 *          (hits may still be capped by the caller's max_hits)
 *     -1  invalid arguments
 *     -2  results are valid but incomplete: at least one page failed text
 *          extraction, or the document has more than INT_MAX pages
 *     -3  allocation failure; any hits returned so far are still valid
 *   No partial success is reported as 0.  Callers that want a page or time
 *   budget must call bp_layout_search_ex(), which always reports coverage
 *   explicitly in its report structure.
 */

typedef enum bp_layout_stop_reason {
    BP_LAYOUT_STOP_DONE = 0,        /* every page [0, pages_total) was examined */
    BP_LAYOUT_STOP_HIT_LIMIT = 1,   /* scanning stopped because max_hits was reached */
    BP_LAYOUT_STOP_PAGE_BUDGET = 2, /* stopped at max_pages before the last page */
    BP_LAYOUT_STOP_TIME_BUDGET = 3, /* stopped at a page boundary when the time budget was spent */
    BP_LAYOUT_STOP_ALLOC = 4        /* stopped because an allocation failed */
} bp_layout_stop_reason;

typedef struct bp_layout_search_report {
    int pages_total;        /* document page count */
    int pages_scanned;      /* pages whose text extraction was attempted */
    int pages_failed;       /* pages where bp_extract_text() returned an error */
    int pages_remaining;    /* pages_total - pages_scanned */
    int hit_limit_reached;  /* 1 if scanning stopped at max_hits (or had reached it exactly) */
    int incomplete;         /* 1 if results may omit pages or matches for any reason other than the caller's own max_hits already being met at the last match; see below */
    int stop_reason;        /* one of bp_layout_stop_reason */
} bp_layout_search_report;

/* Same parameters and calling convention as bp_search_text().  See the return
 * codes above.  *out_hits is always NULL or a malloc-owned array to release
 * with bp_free_search_hits(), even when -2 or -3 is returned. */
int bp_layout_search(bp_doc *doc, const char *query, bp_search_hit **out_hits,
                     int *out_count, int max_hits);

/*
 * Search with explicit budgets and a coverage report.
 *   max_pages == 0            : no page budget (all document pages)
 *   time_budget_seconds <= 0.0: no wall-clock budget; otherwise seconds, checked
 *                               at page boundaries; NaN is invalid
 *   out_report may be NULL. When non-NULL it is filled on every return except
 *   -1 (where it is zeroed).
 * Return codes:
 *   0  search ran; inspect out_report (incomplete, stop_reason, pages_failed)
 *  -1  invalid arguments
 *  -3  allocation failure (out_hits/out_count still hold any valid hits found)
 * A time/page budget stop is not an error: the report says which pages were
 * left unexamined (pages_remaining, incomplete = 1).
 *
 * report.incomplete is 1 when: stop_reason is HIT_LIMIT, PAGE_BUDGET,
 * TIME_BUDGET or ALLOC; or pages_remaining > 0; or pages_failed > 0.
 */
int bp_layout_search_ex(bp_doc *doc, const char *query, bp_search_hit **out_hits,
                        int *out_count, int max_hits,
                        int max_pages, double time_budget_seconds,
                        bp_layout_search_report *out_report);

/*
 * Search already-extracted spans as a single page (hits have page_idx == 0).
 * The spans need not be ordered: a shallow copy is ordered with
 * bp_layout_order(), then searched exactly like one page of
 * bp_layout_search().  The caller's span array and text pointers are not
 * modified.  Returns 0 / -1 (invalid arguments) / -3 (allocation failure, any
 * hits so far remain valid).  Free hits with bp_free_search_hits().
 */
int bp_layout_search_spans(const bp_text_span *spans, int count, const char *query,
                           bp_search_hit **out_hits, int *out_count, int max_hits);

/* Sort spans in place into reading order.  No-op for count <= 1, NULL spans,
 * or allocation failure. */
void bp_layout_order(bp_text_span *spans, int count);

#ifdef __cplusplus
}
#endif

#endif /* BP_LAYOUT_H */
