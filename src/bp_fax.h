/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_FAX_H
#define BP_FAX_H

#include "bp_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bounded, self-contained CCITTFaxDecode filter (ITU-T T.4 Group 3 and
 * T.6 Group 4) for PDF image streams. No external library is required.
 *
 * Resource bounds, checked before any allocation or decoding:
 *   - width, Columns : 1 .. BP_FAX_MAX_COLUMNS pixels
 *   - height         : 1 .. BP_FAX_MAX_ROWS scan lines
 *   - output buffer  : at most BP_FAX_MAX_BYTES bytes (ceil(width/8) * height)
 * Work is additionally bounded by the encoded bit length: every decoded run
 * or mode consumes at least one input bit, and rows never exceed the image
 * height. The call has no global state and may run concurrently. */
#define BP_FAX_MAX_COLUMNS 1048576u              /* 2^20 pixels per row */
#define BP_FAX_MAX_ROWS 16777216u                /* 2^24 scan lines */
#define BP_FAX_MAX_BYTES ((size_t)512 << 20)     /* 512 MiB packed output */

/* Decode one CCITT fax stream into a packed 1-bit PDF image.
 *
 * data, len : encoded bytes, exactly the data left after any preceding
 *             filters. data must stay valid for the duration of the call and
 *             is never read outside data[0..len). len must fit in size_t*8 bits.
 * width, height : image dimensions in pixels (/Width and /Height of the PDF
 *             image). Both must be positive and within the bounds above.
 * params    : the resolved /DecodeParms dictionary for the CCITTFaxDecode
 *             filter, or NULL. Non-dictionary values are ignored (defaults
 *             apply). Recognised keys:
 *   K (integer, default 0)
 *             < 0: Group 4 / T.6, pure two-dimensional.
 *             = 0: Group 3 1D, pure one-dimensional (also accepts streams
 *                  with no EOL codes, i.e. plain modified-Huffman rows).
 *             > 0: Group 3 mixed, one/two-dimensional. Each encoded line
 *                  carries a 1-bit dimension tag after its optional EOL, as
 *                  T.4 2D does; positive K values are treated alike.
 *   Columns (integer, default width)
 *             Coded scan-line width. Values <= 0 mean "use width". Coded
 *             pixels beyond width are discarded; if Columns < width the
 *             remaining pixels of each row are white. Values above
 *             BP_FAX_MAX_COLUMNS are rejected.
 *   Rows (integer, default height)
 *             Number of coded scan lines. Values <= 0 mean "use height". If
 *             Rows < height, only Rows lines are decoded and the rest of the
 *             image is white. Larger values are capped at height because
 *             output rows beyond the image are never produced.
 *   BlackIs1 (boolean, default false)
 *             Polarity of the packed result. With false the output uses the
 *             normal PDF sample convention (white = 1, black = 0), ready for
 *             the image's /Decode array; with true the bits are inverted
 *             (black = 1, white = 0), matching a decoder that reports the
 *             CCITT BlackIs1 flag.
 *   EncodedByteAlign (boolean, default false)
 *             If true, each encoded line begins on a byte boundary; zero
 *             fill bits before the line are skipped. If false the encoded
 *             bit stream is treated as continuous.
 *   EndOfLine (boolean, default false)
 *             If true the encoder guarantees EOL patterns. EOL patterns are
 *             always accepted when present, and K > 0 tag bits are read after
 *             them; with false an EOL is optional.
 *   EndOfBlock (boolean, default true)
 *             If true, EOL-based end-of-block markers (T.6 EOFB / T.4 RTC)
 *             are recognised and end decoding before Rows if they appear
 *             first; the remaining image rows are white. If false, the
 *             decoder requires Rows (capped at height) coded lines and an
 *             explicit end-of-block marker is not accepted in place of the
 *             missing rows.
 *   DamagedRowsBeforeError is accepted but not applied: a damaged row fails
 *             decoding instead of being replaced.
 *
 * On success returns a malloc'd buffer of ceil(width / 8) * height bytes,
 * row-major and row-aligned, which the caller releases with free(). Each row
 * holds width samples, most significant bit first; unused bits at the end of
 * a row are zero. Rows that are not decoded because Rows is smaller than
 * height, or because an end-of-block marker ends the data early, are white in
 * the selected polarity.
 *
 * Returns NULL on invalid arguments (NULL data, non-positive or oversized
 * dimensions, Columns above BP_FAX_MAX_COLUMNS, len overflow), allocator
 * failure, or malformed or truncated input that ends before the requested
 * rows or an end-of-block marker. A stream with trailing bytes after the
 * requested rows is accepted; the trailing bytes are ignored. */
uint8_t *bp_fax_decode(const uint8_t *data, size_t len, int width, int height,
                       const bp_val *params);

#ifdef __cplusplus
}
#endif

#endif /* BP_FAX_H */
