/* SPDX-License-Identifier: AGPL-3.0-only */
/* Tests and microbenchmark for src/bp_prefetch.c.
 *
 * Prefetch is exercised through a real bp_pagecache slot with a synthetic,
 * deterministic render callback wrapped exactly like bp_render_page(): the
 * callback goes through bp_pagecache_render(), so "prefetch made navigation
 * cheap" is checked as a foreground render that no longer calls the
 * synthetic renderer and whose pixels match the expected pattern.
 *
 * Build and run from the top of the tree (no engine archive needed; the
 * page cache is compiled standalone so its bp_render_page() wrapper, which
 * needs bp_render_page_uncached from the engine, is omitted):
 *   cc -std=c11 -O2 -Wall -Wextra -DBP_PAGECACHE_STANDALONE -Iinclude -Isrc \
 *      tests/prefetch.c src/bp_prefetch.c src/bp_pagecache.c -lpthread -lm \
 *      -o build/prefetch_test
 *   build/prefetch_test
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../src/bp_pagecache.h"
#include "../src/bp_prefetch.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define KIB ((size_t)1024u)
#define MIB ((size_t)1024u * 1024u)

#define T_W 64
#define T_H 48
#define T_BYTES ((size_t)T_W * (size_t)T_H * 4u)
#define LOG_CAP 4096

#define CHECK(cond)                                                                              \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
            exit(1);                                                                             \
        }                                                                                        \
    } while (0)

/* ==================== Deterministic Synthetic Pixels ==================== */

static uint64_t mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static uint64_t fnv_bytes(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t fnv_u64(uint64_t h, uint64_t v) {
    uint8_t b[8];
    memcpy(b, &v, sizeof(b));
    return fnv_bytes(h, b, sizeof(b));
}

static uint64_t fnv_double(uint64_t h, double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    return fnv_u64(h, bits);
}

/* Hashes every visual option the page cache key cares about, including the
 * font_dir bytes, so an option-copy bug or a key alias changes the pixels the
 * test expects and is caught by the hit/pixel checks.  num_threads does not
 * change output and is excluded, as in the page cache key. */
static uint64_t pattern_seed(int page_idx, int wpx, int hpx,
                             const bp_render_opts *opts) {
    uint64_t h = 14695981039346656037ULL;
    h = fnv_u64(h, (uint64_t)(int64_t)page_idx);
    h = fnv_u64(h, (uint64_t)(int64_t)wpx);
    h = fnv_u64(h, (uint64_t)(int64_t)hpx);
    uint32_t bg = (opts && opts->bg_rgba != 0) ? opts->bg_rgba : 0xFFFFFFFFu;
    h = fnv_u64(h, (uint64_t)bg);

    int use_vp = 0;
    double vx0 = 0.0, vy0 = 0.0, vx1 = 1.0, vy1 = 1.0;
    if (opts && opts->use_viewport && opts->vx1 > opts->vx0 && opts->vy1 > opts->vy0) {
        double a = opts->vx0 == 0.0 ? 0.0 : opts->vx0;
        double b = opts->vy0 == 0.0 ? 0.0 : opts->vy0;
        double c = opts->vx1 == 0.0 ? 0.0 : opts->vx1;
        double d = opts->vy1 == 0.0 ? 0.0 : opts->vy1;
        if (!(a == 0.0 && b == 0.0 && c == 1.0 && d == 1.0)) {
            use_vp = 1;
            vx0 = a;
            vy0 = b;
            vx1 = c;
            vy1 = d;
        }
    }
    h = fnv_u64(h, (uint64_t)use_vp);
    h = fnv_double(h, vx0);
    h = fnv_double(h, vy0);
    h = fnv_double(h, vx1);
    h = fnv_double(h, vy1);

    if (opts && opts->font_dir && opts->font_dir[0]) {
        h = fnv_u64(h, 1u);
        h = fnv_bytes(h, opts->font_dir, strlen(opts->font_dir));
    } else {
        h = fnv_u64(h, 0u);
    }
    return mix64(h);
}

static void fill_pattern(uint8_t *out, int page_idx, int wpx, int hpx,
                         const bp_render_opts *opts) {
    size_t n = (size_t)wpx * (size_t)hpx * 4u;
    uint64_t s = pattern_seed(page_idx, wpx, hpx, opts);
    size_t i = 0;
    while (i < n) {
        s = mix64(s ^ (uint64_t)i);
        size_t chunk = n - i < sizeof(s) ? n - i : sizeof(s);
        memcpy(out + i, &s, chunk);
        i += chunk;
    }
}

static bool output_matches(const uint8_t *got, int page_idx, int wpx, int hpx,
                           const bp_render_opts *opts) {
    size_t n = (size_t)wpx * (size_t)hpx * 4u;
    uint64_t s = pattern_seed(page_idx, wpx, hpx, opts);
    size_t i = 0;
    while (i < n) {
        s = mix64(s ^ (uint64_t)i);
        size_t chunk = n - i < sizeof(s) ? n - i : sizeof(s);
        if (memcmp(got + i, &s, chunk) != 0) return false;
        i += chunk;
    }
    return true;
}

/* ==================== Synthetic Renderer State ==================== */

typedef struct RenderCtx {
    atomic_int calls;        /* synthetic renderer invocations */
    atomic_int in_flight;    /* callbacks currently running */
    atomic_int max_in_flight;
    atomic_int fail_next;    /* fail this many upcoming invocations with -7 */
    atomic_int log_enabled;
    pthread_mutex_t log_mu;
    int log[LOG_CAP];        /* page index of each synthetic invocation */
    int log_len;

    /* One-shot gate: the callback for block_page signals entry and waits for
     * release.  Used to hold a step inside its render callback while another
     * thread cancels, trims, replaces, checks BUSY or destroys. */
    pthread_mutex_t block_mu;
    pthread_cond_t block_cv;
    int block_page;
    bool block_armed;
    bool block_entered;
    bool block_release;
} RenderCtx;

static void ctx_init(RenderCtx *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    atomic_init(&ctx->calls, 0);
    atomic_init(&ctx->in_flight, 0);
    atomic_init(&ctx->max_in_flight, 0);
    atomic_init(&ctx->fail_next, 0);
    atomic_init(&ctx->log_enabled, 1);
    CHECK(pthread_mutex_init(&ctx->log_mu, NULL) == 0);
    CHECK(pthread_mutex_init(&ctx->block_mu, NULL) == 0);
    CHECK(pthread_cond_init(&ctx->block_cv, NULL) == 0);
    ctx->block_page = -1;
}

static void ctx_destroy(RenderCtx *ctx) {
    pthread_cond_destroy(&ctx->block_cv);
    pthread_mutex_destroy(&ctx->block_mu);
    pthread_mutex_destroy(&ctx->log_mu);
}

static int ctx_calls(const RenderCtx *ctx) {
    return atomic_load((atomic_int *)&ctx->calls);
}

static void ctx_log_clear(RenderCtx *ctx) {
    pthread_mutex_lock(&ctx->log_mu);
    ctx->log_len = 0;
    pthread_mutex_unlock(&ctx->log_mu);
}

static int ctx_log_get(RenderCtx *ctx, int *out, int cap) {
    pthread_mutex_lock(&ctx->log_mu);
    int n = ctx->log_len < cap ? ctx->log_len : cap;
    memcpy(out, ctx->log, (size_t)n * sizeof(out[0]));
    pthread_mutex_unlock(&ctx->log_mu);
    return n;
}

static void expect_log(RenderCtx *ctx, const int *exp, int n, const char *what) {
    int got[LOG_CAP];
    int ngot = ctx_log_get(ctx, got, LOG_CAP);
    bool ok = ngot == n && (n == 0 || memcmp(got, exp, (size_t)n * sizeof(exp[0])) == 0);
    if (!ok) {
        fprintf(stderr, "FAIL: render log mismatch (%s): got [", what);
        for (int i = 0; i < ngot; i++) fprintf(stderr, "%s%d", i ? "," : "", got[i]);
        fprintf(stderr, "], expected [");
        for (int i = 0; i < n; i++) fprintf(stderr, "%s%d", i ? "," : "", exp[i]);
        fprintf(stderr, "]\n");
        exit(1);
    }
}

static void ctx_arm_block(RenderCtx *ctx, int page) {
    pthread_mutex_lock(&ctx->block_mu);
    ctx->block_page = page;
    ctx->block_armed = true;
    ctx->block_entered = false;
    ctx->block_release = false;
    pthread_mutex_unlock(&ctx->block_mu);
}

static void ctx_wait_block(RenderCtx *ctx) {
    pthread_mutex_lock(&ctx->block_mu);
    while (!ctx->block_entered) pthread_cond_wait(&ctx->block_cv, &ctx->block_mu);
    pthread_mutex_unlock(&ctx->block_mu);
}

static void ctx_release_block(RenderCtx *ctx) {
    pthread_mutex_lock(&ctx->block_mu);
    ctx->block_release = true;
    pthread_cond_broadcast(&ctx->block_cv);
    pthread_mutex_unlock(&ctx->block_mu);
}

static int synthetic_render(void *vctx, int page_idx, int wpx, int hpx,
                            const bp_render_opts *opts, uint8_t *rgba_out) {
    RenderCtx *ctx = (RenderCtx *)vctx;
    atomic_fetch_add(&ctx->calls, 1);
    int cur = atomic_fetch_add(&ctx->in_flight, 1) + 1;
    int prev = atomic_load(&ctx->max_in_flight);
    while (cur > prev &&
           !atomic_compare_exchange_weak(&ctx->max_in_flight, &prev, cur)) {
    }

    if (atomic_load(&ctx->log_enabled)) {
        pthread_mutex_lock(&ctx->log_mu);
        if (ctx->log_len < LOG_CAP) ctx->log[ctx->log_len++] = page_idx;
        pthread_mutex_unlock(&ctx->log_mu);
    }

    pthread_mutex_lock(&ctx->block_mu);
    if (ctx->block_armed && page_idx == ctx->block_page) {
        ctx->block_entered = true;
        pthread_cond_broadcast(&ctx->block_cv);
        while (!ctx->block_release) pthread_cond_wait(&ctx->block_cv, &ctx->block_mu);
        ctx->block_armed = false;
    }
    pthread_mutex_unlock(&ctx->block_mu);

    int rc = 0;
    if (atomic_load(&ctx->fail_next) > 0) {
        atomic_fetch_sub(&ctx->fail_next, 1);
        rc = -7;
    } else if (!rgba_out || wpx <= 0 || hpx <= 0) {
        rc = -1;
    } else {
        fill_pattern(rgba_out, page_idx, wpx, hpx, opts);
    }
    atomic_fetch_sub(&ctx->in_flight, 1);
    return rc;
}

/* Mirrors the engine wiring: one page-cache slot per document, a budget, and
 * bp_pagecache_render() as the render callback that bp_render_page() uses. */
typedef struct TestDoc {
    RenderCtx rc;
    bp_pagecache *slot;
    size_t budget;
} TestDoc;

static void doc_init(TestDoc *d, size_t budget) {
    ctx_init(&d->rc);
    d->slot = NULL;
    d->budget = budget;
}

static void doc_destroy(TestDoc *d) {
    bp_pagecache_destroy(d->slot);
    d->slot = NULL;
    ctx_destroy(&d->rc);
}

static int doc_render(void *vctx, int page_idx, int wpx, int hpx,
                      const bp_render_opts *opts, uint8_t *rgba_out) {
    TestDoc *d = (TestDoc *)vctx;
    return bp_pagecache_render(&d->slot, page_idx, wpx, hpx, opts, rgba_out,
                               d->budget, synthetic_render, &d->rc);
}

static void expect_pixels(const uint8_t *buf, int page_idx, int wpx, int hpx,
                          const bp_render_opts *opts, const char *what) {
    if (!output_matches(buf, page_idx, wpx, hpx, opts)) {
        fprintf(stderr, "FAIL: pixel mismatch (%s), page=%d %dx%d\n", what, page_idx, wpx, hpx);
        exit(1);
    }
}

static void expect_stats(bp_prefetch *pf, size_t scheduled, size_t completed,
                         size_t pending, size_t passes, size_t failed,
                         size_t cancelled, const char *what) {
    bp_prefetch_stats s;
    bp_prefetch_get_stats(pf, &s);
    if (s.scheduled != scheduled || s.completed != completed || s.pending != pending ||
        s.passes != passes || s.failed != failed || s.cancelled != cancelled) {
        fprintf(stderr,
                "FAIL: stats mismatch (%s): sched=%zu comp=%zu pend=%zu pass=%zu "
                "fail=%zu canc=%zu, expected %zu %zu %zu %zu %zu %zu\n",
                what, s.scheduled, s.completed, s.pending, s.passes, s.failed,
                s.cancelled, scheduled, completed, pending, passes, failed, cancelled);
        exit(1);
    }
}

/* Drive a fresh two-target queue to completion and check the status ladder. */
static void run_to_done(bp_prefetch *pf, int expected_targets, const char *what) {
    int total = expected_targets * 2;
    CHECK(total >= 2);
    for (int i = 0; i < total; i++) {
        bp_prefetch_status st = bp_prefetch_step(pf);
        bp_prefetch_status want = (i == total - 1) ? BP_PREFETCH_DONE : BP_PREFETCH_PROGRESS;
        if (st != want) {
            fprintf(stderr, "FAIL: status mismatch (%s) step %d: got %d want %d\n",
                    what, i, (int)st, (int)want);
            exit(1);
        }
    }
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);
}

/* ==================== Null, Policy, Bounds ==================== */

static void test_null_and_policy(void) {
    CHECK(bp_prefetch_create(64u * MIB, NULL, NULL) == NULL);
    bp_prefetch_stats zero;
    memset(&zero, 0xCC, sizeof(zero));
    bp_prefetch_get_stats(NULL, &zero);
    CHECK(zero.budget_bytes == 0 && zero.scheduled == 0 && zero.completed == 0 &&
          zero.pending == 0 && zero.passes == 0 && zero.failed == 0 && zero.cancelled == 0);
    bp_prefetch_get_stats(NULL, NULL);
    bp_prefetch_destroy(NULL);
    bp_prefetch_cancel(NULL);
    bp_prefetch_trim(NULL);
    CHECK(bp_prefetch_step(NULL) == BP_PREFETCH_INVALID);
    CHECK(bp_prefetch_note_manual_nav(NULL, 0, 10, T_W, T_H, NULL, 1) == 0);

    TestDoc doc;
    doc_init(&doc, 64u * MIB);

    /* Zero budget: every request is rejected before any work or allocation. */
    bp_prefetch *pf = bp_prefetch_create(0, doc_render, &doc);
    CHECK(pf != NULL);
    bp_prefetch_stats s;
    bp_prefetch_get_stats(pf, &s);
    CHECK(s.budget_bytes == 0 && s.pending == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, T_W, T_H, NULL, 1) == 0);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);
    expect_stats(pf, 0, 0, 0, 0, 0, 0, "zero budget");
    CHECK(ctx_calls(&doc.rc) == 0 && doc.slot == NULL);
    bp_prefetch_destroy(pf);

    /* 64 MiB budget: the cache's largest retainable image is 32 MiB, i.e.
     * 8,388,608 pixels (8192 x 1024 RGBA).  That exact size is eligible; one
     * column more is not.  Only scheduling is exercised: the request is
     * canceled before any step, so no 32 MiB buffers are allocated. */
    pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, 8192, 1024, NULL, 1) == 1);
    expect_stats(pf, 1, 0, 1, 0, 0, 0, "exact max entry");
    bp_prefetch_cancel(pf);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);
    CHECK(ctx_calls(&doc.rc) == 0 && doc.slot == NULL);

    /* Ineligible geometry, invalid pages and single-page documents queue
     * nothing and never reach the cache or callback. */
    CHECK(bp_prefetch_note_manual_nav(pf, 1, 3, 8193, 1024, NULL, 1) == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, 8192, 8192, NULL, 1) == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, 16384, 8192, NULL, 1) == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, 0, T_H, NULL, 1) == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, T_W, -1, NULL, 1) == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, -1, 3, T_W, T_H, NULL, 1) == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, 3, 3, T_W, T_H, NULL, 1) == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 0, T_W, T_H, NULL, 1) == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 1, T_W, T_H, NULL, 1) == 0);
    CHECK(bp_prefetch_note_manual_nav(pf, 0, -4, T_W, T_H, NULL, 1) == 0);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);
    expect_stats(pf, 1, 0, 0, 0, 0, 0, "ineligible requests");
    CHECK(ctx_calls(&doc.rc) == 0 && doc.slot == NULL);
    bp_prefetch_destroy(pf);

    doc_destroy(&doc);
}

/* ==================== Adjacent Order and Statuses ==================== */

typedef struct OrderCase {
    int page;
    int count;
    int dir;
    int targets;
    int lead;
    int trail;
} OrderCase;

static void test_order_cases(void) {
    static const OrderCase cases[] = {
        {5, 10, 1, 2, 6, 4},   /* forward: next first */
        {5, 10, -1, 2, 4, 6},  /* backward: previous first */
        {5, 10, 0, 2, 6, 4},   /* unknown direction defaults forward */
        {4, 10, -7, 2, 3, 5},  /* any negative direction is backward */
        {4, 10, 99, 2, 5, 3},  /* any positive direction is forward */
        {0, 10, 1, 1, 1, -1},  /* first page: only next */
        {0, 10, -1, 1, 1, -1}, /* first page backward: only next */
        {9, 10, 1, 1, 8, -1},  /* last page: only previous */
        {9, 10, -1, 1, 8, -1},
        {1, 3, 1, 2, 2, 0},
        {0, 2, 1, 1, 1, -1},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const OrderCase *oc = &cases[c];
        TestDoc doc;
        doc_init(&doc, 64u * MIB);
        bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
        CHECK(pf != NULL);
        ctx_log_clear(&doc.rc);

        CHECK(bp_prefetch_note_manual_nav(pf, oc->page, oc->count, T_W, T_H, NULL,
                                          oc->dir) == oc->targets);
        int exp[4];
        int nexp = 0;
        if (oc->targets >= 1) {
            exp[nexp++] = oc->lead;
            exp[nexp++] = oc->lead;
        }
        if (oc->targets >= 2) {
            exp[nexp++] = oc->trail;
            exp[nexp++] = oc->trail;
        }
        int steps = oc->targets * 2;
        for (int i = 0; i < steps; i++) {
            bp_prefetch_status st = bp_prefetch_step(pf);
            bp_prefetch_status want = (i == steps - 1) ? BP_PREFETCH_DONE : BP_PREFETCH_PROGRESS;
            CHECK(st == want);
        }
        CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);
        expect_log(&doc.rc, exp, nexp, "adjacent order");
        CHECK(ctx_calls(&doc.rc) == steps);
        expect_stats(pf, (size_t)oc->targets, (size_t)oc->targets, 0,
                     (size_t)steps, 0, 0, "order case");
        CHECK(atomic_load(&doc.rc.max_in_flight) <= 1);
        bp_prefetch_destroy(pf);
        doc_destroy(&doc);
    }
}

/* ==================== Warm Cache Drives a Foreground Hit ==================== */

static void test_warm_navigation_hit(void) {
    TestDoc doc;
    doc_init(&doc, 64u * MIB);
    bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    uint8_t *out = (uint8_t *)malloc(T_BYTES);
    uint8_t *out2 = (uint8_t *)malloc(T_BYTES);
    CHECK(out != NULL && out2 != NULL);
    bp_render_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.bg_rgba = 0xFFFFFFFFu;

    /* Foreground render of current page 5: first occurrence is only observed
     * by the lazy page cache, so no pixels are retained yet. */
    ctx_log_clear(&doc.rc);
    CHECK(doc_render(&doc, 5, T_W, T_H, &opts, out) == 0);
    CHECK(ctx_calls(&doc.rc) == 1);
    bp_pagecache_stats ps;
    bp_pagecache_get_stats(doc.slot, &ps);
    CHECK(ps.entries == 0 && ps.stores == 0);

    CHECK(bp_prefetch_note_manual_nav(pf, 5, 10, T_W, T_H, &opts, 1) == 2);
    ctx_log_clear(&doc.rc);
    run_to_done(pf, 2, "warm forward");
    const int exp1[] = {6, 6, 4, 4};
    expect_log(&doc.rc, exp1, 4, "warm forward passes");
    CHECK(ctx_calls(&doc.rc) == 5); /* one foreground + four prefetch renders */

    /* The two passes per target were observe + retain: navigation is a hit. */
    bp_pagecache_get_stats(doc.slot, &ps);
    size_t hits_before = ps.hits;
    memset(out, 0xA5, T_BYTES);
    CHECK(doc_render(&doc, 6, T_W, T_H, &opts, out) == 0);
    CHECK(ctx_calls(&doc.rc) == 5); /* no synthetic render: cache hit */
    expect_pixels(out, 6, T_W, T_H, &opts, "foreground page 6 after prefetch");
    memset(out, 0xA5, T_BYTES);
    CHECK(doc_render(&doc, 4, T_W, T_H, &opts, out) == 0);
    CHECK(ctx_calls(&doc.rc) == 5);
    expect_pixels(out, 4, T_W, T_H, &opts, "foreground page 4 after prefetch");
    bp_pagecache_get_stats(doc.slot, &ps);
    CHECK(ps.hits == hits_before + 2);
    CHECK(ps.entries == 2);

    /* Current page 5 was not prefetched: it was only ever observed once, so
     * the next foreground render still has to call the renderer (and store). */
    CHECK(doc_render(&doc, 5, T_W, T_H, &opts, out) == 0);
    CHECK(ctx_calls(&doc.rc) == 6);
    expect_pixels(out, 5, T_W, T_H, &opts, "current page untouched");
    bp_pagecache_get_stats(doc.slot, &ps);
    CHECK(ps.entries == 3);
    expect_stats(pf, 2, 2, 0, 4, 0, 0, "after warm forward");

    /* Now the user manually moves to page 6 (forward).  Adjacent targets are
     * 7 and 5.  Page 5 had one prior observation, so its first prefetch pass
     * retains it and its second pass is a cache hit (no synthetic call). */
    CHECK(bp_prefetch_note_manual_nav(pf, 6, 10, T_W, T_H, &opts, 1) == 2);
    ctx_log_clear(&doc.rc);
    run_to_done(pf, 2, "warm from 6");
    const int exp2[] = {7, 7};
    expect_log(&doc.rc, exp2, 2, "warm from 6 passes");
    CHECK(ctx_calls(&doc.rc) == 8);
    memset(out, 0xA5, T_BYTES);
    CHECK(doc_render(&doc, 7, T_W, T_H, &opts, out) == 0);
    expect_pixels(out, 7, T_W, T_H, &opts, "foreground page 7 after prefetch");
    memset(out2, 0xA5, T_BYTES);
    CHECK(doc_render(&doc, 5, T_W, T_H, &opts, out2) == 0);
    CHECK(ctx_calls(&doc.rc) == 8); /* page 5 now also a hit */
    expect_pixels(out2, 5, T_W, T_H, &opts, "foreground page 5 after prefetch");
    expect_stats(pf, 4, 4, 0, 8, 0, 0, "after warm from 6");

    /* Re-requesting already-warm neighbours costs passes but no synthetic
     * render; the queue still completes normally. */
    CHECK(bp_prefetch_note_manual_nav(pf, 5, 10, T_W, T_H, &opts, 0) == 2);
    ctx_log_clear(&doc.rc);
    run_to_done(pf, 2, "already warm");
    expect_log(&doc.rc, NULL, 0, "already warm no renders");
    CHECK(ctx_calls(&doc.rc) == 8);
    expect_stats(pf, 6, 6, 0, 12, 0, 0, "after already warm");

    free(out);
    free(out2);
    bp_prefetch_destroy(pf);
    doc_destroy(&doc);
}

/* ==================== Deep Options Copy and Key Isolation ==================== */

static void test_opts_copy_and_keys(void) {
    TestDoc doc;
    doc_init(&doc, 64u * MIB);
    bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    uint8_t *out = (uint8_t *)malloc(T_BYTES);
    CHECK(out != NULL);

    char fdir[64];
    strcpy(fdir, "/tmp/bp-prefetch-fonts-A");
    bp_render_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.num_threads = 3;
    opts.bg_rgba = 0x11223344u;
    opts.use_viewport = 1;
    opts.vx0 = 0.125;
    opts.vy0 = 0.25;
    opts.vx1 = 0.875;
    opts.vy1 = 0.75;
    opts.font_dir = fdir;
    bp_render_opts orig = opts;
    char orig_fdir[64];
    strcpy(orig_fdir, fdir);
    orig.font_dir = orig_fdir;

    /* Request queues page 1 with a copy of opts and the font_dir bytes. */
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, T_W, T_H, &opts, 1) == 1);
    /* Clobber the caller's stack state before any step runs. */
    strcpy(fdir, "/tmp/bp-prefetch-fonts-B");
    opts.bg_rgba = 0xFF00FF00u;
    opts.vx0 = 0.5;
    opts.vy0 = 0.0;
    opts.vx1 = 1.0;
    opts.vy1 = 1.0;
    opts.num_threads = 1;
    ctx_log_clear(&doc.rc);
    run_to_done(pf, 1, "opts copy");
    const int exp_pref[] = {1, 1};
    expect_log(&doc.rc, exp_pref, 2, "opts copy prefetch passes");
    CHECK(ctx_calls(&doc.rc) == 2);

    /* Foreground with the original options hits the prefetched entry. */
    memset(out, 0xA5, T_BYTES);
    CHECK(doc_render(&doc, 1, T_W, T_H, &orig, out) == 0);
    CHECK(ctx_calls(&doc.rc) == 2);
    expect_pixels(out, 1, T_W, T_H, &orig, "opts copy foreground hit");

    /* Different visual options (new font_dir and background/viewport) are a
     * distinct cache key: it must miss, render, and differ in pixels. */
    uint8_t *other = (uint8_t *)malloc(T_BYTES);
    CHECK(other != NULL);
    memset(other, 0xA5, T_BYTES);
    CHECK(doc_render(&doc, 1, T_W, T_H, &opts, other) == 0);
    CHECK(ctx_calls(&doc.rc) == 3);
    expect_pixels(other, 1, T_W, T_H, &opts, "mutated opts distinct key");
    CHECK(memcmp(out, other, T_BYTES) != 0);

    /* NULL and all-zero options are accepted and render the default key. */
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, T_W, T_H, NULL, 1) == 1);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_PROGRESS); /* page 1, observe */
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_DONE);     /* page 1, retain */
    memset(out, 0xA5, T_BYTES);
    CHECK(doc_render(&doc, 1, T_W, T_H, NULL, out) == 0);
    expect_pixels(out, 1, T_W, T_H, NULL, "NULL opts default key hit");
    CHECK(ctx_calls(&doc.rc) == 5); /* two passes for the unseen default key */

    /* Over-long font_dir: rejected instead of prefetching a different key.
     * The limit is BP_PREFETCH_FONT_DIR_MAX including the terminator. */
    char *long_path = (char *)malloc(BP_PREFETCH_FONT_DIR_MAX + 32u);
    CHECK(long_path != NULL);
    memset(long_path, 'a', BP_PREFETCH_FONT_DIR_MAX + 31u);
    long_path[BP_PREFETCH_FONT_DIR_MAX + 31u] = '\0';
    bp_render_opts lo = {0};
    lo.font_dir = long_path;
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, T_W, T_H, &lo, 1) == 0);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);
    memset(long_path, 'a', BP_PREFETCH_FONT_DIR_MAX - 1u);
    long_path[BP_PREFETCH_FONT_DIR_MAX - 1u] = '\0'; /* 1023 chars: fits */
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, T_W, T_H, &lo, 1) == 1);
    bp_prefetch_cancel(pf);
    long_path[BP_PREFETCH_FONT_DIR_MAX - 1u] = 'a';
    long_path[BP_PREFETCH_FONT_DIR_MAX] = '\0'; /* 1024 chars: rejected */
    CHECK(bp_prefetch_note_manual_nav(pf, 0, 3, T_W, T_H, &lo, 1) == 0);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);
    free(long_path);
    free(other);
    free(out);
    bp_prefetch_destroy(pf);
    doc_destroy(&doc);
}

/* ==================== Supersede, Cancel, Failure ==================== */

static void test_supersede_cancel_failure(void) {
    TestDoc doc;
    doc_init(&doc, 64u * MIB);
    bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    uint8_t *out = (uint8_t *)malloc(T_BYTES);
    CHECK(out != NULL);
    bp_render_opts opts;
    memset(&opts, 0, sizeof(opts));

    /* A new manual navigation replaces the queue between steps.  Page 4 had
     * one speculative pass; that observation alone must not warm it. */
    CHECK(bp_prefetch_note_manual_nav(pf, 3, 10, T_W, T_H, &opts, 1) == 2);
    ctx_log_clear(&doc.rc);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_PROGRESS); /* 4, pass 1 */
    const int one4[] = {4};
    expect_log(&doc.rc, one4, 1, "before supersede");

    CHECK(bp_prefetch_note_manual_nav(pf, 7, 10, T_W, T_H, &opts, 1) == 2);
    expect_stats(pf, 4, 0, 2, 1, 0, 0, "after supersede request");
    ctx_log_clear(&doc.rc);
    run_to_done(pf, 2, "replacement queue");
    const int exp_new[] = {8, 8, 6, 6};
    expect_log(&doc.rc, exp_new, 4, "replacement passes only");
    expect_stats(pf, 4, 2, 0, 5, 0, 0, "after replacement");
    CHECK(doc_render(&doc, 4, T_W, T_H, &opts, out) == 0);
    const int exp_stale[] = {8, 8, 6, 6, 4};
    expect_log(&doc.rc, exp_stale, 5, "superseded page 4 renders on foreground");
    CHECK(ctx_calls(&doc.rc) == 6);

    /* Cancel between steps drops the remaining target without touching it. */
    CHECK(bp_prefetch_note_manual_nav(pf, 3, 10, T_W, T_H, &opts, -1) == 2); /* 2, 4 */
    ctx_log_clear(&doc.rc);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_PROGRESS); /* 2, pass 1 */
    bp_prefetch_cancel(pf);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);
    expect_stats(pf, 6, 2, 0, 6, 0, 0, "after cancel");
    const int one2[] = {2};
    expect_log(&doc.rc, one2, 1, "cancel leaves one pass");
    CHECK(bp_prefetch_note_manual_nav(pf, 1, 10, T_W, T_H, &opts, 1) == 2); /* 2, 0 */
    ctx_log_clear(&doc.rc);
    run_to_done(pf, 2, "after cancel");
    /* Page 2 already had its observation, so prefetch retains it in one
     * synthetic render; page 0 is unseen and needs two. */
    const int exp_after_cancel[] = {2, 0, 0};
    expect_log(&doc.rc, exp_after_cancel, 3, "after cancel new queue");

    /* Renderer failure: the target is dropped, nothing is retained, and the
     * other neighbour still proceeds. */
    /* Use upper pages (15 -> 16, 14 and 12 -> 13, 11) that neither this
     * document nor the page cache has seen yet, so the injected callback
     * failure cannot be swallowed by an already-cached target. */
    CHECK(bp_prefetch_note_manual_nav(pf, 15, 20, T_W, T_H, &opts, 1) == 2); /* 16, 14 */
    ctx_log_clear(&doc.rc);
    atomic_store(&doc.rc.fail_next, 1);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_FAILED); /* 16, pass 1 fails */
    expect_stats(pf, 10, 4, 1, 11, 1, 0, "after first pass failure");
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_PROGRESS); /* 14 pass 1 observes */
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_DONE);     /* 14 pass 2 retains */
    expect_stats(pf, 10, 5, 0, 13, 1, 0, "after neighbour completes");
    const int exp_fail1[] = {16, 14, 14};
    expect_log(&doc.rc, exp_fail1, 3, "failure drops target 16");
    CHECK(doc_render(&doc, 16, T_W, T_H, &opts, out) == 0);
    const int exp_fail1_fg[] = {16, 14, 14, 16};
    expect_log(&doc.rc, exp_fail1_fg, 4, "failed target renders on foreground");

    /* Failure on the second pass: the first pass's observation must not be
     * enough to make the foreground render a cache hit. */
    CHECK(bp_prefetch_note_manual_nav(pf, 12, 20, T_W, T_H, &opts, 1) == 2); /* 13, 11 */
    ctx_log_clear(&doc.rc);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_PROGRESS); /* 13 pass 1 observes */
    atomic_store(&doc.rc.fail_next, 1);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_FAILED);  /* 13 pass 2 fails */
    expect_stats(pf, 12, 5, 1, 15, 2, 0, "after second pass failure");
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_PROGRESS); /* 11 pass 1 observes */
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_DONE);     /* 11 pass 2 retains */
    const int exp_fail2[] = {13, 13, 11, 11};
    expect_log(&doc.rc, exp_fail2, 4, "second pass failure drops target 13");
    CHECK(doc_render(&doc, 13, T_W, T_H, &opts, out) == 0);
    const int exp_fail2_fg[] = {13, 13, 11, 11, 13};
    expect_log(&doc.rc, exp_fail2_fg, 5, "second-pass failed target renders on foreground");
    expect_stats(pf, 12, 6, 0, 17, 2, 0, "final failure stats");

    free(out);
    bp_prefetch_destroy(pf);
    doc_destroy(&doc);
}

/* ==================== Lifecycle Synchronization vs In-Flight Step ==================== */

typedef struct StepThread {
    bp_prefetch *pf;
    int result;
} StepThread;

static void *step_thread_fn(void *arg) {
    StepThread *st = (StepThread *)arg;
    st->result = (int)bp_prefetch_step(st->pf);
    return NULL;
}

typedef struct DestroyThread {
    bp_prefetch *pf;
    atomic_int started;
    atomic_int returned;
} DestroyThread;

static void *destroy_thread_fn(void *arg) {
    DestroyThread *dt = (DestroyThread *)arg;
    atomic_store(&dt->started, 1);
    bp_prefetch_destroy(dt->pf);
    atomic_store(&dt->returned, 1);
    return NULL;
}

static void nanosleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    (void)nanosleep(&ts, NULL);
}

static void test_cancel_inflight(void) {
    TestDoc doc;
    doc_init(&doc, 64u * MIB);
    bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    bp_render_opts opts;
    memset(&opts, 0, sizeof(opts));

    CHECK(bp_prefetch_note_manual_nav(pf, 3, 10, T_W, T_H, &opts, 1) == 2); /* 4, 2 */
    ctx_log_clear(&doc.rc);
    ctx_arm_block(&doc.rc, 4);
    StepThread st = {pf, 0};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, step_thread_fn, &st) == 0);
    ctx_wait_block(&doc.rc);

    /* While one step is inside its callback, another step is refused: the
     * module never runs two render callbacks at once. */
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_BUSY);
    bp_prefetch_cancel(pf);
    ctx_release_block(&doc.rc);
    CHECK(pthread_join(th, NULL) == 0);
    CHECK(st.result == BP_PREFETCH_CANCELLED);
    expect_stats(pf, 2, 0, 0, 1, 0, 1, "cancel in flight");
    const int exp_cancel[] = {4};
    expect_log(&doc.rc, exp_cancel, 1, "cancel in flight single pass");
    CHECK(ctx_calls(&doc.rc) == 1);

    /* The object stays usable afterwards. */
    CHECK(bp_prefetch_note_manual_nav(pf, 6, 10, T_W, T_H, &opts, 1) == 2); /* 7, 5 */
    ctx_log_clear(&doc.rc);
    run_to_done(pf, 2, "after cancel in flight");
    const int exp_after[] = {7, 7, 5, 5};
    expect_log(&doc.rc, exp_after, 4, "after cancel in flight");
    expect_stats(pf, 4, 2, 0, 5, 0, 1, "after cancel in flight recovery");
    CHECK(atomic_load(&doc.rc.max_in_flight) == 1);
    bp_prefetch_destroy(pf);
    doc_destroy(&doc);
}

static void test_replace_inflight(void) {
    TestDoc doc;
    doc_init(&doc, 64u * MIB);
    bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    bp_render_opts opts;
    memset(&opts, 0, sizeof(opts));

    CHECK(bp_prefetch_note_manual_nav(pf, 3, 10, T_W, T_H, &opts, 1) == 2); /* 4, 2 */
    ctx_log_clear(&doc.rc);
    ctx_arm_block(&doc.rc, 4);
    StepThread st = {pf, 0};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, step_thread_fn, &st) == 0);
    ctx_wait_block(&doc.rc);

    /* A new manual navigation arrives while the old pass is mid-render. */
    CHECK(bp_prefetch_note_manual_nav(pf, 7, 10, T_W, T_H, &opts, 1) == 2); /* 8, 6 */
    expect_stats(pf, 4, 0, 2, 0, 0, 0, "replace in flight queued");
    ctx_release_block(&doc.rc);
    CHECK(pthread_join(th, NULL) == 0);
    CHECK(st.result == BP_PREFETCH_CANCELLED);
    expect_stats(pf, 4, 0, 2, 1, 0, 1, "replace in flight stale pass");
    run_to_done(pf, 2, "replacement after in-flight");
    const int exp[] = {4, 8, 8, 6, 6};
    expect_log(&doc.rc, exp, 5, "only replacement queue completes");
    expect_stats(pf, 4, 2, 0, 5, 0, 1, "replace in flight final");
    bp_prefetch_destroy(pf);
    doc_destroy(&doc);
}

static void test_trim_inflight(void) {
    TestDoc doc;
    doc_init(&doc, 64u * MIB);
    bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    bp_render_opts opts;
    memset(&opts, 0, sizeof(opts));

    CHECK(bp_prefetch_note_manual_nav(pf, 3, 10, T_W, T_H, &opts, 1) == 2); /* 4, 2 */
    ctx_log_clear(&doc.rc);
    ctx_arm_block(&doc.rc, 4);
    StepThread st = {pf, 0};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, step_thread_fn, &st) == 0);
    ctx_wait_block(&doc.rc);

    /* Explicit trim during a callback returns without waiting; the step owns
     * the buffer, discards its pass and frees the buffer on return. */
    bp_prefetch_trim(pf);
    expect_stats(pf, 2, 0, 0, 0, 0, 0, "trim in flight before release");
    ctx_release_block(&doc.rc);
    CHECK(pthread_join(th, NULL) == 0);
    CHECK(st.result == BP_PREFETCH_CANCELLED);
    expect_stats(pf, 2, 0, 0, 1, 0, 1, "trim in flight after release");
    const int exp_trim[] = {4};
    expect_log(&doc.rc, exp_trim, 1, "trim in flight single pass");
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);

    /* Trim when idle drops pending targets and frees the scratch image. */
    CHECK(bp_prefetch_note_manual_nav(pf, 5, 10, T_W, T_H, &opts, 1) == 2); /* 6, 4 */
    ctx_log_clear(&doc.rc);
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_PROGRESS); /* 6 pass 1 */
    bp_prefetch_trim(pf);
    expect_stats(pf, 4, 0, 0, 2, 0, 1, "trim idle");
    CHECK(bp_prefetch_step(pf) == BP_PREFETCH_IDLE);
    const int exp_trim2[] = {6};
    expect_log(&doc.rc, exp_trim2, 1, "trim idle stopped further passes");

    /* Still fully functional after trim released scratch. */
    CHECK(bp_prefetch_note_manual_nav(pf, 8, 10, T_W, T_H, &opts, -1) == 2); /* 7, 9 */
    ctx_log_clear(&doc.rc);
    run_to_done(pf, 2, "after trim");
    const int exp_after[] = {7, 7, 9, 9};
    expect_log(&doc.rc, exp_after, 4, "after trim recovery");
    expect_stats(pf, 6, 2, 0, 6, 0, 1, "after trim final");
    CHECK(atomic_load(&doc.rc.max_in_flight) == 1);
    bp_prefetch_destroy(pf);
    doc_destroy(&doc);
}

static void test_destroy_inflight(void) {
    TestDoc doc;
    doc_init(&doc, 64u * MIB);
    bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    bp_render_opts opts;
    memset(&opts, 0, sizeof(opts));

    CHECK(bp_prefetch_note_manual_nav(pf, 3, 10, T_W, T_H, &opts, 1) == 2); /* 4, 2 */
    ctx_log_clear(&doc.rc);
    ctx_arm_block(&doc.rc, 4);
    StepThread st = {pf, 0};
    pthread_t sth;
    CHECK(pthread_create(&sth, NULL, step_thread_fn, &st) == 0);
    ctx_wait_block(&doc.rc);

    DestroyThread dt;
    memset(&dt, 0, sizeof(dt));
    dt.pf = pf;
    atomic_init(&dt.started, 0);
    atomic_init(&dt.returned, 0);
    pthread_t dth;
    CHECK(pthread_create(&dth, NULL, destroy_thread_fn, &dt) == 0);
    while (!atomic_load(&dt.started)) sched_yield();
    nanosleep_ms(30);
    /* Destroy must wait for the callback to return, not free the object
     * underneath it. */
    CHECK(atomic_load(&dt.returned) == 0);
    ctx_release_block(&doc.rc);
    CHECK(pthread_join(sth, NULL) == 0);
    CHECK(pthread_join(dth, NULL) == 0);
    CHECK(st.result == BP_PREFETCH_CANCELLED);
    CHECK(atomic_load(&dt.returned) == 1);
    const int exp[] = {4};
    expect_log(&doc.rc, exp, 1, "destroy in flight single pass");
    doc_destroy(&doc);
}

/* ==================== Concurrent Scheduler / Owner Stress ==================== */

#define STRESS_STEPPERS 4
#define STRESS_STEPS 2500
#define STRESS_OWNER_ITERS 1200

typedef struct StressStepper {
    bp_prefetch *pf;
    atomic_int *stop;
} StressStepper;

static void *stress_stepper_fn(void *arg) {
    StressStepper *ss = (StressStepper *)arg;
    while (!atomic_load(ss->stop)) {
        int st = (int)bp_prefetch_step(ss->pf);
        /* Only documented statuses may come back. */
        CHECK(st == BP_PREFETCH_IDLE || st == BP_PREFETCH_PROGRESS ||
              st == BP_PREFETCH_DONE || st == BP_PREFETCH_CANCELLED ||
              st == BP_PREFETCH_BUSY);
        if (st == BP_PREFETCH_BUSY || st == BP_PREFETCH_IDLE) sched_yield();
    }
    return NULL;
}

static void test_concurrent_stress(void) {
    TestDoc doc;
    doc_init(&doc, 64u * MIB);
    bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    atomic_store(&doc.rc.log_enabled, 0);

    atomic_int stop;
    atomic_init(&stop, 0);
    StressStepper ss[STRESS_STEPPERS];
    pthread_t ths[STRESS_STEPPERS];
    for (int i = 0; i < STRESS_STEPPERS; i++) {
        ss[i].pf = pf;
        ss[i].stop = &stop;
        CHECK(pthread_create(&ths[i], NULL, stress_stepper_fn, &ss[i]) == 0);
    }

    unsigned rng = 0x12345678u;
    for (int i = 0; i < STRESS_OWNER_ITERS; i++) {
        rng = rng * 1664525u + 1013904223u;
        int page = (int)((rng >> 8) % 10u);
        int dir = (int)(rng & 1u) ? 1 : -1;
        CHECK(bp_prefetch_note_manual_nav(pf, page, 10, T_W, T_H, NULL, dir) >= 0);
        if ((i % 11) == 0) bp_prefetch_cancel(pf);
        if ((i % 29) == 0) bp_prefetch_trim(pf);
        if ((i % 7) == 0) {
            bp_prefetch_stats s;
            bp_prefetch_get_stats(pf, &s);
            CHECK(s.pending <= 2 && s.completed <= s.scheduled);
        }
        if ((i % 5) == 0) sched_yield();
    }

    atomic_store(&stop, 1);
    for (int i = 0; i < STRESS_STEPPERS; i++) CHECK(pthread_join(ths[i], NULL) == 0);
    bp_prefetch_cancel(pf);

    bp_prefetch_stats s;
    bp_prefetch_get_stats(pf, &s);
    CHECK(s.pending == 0);
    CHECK(s.cancelled <= s.passes);
    CHECK(s.completed <= s.scheduled);
    CHECK(atomic_load(&doc.rc.max_in_flight) == 1); /* never two callbacks at once */
    CHECK(atomic_load(&doc.rc.in_flight) == 0);

    /* Object is still consistent after the storm. */
    CHECK(bp_prefetch_note_manual_nav(pf, 4, 10, T_W, T_H, NULL, 1) == 2);
    run_to_done(pf, 2, "after stress");
    CHECK(atomic_load(&doc.rc.max_in_flight) == 1);
    bp_prefetch_destroy(pf);
    doc_destroy(&doc);
}

/* ==================== No Default Tax Microbenchmark ==================== */

static double now_ns(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

#define IDLE_ITERS 200000
#define NOTE_CANCEL_ITERS 20000

static void test_no_default_tax(void) {
    TestDoc doc;
    doc_init(&doc, 64u * MIB);
    bp_prefetch *pf = bp_prefetch_create(64u * MIB, doc_render, &doc);
    CHECK(pf != NULL);
    atomic_store(&doc.rc.log_enabled, 0);

    /* A created but never-requested prefetch object does no work: every step
     * is an immediate IDLE, the callback never runs, and the document's page
     * cache slot is not even lazily created. */
    double t0 = now_ns();
    for (int i = 0; i < IDLE_ITERS; i++) {
        if (bp_prefetch_step(pf) != BP_PREFETCH_IDLE) {
            fprintf(stderr, "FAIL: idle step returned work\n");
            exit(1);
        }
    }
    double t1 = now_ns();
    double idle_ns = (t1 - t0) / (double)IDLE_ITERS;
    CHECK(ctx_calls(&doc.rc) == 0);
    CHECK(doc.slot == NULL);
    expect_stats(pf, 0, 0, 0, 0, 0, 0, "idle benchmark");

    /* Requests that are always canceled before a step cost only queue setup:
     * no callback, no render buffer, no page-cache creation. */
    t0 = now_ns();
    for (int i = 0; i < NOTE_CANCEL_ITERS; i++) {
        CHECK(bp_prefetch_note_manual_nav(pf, (i % 8) + 1, 10, T_W, T_H, NULL, 1) == 2);
        bp_prefetch_cancel(pf);
    }
    t1 = now_ns();
    double note_cancel_ns = (t1 - t0) / (double)NOTE_CANCEL_ITERS;
    CHECK(ctx_calls(&doc.rc) == 0);
    CHECK(doc.slot == NULL);
    expect_stats(pf, (size_t)NOTE_CANCEL_ITERS * 2u, 0, 0, 0, 0, 0, "note/cancel benchmark");

    printf("benchmark: idle step %.1f ns/call over %d calls; note+cancel %.1f ns/iter "
           "over %d iters; callbacks=%d, pagecache slot=%s\n",
           idle_ns, IDLE_ITERS, note_cancel_ns, NOTE_CANCEL_ITERS,
           ctx_calls(&doc.rc), doc.slot ? "created" : "untouched");
    CHECK(idle_ns > 0.0 && note_cancel_ns > 0.0);

    bp_prefetch_destroy(pf);
    doc_destroy(&doc);
}

int main(void) {
    test_null_and_policy();
    test_order_cases();
    test_warm_navigation_hit();
    test_opts_copy_and_keys();
    test_supersede_cancel_failure();
    test_cancel_inflight();
    test_replace_inflight();
    test_trim_inflight();
    test_destroy_inflight();
    test_concurrent_stress();
    test_no_default_tax();
    printf("prefetch: PASS\n");
    return 0;
}
