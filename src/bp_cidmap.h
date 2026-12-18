/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_CIDMAP_H
#define BP_CIDMAP_H

#include "bp_internal.h"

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

#endif /* BP_CIDMAP_H */
