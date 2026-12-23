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

/* One vertical metric triple: displacement w1 = (0, w1y) and position vector
 * v = (vx, vy), in 1000-unit glyph space. Unlike horizontal widths, all three
 * components may be negative. */
typedef struct bp_vmetric {
    double w1y;
    double vx;
    double vy;
} bp_vmetric;

/* PDF 32000-1, 9.7.4.3 defaults: /DW2 [880 -1000], DW 1000. */
#define WIDTHS_DW2_VY_DEFAULT 880.0
#define WIDTHS_DW2_W1Y_DEFAULT (-1000.0)
#define WIDTHS_VX_DEFAULT 500.0   /* half the default DW of 1000 */

struct bp_widths {
    bool cid;
    /* Simple fonts */
    unsigned first;           /* first code covered by simple[] (0..255) */
    unsigned count;           /* valid entries in simple[] */
    double *simple;           /* width per code, -1.0 marks absent/invalid */
    double missing;           /* /MissingWidth, -1.0 when not declared */
    /* CID fonts, horizontal */
    double dw;                /* /DW default width */
    double *pool;             /* width values referenced by runs */
    size_t pool_len;
    bp_cid_run *runs;         /* sorted by first, then last */
    uint32_t *pmax;           /* pmax[i] = max(last of runs[0..i]) */
    size_t run_count;
    /* CID fonts, vertical (W2 / DW2) */
    double dw2_vy;            /* DW2[0]: default vy of position vector v */
    double dw2_w1y;           /* DW2[1]: default w1y of displacement vector w1 */
    bp_vmetric *vpool;        /* metric triples referenced by vruns */
    size_t vpool_len;
    bp_cid_run *vruns;        /* sorted by first, then last; off indexes vpool */
    uint32_t *vpmax;          /* vpmax[i] = max(last of vruns[0..i]) */
    size_t vrun_count;
    uint32_t *vfirst;         /* vruns[].first padded to a power of two with
                                 UINT32_MAX, for a branchless upper bound */
    size_t vfirst_cap;        /* power of two >= vrun_count */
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

/* Numeric and finite, negative allowed. Used for vertical metrics w1y, vx, vy. */
static bool widths_num_signed(const bp_val *v, double *out) {
    if (!v) return false;
    double d;
    if (v->type == BP_VAL_INT) d = (double)v->u.i;
    else if (v->type == BP_VAL_REAL) d = v->u.r;
    else return false;
    if (!isfinite(d)) return false;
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

/* ==================== CID Vertical Metrics (W2 / DW2) ==================== */

/* Parse the metric triple at items[at .. at+2]. All three must be finite
 * numbers; otherwise the group is rejected and the caller falls back to
 * DW2 / half-width defaults for that CID. */
static bool cid_vmetric(bp_doc *doc, bp_arena *arena, bp_val **items, size_t at, bp_vmetric *out) {
    bp_val *a = widths_deref(doc, arena, items[at]);
    bp_val *b = widths_deref(doc, arena, items[at + 1u]);
    bp_val *c = widths_deref(doc, arena, items[at + 2u]);
    bp_vmetric m;
    if (!widths_num_signed(a, &m.w1y) || !widths_num_signed(b, &m.vx) ||
        !widths_num_signed(c, &m.vy)) return false;
    *out = m;
    return true;
}

static void cid_vdiscard(bp_widths *w) {
    free(w->vruns);
    free(w->vpool);
    free(w->vpmax);
    free(w->vfirst);
    w->vruns = NULL;
    w->vpool = NULL;
    w->vpmax = NULL;
    w->vfirst = NULL;
    w->vpool_len = 0;
    w->vrun_count = 0;
    w->vfirst_cap = 0;
}

/* Append a constant vertical range [first, last] with one metric triple. */
static bool cid_vpush_const(bp_widths *w, size_t *run_cap, size_t *pool_cap,
                            uint32_t first, uint32_t last, const bp_vmetric *m) {
    if (w->vpool_len == SIZE_MAX) return false;
    if (!widths_reserve((void **)&w->vruns, run_cap, w->vrun_count + 1u, sizeof(*w->vruns))) return false;
    if (!widths_reserve((void **)&w->vpool, pool_cap, w->vpool_len + 1u, sizeof(*w->vpool))) return false;
    bp_cid_run *r = &w->vruns[w->vrun_count];
    r->first = first;
    r->last = last;
    r->off = w->vpool_len;
    r->vary = 0;
    w->vpool[w->vpool_len++] = *m;
    w->vrun_count++;
    return true;
}

/* Append one list-form vertical run: codes first + k (k < groups) take the
 * triples at items[start + 3k .. start + 3k + 2], which the caller validated. */
static bool cid_vpush_list(bp_doc *doc, bp_arena *arena, bp_widths *w,
                           size_t *run_cap, size_t *pool_cap,
                           uint32_t first, bp_val **items, size_t start, size_t groups) {
    if (w->vpool_len > SIZE_MAX - groups) return false;
    if (!widths_reserve((void **)&w->vruns, run_cap, w->vrun_count + 1u, sizeof(*w->vruns))) return false;
    if (!widths_reserve((void **)&w->vpool, pool_cap, w->vpool_len + groups, sizeof(*w->vpool))) return false;
    bp_cid_run *r = &w->vruns[w->vrun_count];
    r->first = first;
    r->last = first + (uint32_t)(groups - 1u);
    r->off = w->vpool_len;
    r->vary = 1;
    bp_vmetric *dst = w->vpool + w->vpool_len;
    for (size_t k = 0; k < groups; k++) {
        bp_vmetric m;
        if (cid_vmetric(doc, arena, items, start + 3u * k, &m)) {
            dst[k] = m;
        } else {
            /* Unreachable for validated groups; keep the run well-formed anyway. */
            double hv = bp_widths_get(w, (unsigned)(first + (uint32_t)k));
            m.w1y = w->dw2_w1y;
            m.vx = hv >= 0.0 ? hv * 0.5 : WIDTHS_VX_DEFAULT;
            m.vy = w->dw2_vy;
            dst[k] = m;
        }
    }
    w->vpool_len += groups;
    w->vrun_count++;
    return true;
}

/* Parse /DW2 and /W2 from a CIDFont dictionary. Horizontal tables must already
 * be built: the fallback vx is derived from the glyph's horizontal width. */
static void widths_parse_cid_vertical(bp_doc *doc, bp_arena *arena, bp_val *font, bp_widths *w) {
    bp_val *dv = bp_dict_get_resolved(doc, arena, font, "DW2");
    if (dv && dv->type == BP_VAL_ARRAY) {
        double val;
        if (dv->u.arr.len >= 1) {
            bp_val *el = widths_deref(doc, arena, dv->u.arr.items[0]);
            if (widths_num_signed(el, &val)) w->dw2_vy = val;
        }
        if (dv->u.arr.len >= 2) {
            bp_val *el = widths_deref(doc, arena, dv->u.arr.items[1]);
            if (widths_num_signed(el, &val)) w->dw2_w1y = val;
        }
    }

    bp_val *wv = bp_dict_get_resolved(doc, arena, font, "W2");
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
            /* c [w11y v1x v1y w12y v2x v2y ...]: consecutive CIDs from c.
             * Only complete three-number groups count; a trailing partial
             * group and any non-numeric group are ignored (defaults apply). */
            int len = nv->u.arr.len;
            bp_val **mitems = nv->u.arr.items;
            size_t ngroups = (size_t)len / 3u;
            if (ngroups > 0) {
                uint64_t avail = (uint64_t)UINT32_MAX - (uint64_t)first + 1u;
                if ((uint64_t)ngroups > avail) ngroups = (size_t)avail;
                size_t k = 0;
                while (k < ngroups) {
                    bp_vmetric m;
                    if (!cid_vmetric(doc, arena, mitems, 3u * k, &m)) { k++; continue; }
                    size_t start = k;
                    k++;
                    while (k < ngroups && cid_vmetric(doc, arena, mitems, 3u * k, &m)) k++;
                    size_t groups = k - start;
                    if (!cid_vpush_list(doc, arena, w, &run_cap, &pool_cap,
                                        first + (uint32_t)start, mitems, 3u * start, groups))
                        goto abandon;
                }
            }
            i += 2;
        } else {
            /* cfirst clast w1y vx vy */
            if (n - i < 5) break;
            uint32_t last;
            bp_vmetric m;
            if (widths_code(nv, &last) && last >= first &&
                cid_vmetric(doc, arena, items, (size_t)i + 2u, &m)) {
                if (!cid_vpush_const(w, &run_cap, &pool_cap, first, last, &m)) goto abandon;
            }
            i += 5;
        }
    }

    if (w->vrun_count == 0) {
        free(w->vruns);
        free(w->vpool);
        w->vruns = NULL;
        w->vpool = NULL;
        w->vpool_len = 0;
        return;
    }
    if (w->vrun_count > 1) qsort(w->vruns, w->vrun_count, sizeof(*w->vruns), cid_run_cmp);
    uint32_t *pm = (uint32_t *)malloc(w->vrun_count * sizeof(*pm));
    if (!pm) goto abandon;
    uint32_t mx = 0;
    for (size_t k = 0; k < w->vrun_count; k++) {
        if (w->vruns[k].last > mx) mx = w->vruns[k].last;
        pm[k] = mx;
    }
    /* Pad the sorted firsts to a power of two so lookup can descend without
     * data-dependent branches; UINT32_MAX sentinels compare greater than any
     * CID except the maximum, whose result is clamped to vrun_count. */
    size_t fcap = 1;
    while (fcap < w->vrun_count) fcap <<= 1;
    uint32_t *vf = (uint32_t *)malloc(fcap * sizeof(*vf));
    if (!vf) {
        free(pm);
        goto abandon;
    }
    for (size_t k = 0; k < w->vrun_count; k++) vf[k] = w->vruns[k].first;
    for (size_t k = w->vrun_count; k < fcap; k++) vf[k] = UINT32_MAX;
    w->vpmax = pm;
    w->vfirst = vf;
    w->vfirst_cap = fcap;
    return;

abandon:
    cid_vdiscard(w);
}

/* ==================== Public API ==================== */

bp_widths *bp_widths_create(bp_doc *doc, bp_arena *arena, bp_val *font, bool cid) {
    bp_widths *w = (bp_widths *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->cid = cid;
    w->missing = -1.0;
    w->dw = 1000.0;
    w->dw2_vy = WIDTHS_DW2_VY_DEFAULT;
    w->dw2_w1y = WIDTHS_DW2_W1Y_DEFAULT;

    bp_val *fv = font;
    if (fv && fv->type == BP_VAL_REF) fv = bp_resolve(doc, arena, fv);
    if (!fv || fv->type != BP_VAL_DICT) return w;

    if (cid) {
        widths_parse_cid(doc, arena, fv, w);
        widths_parse_cid_vertical(doc, arena, fv, w);
    } else {
        widths_parse_simple(doc, arena, fv, w);
    }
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
    if (w->missing >= 0.0) return w->missing;
    return w->simple ? 0.0 : -1.0;
}

void bp_widths_vertical(const bp_widths *w, unsigned cid, double *w1y, double *vx, double *vy) {
    double rw1y = WIDTHS_DW2_W1Y_DEFAULT;
    double rvx = WIDTHS_VX_DEFAULT;
    double rvy = WIDTHS_DW2_VY_DEFAULT;

    if (w) {
        rw1y = w->dw2_w1y;
        rvy = w->dw2_vy;
        bool covered = false;
        if (w->cid && w->vrun_count > 0) {
            uint32_t c = (uint32_t)cid;
            /* Branchless upper bound over the padded firsts: lo is the number
             * of vertical runs whose first is <= c (candidates [0, lo)). */
            const uint32_t *base = w->vfirst;
            size_t len = w->vfirst_cap;
            while (len > 1) {
                size_t half = len >> 1;
                base += (size_t)(base[half] <= c) * half;
                len = half;
            }
            size_t lo = (size_t)(base - w->vfirst) + (size_t)(*base <= c);
            if (lo > w->vrun_count) lo = w->vrun_count;
            /* Walk back while some run at or before i still reaches c (vpmax). */
            size_t i = lo;
            while (i > 0) {
                i--;
                if (w->vpmax[i] < c) break;
                const bp_cid_run *r = &w->vruns[i];
                if (r->last >= c) {
                    const bp_vmetric *m = r->vary
                        ? &w->vpool[r->off + (size_t)(c - r->first)]
                        : &w->vpool[r->off];
                    rw1y = m->w1y;
                    rvx = m->vx;
                    rvy = m->vy;
                    covered = true;
                    break;
                }
            }
        }
        if (!covered) {
            /* No W2 entry: vx is half the glyph's horizontal width (W or DW). */
            double hw = bp_widths_get(w, cid);
            rvx = hw >= 0.0 ? hw * 0.5 : WIDTHS_VX_DEFAULT;
        }
    }
    if (w1y) *w1y = rw1y;
    if (vx) *vx = rvx;
    if (vy) *vy = rvy;
}

void bp_widths_free(bp_widths *w) {
    if (!w) return;
    free(w->simple);
    free(w->runs);
    free(w->pool);
    free(w->pmax);
    free(w->vruns);
    free(w->vpool);
    free(w->vpmax);
    free(w->vfirst);
    free(w);
}
