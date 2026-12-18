/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_FONT_H
#define BP_FONT_H
#include "bp_internal.h"

typedef struct bp_pdf_font bp_pdf_font;
bp_pdf_font *bp_pdf_font_get(bp_doc *doc, bp_arena *arena, bp_val *dict, bool render);
/* One decoder for painting and search geometry. NULL paint means extraction only. */
typedef struct {
    bp_font_cache *cache;
    const char *base;
    bp_mat matrix;
    const float *rgb;
    float alpha;
    bp_blend_mode blend;
    const uint8_t *clip;
    bp_surface *surface;
} bp_font_paint;
size_t bp_font_run(bp_pdf_font *font, const uint8_t *bytes, size_t len,
                   double size, double tc, double tw, const bp_font_paint *paint,
                   char *text, size_t capacity, double *advance);
#endif
