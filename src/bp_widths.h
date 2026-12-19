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
 * CID vertical metrics (PDF 32000-1, 9.7.4.3): /DW2 supplies the default
 * vertical components (vy = DW2[0] = 880, w1y = DW2[1] = -1000; vx has no
 * DW2 slot) and /W2 supplies individual triples {w1y, vx, vy} in the same
 * list and range forms as /W (list values are grouped in threes). A CID not
 * covered by /W2 takes w1y = DW2[1], vy = DW2[0] and vx = w0 / 2, where w0 is
 * its horizontal width from /W or /DW. Negative values are valid for all
 * three vertical metrics.
 *
 * All tables are built once at create time, so lookups never touch the PDF
 * object graph: O(1) for simple fonts, O(log n) for CID fonts. Parsing is
 * bounded by the parsed /Widths, /W or /W2 array size. /W2 storage is
 * proportional to the number of runs plus metric triples actually present:
 * a constant range costs one triple, and a list costs one triple per
 * complete three-number group parsed (incomplete groups are ignored). */
typedef struct bp_widths bp_widths;

/* Returns NULL only when the bp_widths itself cannot be allocated. A missing
 * or malformed font yields a valid empty table (simple: -1 / no MissingWidth;
 * CID: DW 1000, no runs). */
bp_widths *bp_widths_create(bp_doc *doc, bp_arena *arena, bp_val *font, bool cid);

/* Width of `code` in 1000 units. Returns -1 when w is NULL or when a simple
 * font has neither a Widths entry nor a MissingWidth for the code. */
double bp_widths_get(const bp_widths *w, unsigned code);

/* Vertical metrics for CID `cid`, in 1000-unit glyph space. Writes the vertical
 * component of the displacement vector w1 = (0, w1y), and the horizontal and
 * vertical components of the position vector v = (vx, vy). Any output pointer
 * may be NULL.
 *
 * For CID fonts with /DW2 and /W2: a CID covered by /W2 yields that triple;
 * otherwise w1y = DW2[1] (default -1000), vy = DW2[0] (default 880) and
 * vx = horizontal width(cid) / 2 (the /W width, or /DW when uncovered).
 * A missing or malformed /DW2 or /W2 falls back to those defaults; invalid
 * metric groups are ignored. When w is NULL the result is the all-defaults
 * triple (-1000, 500, 880). Simple fonts have no /W2 or /DW2 and use the DW2
 * defaults with vx = horizontal width / 2 (or 500 when the width is unknown).
 *
 * Lookup is a branchless O(log R) upper bound for R /W2 runs when the CID is
 * covered (plus a padded uint32 first table, 4 to 8 bytes per run, so a single
 * run needs no search loop); otherwise it does one horizontal width lookup
 * plus arithmetic and no /W2 search. */
void bp_widths_vertical(const bp_widths *w, unsigned cid, double *w1y, double *vx, double *vy);

void bp_widths_free(bp_widths *w);

#endif /* BP_WIDTHS_H */
