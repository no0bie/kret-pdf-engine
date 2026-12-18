/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_ICC_H
#define BP_ICC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Optional ICCBased colour conversion for 8-bit PDF image samples, backed by
 * LittleCMS2. Build with -DBP_HAVE_LCMS2 and link against liblcms2 to enable
 * it. Without that macro the entry points are stubs: bp_icc_available()
 * returns 0 and every otherwise valid open or one-shot conversion reports
 * BP_ICC_ERR_UNAVAILABLE without touching the destination buffer.
 *
 * A validated Gray, RGB or CMYK ICC profile is converted to 8-bit sRGB encoded
 * with LittleCMS's built-in sRGB profile, using relative colorimetric intent
 * and black point compensation. The input samples are 8-bit device values in
 * the profile's colour space, interleaved and packed in PDF component order
 * (Gray: 1 byte, RGB: 3 bytes, CMYK: 4 bytes). No /Decode array, bit unpacking
 * or inversion is performed here: the caller must already have expanded the
 * image to 8-bit samples and applied its PDF decoding.
 *
 * All transforms are bounded. A profile may be at most
 * BP_ICC_MAX_PROFILE_BYTES bytes, giving at most BP_ICC_MAX_PIXELS pixels and
 * 3 * BP_ICC_MAX_PIXELS output bytes per call. Requests exceeding those limits
 * are rejected, not truncated. */
#define BP_ICC_MAX_PROFILE_BYTES (16ULL * 1024ULL * 1024ULL)
#define BP_ICC_MAX_PIXELS 134217728ULL /* 2^27 pixels; 384 MiB of RGB output */

/* Result codes. Zero is success; every failure is positive. No conversion
 * entry point modifies the destination buffer when it returns a failure, so a
 * caller can keep its existing /Alternate or Device* conversion as fallback. */
typedef enum bp_icc_status {
    BP_ICC_OK = 0,
    BP_ICC_ERR_ARGUMENT,    /* null pointer, bad component count, zero pixels,
                             * wrong destination length, or overlapping buffers */
    BP_ICC_ERR_UNAVAILABLE, /* built without BP_HAVE_LCMS2 */
    BP_ICC_ERR_LIMIT,       /* profile or pixel count above the hard bounds */
    BP_ICC_ERR_PROFILE,     /* malformed/unsupported profile, or component
                             * count does not match the profile colour space */
    BP_ICC_ERR_ALLOC,       /* allocation failure */
    BP_ICC_ERR_TRANSFORM    /* LittleCMS could not build the conversion */
} bp_icc_status;

/* Reusable batch transform. Independent handles and one-shot conversions may
 * be used concurrently; a single handle must not be used by two threads at
 * the same time. */
typedef struct bp_icc_transform bp_icc_transform;

/* Returns 1 when built with BP_HAVE_LCMS2 and LittleCMS2 support is active,
 * 0 for the stub build. */
int bp_icc_available(void);

/* Validates an embedded ICC profile and opens a reusable Gray/RGB/CMYK to
 * sRGB batch transform. components is the PDF ICCBased /N value and must be
 * 1 (Gray), 3 (RGB) or 4 (CMYK); it must match the profile's data colour
 * space. On success *out_transform receives a handle for bp_icc_apply() and
 * bp_icc_close(). On every failure *out_transform is set to NULL.
 *
 * Profile validation is deliberately stricter than merely handing bytes to
 * LittleCMS. The request is accepted only when:
 *   - profile_len is at most BP_ICC_MAX_PROFILE_BYTES and at least 132;
 *   - the big-endian ICC header size is 132..profile_len (it may be smaller
 *     than profile_len when trailing bytes follow the profile). Only that
 *     declared prefix is given to LittleCMS; a larger declared size, an
 *     oversized request, or a truncated profile is rejected;
 *   - the 'acsp' signature is present and the ICC major version is 2 or 4;
 *   - the device class is input ('scnr'), display ('mntr') or output ('prtr');
 *     device-link, abstract and named-colour profiles are rejected;
 *   - the data colour space is 'GRAY' for 1 component, 'RGB ' for 3, or
 *     'CMYK' for 4, and the profile connection space is 'XYZ ' or 'Lab ';
 *   - the tag count is 1..4096, the whole tag table fits in the declared
 *     profile size, and every tag has a payload of at least 4 bytes that lies
 *     entirely after the tag table and inside the declared size;
 *   - LittleCMS can open the declared prefix, agrees with the parsed class,
 *     colour space and connection space, and creates the sRGB transform.
 *
 * Returns BP_ICC_OK, BP_ICC_ERR_UNAVAILABLE (stub build), or one of the error
 * codes above. The profile bytes need not remain valid after this call. */
int bp_icc_open(const uint8_t *profile, size_t profile_len, int components,
                bp_icc_transform **out_transform);

/* Converts pixels interleaved input samples to interleaved 8-bit sRGB in one
 * LittleCMS batch call. src holds pixels * components bytes; dst_rgb must be
 * non-NULL and dst_rgb_len must equal pixels * 3 exactly. pixels must be
 * 1..BP_ICC_MAX_PIXELS. The buffers must not overlap and must each hold the
 * stated number of bytes.
 *
 * Returns BP_ICC_OK after all pixels are written, or a failure code with
 * dst_rgb untouched. A failed call does not consume or invalidate transform,
 * which may be reused or closed. */
int bp_icc_apply(bp_icc_transform *transform, const uint8_t *src, size_t pixels,
                 uint8_t *dst_rgb, size_t dst_rgb_len);

/* Releases a handle. NULL is ignored. */
void bp_icc_close(bp_icc_transform *transform);

/* One-shot equivalent of bp_icc_open(), bp_icc_apply() and bp_icc_close() for
 * a single image buffer. The same profile, buffer, limit and non-modification
 * rules apply. On any failure dst_rgb is untouched; callers should then use
 * their /Alternate or default Device colour conversion. */
int bp_icc_to_srgb(const uint8_t *profile, size_t profile_len, int components,
                   const uint8_t *src, size_t pixels,
                   uint8_t *dst_rgb, size_t dst_rgb_len);

#ifdef __cplusplus
}
#endif

#endif /* BP_ICC_H */
