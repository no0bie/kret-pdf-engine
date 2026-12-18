/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_widths.h"

/* ==================== Width Tables ==================== */

/* One CID code run. `vary` == 0: every code in [first, last] has width
 * pool[off]. `vary` == 1: code first + k has width pool[off + k]. */
typedef struct bp_cid_run {
    uint32_t first;
    uint32_t last;
    size_t off;
    uint8_t vary;
} bp_cid_run;

struct bp_widths {
    bool cid;
    /* Simple fonts */
    unsigned first;           /* first code covered by simple[] (0..255) */
    unsigned count;           /* valid entries in simple[] */
    double *simple;           /* width per code, -1.0 marks absent/invalid */
    double missing;           /* /MissingWidth, -1.0 when not declared */
    /* CID fonts */
    double dw;                /* /DW default width */
    double *pool;             /* width values referenced by runs */
    size_t pool_len;
    bp_cid_run *runs;         /* sorted by first, then last */
    uint32_t *pmax;           /* pmax[i] = max(last of runs[0..i]) */
    size_t run_count;
};

/* Numeric, finite, non-negative width. Glyph widths are never negative, so
 * -1.0 stays free as the "absent" sentinel in simple[]. */
static bool widths_num(const bp_val *v, double *out) {
    if (!v) return false;
    double d;
    if (v->type == BP_VAL_INT) d = (double)v->u.i;
    else if (v->type == BP_VAL_REAL) d = v->u.r;
    else return false;
    if (!isfinite(d) || d < 0.0) return false;
    *out = d;
    return true;
}

/* Integer code in 0..0xFFFFFFFF. */
static bool widths_code(const bp_val *v, uint32_t *out) {
    if (!v) return false;
    if (v->type == BP_VAL_INT) {
        if (v->u.i < 0 || v->u.i > (int64_t)UINT32_MAX) return false;
        *out = (uint32_t)v->u.i;
        return true;
    }
    if (v->type == BP_VAL_REAL) {
        double d = v->u.r;
        if (!isfinite(d) || d < 0.0 || d > (double)UINT32_MAX) return false;
        *out = (uint32_t)d;
        return true;
    }
    return false;
}

static bp_val *widths_deref(bp_doc *doc, bp_arena *arena, bp_val *v) {
    if (v && v->type == BP_VAL_REF) return bp_resolve(doc, arena, v);
    return v;
}

/* Grow *ptr to hold at least `need` elements. On failure nothing changes. */
static bool widths_reserve(void **ptr, size_t *cap, size_t need, size_t elem_size) {
    if (need <= *cap) return true;
    if (elem_size == 0 || need > SIZE_MAX / elem_size) return false;
    size_t nc = *cap ? *cap : 8u;
    while (nc < need) {
        if (nc > SIZE_MAX >> 1) { nc = need; break; }
        nc <<= 1;
    }
    if (nc > SIZE_MAX / elem_size) return false;
    void *np = realloc(*ptr, nc * elem_size);
    if (!np) return false;
    *ptr = np;
    *cap = nc;
    return true;
}

/* ==================== Simple Fonts ==================== */

static void widths_parse_simple(bp_doc *doc, bp_arena *arena, bp_val *font, bp_widths *w) {
    bp_val *widths = bp_dict_get_resolved(doc, arena, font, "Widths");
    bp_val *fc = bp_dict_get_resolved(doc, arena, font, "FirstChar");
    int64_t first = bp_val_int(fc, 0);

    if (widths && widths->type == BP_VAL_ARRAY && widths->u.arr.len > 0 &&
        first >= 0 && first <= 255) {
        int len = widths->u.arr.len;
        size_t n = (size_t)len;
        if (n > 256u - (size_t)first) n = 256u - (size_t)first;
        double *tab = (double *)malloc(n * sizeof(double));
        if (tab) {
            for (size_t i = 0; i < n; i++) {
                bp_val *el = widths_deref(doc, arena, widths->u.arr.items[i]);
                double val;
                tab[i] = widths_num(el, &val) ? val : -1.0;
            }
            w->simple = tab;
            w->first = (unsigned)first;
            w->count = (unsigned)n;
        }
    }

    bp_val *fd = bp_dict_get_resolved(doc, arena, font, "FontDescriptor");
    if (fd && fd->type == BP_VAL_DICT) {
        double val;
        if (widths_num(bp_dict_get_resolved(doc, arena, fd, "MissingWidth"), &val)) w->missing = val;
    }
}

/* ==================== CID Fonts ==================== */

static bool cid_push_const(bp_widths *w, size_t *run_cap, size_t *pool_cap,
                           uint32_t first, uint32_t last, double val) {
    if (w->pool_len == SIZE_MAX) return false;
    if (!widths_reserve((void **)&w->runs, run_cap, w->run_count + 1u, sizeof(*w->runs))) return false;
    if (!widths_reserve((void **)&w->pool, pool_cap, w->pool_len + 1u, sizeof(*w->pool))) return false;
    bp_cid_run *r = &w->runs[w->run_count];
    r->first = first;
    r->last = last;
    r->off = w->pool_len;
    r->vary = 0;
    w->pool[w->pool_len++] = val;
    w->run_count++;
    return true;
}

/* Append one list-form run: codes first + k (k < n) take widths[k]. */
static bool cid_push_list(bp_doc *doc, bp_arena *arena, bp_widths *w,
                          size_t *run_cap, size_t *pool_cap,
                          uint32_t first, bp_val *arr, size_t n) {
    if (w->pool_len > SIZE_MAX - n) return false;
    if (!widths_reserve((void **)&w->runs, run_cap, w->run_count + 1u, sizeof(*w->runs))) return false;
    if (!widths_reserve((void **)&w->pool, pool_cap, w->pool_len + n, sizeof(*w->pool))) return false;
    bp_cid_run *r = &w->runs[w->run_count];
    r->first = first;
    r->last = first + (uint32_t)(n - 1u);
    r->off = w->pool_len;
    r->vary = 1;
    double *dst = w->pool + w->pool_len;
    bp_val **items = arr->u.arr.items;
    for (size_t k = 0; k < n; k++) {
        bp_val *el = widths_deref(doc, arena, items[k]);
        double val;
        dst[k] = widths_num(el, &val) ? val : w->dw;
    }
    w->pool_len += n;
    w->run_count++;
    return true;
}

static int cid_run_cmp(const void *a, const void *b) {
    const bp_cid_run *ra = (const bp_cid_run *)a;
    const bp_cid_run *rb = (const bp_cid_run *)b;
    if (ra->first != rb->first) return ra->first < rb->first ? -1 : 1;
    if (ra->last != rb->last) return ra->last < rb->last ? -1 : 1;
    return 0;
}

static void cid_discard(bp_widths *w) {
    free(w->runs);
    free(w->pool);
    free(w->pmax);
    w->runs = NULL;
    w->pool = NULL;
    w->pmax = NULL;
    w->pool_len = 0;
    w->run_count = 0;
}

static void widths_parse_cid(bp_doc *doc, bp_arena *arena, bp_val *font, bp_widths *w) {
    double val;
    if (widths_num(bp_dict_get_resolved(doc, arena, font, "DW"), &val)) w->dw = val;

    bp_val *wv = bp_dict_get_resolved(doc, arena, font, "W");
    if (!wv || wv->type != BP_VAL_ARRAY || wv->u.arr.len <= 0) return;

    bp_val **items = wv->u.arr.items;
    int n = wv->u.arr.len;
    size_t run_cap = 0, pool_cap = 0;
    int i = 0;
    while (i < n) {
        bp_val *cv = widths_deref(doc, arena, items[i]);
        uint32_t first;
        if (!widths_code(cv, &first)) { i++; continue; }
        if (i + 1 >= n) break;
        bp_val *nv = widths_deref(doc, arena, items[i + 1]);

        if (nv && nv->type == BP_VAL_ARRAY) {
            /* c [w1 w2 ...]: consecutive codes starting at c. */
            int len = nv->u.arr.len;
            if (len > 0) {
                uint64_t avail = (uint64_t)UINT32_MAX - (uint64_t)first + 1u;
                size_t use = (uint64_t)len > avail ? (size_t)avail : (size_t)len;
                if (!cid_push_list(doc, arena, w, &run_cap, &pool_cap, first, nv, use)) goto abandon;
            }
            i += 2;
        } else {
            /* cfirst clast w: constant width over a code range. */
            if (i + 2 >= n) break;
            bp_val *lv = nv;
            bp_val *wval = widths_deref(doc, arena, items[i + 2]);
            uint32_t last;
            if (widths_code(lv, &last) && last >= first && widths_num(wval, &val)) {
                if (!cid_push_const(w, &run_cap, &pool_cap, first, last, val)) goto abandon;
            }
            i += 3;
        }
    }

    if (w->run_count == 0) {
        free(w->runs);
        free(w->pool);
        w->runs = NULL;
        w->pool = NULL;
        w->pool_len = 0;
        return;
    }
    if (w->run_count > 1) qsort(w->runs, w->run_count, sizeof(*w->runs), cid_run_cmp);
    uint32_t *pm = (uint32_t *)malloc(w->run_count * sizeof(*pm));
    if (!pm) goto abandon;
    uint32_t mx = 0;
    for (size_t k = 0; k < w->run_count; k++) {
        if (w->runs[k].last > mx) mx = w->runs[k].last;
        pm[k] = mx;
    }
    w->pmax = pm;
    return;

abandon:
    cid_discard(w);
}

/* ==================== Public API ==================== */

bp_widths *bp_widths_create(bp_doc *doc, bp_arena *arena, bp_val *font, bool cid) {
    bp_widths *w = (bp_widths *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->cid = cid;
    w->missing = -1.0;
    w->dw = 1000.0;

    bp_val *fv = font;
    if (fv && fv->type == BP_VAL_REF) fv = bp_resolve(doc, arena, fv);
    if (!fv || fv->type != BP_VAL_DICT) return w;

    if (cid) widths_parse_cid(doc, arena, fv, w);
    else widths_parse_simple(doc, arena, fv, w);
    return w;
}

double bp_widths_get(const bp_widths *w, unsigned code) {
    if (!w) return -1.0;
    if (w->cid) {
        uint32_t c = (uint32_t)code;
        if (w->run_count == 0) return w->dw;
        /* Upper bound: first run with first > c. Candidates are [0, lo). */
        size_t lo = 0, hi = w->run_count;
        while (lo < hi) {
            size_t mid = lo + ((hi - lo) >> 1);
            if (w->runs[mid].first <= c) lo = mid + 1;
            else hi = mid;
        }
        /* Walk back while some run at or before i still reaches c (pmax). */
        size_t i = lo;
        while (i > 0) {
            i--;
            if (w->pmax[i] < c) break;
            const bp_cid_run *r = &w->runs[i];
            if (r->last >= c) {
                return r->vary ? w->pool[r->off + (size_t)(c - r->first)] : w->pool[r->off];
            }
        }
        return w->dw;
    }

    uint32_t c = (uint32_t)code;
    if (c >= w->first) {
        uint32_t idx = c - w->first;
        if (idx < w->count) {
            double v = w->simple[idx];
            if (v >= 0.0) return v;
        }
    }
    return w->missing >= 0.0 ? w->missing : -1.0;
}

void bp_widths_free(bp_widths *w) {
    if (!w) return;
    free(w->simple);
    free(w->runs);
    free(w->pool);
    free(w->pmax);
    free(w);
}
