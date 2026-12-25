/* SPDX-License-Identifier: AGPL-3.0-only */
/* Regression tests for deferred page background fill vs. direct pixel writes
 * (interactivity/zoom work in src/bp_render.c):
 *
 *   A page background is painted lazily on the first paint that needs it, so
 *   an opaque full-page rectangle can replace it. Fast paths that write one
 *   pixel straight into the RGBA8 output (tiny polygons and tiny staged
 *   triangles in the interpreter and in the binary/display-list replay, and
 *   the solid clip-run copy) must settle the deferred background before
 *   writing.
 *   Otherwise the background fill that runs at the next paint (or at the end
 *   of the page) overwrites their pixels and the page loses them.
 *
 * Build against the engine library (from the repository root), shared:
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude \
 *      tests/zoom_first_paint.c build/libkret_pdf_engine.so \
 *      -Wl,-rpath,'$ORIGIN/../build' -o build/zoom_first_paint_test
 * or static (with the optional library flags the archive was built with):
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude \
 *      tests/zoom_first_paint.c build/libkret_pdf_engine.a \
 *      -lz -lm -lpthread -ldl -o build/zoom_first_paint_test
 *   build/zoom_first_paint_test
 * Exit status is 0 only when every check passes. */
#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kret_pdf_engine.h"

static int g_fail = 0;
static int g_checks = 0;

#define FAILF(...)                                                                       \
    do {                                                                                 \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                            \
        fprintf(stderr, __VA_ARGS__);                                                    \
        fputc('\n', stderr);                                                             \
        g_fail++;                                                                        \
    } while (0)

#define CHECK(cond, ...)                                                                 \
    do {                                                                                 \
        g_checks++;                                                                      \
        if (!(cond)) FAILF(__VA_ARGS__);                                                 \
    } while (0)

/* Build a one-page 200x200 pt PDF with the given content stream in memory. */
typedef struct Buf {
    char *p;
    size_t len, cap;
} Buf;

static void buf_add(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0 || b->len + (size_t)need + 1 > b->cap) {
        fprintf(stderr, "test buffer overflow\n");
        exit(2);
    }
    va_start(ap, fmt);
    vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    b->len += (size_t)need;
}

static uint8_t *make_pdf(const char *content, size_t *out_len) {
    Buf b;
    b.cap = 8192;
    b.len = 0;
    b.p = (char *)malloc(b.cap);
    if (!b.p) exit(2);
    size_t clen = strlen(content);
    long off[5] = {0, 0, 0, 0, 0};
    buf_add(&b, "%%PDF-1.4\n%%\xE2\xE3\xCF\xD3\n");
    off[1] = (long)b.len;
    buf_add(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = (long)b.len;
    buf_add(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = (long)b.len;
    buf_add(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                "/Resources << /ExtGState << /GS1 << /BM /Multiply >> >> >> "
                "/Contents 4 0 R >>\nendobj\n");
    off[4] = (long)b.len;
    buf_add(&b, "4 0 obj\n<< /Length %zu >>\nstream\n", clen);
    buf_add(&b, "%s", content);
    buf_add(&b, "endstream\nendobj\n");
    long xref = (long)b.len;
    buf_add(&b, "xref\n0 5\n0000000000 65535 f \n");
    for (int i = 1; i <= 4; i++) buf_add(&b, "%010ld 00000 n \n", off[i]);
    buf_add(&b, "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n", xref);
    *out_len = b.len;
    return (uint8_t *)b.p;
}

static uint8_t *render(const uint8_t *pdf, size_t len, int w, int h) {
    char err[256] = {0};
    bp_doc *doc = bp_open_memory(pdf, len, err, sizeof(err));
    if (!doc) {
        FAILF("open failed: %s", err);
        return NULL;
    }
    uint8_t *out = (uint8_t *)calloc((size_t)w * (size_t)h * 4u, 1u);
    if (!out) exit(2);
    int rc = bp_render_page(doc, 0, w, h, NULL, out);
    bp_close(doc);
    if (rc != 0) {
        FAILF("render %dx%d failed rc=%d", w, h, rc);
        free(out);
        return NULL;
    }
    return out;
}

static void render_into_doc(bp_doc *doc, int w, int h, uint8_t *out, const char *what) {
    memset(out, 0xA5, (size_t)w * (size_t)h * 4u);
    int rc = bp_render_page(doc, 0, w, h, NULL, out);
    CHECK(rc == 0, "%s: render %dx%d rc=%d", what, w, h, rc);
}

static const uint8_t *px(const uint8_t *buf, int w, int x, int y) {
    return buf + ((size_t)y * (size_t)w + (size_t)x) * 4u;
}

static int is_white(const uint8_t *p) { return p[0] == 255 && p[1] == 255 && p[2] == 255 && p[3] == 255; }
static int is_reddish(const uint8_t *p) { return p[0] >= 250 && p[1] <= 215 && p[2] <= 215 && p[3] == 255 && p[0] > p[1] + 30; }
static int is_blue(const uint8_t *p) { return p[2] >= 250 && p[0] <= 5 && p[1] <= 5 && p[3] == 255; }

static size_t count_nonwhite(const uint8_t *buf, int w, int h) {
    size_t n = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (!is_white(px(buf, w, x, y))) n++;
    return n;
}

/* A 0.4 x 0.3 pt right triangle at PDF (50, 50): at 2x it sits in one device
 * pixel with partial coverage (alpha < 1), which takes the tiny-triangle
 * direct composite branch. Device pixel (100, 299) in the 400x400 output. */
static const char TINY_TRI[] = "1 0 0 rg\n50 50 m 50.4 50 l 50.2 50.3 l h f\n";
/* The same triangle followed by an opaque blue 40x40 pt rectangle. */
static const char TINY_THEN_RECT[] =
    "1 0 0 rg\n50 50 m 50.4 50 l 50.2 50.3 l h f\n"
    "0 0 1 rg\n100 100 40 40 re f\n";
/* The tiny triangle with a multiply blend: the tiny-polygon fast path cannot
 * use its normal-blend RGBA store and falls back to the general pixel
 * compositor, which reads the destination pixel (the background). Still one
 * device pixel at 2x: (100, 299). */
static const char TINY_TRI_MULTIPLY[] =
    "/GS1 gs\n1 0 0 rg\n50 50 m 50.4 50 l 50.2 50.3 l h f\n";

int main(void) {
    size_t len = 0;

    /* 1. Tiny triangle alone: the pixel must survive the end-of-page fill. */
    uint8_t *pdf = make_pdf(TINY_TRI, &len);
    uint8_t *img = render(pdf, len, 400, 400);
    if (img) {
        CHECK(count_nonwhite(img, 400, 400) == 1, "tiny triangle alone: nonwhite=%zu (want 1)",
              count_nonwhite(img, 400, 400));
        CHECK(is_reddish(px(img, 400, 100, 299)), "tiny triangle alone: pixel (100,299) lost or wrong colour");
        CHECK(is_white(px(img, 400, 99, 299)) && is_white(px(img, 400, 101, 299)),
              "tiny triangle alone: paint leaked into a neighbour pixel");
        free(img);
    }
    free(pdf);

    /* 2. Tiny triangle followed by a big rectangle: the rectangle's first
     *    paint settles the background, and the earlier triangle must stay. */
    pdf = make_pdf(TINY_THEN_RECT, &len);
    img = render(pdf, len, 400, 400);
    if (img) {
        CHECK(count_nonwhite(img, 400, 400) == 6401, "tiny then rect: nonwhite=%zu (want 6401)",
              count_nonwhite(img, 400, 400));
        CHECK(is_reddish(px(img, 400, 100, 299)), "tiny then rect: pixel (100,299) lost");
        CHECK(is_blue(px(img, 400, 240, 160)), "tiny then rect: blue rectangle not drawn");
        free(img);
    }

    /* 3. Tiny triangle under a non-normal blend (general pixel compositor path). */
    uint8_t *pdf_sq = make_pdf(TINY_TRI_MULTIPLY, &len);
    img = render(pdf_sq, len, 400, 400);
    if (img) {
        CHECK(count_nonwhite(img, 400, 400) == 1, "tiny multiply triangle alone: nonwhite=%zu (want 1)",
              count_nonwhite(img, 400, 400));
        CHECK(is_reddish(px(img, 400, 100, 299)), "tiny multiply triangle alone: pixel (100,299) lost or wrong colour");
        free(img);
    }
    free(pdf_sq);

    /* 4. Same document rendered at two sizes, so later renders go through the
     *    display-list / binary replay and the page cache instead of the plain
     *    interpreter. The tiny pixel must be present on every size. */
    pdf = make_pdf(TINY_THEN_RECT, &len);
    char err[256] = {0};
    bp_doc *doc = bp_open_memory(pdf, len, err, sizeof(err));
    CHECK(doc != NULL, "open for two-size render failed: %s", err);
    if (doc) {
        const int S1 = 400, S2 = 404;
        uint8_t *a = (uint8_t *)calloc((size_t)S1 * S1 * 4u, 1u);
        uint8_t *b = (uint8_t *)calloc((size_t)S2 * S2 * 4u, 1u);
        uint8_t *c = (uint8_t *)calloc((size_t)S2 * S2 * 4u, 1u);
        if (!a || !b || !c) exit(2);
        render_into_doc(doc, S1, S1, a, "two-size");
        CHECK(is_reddish(px(a, S1, 100, 299)), "two-size first render: tiny pixel lost");
        render_into_doc(doc, S2, S2, b, "two-size");
        /* 404/200 = 2.02x: triangle centre maps to device (101.4, 302.7). */
        CHECK(is_reddish(px(b, S2, 101, 302)), "two-size second render (replay): tiny pixel lost");
        CHECK(is_blue(px(b, S2, 242, 162)), "two-size second render: blue rectangle not drawn");
        CHECK(is_white(px(b, S2, 10, 10)) && is_white(px(b, S2, 393, 10)) &&
              is_white(px(b, S2, 10, 393)) && is_white(px(b, S2, 393, 393)),
              "two-size second render: background corners not white");
        render_into_doc(doc, S2, S2, c, "two-size repeat");
        CHECK(memcmp(b, c, (size_t)S2 * S2 * 4u) == 0, "two-size repeated render differs from first render at same size");
        free(a);
        free(b);
        free(c);
        bp_close(doc);
    }
    free(pdf);

    if (g_fail) {
        fprintf(stderr, "zoom_first_paint: %d of %d checks FAILED\n", g_fail, g_checks);
        return 1;
    }
    printf("zoom_first_paint: PASS (%d checks)\n", g_checks);
    return 0;
}
