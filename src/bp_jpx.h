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

#ifdef __cplusplus
}
#endif

#endif /* BP_JPX_H */
