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
bp_pdf_font *bp_pdf_font_get_outline(bp_doc *doc, bp_arena *arena, bp_val *dict);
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
    /* Text rendering modes that paint glyph outlines as paths (stroke, or clip
     * accumulation) instead of the direct fill above. When the caller also sets
     * `outline`, the run appends every glyph outline to it in user space (font
     * size, pen, Tc/Tw, Th and rise applied, CTM not applied) and draws nothing.
     * `text_to_user` maps text-space units to user space: [Th 0; 0 1; 0 rise]
     * followed by Tm, without the CTM; `ctm` is the user-to-device CTM, used to
     * choose the flattening tolerance. `outline_ok` is set by the run: true when
     * every glyph came from an embedded face (blank glyphs count as available),
     * false when any glyph needed the collection-font fallback, in which case
     * the appended path is partial and the caller must paint the normal way.
     * `matrix` remains text space -> device (text_to_user followed by ctm). */
    bp_path *outline;
    bp_mat text_to_user;
    bp_mat ctm;
    bool outline_ok;
} bp_font_paint;
size_t bp_font_run(bp_pdf_font *font, const uint8_t *bytes, size_t len,
                   double size, double tc, double tw, bp_font_paint *paint,
                   char *text, size_t capacity, double *advance);

/* Extraction with an explicit truncation result. Same decoding and advance as
 * bp_font_run(paint == NULL); *text_truncated is set true only when at least
 * one decoded scalar did not fit `capacity`, so an exact fit stays complete. */
size_t bp_font_run_text(bp_pdf_font *font, const uint8_t *bytes, size_t len,
                        double size, double tc, double tw, char *text, size_t capacity,
                        double *advance, bool *text_truncated);

/* Per-glyph extraction walk. For every character code decoded from `bytes`
 * (simple 1-byte, Identity 2-byte, or custom CMap codes) calls `emit` with:
 *   utf8/utf8_len   the full UTF-8 cluster for that code; every scalar of a
 *                   multi-character ToUnicode mapping is included, and a
 *                   missing mapping falls back to one Unicode scalar
 *   codepoint_count number of scalars written to utf8 (>= 1)
 *   code            the PDF character code
 *   advance         displacement along the writing direction in text space,
 *                   including size, Tc and Tw, before Tz: +x for horizontal
 *                   fonts, y for vertical fonts (normally negative)
 * Incomplete trailing codes and bytes outside a custom CMap's codespace are
 * skipped exactly as in bp_font_run(). Returns true after consuming `bytes`;
 * false when `emit` returned false (the caller aborted, e.g. budget/allocation).
 * `advance_out` receives the sum of advances passed to emit, even on abort. */
typedef bool (*bp_font_glyph_fn)(void *ctx, const char *utf8, size_t utf8_len,
                                 uint32_t codepoint_count, uint32_t code, double advance);
bool bp_font_walk_glyphs(const bp_pdf_font *font, const uint8_t *bytes, size_t len,
                         double size, double tc, double tw,
                         bp_font_glyph_fn emit, void *ctx, double *advance_out);
#endif
