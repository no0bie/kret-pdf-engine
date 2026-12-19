/* SPDX-License-Identifier: AGPL-3.0-only */
/* Optional bounded ICCBased colour conversion for PDF image samples, backed by
 * LittleCMS2 (BP_HAVE_LCMS2). See bp_icc.h for the full contract. */
#include "bp_icc.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define BP_ICC_HEADER_BYTES 132u
#define BP_ICC_MAX_TAGS 4096u
#define BP_ICC_MIN_TAG_BYTES 4u

static bool bp_icc_valid_components(int components) {
    return components == 1 || components == 3 || components == 4;
}

#ifdef BP_HAVE_LCMS2
/* Profile parsing is only needed by the LittleCMS-backed build; the stub must
 * report unavailable without interpreting any caller bytes. */
typedef struct bp_icc_layout {
    uint32_t declared_size;
    uint32_t tag_count;
} bp_icc_layout;

static uint32_t bp_icc_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static bool bp_icc_signature_is(const uint8_t *p, const char sig[4]) {
    return memcmp(p, sig, 4u) == 0;
}

static bool bp_icc_valid_class(const uint8_t *p) {
    return bp_icc_signature_is(p, "scnr") || bp_icc_signature_is(p, "mntr") ||
           bp_icc_signature_is(p, "prtr");
}

static bool bp_icc_valid_space(const uint8_t *p, int components) {
    if (components == 1) return bp_icc_signature_is(p, "GRAY");
    if (components == 3) return bp_icc_signature_is(p, "RGB ");
    if (components == 4) return bp_icc_signature_is(p, "CMYK");
    return false;
}

/* Checks the fixed header and the complete tag directory without trusting any
 * length or offset field from the profile. Only the declared profile prefix is
 * ever inspected, so trailing stream bytes cannot affect validation. */
static bp_icc_status bp_icc_validate_layout(const uint8_t *profile,
                                            size_t profile_len,
                                            int components,
                                            bp_icc_layout *out) {
    if (!profile || profile_len < BP_ICC_HEADER_BYTES) return BP_ICC_ERR_PROFILE;

    uint32_t declared = bp_icc_be32(profile);
    if (declared < BP_ICC_HEADER_BYTES || (size_t)declared > profile_len) {
        return BP_ICC_ERR_PROFILE;
    }
    if ((size_t)declared > (size_t)BP_ICC_MAX_PROFILE_BYTES) return BP_ICC_ERR_LIMIT;

    /* Bytes 8 and 9 hold the ICC major and minor version in BCD. */
    unsigned major = profile[8];
    if (major != 2u && major != 4u) return BP_ICC_ERR_PROFILE;

    if (!bp_icc_signature_is(profile + 36, "acsp")) return BP_ICC_ERR_PROFILE;
    if (!bp_icc_valid_class(profile + 12)) return BP_ICC_ERR_PROFILE;
    if (!bp_icc_valid_space(profile + 16, components)) return BP_ICC_ERR_PROFILE;
    if (!bp_icc_signature_is(profile + 20, "XYZ ") &&
        !bp_icc_signature_is(profile + 20, "Lab ")) {
        return BP_ICC_ERR_PROFILE;
    }

    uint32_t tag_count = bp_icc_be32(profile + 128);
    if (tag_count == 0 || tag_count > BP_ICC_MAX_TAGS) return BP_ICC_ERR_PROFILE;
    if ((uint64_t)tag_count * 12u > (uint64_t)declared - BP_ICC_HEADER_BYTES) {
        return BP_ICC_ERR_PROFILE;
    }
    size_t tag_end = BP_ICC_HEADER_BYTES + (size_t)tag_count * 12u;

    for (uint32_t i = 0; i < tag_count; i++) {
        const uint8_t *entry = profile + BP_ICC_HEADER_BYTES + (size_t)i * 12u;
        uint32_t offset = bp_icc_be32(entry + 4);
        uint32_t size = bp_icc_be32(entry + 8);
        if (size < BP_ICC_MIN_TAG_BYTES) return BP_ICC_ERR_PROFILE;
        if ((size_t)offset < tag_end || (size_t)offset > (size_t)declared) {
            return BP_ICC_ERR_PROFILE;
        }
        if ((uint64_t)size > (uint64_t)declared - (uint64_t)offset) {
            return BP_ICC_ERR_PROFILE;
        }
    }

    out->declared_size = declared;
    out->tag_count = tag_count;
    return BP_ICC_OK;
}
#endif /* BP_HAVE_LCMS2 */

/* Shared batch argument check, used before LittleCMS is involved. Every check
 * completes before the destination is written, which is what makes fallback
 * safe: a failed conversion leaves dst_rgb untouched. */
static bp_icc_status bp_icc_check_batch(int components, const uint8_t *src,
                                        size_t pixels, const uint8_t *dst_rgb,
                                        size_t dst_rgb_len) {
    if (!bp_icc_valid_components(components)) return BP_ICC_ERR_ARGUMENT;
    if (!src || !dst_rgb || pixels == 0) return BP_ICC_ERR_ARGUMENT;
    if ((uint64_t)pixels > (uint64_t)BP_ICC_MAX_PIXELS) return BP_ICC_ERR_LIMIT;

    size_t out_bytes = pixels * 3u; /* safe: bounded by BP_ICC_MAX_PIXELS */
    if (dst_rgb_len != out_bytes) return BP_ICC_ERR_ARGUMENT;

    size_t in_bytes = pixels * (size_t)components; /* bounded by 4 * 2^27 */
    uintptr_t src_addr = (uintptr_t)src;
    uintptr_t dst_addr = (uintptr_t)dst_rgb;
    if (src_addr <= dst_addr) {
        if ((uintptr_t)(dst_addr - src_addr) < in_bytes) return BP_ICC_ERR_ARGUMENT;
    } else {
        if ((uintptr_t)(src_addr - dst_addr) < out_bytes) return BP_ICC_ERR_ARGUMENT;
    }
    return BP_ICC_OK;
}

#ifdef BP_HAVE_LCMS2

#include <lcms2.h>

struct bp_icc_transform {
    cmsHTRANSFORM transform;
    int components;
};

int bp_icc_available(void) {
    return 1;
}

int bp_icc_open(const uint8_t *profile, size_t profile_len, int components,
                bp_icc_transform **out_transform) {
    if (out_transform) *out_transform = NULL;
    if (!out_transform || !profile) return BP_ICC_ERR_ARGUMENT;
    if (!bp_icc_valid_components(components)) return BP_ICC_ERR_ARGUMENT;
    if (profile_len > (size_t)BP_ICC_MAX_PROFILE_BYTES) return BP_ICC_ERR_LIMIT;

    bp_icc_layout layout;
    bp_icc_status status = bp_icc_validate_layout(profile, profile_len, components, &layout);
    if (status != BP_ICC_OK) return status;

    /* LittleCMS receives only the validated declared prefix, never trailing
     * bytes that merely happened to share the PDF stream. */
    cmsHPROFILE input = cmsOpenProfileFromMem(profile, (cmsUInt32Number)layout.declared_size);
    if (!input) return BP_ICC_ERR_PROFILE;

    /* Cross-check LittleCMS's parsed header against the fields checked above.
     * This guards against a malformed header being interpreted differently. */
    cmsProfileClassSignature klass = cmsGetDeviceClass(input);
    cmsColorSpaceSignature colour = cmsGetColorSpace(input);
    cmsColorSpaceSignature pcs = cmsGetPCS(input);
    cmsColorSpaceSignature expected_colour =
        (components == 1) ? cmsSigGrayData :
        (components == 4) ? cmsSigCmykData : cmsSigRgbData;
    bool parsed_ok =
        (klass == cmsSigInputClass || klass == cmsSigDisplayClass ||
         klass == cmsSigOutputClass) &&
        colour == expected_colour &&
        (pcs == cmsSigXYZData || pcs == cmsSigLabData);
    if (!parsed_ok) {
        cmsCloseProfile(input);
        return BP_ICC_ERR_PROFILE;
    }

    cmsHPROFILE output = cmsCreate_sRGBProfile();
    if (!output) {
        cmsCloseProfile(input);
        return BP_ICC_ERR_ALLOC;
    }

    cmsUInt32Number input_format;
    if (components == 1) input_format = TYPE_GRAY_8;
    else if (components == 4) input_format = TYPE_CMYK_8;
    else input_format = TYPE_RGB_8;

    /* Setup is completed before any destination bytes are written. One batch
     * call then converts the whole request in bp_icc_apply(). */
    cmsHTRANSFORM transform = cmsCreateTransform(
        input, input_format, output, TYPE_RGB_8,
        INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_BLACKPOINTCOMPENSATION);
    cmsCloseProfile(output);
    cmsCloseProfile(input);
    if (!transform) return BP_ICC_ERR_TRANSFORM;

    bp_icc_transform *handle = (bp_icc_transform *)calloc(1, sizeof(*handle));
    if (!handle) {
        cmsDeleteTransform(transform);
        return BP_ICC_ERR_ALLOC;
    }
    handle->transform = transform;
    handle->components = components;
    *out_transform = handle;
    return BP_ICC_OK;
}

int bp_icc_apply(bp_icc_transform *transform, const uint8_t *src, size_t pixels,
                 uint8_t *dst_rgb, size_t dst_rgb_len) {
    if (!transform || !transform->transform) return BP_ICC_ERR_ARGUMENT;
    bp_icc_status status = bp_icc_check_batch(transform->components, src, pixels,
                                              dst_rgb, dst_rgb_len);
    if (status != BP_ICC_OK) return status;

    /* The pixel count is capped at 2^27, below cmsUInt32Number's range. All
     * validation and setup happened earlier, so this is the only write. */
    cmsDoTransform(transform->transform, src, dst_rgb, (cmsUInt32Number)pixels);
    return BP_ICC_OK;
}

void bp_icc_close(bp_icc_transform *transform) {
    if (!transform) return;
    if (transform->transform) cmsDeleteTransform(transform->transform);
    free(transform);
}

#else /* !BP_HAVE_LCMS2 */

/* Stub build: no LittleCMS header is needed, no destination is modified, and
 * the caller's existing alternate colour handling remains in charge. */
int bp_icc_available(void) {
    return 0;
}

int bp_icc_open(const uint8_t *profile, size_t profile_len, int components,
                bp_icc_transform **out_transform) {
    if (out_transform) *out_transform = NULL;
    if (!out_transform || !profile) return BP_ICC_ERR_ARGUMENT;
    if (!bp_icc_valid_components(components)) return BP_ICC_ERR_ARGUMENT;
    if (profile_len > (size_t)BP_ICC_MAX_PROFILE_BYTES) return BP_ICC_ERR_LIMIT;
    (void)profile_len;
    return BP_ICC_ERR_UNAVAILABLE;
}

int bp_icc_apply(bp_icc_transform *transform, const uint8_t *src, size_t pixels,
                 uint8_t *dst_rgb, size_t dst_rgb_len) {
    (void)src;
    (void)pixels;
    (void)dst_rgb;
    (void)dst_rgb_len;
    if (!transform) return BP_ICC_ERR_ARGUMENT;
    /* bp_icc_open() never returns a handle in the stub build. */
    return BP_ICC_ERR_ARGUMENT;
}

void bp_icc_close(bp_icc_transform *transform) {
    (void)transform;
}

#endif /* BP_HAVE_LCMS2 */

int bp_icc_to_srgb(const uint8_t *profile, size_t profile_len, int components,
                   const uint8_t *src, size_t pixels,
                   uint8_t *dst_rgb, size_t dst_rgb_len) {
    /* Check the batch first so obviously invalid requests never build a
     * transform, and so no failure can modify dst_rgb. */
    bp_icc_status status = bp_icc_check_batch(components, src, pixels,
                                              dst_rgb, dst_rgb_len);
    if (status != BP_ICC_OK) return status;

    bp_icc_transform *handle = NULL;
    status = (bp_icc_status)bp_icc_open(profile, profile_len, components, &handle);
    if (status != BP_ICC_OK) return status;

    status = (bp_icc_status)bp_icc_apply(handle, src, pixels, dst_rgb, dst_rgb_len);
    bp_icc_close(handle);
    return status;
}
