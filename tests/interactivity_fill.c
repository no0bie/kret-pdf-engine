/* SPDX-License-Identifier: AGPL-3.0-only */
/* Regression tests for the opaque full-coverage fill fast paths added for
 * interactivity (scrolling and zoom on opaque pages):
 *
 *   - src/bp_rast.c scanline AA fill: in an opaque, normal, RGBA8-direct,
 *     non-premultiplied fill a fully covered pixel overwrites its four bytes
 *     directly instead of running the compositor.
 *   - src/bp_render.c rectangle batch: a batch of exactly one unclipped,
 *     opaque rectangle that covers the whole RGBA8-direct destination is
 *     filled directly instead of allocating coverage and blending.
 *
 * Both shortcuts are only allowed to produce bytes identical to the generic
 * path.  The checks below drive the internal rasterizer on a rotated polygon
 * (the axis-aligned diamond is fully inside the surface, so every pixel is
 * fully covered and goes through the new scanline branch), then render small
 * PDF pages through the public API so the rectangle batch, the scanline path
 * and every fallback (partial coverage, translucency, clip, blend modes,
 * several rectangles) are covered.
 *
 * Build against the engine library (from the repository root):
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc -Ithird_party \
 *      tests/interactivity_fill.c build/libkret_pdf_engine.a \
 *      -lz -lm -lpthread -o .tmp/interactivity_fill_test
 * Add the pkg-config link flags of any optional library (freetype2, libopenjp2,
 * jbig2dec, lcms2) that the engine archive was compiled with.
 *   .tmp/interactivity_fill_test
 * Exit status is 0 only when every check passes. */
#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bp_internal.h"

static int g_fail = 0;
static size_t g_checks = 0;

#define FAILF(...)                                                                       \
    do {                                                                                 \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                             \
        fprintf(stderr, __VA_ARGS__);                                                    \
        fputc('\n', stderr);                                                             \
        g_fail++;                                                                        \
    } while (0)

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static const uint8_t FILL[4] = {51, 128, 204, 255};   /* 0.2 0.5 0.8 opaque */
static const uint8_t FILL2[4] = {64, 191, 128, 255};  /* 0.25 0.75 0.5 opaque */
static const uint8_t WHITE[4] = {255, 255, 255, 255};

static void fill_pattern(uint8_t *buf, size_t nbytes, unsigned seed) {
    for (size_t i = 0; i < nbytes; i++) {
        buf[i] = (uint8_t)((i * 37u + seed * 101u + (i >> 3) + 1u) & 0xFFu);
    }
}

static bp_surface direct_surface(int w, int h, uint8_t *buf) {
    bp_surface s;
    memset(&s, 0, sizeof s);
    s.w = w;
    s.h = h;
    s.rgba8_direct = buf;
    s.sbatch_threads = 1;
    return s;
}

/* Rotated square (diamond) whose interior strictly contains the whole
 * [0,w]x[0,h] surface: every pixel has coverage 1.0, and because the edges are
 * not axis aligned the path takes the scanline rasterizer rather than a
 * rectangle shortcut. */
static void build_covering_diamond(bp_path *p, int w, int h) {
    double cx = w * 0.5, cy = h * 0.5;
    double R = (double)(w + h);
    bp_path_init(p);
    bp_path_move(p, cx - R, cy);
    bp_path_line(p, cx, cy + R);
    bp_path_line(p, cx + R, cy);
    bp_path_line(p, cx, cy - R);
    bp_path_close(p);
}

static void check_all_px(const char *what, const uint8_t *buf, int w, int h,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    size_t bad = 0;
    long fx = -1, fy = -1;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const uint8_t *p = buf + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            if (p[0] != r || p[1] != g || p[2] != b || p[3] != a) {
                if (!bad) { fx = x; fy = y; }
                bad++;
            }
        }
    }
    g_checks += (size_t)w * (size_t)h;
    if (bad) {
        const uint8_t *p = buf + ((size_t)fy * (size_t)w + (size_t)fx) * 4u;
        FAILF("%s (%dx%d): %zu/%d pixels differ from (%u,%u,%u,%u); first (%ld,%ld) = (%u,%u,%u,%u)",
              what, w, h, bad, w * h, r, g, b, a, fx, fy, p[0], p[1], p[2], p[3]);
    }
}

static void check_px(const char *what, const uint8_t *buf, int w, int x, int y,
                     const uint8_t exp[4]) {
    const uint8_t *p = buf + ((size_t)y * (size_t)w + (size_t)x) * 4u;
    g_checks++;
    if (memcmp(p, exp, 4) != 0) {
        FAILF("%s: pixel (%d,%d) = (%u,%u,%u,%u), expected (%u,%u,%u,%u)", what, x, y,
              p[0], p[1], p[2], p[3], exp[0], exp[1], exp[2], exp[3]);
    }
}

static void check_buf_equal(const char *what, const uint8_t *a, const uint8_t *b, size_t n) {
    g_checks++;
    if (memcmp(a, b, n) == 0) return;
    size_t i = 0;
    while (i < n && a[i] == b[i]) i++;
    FAILF("%s: byte %zu of %zu differs: fast path %u, generic path %u", what, i, n, a[i], b[i]);
}

/* Generic per-pixel blend used as the reference for every case that must keep
 * the existing compositor semantics.  Coverage is 1.0 for the covering
 * diamond, so each pixel sees exactly the fill alpha. */
static void oracle_direct(uint8_t *buf, int w, int h, const uint8_t *clip_mask,
                          float r, float g, float b, float a, bp_blend_mode bm) {
    bp_surface ref = direct_surface(w, h, buf);
    for (int i = 0; i < w * h; i++) {
        if (clip_mask && !clip_mask[i]) continue;
        bp_composite_pixel(&ref, i, r, g, b, a, bm);
    }
}

/* ------------------------------------------------------------------------- */
/* Scanline fill (src/bp_rast.c)                                             */
/* ------------------------------------------------------------------------- */

static void test_scanline_opaque_overwrites(void) {
    static const int sizes[][2] = {{64, 48}, {17, 9}, {1, 1}, {3, 64}, {63, 47}, {256, 192}};
    static const float cols[][3] = {{0.2f, 0.5f, 0.8f}, {0.25f, 0.75f, 0.5f}, {0.0f, 1.0f, 0.0f}};
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        int w = sizes[si][0], h = sizes[si][1];
        size_t nbytes = (size_t)w * (size_t)h * 4u;
        uint8_t *buf = (uint8_t *)malloc(nbytes);
        uint8_t *alt = (uint8_t *)malloc(nbytes);
        if (!buf || !alt) { FAILF("out of memory"); free(buf); free(alt); return; }
        bp_path path;
        build_covering_diamond(&path, w, h);
        for (size_t ci = 0; ci < sizeof cols / sizeof cols[0]; ci++) {
            float r = cols[ci][0], g = cols[ci][1], b = cols[ci][2];
            char what[96];
            /* Fill alpha exactly 1.0: the scanline shortcut must overwrite
             * the destination regardless of what was there before. */
            fill_pattern(buf, nbytes, 1u + (unsigned)ci);
            fill_pattern(alt, nbytes, 7u + (unsigned)si);
            bp_surface s1 = direct_surface(w, h, buf);
            bp_surface s2 = direct_surface(w, h, alt);
            bp_rast_fill_path(&path, bp_mat_identity(), false, r, g, b, 1.0f, BP_BM_NORMAL, NULL, &s1, 1);
            snprintf(what, sizeof what, "scanline opaque full coverage col%zu %dx%d", ci, w, h);
            check_all_px(what, buf, w, h, bp_f32_to_u8(r), bp_f32_to_u8(g), bp_f32_to_u8(b), 255u);
            /* Same threshold as composite_straight_px_u8: alpha >= 0.9999 is opaque. */
            bp_rast_fill_path(&path, bp_mat_identity(), false, r, g, b, 0.99995f, BP_BM_NORMAL, NULL, &s2, 1);
            snprintf(what, sizeof what, "scanline 0.99995 alpha col%zu %dx%d", ci, w, h);
            check_all_px(what, alt, w, h, bp_f32_to_u8(r), bp_f32_to_u8(g), bp_f32_to_u8(b), 255u);
        }
        bp_path_free(&path);
        free(buf);
        free(alt);
    }
}

static void test_scanline_matches_generic(void) {
    static const struct { const char *name; float a; bp_blend_mode bm; } cases[] = {
        {"normal a=0.9998", 0.9998f, BP_BM_NORMAL},
        {"normal a=0.5", 0.5f, BP_BM_NORMAL},
        {"normal a=0.25", 0.25f, BP_BM_NORMAL},
        {"multiply a=1", 1.0f, BP_BM_MULTIPLY},
        {"multiply a=0.5", 0.5f, BP_BM_MULTIPLY},
        {"screen a=1", 1.0f, BP_BM_SCREEN},
        {"difference a=0.7", 0.7f, BP_BM_DIFFERENCE},
        {"luminosity a=0.6", 0.6f, BP_BM_LUMINOSITY},
    };
    const int w = 40, h = 30;
    size_t nbytes = (size_t)w * (size_t)h * 4u;
    uint8_t *fast = (uint8_t *)malloc(nbytes);
    uint8_t *ref = (uint8_t *)malloc(nbytes);
    if (!fast || !ref) { FAILF("out of memory"); free(fast); free(ref); return; }
    bp_path path;
    build_covering_diamond(&path, w, h);
    const float r = 0.2f, g = 0.5f, b = 0.8f;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fill_pattern(fast, nbytes, 3u);
        memcpy(ref, fast, nbytes);
        bp_surface s = direct_surface(w, h, fast);
        bp_rast_fill_path(&path, bp_mat_identity(), false, r, g, b, cases[i].a, cases[i].bm,
                          NULL, &s, 1);
        oracle_direct(ref, w, h, NULL, r, g, b, cases[i].a, cases[i].bm);
        char what[96];
        snprintf(what, sizeof what, "scanline vs generic direct (%s)", cases[i].name);
        check_buf_equal(what, fast, ref, nbytes);
    }
    /* Premultiplied RGBA8 destination: the shortcut must stay off. */
    fill_pattern(fast, nbytes, 11u);
    memcpy(ref, fast, nbytes);
    bp_surface sp = direct_surface(w, h, fast);
    sp.premul = true;
    bp_rast_fill_path(&path, bp_mat_identity(), false, r, g, b, 1.0f, BP_BM_NORMAL, NULL, &sp, 1);
    oracle_direct(ref, w, h, NULL, r, g, b, 1.0f, BP_BM_NORMAL);
    check_buf_equal("scanline vs generic premultiplied direct", fast, ref, nbytes);
    bp_path_free(&path);
    free(fast);
    free(ref);
}

/* Partially covered, non-rectangular fills must stay byte-identical between
 * the opaque vectorized path and the generic compositor.  Passing an all-ones
 * clip mask disables the opaque shortcut, so the same coverage buffer is then
 * composited through the generic branch. */
static void test_scanline_partial_matches_clipped(void) {
    static const int sizes[][2] = {{7, 5}, {8, 6}, {9, 7}, {15, 11}, {17, 13}, {37, 29}, {130, 60}};
    const float r = 0.2f, g = 0.5f, b = 0.8f;
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        int w = sizes[si][0], h = sizes[si][1];
        if (w > 80) { w = 80; h = 60; }
        size_t npx = (size_t)w * (size_t)h, nbytes = npx * 4u;
        uint8_t *fast = (uint8_t *)malloc(nbytes);
        uint8_t *ref = (uint8_t *)malloc(nbytes);
        uint8_t *clip = (uint8_t *)malloc(npx);
        if (!fast || !ref || !clip) { FAILF("out of memory"); free(fast); free(ref); free(clip); return; }
        memset(clip, 1, npx);
        bp_path path;
        bp_path_init(&path);
        double cx = w * 0.5, cy = h * 0.5, rx = w * 0.37, ry = h * 0.41;
        bp_path_move(&path, cx - rx, cy);
        bp_path_line(&path, cx, cy + ry);
        bp_path_line(&path, cx + rx, cy);
        bp_path_line(&path, cx, cy - ry);
        bp_path_close(&path);
        for (int shift = 0; shift < 4; shift++) {
            float ox = (float)(shift * 0.25), oy = (float)((shift * 3 & 3) * 0.25);
            bp_mat m = bp_mat_identity();
            m.e = (double)ox;
            m.f = (double)oy;
            fill_pattern(fast, nbytes, 23u + (unsigned)shift);
            memcpy(ref, fast, nbytes);
            bp_surface sf = direct_surface(w, h, fast);
            bp_surface sr = direct_surface(w, h, ref);
            bp_rast_fill_path(&path, m, false, r, g, b, 1.0f, BP_BM_NORMAL, NULL, &sf, 1);
            bp_rast_fill_path(&path, m, false, r, g, b, 1.0f, BP_BM_NORMAL, clip, &sr, 1);
            char what[96];
            snprintf(what, sizeof what, "scanline partial opaque vs clipped %dx%d shift%d", w, h, shift);
            check_buf_equal(what, fast, ref, nbytes);
        }
        bp_path_free(&path);
        free(fast);
        free(ref);
        free(clip);
    }
}

static void test_scanline_clip_mask(void) {
    const int w = 64, h = 48;
    size_t npx = (size_t)w * (size_t)h;
    size_t nbytes = npx * 4u;
    uint8_t *fast = (uint8_t *)malloc(nbytes);
    uint8_t *ref = (uint8_t *)malloc(nbytes);
    uint8_t *before = (uint8_t *)malloc(nbytes);
    uint8_t *mask = (uint8_t *)malloc(npx);
    if (!fast || !ref || !before || !mask) {
        FAILF("out of memory");
        free(fast); free(ref); free(before); free(mask);
        return;
    }
    for (size_t i = 0; i < npx; i++) mask[i] = ((i % 7u) == 0u || (i % 11u) == 3u) ? 0u : 255u;
    fill_pattern(fast, nbytes, 5u);
    memcpy(ref, fast, nbytes);
    memcpy(before, fast, nbytes);
    bp_path path;
    build_covering_diamond(&path, w, h);
    bp_surface s = direct_surface(w, h, fast);
    bp_rast_fill_path(&path, bp_mat_identity(), false, 0.2f, 0.5f, 0.8f, 1.0f, BP_BM_NORMAL, mask, &s, 1);
    oracle_direct(ref, w, h, mask, 0.2f, 0.5f, 0.8f, 1.0f, BP_BM_NORMAL);
    check_buf_equal("scanline clipped vs generic", fast, ref, nbytes);
    /* Pixels under an empty clip byte keep their previous bytes. */
    for (size_t i = 0; i < npx; i++) {
        if (mask[i]) continue;
        g_checks++;
        if (memcmp(fast + i * 4u, before + i * 4u, 4) != 0) {
            FAILF("scanline clipped: pixel %zu under a zero clip byte was modified", i);
            break;
        }
    }
    bp_path_free(&path);
    free(fast);
    free(ref);
    free(before);
    free(mask);
}

static void test_scanline_float_surface(void) {
    const int w = 40, h = 30;
    size_t npx = (size_t)w * (size_t)h;
    float *fast = (float *)malloc(npx * 4u * sizeof(float));
    float *ref = (float *)malloc(npx * 4u * sizeof(float));
    if (!fast || !ref) { FAILF("out of memory"); free(fast); free(ref); return; }
    for (size_t i = 0; i < npx * 4u; i++) {
        float v = (float)((i * 13u + 7u) % 251u) / 255.0f;
        fast[i] = v;
        ref[i] = v;
    }
    bp_path path;
    build_covering_diamond(&path, w, h);
    bp_surface sf = {w, h, fast, false, NULL, NULL, 0, false, NULL, 1, 0u, 0, false};
    bp_surface sr = {w, h, ref, false, NULL, NULL, 0, false, NULL, 1, 0u, 0, false};
    bp_rast_fill_path(&path, bp_mat_identity(), false, 0.2f, 0.5f, 0.8f, 1.0f, BP_BM_NORMAL, NULL, &sf, 1);
    for (size_t i = 0; i < npx; i++) bp_composite_pixel(&sr, (int)i, 0.2f, 0.5f, 0.8f, 1.0f, BP_BM_NORMAL);
    g_checks++;
    if (memcmp(fast, ref, npx * 4u * sizeof(float)) != 0)
        FAILF("scanline float RGBA surface differs from per-pixel composite");
    for (size_t i = 0; i < npx; i++) {
        g_checks++;
        if (fast[i * 4u + 3u] != 1.0f) {
            FAILF("scanline float RGBA surface: alpha of pixel %zu is not 1.0 after an opaque fill", i);
            break;
        }
    }
    bp_path_free(&path);
    free(fast);
    free(ref);
}

/* ------------------------------------------------------------------------- */
/* PDF pages rendered through the public API                                 */
/* ------------------------------------------------------------------------- */

enum {
    PG_FULL_RECT,      /* one opaque rectangle covering the whole page */
    PG_FULL_RECT2,     /* same, different colour */
    PG_FULL_OVER,      /* one opaque rectangle larger than the page */
    PG_INSET,          /* opaque rectangle leaving a 1 unit border */
    PG_INSET_FRAC,     /* opaque rectangle with fractional inset edges */
    PG_TWO_HALVES,     /* two rectangles side by side covering the page */
    PG_TWO_OVERLAP,    /* two identical full-page rectangles */
    PG_TRANSLUCENT,    /* full-page rectangle at 50% fill alpha */
    PG_CLIP,           /* full-page rectangle under a rectangular clip */
    PG_DIAMOND,        /* non-axis-aligned path covering the whole page */
    PG_MULTIPLY,       /* full-page rectangle with the Multiply blend mode */
    PG_COUNT
};

static const char *const PAGE_CONTENT[PG_COUNT] = {
    [PG_FULL_RECT]   = "0.2 0.5 0.8 rg 0 0 64 48 re f",
    [PG_FULL_RECT2]  = "0.25 0.75 0.5 rg 0 0 64 48 re f",
    [PG_FULL_OVER]   = "0.2 0.5 0.8 rg -5 -7 74 62 re f",
    [PG_INSET]       = "0.2 0.5 0.8 rg 1 1 62 46 re f",
    [PG_INSET_FRAC]  = "0.2 0.5 0.8 rg 0.4 0.4 63.2 47.2 re f",
    [PG_TWO_HALVES]  = "0.2 0.5 0.8 rg 0 0 32 48 re 32 0 32 48 re f",
    [PG_TWO_OVERLAP] = "0.2 0.5 0.8 rg 0 0 64 48 re 0 0 64 48 re f",
    [PG_TRANSLUCENT] = "q /GS1 gs 0.2 0.5 0.8 rg 0 0 64 48 re f Q",
    [PG_CLIP]        = "q 10 10 44 28 re W n 0.2 0.5 0.8 rg 0 0 64 48 re f Q",
    [PG_DIAMOND]     = "0.2 0.5 0.8 rg -88 24 m 32 144 l 152 24 l 32 -96 l h f",
    [PG_MULTIPLY]    = "q /GS2 gs 0.2 0.5 0.8 rg 0 0 64 48 re f Q",
};

static size_t pdf_cat(uint8_t *out, size_t cap, size_t len, const char *fmt, ...) {
    if (len >= cap) return 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf((char *)out + len, cap - len, fmt, ap);
    va_end(ap);
    if (n < 0 || len + (size_t)n >= cap) return 0;
    return len + (size_t)n;
}

/* Minimal PDF 1.4, one 64x48 page per entry, with two ExtGState objects:
 * /GS1 (fill alpha 0.5) and /GS2 (Multiply blend mode). */
static size_t build_pdf(uint8_t *out, size_t cap, const char *const *contents, int npages) {
    size_t off[64];
    size_t len = pdf_cat(out, cap, 0, "%%PDF-1.4\n");
    char kids[512];
    size_t kl = 0;
    for (int i = 0; i < npages; i++) {
        int page_obj = 5 + 2 * i;
        kl += (size_t)snprintf(kids + kl, sizeof kids - kl, "%s%d 0 R", i ? " " : "", page_obj);
    }
    int nobj = 4 + 2 * npages;
    for (int num = 1; num <= nobj; num++) {
        off[num] = len;
        len = pdf_cat(out, cap, len, "%d 0 obj\n", num);
        if (num == 1) {
            len = pdf_cat(out, cap, len, "<< /Type /Catalog /Pages 2 0 R >>");
        } else if (num == 2) {
            len = pdf_cat(out, cap, len, "<< /Type /Pages /Kids [%s] /Count %d >>", kids, npages);
        } else if (num == 3) {
            len = pdf_cat(out, cap, len, "<< /Type /ExtGState /ca 0.5 /CA 0.5 >>");
        } else if (num == 4) {
            len = pdf_cat(out, cap, len, "<< /Type /ExtGState /BM /Multiply >>");
        } else if ((num - 5) % 2 == 0) {
            len = pdf_cat(out, cap, len,
                          "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 48] "
                          "/Resources << /ExtGState << /GS1 3 0 R /GS2 4 0 R >> >> "
                          "/Contents %d 0 R >>", num + 1);
        } else {
            const char *c = contents[(num - 6) / 2];
            len = pdf_cat(out, cap, len, "<< /Length %zu >>\nstream\n%s\nendstream", strlen(c), c);
        }
        len = pdf_cat(out, cap, len, "\nendobj\n");
    }
    size_t xref = len;
    len = pdf_cat(out, cap, len, "xref\n0 %d\n0000000000 65535 f \n", nobj + 1);
    for (int num = 1; num <= nobj; num++) len = pdf_cat(out, cap, len, "%010zu 00000 n \n", off[num]);
    len = pdf_cat(out, cap, len, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", nobj + 1, xref);
    return len;
}

static int render_page(const uint8_t *pdf, size_t pdf_len, int page, int wpx, int hpx,
                       uint32_t bg, uint8_t *out) {
    char err[256] = {0};
    bp_doc *doc = bp_open_memory(pdf, pdf_len, err, sizeof err);
    if (!doc) {
        FAILF("bp_open_memory failed: %s", err);
        return -1;
    }
    bp_render_opts o;
    memset(&o, 0, sizeof o);
    o.num_threads = 1;
    o.use_viewport = 0;
    o.bg_rgba = bg;
    int rc = bp_render_page(doc, page, wpx, hpx, &o, out);
    bp_close(doc);
    if (rc != 0) FAILF("bp_render_page(page %d, %dx%d) returned %d", page, wpx, hpx, rc);
    return rc;
}

static void test_render_full_page_rect(const uint8_t *pdf, size_t pdf_len) {
    static const int sizes[][2] = {{64, 48}, {128, 96}, {100, 75}, {37, 29}, {256, 192}, {5, 3}};
    uint8_t *buf = (uint8_t *)malloc(256u * 192u * 4u);
    if (!buf) { FAILF("out of memory"); return; }
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        int w = sizes[i][0], h = sizes[i][1];
        char what[96];
        memset(buf, 0x5A, (size_t)w * (size_t)h * 4u);
        if (render_page(pdf, pdf_len, PG_FULL_RECT, w, h, 0xFFFFFFFFu, buf) == 0) {
            snprintf(what, sizeof what, "render full-page rect %dx%d", w, h);
            check_all_px(what, buf, w, h, FILL[0], FILL[1], FILL[2], FILL[3]);
        }
        if (render_page(pdf, pdf_len, PG_FULL_RECT2, w, h, 0x112233FFu, buf) == 0) {
            snprintf(what, sizeof what, "render full-page rect colour 2 %dx%d", w, h);
            check_all_px(what, buf, w, h, FILL2[0], FILL2[1], FILL2[2], FILL2[3]);
        }
        if (render_page(pdf, pdf_len, PG_FULL_OVER, w, h, 0xFFFFFFFFu, buf) == 0) {
            snprintf(what, sizeof what, "render oversized full-page rect %dx%d", w, h);
            check_all_px(what, buf, w, h, FILL[0], FILL[1], FILL[2], FILL[3]);
        }
    }
    free(buf);
}

static void test_render_inset_and_fractional(const uint8_t *pdf, size_t pdf_len) {
    uint8_t buf[64 * 48 * 4];
    if (render_page(pdf, pdf_len, PG_INSET, 64, 48, 0xFFFFFFFFu, buf) != 0) return;
    for (int y = 0; y < 48; y++) {
        for (int x = 0; x < 64; x++) {
            const uint8_t *exp = (x >= 1 && x <= 62 && y >= 1 && y <= 46) ? FILL : WHITE;
            check_px("render inset rect", buf, 64, x, y, exp);
        }
    }
    /* Fractional inset: interior pixels are opaque fills, the one pixel wide
     * border is only partially covered and blends with the white background,
     * so the rectangle shortcut must not treat it as a full-surface paint. */
    if (render_page(pdf, pdf_len, PG_INSET_FRAC, 64, 48, 0xFFFFFFFFu, buf) != 0) return;
    check_px("render fractional inset interior", buf, 64, 32, 24, FILL);
    check_px("render fractional inset (1,1)", buf, 64, 1, 1, FILL);
    check_px("render fractional inset (62,46)", buf, 64, 62, 46, FILL);
    static const int corners[][2] = {{0, 0}, {63, 0}, {0, 47}, {63, 47}};
    for (size_t i = 0; i < sizeof corners / sizeof corners[0]; i++) {
        const uint8_t *p = buf + ((size_t)corners[i][1] * 64u + (size_t)corners[i][0]) * 4u;
        g_checks++;
        if (p[3] != 255u || p[0] < FILL[0] || p[1] < FILL[1] || p[2] < FILL[2] ||
            (p[0] == FILL[0] && p[1] == FILL[1] && p[2] == FILL[2])) {
            FAILF("render fractional inset: corner (%d,%d) = (%u,%u,%u,%u) was not blended with the background",
                  corners[i][0], corners[i][1], p[0], p[1], p[2], p[3]);
        }
    }
    /* The same fractional rectangle at a larger scale keeps a hard fill
     * interior and soft outer pixels. */
    uint8_t *big = (uint8_t *)malloc(128u * 96u * 4u);
    if (!big) { FAILF("out of memory"); return; }
    if (render_page(pdf, pdf_len, PG_INSET_FRAC, 128, 96, 0xFFFFFFFFu, big) == 0) {
        check_px("render fractional inset 2x interior", big, 128, 64, 48, FILL);
        const uint8_t *p = big;
        g_checks++;
        if (p[3] != 255u || p[0] <= FILL[0] || p[1] <= FILL[1] || p[2] <= FILL[2])
            FAILF("render fractional inset 2x: corner pixel (%u,%u,%u,%u) was not blended", p[0], p[1], p[2], p[3]);
    }
    free(big);
}

static void test_render_multiple_rects(const uint8_t *pdf, size_t pdf_len) {
    static const int sizes[][2] = {{64, 48}, {128, 96}};
    uint8_t *buf = (uint8_t *)malloc(128u * 96u * 4u);
    if (!buf) { FAILF("out of memory"); return; }
    for (size_t i = 0; i < 2; i++) {
        int w = sizes[i][0], h = sizes[i][1];
        if (render_page(pdf, pdf_len, PG_TWO_HALVES, w, h, 0xFFFFFFFFu, buf) == 0)
            check_all_px("render two half-page rects", buf, w, h, FILL[0], FILL[1], FILL[2], FILL[3]);
        if (render_page(pdf, pdf_len, PG_TWO_OVERLAP, w, h, 0xFFFFFFFFu, buf) == 0)
            check_all_px("render two overlapping full-page rects", buf, w, h, FILL[0], FILL[1], FILL[2], FILL[3]);
    }
    free(buf);
}

static void test_render_translucent(const uint8_t *pdf, size_t pdf_len) {
    uint8_t buf[64 * 48 * 4];
    if (render_page(pdf, pdf_len, PG_TRANSLUCENT, 64, 48, 0xFFFFFFFFu, buf) != 0) return;
    /* Reference: the generic compositor blending the fill at alpha 0.5 over
     * an opaque white pixel. */
    uint8_t ref_px[4] = {255, 255, 255, 255};
    bp_surface s = direct_surface(1, 1, ref_px);
    bp_composite_pixel(&s, 0, 0.2f, 0.5f, 0.8f, 0.5f, BP_BM_NORMAL);
    check_all_px("render translucent full-page rect", buf, 64, 48, ref_px[0], ref_px[1], ref_px[2], ref_px[3]);
    g_checks++;
    if (ref_px[0] == FILL[0] && ref_px[1] == FILL[1] && ref_px[2] == FILL[2])
        FAILF("test oracle: translucent blend unexpectedly equals the opaque fill colour");
}

static void test_render_clip(const uint8_t *pdf, size_t pdf_len) {
    uint8_t buf[64 * 48 * 4];
    if (render_page(pdf, pdf_len, PG_CLIP, 64, 48, 0xFFFFFFFFu, buf) != 0) return;
    for (int y = 0; y < 48; y++) {
        for (int x = 0; x < 64; x++) {
            const uint8_t *exp = (x >= 10 && x < 54 && y >= 10 && y < 38) ? FILL : WHITE;
            check_px("render clipped full-page rect", buf, 64, x, y, exp);
        }
    }
    uint8_t *big = (uint8_t *)malloc(128u * 96u * 4u);
    if (!big) { FAILF("out of memory"); return; }
    if (render_page(pdf, pdf_len, PG_CLIP, 128, 96, 0xFFFFFFFFu, big) == 0) {
        for (int y = 0; y < 96; y++) {
            for (int x = 0; x < 128; x++) {
                const uint8_t *exp = (x >= 20 && x < 108 && y >= 20 && y < 76) ? FILL : WHITE;
                check_px("render clipped full-page rect 2x", big, 128, x, y, exp);
            }
        }
    }
    free(big);
}

static void test_render_diamond(const uint8_t *pdf, size_t pdf_len) {
    static const int sizes[][2] = {{64, 48}, {128, 96}};
    uint8_t *buf = (uint8_t *)malloc(128u * 96u * 4u);
    if (!buf) { FAILF("out of memory"); return; }
    for (size_t i = 0; i < 2; i++) {
        int w = sizes[i][0], h = sizes[i][1];
        if (render_page(pdf, pdf_len, PG_DIAMOND, w, h, 0xFFFFFFFFu, buf) == 0)
            check_all_px("render covering diamond path", buf, w, h, FILL[0], FILL[1], FILL[2], FILL[3]);
    }
    free(buf);
}

static void test_render_multiply(const uint8_t *pdf, size_t pdf_len) {
    /* bp_render_opts.bg_rgba holds R in the most significant byte. */
    static const uint32_t bgs[] = {0x808080FFu, 0x604020FFu, 0xFFFFFFFFu};
    uint8_t buf[64 * 48 * 4];
    for (size_t i = 0; i < sizeof bgs / sizeof bgs[0]; i++) {
        if (render_page(pdf, pdf_len, PG_MULTIPLY, 64, 48, bgs[i], buf) != 0) continue;
        uint8_t ref_px[4] = {(uint8_t)(bgs[i] >> 24), (uint8_t)(bgs[i] >> 16),
                             (uint8_t)(bgs[i] >> 8), (uint8_t)bgs[i]};
        bp_surface s = direct_surface(1, 1, ref_px);
        bp_composite_pixel(&s, 0, 0.2f, 0.5f, 0.8f, 1.0f, BP_BM_MULTIPLY);
        check_all_px("render multiply full-page rect", buf, 64, 48, ref_px[0], ref_px[1], ref_px[2], ref_px[3]);
        g_checks++;
        if (bgs[i] != 0xFFFFFFFFu && ref_px[0] == FILL[0] && ref_px[1] == FILL[1] && ref_px[2] == FILL[2])
            FAILF("test oracle: Multiply result unexpectedly equals the plain source colour");
    }
}

/* The rectangle shortcut has a 4-byte aligned fast fill and a byte-wise
 * fallback for destinations that are not 4-byte aligned.  A caller-provided
 * surface with a deliberately misaligned RGBA8 buffer exercises the fallback
 * through the content-stream interpreter. */
static void test_exec_unaligned_direct(const uint8_t *pdf, size_t pdf_len) {
    char err[256] = {0};
    bp_doc *doc = bp_open_memory(pdf, pdf_len, err, sizeof err);
    if (!doc) { FAILF("bp_open_memory failed: %s", err); return; }
    const char *content = "0.2 0.5 0.8 rg 0 0 64 48 re f";
    const int w = 64, h = 48;
    size_t nbytes = (size_t)w * (size_t)h * 4u;
    uint8_t *raw = (uint8_t *)malloc(nbytes + 16u);
    if (!raw) { FAILF("out of memory"); bp_close(doc); return; }
    for (size_t off = 1; off <= 3; off++) {
        memset(raw, 0xA5, nbytes + 16u);
        uint8_t *dst = raw + off;
        bp_surface s = direct_surface(w, h, dst);
        bp_arena arena;
        bp_arena_init(&arena, 16u * 1024u);
        int rc = bp_exec_content_stream(doc, &arena, (const uint8_t *)content, strlen(content),
                                        NULL, bp_mat_identity(), &s, 1, 0);
        bp_arena_free(&arena);
        g_checks++;
        if (rc != 0) {
            FAILF("bp_exec_content_stream on misaligned surface (+%zu) returned %d", off, rc);
            continue;
        }
        char what[96];
        snprintf(what, sizeof what, "content-stream full-page rect, buffer misaligned by %zu", off);
        check_all_px(what, dst, w, h, FILL[0], FILL[1], FILL[2], FILL[3]);
        g_checks += 2;
        if (raw[0] != 0xA5)
            FAILF("misaligned fill (+%zu) wrote before the surface buffer", off);
        if (raw[nbytes + off] != 0xA5)
            FAILF("misaligned fill (+%zu) wrote past the surface buffer", off);
    }
    free(raw);
    bp_close(doc);
}

int main(void) {
    uint8_t pdf[65536];
    size_t pdf_len = build_pdf(pdf, sizeof pdf, PAGE_CONTENT, PG_COUNT);
    if (pdf_len == 0) {
        fprintf(stderr, "FAIL: could not build the test PDF\n");
        return 1;
    }
    /* Scanline rasterizer shortcuts and their fallbacks (internal API). */
    test_scanline_opaque_overwrites();
    test_scanline_matches_generic();
    test_scanline_partial_matches_clipped();
    test_scanline_clip_mask();
    test_scanline_float_surface();
    /* Public renderer: rectangle batch shortcut and its fallbacks. */
    test_render_full_page_rect(pdf, pdf_len);
    test_render_inset_and_fractional(pdf, pdf_len);
    test_render_multiple_rects(pdf, pdf_len);
    test_render_translucent(pdf, pdf_len);
    test_render_clip(pdf, pdf_len);
    test_render_diamond(pdf, pdf_len);
    test_render_multiply(pdf, pdf_len);
    test_exec_unaligned_direct(pdf, pdf_len);
    if (g_fail) {
        fprintf(stderr, "interactivity_fill: %d failure(s), %zu checks\n", g_fail, g_checks);
        return 1;
    }
    printf("interactivity_fill: all %zu checks passed\n", g_checks);
    return 0;
}
