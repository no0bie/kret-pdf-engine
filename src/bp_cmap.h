/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_CMAP_H
#define BP_CMAP_H

#include <stddef.h>
#include <stdint.h>

/* PDF ToUnicode CMap: maps character codes to Unicode for text extraction.
 * Reads beginbfchar and beginbfrange (single destination and array form);
 * codespace ranges and other CMap sections are skipped. Destinations are
 * UTF-16BE strings of up to 512 bytes, so ligatures and surrogate pairs decode
 * to a sequence of Unicode scalars; unpaired surrogates decode to U+FFFD. */
typedef struct bp_cmap bp_cmap;

/* Largest number of Unicode scalars one mapping can yield (a 512-byte
 * UTF-16BE destination holds at most 256 code units). */
#define BP_CMAP_MAX_SCALARS 256u

/* Parse a ToUnicode CMap from a decoded stream. Bounded: every read is checked
 * against len, a bfrange with a single destination is stored as a range and
 * never expanded (each element of an array destination counts as one
 * statement), there is no recursion, at most 131072 mapping statements and
 * 1048576 destination UTF-16 code units are kept (any beyond that are ignored)
 * and string tokens longer than 512 bytes are skipped. A mapping is identified
 * by its source value and its source byte length (1..4); later mappings
 * override earlier ones for the codes they cover. Returns NULL if data is
 * NULL, len is 0, no mapping is found, or allocation fails. */
bp_cmap *bp_cmap_parse(const uint8_t *data, size_t len);

/* Unicode scalar for `code`, read big-endian from `nbytes` PDF bytes (1..4).
 * Only mappings whose source has exactly that byte length match. A mapping
 * that expands to several characters yields its first Unicode scalar.
 * Returns 0 when the code is not mapped or arguments are out of range. */
uint32_t bp_cmap_lookup(const bp_cmap *map, uint32_t code, int nbytes);

/* Full Unicode scalar sequence for `code`, read big-endian from `nbytes` PDF
 * bytes (1..4). Writes up to `cap` scalars to `out` and returns the number
 * written (a prefix of the sequence when `cap` is smaller than it). Returns 0
 * when the code is not mapped, arguments are out of range, `out` is NULL, or
 * `cap` is 0. Only mappings whose source has exactly that byte length match. */
size_t bp_cmap_sequence(const bp_cmap *map, uint32_t code, int nbytes,
                        uint32_t *out, size_t cap);

/* Full Unicode scalar sequence for a simple font's one-byte `code` (0..255),
 * allowing a map whose key is that value padded with leading zero bytes to two,
 * three or four bytes (e.g. <0042> for code 0x42). An exact one-byte mapping
 * always wins; a padded mapping is used only when none exists, and the latest
 * statement wins among padded widths. Distinct codes of other byte lengths are
 * never matched, and composite fonts must use bp_cmap_sequence with the code's
 * real width instead. Returns the number of scalars written (a prefix when
 * `cap` is smaller), or 0 when nothing covers `code`, `code` is above 0xFF,
 * or `out` is NULL or `cap` is 0. */
size_t bp_cmap_sequence_padded(const bp_cmap *map, uint32_t code,
                               uint32_t *out, size_t cap);

/* Release a map. NULL is a no-op. */
void bp_cmap_free(bp_cmap *map);

#endif /* BP_CMAP_H */
