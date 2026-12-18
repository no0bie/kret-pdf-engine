/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_EMBEDDED_H
#define BP_EMBEDDED_H

#include "bp_internal.h"

/* Optional embedded-font outline renderer backed by FreeType.
 * Built with -DBP_HAVE_FREETYPE and linked against libfreetype; without that macro
 * the same API is provided as no-op stubs (open returns NULL, draw returns false). */

typedef struct bp_embedded bp_embedded;

/* Opens face 0 of a font image in memory. `data` stays caller-owned and must remain
 * valid until bp_embedded_close(); FreeType reads it directly. An instance must be
 * used by one thread at a time. Returns NULL on invalid input or FreeType error. */
bp_embedded *bp_embedded_open(const uint8_t *data, size_t len);

/* Releases the instance. Safe to call with NULL. Does not touch `data`. */
void bp_embedded_close(bp_embedded *f);

/* Fills one glyph outline, in colour (r,g,b,a), into `surf` under blend mode `bm`
 * and optional 8-bit coverage mask `clip` (surf->w * surf->h bytes, may be NULL).
 * The outline is taken unscaled in font units, expressed in em (divided by
 * units_per_EM) and mapped to device space by `em_to_dev`; it is filled with the
 * non-zero winding rule, so any zoom stays resolution independent.
 *
 * gid >= 0: use that glyph index directly.
 * gid < 0 : resolve a simple-font character code: `unicode` through the Unicode
 *           charmap first, then `code` raw through the active charmap, then the
 *           symbolic fallback (code in 0..0xFF through the Microsoft Symbol
 *           charmap as 0xF000 + code).
 *
 * Returns true when a glyph was resolved and its outline processed (blank glyphs
 * such as space included). Returns false on bad arguments, out-of-range gid,
 * unresolved code, or a load error. */
bool bp_embedded_draw(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                      bp_mat em_to_dev, float r, float g, float b, float a,
                      bp_blend_mode bm, const uint8_t *clip, bp_surface *surf);

#endif /* BP_EMBEDDED_H */
