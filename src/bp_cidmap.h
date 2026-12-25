/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_CIDMAP_H
#define BP_CIDMAP_H

#include "bp_internal.h"
#include "bp_cmap.h"

typedef struct bp_cidmap bp_cidmap;

/* CID encoding CMaps for Type 0 fonts (ISO 32000-2, 9.7.5).
 *
 * bp_cidmap_create builds a character-code decoder from the font's /Encoding:
 *   - a name: a predefined CMap. Identity-H and Identity-V are built in; any
 *     other name is loaded from the system Adobe CMap files (poppler-data
 *     and the usual poppler / Ghostscript / font cmap directories).
 *   - a stream: a custom CMap program. Its codespace ranges, cidchar,
 *     cidrange, notdefchar and notdefrange sections are read. The stream
 *     dictionary's /UseCMap entry (a name or another stream) and an in-program
 *     "/Name usecmap" are both honoured; mappings and codespaces of the new
 *     CMap are layered over the base, and later mappings win over earlier
 *     ones for the codes they cover.
 *   - NULL, another object type, an unreadable base, or a CMap with neither
 *     codespaces nor mappings: NULL.
 *
 * Parsing is bounded: input is capped at 8 MiB per stream/file, the usecmap
 * recursion depth is capped, at most 262144 mappings and 256 codespace ranges
 * are stored (statements beyond those caps are ignored), ranges are never
 * expanded, and every lexer read is checked against the input length. No
 * global or static mutable state is used.
 *
 * Memory for the returned map is owned by the map: release it with
 * bp_cidmap_free. The arenas passed to bp_cidmap_create are only used while
 * building it (stream decoding and object resolution). */

/* Build a CID encoding map from `encoding` (a /Encoding name or CMap stream,
 * possibly an indirect reference). Returns NULL on failure. */
bp_cidmap *bp_cidmap_create(bp_doc *doc, bp_arena *arena, bp_val *encoding);

/* Decode the next character code from bytes[0..len-1].
 *
 * On success returns the number of bytes consumed (1..4), writes the
 * big-endian code to *code and its CID to *cid, and returns that byte count.
 * A code inside the CMap's codespaces with no cidchar/cidrange mapping is
 * still a valid code: it consumes its bytes and yields the notdefrange CID,
 * or 0 when no notdefrange covers it.
 *
 * Returns 0 without consuming anything when map or bytes is NULL, len is 0,
 * the leading bytes match no codespace range (shortest matching range wins),
 * or fewer bytes remain than the matching code needs. Outputs are set to 0
 * on failure. Output pointers may be NULL if the caller does not need them.
 *
 * The map is read-only and may be shared between threads while called. */
int bp_cidmap_next(const bp_cidmap *map, const uint8_t *bytes, size_t len,
                   uint32_t *code, unsigned *cid);

/* True when the CMap writes glyphs vertically (WMode 1). NULL is false. */
bool bp_cidmap_vertical(const bp_cidmap *map);

/* Release a map. NULL is a no-op. */
void bp_cidmap_free(bp_cidmap *map);

/* System Unicode map for a registered CID character collection.
 *
 * Loads the Adobe collection CMap "<Registry>-<Ordering>-UCS2" (for example
 * Adobe-Japan1-UCS2 for Registry (Adobe), Ordering (Japan1)) from the same
 * system CMap directories as predefined encoding CMaps, and parses its
 * bfchar / bfrange mappings into a ToUnicode-style bp_cmap keyed by the
 * 2-byte CID. This is an independent, standard mapping selected by the
 * font's own /CIDSystemInfo, not a table of particular glyphs: it tells the
 * engine what a CID means for that collection. Adobe-GB1 does not come from
 * here: it is embedded (bp_cidmap_is_gb1, bp_cidmap_gb1_unicode) and works
 * with no system CMap installed.
 *
 * Returns NULL when either name is empty or not a safe CMap file name, when
 * Ordering is (Identity) (CIDs of that ordering are chosen by the producer,
 * so no collection map exists), for Adobe-GB1 (never read from disk here, so
 * a system copy cannot shadow the embedded resource), when the CMap file is
 * not installed or unreadable, or when it has no usable mapping. `registry`
 * and `ordering` point to `registry_len` / `ordering_len` bytes and need not
 * be NUL terminated. The caller releases the map with bp_cmap_free. */
bp_cmap *bp_cidmap_collection_unicode(const char *registry, size_t registry_len,
                                      const char *ordering, size_t ordering_len);

/* True when /CIDSystemInfo names exactly the Adobe-GB1 collection: Registry
 * "Adobe" and Ordering "GB1" (case sensitive, exact lengths, no path syntax).
 * Adobe-GB1 has an embedded standard Unicode map; it is never read from the
 * system, so a system Adobe-GB1-UCS2 file can neither be needed nor shadow it.
 * bp_cidmap_collection_unicode() returns NULL for this collection. */
bool bp_cidmap_is_gb1(const char *registry, size_t registry_len,
                      const char *ordering, size_t ordering_len);

/* Unicode scalar sequence for Adobe-GB1 CID `cid` from the embedded standard
 * Adobe-GB1-UCS2 resource (CMapVersion 9.000, Supplement 5, BSD-3-Clause;
 * provenance, licence and encoding in bp_gb1_ucs2_data.h). This needs no
 * system CMap file and no allocation. Most CIDs yield one scalar; CIDs
 * 0x560F, 0x5610, 0x5616 and 0x5618 yield their ideograph followed by U+FE00,
 * and CID 0x0000 yields U+FFFD as the resource defines. Supplementary scalars
 * (for example CID 0x5620 -> U+20087) are returned as single scalars.
 *
 * Writes up to `cap` scalars to `out` (a prefix when `cap` is smaller) and
 * returns how many were written. Returns 0 for a CID above 0x764B (outside
 * the resource), for a NULL `out`, or for a zero `cap`; the caller then
 * treats the CID as unknown (U+FFFD), never as a raw CID scalar. */
size_t bp_cidmap_gb1_unicode(unsigned cid, uint32_t *out, size_t cap);

#endif /* BP_CIDMAP_H */
