/* SPDX-License-Identifier: AGPL-3.0-only */
/* Regression tests for the persistent raster worker pool (src/bp_pool.c) and
 * the batched fill / premultiply helpers it drives in src/bp_render.c:
 *
 *   - pixel identity: pages drawn through the pool (opaque page clear, opaque
 *     and translucent rectangle batches, scanline fills, cubic curve sides,
 *     strokes, a Form XObject that is premultiplied) render byte-for-byte the
 *     same with 1, 4, 8 and automatic worker counts;
 *   - concurrency: several application threads rendering the same and
 *     different documents at once keep the serial output and never deadlock;
 *   - nested batches: a pool task that dispatches another batch (inline on
 *     the worker, and inline from the caller while the pool is busy) and a
 *     second thread that finds the pool busy both complete every task once;
 *   - teardown: repeated open/render/close and fork() while the pool is warm
 *     (the child resets the pool and renders the same bytes as the parent);
 *   - dlclose: the shared library named by KRET_PDF_LIB (when it points to a
 *     shared object) can be loaded, render, and be unloaded again; its
 *     workers are joined by the library destructor, so the thread count
 *     returns to where it was and the next load still renders.
 *
 * Build against the engine library (from the repository root):
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc -Ithird_party \
 *      tests/renderpool.c build/libkret_pdf_engine.a \
 *      -lz -lm -lpthread -ldl -o .tmp/renderpool_test
 * Add the pkg-config link flags of any optional library (freetype2, libopenjp2,
 * jbig2dec, lcms2) that the engine archive was compiled with.
 *   .tmp/renderpool_test
 * Exit status is 0 only when every check passes. */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kret_pdf_engine.h"
#include "bp_internal.h"
#include "bp_pool.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif
/* dlopen lives in libc on macOS and glibc >= 2.34; the matrix's C test link
 * line does not pass -ldl, so the dlclose check is compiled only there. */
#if !defined(_WIN32) && (defined(__APPLE__) || defined(__ANDROID__) || \
                         (defined(__GLIBC__) && defined(__GLIBC_PREREQ) && __GLIBC_PREREQ(2, 34)))
#define RP_HAVE_DLCLOSE 1
#include <dlfcn.h>
#endif

static int g_fail = 0;
static size_t g_checks = 0;

#define FAILF(...)                                                                       \
    do {                                                                                 \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                             \
        fprintf(stderr, __VA_ARGS__);                                                    \
        fputc('\n', stderr);                                                             \
        g_fail++;                                                                        \
    } while (0)

#define CHECK(cond, ...)                                                                 \
    do {                                                                                 \
        g_checks++;                                                                      \
        if (!(cond)) FAILF(__VA_ARGS__);                                                 \
    } while (0)

/* ------------------------------------------------------------------------- */
/* Fixture PDF                                                               */
/* ------------------------------------------------------------------------- */

/* Page content streams on a 64x48 page.  Every pool call site in the rasters
 * is reached by at least one of them. */
static const char *const PAGE_CONTENT[] = {
    /* 0: opaque page clear, rect batch of opaque and translucent rects. */
    "0.9 0.85 0.8 rg 0 0 64 48 re f "
    "0.2 0.5 0.8 rg 4 4 24 18 re f 0.8 0.3 0.1 rg 30 10 20 30 re f "
    "q 0.3 0.6 0.4 rg 0.6 14 12 re f 18 22 40 10 re f Q",
    /* 1: polygon whose sides are cubic/v/y curves that are straight to the
     * flattening test (all four c sides, a v side and a y side), a real
     * curved outline, and a stroked path. */
    "0.2 0.5 0.8 rg 10 10 m "
    "10 10 26 40 40 38 c 40 38 46 24 50 12 c "
    "50 12 50 12 50 12 c 20 8 20 8 v 20 8 20 8 y h f "
    "0.1 0.4 0.3 rg 32 4 m 32 4 46 44 56 24 c 56 24 40 40 60 40 c h f "
    "2 w 0.1 0.1 0.1 RG 3 5 m 61 43 l 5 43 m 59 5 l S",
    /* 2: filled Form XObject with transparency; cached and premultiplied. */
    "q 1 0 0 1 0 0 cm /Fm1 Do Q",
    /* 3: plain l polygon fill, intersect-eo fill, and a small winding path. */
    "0.6 0.2 0.7 rg 10 10 m 54 12 l 30 44 l h f "
    "0.2 0.7 0.3 rg 12 12 m 52 14 l 30 40 l h 18 16 m 46 18 l 30 34 l h f* "
    "q 0.9 0.9 0.1 rg 20 20 m 44 20 l 44 36 l 20 36 l h W n 0 0 64 48 re f Q",
    /* 4: triangle fan (small polygon shortcut) and translucent curves. */
    ("q 0.4 0.2 0.9 rg 20 20 m 40 22 l 30 36 l h f Q "
     "q 0.9 0.1 0.2 rg 6 30 m 6 30 20 44 34 40 c 34 40 46 36 58 30 c h f Q"),
    /* 5: stroked rectangle wholly above the top edge whose 4 pt stroke
     * still reaches 2 units into the page: the rect batch's coverage band
     * must include the stroke's reach, not just the rectangle. */
    "4 w 0.1 0.1 0.1 RG 12 48 40 2 re S",
};
#define N_CONTENT ((int)(sizeof PAGE_CONTENT / sizeof PAGE_CONTENT[0]))
#define N_PAGES 10

static size_t pdf_cat(uint8_t *out, size_t cap, size_t len, const char *fmt, ...) {
    if (len >= cap) return 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf((char *)out + len, cap - len, fmt, ap);
    va_end(ap);
    if (n < 0 || len + (size_t)n >= cap) return 0;
    return len + (size_t)n;
}

static const char FORM_CONTENT[] =
    "0.2 0.4 0.9 rg 4 6 40 30 re f q /GS1 gs 0.9 0.2 0.1 rg 20 14 38 28 re f Q "
    "0 0.6 0.3 rg 8 30 m 50 34 l 24 44 l h f";

/* Minimal PDF: catalog, pages, one ExtGState (/GS1 ca 0.6), one Form
 * XObject, then a page/content pair per page. */
static size_t build_pdf(uint8_t *out, size_t cap) {
    size_t off[128];
    size_t len = pdf_cat(out, cap, 0, "%%PDF-1.5\n");
    int form_obj = 5;
    int first_page = 6;
    int nobj = first_page - 1 + 2 * N_PAGES;
    char kids[512];
    size_t kl = 0;
    for (int i = 0; i < N_PAGES; i++)
        kl += (size_t)snprintf(kids + kl, sizeof kids - kl, "%s%d 0 R", i ? " " : "", first_page + 2 * i);
    for (int num = 1; num <= nobj && len > 0; num++) {
        off[num] = len;
        len = pdf_cat(out, cap, len, "%d 0 obj\n", num);
        if (num == 1) {
            len = pdf_cat(out, cap, len, "<< /Type /Catalog /Pages 2 0 R >>");
        } else if (num == 2) {
            len = pdf_cat(out, cap, len, "<< /Type /Pages /Kids [%s] /Count %d >>", kids, N_PAGES);
        } else if (num == 3) {
            len = pdf_cat(out, cap, len, "<< /Type /ExtGState /ca 0.6 /CA 0.6 >>");
        } else if (num == 4) {
            len = pdf_cat(out, cap, len, "<< /Producer (renderpool test) >>");
        } else if (num == form_obj) {
            len = pdf_cat(out, cap, len,
                          "<< /Type /XObject /Subtype /Form /BBox [0 0 64 48] "
                          "/Resources << /ExtGState << /GS1 3 0 R >> >> /Length %zu >>\nstream\n%s\nendstream",
                          strlen(FORM_CONTENT), FORM_CONTENT);
        } else if ((num - first_page) % 2 == 0) {
            len = pdf_cat(out, cap, len,
                          "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 48] "
                          "/Resources << /XObject << /Fm1 %d 0 R >> >> /Contents %d 0 R >>",
                          form_obj, num + 1);
        } else {
            int pg = (num - first_page - 1) / 2;
            const char *c = PAGE_CONTENT[pg % N_CONTENT];
            len = pdf_cat(out, cap, len, "<< /Length %zu >>\nstream\n%s\nendstream", strlen(c), c);
        }
        len = pdf_cat(out, cap, len, "\nendobj\n");
    }
    if (len == 0) return 0;
    size_t xref = len;
    len = pdf_cat(out, cap, len, "xref\n0 %d\n0000000000 65535 f \n", nobj + 1);
    for (int num = 1; num <= nobj && len > 0; num++) len = pdf_cat(out, cap, len, "%010zu 00000 n \n", off[num]);
    len = pdf_cat(out, cap, len, "trailer\n<< /Size %d /Root 1 0 R /Info 4 0 R >>\nstartxref\n%zu\n%%%%EOF\n", nobj + 1, xref);
    return len;
}

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* Render `page` of the in-memory PDF at 128x96 with the given worker count. */
static int render_hash(const uint8_t *pdf, size_t pdf_len, int page, int w, int h, int threads,
                       uint64_t *hash) {
    char err[256] = {0};
    bp_doc *doc = bp_open_memory(pdf, pdf_len, err, sizeof err);
    if (!doc) {
        FAILF("bp_open_memory failed: %s", err);
        return -1;
    }
    uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!rgba) {
        bp_close(doc);
        FAILF("out of memory");
        return -1;
    }
    memset(rgba, 0xA5, (size_t)w * (size_t)h * 4u);
    bp_render_opts o;
    memset(&o, 0, sizeof o);
    o.num_threads = threads;
    o.bg_rgba = 0xFFFFFFFFu;
    int rc = bp_render_page(doc, page, w, h, &o, rgba);
    if (rc == 0) *hash = fnv1a(rgba, (size_t)w * (size_t)h * 4u);
    free(rgba);
    bp_close(doc);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Pixel identity across worker counts                                      */
/* ------------------------------------------------------------------------- */

static void test_thread_counts_match_serial(const uint8_t *pdf, size_t pdf_len) {
    static const int threads[] = {4, 8, 0};
    const int w = 128, h = 96;
    uint64_t serial[N_PAGES];
    for (int p = 0; p < N_PAGES; p++) {
        CHECK(render_hash(pdf, pdf_len, p, w, h, 1, &serial[p]) == 0, "serial render page %d failed", p);
        CHECK(serial[p] != fnv1a((const uint8_t *)"", 0) && serial[p] != 0, "page %d: serial hash not computed", p);
    }
    for (size_t t = 0; t < sizeof threads / sizeof threads[0]; t++) {
        for (int p = 0; p < N_PAGES; p++) {
            uint64_t got = 0;
            CHECK(render_hash(pdf, pdf_len, p, w, h, threads[t], &got) == 0, "render page %d threads=%d failed", p, threads[t]);
            CHECK(got == serial[p], "page %d: threads=%d hash %016llx differs from serial %016llx", p, threads[t],
                  (unsigned long long)got, (unsigned long long)serial[p]);
        }
    }
    /* Different output sizes: 1x1, odd, and large enough for the parallel
     * page clear (>= 16 MiB only parallelises, so stay small and fast here). */
    static const int sizes[][2] = {{1, 1}, {17, 9}, {64, 48}, {200, 150}, {96, 128}};
    for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
        int sw = sizes[s][0], sh = sizes[s][1];
        for (int p = 0; p < N_CONTENT; p++) {
            uint64_t a = 0, b = 0;
            CHECK(render_hash(pdf, pdf_len, p, sw, sh, 1, &a) == 0, "serial %dx%d page %d failed", sw, sh, p);
            CHECK(render_hash(pdf, pdf_len, p, sw, sh, 8, &b) == 0, "parallel %dx%d page %d failed", sw, sh, p);
            CHECK(a == b, "%dx%d page %d: parallel hash %016llx differs from serial %016llx", sw, sh, p,
                  (unsigned long long)b, (unsigned long long)a);
        }
    }
    /* Repeat one page many times: a reused worker pool must stay bit exact. */
    uint64_t prev = 0;
    for (int rep = 0; rep < 12; rep++) {
        uint64_t got = 0;
        CHECK(render_hash(pdf, pdf_len, 1, w, h, 8, &got) == 0, "repeat render %d failed", rep);
        if (rep > 0) CHECK(got == prev, "repeat %d: hash %016llx != %016llx", rep, (unsigned long long)got, (unsigned long long)prev);
        prev = got;
    }
    CHECK(prev == serial[1], "repeated page 1 hash differs from the first serial render");
}

/* A stroked rectangle that sits wholly beyond the top edge still paints the
 * part of its stroke that reaches into the page. */
static void test_stroke_reach_past_page_edge(const uint8_t *pdf, size_t pdf_len) {
    const int w = 128, h = 96;
    char err[256] = {0};
    bp_doc *doc = bp_open_memory(pdf, pdf_len, err, sizeof err);
    CHECK(doc != NULL, "bp_open_memory failed: %s", err);
    if (!doc) return;
    uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    CHECK(rgba != NULL, "out of memory");
    if (rgba) {
        memset(rgba, 0, (size_t)w * (size_t)h * 4u);
        bp_render_opts o;
        memset(&o, 0, sizeof o);
        o.num_threads = 1;
        o.bg_rgba = 0xFFFFFFFFu;
        int rc = bp_render_page(doc, 5, w, h, &o, rgba);
        CHECK(rc == 0, "render of the edge-stroke page failed: %d", rc);
        int ink = 0;
        for (int y = 0; y < 6; y++) {
            for (int x = 0; x < w; x++) {
                const uint8_t *px = rgba + ((size_t)y * (size_t)w + (size_t)x) * 4u;
                if (px[0] < 128 && px[1] < 128 && px[2] < 128) ink++;
            }
        }
        CHECK(ink > 0, "stroke of a rectangle above the top edge left no ink in the top rows");
        free(rgba);
    }
    bp_close(doc);
}

/* ------------------------------------------------------------------------- */
/* Concurrent application threads                                           */
/* ------------------------------------------------------------------------- */

typedef struct {
    const uint8_t *pdf;
    size_t pdf_len;
    const uint64_t *expect;
    int id;
    int shared_doc;
    bp_doc *doc;
    int fail;
} mt_arg;

static void *mt_thread(void *p) {
    mt_arg *a = (mt_arg *)p;
    bp_doc *doc = a->doc;
    if (!doc) {
        char err[256] = {0};
        doc = bp_open_memory(a->pdf, a->pdf_len, err, sizeof err);
        if (!doc) {
            a->fail++;
            return NULL;
        }
    }
    uint8_t *rgba = (uint8_t *)malloc(128u * 96u * 4u);
    if (!rgba) {
        a->fail++;
        if (!a->doc) bp_close(doc);
        return NULL;
    }
    for (int rep = 0; rep < 3; rep++) {
        for (int p = 0; p < N_PAGES; p++) {
            int page = (p + a->id) % N_PAGES;
            bp_render_opts o;
            memset(&o, 0, sizeof o);
            o.num_threads = 0;
            o.bg_rgba = 0xFFFFFFFFu;
            memset(rgba, 0xA5, 128u * 96u * 4u);
            if (bp_render_page(doc, page, 128, 96, &o, rgba) != 0) {
                a->fail++;
                continue;
            }
            if (fnv1a(rgba, 128u * 96u * 4u) != a->expect[page]) {
                a->fail++;
                fprintf(stderr, "FAIL thread %d rep %d page %d: output differs from serial\n", a->id, rep, page);
            }
        }
    }
    free(rgba);
    if (!a->doc) bp_close(doc);
    return NULL;
}

static void test_concurrent_threads(const uint8_t *pdf, size_t pdf_len) {
    const int w = 128, h = 96;
    uint64_t expect[N_PAGES];
    for (int p = 0; p < N_PAGES; p++)
        CHECK(render_hash(pdf, pdf_len, p, w, h, 1, &expect[p]) == 0, "serial page %d failed", p);
    enum { NT = 5 };
    for (int shared = 0; shared <= 1; shared++) {
        char err[256] = {0};
        bp_doc *shared_doc = shared ? bp_open_memory(pdf, pdf_len, err, sizeof err) : NULL;
        if (shared) CHECK(shared_doc != NULL, "shared bp_open_memory failed: %s", err);
        mt_arg args[NT];
        pthread_t th[NT];
        for (int i = 0; i < NT; i++) {
            args[i] = (mt_arg){pdf, pdf_len, expect, i, shared, shared ? shared_doc : NULL, 0};
            CHECK(pthread_create(&th[i], NULL, mt_thread, &args[i]) == 0, "pthread_create %d failed", i);
        }
        for (int i = 0; i < NT; i++) pthread_join(th[i], NULL);
        int fails = 0;
        for (int i = 0; i < NT; i++) fails += args[i].fail;
        CHECK(fails == 0, "%d concurrent render mismatch(es) with %s document", fails, shared ? "a shared" : "per-thread");
        if (shared_doc) bp_close(shared_doc);
    }
}

/* ------------------------------------------------------------------------- */
/* Pool semantics: nesting, busy pool, teardown                             */
/* ------------------------------------------------------------------------- */

typedef struct {
    int *counter;
    pthread_mutex_t *mu;
    int nest_inline_ok;
    int fail;
} nested_arg;

static void *nested_inner(void *p) {
    nested_arg *a = (nested_arg *)p;
    pthread_mutex_lock(a->mu);
    (*a->counter)++;
    pthread_mutex_unlock(a->mu);
    return NULL;
}

static void *nested_outer(void *p) {
    nested_arg *a = (nested_arg *)p;
    void *args[4];
    for (int i = 0; i < 4; i++) args[i] = a;
    /* A batch started from inside a pool task must run inline on this
     * thread: if it waited for the pool it would wait on itself. */
    int used = bp_pool_run(4, nested_inner, args);
    if (used != 0) a->fail++;
    return NULL;
}

static void test_pool_nested(void) {
    int counter = 0;
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    nested_arg a = {&counter, &mu, 0, 0};
    void *args[8];
    for (int i = 0; i < 8; i++) args[i] = &a;
    (void)bp_pool_run(8, nested_outer, args);
    CHECK(a.fail == 0, "nested batch on a pool worker did not run inline");
    CHECK(counter == 8 * 4, "nested batches ran %d inner tasks, expected 32", counter);
    /* Re-entrant batch from the dispatching thread itself. */
    int used = bp_pool_run(4, nested_inner, args);
    (void)used;
    CHECK(counter == 8 * 4 + 4, "batch after nesting ran %d inner tasks in total, expected 36", counter);
}

/* Slow task that keeps one batch in flight while another thread arrives. */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int entered;
    int release;
    int count;
    int fail;
} slow_state;

static void *slow_task(void *p) {
    slow_state *s = (slow_state *)p;
    pthread_mutex_lock(&s->mu);
    s->count++;
    s->entered++;
    pthread_cond_broadcast(&s->cv);
    while (!s->release) pthread_cond_wait(&s->cv, &s->mu);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

static void *inline_task(void *p) {
    slow_state *s = (slow_state *)p;
    pthread_mutex_lock(&s->mu);
    s->count++;
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

static void *busy_thread(void *p) {
    slow_state *s = (slow_state *)p;
    void *args[4];
    for (int i = 0; i < 4; i++) args[i] = s;
    (void)bp_pool_run(4, inline_task, args);
    return NULL;
}

static void *holder_thread(void *p) {
    slow_state *s = (slow_state *)p;
    void *args[8];
    for (int i = 0; i < 8; i++) args[i] = s;
    (void)bp_pool_run(8, slow_task, args);
    return NULL;
}

static void test_pool_busy_runs_inline(void) {
    slow_state s;
    memset(&s, 0, sizeof s);
    pthread_mutex_init(&s.mu, NULL);
    pthread_cond_init(&s.cv, NULL);
    pthread_t holder;
    CHECK(pthread_create(&holder, NULL, holder_thread, &s) == 0, "pthread_create holder failed");
    pthread_mutex_lock(&s.mu);
    while (s.entered == 0) pthread_cond_wait(&s.cv, &s.mu);
    pthread_mutex_unlock(&s.mu);
    /* The holder's batch is in flight (or the pool ran it inline on a
     * one-CPU machine, in which case the holder has already finished and
     * the late caller simply finds the pool free).  Either way the late
     * caller must run all 4 of its tasks without blocking on the holder. */
    pthread_t late;
    CHECK(pthread_create(&late, NULL, busy_thread, &s) == 0, "pthread_create late failed");
    pthread_join(late, NULL);
    pthread_mutex_lock(&s.mu);
    s.release = 1;
    pthread_cond_broadcast(&s.cv);
    pthread_mutex_unlock(&s.mu);
    pthread_join(holder, NULL);
    CHECK(s.count == 8 + 4, "busy-pool test ran %d tasks in total, expected 12", s.count);
}

#if !defined(_WIN32)
/* Thread count of this process, or -1 when /proc is not available. */
static int thread_count(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    int n = -1;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "Threads:", 8) == 0) {
            n = atoi(line + 8);
            break;
        }
    }
    fclose(f);
    return n;
}
#endif

static void test_repeat_open_render_close(const uint8_t *pdf, size_t pdf_len) {
    const int w = 128, h = 96;
    uint64_t expect[N_PAGES];
    for (int p = 0; p < N_PAGES; p++)
        CHECK(render_hash(pdf, pdf_len, p, w, h, 1, &expect[p]) == 0, "serial page %d failed", p);
    int before = -1;
#if !defined(_WIN32)
    before = thread_count();
#endif
    for (int it = 0; it < 10; it++) {
        char err[256] = {0};
        bp_doc *doc = bp_open_memory(pdf, pdf_len, err, sizeof err);
        CHECK(doc != NULL, "iteration %d: bp_open_memory failed: %s", it, err);
        if (!doc) return;
        uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
        if (!rgba) { bp_close(doc); FAILF("out of memory"); return; }
        for (int p = 0; p < N_PAGES; p++) {
            bp_render_opts o;
            memset(&o, 0, sizeof o);
            o.num_threads = 0;
            o.bg_rgba = 0xFFFFFFFFu;
            memset(rgba, 0xA5, (size_t)w * (size_t)h * 4u);
            int rc = bp_render_page(doc, p, w, h, &o, rgba);
            CHECK(rc == 0 && fnv1a(rgba, (size_t)w * (size_t)h * 4u) == expect[p],
                  "iteration %d page %d: rc=%d or hash differs from serial", it, p, rc);
        }
        free(rgba);
        bp_close(doc);
    }
#if !defined(_WIN32)
    int after = thread_count();
    if (before > 0 && after > 0) {
        CHECK(after <= before, "repeated open/render/close grew the thread count from %d to %d", before, after);
    }
#endif
}

#if !defined(_WIN32)
static void test_fork_after_pool_warm(const uint8_t *pdf, size_t pdf_len) {
    const int w = 128, h = 96;
    uint64_t expect[N_PAGES];
    for (int p = 0; p < N_PAGES; p++)
        CHECK(render_hash(pdf, pdf_len, p, w, h, 1, &expect[p]) == 0, "serial page %d failed", p);
    /* Warm the pool with parallel renders before forking. */
    uint64_t warm = 0;
    CHECK(render_hash(pdf, pdf_len, 1, w, h, 8, &warm) == 0 && warm == expect[1], "warm-up render failed");
    int fds[2];
    CHECK(pipe(fds) == 0, "pipe failed");
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        /* Only the forking thread survives here; none of the parent's pool
         * workers do.  Rendering in the child must rebuild the pool instead
         * of waiting on threads that no longer exist. */
        uint64_t h0 = 0, h1 = 0;
        int ok = render_hash(pdf, pdf_len, 1, w, h, 8, &h0) == 0 && h0 == expect[1] &&
                 render_hash(pdf, pdf_len, 2, w, h, 8, &h1) == 0 && h1 == expect[2];
        char buf[8];
        int n = snprintf(buf, sizeof buf, "%s", ok ? "OK" : "BAD");
        ssize_t wr = write(fds[1], buf, (size_t)n);
        (void)wr;
        _exit(ok ? 0 : 20);
    }
    close(fds[1]);
    char buf[8] = {0};
    ssize_t got = read(fds[0], buf, sizeof buf - 1);
    close(fds[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(pid > 0, "fork failed");
    CHECK(got == 2 && strcmp(buf, "OK") == 0, "child after fork reported '%s' (%zd bytes)", buf, got);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child after fork exited abnormally: status %d", st);
    /* The parent's pool must still work. */
    uint64_t after = 0;
    CHECK(render_hash(pdf, pdf_len, 3, w, h, 8, &after) == 0 && after == expect[3], "parent render after fork failed");
}

#if defined(RP_HAVE_DLCLOSE)
/* True when path begins with a shared-object magic (ELF or Mach-O).  The
 * matrix exports KRET_PDF_LIB in every configuration, and in its static ones
 * it names the engine archive ("!<arch>\n"), which dlopen cannot load. */
static int rp_is_shared_object(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char h[4] = {0};
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    if (n < 4) return 0;
    if (h[0] == 0x7Fu && h[1] == 'E' && h[2] == 'L' && h[3] == 'F') return 1;
    if ((h[0] == 0xCEu && h[1] == 0xFAu && h[2] == 0xEDu && h[3] == 0xFEu) ||
        (h[0] == 0xFEu && h[1] == 0xEDu && h[2] == 0xFAu && h[3] == 0xCEu) ||
        (h[0] == 0xCFu && h[1] == 0xFAu && h[2] == 0xEDu && h[3] == 0xFEu) ||
        (h[0] == 0xFEu && h[1] == 0xEDu && h[2] == 0xFAu && h[3] == 0xCFu)) return 1;
    return 0;
}

/* dlopen/dlclose of the shared library (KRET_PDF_LIB): the library
 * destructor must join the pool workers before the code is unmapped. */
static void test_dlclose(const uint8_t *pdf, size_t pdf_len) {
    const char *lib = getenv("KRET_PDF_LIB");
    if (!lib || !*lib) return;
    if (!rp_is_shared_object(lib)) return;
    /* A page large enough that the renderer hands fills and composites to
     * its pool: a shared library whose workers are not joined on unload is
     * caught by the thread count below. */
    const int w = 1024, h = 768;
    uint64_t expect[N_CONTENT];
    for (int p = 0; p < N_CONTENT; p++)
        CHECK(render_hash(pdf, pdf_len, p, w, h, 1, &expect[p]) == 0, "serial page %d failed", p);
    /* Warm the statically linked pool so its (persistent) workers are part of
     * the steady-state thread count. */
    uint64_t warm = 0;
    CHECK(render_hash(pdf, pdf_len, 1, w, h, 8, &warm) == 0 && warm == expect[1], "warm-up render failed");
    typedef bp_doc *(*open_fn)(const uint8_t *, size_t, char *, size_t);
    typedef int (*render_fn)(bp_doc *, int, int, int, const bp_render_opts *, uint8_t *);
    typedef void (*close_fn)(bp_doc *);
    for (int cycle = 0; cycle < 4; cycle++) {
        int before = thread_count();
        void *libh = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
        CHECK(libh != NULL, "cycle %d: dlopen(%s) failed: %s", cycle, lib, dlerror());
        if (!libh) return;
        open_fn f_open = (open_fn)(uintptr_t)dlsym(libh, "bp_open_memory");
        render_fn f_render = (render_fn)(uintptr_t)dlsym(libh, "bp_render_page");
        close_fn f_close = (close_fn)(uintptr_t)dlsym(libh, "bp_close");
        CHECK(f_open && f_render && f_close, "cycle %d: missing public symbols in %s", cycle, lib);
        if (!f_open || !f_render || !f_close) { dlclose(libh); return; }
        char err[256] = {0};
        bp_doc *doc = f_open(pdf, pdf_len, err, sizeof err);
        CHECK(doc != NULL, "cycle %d: bp_open_memory in shared library failed: %s", cycle, err);
        if (doc) {
            uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
            if (!rgba) { FAILF("out of memory"); f_close(doc); dlclose(libh); return; }
            for (int p = 0; p < N_CONTENT; p++) {
                bp_render_opts o;
                memset(&o, 0, sizeof o);
                o.num_threads = 8;
                o.bg_rgba = 0xFFFFFFFFu;
                memset(rgba, 0xA5, (size_t)w * (size_t)h * 4u);
                int rc = f_render(doc, p, w, h, &o, rgba);
                CHECK(rc == 0 && fnv1a(rgba, (size_t)w * (size_t)h * 4u) == expect[p],
                      "cycle %d page %d: shared library render rc=%d or hash differs from serial", cycle, p, rc);
            }
            free(rgba);
            f_close(doc);
        }
        CHECK(dlclose(libh) == 0, "cycle %d: dlclose failed: %s", cycle, dlerror() ? dlerror() : "unknown");
        int after = thread_count();
        if (before > 0 && after > 0) {
            CHECK(after == before, "cycle %d: dlclose left %d threads behind (before %d, after %d)", cycle,
                  after - before, before, after);
        }
    }
}
#endif /* RP_HAVE_DLCLOSE */

#endif /* !_WIN32 */

int main(void) {
    uint8_t *pdf = (uint8_t *)malloc(256u * 1024u);
    if (!pdf) {
        fprintf(stderr, "FAIL: out of memory\n");
        return 1;
    }
    size_t pdf_len = build_pdf(pdf, 256u * 1024u);
    if (pdf_len == 0) {
        fprintf(stderr, "FAIL: could not build the test PDF\n");
        free(pdf);
        return 1;
    }
    test_thread_counts_match_serial(pdf, pdf_len);
    test_stroke_reach_past_page_edge(pdf, pdf_len);
    test_concurrent_threads(pdf, pdf_len);
    test_pool_nested();
    test_pool_busy_runs_inline();
    test_repeat_open_render_close(pdf, pdf_len);
#if !defined(_WIN32)
    test_fork_after_pool_warm(pdf, pdf_len);
#if defined(RP_HAVE_DLCLOSE)
    test_dlclose(pdf, pdf_len);
#endif
#endif
    free(pdf);
    if (g_fail) {
        fprintf(stderr, "renderpool: %d failure(s), %zu checks\n", g_fail, g_checks);
        return 1;
    }
    printf("renderpool: all %zu checks passed\n", g_checks);
    return 0;
}
