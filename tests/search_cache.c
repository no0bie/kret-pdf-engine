/* SPDX-License-Identifier: AGPL-3.0-only */
/* Unit and stress test for the bounded search cache in bp_layout.c.
 *
 * Builds in-memory PDFs with standard Helvetica pages, then exercises the real
 * bp_open_memory -> bp_layout_search_ex() path:
 *   1. budget-tier mapping and the bounded default charge,
 *   2. cold fill, warm hit, hint equality with fresh uncached extraction,
 *   3. explicit trim and refill, repeated searches, and mixed queries,
 *   4. concurrent searches on several threads while another thread trims the
 *      search cache continuously (pinned blobs must survive until release),
 *   5. bp_extract_text_ex() rejection of a content-budget-truncated page: it
 *      must not be cached as a successful empty page and the search must stay
 *      incomplete on every repetition.
 *
 * It exits non-zero on the first failed requirement.  It also prints the
 * measured cold/warm search times and the stress counts for inspection.  To
 * build by hand from the top of the tree:
 *   cc -std=c11 -O2 -Iinclude -Isrc tests/search_cache.c \
 *      build/libkret_pdf_engine.a -lz -lm -lpthread -llcms2 \
 *      $(pkg-config --libs freetype2 libopenjp2 jbig2dec) \
 *      -o build/search_cache_test
 */
#define _POSIX_C_SOURCE 200809L

#include "bp_layout.h"

#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>

#define NPAGES 24
#define SPANS_PER_PAGE 96
#define MAX_HITS 256
#define NTHREADS 8
#define STRESS_LOOPS 36

#define REQUIRE(cond)                                                          \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "search_cache test: FAIL at %s:%d: %s\n", __FILE__, \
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
        size_t ncap = b->cap ? b->cap : 4096u;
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
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    REQUIRE(n >= 0 && (size_t)n < sizeof(tmp));
    buf_append(b, tmp, (size_t)n);
}

static double now_ms(void) {
    struct timespec ts;
    REQUIRE(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void make_page_token(int page, char *out, size_t cap) {
    int n = snprintf(out, cap, "uniquetok%02d", page);
    REQUIRE(n > 0 && (size_t)n < cap);
}

static void make_line_text(int page, int line, char *out, size_t cap) {
    char tok[32];
    make_page_token(page, tok, sizeof(tok));
    int n;
    if (line == 0) {
        n = snprintf(out, cap, "%s commonneedle", tok);
    } else {
        n = snprintf(out, cap,
                     "section p%02d line%03d alpha beta gamma delta epsilon zeta eta theta "
                     "iota kappa lambda",
                     page, line);
    }
    REQUIRE(n > 0 && (size_t)n < cap);
}

/* Build a minimal valid PDF with one Helvetica font and the supplied page
 * content streams.  Object numbers: 1 catalog, 2 pages, 3 font, then page and
 * content pairs starting at 4. */
static uint8_t *build_pdf(int npages, char *const *contents, const size_t *content_len,
                          size_t *out_len) {
    int max_obj = 2 * npages + 3;
    size_t *offsets = (size_t *)calloc((size_t)max_obj + 1u, sizeof(size_t));
    REQUIRE(offsets != NULL);
    byte_buf b = {0};
    buf_append(&b, "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n", 16u);

    offsets[1] = b.len;
    buf_printf(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    offsets[2] = b.len;
    buf_printf(&b, "2 0 obj\n<< /Type /Pages /Kids [");
    for (int i = 0; i < npages; i++) buf_printf(&b, " %d 0 R", 4 + 2 * i);
    buf_printf(&b, " ] /Count %d >>\nendobj\n", npages);
    offsets[3] = b.len;
    buf_printf(&b,
               "3 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica "
               "/Encoding /WinAnsiEncoding >>\nendobj\n");
    for (int i = 0; i < npages; i++) {
        int page_obj = 4 + 2 * i;
        int content_obj = 5 + 2 * i;
        offsets[page_obj] = b.len;
        buf_printf(&b,
                   "%d 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
                   "/Resources << /Font << /F1 3 0 R >> >> /Contents %d 0 R >>\nendobj\n",
                   page_obj, content_obj);
        offsets[content_obj] = b.len;
        buf_printf(&b, "%d 0 obj\n<< /Length %zu >>\nstream\n", content_obj, content_len[i]);
        buf_append(&b, contents[i], content_len[i]);
        buf_append(&b, "\nendstream\nendobj\n", 19u);
    }
    size_t xref_off = b.len;
    buf_printf(&b, "xref\n0 %d\n0000000000 65535 f \n", max_obj + 1);
    for (int i = 1; i <= max_obj; i++) buf_printf(&b, "%010zu 00000 n \n", offsets[i]);
    buf_printf(&b, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
               max_obj + 1, xref_off);
    free(offsets);
    *out_len = b.len;
    return b.p;
}

static void make_doc_contents(byte_buf *pages) {
    for (int p = 0; p < NPAGES; p++) {
        for (int line = 0; line < SPANS_PER_PAGE; line++) {
            char text[192];
            make_line_text(p, line, text, sizeof(text));
            int y = 780 - line * 7;
            buf_printf(&pages[p],
                       "BT /F1 6 Tf 1 0 0 1 36 %d Tm (%s) Tj ET\n", y, text);
        }
    }
}

static int fresh_page_search(bp_doc *doc, int page, const char *query,
                             bp_search_hit **out_hits, int *out_count) {
    bp_text_span *spans = NULL;
    int count = 0;
    bp_extract_report xr;
    memset(&xr, 0, sizeof(xr));
    int erc = bp_extract_text_ex(doc, page, &spans, &count, &xr);
    REQUIRE(erc == BP_EXTRACT_STATUS_OK);
    REQUIRE(xr.flags == 0);
    bp_layout_order(spans, count);
    *out_hits = NULL;
    *out_count = 0;
    int rc = bp_layout_search_spans(spans, count, query, out_hits, out_count, MAX_HITS);
    bp_free_text_spans(spans, count);
    return rc;
}

static int same_geometry(const bp_search_hit *a, const bp_search_hit *b) {
    return memcmp(a->snippet, b->snippet, sizeof(a->snippet)) == 0 &&
           memcmp(&a->x0, &b->x0, sizeof(double)) == 0 &&
           memcmp(&a->y0, &b->y0, sizeof(double)) == 0 &&
           memcmp(&a->x1, &b->x1, sizeof(double)) == 0 &&
           memcmp(&a->y1, &b->y1, sizeof(double)) == 0;
}

typedef struct {
    bp_doc *doc;
    bp_search_hit *ref_unique[NPAGES];
    int ref_unique_count[NPAGES];
    bp_search_hit *ref_common[NPAGES];
    int ref_common_count[NPAGES];
    atomic_int ready;
    atomic_int go;
    atomic_int failed;
    atomic_llong searches;
} stress_ctx;

static void check_unique_result(stress_ctx *c, int page, const bp_search_hit *hits, int n,
                                int rc, const bp_layout_search_report *rep) {
    if (rc != 0 || !rep || rep->pages_failed != 0 || rep->incomplete != 0 ||
        n != c->ref_unique_count[page] || n <= 0) {
        atomic_fetch_add(&c->failed, 1);
        return;
    }
    for (int i = 0; i < n; i++) {
        if (hits[i].page_idx != page || !same_geometry(&hits[i], &c->ref_unique[page][i])) {
            atomic_fetch_add(&c->failed, 1);
            return;
        }
    }
}

static void check_common_result(stress_ctx *c, const bp_search_hit *hits, int n, int rc,
                                const bp_layout_search_report *rep) {
    if (rc != 0 || !rep || rep->pages_failed != 0 || rep->incomplete != 0 ||
        rep->pages_scanned != NPAGES || rep->stop_reason != BP_LAYOUT_STOP_DONE) {
        atomic_fetch_add(&c->failed, 1);
        return;
    }
    int pos = 0;
    for (int page = 0; page < NPAGES; page++) {
        int want = c->ref_common_count[page];
        if (want <= 0 || pos + want > n) {
            atomic_fetch_add(&c->failed, 1);
            return;
        }
        for (int i = 0; i < want; i++, pos++) {
            if (hits[pos].page_idx != page ||
                !same_geometry(&hits[pos], &c->ref_common[page][i])) {
                atomic_fetch_add(&c->failed, 1);
                return;
            }
        }
    }
    if (pos != n) atomic_fetch_add(&c->failed, 1);
}

typedef struct {
    stress_ctx *ctx;
    int id;
} worker_arg;

static void *search_worker(void *opaque) {
    worker_arg *a = (worker_arg *)opaque;
    stress_ctx *c = a->ctx;
    atomic_fetch_add_explicit(&c->ready, 1, memory_order_acq_rel);
    while (!atomic_load_explicit(&c->go, memory_order_acquire)) sched_yield();
    for (int loop = 0; loop < STRESS_LOOPS; loop++) {
        int page = (loop * (NTHREADS - 1) + a->id) % NPAGES;
        char tok[32];
        make_page_token(page, tok, sizeof(tok));
        bp_search_hit *hits = NULL;
        int n = 0;
        bp_layout_search_report rep;
        int rc = bp_layout_search_ex(c->doc, tok, &hits, &n, 16, 0, 0.0, &rep);
        check_unique_result(c, page, hits, n, rc, &rep);
        bp_free_search_hits(hits);

        hits = NULL;
        n = 0;
        memset(&rep, 0, sizeof(rep));
        rc = bp_layout_search_ex(c->doc, "commonneedle", &hits, &n, MAX_HITS, 0, 0.0, &rep);
        check_common_result(c, hits, n, rc, &rep);
        bp_free_search_hits(hits);
        atomic_fetch_add_explicit(&c->searches, 2, memory_order_relaxed);
    }
    return NULL;
}

typedef struct {
    bp_doc *doc;
    atomic_int *done;
    atomic_llong *trims;
    atomic_int *go;
    atomic_int *ready;
    int wait_for_ready;
} trim_arg;

static void *trim_worker(void *opaque) {
    trim_arg *a = (trim_arg *)opaque;
    if (a->wait_for_ready) {
        atomic_fetch_add_explicit(a->ready, 1, memory_order_acq_rel);
        while (!atomic_load_explicit(a->go, memory_order_acquire)) sched_yield();
    }
    while (!atomic_load_explicit(a->done, memory_order_acquire)) {
        bp_layout_searchcache_trim(a->doc);
        atomic_fetch_add_explicit(a->trims, 1, memory_order_relaxed);
        sched_yield();
    }
    return NULL;
}

/* A two-page document whose second page exceeds the content-stream byte
 * budget.  bp_extract_text_ex() reports TRUNCATED for it; searches must count
 * it failed, return the valid page-0 hit as incomplete (-2 via the legacy
 * wrapper), and keep reporting the failure on repetition because the
 * truncated page is never cached as a successful empty page. */
static void test_truncated_page_not_cached(void) {
    byte_buf page0 = {0}, page1 = {0};
    buf_printf(&page0, "BT /F1 12 Tf 72 720 Td (commonneedle alpha) Tj ET");
    size_t huge = (size_t)BP_EXTRACT_BUDGET_CONTENT_BYTES + 64u;
    REQUIRE(page1.cap == 0);
    page1.p = (uint8_t *)malloc(huge);
    REQUIRE(page1.p != NULL);
    memset(page1.p, ' ', huge);
    page1.len = huge;
    page1.cap = huge;
    char *contents[2] = {(char *)page0.p, (char *)page1.p};
    size_t lens[2] = {page0.len, page1.len};
    size_t pdf_len = 0;
    uint8_t *pdf = build_pdf(2, contents, lens, &pdf_len);
    char err[256];
    bp_doc *doc = bp_open_memory(pdf, pdf_len, err, sizeof(err));
    REQUIRE(doc != NULL);
    REQUIRE(bp_page_count(doc) == 2);

    bp_text_span *spans = NULL;
    int count = 0;
    bp_extract_report xr;
    memset(&xr, 0, sizeof(xr));
    int erc = bp_extract_text_ex(doc, 1, &spans, &count, &xr);
    REQUIRE(erc == BP_EXTRACT_STATUS_TRUNCATED);
    REQUIRE((xr.flags & BP_EXTRACT_FLAG_CONTENT_SIZE) != 0);
    bp_free_text_spans(spans, count);

    for (int rep = 0; rep < 3; rep++) {
        bp_search_hit *hits = NULL;
        int n = 0;
        bp_layout_search_report rep_report;
        memset(&rep_report, 0, sizeof(rep_report));
        int rc = bp_layout_search_ex(doc, "commonneedle", &hits, &n, 8, 0, 0.0, &rep_report);
        REQUIRE(rc == 0);
        REQUIRE(rep_report.pages_failed == 1);
        REQUIRE(rep_report.incomplete == 1);
        REQUIRE(rep_report.pages_scanned == 2);
        REQUIRE(rep_report.pages_total == 2);
        REQUIRE(rep_report.stop_reason == BP_LAYOUT_STOP_DONE);
        REQUIRE(n == 1 && hits && hits[0].page_idx == 0);
        REQUIRE(strstr(hits[0].snippet, "commonneedle") != NULL);
        bp_free_search_hits(hits);

        rc = bp_layout_search(doc, "commonneedle", &hits, &n, 8);
        REQUIRE(rc == -2);
        REQUIRE(n == 1 && hits && hits[0].page_idx == 0);
        bp_free_search_hits(hits);
    }
    bp_close(doc);
    free(pdf);
    free(page0.p);
    free(page1.p);
}

int main(void) {
    const size_t mib = 1024u * 1024u;
    REQUIRE(bp_searchcache_budget(0) == 16u * mib);
    REQUIRE(bp_searchcache_budget(64u * mib) == 0);
    REQUIRE(bp_searchcache_budget(128u * mib) == 4u * mib);
    REQUIRE(bp_searchcache_budget(256u * mib) == 8u * mib);
    REQUIRE(bp_searchcache_budget(4096u * mib) == 16u * mib);

    byte_buf pages[NPAGES];
    memset(pages, 0, sizeof(pages));
    make_doc_contents(pages);
    char *contents[NPAGES];
    size_t lens[NPAGES];
    for (int p = 0; p < NPAGES; p++) {
        contents[p] = (char *)pages[p].p;
        lens[p] = pages[p].len;
    }
    size_t pdf_len = 0;
    uint8_t *pdf = build_pdf(NPAGES, contents, lens, &pdf_len);
    for (int p = 0; p < NPAGES; p++) free(pages[p].p);

    char err[256];
    bp_doc *doc = bp_open_memory(pdf, pdf_len, err, sizeof(err));
    REQUIRE(doc != NULL);
    REQUIRE(bp_page_count(doc) == NPAGES);

    stress_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.doc = doc;
    for (int p = 0; p < NPAGES; p++) {
        char tok[32];
        make_page_token(p, tok, sizeof(tok));
        REQUIRE(fresh_page_search(doc, p, tok, &ctx.ref_unique[p], &ctx.ref_unique_count[p]) == 0);
        REQUIRE(ctx.ref_unique_count[p] > 0);
        REQUIRE(ctx.ref_unique[p][0].page_idx == 0);
        REQUIRE(fresh_page_search(doc, p, "commonneedle", &ctx.ref_common[p],
                                  &ctx.ref_common_count[p]) == 0);
        REQUIRE(ctx.ref_common_count[p] == 1);
        REQUIRE(ctx.ref_common[p][0].page_idx == 0);
    }

    /* Cold first search scans and fills the cache; the next search on the same
     * document must hit the retained compact pages and return identical hits. */
    bp_search_hit *hits = NULL;
    int n = 0;
    bp_layout_search_report rep;
    char tok0[32];
    make_page_token(0, tok0, sizeof(tok0));
    double t0 = now_ms();
    int rc = bp_layout_search_ex(doc, tok0, &hits, &n, 16, 0, 0.0, &rep);
    double cold_ms = now_ms() - t0;
    check_unique_result(&ctx, 0, hits, n, rc, &rep);
    REQUIRE(atomic_load(&ctx.failed) == 0);
    bp_free_search_hits(hits);

    hits = NULL;
    n = 0;
    t0 = now_ms();
    rc = bp_layout_search_ex(doc, tok0, &hits, &n, 16, 0, 0.0, &rep);
    double warm_ms = now_ms() - t0;
    check_unique_result(&ctx, 0, hits, n, rc, &rep);
    REQUIRE(atomic_load(&ctx.failed) == 0);
    bp_free_search_hits(hits);

    /* Search every page via the common token, trim, and search again. */
    for (int pass = 0; pass < 3; pass++) {
        if (pass == 1) bp_layout_searchcache_trim(doc);
        hits = NULL;
        n = 0;
        memset(&rep, 0, sizeof(rep));
        rc = bp_layout_search_ex(doc, "commonneedle", &hits, &n, MAX_HITS, 0, 0.0, &rep);
        check_common_result(&ctx, hits, n, rc, &rep);
        REQUIRE(atomic_load(&ctx.failed) == 0);
        bp_free_search_hits(hits);
        if (pass == 1) {
            hits = NULL;
            n = 0;
            rc = bp_layout_search_ex(doc, tok0, &hits, &n, 16, 0, 0.0, &rep);
            check_unique_result(&ctx, 0, hits, n, rc, &rep);
            REQUIRE(atomic_load(&ctx.failed) == 0);
            bp_free_search_hits(hits);
        }
    }

    /* Concurrent trim stress: workers hammer unique and multi-page searches
     * while the trimmer drops every entry continuously.  Pinned blobs must be
     * retired, not freed underneath an unpacking search, and every hit must
     * still match fresh extraction. */
    pthread_t workers[NTHREADS], trimmer;
    worker_arg wargs[NTHREADS];
    atomic_int done = 0;
    atomic_llong trims = 32;
    trim_arg targ = {doc, &done, &trims, &ctx.go, &ctx.ready, 0};
    int trimmer_started = 0;
    for (int i = 0; i < NTHREADS; i++) {
        wargs[i].ctx = &ctx;
        wargs[i].id = i;
        REQUIRE(pthread_create(&workers[i], NULL, search_worker, &wargs[i]) == 0);
    }
    REQUIRE(pthread_create(&trimmer, NULL, trim_worker, &targ) == 0);
    trimmer_started = 1;
    /* Start once every worker and the trimmer have reached their gate. */
    while (atomic_load(&ctx.ready) < NTHREADS) sched_yield();
    atomic_store(&ctx.go, 1);
    for (int i = 0; i < NTHREADS; i++) pthread_join(workers[i], NULL);
    atomic_store(&done, 1);
    if (trimmer_started) pthread_join(trimmer, NULL);
    REQUIRE(atomic_load(&ctx.failed) == 0);
    REQUIRE(atomic_load(&ctx.searches) == (long long)NTHREADS * STRESS_LOOPS * 2);
    REQUIRE(atomic_load(&trims) > 32);

    bp_layout_searchcache_trim(doc);
    bp_close(doc);
    free(pdf);
    for (int p = 0; p < NPAGES; p++) {
        free(ctx.ref_unique[p]);
        free(ctx.ref_common[p]);
    }

    test_truncated_page_not_cached();

    printf("search_cache: ok pages=%d cold_ms=%.3f warm_ms=%.3f stress_searches=%lld trims=%lld\n",
           NPAGES, cold_ms, warm_ms, atomic_load(&ctx.searches), atomic_load(&trims));
    return 0;
}
