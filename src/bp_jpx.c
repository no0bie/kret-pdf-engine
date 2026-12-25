/* SPDX-License-Identifier: AGPL-3.0-only */
/* Bounded JPEG 2000 image decoder for PDF /JPXDecode streams, backed by the
 * optional OpenJPEG dependency (BP_HAVE_OPENJPEG). See bp_jpx.h for the API
 * contract. Without OpenJPEG the entry point is a stub returning NULL. */
/* bp_internal.h first: it defines _POSIX_C_SOURCE before any system header. */
#include "bp_internal.h"
#include "bp_jpx.h"

#ifdef BP_HAVE_OPENJPEG

/* Builds normally pass pkg-config's include flags, making <openjpeg.h>
 * reachable. Some installations only expose openjpeg.h inside a versioned
 * include directory, so fall back to those when the plain name is missing. */
#if defined(__has_include)
#  if __has_include(<openjpeg.h>)
#    include <openjpeg.h>
#  elif __has_include(<openjpeg-2.5/openjpeg.h>)
#    include <openjpeg-2.5/openjpeg.h>
#  elif __has_include(<openjpeg-2.4/openjpeg.h>)
#    include <openjpeg-2.4/openjpeg.h>
#  elif __has_include(<openjpeg-2.3/openjpeg.h>)
#    include <openjpeg-2.3/openjpeg.h>
#  elif __has_include(<openjpeg-2.1/openjpeg.h>)
#    include <openjpeg-2.1/openjpeg.h>
#  else
#    error "BP_HAVE_OPENJPEG is defined but openjpeg.h was not found"
#  endif
#else
#  include <openjpeg.h>
#endif

/* ==================== Bounded in-memory input stream ==================== */

/* OpenJPEG pulls the codestream through these callbacks. All positions are
 * clamped to [0, len], so OpenJPEG can never read, skip or seek outside the
 * caller's buffer regardless of the offsets a malformed file asks for. */
typedef struct bp_jpx_src {
    const uint8_t *data;
    size_t len;
    size_t pos;
} bp_jpx_src;

static OPJ_SIZE_T bp_jpx_read_cb(void *buf, OPJ_SIZE_T count, void *user) {
    bp_jpx_src *src = (bp_jpx_src *)user;
    if (!buf || count == 0) return (OPJ_SIZE_T)-1;
    size_t rem = src->len - src->pos; /* pos <= len is an invariant */
    if (rem == 0) return (OPJ_SIZE_T)-1; /* EOF */
    size_t take = (size_t)count < rem ? (size_t)count : rem;
    memcpy(buf, src->data + src->pos, take);
    src->pos += take;
    return (OPJ_SIZE_T)take;
}

static OPJ_OFF_T bp_jpx_skip_cb(OPJ_OFF_T count, void *user) {
    bp_jpx_src *src = (bp_jpx_src *)user;
    if (count <= 0) return 0;
    size_t rem = src->len - src->pos;
    size_t take = (uint64_t)count < (uint64_t)rem ? (size_t)count : rem;
    src->pos += take;
    return (OPJ_OFF_T)take;
}

static OPJ_BOOL bp_jpx_seek_cb(OPJ_OFF_T pos, void *user) {
    bp_jpx_src *src = (bp_jpx_src *)user;
    if (pos < 0 || (uint64_t)pos > (uint64_t)src->len) return OPJ_FALSE;
    src->pos = (size_t)pos;
    return OPJ_TRUE;
}

/* Malformed PDFs are common; keep OpenJPEG's diagnostics off stderr. */
static void bp_jpx_quiet_cb(const char *msg, void *user) {
    (void)msg;
    (void)user;
}

/* ==================== Sample conversion helpers ==================== */

/* Maps one decoded component sample to 8 bits, expanding the component's full
 * nominal range [0, 2^prec - 1] to [0, 255]. Signed components are offset to
 * unsigned first; narrow samples are scaled (1-bit 0/1 becomes 0/255, 4-bit
 * becomes multiples of 17) and wide samples are truncated to their top byte. */
static uint8_t bp_jpx_sample_u8(OPJ_INT32 v, OPJ_UINT32 prec, OPJ_UINT32 sgnd) {
    int64_t s = (int64_t)v;
    if (sgnd) s += (int64_t)1 << (prec - 1u);
    int64_t maxv = ((int64_t)1 << prec) - 1;
    if (s < 0) s = 0;
    else if (s > maxv) s = maxv;
    if (prec > 8u) return (uint8_t)(s >> (prec - 8u));
    if (prec < 8u) return (uint8_t)((s * 255 + (maxv >> 1)) / maxv);
    return (uint8_t)s;
}

static uint8_t bp_jpx_unit_u8(double v) {
    if (!(v > 0.0)) return 0; /* also catches NaN */
    if (v >= 255.0) return 255;
    return (uint8_t)(v + 0.5);
}

/* Converts a SYCC / EYCC image (Y, Cb, Cr) to interleaved RGB 8-bit. Chroma
 * components may be subsampled; they are upsampled with nearest-neighbour
 * replication, matching the reference decoder. */
static int bp_jpx_sycc_to_rgb(const opj_image_t *im, int width, int height,
                              uint8_t *out) {
    const opj_image_comp_t *cy = &im->comps[0];
    const opj_image_comp_t *cb = &im->comps[1];
    const opj_image_comp_t *cr = &im->comps[2];
    if (!cy->data || !cb->data || !cr->data) return -1;
    if (cy->w != (OPJ_UINT32)width || cy->h != (OPJ_UINT32)height) return -1;
    if (cy->prec == 0 || cy->prec > 31 || cb->prec == 0 || cb->prec > 31 ||
        cr->prec == 0 || cr->prec > 31)
        return -1;
    if (cb->w == 0 || cb->h == 0 || cb->w > (OPJ_UINT32)width ||
        cb->h > (OPJ_UINT32)height)
        return -1;
    if (cr->w == 0 || cr->h == 0 || cr->w > (OPJ_UINT32)width ||
        cr->h > (OPJ_UINT32)height)
        return -1;

    size_t w = (size_t)width, h = (size_t)height;
    for (size_t y = 0; y < h; y++) {
        const OPJ_INT32 *yrow = cy->data + y * w;
        const OPJ_INT32 *cbrow = cb->data + (y * (size_t)cb->h / h) * (size_t)cb->w;
        const OPJ_INT32 *crrow = cr->data + (y * (size_t)cr->h / h) * (size_t)cr->w;
        uint8_t *dst = out + y * w * 3u;
        for (size_t x = 0; x < w; x++) {
            double luma = (double)bp_jpx_sample_u8(yrow[x], cy->prec, cy->sgnd);
            double u = (double)bp_jpx_sample_u8(
                            cbrow[x * (size_t)cb->w / w], cb->prec, cb->sgnd) -
                        128.0;
            double v = (double)bp_jpx_sample_u8(
                            crrow[x * (size_t)cr->w / w], cr->prec, cr->sgnd) -
                        128.0;
            dst[0] = bp_jpx_unit_u8(luma + 1.402 * v);
            dst[1] = bp_jpx_unit_u8(luma - 0.344136 * u - 0.714136 * v);
            dst[2] = bp_jpx_unit_u8(luma + 1.772 * u);
            dst += 3;
        }
    }
    return 0;
}

/* ==================== Header validation and colour resolution ==================== */

typedef enum bp_jpx_kind {
    BP_JPX_INVALID = 0,
    BP_JPX_GRAY,
    BP_JPX_RGB,
    BP_JPX_CMYK,
    BP_JPX_SYCC
} bp_jpx_kind;

static OPJ_CODEC_FORMAT bp_jpx_detect_format(const uint8_t *data, size_t len) {
    static const uint8_t jp2_sig[12] = {
        0x00, 0x00, 0x00, 0x0C, 0x6A, 0x50, 0x20, 0x20,
        0x0D, 0x0A, 0x87, 0x0A
    };
    if (len >= sizeof(jp2_sig) && memcmp(data, jp2_sig, sizeof(jp2_sig)) == 0)
        return OPJ_CODEC_JP2;
    /* Raw codestream: SOC (FF4F) followed immediately by a main-header marker
     * segment (SIZ FF51 in Part 1; CAP FF50 is tolerated for newer profiles). */
    if (len >= 4 && data[0] == 0xFF && data[1] == 0x4F && data[2] == 0xFF &&
        (data[3] == 0x51 || data[3] == 0x50))
        return OPJ_CODEC_J2K;
    return OPJ_CODEC_UNKNOWN;
}

static bool bp_jpx_dims_match(const opj_image_t *im, int width, int height) {
    if (!im || im->x1 <= im->x0 || im->y1 <= im->y0) return false;
    uint64_t w = (uint64_t)(im->x1 - im->x0);
    uint64_t h = (uint64_t)(im->y1 - im->y0);
    return w == (uint64_t)width && h == (uint64_t)height;
}

/* Decides which output layout the decoded image maps to. Only the layouts PDF
 * JPX images use are accepted: 1 component gray, 3 component RGB (declared
 * RGB or sYCC, converted later), and 4 component CMYK. Alpha channels and any
 * other component count are rejected. */
static bp_jpx_kind bp_jpx_classify(const opj_image_t *im, bool strip_alpha) {
    if (!im || !im->comps) return BP_JPX_INVALID;
    OPJ_UINT32 n = im->numcomps;
    if (n < 1 || n > 4) return BP_JPX_INVALID;
    OPJ_UINT32 color_n = 0;
    for (OPJ_UINT32 i = 0; i < n; i++) {
        if (im->comps[i].prec == 0 || im->comps[i].prec > 31) return BP_JPX_INVALID;
        if (im->comps[i].alpha) {
            if (!strip_alpha) return BP_JPX_INVALID;
        } else {
            color_n++;
        }
    }
    int cs = (int)im->color_space;
    if (strip_alpha && color_n != n) {
        if (color_n == 1) return (cs == (int)OPJ_CLRSPC_CMYK) ? BP_JPX_INVALID : BP_JPX_GRAY;
        if (color_n == 3) {
            if (cs == (int)OPJ_CLRSPC_SYCC || cs == (int)OPJ_CLRSPC_EYCC) return BP_JPX_SYCC;
            if (cs == (int)OPJ_CLRSPC_CMYK) return BP_JPX_INVALID;
            return BP_JPX_RGB;
        }
        return BP_JPX_INVALID;
    }
    if (n == 1) {
        if (cs == (int)OPJ_CLRSPC_CMYK) return BP_JPX_INVALID;
        return BP_JPX_GRAY;
    }
    if (n == 2) {
        /* 2-component gray + opacity when strip_alpha is enabled */
        if (strip_alpha && cs != (int)OPJ_CLRSPC_CMYK) return BP_JPX_GRAY;
        return BP_JPX_INVALID;
    }
    if (n == 3) {
        if (cs == (int)OPJ_CLRSPC_SYCC || cs == (int)OPJ_CLRSPC_EYCC) return BP_JPX_SYCC;
        if (cs == (int)OPJ_CLRSPC_CMYK) return BP_JPX_INVALID;
        return BP_JPX_RGB;
    }
    /* n == 4: CMYK is either declared by the JP2 colour box or implied by a raw
     * four-component J2K codestream, which carries no colour-space metadata. A
     * declared RGB/sYCC space with four components is RGB plus alpha. */
    if (cs == (int)OPJ_CLRSPC_CMYK || cs == (int)OPJ_CLRSPC_UNSPECIFIED ||
        cs == (int)OPJ_CLRSPC_UNKNOWN)
        return BP_JPX_CMYK;
    if (strip_alpha && (cs == (int)OPJ_CLRSPC_SRGB || cs == (int)OPJ_CLRSPC_SYCC ||
                        cs == (int)OPJ_CLRSPC_EYCC)) {
        return (cs == (int)OPJ_CLRSPC_SRGB) ? BP_JPX_RGB : BP_JPX_SYCC;
    }
    return BP_JPX_INVALID;
}

/* ==================== OpenJPEG decode path ==================== */

/* OpenJPEG reduces each component's native decoded size by 2^r (rounding up),
 * so the caller's expected output dimensions follow the same rule. r is
 * capped well below the width of size_t by the caller. */
static size_t bp_jpx_ceildiv_pow2(size_t v, unsigned int r) {
    size_t d = (size_t)1 << r;
    return (v + d - 1) / d;
}

/* Decodes at the requested native reduction r (0 = full resolution). On
 * success returns the output buffer and stores the decoded dimensions in
 * out_w/out_h and the component count in ncomp_out. */
static uint8_t *bp_jpx_decode_opj(const uint8_t *data, size_t len, int width,
                                  int height, unsigned int reduce,
                                  bool strip_alpha,
                                  int *out_w, int *out_h, int *ncomp_out) {
    OPJ_CODEC_FORMAT fmt = bp_jpx_detect_format(data, len);
    if (fmt == OPJ_CODEC_UNKNOWN) return NULL;

    bp_jpx_src src;
    src.data = data;
    src.len = len;
    src.pos = 0;
    opj_stream_t *stream = NULL;
    opj_codec_t *codec = NULL;
    opj_image_t *image = NULL;
    uint8_t *out = NULL;

    /* Small fixed-size stream buffer: the whole payload is already in memory,
     * so there is no reason to let OpenJPEG reserve its default 1 MiB window. */
    stream = opj_stream_create(8192, OPJ_TRUE);
    if (!stream) goto done;
    opj_stream_set_user_data(stream, &src, NULL);
    opj_stream_set_user_data_length(stream, (OPJ_UINT64)len);
    opj_stream_set_read_function(stream, bp_jpx_read_cb);
    opj_stream_set_skip_function(stream, bp_jpx_skip_cb);
    opj_stream_set_seek_function(stream, bp_jpx_seek_cb);

    codec = opj_create_decompress(fmt);
    if (!codec) goto done;
    (void)opj_set_info_handler(codec, bp_jpx_quiet_cb, NULL);
    (void)opj_set_warning_handler(codec, bp_jpx_quiet_cb, NULL);
    (void)opj_set_error_handler(codec, bp_jpx_quiet_cb, NULL);

    opj_dparameters_t params;
    opj_set_default_decoder_parameters(&params);
    params.cp_reduce = reduce; /* native resolution reduction; 0 = full */
    params.cp_layer = 0;       /* all quality layers */
    if (!opj_setup_decoder(codec, &params)) goto done;
#if defined(OPJ_VERSION_MAJOR) && \
    (OPJ_VERSION_MAJOR > 2 || (OPJ_VERSION_MAJOR == 2 && OPJ_VERSION_MINOR >= 5))
    /* Strict mode rejects partial codestreams instead of returning half an image. */
    (void)opj_decoder_set_strict_mode(codec, OPJ_TRUE);
#endif
#if defined(OPJ_VERSION_MAJOR) && \
    (OPJ_VERSION_MAJOR > 2 || (OPJ_VERSION_MAJOR == 2 && OPJ_VERSION_MINOR >= 2))
    /* Decode on the calling thread only: no hidden worker pool per image and no
     * dependence on OPJ_NUM_THREADS. Keeps memory and CPU use bounded. */
    (void)opj_codec_set_threads(codec, 1);
#endif

    if (!opj_read_header(stream, codec, &image) || !image) goto done;

    /* Check the dimensions and component budget from the header before
     * opj_decode allocates tile/component buffers. A header that disagrees with
     * the PDF /Width and /Height, or asks for more than the supported component
     * layouts, must never reach the decoder. */
    if (!bp_jpx_dims_match(image, width, height)) goto done;
    if (image->numcomps < 1 || image->numcomps > 4) goto done;

    if (!opj_decode(codec, stream, image)) goto done;
    (void)opj_end_decompress(codec, stream);

    /* Re-validate: palette/CDEF boxes may have rewritten the component list. */
    if (!bp_jpx_dims_match(image, width, height)) goto done;
    bp_jpx_kind kind = bp_jpx_classify(image, strip_alpha);
    if (kind == BP_JPX_INVALID) goto done;

    int ncomp = (kind == BP_JPX_GRAY) ? 1 : (kind == BP_JPX_CMYK) ? 4 : 3;
    /* Header x0/x1/y0/y1 always describe the full-resolution grid, even when
     * decoding reduced, so the dimension checks above stay exact. Component
     * data is delivered at the reduced native size. */
    size_t w = bp_jpx_ceildiv_pow2((size_t)width, reduce);
    size_t h = bp_jpx_ceildiv_pow2((size_t)height, reduce);
    size_t pixels = w * h;
    /* bp_jpx_decode() caps width, height and pixel count, so this product is
     * small enough for size_t on both 32- and 64-bit targets; the guard keeps
     * the allocation overflow-proof if those caps are ever raised. */
    if (pixels > SIZE_MAX / (size_t)ncomp) goto done;
    out = (uint8_t *)malloc(pixels * (size_t)ncomp);
    if (!out) goto done;

    if (kind == BP_JPX_SYCC) {
        if (bp_jpx_sycc_to_rgb(image, (int)w, (int)h, out) != 0) {
            free(out);
            out = NULL;
            goto done;
        }
    } else {
        int dst_c = 0;
        for (OPJ_UINT32 src_c = 0; src_c < image->numcomps && dst_c < ncomp; src_c++) {
            const opj_image_comp_t *co = &image->comps[src_c];
            if (strip_alpha && co->alpha) continue;
            if (!co->data || co->w != (OPJ_UINT32)w ||
                co->h != (OPJ_UINT32)h) {
                free(out);
                out = NULL;
                goto done;
            }
            /* Gray, RGB and CMYK samples keep their native component order;
             * only the bit depth is normalised to 8 bits.
             * OpenJPEG's jp2_apply_pclr can emit 8-bit palette entries while
             * leaving co->prec at the source index precision (e.g. 4); detect
             * out-of-range unsigned values and treat them as 8-bit. */
            OPJ_UINT32 eff_prec = co->prec;
            if (eff_prec < 8u && !co->sgnd) {
                OPJ_INT32 lim = (OPJ_INT32)((1u << eff_prec) - 1u);
                for (size_t i = 0; i < pixels; i++) {
                    if (co->data[i] > lim) { eff_prec = 8u; break; }
                }
            }
            for (size_t y = 0; y < h; y++) {
                const OPJ_INT32 *srow = co->data + y * w;
                uint8_t *drow = out + y * w * (size_t)ncomp + (size_t)dst_c;
                for (size_t x = 0; x < w; x++)
                    drow[x * (size_t)ncomp] =
                        bp_jpx_sample_u8(srow[x], eff_prec, co->sgnd);
            }
            dst_c++;
        }
        if (dst_c < ncomp) {
            free(out);
            out = NULL;
            goto done;
        }
    }
    *ncomp_out = ncomp;
    *out_w = (int)w;
    *out_h = (int)h;

done:
    if (image) opj_image_destroy(image);
    if (stream) opj_stream_destroy(stream);
    if (codec) opj_destroy_codec(codec);
    return out;
}

#endif /* BP_HAVE_OPENJPEG */

/* Shared argument and resource bounds for both decode entry points. */
static bool bp_jpx_args_ok(const uint8_t *data, size_t len, int width,
                           int height) {
    if (!data || len == 0) return false;
    if (width <= 0 || height <= 0) return false;
    if (width > BP_JPX_MAX_DIM || height > BP_JPX_MAX_DIM) return false;
    if ((uint64_t)(unsigned int)width * (uint64_t)(unsigned int)height >
        BP_JPX_MAX_PIXELS)
        return false;
    return true;
}

uint8_t *bp_jpx_decode(const uint8_t *data, size_t len, int width, int height,
                       int *components) {
    if (components) *components = 0;
    if (!components || !bp_jpx_args_ok(data, len, width, height)) return NULL;

#ifdef BP_HAVE_OPENJPEG
    int ncomp = 0, w = 0, h = 0;
    uint8_t *out = bp_jpx_decode_opj(data, len, width, height, 0, false, &w, &h, &ncomp);
    if (out) {
        if (ncomp < 1 || ncomp > 4 || w != width || h != height) {
            free(out);
            return NULL;
        }
        *components = ncomp;
    }
    return out;
#else
    /* Stub: built without OpenJPEG, every request reports "cannot decode". */
    return NULL;
#endif
}

#ifdef BP_HAVE_OPENJPEG
/* Chooses the native OpenJPEG reduction r for a requested longest decoded
 * side. Decoded longest side is ceil(max(width, height) / 2^r); r grows only
 * while that stays >= target, so the result never undershoots the target.
 * r stays <= 30 (bit width of the largest legal side is 16) so the shift in
 * bp_jpx_ceildiv_pow2() is always safe, and never reaches 0 pixels. */
static unsigned int bp_jpx_target_reduce(int width, int height, int target) {
    if (target <= 0) return 0;
    uint64_t cur = (uint64_t)(width > height ? width : height);
    if ((uint64_t)target >= cur) return 0; /* full resolution is already small */
    unsigned int r = 0;
    while (r < 30) {
        uint64_t next = (cur + 1u) / 2u;
        if (next < (uint64_t)target || next >= cur) break;
        cur = next;
        r++;
    }
    return r;
}
#endif /* BP_HAVE_OPENJPEG */

uint8_t *bp_jpx_decode_target(const uint8_t *data, size_t len, int width,
                              int height, int target_max_dim, int *out_width,
                              int *out_height, int *components) {
    if (out_width) *out_width = 0;
    if (out_height) *out_height = 0;
    if (components) *components = 0;
    if (!components || !data || len == 0 || width <= 0 || height <= 0) return NULL;
    if (width > BP_JPX_MAX_DIM || height > BP_JPX_MAX_DIM) return NULL;

#ifdef BP_HAVE_OPENJPEG
    int ncomp = 0, w = 0, h = 0;
    uint8_t *out = NULL;
    unsigned int want = bp_jpx_target_reduce(width, height, target_max_dim);
    /* Try the coarsest acceptable native resolution first. OpenJPEG rejects
     * reductions beyond the codestream's decomposition levels (or a rare
     * component layout may not match the reduced grid), so on any failure
     * step to the next finer native resolution and finally to full
     * resolution. Skip resolutions whose decoded pixel count exceeds
     * BP_JPX_MAX_PIXELS so giant JP2 images still decode when reduced. */
    for (unsigned int r = want + 1; r-- > 0;) {
        size_t rw = bp_jpx_ceildiv_pow2((size_t)width, r);
        size_t rh = bp_jpx_ceildiv_pow2((size_t)height, r);
        if ((uint64_t)rw * (uint64_t)rh > BP_JPX_MAX_PIXELS) continue;
        out = bp_jpx_decode_opj(data, len, width, height, r, true, &w, &h, &ncomp);
        if (out) break;
    }
    if (!out) return NULL;
    if (ncomp < 1 || ncomp > 4 || w <= 0 || h <= 0 || w > width || h > height) {
        free(out);
        return NULL;
    }
    *components = ncomp;
    if (out_width) *out_width = w;
    if (out_height) *out_height = h;
    return out;
#else
    /* Stub: built without OpenJPEG, every request reports "cannot decode". */
    (void)target_max_dim;
    return NULL;
#endif
}

int bp_jpx_available(void) {
#ifdef BP_HAVE_OPENJPEG
    return 1;
#else
    return 0;
#endif
}
