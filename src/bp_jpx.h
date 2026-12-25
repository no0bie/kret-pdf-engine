/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_JPX_H
#define BP_JPX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* JPEG 2000 decoder for PDF /JPXDecode image streams, backed by OpenJPEG.
 * Build with -DBP_HAVE_OPENJPEG and link against libopenjp2 to enable it;
 * without that macro the same entry point is a stub that always returns NULL.
 *
 * Hard resource bounds enforced before anything is allocated or decoded:
 * each image dimension may not exceed BP_JPX_MAX_DIM pixels, and the total
 * number of pixels may not exceed BP_JPX_MAX_PIXELS. Requests outside these
 * bounds are rejected instead of letting a crafted header reserve huge buffers. */
#define BP_JPX_MAX_DIM 65535
#define BP_JPX_MAX_PIXELS 134217728ULL /* 128 Mi pixels; at most 512 MiB of output */

/* Returns 1 when built with BP_HAVE_OPENJPEG and JPEG 2000 decoding is active,
 * 0 for the stub build. Lets callers and tests tell an intentionally disabled
 * stub apart from an enabled build whose decoder fails to return an image. */
int bp_jpx_available(void);

/* Decodes a JPEG 2000 image held entirely in memory. Both the JP2 file format
 * (the standard JPXDecode payload) and a raw J2K codestream are accepted.
 *
 * data, len : encoded bytes; data must stay valid for the duration of the call.
 * width, height : expected image dimensions, i.e. the PDF image dictionary's
 *                 /Width and /Height. Both must be positive, within the bounds
 *                 above, and equal to the dimensions carried by the JPEG 2000
 *                 header; a mismatch is rejected rather than cropped or scaled.
 * components : optional out parameter, set to 0 on entry and on failure. On
 *              success it receives the number of interleaved channels:
 *                1 = grayscale, 3 = RGB, 4 = CMYK.
 *              SYCC / EYCC colour spaces with three components are converted
 *              to RGB. JP2 images carrying an alpha channel (RGB+alpha,
 *              grayscale+alpha) and any other component layout are rejected.
 *
 * On success returns a malloc'd buffer of width * height * (*components) bytes,
 * row-major, interleaved 8-bit samples, which the caller releases with free().
 * Samples of any bit depth (1..16 bits) or signedness are rescaled to the full
 * 0..255 range; gray, RGB and CMYK samples keep their component order and are
 * not inverted or otherwise transformed.
 *
 * Returns NULL on invalid arguments, allocator failure, malformed, truncated
 * or unsupported input, dimension mismatch, or when OpenJPEG is not compiled
 * in. The call never reads outside data[0..len) and never uses global state,
 * so independent calls may run concurrently. */
uint8_t *bp_jpx_decode(const uint8_t *data, size_t len, int width, int height,
                       int *components);

/* Memory-saving decode for large scanned pages. Same image, same output
 * encoding as bp_jpx_decode(), but when the full-resolution image is much
 * larger than the destination needs, OpenJPEG is asked to decode natively at
 * a coarser wavelet resolution (cp_reduce) instead of decoding every sample
 * and scaling afterwards. The caller then receives a smaller interleaved
 * 8-bit image, so peak decoder memory and CPU drop roughly in proportion to
 * the pixel count: a reduction of r halves each side (4^r fewer pixels).
 *
 * target_max_dim : desired longest decoded side. <= 0 means full resolution;
 *                  the call is then exactly equivalent to bp_jpx_decode()
 *                  (same bytes, same result). For a positive value the
 *                  decoder picks the smallest native reduction r >= 0 for
 *                  which ceil(max(width, height) / 2^r) is still at least
 *                  target_max_dim, so the decoded image never has fewer
 *                  pixels along its longest side than requested (the result
 *                  is between target_max_dim and 2 * target_max_dim on that
 *                  side). r is bounded by the codestream's available
 *                  resolutions and by keeping every side >= 1 pixel. If a
 *                  reduced decode fails for any reason the next finer native
 *                  resolution is tried, ending with the full-resolution
 *                  decode, so the call only returns NULL when no resolution
 *                  (including full) can be decoded.
 * out_width, out_height : optional out parameters (either may be NULL), set
 *                  to 0 on entry and on failure. On success they receive the
 *                  decoded dimensions ceil(width / 2^r) and
 *                  ceil(height / 2^r) for the reduction actually used, both
 *                  equal to width,height when r == 0.
 * components     : as for bp_jpx_decode().
 *
 * On success returns a malloc'd buffer of
 * (*out_width) * (*out_height) * (*components) bytes, row-major, interleaved,
 * laid out exactly like a full-resolution bp_jpx_decode() result at those
 * dimensions; the caller releases it with free(). Input validation and the
 * dimension / pixel bounds are the same as bp_jpx_decode(). */
uint8_t *bp_jpx_decode_target(const uint8_t *data, size_t len, int width,
                              int height, int target_max_dim, int *out_width,
                              int *out_height, int *components);

#ifdef __cplusplus
}
#endif

#endif /* BP_JPX_H */
