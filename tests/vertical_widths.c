/* SPDX-License-Identifier: AGPL-3.0-only */
/* Tests for src/bp_widths.c: vertical CID metrics (/DW2 and /W2), their
 * defaults (PDF 32000-1, 9.7.4.3), and the preserved horizontal width API.
 *
 * Build against the engine library:
 *   cc -std=c11 -O2 -Iinclude -Isrc -Ithird_party tests/vertical_widths.c \
 *      build/libkret_pdf_engine.a -lz -lm -lpthread
 * or standalone, providing the small stubs at the end of this file:
 *   cc -std=c11 -O2 -Iinclude -Isrc -Ithird_party -DBP_WIDTHS_TEST_STUBS \
 *      tests/vertical_widths.c src/bp_widths.c -lm
 *
 * Run with no arguments for the unit tests, or `--bench` to add the memory
 * and lookup microbenchmark. Exit status is 0 only when every check passes.
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <time.h>

#include "bp_widths.h"

#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
#include <malloc.h>
#define BP_TEST_HAVE_MALLINFO2 1
#else
#define BP_TEST_HAVE_MALLINFO2 0
#endif

/* ==================== Tiny value builders ==================== */

static bp_val *alloc_val(bp_arena *a) {
    bp_val *v = (bp_val *)bp_arena_alloc(a, sizeof(*v));
    if (!v) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
    memset(v, 0, sizeof(*v));
    return v;
}

static bp_val *v_int(bp_arena *a, int64_t i) {
    bp_val *v = alloc_val(a);
    v->type = BP_VAL_INT;
    v->u.i = i;
    return v;
}

static bp_val *v_real(bp_arena *a, double r) {
    bp_val *v = alloc_val(a);
    v->type = BP_VAL_REAL;
    v->u.r = r;
    return v;
}

static bp_val *v_name(bp_arena *a, const char *s) {
    bp_val *v = alloc_val(a);
    v->type = BP_VAL_NAME;
    v->u.str.s = s;
    v->u.str.len = strlen(s);
    return v;
}

static bp_val *v_arr(bp_arena *a, bp_val **items, int n) {
    bp_val *v = alloc_val(a);
    v->type = BP_VAL_ARRAY;
    v->u.arr.len = n;
    v->u.arr.cap = n;
    if (n > 0) {
        bp_val **copy = (bp_val **)bp_arena_alloc(a, sizeof(*copy) * (size_t)n);
        if (!copy) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        memcpy(copy, items, sizeof(*copy) * (size_t)n);
        v->u.arr.items = copy;
    }
    return v;
}

/* Array of n slots with items left for the caller to fill in. */
static bp_val *v_arr_uninit(bp_arena *a, int n) {
    bp_val *v = alloc_val(a);
    v->type = BP_VAL_ARRAY;
    v->u.arr.len = n;
    v->u.arr.cap = n;
    if (n > 0) {
        bp_val **items = (bp_val **)bp_arena_alloc(a, sizeof(*items) * (size_t)n);
        if (!items) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        memset(items, 0, sizeof(*items) * (size_t)n);
        v->u.arr.items = items;
    }
    return v;
}

static bp_val *v_dict(bp_arena *a, const char **keys, bp_val **vals, int n) {
    bp_val *v = alloc_val(a);
    v->type = BP_VAL_DICT;
    v->u.dict.len = n;
    v->u.dict.cap = n;
    if (n > 0) {
        bp_dict_kv *kvs = (bp_dict_kv *)bp_arena_alloc(a, sizeof(*kvs) * (size_t)n);
        if (!kvs) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        for (int i = 0; i < n; i++) {
            kvs[i].key = keys[i];
            kvs[i].val = vals[i];
        }
        v->u.dict.kvs = kvs;
    }
    return v;
}

/* Array literal of bp_val* items. */
#define ARR(a, ...) v_arr((a), (bp_val *[]){ __VA_ARGS__ }, \
    (int)(sizeof((bp_val *[]){ __VA_ARGS__ }) / sizeof(bp_val *)))

/* CIDFont dictionary. dw < 0 omits /DW; NULL omits /W, /DW2 or /W2. */
static bp_val *cid_font(bp_arena *a, double dw, bp_val *w, bp_val *dw2, bp_val *w2) {
    const char *keys[4];
    bp_val *vals[4];
    int n = 0;
    if (dw >= 0.0) { keys[n] = "DW"; vals[n++] = v_real(a, dw); }
    if (w) { keys[n] = "W"; vals[n++] = w; }
    if (dw2) { keys[n] = "DW2"; vals[n++] = dw2; }
    if (w2) { keys[n] = "W2"; vals[n++] = w2; }
    return v_dict(a, keys, vals, n);
}

/* Simple font dictionary with optional /Widths, /FirstChar, /MissingWidth. */
static bp_val *simple_font(bp_arena *a, bp_val *widths, bp_val *first_char, bp_val *missing) {
    const char *keys[4];
    bp_val *vals[4];
    int n = 0;
    if (widths) { keys[n] = "Widths"; vals[n++] = widths; }
    if (first_char) { keys[n] = "FirstChar"; vals[n++] = first_char; }
    if (missing) {
        bp_val *fd = v_dict(a, (const char *[]){"MissingWidth"}, (bp_val *[]){missing}, 1);
        keys[n] = "FontDescriptor";
        vals[n++] = fd;
    }
    return v_dict(a, keys, vals, n);
}

/* ==================== Check helpers ==================== */

static int g_checks, g_fails;

static void check_true(const char *what, int cond) {
    g_checks++;
    if (!cond) {
        g_fails++;
        fprintf(stderr, "FAIL %s\n", what);
    }
}

static void check_close(const char *what, double got, double want) {
    g_checks++;
    double scale = fabs(want) > 1.0 ? fabs(want) : 1.0;
    if (!(fabs(got - want) <= 1e-9 * scale)) {
        g_fails++;
        fprintf(stderr, "FAIL %s: got %.15g, want %.15g\n", what, got, want);
    }
}

static void expect_vertical(const char *tag, const bp_widths *w, unsigned cid,
                            double ew1y, double evx, double evy) {
    double w1y = NAN, vx = NAN, vy = NAN;
    bp_widths_vertical(w, cid, &w1y, &vx, &vy);
    char what[192];
    snprintf(what, sizeof what, "%s: cid %u w1y", tag, cid);
    check_close(what, w1y, ew1y);
    snprintf(what, sizeof what, "%s: cid %u vx", tag, cid);
    check_close(what, vx, evx);
    snprintf(what, sizeof what, "%s: cid %u vy", tag, cid);
    check_close(what, vy, evy);
}

static void expect_get(const char *tag, const bp_widths *w, unsigned code, double want) {
    char what[192];
    snprintf(what, sizeof what, "%s: get(%u)", tag, code);
    check_close(what, bp_widths_get(w, code), want);
}

/* ==================== Unit tests ==================== */

/* Missing font, empty font, NULL table, NULL output pointers: DW 1000 and
 * DW2 [880 -1000] defaults (w1y -1000, vx 500, vy 880). */
static void test_defaults(void) {
    bp_arena a;
    bp_arena_init(&a, 0);

    bp_widths *w = bp_widths_create(NULL, &a, NULL, true);
    check_true("create(NULL font) returns table", w != NULL);
    if (w) {
        expect_get("defaults NULL font", w, 0, 1000.0);
        expect_get("defaults NULL font", w, 0xFFFFFFFFu, 1000.0);
        expect_vertical("defaults NULL font", w, 0, -1000.0, 500.0, 880.0);
        expect_vertical("defaults NULL font", w, 0xFFFFFFFFu, -1000.0, 500.0, 880.0);

        /* Any output pointer may be NULL. */
        double one = -7.0;
        bp_widths_vertical(w, 0, NULL, &one, NULL);
        check_close("NULL out w1y/vy leaves vx", one, 500.0);
        one = -7.0;
        bp_widths_vertical(w, 0, &one, NULL, NULL);
        check_close("NULL out vx/vy leaves w1y", one, -1000.0);
        one = -7.0;
        bp_widths_vertical(w, 0, NULL, NULL, &one);
        check_close("NULL out w1y/vx leaves vy", one, 880.0);
        bp_widths_vertical(w, 0, NULL, NULL, NULL);
        g_checks++;
        bp_widths_free(w);
    }

    /* Empty CIDFont dictionary. */
    bp_val *empty = v_dict(&a, NULL, NULL, 0);
    w = bp_widths_create(NULL, &a, empty, true);
    check_true("create(empty dict)", w != NULL);
    if (w) {
        expect_get("defaults empty dict", w, 7, 1000.0);
        expect_vertical("defaults empty dict", w, 7, -1000.0, 500.0, 880.0);
        bp_widths_free(w);
    }

    /* A font value that is not a dictionary. */
    w = bp_widths_create(NULL, &a, v_int(&a, 7), true);
    check_true("create(non-dict font)", w != NULL);
    if (w) {
        expect_get("defaults non-dict font", w, 7, 1000.0);
        expect_vertical("defaults non-dict font", w, 7, -1000.0, 500.0, 880.0);
        bp_widths_free(w);
    }

    /* NULL width table: DW2 defaults and the simple-font -1 sentinel. */
    expect_vertical("NULL table", NULL, 0, -1000.0, 500.0, 880.0);
    bp_widths_vertical(NULL, 123, NULL, NULL, NULL);
    check_close("bp_widths_get(NULL)", bp_widths_get(NULL, 5), -1.0);
    bp_widths_free(NULL);
    g_checks++;

    bp_arena_free(&a);
}

/* Horizontal /DW, /W list and range lookups still behave as before, and with
 * no /W2 the vertical result is DW2 defaults plus half the horizontal width. */
static void test_horizontal_and_dw2_defaults(void) {
    bp_arena a;
    bp_arena_init(&a, 0);

    /* /DW 600, /W [10 [400 300] 20 30 500] */
    bp_val *wtab = ARR(&a,
        v_int(&a, 10), ARR(&a, v_int(&a, 400), v_int(&a, 300)),
        v_int(&a, 20), v_int(&a, 30), v_real(&a, 500));

    bp_widths *w = bp_widths_create(NULL, &a, cid_font(&a, 600.0, wtab, NULL, NULL), true);
    check_true("create(DW/W font)", w != NULL);
    if (w) {
        expect_get("DW/W", w, 0, 600.0);
        expect_get("DW/W", w, 10, 400.0);
        expect_get("DW/W", w, 11, 300.0);
        expect_get("DW/W", w, 12, 600.0);
        expect_get("DW/W", w, 20, 500.0);
        expect_get("DW/W", w, 30, 500.0);
        expect_get("DW/W", w, 31, 600.0);
        expect_get("DW/W", w, 0xFFFFFFFFu, 600.0);

        /* No /DW2, no /W2: w1y -1000, vy 880, vx = horizontal width / 2. */
        expect_vertical("DW/W defaults", w, 10, -1000.0, 200.0, 880.0);
        expect_vertical("DW/W defaults", w, 11, -1000.0, 150.0, 880.0);
        expect_vertical("DW/W defaults", w, 12, -1000.0, 300.0, 880.0);
        expect_vertical("DW/W defaults", w, 20, -1000.0, 250.0, 880.0);
        expect_vertical("DW/W defaults", w, 30, -1000.0, 250.0, 880.0);
        expect_vertical("DW/W defaults", w, 31, -1000.0, 300.0, 880.0);
        expect_vertical("DW/W defaults", w, 0, -1000.0, 300.0, 880.0);
        expect_vertical("DW/W defaults", w, 0xFFFFFFFFu, -1000.0, 300.0, 880.0);
        bp_widths_free(w);
    }

    /* /DW2 [900 -950]: DW2[0] is vy, DW2[1] is w1y. Still vx = w0 / 2. */
    bp_val *dw2 = ARR(&a, v_real(&a, 900.0), v_real(&a, -950.0));
    w = bp_widths_create(NULL, &a, cid_font(&a, 600.0, wtab, dw2, NULL), true);
    check_true("create(DW2 real font)", w != NULL);
    if (w) {
        expect_vertical("DW2 [900 -950]", w, 10, -950.0, 200.0, 900.0);
        expect_vertical("DW2 [900 -950]", w, 11, -950.0, 150.0, 900.0);
        expect_vertical("DW2 [900 -950]", w, 12, -950.0, 300.0, 900.0);
        expect_vertical("DW2 [900 -950]", w, 20, -950.0, 250.0, 900.0);
        expect_vertical("DW2 [900 -950]", w, 0, -950.0, 300.0, 900.0);
        bp_widths_free(w);
    }

    /* Negative integers in /DW2. */
    bp_val *dw2i = ARR(&a, v_int(&a, 700), v_int(&a, -900));
    w = bp_widths_create(NULL, &a, cid_font(&a, 600.0, wtab, dw2i, NULL), true);
    check_true("create(DW2 int font)", w != NULL);
    if (w) {
        expect_vertical("DW2 [700 -900]", w, 10, -900.0, 200.0, 700.0);
        expect_vertical("DW2 [700 -900]", w, 12, -900.0, 300.0, 700.0);
        expect_vertical("DW2 [700 -900]", w, 99, -900.0, 300.0, 700.0);
        bp_widths_free(w);
    }

    bp_arena_free(&a);
}

/* PDF 32000-1 example: /W2 [120 [-1000 250 772] 7080 8032 -1000 500 900],
 * with horizontal widths present so uncovered CIDs show vx = w0 / 2 rather
 * than simply 500. */
static void test_w2_spec_example(void) {
    bp_arena a;
    bp_arena_init(&a, 0);

    /* /DW 500, /W [120 [400 325 500 600]] (covers CIDs 120..123). */
    bp_val *wtab = ARR(&a,
        v_int(&a, 120), ARR(&a, v_int(&a, 400), v_int(&a, 325), v_real(&a, 500), v_real(&a, 600)));
    bp_val *w2 = ARR(&a,
        v_int(&a, 120), ARR(&a, v_int(&a, -1000), v_int(&a, 250), v_int(&a, 772)),
        v_int(&a, 7080), v_int(&a, 8032), v_real(&a, -1000), v_real(&a, 500), v_real(&a, 900));

    bp_widths *w = bp_widths_create(NULL, &a, cid_font(&a, 500.0, wtab, NULL, w2), true);
    check_true("create(spec example font)", w != NULL);
    if (w) {
        /* Horizontal widths are untouched by /W2. */
        expect_get("spec horizontal", w, 119, 500.0);
        expect_get("spec horizontal", w, 120, 400.0);
        expect_get("spec horizontal", w, 121, 325.0);
        expect_get("spec horizontal", w, 122, 500.0);
        expect_get("spec horizontal", w, 123, 600.0);
        expect_get("spec horizontal", w, 124, 500.0);
        expect_get("spec horizontal", w, 7080, 500.0);
        expect_get("spec horizontal", w, 8032, 500.0);
        expect_get("spec horizontal", w, 8033, 500.0);

        expect_vertical("spec W2", w, 119, -1000.0, 250.0, 880.0);
        expect_vertical("spec W2", w, 120, -1000.0, 250.0, 772.0);
        expect_vertical("spec W2", w, 121, -1000.0, 162.5, 880.0);
        expect_vertical("spec W2", w, 122, -1000.0, 250.0, 880.0);
        expect_vertical("spec W2", w, 123, -1000.0, 300.0, 880.0);
        expect_vertical("spec W2", w, 124, -1000.0, 250.0, 880.0);
        expect_vertical("spec W2", w, 7079, -1000.0, 250.0, 880.0);
        expect_vertical("spec W2", w, 7080, -1000.0, 500.0, 900.0);
        expect_vertical("spec W2", w, 7500, -1000.0, 500.0, 900.0);
        expect_vertical("spec W2", w, 8032, -1000.0, 500.0, 900.0);
        expect_vertical("spec W2", w, 8033, -1000.0, 250.0, 880.0);
        bp_widths_free(w);
    }

    bp_arena_free(&a);
}

/* Unsorted list and range groups, several list triples per entry, decimal
 * and negative values, custom /DW2 for the uncovered CIDs, and a /W2 range
 * overriding a /W-covered CID. */
static void test_w2_mixed_list_and_range(void) {
    bp_arena a;
    bp_arena_init(&a, 0);

    /* /DW 700, /W [10 [300 400 500 600] 100 110 800] */
    bp_val *wtab = ARR(&a,
        v_int(&a, 10), ARR(&a, v_int(&a, 300), v_int(&a, 400), v_int(&a, 500), v_int(&a, 600)),
        v_int(&a, 100), v_int(&a, 110), v_int(&a, 800));
    bp_val *dw2 = ARR(&a, v_real(&a, 910.0), v_real(&a, -930.0));
    bp_val *w2 = ARR(&a,
        v_int(&a, 100), v_int(&a, 110), v_real(&a, -820.0), v_real(&a, 450.0), v_real(&a, 830.0),
        v_int(&a, 50), ARR(&a, v_real(&a, -1.5), v_real(&a, 2.5), v_real(&a, -3.5)),
        v_int(&a, 13), v_int(&a, 15), v_real(&a, -700.0), v_real(&a, 50.0), v_real(&a, 60.0),
        v_int(&a, 10), ARR(&a,
            v_int(&a, -900), v_int(&a, 100), v_int(&a, 700),
            v_int(&a, -950), v_int(&a, 200), v_int(&a, 750),
            v_real(&a, -960.0), v_real(&a, 250.0), v_real(&a, 760.0)));

    bp_widths *w = bp_widths_create(NULL, &a, cid_font(&a, 700.0, wtab, dw2, w2), true);
    check_true("create(mixed W2 font)", w != NULL);
    if (w) {
        expect_get("mixed horizontal", w, 10, 300.0);
        expect_get("mixed horizontal", w, 13, 600.0);
        expect_get("mixed horizontal", w, 14, 700.0);
        expect_get("mixed horizontal", w, 50, 700.0);
        expect_get("mixed horizontal", w, 100, 800.0);
        expect_get("mixed horizontal", w, 110, 800.0);
        expect_get("mixed horizontal", w, 111, 700.0);

        /* Defaults: w1y = DW2[1] = -930, vy = DW2[0] = 910, vx = w0 / 2. */
        expect_vertical("mixed W2", w, 9, -930.0, 350.0, 910.0);
        expect_vertical("mixed W2", w, 10, -900.0, 100.0, 700.0);
        expect_vertical("mixed W2", w, 11, -950.0, 200.0, 750.0);
        expect_vertical("mixed W2", w, 12, -960.0, 250.0, 760.0);
        expect_vertical("mixed W2", w, 13, -700.0, 50.0, 60.0);
        expect_vertical("mixed W2", w, 14, -700.0, 50.0, 60.0);
        expect_vertical("mixed W2", w, 15, -700.0, 50.0, 60.0);
        expect_vertical("mixed W2", w, 16, -930.0, 350.0, 910.0);
        expect_vertical("mixed W2", w, 49, -930.0, 350.0, 910.0);
        expect_vertical("mixed W2", w, 50, -1.5, 2.5, -3.5);
        expect_vertical("mixed W2", w, 51, -930.0, 350.0, 910.0);
        expect_vertical("mixed W2", w, 99, -930.0, 350.0, 910.0);
        expect_vertical("mixed W2", w, 100, -820.0, 450.0, 830.0);
        expect_vertical("mixed W2", w, 105, -820.0, 450.0, 830.0);
        expect_vertical("mixed W2", w, 110, -820.0, 450.0, 830.0);
        expect_vertical("mixed W2", w, 111, -930.0, 350.0, 910.0);
        bp_widths_free(w);
    }

    bp_arena_free(&a);
}

/* Overlapping list and range runs resolve to the last sorted run covering the
 * CID (same rule as /W), and boundary CIDs 0 and 0xFFFFFFFF stay exact. */
static void test_w2_overlap_and_boundaries(void) {
    bp_arena a;
    bp_arena_init(&a, 0);

    bp_val *w2 = ARR(&a,
        v_int(&a, 20), v_int(&a, 30), v_real(&a, -900.0), v_real(&a, 10.0), v_real(&a, 20.0),
        v_int(&a, 25), ARR(&a, v_int(&a, -950), v_int(&a, 30), v_int(&a, 40)),
        v_int(&a, 0), ARR(&a, v_real(&a, -800.0), v_real(&a, 1.0), v_real(&a, 2.0)),
        v_int(&a, 4294967290LL), v_int(&a, 4294967294LL),
            v_real(&a, -110.0), v_real(&a, 210.0), v_real(&a, 310.0),
        v_int(&a, 4294967295LL), ARR(&a, v_real(&a, -100.0), v_real(&a, 200.0), v_real(&a, 300.0)),
        v_int(&a, 4294967294LL), ARR(&a, v_real(&a, -120.0), v_real(&a, 220.0), v_real(&a, 320.0)));

    bp_widths *w = bp_widths_create(NULL, &a, cid_font(&a, -1.0, NULL, NULL, w2), true);
    check_true("create(overlap font)", w != NULL);
    if (w) {
        expect_vertical("overlap W2", w, 0, -800.0, 1.0, 2.0);
        expect_vertical("overlap W2", w, 1, -1000.0, 500.0, 880.0);
        expect_vertical("overlap W2", w, 19, -1000.0, 500.0, 880.0);
        expect_vertical("overlap W2", w, 20, -900.0, 10.0, 20.0);
        expect_vertical("overlap W2", w, 24, -900.0, 10.0, 20.0);
        expect_vertical("overlap W2", w, 25, -950.0, 30.0, 40.0);
        expect_vertical("overlap W2", w, 26, -900.0, 10.0, 20.0);
        expect_vertical("overlap W2", w, 30, -900.0, 10.0, 20.0);
        expect_vertical("overlap W2", w, 31, -1000.0, 500.0, 880.0);
        expect_vertical("overlap W2", w, 4294967289u, -1000.0, 500.0, 880.0);
        expect_vertical("overlap W2", w, 4294967290u, -110.0, 210.0, 310.0);
        expect_vertical("overlap W2", w, 4294967294u, -120.0, 220.0, 320.0);
        expect_vertical("overlap W2", w, 4294967295u, -100.0, 200.0, 300.0);
        bp_widths_free(w);
    }

    /* One constant range covering the entire CID space. */
    bp_val *w2_all = ARR(&a, v_int(&a, 0), v_int(&a, 4294967295LL),
        v_real(&a, -900.0), v_real(&a, 100.0), v_real(&a, 700.0));
    w = bp_widths_create(NULL, &a, cid_font(&a, -1.0, NULL, NULL, w2_all), true);
    check_true("create(full-range W2 font)", w != NULL);
    if (w) {
        expect_vertical("full-range W2", w, 0, -900.0, 100.0, 700.0);
        expect_vertical("full-range W2", w, 123456u, -900.0, 100.0, 700.0);
        expect_vertical("full-range W2", w, 4294967295u, -900.0, 100.0, 700.0);
        bp_widths_free(w);
    }

    /* List groups starting at 0xFFFFFFFF: only one CID slot is available, so
     * the second triple must be ignored rather than wrapping the CID. */
    bp_val *w2_cap = ARR(&a,
        v_int(&a, 4294967295LL), ARR(&a,
            v_real(&a, -11.9), v_real(&a, 22.9), v_real(&a, 33.9),
            v_real(&a, -44.9), v_real(&a, 55.9), v_real(&a, 66.9)),
        v_int(&a, 4294967294LL), ARR(&a,
            v_real(&a, -55.9), v_real(&a, 66.9), v_real(&a, 77.9),
            v_real(&a, -66.9), v_real(&a, 77.9), v_real(&a, 88.9)));
    w = bp_widths_create(NULL, &a, cid_font(&a, -1.0, NULL, NULL, w2_cap), true);
    check_true("create(capped list W2 font)", w != NULL);
    if (w) {
        expect_vertical("capped list W2", w, 0, -1000.0, 500.0, 880.0);
        expect_vertical("capped list W2", w, 4294967295u, -11.9, 22.9, 33.9);
        expect_vertical("capped list W2", w, 4294967294u, -55.9, 66.9, 77.9);
        expect_vertical("capped list W2", w, 4294967293u, -1000.0, 500.0, 880.0);
        bp_widths_free(w);
    }

    bp_arena_free(&a);
}

/* Malformed /DW2 and /W2 data must degrade to defaults without disturbing
 * valid neighbouring groups or the horizontal tables. */
static void test_malformed_inputs(void) {
    bp_arena a;
    bp_arena_init(&a, 0);

    /* /DW2 not an array. */
    bp_val *dw2_name = v_name(&a, "bad");
    bp_widths *w = bp_widths_create(NULL, &a,
        cid_font(&a, 800.0, NULL, dw2_name, NULL), true);
    check_true("create(DW2 name font)", w != NULL);
    if (w) {
        expect_vertical("DW2 name", w, 1, -1000.0, 400.0, 880.0);
        bp_widths_free(w);
    }

    /* /DW2 with only one usable number: vy set, w1y stays default. */
    w = bp_widths_create(NULL, &a,
        cid_font(&a, 800.0, NULL, ARR(&a, v_real(&a, 950.0)), NULL), true);
    check_true("create(DW2 one-element font)", w != NULL);
    if (w) {
        expect_vertical("DW2 [950]", w, 1, -1000.0, 400.0, 950.0);
        bp_widths_free(w);
    }

    /* /DW2 [950 (bad name)]: first slot kept, second defaults. */
    w = bp_widths_create(NULL, &a,
        cid_font(&a, 800.0, NULL, ARR(&a, v_real(&a, 950.0), v_name(&a, "bad")), NULL), true);
    check_true("create(DW2 bad second font)", w != NULL);
    if (w) {
        expect_vertical("DW2 [950 bad]", w, 1, -1000.0, 400.0, 950.0);
        bp_widths_free(w);
    }

    /* Extra /DW2 elements are ignored. */
    w = bp_widths_create(NULL, &a,
        cid_font(&a, 800.0, NULL, ARR(&a, v_real(&a, 950.9), v_real(&a, -1050.9), v_real(&a, 123.0)), NULL), true);
    check_true("create(DW2 extra font)", w != NULL);
    if (w) {
        expect_vertical("DW2 [950.9 -1050.9 123]", w, 1, -1050.9, 400.0, 950.9);
        bp_widths_free(w);
    }

    /* /W2 not an array, and an empty /W2 array. */
    w = bp_widths_create(NULL, &a,
        cid_font(&a, 800.0, NULL, NULL, v_name(&a, "W2bad")), true);
    check_true("create(W2 name font)", w != NULL);
    if (w) {
        expect_vertical("W2 name", w, 1, -1000.0, 400.0, 880.0);
        bp_widths_free(w);
    }
    bp_val *empty_arr = v_arr_uninit(&a, 0);
    w = bp_widths_create(NULL, &a, cid_font(&a, 800.0, NULL, NULL, empty_arr), true);
    check_true("create(W2 empty font)", w != NULL);
    if (w) {
        expect_vertical("W2 empty array", w, 1, -1000.0, 400.0, 880.0);
        bp_widths_free(w);
    }

    /* /DW 1000, /W [10 [300 400 500]], malformed /W2 groups interleaved with
     * valid ones. */
    bp_val *wtab = ARR(&a,
        v_int(&a, 10), ARR(&a, v_int(&a, 300), v_int(&a, 400), v_int(&a, 500)));
    bp_val *w2 = ARR(&a,
        /* cid 10 valid, cid 11 bad triple, cid 12 valid, cid 13 trailing 2 values. */
        v_int(&a, 10), ARR(&a,
            v_real(&a, -900.0), v_real(&a, 100.0), v_real(&a, 700.0),
            v_real(&a, -950.0), v_name(&a, "oops"), v_real(&a, 750.0),
            v_real(&a, -960.0), v_real(&a, 250.0), v_real(&a, 760.0),
            v_real(&a, -970.0), v_real(&a, 270.0)),
        /* cid 20 valid, cid 21 trailing 2 values. */
        v_int(&a, 20), ARR(&a,
            v_real(&a, -800.0), v_real(&a, 110.0), v_real(&a, 710.0),
            v_real(&a, -850.0), v_real(&a, 210.0)),
        /* Range 30..40 with a non-numeric vy: whole group ignored. */
        v_int(&a, 30), v_int(&a, 40), v_real(&a, -900.0), v_real(&a, 100.0), v_name(&a, "bad"),
        /* Range 50..60 valid: parsing resynchronises after the bad group. */
        v_int(&a, 50), v_int(&a, 60), v_real(&a, -700.0), v_real(&a, 80.0), v_real(&a, 90.0),
        /* Reversed range 90..80 ignored. */
        v_int(&a, 90), v_int(&a, 80), v_real(&a, -900.0), v_real(&a, 100.0), v_real(&a, 700.0),
        /* Range 70..80 valid after the reversed group. */
        v_int(&a, 70), v_int(&a, 80), v_real(&a, -600.0), v_real(&a, 60.0), v_real(&a, 70.0),
        /* Incomplete range at the end: no metrics, must stop cleanly. */
        v_int(&a, 100), v_int(&a, 105), v_real(&a, -900.0));

    w = bp_widths_create(NULL, &a, cid_font(&a, -1.0, wtab, NULL, w2), true);
    check_true("create(malformed W2 font)", w != NULL);
    if (w) {
        expect_get("malformed W2 horizontal", w, 10, 300.0);
        expect_get("malformed W2 horizontal", w, 11, 400.0);
        expect_get("malformed W2 horizontal", w, 12, 500.0);
        expect_get("malformed W2 horizontal", w, 13, 1000.0);
        expect_get("malformed W2 horizontal", w, 20, 1000.0);

        expect_vertical("malformed W2", w, 10, -900.0, 100.0, 700.0);
        expect_vertical("malformed W2", w, 11, -1000.0, 200.0, 880.0);
        expect_vertical("malformed W2", w, 12, -960.0, 250.0, 760.0);
        expect_vertical("malformed W2", w, 13, -1000.0, 500.0, 880.0);
        expect_vertical("malformed W2", w, 20, -800.0, 110.0, 710.0);
        expect_vertical("malformed W2", w, 21, -1000.0, 500.0, 880.0);
        expect_vertical("malformed W2", w, 30, -1000.0, 500.0, 880.0);
        expect_vertical("malformed W2", w, 40, -1000.0, 500.0, 880.0);
        expect_vertical("malformed W2", w, 50, -700.0, 80.0, 90.0);
        expect_vertical("malformed W2", w, 55, -700.0, 80.0, 90.0);
        expect_vertical("malformed W2", w, 60, -700.0, 80.0, 90.0);
        expect_vertical("malformed W2", w, 61, -1000.0, 500.0, 880.0);
        expect_vertical("malformed W2", w, 70, -600.0, 60.0, 70.0);
        expect_vertical("malformed W2", w, 80, -600.0, 60.0, 70.0);
        expect_vertical("malformed W2", w, 90, -1000.0, 500.0, 880.0);
        expect_vertical("malformed W2", w, 100, -1000.0, 500.0, 880.0);
        expect_vertical("malformed W2", w, 105, -1000.0, 500.0, 880.0);
        bp_widths_free(w);
    }

    bp_arena_free(&a);
}

/* Simple-font tables keep their existing horizontal semantics, and calling the
 * vertical helper on them uses the DW2 defaults with vx = horizontal width / 2
 * (500 when the width is unknown). */
static void test_simple_fonts(void) {
    bp_arena a;
    bp_arena_init(&a, 0);

    bp_val *widths = ARR(&a, v_real(&a, 100.0), v_int(&a, 200), v_real(&a, 300.7));
    bp_val *font = simple_font(&a, widths, v_int(&a, 65), v_real(&a, 400.0));
    bp_widths *w = bp_widths_create(NULL, &a, font, false);
    check_true("create(simple font)", w != NULL);
    if (w) {
        expect_get("simple", w, 64, 400.0);
        expect_get("simple", w, 65, 100.0);
        expect_get("simple", w, 66, 200.0);
        expect_get("simple", w, 67, 300.7);
        expect_get("simple", w, 68, 400.0);
        expect_get("simple", w, 0, 400.0);
        expect_get("simple", w, 255, 400.0);

        expect_vertical("simple", w, 65, -1000.0, 50.0, 880.0);
        expect_vertical("simple", w, 66, -1000.0, 100.0, 880.0);
        expect_vertical("simple", w, 67, -1000.0, 150.35, 880.0);
        expect_vertical("simple", w, 64, -1000.0, 200.0, 880.0);
        expect_vertical("simple", w, 68, -1000.0, 200.0, 880.0);
        expect_vertical("simple", w, 0, -1000.0, 200.0, 880.0);
        bp_widths_free(w);
    }

    /* No /Widths and no /MissingWidth: horizontal get returns -1, vertical
     * falls back to DW2 defaults and half the default DW. */
    w = bp_widths_create(NULL, &a, v_dict(&a, NULL, NULL, 0), false);
    check_true("create(empty simple font)", w != NULL);
    if (w) {
        expect_get("empty simple", w, 65, -1.0);
        expect_vertical("empty simple", w, 65, -1000.0, 500.0, 880.0);
        bp_widths_free(w);
    }

    bp_arena_free(&a);
}

/* 1000 constant /W2 ranges of 32 CIDs with 32-CID gaps: exercises the padded
 * branchless upper bound on a table that is not a power of two in size (1024
 * slots, 24 UINT32_MAX sentinel slots). */
static void test_many_runs(void) {
    enum { RUNS = 1000, STRIDE = 64 };
    bp_arena a;
    bp_arena_init(&a, 0);
    bp_val *w2 = v_arr_uninit(&a, RUNS * 5);
    for (int r = 0; r < RUNS; r++) {
        w2->u.arr.items[5 * r + 0] = v_int(&a, r * STRIDE);
        w2->u.arr.items[5 * r + 1] = v_int(&a, r * STRIDE + 31);
        w2->u.arr.items[5 * r + 2] = v_real(&a, -900.0 - (double)r);
        w2->u.arr.items[5 * r + 3] = v_real(&a, 100.0 + (double)(r % 50));
        w2->u.arr.items[5 * r + 4] = v_real(&a, 800.0 + (double)(r % 17));
    }
    bp_widths *w = bp_widths_create(NULL, &a, cid_font(&a, 1000.0, NULL, NULL, w2), true);
    check_true("create many W2 runs", w != NULL);
    if (w) {
        static const unsigned probes[] = {
            0, 17, 31, 32, 63, 997u * 64u + 5u, 999u * 64u, 999u * 64u + 31u,
            1000u * 64u, 65535u, 0xFFFFFFFFu
        };
        for (size_t q = 0; q < sizeof(probes) / sizeof(probes[0]); q++) {
            unsigned cid = probes[q];
            int r = (int)(cid / STRIDE);
            char tag[64];
            if (cid < (unsigned)(RUNS * STRIDE) && (cid % STRIDE) <= 31u) {
                snprintf(tag, sizeof tag, "many runs r=%d", r);
                expect_vertical(tag, w, cid, -900.0 - (double)r,
                                100.0 + (double)(r % 50), 800.0 + (double)(r % 17));
            } else {
                snprintf(tag, sizeof tag, "many runs default cid=%u", cid);
                expect_vertical(tag, w, cid, -1000.0, 500.0, 880.0);
            }
        }
        bp_widths_free(w);
    }
    bp_arena_free(&a);
}

/* ==================== Optional benchmark ==================== */

static size_t heap_used_bytes(void) {
#if BP_TEST_HAVE_MALLINFO2
    struct mallinfo2 mi = mallinfo2();
    /* uordblks covers brk/arena chunks; hblkhd covers large mmapped chunks. */
    return (size_t)mi.uordblks + (size_t)mi.hblkhd;
#else
    return 0;
#endif
}

static double now_ns(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* Random CIDs over 0..65535; accumulators are kept live so nothing is elided. */
static void bench_lookup(const bp_widths *w, double *vns_out, double *hns_out) {
    enum { NCID = 1 << 16, ITERS = 10000000, WARM = 200000 };
    uint32_t s = 0x12345678u;
    double acc = 0.0;

    for (int pass = 0; pass < 2; pass++) {
        int iters = pass == 0 ? WARM : ITERS;
        double t0 = now_ns();
        for (int i = 0; i < iters; i++) {
            s = s * 1664525u + 1013904223u;
            double w1y, vx, vy;
            bp_widths_vertical(w, (s >> 16) & (NCID - 1), &w1y, &vx, &vy);
            acc += w1y + vx + vy;
        }
        if (pass == 1) *vns_out = (now_ns() - t0) / (double)ITERS;
    }

    s = 0x9e3779b9u;
    for (int pass = 0; pass < 2; pass++) {
        int iters = pass == 0 ? WARM : ITERS;
        double t0 = now_ns();
        for (int i = 0; i < iters; i++) {
            s = s * 1664525u + 1013904223u;
            acc += bp_widths_get(w, (s >> 16) & (NCID - 1));
        }
        if (pass == 1) *hns_out = (now_ns() - t0) / (double)ITERS;
    }

    volatile double sink = acc;
    (void)sink;
}

static void bench_row(const char *name, const bp_widths *w, size_t heap) {
    if (!w) {
        check_true(name, 0);
        return;
    }
    double vns = 0.0, hns = 0.0;
    bench_lookup(w, &vns, &hns);
    printf("  %-34s %10zu %9.2f %10.2f %11.2f\n",
           name, heap, (double)heap / 65536.0, vns, hns);
}

static void test_benchmark(void) {
    printf("\nBenchmark: %d random lookups over CIDs 0..65535, 65536-CID fonts.\n",
           10000000);
    printf("  Heap = mallinfo2 (uordblks + hblkhd) delta around bp_widths_create:\n");
    printf("  whole table, capacity-rounded%s.\n",
           BP_TEST_HAVE_MALLINFO2 ? "" : "; not measurable on this libc, showing 0");
    printf("  On glibc, tcache may hide small deltas; for exact heap numbers run\n");
    printf("  with GLIBC_TUNABLES=glibc.malloc.tcache_count=0.\n");
    printf("  %-34s %10s %9s %10s %11s\n",
           "case", "heap bytes", "bytes/CID", "vertical", "horizontal");
    printf("  %-34s %10s %9s %10s %11s\n",
           "", "", "", "ns/lookup", "ns/lookup");

    /* 1. No W2 at all: DW2 defaults plus half the horizontal width. */
    {
        bp_arena a;
        bp_arena_init(&a, 0);
        bp_val *wtab = ARR(&a, v_int(&a, 0), v_int(&a, 65535), v_real(&a, 500.0));
        bp_val *font = cid_font(&a, -1.0, wtab, NULL, NULL);
        size_t h0 = heap_used_bytes();
        bp_widths *w = bp_widths_create(NULL, &a, font, true);
        size_t h1 = heap_used_bytes();
        bench_row("no W2 (defaults)", w, h1 - h0);
        expect_vertical("bench no W2", w, 0, -1000.0, 250.0, 880.0);
        expect_vertical("bench no W2", w, 65535, -1000.0, 250.0, 880.0);
        bp_widths_free(w);
        bp_arena_free(&a);
    }

    /* 2. One constant W2 range covering all 65536 CIDs. */
    {
        bp_arena a;
        bp_arena_init(&a, 0);
        bp_val *wtab = ARR(&a, v_int(&a, 0), v_int(&a, 65535), v_real(&a, 500.0));
        bp_val *w2 = ARR(&a, v_int(&a, 0), v_int(&a, 65535),
                         v_real(&a, -900.0), v_real(&a, 250.0), v_real(&a, 800.0));
        bp_val *font = cid_font(&a, -1.0, wtab, NULL, w2);
        size_t h0 = heap_used_bytes();
        bp_widths *w = bp_widths_create(NULL, &a, font, true);
        size_t h1 = heap_used_bytes();
        bench_row("W2 1 const range 0..65535", w, h1 - h0);
        expect_vertical("bench one range", w, 0, -900.0, 250.0, 800.0);
        expect_vertical("bench one range", w, 65535, -900.0, 250.0, 800.0);
        bp_widths_free(w);
        bp_arena_free(&a);
    }

    /* 3. 4096 list-form runs of 16 CIDs each (varied lookup path). */
    {
        enum { RUNS = 4096, PER = 16 };
        bp_arena a;
        bp_arena_init(&a, 0);
        bp_val *wtab = ARR(&a, v_int(&a, 0), v_int(&a, 65535), v_real(&a, 500.0));
        bp_val *w2 = v_arr_uninit(&a, RUNS * 2);
        for (int r = 0; r < RUNS; r++) {
            w2->u.arr.items[2 * r] = v_int(&a, r * PER);
            bp_val *grp = v_arr_uninit(&a, PER * 3);
            for (int k = 0; k < PER; k++) {
                grp->u.arr.items[3 * k + 0] = v_real(&a, -1000.0 - (double)(r & 15));
                grp->u.arr.items[3 * k + 1] = v_real(&a, 200.0 + (double)k);
                grp->u.arr.items[3 * k + 2] = v_real(&a, 700.0 + (double)(r & 3));
            }
            w2->u.arr.items[2 * r + 1] = grp;
        }
        bp_val *font = cid_font(&a, -1.0, wtab, NULL, w2);
        size_t h0 = heap_used_bytes();
        bp_widths *w = bp_widths_create(NULL, &a, font, true);
        size_t h1 = heap_used_bytes();
        bench_row("W2 4096 list runs x 16 CIDs", w, h1 - h0);
        expect_vertical("bench list runs", w, 0, -1000.0, 200.0, 700.0);
        expect_vertical("bench list runs", w, 1234 * PER + 7, -1002.0, 207.0, 702.0);
        expect_vertical("bench list runs", w, 65535, -1015.0, 215.0, 703.0);
        bp_widths_free(w);
        bp_arena_free(&a);
    }

    /* 4. One list-form run holding all 65536 triples. */
    {
        enum { NCID = 65536 };
        bp_arena a;
        bp_arena_init(&a, 0);
        bp_val *wtab = ARR(&a, v_int(&a, 0), v_int(&a, 65535), v_real(&a, 500.0));
        bp_val *w2 = v_arr_uninit(&a, 2);
        w2->u.arr.items[0] = v_int(&a, 0);
        bp_val *grp = v_arr_uninit(&a, NCID * 3);
        for (int c = 0; c < NCID; c++) {
            grp->u.arr.items[3 * c + 0] = v_real(&a, -1000.0 - (double)(c & 15));
            grp->u.arr.items[3 * c + 1] = v_real(&a, 200.0 + (double)(c & 31));
            grp->u.arr.items[3 * c + 2] = v_real(&a, 700.0 + (double)(c >> 14));
        }
        w2->u.arr.items[1] = grp;
        bp_val *font = cid_font(&a, -1.0, wtab, NULL, w2);
        size_t h0 = heap_used_bytes();
        bp_widths *w = bp_widths_create(NULL, &a, font, true);
        size_t h1 = heap_used_bytes();
        bench_row("W2 1 list run x 65536 CIDs", w, h1 - h0);
        expect_vertical("bench one list run", w, 0, -1000.0, 200.0, 700.0);
        expect_vertical("bench one list run", w, 12345, -1009.0, 225.0, 700.0);
        expect_vertical("bench one list run", w, 65535, -1015.0, 231.0, 703.0);
        bp_widths_free(w);
        bp_arena_free(&a);
    }

    /* 5. 4096 constant ranges of 16 CIDs each. */
    {
        enum { RUNS = 4096, PER = 16 };
        bp_arena a;
        bp_arena_init(&a, 0);
        bp_val *wtab = ARR(&a, v_int(&a, 0), v_int(&a, 65535), v_real(&a, 500.0));
        bp_val *w2 = v_arr_uninit(&a, RUNS * 5);
        for (int r = 0; r < RUNS; r++) {
            w2->u.arr.items[5 * r + 0] = v_int(&a, r * PER);
            w2->u.arr.items[5 * r + 1] = v_int(&a, r * PER + PER - 1);
            w2->u.arr.items[5 * r + 2] = v_real(&a, -1000.0 - (double)(r & 15));
            w2->u.arr.items[5 * r + 3] = v_real(&a, 200.0 + (double)(r & 31));
            w2->u.arr.items[5 * r + 4] = v_real(&a, 700.0 + (double)(r >> 10));
        }
        bp_val *font = cid_font(&a, -1.0, wtab, NULL, w2);
        size_t h0 = heap_used_bytes();
        bp_widths *w = bp_widths_create(NULL, &a, font, true);
        size_t h1 = heap_used_bytes();
        bench_row("W2 4096 const ranges x 16 CIDs", w, h1 - h0);
        expect_vertical("bench const ranges", w, 0, -1000.0, 200.0, 700.0);
        expect_vertical("bench const ranges", w, 12345, -1003.0, 203.0, 700.0);
        expect_vertical("bench const ranges", w, 65535, -1015.0, 231.0, 703.0);
        bp_widths_free(w);
        bp_arena_free(&a);
    }
    printf("\n");
}

/* ==================== Standalone-build stubs ==================== */

#ifdef BP_WIDTHS_TEST_STUBS
/* bp_widths.c never creates a PDF font cache, but bp_arena_free still
 * references the destructor the full engine would provide. */
void bp_pdf_fonts_free(struct bp_pdf_font *fonts) {
    (void)fonts;
}

/* The tests build direct objects in an arena (no indirect references), so
 * plain dictionary lookup satisfies the two bp_* helpers bp_widths.c calls. */
bp_val *bp_resolve(bp_doc *doc, bp_arena *arena, bp_val *v) {
    (void)doc;
    (void)arena;
    return v;
}

bp_val *bp_dict_get_resolved(bp_doc *doc, bp_arena *arena, const bp_val *d, const char *key) {
    (void)doc;
    (void)arena;
    return bp_dict_get(d, key);
}
#endif

int main(int argc, char **argv) {
    int bench = argc > 1 && strcmp(argv[1], "--bench") == 0;

    test_defaults();
    test_horizontal_and_dw2_defaults();
    test_w2_spec_example();
    test_w2_mixed_list_and_range();
    test_w2_overlap_and_boundaries();
    test_malformed_inputs();
    test_simple_fonts();
    test_many_runs();
    if (bench) test_benchmark();

    if (g_fails) {
        fprintf(stderr, "%d of %d checks FAILED\n", g_fails, g_checks);
        return 1;
    }
    printf("%d checks passed\n", g_checks);
    return 0;
}
