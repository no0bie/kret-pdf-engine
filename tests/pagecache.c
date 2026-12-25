/* SPDX-License-Identifier: AGPL-3.0-only */
/* Tests and microbenchmark for src/bp_pagecache.c.
 *
 * The cache accepts opaque RGBA bytes and retains them losslessly as compact
 * tiles, so a synthetic render callback that hashes the effective visual
 * options into its pixels is enough to exercise everything the cache does:
 * exact keys and pixels, lazy and cost-gated admission, compact tile types,
 * one-off/no-reuse and giant bypass, budgets, LRU eviction, trim, concurrent
 * reuse and the microbenchmark.
 *
 * Build and run from the top of the tree (no engine archive needed).
 * BP_PAGECACHE_STANDALONE omits the bp_render_page() wrapper in
 * src/bp_pagecache.c, which otherwise needs bp_render_page_uncached from the
 * engine:
 *   cc -std=c11 -O2 -Wall -Wextra -DBP_PAGECACHE_STANDALONE -Iinclude -Isrc \
 *      tests/pagecache.c src/bp_pagecache.c -lpthread -lm -o build/pagecache_test
 *   build/pagecache_test
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../src/bp_pagecache.h"

#include <limits.h>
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
#define TEST_BUF_BYTES ((size_t)128u * 128u * 4u)

#define CONC_THREADS 8
#define CONC_KEYS 8
#define CONC_W 96
#define CONC_H 64
#define CONC_BYTES ((size_t)CONC_W * (size_t)CONC_H * 4u)
#define CONC_BUDGET (80u * KIB)
#define CONC_ITERS 1800

#define BENCH_W 640
#define BENCH_H 480
#define BENCH_BYTES ((size_t)BENCH_W * (size_t)BENCH_H * 4u)
#define BENCH_BUDGET (32u * MIB)
#define BENCH_RENDER_ITERS 64
#define BENCH_HIT_ITERS 1500
#define BENCH_ONEOFF_ITERS 50000

/* ThreadSanitizer serialises enough of the hit path that the speedup guard
 * below is meaningless there; the data-race check and all correctness tests
 * still run unchanged. */
#if defined(__SANITIZE_THREAD__)
#define PC_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define PC_TSAN 1
#endif
#endif
#ifndef PC_TSAN
#define PC_TSAN 0
#endif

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

static uint64_t seed_fold(uint64_t h, uint64_t v) {
    return mix64(h ^ mix64(v + 0x9E3779B97F4A7C15ULL));
}

static double seed_canon_double(double v) {
    return v == 0.0 ? 0.0 : v;
}

static uint64_t seed_fold_double(uint64_t h, double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    return seed_fold(h, bits);
}

static uint64_t seed_fold_string(uint64_t h, const char *s) {
    uint64_t f = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        f ^= (uint64_t)*p;
        f *= 1099511628211ULL;
    }
    return seed_fold(h, f);
}

/* Mirrors bp_pagecache_key_make()'s effective visual options, so two sets of
 * options that render identically produce identical synthetic pixels and two
 * that differ visibly produce different pixels.  num_threads is excluded. */
static uint64_t effective_seed(int page_idx, int wpx, int hpx,
                               const bp_render_opts *opts) {
    uint64_t h = 0x7061676563616368ULL;
    h = seed_fold(h, (uint64_t)(int64_t)page_idx);
    h = seed_fold(h, (uint64_t)(int64_t)wpx);
    h = seed_fold(h, (uint64_t)(int64_t)hpx);

    uint32_t bg = (opts && opts->bg_rgba != 0) ? opts->bg_rgba : 0xFFFFFFFFu;
    h = seed_fold(h, (uint64_t)bg);

    int use_vp = 0;
    double vx0 = 0.0, vy0 = 0.0, vx1 = 1.0, vy1 = 1.0;
    if (opts && opts->use_viewport && opts->vx1 > opts->vx0 && opts->vy1 > opts->vy0) {
        double a = seed_canon_double(opts->vx0);
        double b = seed_canon_double(opts->vy0);
        double c = seed_canon_double(opts->vx1);
        double d = seed_canon_double(opts->vy1);
        if (!(a == 0.0 && b == 0.0 && c == 1.0 && d == 1.0)) {
            use_vp = 1;
            vx0 = a;
            vy0 = b;
            vx1 = c;
            vy1 = d;
        }
    }
    h = seed_fold(h, (uint64_t)use_vp);
    h = seed_fold_double(h, vx0);
    h = seed_fold_double(h, vy0);
    h = seed_fold_double(h, vx1);
    h = seed_fold_double(h, vy1);

    if (opts && opts->font_dir && opts->font_dir[0]) {
        h = seed_fold(h, 1u);
        h = seed_fold_string(h, opts->font_dir);
    } else {
        h = seed_fold(h, 0u);
    }
    return mix64(h);
}

static void fill_pattern(uint8_t *out, int page_idx, int wpx, int hpx,
                         const bp_render_opts *opts) {
    size_t n = (size_t)wpx * (size_t)hpx * 4u;
    uint64_t s = effective_seed(page_idx, wpx, hpx, opts);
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
    uint64_t s = effective_seed(page_idx, wpx, hpx, opts);
    size_t i = 0;
    while (i < n) {
        s = mix64(s ^ (uint64_t)i);
        size_t chunk = n - i < sizeof(s) ? n - i : sizeof(s);
        if (memcmp(got + i, &s, chunk) != 0) return false;
        i += chunk;
    }
    return true;
}

typedef struct RenderCtx {
    atomic_int calls;
    atomic_int fail_next;
} RenderCtx;

static void ctx_init(RenderCtx *ctx) {
    atomic_init(&ctx->calls, 0);
    atomic_init(&ctx->fail_next, 0);
}

static int calls_now(const RenderCtx *ctx) {
    return atomic_load((atomic_int *)&ctx->calls);
}

static int pattern_render(void *vctx, int page_idx, int wpx, int hpx,
                          const bp_render_opts *opts, uint8_t *rgba_out) {
    RenderCtx *ctx = (RenderCtx *)vctx;
    atomic_fetch_add(&ctx->calls, 1);
    if (atomic_load(&ctx->fail_next) > 0) {
        atomic_fetch_sub(&ctx->fail_next, 1);
        return -7;
    }
    if (!rgba_out || wpx <= 0 || hpx <= 0) return -1;
    /* Giant test pages are deliberately never touched: the cache must bypass
     * them before asking any callback to allocate or fill such a buffer. */
    if ((uint64_t)(unsigned)wpx * (uint64_t)(unsigned)hpx > 64u * MIB / 4u) return 0;
    fill_pattern(rgba_out, page_idx, wpx, hpx, opts);
    return 0;
}

/* ==================== Key Exercise Helpers ==================== */

static void expect_output(const uint8_t *buf, int page_idx, int wpx, int hpx,
                          const bp_render_opts *opts, const char *what) {
    if (!output_matches(buf, page_idx, wpx, hpx, opts)) {
        fprintf(stderr, "FAIL: pixel mismatch (%s), page=%d %dx%d\n", what, page_idx, wpx, hpx);
        exit(1);
    }
}

/* A key never seen before: first call renders and only observes it, second
 * call renders and stores it, third call is served from the cache. */
static void exercise_distinct_key(bp_pagecache **slot, RenderCtx *ctx, uint8_t *buf,
                                  size_t buf_cap, int page_idx, int wpx, int hpx,
                                  const bp_render_opts *opts, size_t budget,
                                  const char *what) {
    size_t bytes = (size_t)wpx * (size_t)hpx * 4u;
    CHECK(bytes <= buf_cap);
    int before = calls_now(ctx);

    memset(buf, 0xA5, bytes);
    CHECK(bp_pagecache_render(slot, page_idx, wpx, hpx, opts, buf, budget,
                              pattern_render, ctx) == 0);
    CHECK(calls_now(ctx) == before + 1);
    expect_output(buf, page_idx, wpx, hpx, opts, what);

    memset(buf, 0xA5, bytes);
    CHECK(bp_pagecache_render(slot, page_idx, wpx, hpx, opts, buf, budget,
                              pattern_render, ctx) == 0);
    CHECK(calls_now(ctx) == before + 2);
    expect_output(buf, page_idx, wpx, hpx, opts, what);

    memset(buf, 0xA5, bytes);
    CHECK(bp_pagecache_render(slot, page_idx, wpx, hpx, opts, buf, budget,
                              pattern_render, ctx) == 0);
    CHECK(calls_now(ctx) == before + 2);
    expect_output(buf, page_idx, wpx, hpx, opts, what);
}

/* A key that must already be retained: served without calling the renderer. */
static void exercise_cached_hit(bp_pagecache **slot, RenderCtx *ctx, uint8_t *buf,
                                size_t buf_cap, int page_idx, int wpx, int hpx,
                                const bp_render_opts *opts, size_t budget,
                                const char *what) {
    size_t bytes = (size_t)wpx * (size_t)hpx * 4u;
    CHECK(bytes <= buf_cap);
    int before = calls_now(ctx);
    memset(buf, 0xA5, bytes);
    CHECK(bp_pagecache_render(slot, page_idx, wpx, hpx, opts, buf, budget,
                              pattern_render, ctx) == 0);
    CHECK(calls_now(ctx) == before);
    expect_output(buf, page_idx, wpx, hpx, opts, what);
}

static void check_invariants(bp_pagecache *pc, size_t budget) {
    bp_pagecache_stats s;
    bp_pagecache_get_stats(pc, &s);
    CHECK(s.budget_bytes == budget);
    CHECK(s.charged_bytes <= budget);
    CHECK(s.bytes <= s.charged_bytes);
    CHECK(s.entries <= 64u);
}

/* ==================== Budget Policy ==================== */

static void test_budget_policy(void) {
    CHECK(bp_pagecache_budget(0) == 64u * MIB);
    CHECK(bp_pagecache_budget(64u * MIB) == 0);
    CHECK(bp_pagecache_budget(95u * MIB) == 0);
    CHECK(bp_pagecache_budget(96u * MIB) == 16u * MIB);
    CHECK(bp_pagecache_budget(128u * MIB) == 16u * MIB);
    CHECK(bp_pagecache_budget(191u * MIB) == 16u * MIB);
    CHECK(bp_pagecache_budget(192u * MIB) == 32u * MIB);
    CHECK(bp_pagecache_budget(383u * MIB) == 32u * MIB);
    CHECK(bp_pagecache_budget(384u * MIB) == 64u * MIB);
    CHECK(bp_pagecache_budget((size_t)128u * 1024u * MIB) == 64u * MIB);

    CHECK(bp_pagecache_max_entry_bytes(0) == 0);
    CHECK(bp_pagecache_max_entry_bytes(1) == 0);
    CHECK(bp_pagecache_max_entry_bytes(3) == 0);
    CHECK(bp_pagecache_max_entry_bytes(1024u * KIB) == 512u * KIB);
    CHECK(bp_pagecache_max_entry_bytes(16u * MIB) == 8u * MIB);
    CHECK(bp_pagecache_max_entry_bytes(64u * MIB) == 32u * MIB);
    CHECK(bp_pagecache_max_entry_bytes(4096u * MIB) == 32u * MIB);

    /* NULL lifecycle operations are harmless and stats zero out. */
    bp_pagecache_stats s;
    memset(&s, 0xCC, sizeof(s));
    bp_pagecache_get_stats(NULL, &s);
    CHECK(s.budget_bytes == 0 && s.bytes == 0 && s.charged_bytes == 0 && s.entries == 0);
    bp_pagecache_trim(NULL);
    bp_pagecache_destroy(NULL);
    bp_pagecache *empty = bp_pagecache_create();
    CHECK(empty != NULL);
    bp_pagecache_get_stats(empty, &s);
    CHECK(s.budget_bytes == 0 && s.bytes == 0 && s.charged_bytes == 0 && s.entries == 0);
    bp_pagecache_destroy(empty);
}

/* ==================== Lazy Creation, Giant Pages, One-Off ==================== */

static void test_lazy_giant_and_failure_bypass(void) {
    RenderCtx ctx;
    ctx_init(&ctx);
    uint8_t *buf = (uint8_t *)malloc(T_BYTES);
    CHECK(buf != NULL);
    bp_pagecache *slot = NULL;
    bp_pagecache_stats s;

    /* Giant pages must bypass before touching the slot: no cache object, no
     * key hash, no callback buffer allocation. */
    int before = calls_now(&ctx);
    CHECK(bp_pagecache_render(&slot, 0, 8192, 8192, NULL, buf, 64u * MIB,
                              pattern_render, &ctx) == 0);
    CHECK(slot == NULL);
    CHECK(calls_now(&ctx) == before + 1);
    CHECK(bp_pagecache_render(&slot, 3, 16384, 8192, NULL, buf, 64u * MIB,
                              pattern_render, &ctx) == 0);
    CHECK(slot == NULL);
    CHECK(calls_now(&ctx) == before + 2);
    CHECK(bp_pagecache_render(&slot, 0, INT_MAX, INT_MAX, NULL, buf, 64u * MIB,
                              pattern_render, &ctx) == 0);
    CHECK(slot == NULL);
    CHECK(calls_now(&ctx) == before + 3);

    /* Zero budget and invalid dimensions are equally invisible to the cache. */
    CHECK(bp_pagecache_render(&slot, 0, T_W, T_H, NULL, buf, 0,
                              pattern_render, &ctx) == 0);
    CHECK(slot == NULL);
    CHECK(bp_pagecache_render(&slot, 0, 0, T_H, NULL, buf, 64u * MIB,
                              pattern_render, &ctx) == -1);
    CHECK(slot == NULL);
    CHECK(bp_pagecache_render(&slot, 0, T_W, -1, NULL, buf, 64u * MIB,
                              pattern_render, &ctx) == -1);
    CHECK(slot == NULL);
    CHECK(bp_pagecache_render(NULL, 0, T_W, T_H, NULL, buf, 64u * MIB,
                              pattern_render, &ctx) == 0);
    CHECK(slot == NULL);

    /* A failed render is never admitted and does not allocate the cache. */
    atomic_store(&ctx.fail_next, 1);
    before = calls_now(&ctx);
    CHECK(bp_pagecache_render(&slot, 0, T_W, T_H, NULL, buf, 64u * MIB,
                              pattern_render, &ctx) == -7);
    CHECK(slot == NULL);
    CHECK(calls_now(&ctx) == before + 1);
    CHECK(atomic_load(&ctx.fail_next) == 0);

    /* First successful small render creates the cache lazily, but retains no
     * pixels: the key has only been observed, not admitted. */
    before = calls_now(&ctx);
    memset(buf, 0xA5, T_BYTES);
    CHECK(bp_pagecache_render(&slot, 0, T_W, T_H, NULL, buf, 64u * MIB,
                              pattern_render, &ctx) == 0);
    CHECK(slot != NULL);
    CHECK(calls_now(&ctx) == before + 1);
    expect_output(buf, 0, T_W, T_H, NULL, "first small render");
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 0 && s.bytes == 0 && s.charged_bytes == 0);
    CHECK(s.stores == 0 && s.hits == 0);
    bp_pagecache_destroy(slot);
    slot = NULL;

    /* One-off pages make the cache exist but never retain an image; a repeat
     * is required before any pixel allocation/copy happens. */
    RenderCtx octx;
    ctx_init(&octx);
    for (int page = 0; page < 40; page++) {
        memset(buf, 0xA5, T_BYTES);
        CHECK(bp_pagecache_render(&slot, page, T_W, T_H, NULL, buf, 64u * MIB,
                                  pattern_render, &octx) == 0);
        expect_output(buf, page, T_W, T_H, NULL, "one-off");
    }
    CHECK(calls_now(&octx) == 40);
    CHECK(slot != NULL);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 0 && s.bytes == 0 && s.charged_bytes == 0);
    CHECK(s.stores == 0 && s.hits == 0);

    /* Page 39 is the most recent observation: its second occurrence admits it. */
    memset(buf, 0xA5, T_BYTES);
    CHECK(bp_pagecache_render(&slot, 39, T_W, T_H, NULL, buf, 64u * MIB,
                              pattern_render, &octx) == 0);
    CHECK(calls_now(&octx) == 41);
    expect_output(buf, 39, T_W, T_H, NULL, "first repeat");
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 1 && s.stores == 1 && s.bytes > 0 && s.bytes <= T_BYTES + 64u);
    CHECK(s.hits == 0);

    exercise_cached_hit(&slot, &octx, buf, T_BYTES, 39, T_W, T_H, NULL,
                        64u * MIB, "admitted page");
    CHECK(calls_now(&octx) == 41);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 1 && s.hits == 1 && s.stores == 1);

    bp_pagecache_destroy(slot);
    free(buf);
}

/* ==================== Exact Key Separation ==================== */

static void test_exact_keys(void) {
    uint8_t *buf = (uint8_t *)malloc(TEST_BUF_BYTES);
    CHECK(buf != NULL);
    RenderCtx ctx;
    ctx_init(&ctx);
    bp_pagecache *slot = NULL;
    const size_t budget = 8u * MIB;

    bp_render_opts base;
    memset(&base, 0, sizeof(base));

    /* Seed the default key: zeroed options, page 0, 64x48. */
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &base,
                          budget, "base");
    CHECK(calls_now(&ctx) == 2);
    bp_pagecache_stats s;
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 1 && s.stores == 1 && s.bytes > 0 && s.bytes <= T_BYTES + 64u);

    /* Every option set below is a different spelling of the same image: it
     * must hit the base entry without calling the renderer. */
    bp_render_opts eq;
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, NULL,
                        budget, "NULL opts");
    memset(&eq, 0, sizeof(eq));
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                        budget, "zero opts");

    memset(&eq, 0, sizeof(eq));
    eq.bg_rgba = 0xFFFFFFFFu;
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                        budget, "explicit white");
    eq.bg_rgba = 0; /* 0 is the renderer's default-white spelling */
    eq.num_threads = 7;
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                        budget, "num_threads ignored");

    memset(&eq, 0, sizeof(eq));
    eq.use_viewport = 0;
    eq.vx0 = 0.25;
    eq.vy0 = 0.25;
    eq.vx1 = 0.75;
    eq.vy1 = 0.75;
    eq.num_threads = 3;
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                        budget, "viewport ignored when disabled");

    memset(&eq, 0, sizeof(eq));
    eq.use_viewport = 1;
    eq.vx0 = 0.0;
    eq.vy0 = 0.0;
    eq.vx1 = 1.0;
    eq.vy1 = 1.0;
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                        budget, "full viewport");
    eq.vx0 = -0.0;
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                        budget, "negative zero viewport");

    memset(&eq, 0, sizeof(eq));
    eq.use_viewport = 1;
    eq.vx0 = 0.5;
    eq.vy0 = 0.0;
    eq.vx1 = 0.5; /* empty span: bp_compute_page_ctm ignores the viewport */
    eq.vy1 = 1.0;
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                        budget, "invalid viewport");
    eq.vx0 = 0.0;
    eq.vx1 = 0.75;
    eq.vy0 = 0.75;
    eq.vy1 = 0.25; /* inverted vertical span: also ignored */
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                        budget, "inverted viewport");

    memset(&eq, 0, sizeof(eq));
    eq.font_dir = "";
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                        budget, "empty font dir");

    /* Visually distinct keys.  Each first call must render; none may alias. */
    memset(&eq, 0, sizeof(eq));
    eq.num_threads = 5;
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 1, T_W, T_H, &eq,
                          budget, "page index");

    memset(&eq, 0, sizeof(eq));
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W + 1, T_H, &eq,
                          budget, "width");
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H + 1, &eq,
                          budget, "height");

    memset(&eq, 0, sizeof(eq));
    eq.bg_rgba = 0x11223344u;
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                          budget, "background colour");
    eq.bg_rgba = 0xFFFFFFFEu; /* only one channel differs by one step */
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                          budget, "background channel");
    eq.bg_rgba = 0x11223300u; /* transparent, still not the white default */
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                          budget, "background alpha");

    memset(&eq, 0, sizeof(eq));
    eq.use_viewport = 1;
    eq.vx0 = 0.1;
    eq.vy0 = 0.2;
    eq.vx1 = 0.9;
    eq.vy1 = 0.8;
    eq.font_dir = "/tmp/bp-pagecache-fonts-a";
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                          budget, "viewport and font dir");

    /* Same rectangle but a different thread count: still a hit. */
    bp_render_opts eq_vp = eq;
    eq_vp.num_threads = 11;
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq_vp,
                        budget, "viewport num_threads ignored");

    /* One ULP in one viewport coordinate is a different exact key. */
    bp_render_opts vp_ulp = eq;
    vp_ulp.vx0 = 0.1 + 1e-16;
    CHECK(vp_ulp.vx0 != eq.vx0);
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &vp_ulp,
                          budget, "viewport one ULP");

    memset(&eq, 0, sizeof(eq));
    eq.font_dir = "/tmp/bp-pagecache-fonts-a";
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                          budget, "default viewport with font dir");
    eq.font_dir = "/tmp/bp-pagecache-fonts-b";
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                          budget, "second font dir");
    eq.font_dir = "/tmp/bp-pagecache-fonts-a/";
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                          budget, "font dir trailing slash");
    eq.font_dir = "/tmp/bp-pagecache-fonts-c"; /* replaced before use below */
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &eq,
                          budget, "third font dir");

    /* Entries own copies of their font_dir text: mutating the caller's buffer
     * in place must address a new key, and changing it back to an existing
     * path must hit that old entry. */
    char font_path[64];
    strcpy(font_path, "/tmp/bp-pagecache-fonts-a");
    bp_render_opts fopt;
    memset(&fopt, 0, sizeof(fopt));
    fopt.font_dir = font_path;
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &fopt,
                        budget, "font dir copied hit");
    strcpy(font_path, "/tmp/bp-pagecache-fonts-m");
    exercise_distinct_key(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &fopt,
                          budget, "mutated font dir");
    strcpy(font_path, "/tmp/bp-pagecache-fonts-b");
    exercise_cached_hit(&slot, &ctx, buf, TEST_BUF_BYTES, 0, T_W, T_H, &fopt,
                        budget, "mutated back to existing font dir");

    /* 14 distinct keys; 13 explicit equivalent-option hits plus the third
     * (hit) call of every distinct-key exercise make 27 hits. */
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 14);
    CHECK(s.hits == 27);
    CHECK(s.stores == 14);
    CHECK(s.evictions == 0);
    CHECK(calls_now(&ctx) == 28);
    check_invariants(slot, budget);

    bp_pagecache_destroy(slot);
    free(buf);
}

/* ==================== Budget, LRU, Entry Cap, Trim ==================== */

static void test_budget_lru_and_trim(void) {
    /* Three 80x80 images and their metadata fit in 96 KiB; a fourth does not. */
    const int W = 80, H = 80;
    const size_t bytes = (size_t)W * (size_t)H * 4u;
    const size_t budget = 96u * KIB;
    uint8_t *buf = (uint8_t *)malloc(bytes);
    CHECK(buf != NULL);
    RenderCtx ctx;
    ctx_init(&ctx);
    bp_pagecache *slot = NULL;
    bp_pagecache_stats s;

    for (int page = 0; page < 3; page++) {
        exercise_distinct_key(&slot, &ctx, buf, bytes, page, W, H, NULL,
                              budget, "lru fill");
    }
    CHECK(calls_now(&ctx) == 6);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 3 && s.evictions == 0 && s.stores == 3);
    check_invariants(slot, budget);

    /* Touch pages 0 and 1, making page 2 the least-recently-used entry. */
    exercise_cached_hit(&slot, &ctx, buf, bytes, 0, W, H, NULL, budget, "lru touch 0");
    exercise_cached_hit(&slot, &ctx, buf, bytes, 1, W, H, NULL, budget, "lru touch 1");
    CHECK(calls_now(&ctx) == 6);

    /* Inserting page 3 must evict page 2, not the touched pages 0 or 1. */
    exercise_distinct_key(&slot, &ctx, buf, bytes, 3, W, H, NULL, budget, "lru insert");
    CHECK(calls_now(&ctx) == 8);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 3 && s.evictions == 1 && s.stores == 4);
    check_invariants(slot, budget);

    /* Page 2 was evicted: it renders again and, as a fresh admission, does
     * not allocate on its first miss. */
    int before = calls_now(&ctx);
    memset(buf, 0xA5, bytes);
    CHECK(bp_pagecache_render(&slot, 2, W, H, NULL, buf, budget,
                              pattern_render, &ctx) == 0);
    CHECK(calls_now(&ctx) == before + 1);
    expect_output(buf, 2, W, H, NULL, "evicted page misses");
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 3 && s.stores == 4 && s.evictions == 1);

    exercise_cached_hit(&slot, &ctx, buf, bytes, 0, W, H, NULL, budget, "lru survivor 0");
    exercise_cached_hit(&slot, &ctx, buf, bytes, 1, W, H, NULL, budget, "lru survivor 1");
    CHECK(calls_now(&ctx) == before + 1);

    /* Shrinking the budget is enforced on the next eligible lookup; a hit on
     * page 0 survives and the charged bytes never exceed the new cap. */
    const size_t small_budget = 56u * KIB;
    exercise_cached_hit(&slot, &ctx, buf, bytes, 0, W, H, NULL, small_budget,
                        "hit after budget shrink");
    CHECK(calls_now(&ctx) == before + 1);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.budget_bytes == small_budget);
    CHECK(s.charged_bytes <= small_budget);
    CHECK(s.entries >= 1 && s.entries <= 2);
    CHECK(s.evictions >= 2);

    /* trim forgets all entries and admission fingerprints. */
    bp_pagecache_trim(slot);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 0 && s.bytes == 0 && s.charged_bytes == 0);
    CHECK(s.budget_bytes == small_budget);

    size_t stores_after_trim = s.stores;
    memset(buf, 0xA5, bytes);
    CHECK(bp_pagecache_render(&slot, 0, W, H, NULL, buf, 64u * KIB,
                              pattern_render, &ctx) == 0);
    CHECK(calls_now(&ctx) == before + 2);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 0 && s.stores == stores_after_trim);
    expect_output(buf, 0, W, H, NULL, "first after trim");

    memset(buf, 0xA5, bytes);
    CHECK(bp_pagecache_render(&slot, 0, W, H, NULL, buf, 64u * KIB,
                              pattern_render, &ctx) == 0);
    CHECK(calls_now(&ctx) == before + 3);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 1 && s.stores == stores_after_trim + 1);
    expect_output(buf, 0, W, H, NULL, "second after trim");

    exercise_cached_hit(&slot, &ctx, buf, bytes, 0, W, H, NULL, 64u * KIB,
                        "hit after trim readmission");
    CHECK(calls_now(&ctx) == before + 3);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.hits >= 1);

    bp_pagecache_destroy(slot);
    free(buf);
}

static void test_entry_cap(void) {
    const int W = 8, H = 8;
    const size_t budget = 64u * MIB;
    uint8_t buf[8 * 8 * 4];
    RenderCtx ctx;
    ctx_init(&ctx);
    bp_pagecache *slot = NULL;

    /* Tiny images are far inside the byte budget; the independent 64-entry
     * cap must still bound the list and evict as insertion proceeds. */
    for (int page = 0; page < 66; page++) {
        exercise_distinct_key(&slot, &ctx, buf, sizeof(buf), page, W, H, NULL,
                              budget, "entry cap");
    }
    CHECK(calls_now(&ctx) == 132);
    bp_pagecache_stats s;
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 64 && s.evictions == 2 && s.stores == 66);
    check_invariants(slot, budget);

    bp_pagecache_destroy(slot);
}

/* ==================== Concurrent Reuse ==================== */

typedef struct ConcSpec {
    int page_idx;
    bp_render_opts opts;
} ConcSpec;

typedef struct ConcArg {
    bp_pagecache **slot;
    RenderCtx *ctx;
    const ConcSpec *specs;
    atomic_int *ready;
    atomic_int *start;
    atomic_int *failed;
    int tid;
    int iters;
} ConcArg;

static bool spec_matches(const ConcSpec *spec, const uint8_t *buf) {
    return output_matches(buf, spec->page_idx, CONC_W, CONC_H, &spec->opts);
}

static void *conc_worker(void *varg) {
    ConcArg *arg = (ConcArg *)varg;
    uint8_t *buf = (uint8_t *)malloc(CONC_BYTES);
    if (!buf) {
        atomic_store(arg->failed, 1);
        atomic_fetch_add(arg->ready, 1);
        while (atomic_load(arg->start) == 0) sched_yield();
        return NULL;
    }
    atomic_fetch_add(arg->ready, 1);
    while (atomic_load(arg->start) == 0) sched_yield();

    for (int i = 0; i < arg->iters; i++) {
        if (atomic_load(arg->failed) != 0) break;
        int k = (i * 5 + arg->tid * 3) % CONC_KEYS;
        const ConcSpec *spec = &arg->specs[k];
        memset(buf, 0xA5, CONC_BYTES);
        int rc = bp_pagecache_render(arg->slot, spec->page_idx, CONC_W, CONC_H,
                                     &spec->opts, buf, CONC_BUDGET,
                                     pattern_render, arg->ctx);
        if (rc != 0 || !spec_matches(spec, buf)) {
            atomic_store(arg->failed, 1);
            break;
        }
    }
    free(buf);
    return NULL;
}

static void run_conc_phase(bp_pagecache **slot, RenderCtx *ctx, const ConcSpec *specs,
                           int iters, bool trim_concurrently) {
    pthread_t threads[CONC_THREADS];
    ConcArg args[CONC_THREADS];
    atomic_int ready;
    atomic_int start;
    atomic_int failed;
    atomic_init(&ready, 0);
    atomic_init(&start, 0);
    atomic_init(&failed, 0);

    for (int t = 0; t < CONC_THREADS; t++) {
        args[t].slot = slot;
        args[t].ctx = ctx;
        args[t].specs = specs;
        args[t].ready = &ready;
        args[t].start = &start;
        args[t].failed = &failed;
        args[t].tid = t;
        args[t].iters = iters;
        CHECK(pthread_create(&threads[t], NULL, conc_worker, &args[t]) == 0);
    }
    while (atomic_load(&ready) != CONC_THREADS) sched_yield();
    if (trim_concurrently) {
        /* The slot was attached by phase A and is stable now.  Repeated trim
         * races with hits, misses, inserts and releases; pinned entries must
         * stay valid until their copy finishes and then be freed. */
        CHECK(*slot != NULL);
        atomic_store(&start, 1);
        for (int i = 0; i < 900; i++) {
            bp_pagecache_trim(*slot);
            if ((i % 7) == 0) sched_yield();
        }
    } else {
        atomic_store(&start, 1);
    }
    for (int t = 0; t < CONC_THREADS; t++) CHECK(pthread_join(threads[t], NULL) == 0);

    CHECK(atomic_load(&failed) == 0);
}

static void test_concurrency(void) {
    ConcSpec specs[CONC_KEYS];
    memset(specs, 0, sizeof(specs));

    specs[0].page_idx = 0;
    specs[1].page_idx = 1;
    specs[2].page_idx = 0;
    specs[2].opts.bg_rgba = 0x10203040u;
    specs[3].page_idx = 1;
    specs[3].opts.bg_rgba = 0xFFEEDDCCu;
    specs[4].page_idx = 0;
    specs[4].opts.use_viewport = 1;
    specs[4].opts.vx0 = 0.125;
    specs[4].opts.vy0 = 0.25;
    specs[4].opts.vx1 = 0.875;
    specs[4].opts.vy1 = 0.75;
    specs[5].page_idx = 1;
    specs[5].opts.use_viewport = 1;
    specs[5].opts.vx0 = 0.2;
    specs[5].opts.vy0 = 0.1;
    specs[5].opts.vx1 = 0.8;
    specs[5].opts.vy1 = 0.9;
    specs[6].page_idx = 0;
    specs[6].opts.font_dir = "/tmp/bp-pagecache-concurrent-a";
    specs[7].page_idx = 1;
    specs[7].opts.font_dir = "/tmp/bp-pagecache-concurrent-b";

    RenderCtx ctx;
    ctx_init(&ctx);
    bp_pagecache *slot = NULL;

    /* Phase A starts with a NULL slot: all workers race the lazy attachment.
     * The aggregate image budget holds fewer than three 96x64 images, so they
     * also race lookups, inserts and LRU evictions from the first calls. */
    run_conc_phase(&slot, &ctx, specs, CONC_ITERS, false);
    CHECK(slot != NULL);
    bp_pagecache_stats s;
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries > 0 && s.entries <= 64u);
    CHECK(s.charged_bytes <= CONC_BUDGET);
    CHECK(s.bytes <= s.charged_bytes);
    CHECK(s.hits > 0 && s.stores > 0 && s.evictions > 0);
    CHECK(s.stores == s.entries + s.evictions);
    CHECK(calls_now(&ctx) > 0);
    check_invariants(slot, CONC_BUDGET);

    size_t hits_before = s.hits;
    size_t stores_before = s.stores;

    /* Phase B adds continuous trim while all workers reuse the same cache. */
    run_conc_phase(&slot, &ctx, specs, CONC_ITERS, true);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.hits > hits_before);
    CHECK(s.stores > stores_before);
    CHECK(s.charged_bytes <= CONC_BUDGET);
    CHECK(s.bytes <= s.charged_bytes);
    CHECK(s.entries <= 64u);
    check_invariants(slot, CONC_BUDGET);

    /* With all workers joined, trimming must drop everything, including any
     * entry that had been retired while a copy was in flight. */
    bp_pagecache_trim(slot);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 0 && s.bytes == 0 && s.charged_bytes == 0);

    bp_pagecache_destroy(slot);
}

/* ==================== Compact Tiles, Cost Gate, No-Reuse ==================== */

static uint64_t mono_raw_ns(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void fill_structured(uint8_t *out, int page, int wpx, int hpx) {
    for (int y = 0; y < hpx; y++) {
        for (int x = 0; x < wpx; x++) {
            uint32_t c;
            if (y * 4 < hpx) {
                c = 0xFFFFFFFFu; /* solid tiles: no payload */
            } else if (y * 2 < hpx) {
                uint32_t idx = (uint32_t)((x / 5 + y / 3 + page) % 12);
                c = 0xFF000000u | (idx * 0x0015243Au); /* <= 12 colours: pal16 */
            } else if (y * 4 < hpx * 3) {
                uint32_t idx = (uint32_t)((x * 3 + y * 5 + page) % 96);
                c = 0xFF000000u | (idx * 0x00010203u); /* 96 colours: pal256 */
            } else {
                uint64_t m = mix64(((uint64_t)(uint32_t)page << 40) ^
                                   ((uint64_t)y << 20) ^ (uint64_t)x);
                c = 0xFF000000u | (uint32_t)m; /* > 256 colours: raw tiles */
            }
            memcpy(out + ((size_t)y * (size_t)wpx + (size_t)x) * 4u, &c, 4);
        }
    }
}

enum { TIMED_STRUCTURED = 0, TIMED_RANDOM = 1, TIMED_FLAT = 2, TIMED_NOP = 3 };

typedef struct TimedCtx {
    atomic_int calls;
    uint64_t delay_ns;
    int mode;
} TimedCtx;

static void timed_ctx_init(TimedCtx *t, int mode, uint64_t delay_ns) {
    atomic_init(&t->calls, 0);
    t->mode = mode;
    t->delay_ns = delay_ns;
}

static int timed_calls(const TimedCtx *t) {
    return atomic_load((atomic_int *)&t->calls);
}

static void spin_ns(uint64_t ns) {
    uint64_t start = mono_raw_ns();
    while (mono_raw_ns() - start < ns) {
    }
}

static int timed_render(void *vctx, int page_idx, int wpx, int hpx,
                        const bp_render_opts *opts, uint8_t *rgba_out) {
    (void)opts;
    TimedCtx *t = (TimedCtx *)vctx;
    atomic_fetch_add(&t->calls, 1);
    if (t->mode == TIMED_STRUCTURED) {
        fill_structured(rgba_out, page_idx, wpx, hpx);
    } else if (t->mode == TIMED_RANDOM) {
        fill_pattern(rgba_out, page_idx, wpx, hpx, NULL);
    } else if (t->mode == TIMED_FLAT) {
        size_t n = (size_t)wpx * (size_t)hpx * 4u;
        uint32_t c = 0xFF000000u | (uint32_t)page_idx;
        for (size_t i = 0; i < n; i += 4u) memcpy(rgba_out + i, &c, 4);
    }
    if (t->delay_ns) spin_ns(t->delay_ns);
    return 0;
}

/* Lossless storage: solid, <=16-colour, <=256-colour and >256-colour tiles,
 * including partial boundary tiles at odd dimensions, must decode bit-exactly
 * and retain far fewer bytes than the raw RGBA image. */
static void test_compact_tiles_exact(void) {
    const int W = 257, H = 193;
    const size_t raw = (size_t)W * (size_t)H * 4u;
    CHECK(raw < 256u * KIB); /* below the timing gate: deterministic lazy path */
    uint8_t *out = (uint8_t *)malloc(raw);
    uint8_t *expected = (uint8_t *)malloc(raw);
    CHECK(out != NULL && expected != NULL);
    fill_structured(expected, 7, W, H);

    TimedCtx t;
    timed_ctx_init(&t, TIMED_STRUCTURED, 0);
    bp_pagecache *slot = NULL;
    bp_pagecache_stats s;

    memset(out, 0xA5, raw);
    CHECK(bp_pagecache_render(&slot, 7, W, H, NULL, out, 8u * MIB,
                              timed_render, &t) == 0);
    CHECK(timed_calls(&t) == 1 && memcmp(out, expected, raw) == 0);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 0 && s.stores == 0);

    memset(out, 0xA5, raw);
    CHECK(bp_pagecache_render(&slot, 7, W, H, NULL, out, 8u * MIB,
                              timed_render, &t) == 0);
    CHECK(timed_calls(&t) == 2 && memcmp(out, expected, raw) == 0);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 1 && s.stores == 1 && s.bytes > 0);
    CHECK(s.bytes < raw * 3u / 4u); /* compact tiles, not raw pixels */
    check_invariants(slot, 8u * MIB);

    for (int pass = 0; pass < 3; pass++) {
        memset(out, 0xA5, raw);
        CHECK(bp_pagecache_render(&slot, 7, W, H, NULL, out, 8u * MIB,
                                  timed_render, &t) == 0);
        CHECK(timed_calls(&t) == 2);
        CHECK(memcmp(out, expected, raw) == 0);
    }
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.hits == 3);
    bp_pagecache_destroy(slot);

    /* Odd and minimal dimensions exercise every partial-tile path. */
    const int dims[][2] = {{33, 17}, {65, 33}, {1, 1}, {3, 65}};
    slot = NULL;
    RenderCtx pctx;
    ctx_init(&pctx);
    for (size_t i = 0; i < sizeof(dims) / sizeof(dims[0]); i++) {
        int w = dims[i][0], h = dims[i][1];
        CHECK((size_t)w * (size_t)h * 4u <= raw);
        exercise_distinct_key(&slot, &pctx, out, raw, (int)i, w, h, NULL,
                              8u * MIB, "partial tiles");
    }
    bp_pagecache_destroy(slot);
    free(out);
    free(expected);
}

/* Varied codec routes: alternating true-colour and palette tiles, a page of
 * only true-colour tiles, palette256 tiles, solid tiles at odd dimensions,
 * and the usual solid/palette/raw bands.  Each retained page must repeat
 * byte-exactly without calling the renderer, and the aggregate retained bytes
 * must stay well below raw RGBA for the whole set. */
static uint32_t varied_pixel(int page, int x, int y, int w, int h) {
    (void)w;
    int mode = page % 5;
    int tx = x / 32, ty = y / 32;
    if (mode == 0) {
        if (((tx + ty + page) & 1) == 0) {
            uint32_t idx = (uint32_t)((x / 3 + y / 5 + page) % 20);
            return 0xFF000000u | (idx * 0x00071325u); /* 20 colours: pal256 */
        }
        uint64_t m = mix64(((uint64_t)(uint32_t)page << 40) ^
                           ((uint64_t)y << 20) ^ (uint64_t)x);
        return 0xFF000000u | (uint32_t)m; /* >256 colours: raw */
    }
    if (mode == 1) {
        uint64_t m = mix64(((uint64_t)(uint32_t)page << 40) ^
                           ((uint64_t)y << 20) ^ (uint64_t)x);
        return 0xFF000000u | (uint32_t)m;
    }
    if (mode == 2) {
        uint32_t idx = (uint32_t)((x * 7 + y * 11 + (x / 4) * 3 + page) % 96);
        return 0xFF000000u | (idx * 0x00010203u); /* 96 colours: pal256 */
    }
    if (mode == 3) {
        uint32_t idx = (uint32_t)((tx * 5 + ty * 7 + page) % 31);
        return 0xFF000000u | (idx * 0x01030507u); /* solid per tile */
    }
    if (y * 4 < h) {
        uint32_t idx = (uint32_t)((tx + ty + page) % 7);
        return 0xFF000000u | (idx * 0x00010203u); /* solid tiles */
    }
    if (y * 2 < h) {
        uint32_t idx = (uint32_t)((x / 2 + y / 2 + page) % 12);
        return 0xFF000000u | (idx * 0x0015243Au); /* 12 colours: pal16 */
    }
    if (y * 4 < h * 3) {
        uint32_t idx = (uint32_t)((x * 3 + y * 5 + page) % 96);
        return 0xFF000000u | (idx * 0x00010203u); /* 96 colours: pal256 */
    }
    uint64_t m = mix64(((uint64_t)(uint32_t)page << 40) ^
                       ((uint64_t)y << 20) ^ (uint64_t)x);
    return 0xFF000000u | (uint32_t)m;
}

static void fill_varied(uint8_t *out, int page, int wpx, int hpx) {
    for (int y = 0; y < hpx; y++) {
        for (int x = 0; x < wpx; x++) {
            uint32_t c = varied_pixel(page, x, y, wpx, hpx);
            memcpy(out + ((size_t)y * (size_t)wpx + (size_t)x) * 4u, &c, 4);
        }
    }
}

typedef struct VariedCtx {
    atomic_int calls;
    uint64_t delay_ns;
} VariedCtx;

static int varied_calls(const VariedCtx *v) {
    return atomic_load((atomic_int *)&v->calls);
}

static int varied_render(void *vctx, int page_idx, int wpx, int hpx,
                         const bp_render_opts *opts, uint8_t *rgba_out) {
    (void)opts;
    VariedCtx *v = (VariedCtx *)vctx;
    atomic_fetch_add(&v->calls, 1);
    fill_varied(rgba_out, page_idx, wpx, hpx);
    if (v->delay_ns) spin_ns(v->delay_ns);
    return 0;
}

static void test_varied_tile_runs_exact(void) {
    enum { VW = 641, VH = 401, VPAGES = 5 };
    const size_t raw = (size_t)VW * (size_t)VH * 4u;
    const size_t budget = 16u * MIB;
    uint8_t *out = (uint8_t *)malloc(raw);
    uint8_t *expected = (uint8_t *)malloc(raw);
    CHECK(out != NULL && expected != NULL);
    VariedCtx vc;
    atomic_init(&vc.calls, 0);
    vc.delay_ns = 3000000ull; /* above the first-sight speculative store estimate */
    bp_pagecache *slot = NULL;
    bp_pagecache_stats s;
    size_t prev_bytes = 0;

    for (int page = 0; page < VPAGES; page++) {
        fill_varied(expected, page, VW, VH);
        memset(out, 0xA5, raw);
        CHECK(bp_pagecache_render(&slot, page, VW, VH, NULL, out, budget,
                                  varied_render, &vc) == 0);
        CHECK(varied_calls(&vc) == page + 1);
        CHECK(memcmp(out, expected, raw) == 0);
        bp_pagecache_get_stats(slot, &s);
        CHECK(s.entries == (size_t)page + 1 && s.stores == (size_t)page + 1);
        CHECK(s.bytes > prev_bytes);
        prev_bytes = s.bytes;
        for (int rep = 0; rep < 2; rep++) {
            memset(out, 0x5A, raw);
            CHECK(bp_pagecache_render(&slot, page, VW, VH, NULL, out, budget,
                                      varied_render, &vc) == 0);
            CHECK(varied_calls(&vc) == page + 1);
            CHECK(memcmp(out, expected, raw) == 0);
        }
        check_invariants(slot, budget);
    }
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.hits == VPAGES * 2u);
    CHECK(s.bytes < (size_t)VPAGES * raw); /* compact pages are not raw RGBA */
    bp_pagecache_destroy(slot);
    free(out);
    free(expected);
    (void)prev_bytes;
}

/* Opaque true-colour tiles (every alpha byte 255, more than 256 colours) are
 * retained as RGB24: the repeat must be byte-exact and the page must take
 * clearly less than RGBA. */
static void test_opaque_raw_tiles_compact(void) {
    enum { OW = 641, OH = 401 };
    const size_t raw = (size_t)OW * (size_t)OH * 4u;
    const size_t budget = 16u * MIB;
    uint8_t *out = (uint8_t *)malloc(raw);
    uint8_t *expected = (uint8_t *)malloc(raw);
    CHECK(out != NULL && expected != NULL);
    if (!out || !expected) {
        free(out);
        free(expected);
        return;
    }
    fill_varied(expected, 1, OW, OH); /* mode 1: opaque, >256 colours per tile */
    VariedCtx vc;
    atomic_init(&vc.calls, 0);
    vc.delay_ns = 3000000ull;
    bp_pagecache *slot = NULL;
    bp_pagecache_stats s;
    memset(out, 0xA5, raw);
    CHECK(bp_pagecache_render(&slot, 1, OW, OH, NULL, out, budget,
                              varied_render, &vc) == 0);
    CHECK(memcmp(out, expected, raw) == 0);
    memset(out, 0x5A, raw);
    CHECK(bp_pagecache_render(&slot, 1, OW, OH, NULL, out, budget,
                              varied_render, &vc) == 0);
    CHECK(varied_calls(&vc) == 1);
    CHECK(memcmp(out, expected, raw) == 0);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 1 && s.hits == 1);
    CHECK(s.bytes < raw * 4u / 5u); /* RGB24 tiles, not RGBA */
    check_invariants(slot, budget);
    bp_pagecache_destroy(slot);
    free(out);
    free(expected);
}

/* Large images are timed: a clearly expensive first render is retained at
 * once and the repeat is a hit; a render near the store/re-render crossover
 * is retained by the second call at the latest; a no-op cheap render is never
 * retained, even when repeated. */
static void test_cost_gated_admission(void) {
    const int W = 640, H = 400; /* 1,024,000 bytes, above the 256 KiB gate */
    const size_t raw = (size_t)W * (size_t)H * 4u;
    uint8_t *out = (uint8_t *)malloc(raw);
    uint8_t *expected = (uint8_t *)malloc(raw);
    CHECK(out != NULL && expected != NULL);
    const size_t budget = 16u * MIB;
    bp_pagecache_stats s;

    /* Expensive first sighting: 3 ms of forced work exceeds the speculative
     * threshold (~1.26 ms for this image), so it is stored on the first call. */
    fill_structured(expected, 1, W, H);
    TimedCtx slow;
    timed_ctx_init(&slow, TIMED_STRUCTURED, 3000000ull);
    bp_pagecache *slot = NULL;
    memset(out, 0xA5, raw);
    CHECK(bp_pagecache_render(&slot, 1, W, H, NULL, out, budget,
                              timed_render, &slow) == 0);
    CHECK(timed_calls(&slow) == 1 && memcmp(out, expected, raw) == 0);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 1 && s.stores == 1 && s.hits == 0);
    CHECK(s.bytes > 0 && s.bytes < raw);
    check_invariants(slot, budget);

    for (int pass = 0; pass < 2; pass++) {
        memset(out, 0xA5, raw);
        CHECK(bp_pagecache_render(&slot, 1, W, H, NULL, out, budget,
                                  timed_render, &slow) == 0);
        CHECK(timed_calls(&slow) == 1 && memcmp(out, expected, raw) == 0);
    }
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.hits == 2 && s.stores == 1);
    bp_pagecache_destroy(slot);

    /* Mid-cost render (0.7 ms): below the speculative threshold but above
     * the compact-store estimate (~0.36 ms), so it must be cached by the
     * second call at the latest and serve the third without rendering. */
    TimedCtx mid;
    timed_ctx_init(&mid, TIMED_FLAT, 700000ull);
    slot = NULL;
    memset(out, 0xA5, raw);
    CHECK(bp_pagecache_render(&slot, 2, W, H, NULL, out, budget,
                              timed_render, &mid) == 0);
    memcpy(expected, out, raw);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries <= 1);
    memset(out, 0xA5, raw);
    CHECK(bp_pagecache_render(&slot, 2, W, H, NULL, out, budget,
                              timed_render, &mid) == 0);
    CHECK(memcmp(out, expected, raw) == 0);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 1 && s.stores == 1);
    int calls_after_store = timed_calls(&mid);
    CHECK(calls_after_store <= 2);
    memset(out, 0xA5, raw);
    CHECK(bp_pagecache_render(&slot, 2, W, H, NULL, out, budget,
                              timed_render, &mid) == 0);
    CHECK(timed_calls(&mid) == calls_after_store);
    CHECK(memcmp(out, expected, raw) == 0);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.hits >= 1);
    bp_pagecache_destroy(slot);

    /* Cheap large renders: no-op callback (measured in nanoseconds) repeated
     * and one-off must never pay a store, even though the image is large. */
    TimedCtx cheap;
    timed_ctx_init(&cheap, TIMED_NOP, 0);
    slot = NULL;
    for (int i = 0; i < 32; i++) {
        CHECK(bp_pagecache_render(&slot, i, W, H, NULL, out, budget,
                                  timed_render, &cheap) == 0);
    }
    for (int i = 0; i < 4; i++) {
        CHECK(bp_pagecache_render(&slot, 77, W, H, NULL, out, budget,
                                  timed_render, &cheap) == 0);
    }
    CHECK(timed_calls(&cheap) == 36);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 0 && s.stores == 0 && s.bytes == 0 && s.charged_bytes == 0);
    CHECK(s.hits == 0);
    bp_pagecache_destroy(slot);
    free(out);
    free(expected);
}

/* Adversarial no-reuse: one-off expensive large pages fill only the budget
 * (~2 entries) and consecutive eviction without reuse stops further
 * speculative encodings; a real hit resets that signal.  One-off cheap renders
 * of any image size retain nothing. */
static void test_adversarial_no_reuse(void) {
    const int W = 512, H = 256; /* 524,288 bytes */
    const size_t raw = (size_t)W * (size_t)H * 4u;
    const size_t budget = 1250000u; /* holds two incompressible compact pages */
    uint8_t *out = (uint8_t *)malloc(raw);
    CHECK(out != NULL);
    bp_pagecache_stats s;

    TimedCtx t;
    timed_ctx_init(&t, TIMED_RANDOM, 1400000ull); /* > spec threshold (~1.13 ms) */
    bp_pagecache *slot = NULL;
    for (int page = 0; page < 8; page++) {
        memset(out, 0xA5, raw);
        CHECK(bp_pagecache_render(&slot, page, W, H, NULL, out, budget,
                                  timed_render, &t) == 0);
        CHECK(timed_calls(&t) == page + 1);
        expect_output(out, page, W, H, NULL, "no-reuse page");
    }
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 2 && s.stores == 4 && s.evictions == 2 && s.hits == 0);
    CHECK(s.charged_bytes <= budget && s.bytes <= s.charged_bytes);
    CHECK(timed_calls(&t) == 8);

    /* A hit on a retained page resets scan resistance; the next expensive
     * unseen page may be stored again (evicting the least recently used). */
    memset(out, 0xA5, raw);
    CHECK(bp_pagecache_render(&slot, 2, W, H, NULL, out, budget,
                              timed_render, &t) == 0);
    CHECK(timed_calls(&t) == 8);
    expect_output(out, 2, W, H, NULL, "no-reuse hit");
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.hits == 1);

    memset(out, 0xA5, raw);
    CHECK(bp_pagecache_render(&slot, 8, W, H, NULL, out, budget,
                              timed_render, &t) == 0);
    CHECK(timed_calls(&t) == 9);
    expect_output(out, 8, W, H, NULL, "post-hit page");
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 2 && s.stores == 5 && s.evictions == 3);
    CHECK(s.charged_bytes <= budget);
    bp_pagecache_destroy(slot);

    /* Cheap one-off scan over large keys: no entry, allocation or charge. */
    TimedCtx cheap;
    timed_ctx_init(&cheap, TIMED_NOP, 0);
    slot = NULL;
    for (int i = 0; i < 400; i++) {
        CHECK(bp_pagecache_render(&slot, 1000 + i, W, H, NULL, out, 4u * MIB,
                                  timed_render, &cheap) == 0);
    }
    CHECK(timed_calls(&cheap) == 400);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 0 && s.stores == 0 && s.bytes == 0 && s.charged_bytes == 0);
    bp_pagecache_destroy(slot);
    free(out);
}

/* ==================== Microbenchmark ==================== */

static double now_ns(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* A deliberately non-trivial synthetic renderer: a serial xorshift/multiply
 * chain per RGBA word, so the callback does real per-pixel work rather than
 * just another memcpy.  This measures cache overhead/reuse in the module, not
 * PDF rasterisation speed. */
static int heavy_render(void *vctx, int page_idx, int wpx, int hpx,
                        const bp_render_opts *opts, uint8_t *rgba_out) {
    (void)opts;
    RenderCtx *ctx = (RenderCtx *)vctx;
    atomic_fetch_add(&ctx->calls, 1);
    size_t words = (size_t)wpx * (size_t)hpx;
    uint32_t s = (uint32_t)page_idx * 2654435761u + 0x9E3779B9u;
    for (size_t i = 0; i < words; i++) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        uint32_t v = (s + (uint32_t)i) * 2246822519u;
        memcpy(rgba_out + i * 4u, &v, sizeof(v));
    }
    return 0;
}

static int light_render(void *vctx, int page_idx, int wpx, int hpx,
                        const bp_render_opts *opts, uint8_t *rgba_out) {
    (void)page_idx;
    (void)wpx;
    (void)hpx;
    (void)opts;
    (void)rgba_out;
    RenderCtx *ctx = (RenderCtx *)vctx;
    atomic_fetch_add(&ctx->calls, 1);
    return 0;
}

static void test_benchmark(void) {
    uint8_t *buf = (uint8_t *)malloc(BENCH_BYTES);
    CHECK(buf != NULL);

    /* Uncached synthetic render: the baseline that a cache hit avoids. */
    RenderCtx heavy;
    ctx_init(&heavy);
    for (int i = 0; i < 4; i++) {
        CHECK(heavy_render(&heavy, 0, BENCH_W, BENCH_H, NULL, buf) == 0);
    }
    double t0 = now_ns();
    for (int i = 0; i < BENCH_RENDER_ITERS; i++) {
        CHECK(heavy_render(&heavy, 0, BENCH_W, BENCH_H, NULL, buf) == 0);
    }
    double t1 = now_ns();
    double uncached_ns = (t1 - t0) / (double)BENCH_RENDER_ITERS;

    /* Populate: an expensive large render may be retained on first sighting
     * (cost gate) or on the repeat; by the third call the cache must hit. */
    RenderCtx hit_ctx;
    ctx_init(&hit_ctx);
    bp_pagecache *slot = NULL;
    bp_pagecache_stats s;
    for (int i = 0; i < 8; i++) {
        CHECK(bp_pagecache_render(&slot, 0, BENCH_W, BENCH_H, NULL, buf,
                                  BENCH_BUDGET, heavy_render, &hit_ctx) == 0);
        if (slot != NULL) {
            bp_pagecache_get_stats(slot, &s);
            if (s.hits > 0) break;
        }
    }
    CHECK(calls_now(&hit_ctx) <= 4);
    CHECK(slot != NULL);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 1 && s.stores == 1 && s.hits >= 1 && s.bytes > 0);

    /* Warm the hit path, then time pure cache hits (lookup + pinned tile decode). */
    for (int i = 0; i < 8; i++) {
        CHECK(bp_pagecache_render(&slot, 0, BENCH_W, BENCH_H, NULL, buf,
                                  BENCH_BUDGET, heavy_render, &hit_ctx) == 0);
    }
    int populate_calls = calls_now(&hit_ctx);
    uint64_t sink = 0;
    t0 = now_ns();
    for (int i = 0; i < BENCH_HIT_ITERS; i++) {
        CHECK(bp_pagecache_render(&slot, 0, BENCH_W, BENCH_H, NULL, buf,
                                  BENCH_BUDGET, heavy_render, &hit_ctx) == 0);
        sink += buf[(size_t)i * 131u % BENCH_BYTES];
    }
    t1 = now_ns();
    double hit_ns = (t1 - t0) / (double)BENCH_HIT_ITERS;
    CHECK(calls_now(&hit_ctx) == populate_calls);
    CHECK(sink != UINT64_MAX);
    double speedup = uncached_ns / hit_ns;
    printf("benchmark (synthetic callback, %dx%d): uncached render %.1f us/call, "
           "cache hit %.1f us/call (%.2fx faster, hit is %.2f%% of a render)\n",
           BENCH_W, BENCH_H, uncached_ns / 1000.0, hit_ns / 1000.0, speedup,
           100.0 * hit_ns / uncached_ns);
    CHECK(hit_ns > 0.0 && uncached_ns > 0.0);
    if (!PC_TSAN) CHECK(speedup > 1.5); /* TSan slows the pinned decode path far more */
    bp_pagecache_destroy(slot);
    slot = NULL;

    /* One-off workload: 50k distinct keys, each rendered once.  The callback
     * is intentionally trivial so any pixel copy would dominate.  Every key is
     * unique, so admission must never store an entry. */
    RenderCtx one;
    ctx_init(&one);
    int before = calls_now(&one);
    t0 = now_ns();
    for (int i = 0; i < BENCH_ONEOFF_ITERS; i++) {
        CHECK(light_render(&one, i, 32, 32, NULL, buf) == 0);
    }
    t1 = now_ns();
    double one_direct_ns = (t1 - t0) / (double)BENCH_ONEOFF_ITERS;
    CHECK(calls_now(&one) == before + BENCH_ONEOFF_ITERS);

    ctx_init(&one);
    bp_pagecache_get_stats(slot, &s);
    t0 = now_ns();
    for (int i = 0; i < BENCH_ONEOFF_ITERS; i++) {
        CHECK(bp_pagecache_render(&slot, i, 32, 32, NULL, buf, 64u * MIB,
                                  light_render, &one) == 0);
    }
    t1 = now_ns();
    double one_cached_ns = (t1 - t0) / (double)BENCH_ONEOFF_ITERS;
    CHECK(slot != NULL);
    CHECK(calls_now(&one) == BENCH_ONEOFF_ITERS);
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.entries == 0 && s.bytes == 0 && s.charged_bytes == 0);
    CHECK(s.stores == 0 && s.hits == 0);
    printf("benchmark (one-off, %d distinct keys): first-render admission %.1f ns/call "
           "vs direct callback %.1f ns/call; entries=%zu bytes=%zu\n",
           BENCH_ONEOFF_ITERS, one_cached_ns, one_direct_ns, s.entries, s.bytes);

    /* Giant page: even after the cache exists, an 8192x8192 image bypasses
     * the slot, keys, lock and allocator entirely. */
    RenderCtx giant;
    ctx_init(&giant);
    t0 = now_ns();
    for (int i = 0; i < BENCH_ONEOFF_ITERS; i++) {
        CHECK(light_render(&giant, i, 8192, 8192, NULL, buf) == 0);
    }
    t1 = now_ns();
    double giant_direct_ns = (t1 - t0) / (double)BENCH_ONEOFF_ITERS;

    bp_pagecache_get_stats(slot, &s);
    size_t stores_before = s.stores;
    t0 = now_ns();
    for (int i = 0; i < BENCH_ONEOFF_ITERS; i++) {
        CHECK(bp_pagecache_render(&slot, i, 8192, 8192, NULL, buf, 64u * MIB,
                                  light_render, &giant) == 0);
    }
    t1 = now_ns();
    double giant_cached_ns = (t1 - t0) / (double)BENCH_ONEOFF_ITERS;
    bp_pagecache_get_stats(slot, &s);
    CHECK(s.stores == stores_before && s.entries == 0 && s.charged_bytes == 0);
    CHECK(calls_now(&giant) == 2 * BENCH_ONEOFF_ITERS);
    printf("benchmark (giant 8192x8192 bypass): %.1f ns/call vs direct callback "
           "%.1f ns/call; no entry stored\n", giant_cached_ns, giant_direct_ns);

    bp_pagecache_destroy(slot);
    free(buf);
}

int main(void) {
    test_budget_policy();
    test_lazy_giant_and_failure_bypass();
    test_exact_keys();
    test_budget_lru_and_trim();
    test_entry_cap();
    test_concurrency();
    test_compact_tiles_exact();
    test_varied_tile_runs_exact();
    test_opaque_raw_tiles_compact();
    test_cost_gated_admission();
    test_adversarial_no_reuse();
    test_benchmark();
    printf("pagecache: PASS\n");
    return 0;
}
