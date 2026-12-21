/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_TYPE1_H
#define BP_TYPE1_H
#include "bp_internal.h"

/* Built-in Type 1 font program interpreter (PFA/PFB, eexec encrypted
 * CharStrings).  It is the embedded-font fallback when FreeType is not
 * compiled in; outlines are produced in the same 1000-unit em space a
 * FreeType face reports for a standard Type 1 FontMatrix. */
typedef struct bp_type1 bp_type1;

bp_type1 *bp_type1_open(const uint8_t *data, size_t len);
void bp_type1_close(bp_type1 *f);

/* Glyph index for a PostScript glyph name, 0 when the name is absent.
 * Glyph 0 is always `.notdef`, matching FT_Get_Name_Index's use by callers. */
int bp_type1_named_gid(const bp_type1 *f, const char *name);

/* Resolve a glyph (gid >= 0, otherwise by Unicode then raw code) and append
 * its outline to `out` (cleared first).  `flatness` is the cubic flattening
 * tolerance in the same 1000-unit em space.  Returns 1 when `out` received
 * contours, 0 for a blank glyph such as space, -1 when nothing resolves. */
int bp_type1_outline(bp_type1 *f, int gid, uint32_t unicode, unsigned code,
                     bp_path *out, double flatness, double *out_upem);

#endif
