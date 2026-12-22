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
 *   The old bp_search_text() silently stopped after 5000 pages or 2.5 s and
 *   returned 0 for the partial result.  bp_layout_search() has no hidden page
 *   count or wall-clock cap: it keeps scanning the document until the caller's
 *   max_hits hits have been collected or every page has been examined.  It
 *   returns:
 *     0   max_hits hits were collected (the caller's request is satisfied), or
 *         every page was scanned and every extraction succeeded
 *     -1  invalid arguments, or a user-password session whose /P flags
 *         withhold copying (bit 5 and bit 2 both clear)
 *     -2  results are valid but incomplete: at least one scanned page failed
 *         text extraction before the search finished
 *     -3  allocation failure; any hits returned so far are still valid
 *   No partial success caused by an internal page, time or memory cap is
 *   returned as 0.  A caller that wants a page or wall-clock budget must call
 *   bp_layout_search_ex(), which never applies a hidden cap and reports
 *   coverage explicitly in its report structure.  A caller that keeps a
 *   budget for bp_search_text() should call bp_layout_search_ex(), inspect
 *   report->incomplete and report->stop_reason, and return -2 (or its own
 *   partial-status code) instead of 0 when the report says the scan stopped
 *   early or a page failed.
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
    int pages_failed;       /* pages whose bp_extract_text_ex() status was not OK (failed or truncated) */
    int pages_remaining;    /* pages_total - pages_scanned */
    int hit_limit_reached;  /* 1 if scanning stopped because max_hits was reached */
    int incomplete;         /* 1 if the scan stopped early (stop_reason != DONE),
                               unexamined pages remain, or a page failed */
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
 *   out_report may be NULL. When non-NULL it is zeroed on invalid arguments
 *   (-1) and filled on every other return.
 * Return codes:
 *   0  search ran; inspect out_report (incomplete, stop_reason, pages_failed)
 *  -1  invalid arguments, or a user-password session whose /P flags withhold
 *      copying (out_report is zeroed and no page is scanned)
 *  -3  allocation failure (out_hits/out_count still hold any valid hits found)
 * A time/page budget stop is not an error: the report says which pages were
 * left unexamined (pages_remaining, incomplete = 1).
 *
 * report.incomplete is 1 when: stop_reason is HIT_LIMIT, PAGE_BUDGET,
 * TIME_BUDGET or ALLOC; or pages_remaining > 0; or pages_failed > 0.
 * report.stop_reason == DONE with pages_failed > 0 means every page was
 * tried and the hits are complete for the pages that could be read.
 */
int bp_layout_search_ex(bp_doc *doc, const char *query, bp_search_hit **out_hits,
                        int *out_count, int max_hits,
                        int max_pages, double time_budget_seconds,
                        bp_layout_search_report *out_report);

/*
 * Reusable search cache.
 *
 * bp_layout_search_ex() (and therefore bp_search_text()) retains the
 * reading-ordered extracted spans of pages it has scanned, in a lazy,
 * per-document cache.  A later search over a retained page skips text
 * extraction and bp_layout_order() and runs the same page matcher on the
 * same spans, so hits, snippets and rectangles are unchanged.  Pages are
 * identified only by page index: a bp_doc is immutable after open.
 *
 * The cache is bounded by total charge (one allocation per retained page plus
 * its allocator overhead), not entry count.  Small pages are stored directly
 * as a ready-to-use span array followed by their text; larger pages use a
 * lossless XOR-delta layout for geometry plus varint text lengths and are
 * unpacked into one temporary allocation per hit.  Hits, snippets and boxes
 * are identical to fresh extraction.  Retention is prefix admission: pages
 * are kept while they fit, and once the budget is full new pages are rejected
 * without evicting earlier ones, so repeated scans from page 0 stay useful
 * instead of thrashing through an LRU.  Entries in use by concurrent searches
 * are pinned and trimmed entries are freed by the last release.
 *
 * Extraction uses bp_extract_text_ex().  A page whose report status is not
 * BP_EXTRACT_STATUS_OK (invalid, allocation failure, or a budget-truncated
 * prefix) is counted in report.pages_failed, is never stored, and is not
 * searched as if complete; the result is reported incomplete and
 * bp_layout_search() returns -2.  The cache object is created lazily on the
 * first search that can store a page, and bp_trim_caches() drops all entries.
 *
 * bp_searchcache_budget() maps bp_doc.mem_budget_bytes to that charge:
 *   0 (unknown)      -> 16 MiB
 *   below 96 MiB     -> 0 (tight-memory documents keep no search cache)
 *   below 192 MiB    -> 4 MiB
 *   below 384 MiB    -> 8 MiB
 *   otherwise        -> 16 MiB
 */
size_t bp_searchcache_budget(size_t doc_mem_budget_bytes);

/* Document lifecycle helpers used by bp_pdf.c.  trim keeps the cache object
 * (and its atomic slot) and drops every entry; destroy detaches the slot and
 * frees the cache.  Both are safe alongside concurrent searches: pinned
 * entries are retired and freed by the last release. */
void bp_layout_searchcache_trim(bp_doc *doc);
void bp_layout_searchcache_destroy(bp_doc *doc);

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

/* True when bp_layout_order() would split the page at a top-level gutter into
 * two substantial columns.  Lets a caller keep content-stream order on pages
 * that are not column layouts. */
int bp_layout_has_columns(const bp_text_span *spans, int count);

/* Sort spans line by line (top to bottom, left to right) and ignore column
 * gutters and table blocks.  For streams that are out of reading order with no
 * column structure to preserve. */
void bp_layout_order_lines(bp_text_span *spans, int count);

/* True when the content stream already reads as side-by-side columns: the
 * page splits into two substantial, vertically overlapping halves that the
 * stream visits without interleaving and without jumping back up the page.
 * Sorting such spans line by line would interleave the columns. */
int bp_layout_stream_is_column_major(const bp_text_span *spans, int count);

/*
 * Coalesce glyph-per-span word fragments in place.  Call on the content
 * stream's spans before sorting them into reading order, so the glyphs of a
 * word are still adjacent when the merge runs; spans that are already in
 * reading order may be merged the same way.
 *
 * Two consecutive spans are merged when
 *   - both carry visible text (NULL text and whitespace-only spans are
 *     barriers and are never merged),
 *   - they sit on one visual line according to the same overlap test
 *     bp_layout_order() uses to cluster a line,
 *   - the second span continues the line to the right: it does not begin
 *     left of the first span, its right edge lies beyond the first span's
 *     right edge, and it does not begin inside the left half of the first
 *     span (an overprint, shadow copy or duplicated fragment is left alone),
 *   - its left edge is within 0.15 of the smaller height from the first
 *     span's right edge.  That is the touching threshold: the search
 *     (bp_pageidx_build) joins two spans without a space at exactly this
 *     distance, while a word space is wider (about 0.22 to 0.32 heights).
 * Merging is pairwise along the run, so a line of touching glyph spans in
 * the same word becomes one span, and a gap wider than the threshold (a
 * word space) ends the run.
 *
 * The merged span's text is the byte-for-byte concatenation of its members'
 * texts, with no separator inserted; the text buffer of every member is
 * freed and replaced by one freshly allocated buffer.  The merged span keeps
 * the first member's font_size and every other field, and gets the union
 * bounding box of all members.  The caller must therefore own every span's
 * text buffer (as returned by bp_extract_text()) and release the compacted
 * array with bp_free_text_spans(spans, returned_count).
 *
 * Returns the compacted count (0 <= result <= count).  Slots
 * [result, count) are zeroed, so passing the original count to
 * bp_free_text_spans() is also safe.  On allocation failure the remaining
 * spans are copied unchanged (no text is ever lost) and merging stops for
 * that call.  No-op returning count when spans is NULL or count <= 1.
 * The function never reads other than the span array, modifies nothing
 * outside it, and is independent of which order produced the input.
 */
int bp_layout_merge(bp_text_span *spans, int count);

#ifdef __cplusplus
}
#endif

#endif /* BP_LAYOUT_H */
