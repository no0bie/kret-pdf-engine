/* SPDX-License-Identifier: AGPL-3.0-only */
/* Pixel-identity regression test for the direct 8-bit image sampling fast
 * path in src/bp_stream.c (bp_render_direct8_rows).
 *
 * DeviceGray and DeviceRGB images with identity /Decode, no soft mask and no
 * colour key are sampled by reading the decoded bytes directly.  The same
 * image rendered with an all-opaque /SMask takes the generic sampler; both
 * renders must agree byte for byte at magnified, minified (box-filtered) and
 * anisotropic sizes, with one and several raster threads.
 *
 * Build against the engine library (from the repository root):
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc -Ithird_party \
 *      tests/direct8_images.c build/libkret_pdf_engine.a \
 *      -lz -lm -lpthread -o .tmp/direct8_images_test
 *   .tmp/direct8_images_test
 * Exit status is 0 only when every comparison matches. */
#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kret_pdf_engine.h"

static int g_fail = 0;
static size_t g_checks = 0;

static size_t cat(uint8_t *out, size_t cap, size_t len, const char *fmt, ...) {
    if (len >= cap) return 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf((char *)out + len, cap - len, fmt, ap);
    va_end(ap);
    if (n < 0 || len + (size_t)n >= cap) return 0;
    return len + (size_t)n;
}

/* One-page PDF whose page is filled by a raw 8-bit image XObject.  The content
 * stream optionally applies /GS1 (ca 0.5); with_smask adds an all-opaque
 * DeviceGray /SMask of the same grid so the engine uses the generic sampler. */
static size_t build_image_pdf(uint8_t *out, size_t cap, int iw, int ih, int comps,
                              const uint8_t *pixels, int with_smask, int half_alpha,
                              char *err, size_t err_cap) {
    size_t off[8];
    size_t len = cat(out, cap, 0, "%%PDF-1.4\n");
    size_t px_len = (size_t)iw * (size_t)ih * (size_t)comps;
    size_t mask_len = (size_t)iw * (size_t)ih;
    int page_obj = 3, content_obj = 4, image_obj = 5;
    if (half_alpha) page_obj = 4, content_obj = 5, image_obj = 6;
    int nobj = image_obj + (with_smask ? 1 : 0);
    int gs_obj = half_alpha ? 3 : 0;
    int mask_obj = image_obj + 1;
    for (int num = 1; num <= nobj; num++) {
        off[num] = len;
        len = cat(out, cap, len, "%d 0 obj\n", num);
        if (num == 1) {
            len = cat(out, cap, len, "<< /Type /Catalog /Pages 2 0 R >>");
        } else if (num == 2) {
            len = cat(out, cap, len, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        } else if (gs_obj && num == gs_obj) {
            len = cat(out, cap, len, "<< /Type /ExtGState /ca 0.5 /CA 0.5 >>");
        } else if (num == page_obj) {
            len = cat(out, cap, len,
                      "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 96 72] "
                      "/Resources << /XObject << /Im0 %d 0 R >>%s >> /Contents %d 0 R >>",
                      image_obj, gs_obj ? " /ExtGState << /GS1 3 0 R >>" : "", content_obj);
        } else if (num == content_obj) {
            char content[96];
            int cl = snprintf(content, sizeof content, "%s96 0 0 72 0 0 cm /Im0 Do Q",
                              gs_obj ? "q /GS1 gs " : "q ");
            len = cat(out, cap, len, "<< /Length %d >>\nstream\n%s\nendstream", cl, content);
        } else if (num == image_obj) {
            len = cat(out, cap, len,
                      "<< /Type /XObject /Subtype /Image /Width %d /Height %d "
                      "/ColorSpace /%s /BitsPerComponent 8%s /Length %zu >>\nstream\n",
                      iw, ih, comps == 3 ? "DeviceRGB" : "DeviceGray",
                      with_smask ? (half_alpha ? " /SMask 7 0 R" : " /SMask 6 0 R") : "",
                      px_len);
            if (len == 0 || len + px_len + 20 >= cap) {
                snprintf(err, err_cap, "test PDF buffer too small");
                return 0;
            }
            memcpy(out + len, pixels, px_len);
            len += px_len;
            len = cat(out, cap, len, "\nendstream");
        } else if (with_smask && num == mask_obj) {
            len = cat(out, cap, len,
                      "<< /Type /XObject /Subtype /Image /Width %d /Height %d "
                      "/ColorSpace /DeviceGray /BitsPerComponent 8 /Length %zu >>\nstream\n",
                      iw, ih, mask_len);
            if (len == 0 || len + mask_len + 20 >= cap) {
                snprintf(err, err_cap, "test PDF buffer too small");
                return 0;
            }
            memset(out + len, 255, mask_len);
            len += mask_len;
            len = cat(out, cap, len, "\nendstream");
        } else {
            snprintf(err, err_cap, "internal object numbering error");
            return 0;
        }
        len = cat(out, cap, len, "\nendobj\n");
    }
    size_t xref = len;
    len = cat(out, cap, len, "xref\n0 %d\n0000000000 65535 f \n", nobj + 1);
    for (int num = 1; num <= nobj; num++) {
        len = cat(out, cap, len, "%010zu 00000 n \n", off[num]);
    }
    len = cat(out, cap, len,
              "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", nobj + 1, xref);
    return len;
}

static int render(const uint8_t *pdf, size_t pdf_len, int wpx, int hpx, int threads,
                  uint8_t *out) {
    char err[256] = {0};
    bp_doc *doc = bp_open_memory(pdf, pdf_len, err, sizeof err);
    if (!doc) {
        fprintf(stderr, "FAIL: bp_open_memory: %s\n", err);
        return -1;
    }
    bp_render_opts o;
    memset(&o, 0, sizeof o);
    o.num_threads = threads;
    o.use_viewport = 0;
    o.bg_rgba = 0xFFFFFFFFu;
    int rc = bp_render_page(doc, 0, wpx, hpx, &o, out);
    bp_close(doc);
    if (rc != 0) {
        fprintf(stderr, "FAIL: bp_render_page(%dx%d) returned %d\n", wpx, hpx, rc);
        return -1;
    }
    return 0;
}

static void run_case(int comps, int with_alpha, int threads, int wpx, int hpx) {
    enum { IW = 32, IH = 24 };
    uint8_t pixels[IW * IH * 3];
    for (int y = 0; y < IH; y++) {
        for (int x = 0; x < IW; x++) {
            uint8_t *p = pixels + ((size_t)y * IW + (size_t)x) * (size_t)comps;
            p[0] = (uint8_t)(x * 8 + y * 3 + 17);
            if (comps == 3) {
                p[1] = (uint8_t)(255 - x * 5 + y * 7);
                p[2] = (uint8_t)((x * 13) ^ (y * 17) ^ 0xA5);
            }
        }
    }
    size_t cap = 1u << 20;
    uint8_t *pdf_fast = (uint8_t *)malloc(cap);
    uint8_t *pdf_gen = (uint8_t *)malloc(cap);
    uint8_t *out_fast = (uint8_t *)malloc((size_t)wpx * (size_t)hpx * 4u);
    uint8_t *out_gen = (uint8_t *)malloc((size_t)wpx * (size_t)hpx * 4u);
    char err[256] = {0};
    if (!pdf_fast || !pdf_gen || !out_fast || !out_gen) {
        fprintf(stderr, "FAIL: out of memory\n");
        g_fail++;
        goto done;
    }
    size_t lf = build_image_pdf(pdf_fast, cap, IW, IH, comps, pixels, 0, with_alpha,
                                err, sizeof err);
    size_t lg = build_image_pdf(pdf_gen, cap, IW, IH, comps, pixels, 1, with_alpha,
                                err, sizeof err);
    if (!lf || !lg) {
        fprintf(stderr, "FAIL: could not build test PDFs: %s\n", err);
        g_fail++;
        goto done;
    }
    if (render(pdf_fast, lf, wpx, hpx, threads, out_fast) != 0 ||
        render(pdf_gen, lg, wpx, hpx, threads, out_gen) != 0) {
        g_fail++;
        goto done;
    }
    g_checks++;
    size_t nbytes = (size_t)wpx * (size_t)hpx * 4u;
    if (memcmp(out_fast, out_gen, nbytes) != 0) {
        size_t i = 0;
        while (i < nbytes && out_fast[i] == out_gen[i]) i++;
        fprintf(stderr,
                "FAIL: %s ca=%s threads=%d %dx%d: byte %zu differs "
                "(direct8 %u, generic %u)\n",
                comps == 3 ? "RGB" : "Gray", with_alpha ? "0.5" : "1", threads, wpx, hpx,
                i, out_fast[i], out_gen[i]);
        g_fail++;
    }
done:
    free(pdf_fast);
    free(pdf_gen);
    free(out_fast);
    free(out_gen);
}

int main(void) {
    /* Magnified bilinear, mildly and strongly minified box filter, anisotropic,
     * and a size large enough to split the image across worker threads. */
    static const int sizes[][2] = {
        {96, 72}, {16, 12}, {20, 15}, {12, 9}, {37, 23}, {320, 240}, {5, 4}
    };
    for (int comps = 1; comps <= 3; comps += 2) {
        for (int alpha = 0; alpha <= 1; alpha++) {
            for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
                run_case(comps, alpha, 1, sizes[s][0], sizes[s][1]);
                run_case(comps, alpha, 0, sizes[s][0], sizes[s][1]);
            }
        }
    }
    if (g_fail) {
        fprintf(stderr, "direct8_images: %d failure(s), %zu checks\n", g_fail, g_checks);
        return 1;
    }
    printf("direct8_images: all %zu checks passed\n", g_checks);
    return 0;
}
