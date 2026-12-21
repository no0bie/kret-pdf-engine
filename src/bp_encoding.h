/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_ENCODING_H
#define BP_ENCODING_H
#include "bp_internal.h"
/* Fills `out` with one Unicode scalar per character code.  When `names` is
 * not NULL it also receives, per code, the PDF glyph name from /Differences or
 * the embedded font program's built-in encoding (arena-owned, NULL when the
 * code has no name).  Renderers use the name to select a glyph in embedded
 * faces whose glyph names are not in the Adobe Glyph List. */
void bp_encoding_init(bp_doc *doc, bp_arena *arena, bp_val *font, uint32_t out[256],
                      const char *names[256]);
/* Unicode scalar named by a glyph name in the Adobe Glyph List (uniXXXX,
 * uXXXX[XX] or an AGL name, ignoring a suffix after '.'). 0 when unknown. */
uint32_t bp_glyph_name_unicode(const char *name);
/* Unicode scalar for a PostScript glyph name (Adobe Glyph List, uniXXXX,
 * uXXXX or TeX name); 0 when the name has no Unicode mapping. */
uint32_t bp_encoding_glyph_unicode(const char *name);
#endif
