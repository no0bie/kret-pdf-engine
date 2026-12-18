/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef KRET_PDF_ENGINE_H
#define KRET_PDF_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KRET_PDF_ENGINE_VERSION "0.1.0"

typedef struct bp_doc bp_doc;

typedef struct bp_page_box {
    double x0, y0, x1, y1;   /* CropBox (fallback MediaBox) in default PDF user units */
    double user_unit;        /* /UserUnit (default 1.0) */
    int rotate;              /* 0, 90, 180, 270 */
} bp_page_box;

typedef struct bp_render_opts {
    int num_threads;         /* 0 = auto (all available cores) */
    int use_viewport;        /* 0 = fit full page into wpx x hpx; 1 = render crop rect [vx0,vy0,vx1,vy1] in normalized [0..1] page coords */
    double vx0, vy0, vx1, vy1; /* Normalized viewport in rotated display coords (top-down y: 0=top, 1=bottom) */
    uint32_t bg_rgba;        /* Background RGBA8888 (default 0xFFFFFFFF white if 0) */
    const char *font_dir;    /* Optional directory containing fallback TTF fonts */
} bp_render_opts;

typedef struct bp_text_span {
    char *text;              /* UTF-8 string */
    double x0, y0, x1, y1;   /* Bounding box in rotated top-down normalized [0..1] page coords */
    double font_size;        /* Font size in points */
} bp_text_span;

typedef struct bp_search_hit {
    int page_idx;            /* 0-based page index */
    char snippet[256];       /* Context snippet around match */
    double x0, y0, x1, y1;   /* Normalized [0..1] match bbox */
} bp_search_hit;

typedef struct bp_outline_item {
    char *title;
    int page_idx;            /* 0-based target page, or -1 if unknown */
    int level;               /* Nesting depth (0 = top-level) */
} bp_outline_item;

typedef struct bp_annot {
    char *subtype;           /* Text, Highlight, Underline, StrikeOut, FreeText, etc. */
    char *author;            /* /T */
    char *contents;          /* /Contents */
    double x0, y0, x1, y1;   /* Normalized [0..1] top-down rect */
    float color[3];          /* RGB [0..1] */
} bp_annot;

/* Version string */
const char *bp_version(void);

/* Document lifecycle */
bp_doc *bp_open_file(const char *path, char *err_buf, size_t err_cap);
bp_doc *bp_open_memory(const uint8_t *data, size_t len, char *err_buf, size_t err_cap);
void bp_close(bp_doc *doc);

/* Page metadata */
int bp_page_count(const bp_doc *doc);
int bp_page_info(bp_doc *doc, int page_idx, bp_page_box *out);

/* Render page (0-based) into caller-allocated RGBA8888 buffer (wpx * hpx * 4 bytes).
 * Returns 0 on success, non-zero on error. */
int bp_render_page(bp_doc *doc, int page_idx, int wpx, int hpx,
                   const bp_render_opts *opts, uint8_t *rgba_out);

/* Text extraction & search
 *
 * bp_extract_text() keeps its historical return contract: 0 for every
 * readable page, including one whose extraction stopped at an internal
 * budget or hit an allocation failure (the returned spans are then empty or
 * a valid prefix), -1 for invalid arguments/page. A budget-limited result is
 * a valid prefix, not the whole page. Use bp_extract_text_ex() when that
 * distinction matters. */
int bp_extract_text(bp_doc *doc, int page_idx, bp_text_span **out_spans, int *out_count);
void bp_free_text_spans(bp_text_span *spans, int count);

/* Work budgets of the content-stream extraction walk. A budget hit is never
 * silent in bp_extract_text_ex() / bp_extract_char_quads(): the report sets
 * the matching BP_EXTRACT_FLAG_*. Operator, span/run, cluster, form, depth
 * and decoded-text limits stop the walk; a page content stream over its raw
 * byte budget is skipped before parsing; an oversized Form XObject is skipped
 * and the surrounding walk continues. The output is always the valid prefix
 * accumulated before the cut, and TRUNCATED is also returned when only an
 * oversized Form was skipped, because such a page is not known to be complete. */
#define BP_EXTRACT_BUDGET_OPS          500000u
#define BP_EXTRACT_BUDGET_RUNS         20000u
#define BP_EXTRACT_BUDGET_CLUSTERS     100000u
#define BP_EXTRACT_BUDGET_FORMS        256u
#define BP_EXTRACT_BUDGET_FORM_DEPTH   16u
#define BP_EXTRACT_BUDGET_CONTENT_BYTES (4u * 1024u * 1024u)
#define BP_EXTRACT_BUDGET_FORM_BYTES    (4u * 1024u * 1024u)
#define BP_EXTRACT_BUDGET_RUN_TEXT      4096u
#define BP_EXTRACT_BUDGET_TEXT_BYTES    (16u * 1024u * 1024u)

typedef enum bp_extract_status {
    BP_EXTRACT_STATUS_INVALID   = -1, /* bad arguments or unreadable page; output is NULL/empty */
    BP_EXTRACT_STATUS_ALLOC     = -3, /* allocation failed; output is NULL/empty */
    BP_EXTRACT_STATUS_OK        = 0,  /* every stream reachable within the budgets was decoded */
    BP_EXTRACT_STATUS_TRUNCATED = 1   /* valid partial result; report.flags says which budgets stopped it */
} bp_extract_status;

#define BP_EXTRACT_FLAG_OPS          (1u << 0) /* BP_EXTRACT_BUDGET_OPS operators seen */
#define BP_EXTRACT_FLAG_RUNS         (1u << 1) /* BP_EXTRACT_BUDGET_RUNS spans/text-show runs collected */
#define BP_EXTRACT_FLAG_CLUSTERS     (1u << 2) /* BP_EXTRACT_BUDGET_CLUSTERS glyph clusters emitted (char API) */
#define BP_EXTRACT_FLAG_TEXT         (1u << 3) /* decoded UTF-8 did not fit the run or page text budget */
#define BP_EXTRACT_FLAG_FORMS        (1u << 4) /* BP_EXTRACT_BUDGET_FORMS Form visits made; the next Do stops the walk */
#define BP_EXTRACT_FLAG_DEPTH        (1u << 5) /* Form nesting reached BP_EXTRACT_BUDGET_FORM_DEPTH */
#define BP_EXTRACT_FLAG_CONTENT_SIZE (1u << 6) /* page content exceeds BP_EXTRACT_BUDGET_CONTENT_BYTES; not decoded */
#define BP_EXTRACT_FLAG_FORM_SIZE    (1u << 7) /* a Form XObject exceeds BP_EXTRACT_BUDGET_FORM_BYTES; skipped */
#define BP_EXTRACT_FLAG_ALLOC        (1u << 8) /* allocation failed while building the output */
#define BP_EXTRACT_FLAG_TRUNCATED    0xFFu    /* every flag except ALLOC means the walk stopped early */

typedef struct bp_extract_report {
    int status;          /* BP_EXTRACT_STATUS_*; same value returned by the function */
    unsigned int flags;  /* BP_EXTRACT_FLAG_* bit mask, 0 when status is OK */
} bp_extract_report;

/* Same parameters as bp_extract_text(), plus an explicit completion report
 * (out_report may be NULL). On BP_EXTRACT_STATUS_TRUNCATED, *out_spans and
 * *out_count hold the valid prefix; flags name every budget reached. On
 * INVALID/ALLOC, *out_spans is NULL and *out_count is 0. */
int bp_extract_text_ex(bp_doc *doc, int page_idx, bp_text_span **out_spans,
                       int *out_count, bp_extract_report *out_report);

/* Per-character (glyph-cell) quads, in PDF content-stream order.
 *
 * bp_extract_char_quads() collects one bp_char_quad per decoded character code (one
 * glyph cluster) and concatenates the cluster texts into char_page->text.
 * Cluster i is the UTF-8 slice [text + text_start, text + text_start +
 * text_len), so total text maps byte-for-byte onto the quad array: clusters
 * are contiguous and never overlap. A ToUnicode mapping that expands one code
 * to several Unicode scalars, such as a fi ligature mapping to U+0066 U+0069,
 * stays one cluster with codepoint_count > 1 and BP_CHAR_FLAG_LIGATURE set;
 * both characters map to that one quad. The text contains only decoded
 * clusters: TJ numeric gaps do not insert synthetic spaces, while a real
 * space character is a cluster of its own.
 *
 * Geometry: x/y[0..3] are the four corners of the glyph's text cell in
 * rotated top-down normalized page coordinates [0,1]^2, ordered top-left,
 * top-right, bottom-right, bottom-left in the text's own coordinate system
 * (before rotation), then mapped through the text matrix, CTM and page
 * /Rotate/CropBox. Rotated or sheared text therefore yields a rotated or
 * sheared quad, not an axis-aligned approximation; each corner is clamped to
 * [0,1]. x0/y0/x1/y1 are the axis-aligned bounds of those corners.
 *
 * Cells use the same text-space bands as bp_text_span: in horizontal writing
 * a cell spans the pen to the next pen and y = rise + [-0.20, +0.85] font
 * size; in vertical (WMode 1) writing it spans x = [-0.50, +0.50] font size
 * scaled by Tz, with the cell hanging from the vertical origin at the pen:
 * [pen + advance + 0.12 fs, pen + 0.12 fs] for downward advances and
 * [pen - 0.88 fs, pen + advance - 0.88 fs] for upward advances, plus rise.
 * Horizontal advances and cell widths include Tz; Tc/Tw follow the font
 * decoder, and TJ adjustments move the pen without creating clusters.
 * font_size is the effective absolute size used (12 when Tf is zero).
 *
 * out_page receives an allocation to release with bp_free_char_quads(), even
 * when TRUNCATED is returned. On INVALID/ALLOC it is NULL. */
typedef struct bp_char_quad {
    double x[4];              /* corners: local TL, TR, BR, BL mapped to normalized page coords */
    double y[4];
    double x0, y0, x1, y1;    /* axis-aligned bounds of x[]/y[] after clamping */
    double font_size;         /* effective absolute font size in points */
    uint32_t text_start;      /* UTF-8 byte offset into bp_char_page.text */
    uint32_t text_len;        /* UTF-8 byte length of this cluster (>= 1) */
    uint32_t codepoint_count; /* Unicode scalars in this cluster (>= 1) */
    uint32_t flags;           /* BP_CHAR_FLAG_* */
    uint8_t writing_mode;     /* 0 = horizontal (WMode 0), 1 = vertical (WMode 1) */
    uint8_t reserved[7];      /* zero */
} bp_char_quad;

#define BP_CHAR_FLAG_VERTICAL (1u << 0) /* WMode 1 vertical writing */
#define BP_CHAR_FLAG_LIGATURE (1u << 1) /* one code mapped to >1 scalars (ligature/expansion) */

typedef struct bp_char_page {
    char *text;            /* all clusters concatenated in content-stream order, NUL-terminated */
    size_t text_len;       /* UTF-8 bytes, excluding the NUL */
    bp_char_quad *quads;   /* quad_count clusters, same order as text */
    int quad_count;
} bp_char_page;

int bp_extract_char_quads(bp_doc *doc, int page_idx, bp_char_page **out_page,
                          bp_extract_report *out_report);
void bp_free_char_quads(bp_char_page *page);

/* SEARCH INTEGRATION (bp_layout.c owns the search loop and span cache):
 * bp_layout_search_ex() calls bp_extract_text(), so a budget-truncated page
 * is currently indistinguishable from a complete one and is counted as
 * complete. To surface truncation there:
 *   1. Call bp_extract_text_ex(..., &er) instead. On INVALID/ALLOC keep the
 *      existing pages_failed path. On TRUNCATED still match the returned
 *      spans, but mark the page incomplete (for example a new stop reason
 *      BP_LAYOUT_STOP_PAGE_TRUNCATED and report.incomplete = 1) and have
 *      bp_layout_search() return -2 when any report says incomplete; that
 *      preserves its documented "no partial success caused by an internal
 *      cap is returned as 0" contract.
 *   2. The reusable span cache stores only spans and count. Add one
 *      truncated bit per bp_sc_page, set it in bp_sc_offer(), carry it into
 *      the per-page match result, and clear it with the entry. Otherwise a
 *      second search served from cache loses the truncation status.
 *   3. Do not store bp_char_page results in the span cache or mix them with
 *      ordered/merged spans: quads are content-stream order and use their
 *      own ownership (bp_free_char_quads). Search keeps using spans.
 *   4. bp_layout_search()/bp_search_text() status codes stay 0/-1/-2/-3;
 *      detailed reasons belong in bp_layout_search_report and in callers
 *      that request bp_extract_text_ex() directly. */
int bp_search_text(bp_doc *doc, const char *query, bp_search_hit **out_hits,
                   int *out_count, int max_hits);
void bp_free_search_hits(bp_search_hit *hits);

/* Outlines & Annotations */
int bp_get_outlines(bp_doc *doc, bp_outline_item **out_items, int *out_count, int max_items);
void bp_free_outlines(bp_outline_item *items, int count);

int bp_get_annotations(bp_doc *doc, int page_idx, bp_annot **out_annots, int *out_count);
void bp_free_annotations(bp_annot *annots, int count);

/* Release all non-essential internal render/font/ObjStm caches and trim heap back to OS */
void bp_trim_caches(bp_doc *doc);

/* Opt-in adjacent page prefetch for manual navigation (cooperative).
 *
 * Off unless the viewer calls bp_doc_prefetch_note_manual_nav(): with no call
 * there is no allocation, no extra render, no background thread and no change
 * to bp_render_page(). After a user-driven page change settles, call
 * note_manual_nav() with the page just rendered (0-based), its pixel size and
 * options, and the travel direction (+1 forward, -1 backward, 0 unknown). At
 * most the two immediate neighbours are queued; a new note replaces any older
 * queue. Options and opts->font_dir are copied. Nothing is queued when the
 * image cannot fit the document's page-cache budget, or when the page has no
 * neighbours. Returns the number of targets queued (0, 1 or 2).
 *
 * Prefetch is caller-scheduled because one bp_doc is not a concurrent-render
 * API. Call bp_doc_prefetch_step() from the document owner thread, or inside
 * the same per-document serialization used for foreground renders, only when
 * no foreground render of that document is in flight. Each call performs at
 * most one render pass of one adjacent page. Two passes prime the lazy page
 * cache so the next foreground render of that neighbour is a cache hit. It
 * returns 1 when a pass ran (call again while idle), 0 when there is nothing
 * to do, the work was superseded or the pass could not be allocated, and
 * negative when the render failed.
 *
 * bp_doc_prefetch_cancel() drops queued work and supersedes an in-flight
 * pass. bp_trim_caches() also trims prefetch (work and scratch image), and
 * bp_close() waits for an in-flight step and releases it. None of these may
 * be called concurrently with bp_close(). */
int bp_doc_prefetch_note_manual_nav(bp_doc *doc, int page_idx, int wpx, int hpx,
                                    const bp_render_opts *opts, int direction);
int bp_doc_prefetch_step(bp_doc *doc);
void bp_doc_prefetch_cancel(bp_doc *doc);

#ifdef __cplusplus
}
#endif

#endif /* KRET_PDF_ENGINE_H */
