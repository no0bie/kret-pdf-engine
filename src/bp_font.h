/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_FONT_H
#define BP_FONT_H
#include "bp_internal.h"

typedef struct bp_pdf_font bp_pdf_font;
/* Per-font state cached in the arena that owns it. `render` asks for embedded
 * font outlines (TrueType, CFF / FontFile3, Type 1) to be opened as well;
 * extraction never needs them, so a font first created for extraction is
 * completed on the first drawing request. Type 3 fonts return NULL and are the
 * renderer's business. */
bp_pdf_font *bp_pdf_font_get(bp_doc *doc, bp_arena *arena, bp_val *dict, bool render);
/* True when the font writes vertically: a composite font whose CMap has
 * WMode 1 (Identity-V, a named vertical CMap, or a custom CMap stream with
 * /WMode 1). False for horizontal fonts, simple fonts and NULL. */
bool bp_font_vertical(const bp_pdf_font *f);
/* One decoder for painting and search geometry. NULL paint means extraction only.
 * - With `paint`, the run is drawn and its advance returned; `text` is ignored.
 *   Embedded faces are used when present; CIDFontType0 glyphs are selected by
 *   CID, CIDFontType2 by CIDToGIDMap, and simple fonts let the face resolve the
 *   code (Unicode, then raw code, then symbolic).
 * - With paint == NULL the run is only decoded: the Unicode scalars of each
 *   code (all of them for a multi-character ToUnicode mapping) are written as
 *   UTF-8 to `text`, up to `capacity` bytes, and the byte count is returned.
 * - `advance` is the run's total displacement in text space along the writing
 *   direction: x when bp_font_vertical() is false, y when it is true (negative
 *   because vertical text advances downward; w1y defaults to -1000). In
 *   vertical writing each glyph's origin is the pen translated by the negative
 *   position vector -v of /W2 /DW2 (defaults vx = w0/2, vy = 880), so the
 *   pen is the glyph's vertical origin. Tc and Tw (for a single-byte code
 *   32) are included in the advance; Tj adjustments and Th are the caller's. */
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
