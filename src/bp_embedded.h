/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_EMBEDDED_H
#define BP_EMBEDDED_H

#include "bp_internal.h"

/* Embedded-font outline renderer. Built with -DBP_HAVE_FREETYPE and linked
 * against libfreetype it covers TrueType, CFF/Type1 and CID-keyed CFF.
 * Built without FreeType and with -DBP_HAVE_STANDALONE_CFF (the Make and CMake
 * default when FreeType is off or absent) the same API renders CFF/Type 1C and
 * CID-keyed CFF through bp_cff.c, Type 1 programs (PFA/PFB) through bp_type1.c
 * and TrueType-outline faces (simple TrueType and Type0 CIDFontType2) through
 * the vendored stb_truetype; programs no backend recognises open as NULL so
 * the caller keeps its collection-font fallback. With neither macro (objects
 * compiled bare, e.g. the stub probe) the API is no-op stubs. */

typedef struct bp_embedded bp_embedded;

/* Opens face 0 of a font image in memory. `data` stays caller-owned and must remain
 * valid until bp_embedded_close(); FreeType reads it directly. An instance must be
 * used by one thread at a time. Returns NULL on invalid input or FreeType error. */
bp_embedded *bp_embedded_open(const uint8_t *data, size_t len);
bp_embedded *bp_embedded_open_index(const uint8_t *data, size_t len, int face_index);

/* Releases the instance. Safe to call with NULL. Does not touch `data`. */
void bp_embedded_close(bp_embedded *f);

/* Fills one glyph outline, in colour (r,g,b,a), into `surf` under blend mode `bm`
 * and optional 8-bit coverage mask `clip` (surf->w * surf->h bytes, may be NULL).
 * The outline is taken unscaled in font units, expressed in em (divided by
 * units_per_EM) and mapped to device space by `em_to_dev`; it is filled with the
 * non-zero winding rule, so any zoom stays resolution independent.
 *
 * gid >= 0: CID-keyed CFF/OTF faces (raw CIDFontType0C or OpenType-wrapped CFF
 *           with a CID charset, detected through FreeType): `gid` is the CID and
 *           is mapped to its glyph through the font's charset. A CID that the
 *           charset does not define returns false. All other faces (TrueType,
 *           name-keyed CFF, Type 1): `gid` is the glyph index directly.
 * gid < 0 : resolve a simple-font character code: `unicode` through the Unicode
 *           charmap first, then `code` raw through the active charmap and the
 *           face's Adobe Custom (native code) charmap, then the symbolic
 *           fallback (code in 0..0xFF through the Microsoft Symbol charmap as
 *           0xF000 + code).
 *
 * Repeated draws reuse a bounded per-instance outline cache (set-associative
 * LRU: at most 1024 entries and 4 MiB of point data by default, tunable at build
 * time with BP_EMBEDDED_CACHE_SETS, BP_EMBEDDED_CACHE_WAYS and
 * BP_EMBEDDED_CACHE_MAX_BYTES), so common glyphs skip FreeType and outline
 * flattening. An outline is cached flattened at the tolerance of the zoom that
 * built it and is reused whenever the current zoom allows that tolerance or a
 * finer one: the same zoom gives geometry identical to an uncached draw, a
 * zoom-in re-flattens once at exactly the finer tolerance, and a zoom-out reuses
 * the finer cached outline as it is (closer to the true curve, never coarser,
 * than re-flattening for the coarser zoom). CIDs absent from the charset and
 * outlines too large for the byte budget are drawn without being cached.
 *
 * Returns true when a glyph was resolved and its outline processed (blank glyphs
 * such as space included). Returns false on bad arguments, out-of-range gid or
 * unmapped CID, unresolved code, or a load error. */
bool bp_embedded_draw(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                      bp_mat em_to_dev, float r, float g, float b, float a,
                      bp_blend_mode bm, const uint8_t *clip, bp_surface *surf);

/* Borrowed outline for text rendering modes that stroke or clip text. Resolves
 * the glyph exactly as bp_embedded_draw() does (same gid/unicode/code rules) and
 * returns its flattened outline without painting it:
 *   1  *out_path is an outline in font units, owned by the glyph cache or the
 *      instance scratch buffer and valid only until the next call on f; *out_upem
 *      is the face units per em (so font units / *out_upem are em coordinates).
 *   0  the glyph resolved to a blank outline (e.g. space).
 *  -1  invalid arguments, unmapped CID, unresolved code, or a load error.
 * `em_to_dev` only selects the flattening tolerance (about 0.25 device units per
 * segment), as in bp_embedded_draw(), so the outline is as fine as the zoom
 * needs. It shares the outline cache with bp_embedded_draw(). */
int bp_embedded_outline(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                        bp_mat em_to_dev, const bp_path **out_path, double *out_upem);

/* Horizontal advance width in 1/1000 em units for a resolved glyph. */
bool bp_embedded_advance(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                         double *out_adv_1000);

/* Glyph index `name` in a name-keyed face (0 when absent, for CID-keyed faces,
 * or in builds without FreeType).  A simple font's /Differences or built-in
 * encoding can name a glyph that Unicode lookup cannot reach because the name
 * is not in the Adobe Glyph List (subset fonts such as C0043); the caller can
 * pass the returned glyph index as gid to bp_embedded_draw() /
 * bp_embedded_outline(). */
int bp_embedded_named_gid(bp_embedded *f, const char *name);
bool bp_embedded_has_custom_cmap(const bp_embedded *f);

/* True when the opened face is CID-keyed, i.e. bp_embedded_draw() treats gid >= 0
 * as a CID. Covers raw CIDFontType0C as well as CID-keyed CFF wrapped in OpenType
 * (where FT_IS_CID_KEYED alone is false). False for TrueType and name-keyed CFF. */
bool bp_embedded_is_cid_keyed(const bp_embedded *f);

/* Maps `cid` to the real glyph index of a CID-keyed face. Returns false for
 * non-CID faces or CIDs the charset does not define. `gid` may be NULL to test
 * for existence only. */
bool bp_embedded_cid_to_gid(const bp_embedded *f, uint32_t cid, uint32_t *gid);

/* Outline cache counters and bounds. `hits + misses` equals the number of draws
 * that resolved a glyph; `refines` is the subset of misses that re-flattened an
 * already cached outline at a finer tolerance. `max_entries` / `max_bytes` are the
 * compiled bounds the cache never exceeds. */
typedef struct bp_embedded_cache_stats {
    uint64_t hits;
    uint64_t misses;
    uint64_t refines;
    uint64_t evictions;
    size_t entries;
    size_t bytes;
    size_t max_entries;
    size_t max_bytes;
} bp_embedded_cache_stats;

/* Copies the cache counters of `f` into `out`. Returns false on NULL arguments or
 * in builds without FreeType (where `out` is zeroed). */
bool bp_embedded_get_stats(const bp_embedded *f, bp_embedded_cache_stats *out);

#endif /* BP_EMBEDDED_H */
