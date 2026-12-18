/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_CMAP_H
#define BP_CMAP_H

#include <stddef.h>
#include <stdint.h>

/* PDF ToUnicode CMap: maps character codes to Unicode for text extraction.
 * Reads beginbfchar and beginbfrange (single destination and array form);
 * codespace ranges and other CMap sections are skipped. Destinations are
 * UTF-16BE strings, so surrogate pairs decode to one code point. */
typedef struct bp_cmap bp_cmap;

/* Parse a ToUnicode CMap from a decoded stream. Bounded: every read is checked
 * against len, a bfrange is stored as a range and never expanded, there is no
 * recursion, and at most 131072 mapping statements are kept (any beyond that
 * are ignored). A mapping is identified by its source value and its source
 * byte length (1..4); later mappings override earlier ones for the codes they
 * cover. Returns NULL if data is NULL, len is 0, no mapping is found, or
 * allocation fails. */
bp_cmap *bp_cmap_parse(const uint8_t *data, size_t len);

/* Unicode scalar for `code`, read big-endian from `nbytes` PDF bytes (1..4).
 * Only mappings whose source has exactly that byte length match. A mapping
 * that expands to several characters yields its first Unicode scalar.
 * Returns 0 when the code is not mapped or arguments are out of range. */
uint32_t bp_cmap_lookup(const bp_cmap *map, uint32_t code, int nbytes);

/* Release a map. NULL is a no-op. */
void bp_cmap_free(bp_cmap *map);

#endif /* BP_CMAP_H */
