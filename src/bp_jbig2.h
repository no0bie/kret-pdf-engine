/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_JBIG2_H
#define BP_JBIG2_H

#include "bp_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Optional JBIG2 image decoder for PDF /JBIG2Decode image streams, backed by
 * jbig2dec. Build with -DBP_HAVE_JBIG2DEC and link against libjbig2dec to
 * enable it; without that macro the same entry point is a stub returning NULL.
 *
 * PDF carries embedded JBIG2 streams: the data stream, and the optional
 * JBIG2Globals stream, are concatenations of segments without a file header and
 * use sequential organization. Both streams' inputs are bounded by
 * BP_JBIG2_MAX_INPUT_BYTES, and the decoder's own allocations are bounded by
 * BP_JBIG2_MAX_MEMORY_BYTES so a crafted stream cannot make it reserve
 * unbounded memory. Requested images must fit the dimension, pixel, and output
 * limits below; larger requests are rejected before jbig2dec is called.
 *
 * These are hard limits, not tunable settings. They keep a single decoded page
 * practical for an in-memory PDF viewer while covering large scanned pages. */
#define BP_JBIG2_MAX_DIM 65535
#define BP_JBIG2_MAX_PIXELS 268435456ULL             /* 2^28 pixels */
#define BP_JBIG2_MAX_OUTPUT_BYTES ((size_t)32u * 1024u * 1024u)
#define BP_JBIG2_MAX_INPUT_BYTES ((size_t)64u * 1024u * 1024u)
#define BP_JBIG2_MAX_MEMORY_BYTES ((size_t)256u * 1024u * 1024u)

/* Decodes one embedded JBIG2 page to a 1-bit image of exactly width x height
 * pixels (PDF's default bit depth for JBIG2 images).
 *
 * data, len       : encoded page stream; must stay valid for the call. len must
 *                   be 1..BP_JBIG2_MAX_INPUT_BYTES.
 * width, height   : expected page dimensions, i.e. the image dictionary's
 *                   /Width and /Height. Both must be 1..BP_JBIG2_MAX_DIM and
 *                   satisfy the pixel and output byte limits. They must equal
 *                   the dimensions in the stream's page information segment;
 *                   a mismatch is rejected rather than cropped or padded.
 * globals, globals_len : optional already-decoded /JBIG2Globals stream. Pass
 *                   NULL and 0 when absent. A non-NULL globals with length 0 is
 *                   treated as absent; a NULL globals with nonzero length is
 *                   rejected. globals_len must not exceed BP_JBIG2_MAX_INPUT_BYTES.
 *                   Predictor processing does not apply to JBIG2 streams.
 *
 * On success returns a malloc'd buffer of ((width + 7) / 8) * height bytes,
 * row-major and packed one bit per pixel, MSB first within each byte. Every row
 * starts on a byte boundary. Bits use PDF 1-bit image sample polarity: 0 is
 * black and 1 is white (jbig2dec's foreground bits are inverted), so the image
 * renders correctly with the default /Decode array. Unused low-order bits in
 * the last byte of each row are zero. The caller releases the buffer with
 * free().
 *
 * Returns NULL on invalid or oversized arguments, allocator failure, malformed
 * streams, truncation that leaves no complete page, a missing or unusable
 * global segment, a page dimension mismatch, or when jbig2dec is not compiled
 * in. A complete page whose end-of-page segment is absent is finished the same
 * way jbig2dec's own front end does it. The call has no global state,
 * reads only the supplied input buffers, and independent calls may run
 * concurrently. */
uint8_t *bp_jbig2_decode(const uint8_t *data, size_t len, int width, int height,
                         const uint8_t *globals, size_t globals_len);

#ifdef __cplusplus
}
#endif

#endif /* BP_JBIG2_H */
