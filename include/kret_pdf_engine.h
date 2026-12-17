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

/* Text extraction & search */
int bp_extract_text(bp_doc *doc, int page_idx, bp_text_span **out_spans, int *out_count);
void bp_free_text_spans(bp_text_span *spans, int count);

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

#ifdef __cplusplus
}
#endif

#endif /* KRET_PDF_ENGINE_H */
