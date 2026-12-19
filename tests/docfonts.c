/* SPDX-License-Identifier: AGPL-3.0-only */
/* Unit test for the document decoded-font-program cache (bp_docfonts.c).
 *
 * It builds a small in-memory PDF whose embedded font streams are Flate
 * compressed, then exercises the real bp_open_memory / bp_load_obj /
 * bp_decode_stream path:
 *   1. lazy creation and the first miss,
 *   2. repeated hits returning one immutable program without re-decoding,
 *   3. LRU eviction under byte and entry limits,
 *   4. eviction while an active arena still holds its own reference,
 *   5. per-entry bypass and zero-limit bypass,
 *   6. concurrent acquire/release with an undersized cache,
 *   7. cached-hit overhead against a real uncached Flate decode.
 *
 * It exits non-zero on the first failed requirement. With the optional
 * `make test-docfonts` target applied it runs from the top of the tree. To
 * link by hand, use the archive and the same optional libraries it was built
 * with, for example:
 *   cc -std=c11 -O2 -Iinclude -Isrc tests/docfonts.c \
 *      build/libkret_pdf_engine.a -lz -lm -lpthread \
 *      $(pkg-config --libs freetype2 libopenjp2 jbig2dec) -o build/docfonts_test
 */
#include "bp_docfonts.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <time.h>
#include <zlib.h>

#define STREAM_COUNT 4
#define FIRST_STREAM_OBJ 3
#define BROKEN_STREAM_OBJ (FIRST_STREAM_OBJ + STREAM_COUNT)
#define PDF_OBJECT_COUNT BROKEN_STREAM_OBJ

#define NTHREADS 8
#define THREAD_LOOPS 120
#define HIT_ITERS 50000
#define DECODE_ITERS 64
#define BYPASS_ITERS 32

typedef struct {
    int obj_num;
    size_t len;
    uint64_t hash;
} stream_spec;

static stream_spec g_specs[STREAM_COUNT];

#define REQUIRE(cond)                                                          \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "docfonts test: FAIL at %s:%d: %s\n", __FILE__,    \
                    __LINE__, #cond);                                          \
            exit(1);                                                           \
        }                                                                      \
    } while (0)

typedef struct {
    uint8_t *p;
    size_t len;
    size_t cap;
} byte_buf;

static void buf_append(byte_buf *b, const void *src, size_t n) {
    if (b->len + n > b->cap) {
        size_t ncap = b->cap ? b->cap : 1024u;
        while (ncap < b->len + n) ncap *= 2u;
        uint8_t *np = (uint8_t *)realloc(b->p, ncap);
        REQUIRE(np != NULL);
        b->p = np;
        b->cap = ncap;
    }
    memcpy(b->p + b->len, src, n);
    b->len += n;
}

static void buf_printf(byte_buf *b, const char *fmt, ...) {
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    REQUIRE(n >= 0 && (size_t)n < sizeof(tmp));
    buf_append(b, tmp, (size_t)n);
}

static uint64_t rng_next(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static uint64_t hash_bytes(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static double now_ns(void) {
    struct timespec ts;
    REQUIRE(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static bp_docfonts_stats get_stats(bp_doc *doc) {
    bp_docfonts_stats s;
    memset(&s, 0xa5, sizeof(s));
    bp_docfonts_get_stats(doc, &s);
    return s;
}

static void check_invariants(const bp_docfonts_stats *s) {
    REQUIRE(s->hits + s->misses == s->requests);
    REQUIRE(s->entries <= s->max_entries);
    REQUIRE(s->bytes <= s->max_bytes);
    REQUIRE(s->payload_bytes <= s->bytes);
    REQUIRE(s->peak_bytes >= s->bytes);
    REQUIRE(s->peak_entries >= s->entries);
    REQUIRE(s->decodes >= s->insertions);
    REQUIRE(s->bypasses <= s->decodes);
}

static void verify_program(const bp_font_program *p, const stream_spec *sp) {
    REQUIRE(p != NULL);
    size_t len = 0;
    const uint8_t *data = bp_font_program_data(p, &len);
    REQUIRE(data != NULL);
    REQUIRE(len == sp->len);
    REQUIRE(bp_font_program_size(p) == sp->len);
    REQUIRE(bp_font_program_object(p) == sp->obj_num);
    REQUIRE(hash_bytes(data, len) == sp->hash);
}

static bp_val *load_stream(bp_doc *doc, bp_arena *arena, int obj_num) {
    bp_val *v = bp_load_obj(doc, arena, obj_num);
    REQUIRE(v != NULL);
    REQUIRE(v->type == BP_VAL_STREAM);
    REQUIRE(v->u.stream.obj_num == obj_num);
    return v;
}

/* Mimics one navigation: a short-lived arena resolves the stream, acquires the
 * program, and the arena is freed before the program is used. This is safe
 * because the returned reference, not the arena, owns the program bytes. */
static bp_font_program *acquire_obj(bp_doc *doc, const stream_spec *sp, bool *from_cache) {
    bp_arena arena;
    bp_arena_init(&arena, 8u * 1024u);
    bp_val *v = load_stream(doc, &arena, sp->obj_num);
    bp_font_program *p = bp_docfonts_program_acquire(doc, &arena, v, from_cache);
    bp_arena_free(&arena);
    return p;
}

/* Generates deterministic pseudo-font bytes, compresses each with Flate and
 * records the expected decoded length and hash. */
static void make_stream_payloads(uint8_t *comp[STREAM_COUNT],
                                 size_t comp_len[STREAM_COUNT]) {
    static const size_t sizes[STREAM_COUNT] = {
        128u * 1024u, 128u * 1024u, 128u * 1024u, 512u * 1024u
    };
    for (int i = 0; i < STREAM_COUNT; i++) {
        size_t len = sizes[i];
        uint8_t *raw = (uint8_t *)malloc(len);
        REQUIRE(raw != NULL);
        uint64_t state = 0x9e3779b97f4a7c15ULL ^ ((uint64_t)(i + 1) * 0xd1b54a32d192ed03ULL);
        for (size_t j = 0; j < len; j++) raw[j] = (uint8_t)(rng_next(&state) >> 56);
        /* Give each program a recognizable font-like first word as well. */
        raw[0] = 0x00;
        raw[1] = 0x01;
        raw[2] = 0x00;
        raw[3] = 0x00;
        g_specs[i].obj_num = FIRST_STREAM_OBJ + i;
        g_specs[i].len = len;
        g_specs[i].hash = hash_bytes(raw, len);

        uLongf bound = compressBound((uLong)len);
        uint8_t *z = (uint8_t *)malloc(bound ? (size_t)bound : 1u);
        REQUIRE(z != NULL);
        uLongf zlen = bound;
        int zrc = compress2(z, &zlen, raw, (uLong)len, Z_BEST_SPEED);
        REQUIRE(zrc == Z_OK);
        free(raw);
        comp[i] = z;
        comp_len[i] = (size_t)zlen;
    }
}

/* Minimal valid PDF for bp_open_memory: catalog, pages root with /Count, four
 * Flate font-program streams, and one stream whose Flate data is corrupt. */
static uint8_t *build_pdf(uint8_t *comp[STREAM_COUNT],
                          const size_t comp_len[STREAM_COUNT], size_t *pdf_len) {
    byte_buf b = {0};
    size_t offsets[PDF_OBJECT_COUNT + 1];
    memset(offsets, 0, sizeof(offsets));
    static const char header[] = "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n";
    buf_append(&b, header, sizeof(header) - 1u);

    offsets[1] = b.len;
    buf_printf(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    offsets[2] = b.len;
    buf_printf(&b, "2 0 obj\n<< /Type /Pages /Kids [] /Count 1 >>\nendobj\n");

    for (int i = 0; i < STREAM_COUNT; i++) {
        int obj = FIRST_STREAM_OBJ + i;
        offsets[obj] = b.len;
        buf_printf(&b,
                   "%d 0 obj\n<< /Length %zu /Filter /FlateDecode /Length1 %zu >>\nstream\n",
                   obj, comp_len[i], g_specs[i].len);
        buf_append(&b, comp[i], comp_len[i]);
        static const char stream_end[] = "\nendstream\nendobj\n";
        buf_append(&b, stream_end, sizeof(stream_end) - 1u);
    }

    offsets[BROKEN_STREAM_OBJ] = b.len;
    buf_printf(&b,
               "%d 0 obj\n<< /Length 8 /Filter /FlateDecode >>\nstream\nnotzlib!\nendstream\nendobj\n",
               BROKEN_STREAM_OBJ);

    size_t xref_off = b.len;
    buf_printf(&b, "xref\n0 %d\n0000000000 65535 f \n", PDF_OBJECT_COUNT + 1);
    for (int i = 1; i <= PDF_OBJECT_COUNT; i++) {
        buf_printf(&b, "%010zu 00000 n \n", offsets[i]);
    }
    buf_printf(&b, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
               PDF_OBJECT_COUNT + 1, xref_off);
    *pdf_len = b.len;
    return b.p;
}

typedef struct {
    bp_doc *doc;
    _Atomic int *start;
    _Atomic int *failures;
    int id;
} worker_arg;

static void *cache_worker(void *opaque) {
    worker_arg *a = (worker_arg *)opaque;
    while (!atomic_load_explicit(a->start, memory_order_acquire)) {
        /* Wait until every worker exists so the cache is hammered concurrently. */
    }
    int bad = 0;
    for (int i = 0; i < THREAD_LOOPS; i++) {
        int idx = (i + a->id) % 3; /* only the three 128 KiB streams */
        bp_arena arena;
        bp_arena_init(&arena, 4u * 1024u);
        bp_val *v = bp_load_obj(a->doc, &arena, g_specs[idx].obj_num);
        if (!v || v->type != BP_VAL_STREAM) {
            bad = 1;
            bp_arena_free(&arena);
            continue;
        }
        bool from_cache = false;
        bp_font_program *p = bp_docfonts_program_acquire(a->doc, &arena, v, &from_cache);
        if (!p) {
            bad = 1;
            bp_arena_free(&arena);
            continue;
        }
        size_t n = 0;
        const uint8_t *data = bp_font_program_data(p, &n);
        if (!data || n != g_specs[idx].len ||
            bp_font_program_object(p) != g_specs[idx].obj_num ||
            hash_bytes(data, n) != g_specs[idx].hash) {
            bad = 1;
        }
        bp_font_program_release(p);
        bp_arena_free(&arena);
    }
    if (bad) atomic_fetch_add_explicit(a->failures, 1, memory_order_relaxed);
    return NULL;
}

static void test_threads(bp_doc *doc, size_t charge) {
    REQUIRE(bp_docfonts_set_limits(doc, 2u * charge, charge, 8u));
    bp_docfonts_stats before = get_stats(doc);
    _Atomic int start = 0;
    _Atomic int failures = 0;
    pthread_t threads[NTHREADS];
    worker_arg args[NTHREADS];
    for (int i = 0; i < NTHREADS; i++) {
        args[i].doc = doc;
        args[i].start = &start;
        args[i].failures = &failures;
        args[i].id = i;
        REQUIRE(pthread_create(&threads[i], NULL, cache_worker, &args[i]) == 0);
    }
    atomic_store_explicit(&start, 1, memory_order_release);
    for (int i = 0; i < NTHREADS; i++) REQUIRE(pthread_join(threads[i], NULL) == 0);
    REQUIRE(atomic_load_explicit(&failures, memory_order_relaxed) == 0);

    bp_docfonts_stats s = get_stats(doc);
    check_invariants(&s);
    REQUIRE(s.entries <= 2u);
    REQUIRE(s.bytes <= 2u * charge);
    REQUIRE(s.requests > before.requests);
    REQUIRE(s.decodes > before.decodes);
    REQUIRE(s.hits > before.hits);
    REQUIRE(s.misses > before.misses);
    REQUIRE(s.evictions > before.evictions);
    printf("threads: %d x %d loops, requests=%llu hits=%llu misses=%llu decodes=%llu "
           "evictions=%llu entries=%zu bytes=%zu/%zu\n",
           NTHREADS, THREAD_LOOPS, (unsigned long long)s.requests,
           (unsigned long long)s.hits, (unsigned long long)s.misses,
           (unsigned long long)s.decodes, (unsigned long long)s.evictions,
           s.entries, s.bytes, s.max_bytes);
}

int main(void) {
    uint8_t *comp[STREAM_COUNT] = {0};
    size_t comp_len[STREAM_COUNT] = {0};
    make_stream_payloads(comp, comp_len);
    size_t pdf_len = 0;
    uint8_t *pdf = build_pdf(comp, comp_len, &pdf_len);
    for (int i = 0; i < STREAM_COUNT; i++) {
        free(comp[i]);
        comp[i] = NULL;
    }

    char err[256] = {0};
    bp_doc *doc = bp_open_memory(pdf, pdf_len, err, sizeof(err));
    REQUIRE(doc != NULL);

    /* ---- 1. Laziness, first miss, and immutable reuse (hits). ---- */
    bp_docfonts_stats s = get_stats(doc);
    REQUIRE(doc->docfonts == NULL); /* stats did not allocate the cache */
    REQUIRE(s.requests == 0 && s.hits == 0 && s.misses == 0 && s.decodes == 0);
    REQUIRE(s.entries == 0 && s.bytes == 0 && s.peak_bytes == 0);
    REQUIRE(s.max_bytes >= s.max_entry_bytes && s.max_entry_bytes > 0);
    REQUIRE(s.max_entries > 0);
    check_invariants(&s);

    bool from_cache = true;
    bp_font_program *pa = acquire_obj(doc, &g_specs[0], &from_cache);
    REQUIRE(pa != NULL);
    REQUIRE(!from_cache);
    verify_program(pa, &g_specs[0]);
    s = get_stats(doc);
    REQUIRE(doc->docfonts != NULL); /* created by the first acquire */
    REQUIRE(s.requests == 1 && s.hits == 0 && s.misses == 1);
    REQUIRE(s.decodes == 1 && s.decode_failures == 0);
    REQUIRE(s.insertions == 1 && s.evictions == 0 && s.bypasses == 0);
    REQUIRE(s.entries == 1 && s.payload_bytes == g_specs[0].len);
    REQUIRE(s.bytes > g_specs[0].len); /* full charge includes the program object */
    REQUIRE(s.peak_bytes == s.bytes && s.peak_entries == 1);
    size_t chargeA = s.bytes;
    check_invariants(&s);
    bp_font_program_release(pa);

    bool all_cached = true;
    bp_font_program *same = NULL;
    for (int i = 0; i < 100; i++) {
        bool fc = false;
        bp_font_program *p = acquire_obj(doc, &g_specs[0], &fc);
        REQUIRE(p != NULL);
        if (i == 0) {
            same = p;
            verify_program(p, &g_specs[0]);
        } else {
            REQUIRE(p == same); /* the cache kept the exact immutable object */
        }
        if (!fc) all_cached = false;
        bp_font_program_release(p);
    }
    REQUIRE(all_cached);
    s = get_stats(doc);
    REQUIRE(s.requests == 101 && s.hits == 100 && s.misses == 1);
    REQUIRE(s.decodes == 1 && s.insertions == 1 && s.evictions == 0);
    REQUIRE(s.entries == 1 && s.bytes == chargeA);
    check_invariants(&s);

    /* A corrupt stream is a miss, fails to decode, and does not disturb A. */
    bp_arena broken_arena;
    bp_arena_init(&broken_arena, 4u * 1024u);
    bp_val *broken = load_stream(doc, &broken_arena, BROKEN_STREAM_OBJ);
    bool broken_cached = true;
    bp_font_program *bad = bp_docfonts_program_acquire(doc, &broken_arena, broken,
                                                       &broken_cached);
    REQUIRE(bad == NULL);
    REQUIRE(!broken_cached);
    bp_arena_free(&broken_arena);
    s = get_stats(doc);
    REQUIRE(s.requests == 102 && s.hits == 100 && s.misses == 2);
    REQUIRE(s.decode_failures == 1 && s.decodes == 1);
    REQUIRE(s.entries == 1 && s.bytes == chargeA);
    check_invariants(&s);

    /* Two refs to one cached program stay valid across releases; a third
     * retain/release pair exercises the public retain path. */
    bp_font_program *r1 = acquire_obj(doc, &g_specs[0], &from_cache);
    REQUIRE(r1 == same && from_cache);
    bp_font_program_retain(r1);
    verify_program(r1, &g_specs[0]);
    bp_font_program_release(r1);
    verify_program(r1, &g_specs[0]);
    bp_font_program_release(r1);

    /* ---- 2. LRU eviction under a two-entry byte budget. ---- */
    REQUIRE(bp_docfonts_set_limits(doc, 2u * chargeA, chargeA, 8u));
    s = get_stats(doc);
    REQUIRE(s.entries == 1 && s.bytes == chargeA && s.evictions == 0);
    check_invariants(&s);

    bp_font_program *pb = acquire_obj(doc, &g_specs[1], &from_cache);
    REQUIRE(pb != NULL && !from_cache);
    verify_program(pb, &g_specs[1]);
    bp_font_program_release(pb);
    s = get_stats(doc);
    REQUIRE(s.entries == 2 && s.bytes == 2u * chargeA);
    REQUIRE(s.evictions == 0);
    check_invariants(&s);

    /* Touch A so B becomes the least recently used entry. */
    pa = acquire_obj(doc, &g_specs[0], &from_cache);
    REQUIRE(pa == same && from_cache);
    bp_font_program_release(pa);

    uint64_t ev_before = s.evictions;
    bp_font_program *pc = acquire_obj(doc, &g_specs[2], &from_cache);
    REQUIRE(pc != NULL && !from_cache);
    verify_program(pc, &g_specs[2]);
    bp_font_program_release(pc);
    s = get_stats(doc);
    REQUIRE(s.entries == 2 && s.bytes == 2u * chargeA);
    REQUIRE(s.evictions == ev_before + 1); /* B was evicted, A survived */
    check_invariants(&s);

    /* A still hits; B misses and its insertion evicts the LRU entry (C). */
    pa = acquire_obj(doc, &g_specs[0], &from_cache);
    REQUIRE(pa == same && from_cache);
    bp_font_program_release(pa);
    ev_before = s.evictions;
    pb = acquire_obj(doc, &g_specs[1], &from_cache);
    REQUIRE(pb != NULL && !from_cache);
    verify_program(pb, &g_specs[1]);
    bp_font_program_release(pb);
    s = get_stats(doc);
    REQUIRE(s.entries == 2 && s.bytes == 2u * chargeA);
    REQUIRE(s.evictions == ev_before + 1); /* C was the LRU entry */
    check_invariants(&s);

    /* ---- 3. Eviction while an active arena holds its own reference. ---- */
    /* Cache order is [A, B] (A oldest). This acquire makes it [B, A] and keeps
     * the returned reference in a still-live arena. */
    bp_arena active_arena;
    bp_arena_init(&active_arena, 8u * 1024u);
    bp_val *active_stream = load_stream(doc, &active_arena, g_specs[0].obj_num);
    bool fc = false;
    bp_font_program *heldA = bp_docfonts_program_acquire(doc, &active_arena,
                                                         active_stream, &fc);
    REQUIRE(heldA == same && fc);
    verify_program(heldA, &g_specs[0]);

    /* Shrinking to one entry evicts B; A stays cached and heldA is unaffected. */
    ev_before = get_stats(doc).evictions;
    REQUIRE(bp_docfonts_set_limits(doc, chargeA, chargeA, 8u));
    s = get_stats(doc);
    REQUIRE(s.entries == 1 && s.bytes == chargeA);
    REQUIRE(s.evictions == ev_before + 1);
    verify_program(heldA, &g_specs[0]);

    /* C's insertion now evicts A itself. The arena reference must keep the
     * decoded bytes alive and unchanged after the entry has left the cache. */
    ev_before = s.evictions;
    pc = acquire_obj(doc, &g_specs[2], &from_cache);
    REQUIRE(pc != NULL && !from_cache);
    verify_program(pc, &g_specs[2]);
    bp_font_program_release(pc);
    s = get_stats(doc);
    REQUIRE(s.entries == 1 && s.bytes == chargeA);
    REQUIRE(s.payload_bytes == g_specs[2].len);
    REQUIRE(s.evictions == ev_before + 1);
    verify_program(heldA, &g_specs[0]); /* its cache entry is gone; bytes are not */
    check_invariants(&s);

    bp_font_program_release(heldA);
    bp_arena_free(&active_arena);

    /* A was not retained by the cache while held, so it now has to be decoded
     * again; inserting it evicts C under the one-entry budget. */
    ev_before = s.evictions;
    pa = acquire_obj(doc, &g_specs[0], &from_cache);
    REQUIRE(pa != NULL && !from_cache);
    verify_program(pa, &g_specs[0]);
    bp_font_program_release(pa);
    s = get_stats(doc);
    REQUIRE(s.entries == 1 && s.bytes == chargeA);
    REQUIRE(s.evictions == ev_before + 1);
    check_invariants(&s);

    /* ---- 4. A valid program larger than max_entry_bytes is a bypass. ---- */
    uint64_t ev_before_shrink = s.evictions;
    REQUIRE(bp_docfonts_set_limits(doc, 2u * chargeA, chargeA / 2u, 8u));
    s = get_stats(doc);
    REQUIRE(s.entries == 0 && s.bytes == 0 && s.payload_bytes == 0);
    REQUIRE(s.evictions == ev_before_shrink + 1); /* A violated the lowered entry cap */
    uint64_t bypass_before = s.bypasses;
    uint64_t decode_before = s.decodes;
    uint64_t eviction_before = s.evictions;
    bp_font_program *pd = acquire_obj(doc, &g_specs[3], &from_cache);
    REQUIRE(pd != NULL && !from_cache);
    verify_program(pd, &g_specs[3]);
    bp_font_program_release(pd);
    s = get_stats(doc);
    REQUIRE(s.entries == 0 && s.bytes == 0);
    REQUIRE(s.bypasses == bypass_before + 1);
    REQUIRE(s.decodes == decode_before + 1);
    REQUIRE(s.evictions == eviction_before); /* a bypass never enters or evicts */
    check_invariants(&s);

    pd = acquire_obj(doc, &g_specs[3], &from_cache);
    REQUIRE(pd != NULL && !from_cache);
    verify_program(pd, &g_specs[3]);
    bp_font_program_release(pd);
    s = get_stats(doc);
    REQUIRE(s.entries == 0 && s.bytes == 0);
    REQUIRE(s.bypasses == bypass_before + 2);
    REQUIRE(s.decodes == decode_before + 2);
    check_invariants(&s);

    /* ---- 5. Concurrent pressure with more streams than cache slots. ---- */
    test_threads(doc, chargeA);

    /* ---- 6. Cached-hit overhead against real decoding. ---- */
    REQUIRE(bp_docfonts_set_limits(doc, chargeA, chargeA, 8u));
    bp_arena bench_arena;
    bp_arena_init(&bench_arena, 8u * 1024u);
    bp_val *bench_stream = load_stream(doc, &bench_arena, g_specs[0].obj_num);

    bp_font_program *warm = bp_docfonts_program_acquire(doc, &bench_arena,
                                                        bench_stream, &from_cache);
    REQUIRE(warm != NULL);
    bp_font_program_release(warm);
    warm = bp_docfonts_program_acquire(doc, &bench_arena, bench_stream, &from_cache);
    REQUIRE(warm != NULL && from_cache);
    bp_font_program_release(warm);

    int bad_hits = 0;
    double t0 = now_ns();
    for (int i = 0; i < HIT_ITERS; i++) {
        bool fc = false;
        bp_font_program *p = bp_docfonts_program_acquire(doc, &bench_arena,
                                                         bench_stream, &fc);
        if (!p || !fc) bad_hits++;
        bp_font_program_release(p);
    }
    double t1 = now_ns();
    REQUIRE(bad_hits == 0);

    double t2 = now_ns();
    for (int i = 0; i < DECODE_ITERS; i++) {
        size_t n = 0;
        uint8_t *buf = bp_decode_stream(doc, &bench_arena, bench_stream, &n);
        REQUIRE(buf != NULL);
        REQUIRE(n == g_specs[0].len);
        free(buf);
    }
    double t3 = now_ns();

    /* Force the real uncached path (zero total limit): decode, wrap, return by
     * bypass, release/free. This includes the module's own locking overhead. */
    REQUIRE(bp_docfonts_set_limits(doc, 0, 0, 8u));
    s = get_stats(doc);
    REQUIRE(s.entries == 0 && s.bytes == 0);
    uint64_t bypass_time_before = s.bypasses;
    double t4 = now_ns();
    for (int i = 0; i < BYPASS_ITERS; i++) {
        bool fc = true;
        bp_font_program *p = bp_docfonts_program_acquire(doc, &bench_arena,
                                                         bench_stream, &fc);
        REQUIRE(p != NULL && !fc);
        bp_font_program_release(p);
    }
    double t5 = now_ns();
    s = get_stats(doc);
    REQUIRE(s.bypasses == bypass_time_before + BYPASS_ITERS);
    REQUIRE(s.entries == 0 && s.bytes == 0 && s.payload_bytes == 0);
    check_invariants(&s);

    double hit_ns = (t1 - t0) / (double)HIT_ITERS;
    double decode_ns = (t3 - t2) / (double)DECODE_ITERS;
    double bypass_ns = (t5 - t4) / (double)BYPASS_ITERS;
    double speedup = decode_ns / hit_ns;
    double bypass_speedup = bypass_ns / hit_ns;
    printf("overhead: hit %.1f ns/call, raw Flate decode %.1f ns/call "
           "(%.1fx), uncached acquire %.1f ns/call (%.1fx), hit is %.3f%% of uncached\n",
           hit_ns, decode_ns, speedup, bypass_ns, bypass_speedup,
           100.0 * hit_ns / bypass_ns);
    REQUIRE(hit_ns > 0.0 && decode_ns > 0.0 && bypass_ns > 0.0);
    /* A decoded miss is a memcpy + zlib inflate + lock + two allocations, so
     * even an extremely slow machine must show a wide margin over a hit. */
    REQUIRE(speedup > 2.0);
    REQUIRE(bypass_speedup > 2.0);

    printf("final stats: requests=%llu hits=%llu misses=%llu decodes=%llu "
           "failures=%llu insertions=%llu evictions=%llu bypasses=%llu "
           "peak=%zu bytes/%zu entries\n",
           (unsigned long long)s.requests, (unsigned long long)s.hits,
           (unsigned long long)s.misses, (unsigned long long)s.decodes,
           (unsigned long long)s.decode_failures, (unsigned long long)s.insertions,
           (unsigned long long)s.evictions, (unsigned long long)s.bypasses,
           s.peak_bytes, s.peak_entries);

    bp_arena_free(&bench_arena);
    bp_docfonts_destroy(doc);
    REQUIRE(doc->docfonts == NULL);
    bp_docfonts_destroy(doc); /* idempotent */
    bp_close(doc);
    free(pdf);
    printf("docfonts: PASS\n");
    return 0;
}
