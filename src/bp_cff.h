/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_CFF_H
#define BP_CFF_H

#include "bp_internal.h"

/* Standalone CFF (Type 1C / CIDFontType0C) glyph outlines, no FreeType.
 *
 * bp_cff_open() parses face 0 of a bare CFF font program (major 1: name-keyed
 * Type 1C or CID-keyed CIDFontType0C) or of the CFF table of an OpenType
 * ('OTTO') wrapper. CFF2 is not handled: such input opens as NULL and the
 * caller keeps its fallback. Outlines come from the Type 2 charstring
 * interpreter here (every drawing, flex, hint-mask, subroutine and arithmetic
 * operator), flattened into a bp_path in font units exactly as the FreeType
 * path does. One instance must be used by one thread at a time; the input
 * bytes stay caller-owned and must outlive the handle. */

typedef struct bp_cff bp_cff;

/* Opens face 0 of `data`. Returns NULL for anything that is not a CFF 1
 * program (or an OpenType wrapper carrying a valid "CFF " table), for a
 * malformed program, or on allocation failure. Never reads outside
 * data[0..len). */
bp_cff *bp_cff_open(const uint8_t *data, size_t len);

/* Releases the handle. Safe with NULL. Does not touch `data`. */
void bp_cff_close(bp_cff *f);

/* True when the face is CID-keyed (Top DICT has ROS): gid >= 0 passed to
 * bp_cff_outline() is then a CID, mapped through the charset like FreeType. */
bool bp_cff_is_cid(const bp_cff *f);

/* Glyph index of the charset glyph named `name` in a name-keyed face, or 0
 * when the face is CID-keyed, the name is absent, or f is NULL. Exact match
 * against the CFF standard strings and the face's own String INDEX. */
int bp_cff_named_gid(bp_cff *f, const char *name);

/* Maps `cid` to its glyph index in a CID-keyed face. False for non-CID faces
 * or CIDs the charset does not define. `gid` may be NULL. */
bool bp_cff_cid_to_gid(const bp_cff *f, uint32_t cid, uint32_t *gid);

/* Simple-font code lookup, same order as the FreeType path: `unicode` through
 * the Unicode map (the OpenType cmap for a wrapper, or the AGL names built
 * from the charset for a bare name-keyed program), then `code` through that
 * map and the program's built-in encoding, then the symbolic fallback
 * (0xF000 + code, OpenType symbol cmaps). Returns the glyph index or 0. */
int bp_cff_lookup(bp_cff *f, uint32_t unicode, unsigned code);

/* Resolves one glyph and flattens its outline into the instance scratch path:
 *   gid >= 0: CID for a CID-keyed face (see bp_cff_is_cid), glyph index otherwise.
 *   gid <  0: resolved through bp_cff_lookup(unicode, code).
 * `em_to_dev` only selects the flattening tolerance (~0.25 device units).
 * Returns 1 with *out_path in font units (valid until the next call) and
 * *out_upem set to the units per em, 0 for a blank glyph, -1 for a bad
 * argument, unmapped CID or code, out-of-range glyph or charstring error. */
int bp_cff_outline(bp_cff *f, int gid, uint32_t unicode, unsigned code,
                   bp_mat em_to_dev, const bp_path **out_path, double *out_upem);

#endif /* BP_CFF_H */
