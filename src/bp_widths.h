/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_WIDTHS_H
#define BP_WIDTHS_H

#include "bp_internal.h"

/* Glyph advance widths for one font, in 1000-unit glyph space.
 *
 * Simple fonts (cid == false): /FirstChar + /Widths are copied into a compact
 * dense table covering codes [first, first + count) limited to 0..255, plus
 * /FontDescriptor /MissingWidth. bp_widths_get() returns the Widths entry
 * when present, otherwise MissingWidth when the descriptor declares one,
 * otherwise -1 (unknown; the caller may substitute its own metric).
 *
 * CID fonts (cid == true): font is already the descendant CIDFont dictionary.
 * /W is compiled into sorted code runs (list form and range form, runs are
 * never expanded beyond the parsed /W elements) and /DW supplies the default
 * (1000 when absent). bp_widths_get() always returns a width, falling back to
 * DW for codes not covered by /W.
 *
 * All tables are built once at create time, so lookups never touch the PDF
 * object graph: O(1) for simple fonts, O(log n) for CID fonts. Parsing is
 * bounded by the parsed /Widths or /W array size. */
typedef struct bp_widths bp_widths;

/* Returns NULL only when the bp_widths itself cannot be allocated. A missing
 * or malformed font yields a valid empty table (simple: -1 / no MissingWidth;
 * CID: DW 1000, no runs). */
bp_widths *bp_widths_create(bp_doc *doc, bp_arena *arena, bp_val *font, bool cid);

/* Width of `code` in 1000 units. Returns -1 when w is NULL or when a simple
 * font has neither a Widths entry nor a MissingWidth for the code. */
double bp_widths_get(const bp_widths *w, unsigned code);

void bp_widths_free(bp_widths *w);

#endif /* BP_WIDTHS_H */
