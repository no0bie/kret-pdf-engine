/* SPDX-License-Identifier: AGPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE /* MAP_ANONYMOUS on glibc releases that hide it behind __USE_MISC */
#endif
#include "bp_internal.h"
#include "bp_font.h"
#include "bp_icc.h"
#include "bp_layout.h"
#include "bp_par_flate.h"
#include "bp_dlist.h"
#include "bp_pool.h"
#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <ctype.h>
#include <limits.h>
#include <stdatomic.h>
#ifdef __linux__
#include <sys/mman.h>
#endif
#if defined(__linux__) && !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif

/* Large, short-lived RGBA scratch surfaces are mapped directly on Linux.
 * A freed heap block of several megabytes can stay resident in the process
 * after release, so peak RSS exceeds the live bytes; an anonymous mapping
 * is returned to the kernel the moment it is released and is zero-filled
 * like calloc.  Other platforms simply use calloc. */
typedef struct bp_scratch_buf {
    uint8_t *p;
    size_t map_len; /* 0 when the block came from calloc */
} bp_scratch_buf;

static uint8_t *bp_scratch_calloc(size_t sz, bp_scratch_buf *out) {
    out->p = NULL;
    out->map_len = 0;
#if defined(__linux__) && defined(MAP_ANONYMOUS)
    if (sz >= 1024u * 1024u) {
        size_t ml = (sz + 4095u) & ~(size_t)4095u;
        void *m = mmap(NULL, ml, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m != MAP_FAILED) {
            out->p = (uint8_t *)m;
            out->map_len = ml;
            return out->p;
        }
    }
#endif
    out->p = (uint8_t *)calloc(sz, 1u);
    return out->p;
}

static void bp_scratch_free(bp_scratch_buf *b) {
    if (!b->p) return;
#if defined(__linux__) && defined(MAP_ANONYMOUS)
    if (b->map_len > 0) {
        munmap(b->p, b->map_len);
        b->p = NULL;
        b->map_len = 0;
        return;
    }
#endif
    free(b->p);
    b->p = NULL;
}

/* ==================== Color Space Helpers ==================== */

typedef enum bp_cs_kind {
    BP_CS_GRAY = 0,
    BP_CS_RGB,
    BP_CS_CMYK,
    BP_CS_PATTERN,
    BP_CS_INDEXED,
    BP_CS_SEPARATION,
    BP_CS_DEVICEN,
    BP_CS_LAB,
    BP_CS_ICC,
    BP_CS_CALRGB
} bp_cs_kind;

static inline void bp_cmyk_to_rgb(float c, float m, float y, float k, float rgb[3]) {
    c = bp_clampf(c, 0.0f, 1.0f);
    m = bp_clampf(m, 0.0f, 1.0f);
    y = bp_clampf(y, 0.0f, 1.0f);
    k = bp_clampf(k, 0.0f, 1.0f);
    float c1 = 1.0f - c, m1 = 1.0f - m, y1 = 1.0f - y, k1 = 1.0f - k;
    float c1r = 1.0f - c * (1.0f + 0.35f * c);
    if (c1r < 0.0f) c1r = 0.0f;
    float r, g, b, x;
    x = c1 * m1 * y1 * k1; r = c1r * m1 * y1 * k1; g = x; b = x;
    x = c1 * m1 * y1 * k;  r += 0.1373f * x; g += 0.1216f * x; b += 0.1255f * x;
    x = c1 * m1 * y  * k1; r += x;           g += 0.9490f * x;
    x = c1 * m1 * y  * k;  r += 0.1098f * x; g += 0.1020f * x;
    x = c1 * m  * y1 * k1; r += 0.9255f * x;                   b += 0.5490f * x;
    x = c1 * m  * y1 * k;  r += 0.1412f * x;
    x = c1 * m  * y  * k1; r += 0.9294f * x; g += 0.1098f * x; b += 0.1412f * x;
    x = c1 * m  * y  * k;  r += 0.1333f * x;
    x = c  * m1 * y1 * k1;                   g += 0.6784f * x; b += 0.9373f * x;
    x = c  * m1 * y1 * k;                    g += 0.0588f * x; b += 0.1412f * x;
    x = c  * m1 * y  * k1;                   g += 0.6510f * x; b += 0.3137f * x;
    x = c  * m1 * y  * k;                    g += 0.0745f * x;
    x = c  * m  * y1 * k1; r += 0.1804f * x; g += 0.1922f * x; b += 0.5725f * x;
    x = c  * m  * y1 * k;                                      b += 0.0078f * x;
    x = c  * m  * y  * k1; r += 0.2118f * x; g += 0.2119f * x; b += 0.2235f * x;
    rgb[0] = bp_clampf(r, 0.0f, 1.0f);
    rgb[1] = bp_clampf(g, 0.0f, 1.0f);
    rgb[2] = bp_clampf(b, 0.0f, 1.0f);
}

static inline void bp_lab_to_rgb(float L, float a, float b, float rgb[3]) {
    double fy = (L + 16.0) / 116.0;
    double fx = a / 500.0 + fy;
    double fz = fy - b / 200.0;
    double xr = (fx * fx * fx > 0.008856) ? fx * fx * fx : (fx - 16.0 / 116.0) / 7.787;
    double yr = (L > 7.9996) ? fy * fy * fy : L / 903.3;
    double zr = (fz * fz * fz > 0.008856) ? fz * fz * fz : (fz - 16.0 / 116.0) / 7.787;
    /* D65 reference white */
    double X = xr * 0.95047;
    double Y = yr * 1.00000;
    double Z = zr * 1.08883;
    double r =  3.2406 * X - 1.5372 * Y - 0.4986 * Z;
    double g = -0.9689 * X + 1.8758 * Y + 0.0415 * Z;
    double bl = 0.0557 * X - 0.2040 * Y + 1.0570 * Z;
    rgb[0] = bp_clampf((float)(r > 0.0031308 ? 1.055 * pow(r > 0 ? r : 0, 1.0 / 2.4) - 0.055 : 12.92 * r), 0.0f, 1.0f);
    rgb[1] = bp_clampf((float)(g > 0.0031308 ? 1.055 * pow(g > 0 ? g : 0, 1.0 / 2.4) - 0.055 : 12.92 * g), 0.0f, 1.0f);
    rgb[2] = bp_clampf((float)(bl > 0.0031308 ? 1.055 * pow(bl > 0 ? bl : 0, 1.0 / 2.4) - 0.055 : 12.92 * bl), 0.0f, 1.0f);
}

/* ==================== Function Cache for PS / Separation ==================== */

#define BP_FUNC_CACHE_SLOTS 32

typedef struct bp_func_cache_slot {
    const bp_val *key;
    bp_ps_func *fn;
} bp_func_cache_slot;

#define BP_ICC_CACHE_SLOTS 8
typedef struct bp_icc_cache_slot {
    const bp_doc *doc;
    size_t data_off;
    size_t data_len;
    int comps;
    bp_icc_transform *xform;
    bool failed;
} bp_icc_cache_slot;

static pthread_mutex_t g_vec_icc_mu = PTHREAD_MUTEX_INITIALIZER;
static bp_icc_cache_slot g_vec_icc_slots[BP_ICC_CACHE_SLOTS];
static int g_vec_icc_next = 0;

static bool bp_vec_icc_eval(bp_doc *doc, bp_arena *arena, bp_val *stm, int comps,
                            const double *in_c, int n_comps, float out_rgb[3]) {
    if (!doc || !stm || stm->type != BP_VAL_STREAM || !bp_icc_available()) return false;
    size_t doff = stm->u.stream.data_off;
    size_t dlen = stm->u.stream.data_len;
    uint8_t src[4] = {0}, dst[3] = {0};
    for (int k = 0; k < comps && k < n_comps; k++) {
        double v = bp_clampd(in_c[k], 0.0, 1.0);
        src[k] = (uint8_t)(v * 255.0 + 0.5);
    }
    pthread_mutex_lock(&g_vec_icc_mu);
    for (int i = 0; i < BP_ICC_CACHE_SLOTS; i++) {
        if (g_vec_icc_slots[i].doc == doc && g_vec_icc_slots[i].data_len == dlen &&
            g_vec_icc_slots[i].data_off == doff && g_vec_icc_slots[i].comps == comps &&
            (g_vec_icc_slots[i].xform || g_vec_icc_slots[i].failed)) {
            if (g_vec_icc_slots[i].failed) {
                pthread_mutex_unlock(&g_vec_icc_mu);
                return false;
            }
            int st = bp_icc_apply(g_vec_icc_slots[i].xform, src, 1, dst, 3);
            pthread_mutex_unlock(&g_vec_icc_mu);
            if (st != BP_ICC_OK) return false;
            out_rgb[0] = (float)dst[0] * (1.0f / 255.0f);
            out_rgb[1] = (float)dst[1] * (1.0f / 255.0f);
            out_rgb[2] = (float)dst[2] * (1.0f / 255.0f);
            return true;
        }
    }
    pthread_mutex_unlock(&g_vec_icc_mu);

    bp_icc_transform *xf = NULL;
    size_t plen = 0;
    uint8_t *prof = bp_decode_stream(doc, arena, stm, &plen);
    if (prof && plen > 0) {
        if (bp_icc_open(prof, plen, comps, &xf) != BP_ICC_OK) xf = NULL;
    }
    free(prof);

    bool ok = false;
    pthread_mutex_lock(&g_vec_icc_mu);
    int idx = g_vec_icc_next;
    g_vec_icc_next = (g_vec_icc_next + 1) % BP_ICC_CACHE_SLOTS;
    if (g_vec_icc_slots[idx].xform) bp_icc_close(g_vec_icc_slots[idx].xform);
    g_vec_icc_slots[idx].doc = doc;
    g_vec_icc_slots[idx].data_off = doff;
    g_vec_icc_slots[idx].data_len = dlen;
    g_vec_icc_slots[idx].comps = comps;
    g_vec_icc_slots[idx].xform = xf;
    g_vec_icc_slots[idx].failed = (xf == NULL);
    if (xf && bp_icc_apply(xf, src, 1, dst, 3) == BP_ICC_OK) ok = true;
    pthread_mutex_unlock(&g_vec_icc_mu);
    if (ok) {
        out_rgb[0] = (float)dst[0] * (1.0f / 255.0f);
        out_rgb[1] = (float)dst[1] * (1.0f / 255.0f);
        out_rgb[2] = (float)dst[2] * (1.0f / 255.0f);
    }
    return ok;
}

typedef struct bp_func_cache {
    bp_func_cache_slot slots[BP_FUNC_CACHE_SLOTS];
    int next_evict;
    /* 1-entry soft-mask luminance cache so repeated fills/strokes/text under
     * the same active /SMask reuse the rendered luminance plane instead of
     * re-rendering and re-allocating w*h*4 bytes per drawing op. */
    const bp_val *smask_key;
    bp_mat smask_ctm;
    int smask_w;
    int smask_h;
    float *smask_lum;
} bp_func_cache;

static bp_ps_func *bp_func_cache_get(bp_func_cache *fc, bp_doc *doc, bp_arena *arena, bp_val *fn_val) {
    if (!fn_val) return NULL;
    for (int i = 0; i < BP_FUNC_CACHE_SLOTS; i++) {
        if (fc->slots[i].key == fn_val) return fc->slots[i].fn;
    }
    bp_ps_func *fn = bp_func_compile(doc, arena, fn_val);
    if (!fn) return NULL;
    int idx = fc->next_evict;
    fc->next_evict = (fc->next_evict + 1) % BP_FUNC_CACHE_SLOTS;
    if (fc->slots[idx].fn) bp_func_free(fc->slots[idx].fn);
    fc->slots[idx].key = fn_val;
    fc->slots[idx].fn = fn;
    return fn;
}

static void bp_func_cache_destroy(bp_func_cache *fc) {
    for (int i = 0; i < BP_FUNC_CACHE_SLOTS; i++) {
        if (fc->slots[i].fn) {
            bp_func_free(fc->slots[i].fn);
            fc->slots[i].fn = NULL;
            fc->slots[i].key = NULL;
        }
    }
    free(fc->smask_lum);
    fc->smask_lum = NULL;
    fc->smask_key = NULL;
    fc->smask_w = 0;
    fc->smask_h = 0;
}

/* ==================== Resource Lookup Cache ==================== */

#define BP_RES_CACHE_SLOTS 64

typedef struct bp_res_cache_slot {
    const bp_val *dict;
    char key[64];
    bp_val *val;
} bp_res_cache_slot;

typedef struct bp_res_cache {
    bp_res_cache_slot slots[BP_RES_CACHE_SLOTS];
} bp_res_cache;

static bp_val *bp_res_lookup(bp_res_cache *rc, bp_doc *doc, bp_arena *arena,
                             const bp_val *resources, const char *subdict_name, const char *name) {
    if (!resources || resources->type != BP_VAL_DICT || !name) return NULL;
    bp_val *sub = NULL;
    /* Lookup subdict in resources */
    uint32_t h1 = 2166136261u;
    for (const char *p = subdict_name; *p; p++) h1 = (h1 ^ (uint8_t)*p) * 16777619u;
    h1 ^= (uint32_t)((uintptr_t)resources >> 4);
    bp_res_cache_slot *s1 = &rc->slots[h1 & (BP_RES_CACHE_SLOTS - 1)];
    if (s1->dict == resources && strcmp(s1->key, subdict_name) == 0) {
        sub = s1->val;
    } else {
        sub = bp_dict_get_resolved(doc, arena, resources, subdict_name);
        if (strlen(subdict_name) < sizeof(s1->key)) {
            s1->dict = resources;
            strcpy(s1->key, subdict_name);
            s1->val = sub;
        }
    }
    if (!sub || sub->type != BP_VAL_DICT) return NULL;

    uint32_t h2 = 2166136261u;
    for (const char *p = name; *p; p++) h2 = (h2 ^ (uint8_t)*p) * 16777619u;
    h2 ^= (uint32_t)((uintptr_t)sub >> 4);
    bp_res_cache_slot *s2 = &rc->slots[h2 & (BP_RES_CACHE_SLOTS - 1)];
    if (s2->dict == sub && strcmp(s2->key, name) == 0) {
        return s2->val;
    }
    bp_val *res = bp_dict_get_resolved(doc, arena, sub, name);
    if (strlen(name) < sizeof(s2->key)) {
        s2->dict = sub;
        strcpy(s2->key, name);
        s2->val = res;
    }
    return res;
}

/* ==================== Color Space Resolution ==================== */

static bp_cs_kind bp_classify_cs(bp_doc *doc, bp_arena *arena, bp_val *cs_val, bp_val **out_obj) {
    *out_obj = NULL;
    if (!cs_val) return BP_CS_RGB;
    cs_val = bp_resolve(doc, arena, cs_val);
    if (!cs_val) return BP_CS_RGB;

    if (cs_val->type == BP_VAL_NAME) {
        const char *s = cs_val->u.str.s;
        if (strcmp(s, "DeviceGray") == 0 || strcmp(s, "G") == 0) return BP_CS_GRAY;
        if (strcmp(s, "DeviceRGB") == 0 || strcmp(s, "RGB") == 0) return BP_CS_RGB;
        if (strcmp(s, "DeviceCMYK") == 0 || strcmp(s, "CMYK") == 0) return BP_CS_CMYK;
        if (strcmp(s, "Pattern") == 0) return BP_CS_PATTERN;
        return BP_CS_RGB;
    }
    if (cs_val->type == BP_VAL_ARRAY && cs_val->u.arr.len > 0) {
        bp_val *tag = bp_resolve(doc, arena, cs_val->u.arr.items[0]);
        if (bp_val_is_name(tag, "CalGray")) return BP_CS_GRAY;
        if (bp_val_is_name(tag, "CalRGB")) { *out_obj = cs_val; return BP_CS_CALRGB; }
        if (bp_val_is_name(tag, "Lab")) { *out_obj = cs_val; return BP_CS_LAB; }
        if (bp_val_is_name(tag, "Pattern")) { *out_obj = cs_val; return BP_CS_PATTERN; }
        if (bp_val_is_name(tag, "Indexed")) { *out_obj = cs_val; return BP_CS_INDEXED; }
        if (bp_val_is_name(tag, "Separation")) { *out_obj = cs_val; return BP_CS_SEPARATION; }
        if (bp_val_is_name(tag, "DeviceN")) { *out_obj = cs_val; return BP_CS_DEVICEN; }
        if (bp_val_is_name(tag, "ICCBased") && cs_val->u.arr.len >= 2) {
            bp_val *stm = bp_resolve(doc, arena, cs_val->u.arr.items[1]);
            if (stm && stm->type == BP_VAL_STREAM) {
                if (bp_icc_available()) {
                    *out_obj = stm;
                    return BP_CS_ICC;
                }
                bp_val *nv = bp_dict_get_resolved(doc, arena, stm->u.stream.dict, "N");
                int64_t n = bp_val_int(nv, 3);
                if (n == 1) return BP_CS_GRAY;
                if (n == 4) return BP_CS_CMYK;
            }
            return BP_CS_RGB;
        }
    }
    return BP_CS_RGB;
}

static void bp_eval_color_depth(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                                bp_cs_kind cs, bp_val *cs_obj,
                                const double *comps, int n_comps, float out_rgb[3], int depth) {
    if (n_comps <= 0 || depth > 8) return;
    switch (cs) {
    case BP_CS_GRAY: {
        float g = bp_clampf((float)comps[0], 0.0f, 1.0f);
        out_rgb[0] = out_rgb[1] = out_rgb[2] = g;
        break;
    }
    case BP_CS_RGB: {
        if (n_comps >= 3) {
            out_rgb[0] = bp_clampf((float)comps[0], 0.0f, 1.0f);
            out_rgb[1] = bp_clampf((float)comps[1], 0.0f, 1.0f);
            out_rgb[2] = bp_clampf((float)comps[2], 0.0f, 1.0f);
        } else {
            float g = bp_clampf((float)comps[0], 0.0f, 1.0f);
            out_rgb[0] = out_rgb[1] = out_rgb[2] = g;
        }
        break;
    }
    case BP_CS_CMYK: {
        if (n_comps >= 4) {
            bp_cmyk_to_rgb((float)comps[0], (float)comps[1], (float)comps[2], (float)comps[3], out_rgb);
        }
        break;
    }
    case BP_CS_CALRGB: {
        double a = (n_comps >= 1) ? bp_clampd(comps[0], 0.0, 1.0) : 0.0;
        double bb = (n_comps >= 2) ? bp_clampd(comps[1], 0.0, 1.0) : a;
        double cc = (n_comps >= 3) ? bp_clampd(comps[2], 0.0, 1.0) : a;
        double gam[3] = {1.0, 1.0, 1.0};
        double mat[9] = {1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
        double wp[3] = {0.9505, 1.0, 1.0890};
        bp_val *cd = (cs_obj && cs_obj->type == BP_VAL_ARRAY && cs_obj->u.arr.len >= 2)
                     ? bp_resolve(doc, arena, cs_obj->u.arr.items[1]) : NULL;
        if (cd && cd->type == BP_VAL_DICT) {
            bp_val *gv = bp_dict_get_resolved(doc, arena, cd, "Gamma");
            if (gv && gv->type == BP_VAL_ARRAY && gv->u.arr.len >= 3) {
                for (int i = 0; i < 3; i++) {
                    double v = bp_val_num(bp_resolve(doc, arena, gv->u.arr.items[i]), 1.0);
                    if (v > 0.0 && isfinite(v)) gam[i] = v;
                }
            }
            bp_val *mv = bp_dict_get_resolved(doc, arena, cd, "Matrix");
            if (mv && mv->type == BP_VAL_ARRAY && mv->u.arr.len >= 9) {
                for (int i = 0; i < 9; i++) {
                    double v = bp_val_num(bp_resolve(doc, arena, mv->u.arr.items[i]), mat[i]);
                    if (isfinite(v)) mat[i] = v;
                }
            }
            bp_val *wv = bp_dict_get_resolved(doc, arena, cd, "WhitePoint");
            if (wv && wv->type == BP_VAL_ARRAY && wv->u.arr.len >= 3) {
                for (int i = 0; i < 3; i++) {
                    double v = bp_val_num(bp_resolve(doc, arena, wv->u.arr.items[i]), wp[i]);
                    if (v > 1e-6 && isfinite(v)) wp[i] = v;
                }
            }
        }
        double ag = (gam[0] == 1.0) ? a : pow(a, gam[0]);
        double bg = (gam[1] == 1.0) ? bb : pow(bb, gam[1]);
        double cg = (gam[2] == 1.0) ? cc : pow(cc, gam[2]);
        double X = (mat[0] * ag + mat[3] * bg + mat[6] * cg) * (0.9505 / wp[0]);
        double Y = (mat[1] * ag + mat[4] * bg + mat[7] * cg) * (1.0000 / wp[1]);
        double Z = (mat[2] * ag + mat[5] * bg + mat[8] * cg) * (1.0890 / wp[2]);
        double rl =  3.2406 * X - 1.5372 * Y - 0.4986 * Z;
        double gl = -0.9689 * X + 1.8758 * Y + 0.0415 * Z;
        double bl =  0.0557 * X - 0.2040 * Y + 1.0570 * Z;
        double lin[3] = {rl, gl, bl};
        for (int i = 0; i < 3; i++) {
            double v = lin[i] < 0.0 ? 0.0 : (lin[i] > 1.0 ? 1.0 : lin[i]);
            out_rgb[i] = (float)((v <= 0.0031308) ? (12.92 * v) : (1.055 * pow(v, 1.0 / 2.4) - 0.055));
        }
        break;
    }
    case BP_CS_LAB: {
        if (n_comps >= 3) {
            bp_lab_to_rgb((float)comps[0], (float)comps[1], (float)comps[2], out_rgb);
        }
        break;
    }
    case BP_CS_ICC: {
        int n = 3;
        if (cs_obj && cs_obj->type == BP_VAL_STREAM) {
            n = (int)bp_val_int(bp_dict_get_resolved(doc, arena, cs_obj->u.stream.dict, "N"), 3);
            if ((n == 1 || n == 3 || n == 4) &&
                bp_vec_icc_eval(doc, arena, cs_obj, n, comps, n_comps, out_rgb)) {
                break;
            }
        }
        bp_cs_kind fb = (n == 1) ? BP_CS_GRAY : ((n == 4) ? BP_CS_CMYK : BP_CS_RGB);
        bp_eval_color_depth(doc, arena, fc, fb, NULL, comps, n_comps, out_rgb, depth + 1);
        break;
    }
    case BP_CS_SEPARATION:
    case BP_CS_DEVICEN: {
        if (!cs_obj || cs_obj->type != BP_VAL_ARRAY || cs_obj->u.arr.len < 4) {
            float g = 1.0f - bp_clampf((float)comps[0], 0.0f, 1.0f);
            out_rgb[0] = out_rgb[1] = out_rgb[2] = g;
            break;
        }
        bp_val *alt_val = bp_resolve(doc, arena, cs_obj->u.arr.items[2]);
        bp_val *fn_val = bp_resolve(doc, arena, cs_obj->u.arr.items[3]);
        bp_val *alt_obj = NULL;
        bp_cs_kind alt_kind = bp_classify_cs(doc, arena, alt_val, &alt_obj);
        int n_out = (alt_kind == BP_CS_CMYK) ? 4 : ((alt_kind == BP_CS_GRAY) ? 1 : 3);
        if (alt_kind == BP_CS_ICC && alt_obj && alt_obj->type == BP_VAL_STREAM) {
            int64_t n_icc = bp_val_int(bp_dict_get_resolved(doc, arena, alt_obj->u.stream.dict, "N"), 3);
            if (n_icc == 1 || n_icc == 3 || n_icc == 4) n_out = (int)n_icc;
        }
        double out_c[8] = {0};
        bp_ps_func *fn = bp_func_cache_get(fc, doc, arena, fn_val);
        if (fn) {
            bp_func_eval(fn, comps, n_comps, out_c, n_out);
            bp_eval_color_depth(doc, arena, fc, alt_kind, alt_obj, out_c, n_out, out_rgb, depth + 1);
        } else {
            float g = 1.0f - bp_clampf((float)comps[0], 0.0f, 1.0f);
            out_rgb[0] = out_rgb[1] = out_rgb[2] = g;
        }
        break;
    }
    case BP_CS_INDEXED: {
        if (!cs_obj || cs_obj->type != BP_VAL_ARRAY || cs_obj->u.arr.len < 4) break;
        bp_val *base_val = bp_resolve(doc, arena, cs_obj->u.arr.items[1]);
        int hival = (int)bp_val_int(bp_resolve(doc, arena, cs_obj->u.arr.items[2]), 255);
        bp_val *lut_val = bp_resolve(doc, arena, cs_obj->u.arr.items[3]);
        bp_val *base_obj = NULL;
        bp_cs_kind base_kind = bp_classify_cs(doc, arena, base_val, &base_obj);
        int n_base = (base_kind == BP_CS_CMYK) ? 4 : ((base_kind == BP_CS_GRAY) ? 1 : 3);
        int idx = (int)(comps[0] + 0.5);
        if (idx < 0) idx = 0;
        if (hival < 0) hival = 0;
        if (hival > 255) hival = 255;
        if (idx > hival) idx = hival;

        const uint8_t *lut = NULL;
        size_t lut_len = 0;
        uint8_t *decoded = NULL;
        if (lut_val && lut_val->type == BP_VAL_STR) {
            lut = (const uint8_t *)lut_val->u.str.s;
            lut_len = lut_val->u.str.len;
        } else if (lut_val && lut_val->type == BP_VAL_STREAM) {
            decoded = bp_decode_stream(doc, arena, lut_val, &lut_len);
            lut = decoded;
        }
        if (lut && n_base > 0 && n_base <= 4 &&
            (size_t)idx * (size_t)n_base + (size_t)n_base <= lut_len) {
            double bc[4] = {0};
            for (int k = 0; k < n_base; k++) bc[k] = lut[(size_t)idx * (size_t)n_base + (size_t)k] / 255.0;
            bp_eval_color_depth(doc, arena, fc, base_kind, base_obj, bc, n_base, out_rgb, depth + 1);
        }
        free(decoded);
        break;
    }
    case BP_CS_PATTERN:
        if (n_comps > 0 && cs_obj && cs_obj->type == BP_VAL_ARRAY && cs_obj->u.arr.len >= 2) {
            bp_val *under_val = bp_resolve(doc, arena, cs_obj->u.arr.items[1]);
            bp_val *under_obj = NULL;
            bp_cs_kind under_kind = bp_classify_cs(doc, arena, under_val, &under_obj);
            if (under_kind != BP_CS_PATTERN) {
                bp_eval_color_depth(doc, arena, fc, under_kind, under_obj, comps, n_comps, out_rgb, depth + 1);
            }
        } else if (n_comps == 1) {
            float g = bp_clampf((float)comps[0], 0.0f, 1.0f);
            out_rgb[0] = out_rgb[1] = out_rgb[2] = g;
        } else if (n_comps == 3) {
            out_rgb[0] = bp_clampf((float)comps[0], 0.0f, 1.0f);
            out_rgb[1] = bp_clampf((float)comps[1], 0.0f, 1.0f);
            out_rgb[2] = bp_clampf((float)comps[2], 0.0f, 1.0f);
        } else if (n_comps >= 4) {
            bp_cmyk_to_rgb((float)comps[0], (float)comps[1], (float)comps[2], (float)comps[3], out_rgb);
        }
        break;
    default:
        break;
    }
}

static void bp_eval_color(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                          bp_cs_kind cs, bp_val *cs_obj,
                          const double *comps, int n_comps, float out_rgb[3]) {
    bp_eval_color_depth(doc, arena, fc, cs, cs_obj, comps, n_comps, out_rgb, 0);
}

/* ISO 32000-1 §8.6.3 & Table 74: cs/CS also sets the current colour to the
 * colour space's initial colour (black for DeviceGray/RGB/CMYK, entry 0 for
 * Indexed, tint 1.0 for Separation/DeviceN). */
static void bp_set_cs_initial_color(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                                    bp_cs_kind cs, bp_val *cs_obj, float out_rgb[3]) {
    switch (cs) {
    case BP_CS_GRAY:
    case BP_CS_RGB:
    case BP_CS_CMYK:
    case BP_CS_CALRGB:
        out_rgb[0] = out_rgb[1] = out_rgb[2] = 0.0f;
        break;
    case BP_CS_LAB:
    case BP_CS_ICC: {
        double zeros[4] = {0.0, 0.0, 0.0, 0.0};
        bp_eval_color(doc, arena, fc, cs, cs_obj, zeros, 4, out_rgb);
        break;
    }
    case BP_CS_INDEXED: {
        double z = 0.0;
        bp_eval_color(doc, arena, fc, cs, cs_obj, &z, 1, out_rgb);
        break;
    }
    case BP_CS_SEPARATION:
    case BP_CS_DEVICEN: {
        double ones[16];
        for (int i = 0; i < 16; i++) ones[i] = 1.0;
        bp_eval_color(doc, arena, fc, cs, cs_obj, ones, 16, out_rgb);
        break;
    }
    case BP_CS_PATTERN:
    default:
        break;
    }
}

/* ==================== Graphics State ==================== */

#define BP_MAX_GSTATE 64
#define BP_MAX_OPS    64

/* Type 3 CharProc bookkeeping (d0/d1 operands, captured by the cold-op handler).
 * Depth/budget values bound recursion through glyph descriptions that show text. */
#define BP_TYPE3_MAX_NESTING    8
#define BP_TYPE3_GLYPH_BUDGET   262144u

typedef struct bp_t3_metrics {
    bool have_width;      /* d0 or d1 seen: wx/wy valid */
    bool have_bbox;       /* d1 seen: bbox[] valid */
    double wx, wy;        /* horizontal/vertical displacement in glyph space */
    double bbox[4];       /* d1 glyph bounding box [llx lly urx ury] in glyph space */
} bp_t3_metrics;

typedef struct bp_gstate {
    bp_mat ctm;
    bp_mat base_ctm;
    bool lock_color; /* true after Type 3 d1 or inside PaintType 2 uncolored pattern */
    float fill_rgb[3];
    float stroke_rgb[3];
    bp_cs_kind fill_cs;
    bp_cs_kind stroke_cs;
    bp_val *fill_cs_obj;
    bp_val *stroke_cs_obj;
    char fill_pat_name[256];
    char stroke_pat_name[256];

    float fill_alpha;
    float stroke_alpha;
    bp_blend_mode bm;
    bp_val *smask_dict;
    bp_mat smask_ctm;

    double line_width;
    int line_cap;
    int line_join;
    double miter_limit;
    double dash_arr[16];
    int dash_len;
    double dash_phase;

    uint8_t *clip_mask;
    bool clip_owned;
    bool clip_has_bbox;
    int clip_x0, clip_y0, clip_x1, clip_y1;

    /* Text clipping (rendering modes 4-7): glyph outlines shown in the current
     * text object, accumulated in device space and intersected with clip_mask at
     * ET. The accumulator is copy-on-write across q/Q; the stack entry whose
     * text_clip_owned flag is set owns and frees it. */
    bp_path *text_clip;
    bool text_clip_owned;

    /* Text state */
    char font_name[256];
    char base_font[128];
    const bp_val *font_res_dict;
    bp_pdf_font *pdf_font;
    double font_size;
    bp_mat tm;
    bp_mat tlm;
    double leading;
    double char_space;
    double word_space;
    double h_scale;
    double text_rise;
    int render_mode;

    /* Native Type 3 fonts. type3_font is the /Subtype /Type3 font dictionary selected by
     * Tf, type3_resources the resources in effect there (used when the font has no
     * /Resources of its own). type3_depth counts nested glyph descriptions and
     * type3_budget is the shared work budget of the enclosing text-show operation. */
    const bp_val *type3_font;
    const bp_val *type3_resources;
    int type3_depth;
    uint32_t *type3_budget;
} bp_gstate;

static void bp_gstate_init_default(bp_gstate *gs, bp_mat base_ctm) {
    memset(gs, 0, sizeof(*gs));
    gs->ctm = base_ctm;
    gs->base_ctm = base_ctm;
    gs->fill_cs = BP_CS_GRAY;
    gs->stroke_cs = BP_CS_GRAY;
    gs->fill_alpha = 1.0f;
    gs->stroke_alpha = 1.0f;
    gs->bm = BP_BM_NORMAL;
    gs->line_width = 1.0;
    gs->miter_limit = 10.0;
    gs->tm = bp_mat_identity();
    gs->tlm = bp_mat_identity();
    gs->h_scale = 100.0;
    strcpy(gs->base_font, "Helvetica");
}

static bool bp_gstate_ensure_clip_owned(bp_gstate *gs, int w, int h) {
    if (gs->clip_owned && gs->clip_mask) return true;
    size_t sz = (size_t)w * (size_t)h;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) return false;
    if (gs->clip_mask) {
        memcpy(buf, gs->clip_mask, sz);
    } else {
        memset(buf, 255, sz);
    }
    gs->clip_mask = buf;
    gs->clip_owned = true;
    return true;
}

/* ==================== Type 3 Fonts: Encoding, Selection, CharProcs ==================== */

/* Code -> glyph-name tables for the four base encodings that a Type 3 /Encoding may
 * name (or inherit through /BaseEncoding). Names are offsets into bp_t3_name_pool;
 * offset 0 is ".notdef". The pool is the Adobe encoding vectors as shipped by
 * ReportLab's _fontdata_enc_* tables (Standard, WinAnsi, MacRoman, Symbol). */
static const char bp_t3_name_pool[] =
    ".notdef\0space\0exclam\0quotedbl\0numbersign\0dollar\0percent\0ampersand\0quote"
    "right\0parenleft\0parenright\0asterisk\0plus\0comma\0hyphen\0period\0slash\0zer"
    "o\0one\0two\0three\0four\0five\0six\0seven\0eight\0nine\0colon\0semicolon\0less"
    "\0equal\0greater\0question\0at\0A\0B\0C\0D\0E\0F\0G\0H\0I\0J\0K\0L\0M\0N\0O\0P\0"
    "Q\0R\0S\0T\0U\0V\0W\0X\0Y\0Z\0bracketleft\0backslash\0bracketright\0asciicircum"
    "\0underscore\0quoteleft\0a\0b\0c\0d\0e\0f\0g\0h\0i\0j\0k\0l\0m\0n\0o\0p\0q\0r\0"
    "s\0t\0u\0v\0w\0x\0y\0z\0braceleft\0bar\0braceright\0asciitilde\0exclamdown\0cen"
    "t\0sterling\0fraction\0yen\0florin\0section\0currency\0quotesingle\0quotedbllef"
    "t\0guillemotleft\0guilsinglleft\0guilsinglright\0fi\0fl\0endash\0dagger\0dagger"
    "dbl\0periodcentered\0paragraph\0bullet\0quotesinglbase\0quotedblbase\0quotedblr"
    "ight\0guillemotright\0ellipsis\0perthousand\0questiondown\0grave\0acute\0circum"
    "flex\0tilde\0macron\0breve\0dotaccent\0dieresis\0ring\0cedilla\0hungarumlaut\0o"
    "gonek\0caron\0emdash\0AE\0ordfeminine\0Lslash\0Oslash\0OE\0ordmasculine\0ae\0do"
    "tlessi\0lslash\0oslash\0oe\0germandbls\0Euro\0Scaron\0Zcaron\0trademark\0scaron"
    "\0zcaron\0Ydieresis\0brokenbar\0copyright\0logicalnot\0registered\0degree\0plus"
    "minus\0twosuperior\0threesuperior\0mu\0onesuperior\0onequarter\0onehalf\0threeq"
    "uarters\0Agrave\0Aacute\0Acircumflex\0Atilde\0Adieresis\0Aring\0Ccedilla\0Egrav"
    "e\0Eacute\0Ecircumflex\0Edieresis\0Igrave\0Iacute\0Icircumflex\0Idieresis\0Eth\0"
    "Ntilde\0Ograve\0Oacute\0Ocircumflex\0Otilde\0Odieresis\0multiply\0Ugrave\0Uacut"
    "e\0Ucircumflex\0Udieresis\0Yacute\0Thorn\0agrave\0aacute\0acircumflex\0atilde\0"
    "adieresis\0aring\0ccedilla\0egrave\0eacute\0ecircumflex\0edieresis\0igrave\0iac"
    "ute\0icircumflex\0idieresis\0eth\0ntilde\0ograve\0oacute\0ocircumflex\0otilde\0"
    "odieresis\0divide\0ugrave\0uacute\0ucircumflex\0udieresis\0yacute\0thorn\0ydier"
    "esis\0universal\0existential\0suchthat\0asteriskmath\0minus\0congruent\0Alpha\0"
    "Beta\0Chi\0Delta\0Epsilon\0Phi\0Gamma\0Eta\0Iota\0theta1\0Kappa\0Lambda\0Mu\0Nu"
    "\0Omicron\0Pi\0Theta\0Rho\0Sigma\0Tau\0Upsilon\0sigma1\0Omega\0Xi\0Psi\0Zeta\0t"
    "herefore\0perpendicular\0radicalex\0alpha\0beta\0chi\0delta\0epsilon\0phi\0gamm"
    "a\0eta\0iota\0phi1\0kappa\0lambda\0nu\0omicron\0pi\0theta\0rho\0sigma\0tau\0ups"
    "ilon\0omega1\0omega\0xi\0psi\0zeta\0similar\0Upsilon1\0minute\0lessequal\0infin"
    "ity\0club\0diamond\0heart\0spade\0arrowboth\0arrowleft\0arrowup\0arrowright\0ar"
    "rowdown\0second\0greaterequal\0proportional\0partialdiff\0notequal\0equivalence"
    "\0approxequal\0arrowvertex\0arrowhorizex\0carriagereturn\0aleph\0Ifraktur\0Rfra"
    "ktur\0weierstrass\0circlemultiply\0circleplus\0emptyset\0intersection\0union\0p"
    "ropersuperset\0reflexsuperset\0notsubset\0propersubset\0reflexsubset\0element\0"
    "notelement\0angle\0gradient\0registerserif\0copyrightserif\0trademarkserif\0pro"
    "duct\0radical\0dotmath\0logicaland\0logicalor\0arrowdblboth\0arrowdblleft\0arro"
    "wdblup\0arrowdblright\0arrowdbldown\0lozenge\0angleleft\0registersans\0copyrigh"
    "tsans\0trademarksans\0summation\0parenlefttp\0parenleftex\0parenleftbt\0bracket"
    "lefttp\0bracketleftex\0bracketleftbt\0bracelefttp\0braceleftmid\0braceleftbt\0b"
    "raceex\0angleright\0integral\0integraltp\0integralex\0integralbt\0parenrighttp\0"
    "parenrightex\0parenrightbt\0bracketrighttp\0bracketrightex\0bracketrightbt\0bra"
    "cerighttp\0bracerightmid\0bracerightbt\0"
;
static const uint16_t bp_t3_enc_standard[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    8, 14, 21, 30, 41, 48, 56, 66, 77, 87, 98, 107, 112, 118, 125, 132,
    138, 143, 147, 151, 157, 162, 167, 171, 177, 183, 188, 194, 204, 209, 215, 223,
    232, 235, 237, 239, 241, 243, 245, 247, 249, 251, 253, 255, 257, 259, 261, 263,
    265, 267, 269, 271, 273, 275, 277, 279, 281, 283, 285, 287, 299, 309, 322, 334,
    345, 355, 357, 359, 361, 363, 365, 367, 369, 371, 373, 375, 377, 379, 381, 383,
    385, 387, 389, 391, 393, 395, 397, 399, 401, 403, 405, 407, 417, 421, 432, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 443, 454, 459, 468, 477, 481, 488, 496, 505, 517, 530, 544, 558, 573, 576,
    0, 579, 586, 593, 603, 0, 618, 628, 635, 650, 663, 677, 692, 701, 0, 713,
    0, 726, 732, 738, 749, 755, 762, 768, 778, 0, 787, 792, 0, 800, 813, 820,
    826, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 833, 0, 836, 0, 0, 0, 0, 848, 855, 862, 865, 0, 0, 0, 0,
    0, 878, 0, 0, 0, 881, 0, 0, 890, 897, 904, 907, 0, 0, 0, 0,
};

static const uint16_t bp_t3_enc_winansi[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    8, 14, 21, 30, 41, 48, 56, 505, 77, 87, 98, 107, 112, 118, 125, 132,
    138, 143, 147, 151, 157, 162, 167, 171, 177, 183, 188, 194, 204, 209, 215, 223,
    232, 235, 237, 239, 241, 243, 245, 247, 249, 251, 253, 255, 257, 259, 261, 263,
    265, 267, 269, 271, 273, 275, 277, 279, 281, 283, 285, 287, 299, 309, 322, 334,
    726, 355, 357, 359, 361, 363, 365, 367, 369, 371, 373, 375, 377, 379, 381, 383,
    385, 387, 389, 391, 393, 395, 397, 399, 401, 403, 405, 407, 417, 421, 432, 628,
    918, 628, 635, 481, 650, 692, 586, 593, 738, 701, 923, 544, 862, 628, 930, 628,
    628, 345, 66, 517, 663, 628, 579, 826, 749, 937, 947, 558, 904, 628, 954, 961,
    8, 443, 454, 459, 496, 477, 971, 488, 778, 981, 836, 530, 991, 118, 1002, 755,
    1013, 1020, 1030, 1042, 732, 1056, 618, 603, 792, 1059, 865, 677, 1071, 1082, 1090, 713,
    1104, 1111, 1118, 1130, 1137, 1147, 833, 1153, 1162, 1169, 1176, 1188, 1198, 1205, 1212, 1224,
    1234, 1238, 1245, 1252, 1259, 1271, 1278, 1288, 855, 1297, 1304, 1311, 1323, 1333, 1340, 907,
    1346, 1353, 1360, 1372, 1379, 1389, 878, 1395, 1404, 1411, 1418, 1430, 1440, 1447, 1454, 1466,
    1476, 1480, 1487, 1494, 1501, 1513, 1520, 1530, 897, 1537, 1544, 1551, 1563, 1573, 1580, 1586,
};

static const uint16_t bp_t3_enc_macroman[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    8, 14, 21, 30, 41, 48, 56, 505, 77, 87, 98, 107, 112, 118, 125, 132,
    138, 143, 147, 151, 157, 162, 167, 171, 177, 183, 188, 194, 204, 209, 215, 223,
    232, 235, 237, 239, 241, 243, 245, 247, 249, 251, 253, 255, 257, 259, 261, 263,
    265, 267, 269, 271, 273, 275, 277, 279, 281, 283, 285, 287, 299, 309, 322, 334,
    726, 355, 357, 359, 361, 363, 365, 367, 369, 371, 373, 375, 377, 379, 381, 383,
    385, 387, 389, 391, 393, 395, 397, 399, 401, 403, 405, 407, 417, 421, 432, 0,
    1137, 1147, 1153, 1169, 1238, 1278, 1323, 1353, 1346, 1360, 1379, 1372, 1389, 1395, 1411, 1404,
    1418, 1430, 1447, 1440, 1454, 1466, 1480, 1494, 1487, 1501, 1520, 1513, 1544, 1537, 1551, 1563,
    586, 1013, 454, 459, 488, 628, 618, 907, 1002, 981, 937, 732, 778, 0, 833, 855,
    0, 1020, 0, 0, 477, 1056, 0, 0, 0, 0, 0, 836, 865, 0, 878, 897,
    713, 443, 991, 0, 481, 0, 0, 530, 677, 692, 8, 1104, 1130, 1271, 862, 904,
    579, 826, 517, 663, 345, 66, 1530, 0, 1586, 961, 468, 496, 544, 558, 573, 576,
    593, 603, 635, 650, 701, 1118, 1176, 1111, 1188, 1162, 1205, 1212, 1224, 1198, 1252, 1259,
    0, 1245, 1304, 1311, 1297, 881, 738, 749, 755, 762, 768, 787, 792, 800, 813, 820,
};

static const uint16_t bp_t3_enc_symbol[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    8, 14, 1596, 30, 1606, 48, 56, 1618, 77, 87, 1627, 107, 112, 1640, 125, 132,
    138, 143, 147, 151, 157, 162, 167, 171, 177, 183, 188, 194, 204, 209, 215, 223,
    1646, 1656, 1662, 1667, 1671, 1677, 1685, 1689, 1695, 1699, 1704, 1711, 1717, 1724, 1727, 1730,
    1738, 1741, 1747, 1751, 1757, 1761, 1769, 1776, 1782, 1785, 1789, 287, 1794, 309, 1804, 334,
    1818, 1828, 1834, 1839, 1843, 1849, 1857, 1861, 1867, 1871, 1876, 1881, 1887, 1056, 1894, 1897,
    1905, 1908, 1914, 1918, 1924, 1928, 1936, 1943, 1949, 1952, 1956, 407, 417, 421, 1961, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    918, 1969, 1978, 1985, 468, 1995, 481, 2004, 2009, 2017, 2023, 2029, 2039, 2049, 2057, 2068,
    1013, 1020, 2078, 2085, 1288, 2098, 2111, 628, 1530, 2123, 2132, 2144, 692, 2156, 2168, 2181,
    2196, 2202, 2211, 2220, 2232, 2247, 2258, 2267, 2280, 2286, 2301, 2316, 2326, 2339, 2352, 2360,
    2371, 2377, 2386, 2400, 2415, 2430, 2438, 2446, 991, 2454, 2465, 2475, 2488, 2501, 2512, 2526,
    2539, 2547, 2557, 2570, 2584, 2598, 2608, 2620, 2632, 2644, 2658, 2672, 2686, 2698, 2711, 2723,
    0, 2731, 2742, 2751, 2762, 2773, 2784, 2797, 2810, 2823, 2838, 2853, 2868, 2881, 2895, 0,
};

static void bp_t3_build_encoding(bp_doc *doc, bp_arena *arena, bp_val *font, const char *out[256]) {
    bp_val *enc = bp_dict_get_resolved(doc, arena, font, "Encoding");
    bp_val *base = (enc && enc->type == BP_VAL_DICT)
                 ? bp_dict_get_resolved(doc, arena, enc, "BaseEncoding") : enc;
    const uint16_t *tab = bp_t3_enc_standard;
    if (base && base->type == BP_VAL_NAME) {
        const char *n = base->u.str.s;
        if (!strcmp(n, "WinAnsiEncoding")) tab = bp_t3_enc_winansi;
        else if (!strcmp(n, "MacRomanEncoding")) tab = bp_t3_enc_macroman;
        else if (!strcmp(n, "SymbolEncoding")) tab = bp_t3_enc_symbol;
    }
    for (int i = 0; i < 256; i++) out[i] = bp_t3_name_pool + tab[i];
    if (!enc || enc->type != BP_VAL_DICT) return;
    bp_val *diff = bp_dict_get_resolved(doc, arena, enc, "Differences");
    if (!diff || diff->type != BP_VAL_ARRAY) return;
    int64_t code = 256;
    for (int i = 0; i < diff->u.arr.len; i++) {
        bp_val *v = bp_resolve(doc, arena, diff->u.arr.items[i]);
        if (!v) continue;
        if (v->type == BP_VAL_INT) {
            code = v->u.i;
        } else if (v->type == BP_VAL_NAME && code >= 0 && code < 256) {
            out[code++] = v->u.str.s;
        }
    }
}

static bp_val *bp_t3_find_charproc(bp_doc *doc, bp_arena *arena, bp_val *charprocs,
                                   const char *name) {
    if (!charprocs || !name || !name[0]) return NULL;
    bp_val *cp = bp_dict_get_resolved(doc, arena, charprocs, name);
    return (cp && cp->type == BP_VAL_STREAM) ? cp : NULL;
}

/* A Type 3 font is rendered natively only when its CharProcs dictionary actually holds
 * glyph streams. Anything else keeps the pre-existing fallback font path. */
static bool bp_t3_font_usable(bp_doc *doc, bp_arena *arena, bp_val *fdict) {
    if (!fdict || fdict->type != BP_VAL_DICT) return false;
    if (!bp_val_is_name(bp_dict_get_resolved(doc, arena, fdict, "Subtype"), "Type3")) return false;
    bp_val *cp = bp_dict_get_resolved(doc, arena, fdict, "CharProcs");
    return cp && cp->type == BP_VAL_DICT && cp->u.dict.len > 0;
}

/* Tf implementation shared by the hot serial op, the parallel replay op and the cold
 * pbin op. Resolves the font once per (resources, name) pair and records whether it is
 * a native Type 3 font. */
static void bp_select_font(bp_doc *doc, bp_arena *arena, bp_res_cache *rc,
                           const bp_val *resources, bp_gstate *gs,
                           const uint8_t *fname, size_t flen) {
    if (gs->font_res_dict == resources && flen < sizeof(gs->font_name) &&
        strlen(gs->font_name) == flen && memcmp(gs->font_name, fname, flen) == 0) {
        return;
    }
    size_t cn = flen < sizeof(gs->font_name) - 1 ? flen : sizeof(gs->font_name) - 1;
    memcpy(gs->font_name, fname, cn);
    gs->font_name[cn] = '\0';
    gs->font_res_dict = resources;
    gs->type3_font = NULL;
    gs->type3_resources = NULL;
    gs->pdf_font = NULL;
    strcpy(gs->base_font, "Helvetica");
    bp_val *fdict = bp_res_lookup(rc, doc, arena, resources, "Font", gs->font_name);
    if (fdict && fdict->type == BP_VAL_DICT) {
        bp_val *bf = bp_dict_get_resolved(doc, arena, fdict, "BaseFont");
        if (bf && bf->type == BP_VAL_NAME)
            snprintf(gs->base_font, sizeof(gs->base_font), "%s", bf->u.str.s);
        if (bp_t3_font_usable(doc, arena, fdict)) {
            gs->type3_font = fdict;
            gs->type3_resources = resources;
            return;                     /* native CharProcs painting, no fallback face */
        }
        gs->pdf_font = bp_pdf_font_get(doc, arena, fdict, true);
    }
}

/* ==================== Form & Shading Helpers ==================== */

static int bp_quantize_bucket(double dim, int max_dim) {
    if (max_dim < 64) max_dim = 64;
    int b;
    if (dim <= 64.5) b = 64;
    else if (dim <= 128.5) b = 128;
    else if (dim <= 256.5) b = 256;
    else if (dim <= 512.5) b = 512;
    else if (dim <= 640.5) b = 640;
    else if (dim <= 768.5) b = 768;
    else if (dim <= 1024.5) b = 1024;
    else b = (int)ceil(dim);
    if (b > max_dim) b = max_dim;
    return b;
}

static uint8_t *bp_form_cache_lookup(bp_doc *doc, int obj_num, int cw, int ch,
                                     uint64_t gs_hash, double bbox_out[4]) {
    if (obj_num <= 0) return NULL;
    pthread_mutex_lock(&doc->cache_mu);
    for (int i = 0; i < doc->form_cache_len; i++) {
        bp_form_cache_entry *e = &doc->form_cache[i];
        if (e->obj_num == obj_num && e->w == cw && e->h == ch && e->gs_hash == gs_hash) {
            memcpy(bbox_out, e->bbox, 4 * sizeof(double));
            uint8_t *rgba = e->rgba;
            pthread_mutex_unlock(&doc->cache_mu);
            return rgba;
        }
    }
    pthread_mutex_unlock(&doc->cache_mu);
    return NULL;
}

#define BP_FORM_CACHE_MAX_ENTRY_BYTES (4u * 1024u * 1024u)
#define BP_FORM_CACHE_MAX_TOTAL_BYTES (8u * 1024u * 1024u)

static uint8_t *bp_form_cache_insert(bp_doc *doc, int obj_num, int cw, int ch,
                                     uint64_t gs_hash,
                                     const double bbox[4], uint8_t *rgba, bool *owns_out) {
    if (owns_out) *owns_out = false;
    if (obj_num <= 0) {
        if (owns_out) *owns_out = true;
        return rgba;
    }
    size_t bytes = (size_t)cw * (size_t)ch * 4u;
    if (bytes > BP_FORM_CACHE_MAX_ENTRY_BYTES) {
        if (owns_out) *owns_out = true;
        return rgba;
    }
    pthread_mutex_lock(&doc->cache_mu);
    /* Check if another thread inserted while we rendered */
    for (int i = 0; i < doc->form_cache_len; i++) {
        bp_form_cache_entry *e = &doc->form_cache[i];
        if (e->obj_num == obj_num && e->w == cw && e->h == ch && e->gs_hash == gs_hash) {
            uint8_t *existing = e->rgba;
            pthread_mutex_unlock(&doc->cache_mu);
            free(rgba);
            return existing;
        }
    }
    size_t max_total = BP_FORM_CACHE_MAX_TOTAL_BYTES;
    if (doc->mem_budget_bytes > 0) {
        if (doc->mem_budget_bytes <= 40u * 1024u * 1024u) {
            max_total = 1u * 1024u * 1024u;
        } else if (doc->mem_budget_bytes <= 80u * 1024u * 1024u) {
            max_total = 2u * 1024u * 1024u;
        } else if (doc->mem_budget_bytes <= 160u * 1024u * 1024u) {
            max_total = 4u * 1024u * 1024u;
        }
    }
    if (bytes > max_total) {
        pthread_mutex_unlock(&doc->cache_mu);
        if (owns_out) *owns_out = true;
        return rgba;
    }
    /* FIFO eviction so form cache stays strictly within budget */
    while (doc->form_cache_len > 0 && doc->form_cache_bytes + bytes > max_total) {
        size_t ev_b = (size_t)doc->form_cache[0].w * (size_t)doc->form_cache[0].h * 4u;
        free(doc->form_cache[0].rgba);
        doc->form_cache_bytes = (doc->form_cache_bytes > ev_b) ? (doc->form_cache_bytes - ev_b) : 0u;
        memmove(&doc->form_cache[0], &doc->form_cache[1],
                (size_t)(doc->form_cache_len - 1) * sizeof(bp_form_cache_entry));
        doc->form_cache_len--;
    }
    if (doc->form_cache_len >= doc->form_cache_cap) {
        int new_cap = doc->form_cache_cap ? doc->form_cache_cap * 2 : 64;
        bp_form_cache_entry *na = (bp_form_cache_entry *)realloc(
            doc->form_cache, (size_t)new_cap * sizeof(bp_form_cache_entry));
        if (!na) {
            pthread_mutex_unlock(&doc->cache_mu);
            if (owns_out) *owns_out = true;
            return rgba;
        }
        doc->form_cache = na;
        doc->form_cache_cap = new_cap;
    }
    bp_form_cache_entry *e = &doc->form_cache[doc->form_cache_len++];
    e->obj_num = obj_num;
    e->w = cw;
    e->h = ch;
    e->gs_hash = gs_hash;
    memcpy(e->bbox, bbox, 4 * sizeof(double));
    e->rgba = rgba;
    e->has_alpha = true;
    doc->form_cache_bytes += bytes;
    pthread_mutex_unlock(&doc->cache_mu);
    return rgba;
}

static uint8_t *bp_sh_cache_lookup(bp_doc *doc, int obj_num, int w, int h, bp_mat ctm) {
    if (obj_num <= 0) return NULL;
    pthread_mutex_lock(&doc->cache_mu);
    for (int i = 0; i < doc->sh_cache_len; i++) {
        bp_shading_cache_entry *e = &doc->sh_cache[i];
        if (e->obj_num == obj_num && e->w == w && e->h == h &&
            fabs(e->ctm.a - ctm.a) < 1e-6 && fabs(e->ctm.b - ctm.b) < 1e-6 &&
            fabs(e->ctm.c - ctm.c) < 1e-6 && fabs(e->ctm.d - ctm.d) < 1e-6 &&
            fabs(e->ctm.e - ctm.e) < 1e-4 && fabs(e->ctm.f - ctm.f) < 1e-4) {
            uint8_t *rgba = e->rgba;
            pthread_mutex_unlock(&doc->cache_mu);
            return rgba;
        }
    }
    pthread_mutex_unlock(&doc->cache_mu);
    return NULL;
}

static uint8_t *bp_sh_cache_insert(bp_doc *doc, int obj_num, int w, int h, bp_mat ctm, uint8_t *rgba) {
    if (obj_num <= 0) return rgba;
    pthread_mutex_lock(&doc->cache_mu);
    for (int i = 0; i < doc->sh_cache_len; i++) {
        bp_shading_cache_entry *e = &doc->sh_cache[i];
        if (e->obj_num == obj_num && e->w == w && e->h == h &&
            fabs(e->ctm.a - ctm.a) < 1e-6 && fabs(e->ctm.b - ctm.b) < 1e-6 &&
            fabs(e->ctm.c - ctm.c) < 1e-6 && fabs(e->ctm.d - ctm.d) < 1e-6 &&
            fabs(e->ctm.e - ctm.e) < 1e-4 && fabs(e->ctm.f - ctm.f) < 1e-4) {
            uint8_t *existing = e->rgba;
            pthread_mutex_unlock(&doc->cache_mu);
            free(rgba);
            return existing;
        }
    }
    /* Keep at most 1 shading entry cached so sh_cache never grows unbounded */
    if (doc->sh_cache_len >= 1) {
        for (int i = 0; i < doc->sh_cache_len; i++) {
            free(doc->sh_cache[i].rgba);
        }
        doc->sh_cache_len = 0;
    }
    if (doc->sh_cache_len >= doc->sh_cache_cap) {
        int new_cap = doc->sh_cache_cap ? doc->sh_cache_cap * 2 : 4;
        bp_shading_cache_entry *na = (bp_shading_cache_entry *)realloc(
            doc->sh_cache, (size_t)new_cap * sizeof(bp_shading_cache_entry));
        if (!na) {
            pthread_mutex_unlock(&doc->cache_mu);
            return rgba;
        }
        doc->sh_cache = na;
        doc->sh_cache_cap = new_cap;
    }
    bp_shading_cache_entry *e = &doc->sh_cache[doc->sh_cache_len++];
    e->obj_num = obj_num;
    e->w = w;
    e->h = h;
    e->ctm = ctm;
    e->rgba = rgba;
    pthread_mutex_unlock(&doc->cache_mu);
    return rgba;
}

static bool bp_form_bbox_screen_bounds(bp_doc *doc, bp_arena *arena, const bp_val *fdict,
                                       bp_mat ctm, int surf_w, int surf_h,
                                       double *out_sx0, double *out_sy0,
                                       double *out_sx1, double *out_sy1) {
    double raw_bbox[4] = {0.0, 0.0, 1000.0, 1000.0};
    bp_val *bbox_val = bp_dict_get(fdict, "BBox");
    if (bbox_val) bp_read_rect(doc, arena, bbox_val, raw_bbox);
    double bx0 = raw_bbox[0] < raw_bbox[2] ? raw_bbox[0] : raw_bbox[2];
    double bx1 = raw_bbox[0] > raw_bbox[2] ? raw_bbox[0] : raw_bbox[2];
    double by0 = raw_bbox[1] < raw_bbox[3] ? raw_bbox[1] : raw_bbox[3];
    double by1 = raw_bbox[1] > raw_bbox[3] ? raw_bbox[1] : raw_bbox[3];
    if (bx1 - bx0 <= 1e-9 || by1 - by0 <= 1e-9) return false;

    bp_mat form_matrix = bp_mat_identity();
    bp_val *mat_val = bp_dict_get(fdict, "Matrix");
    if (mat_val) bp_read_matrix(doc, arena, mat_val, &form_matrix);
    bp_mat form_ctm = bp_mat_mul(form_matrix, ctm);

    double cx[4] = {bx0, bx1, bx0, bx1};
    double cy[4] = {by0, by0, by1, by1};
    double sx0 = 1e30, sy0 = 1e30, sx1 = -1e30, sy1 = -1e30;
    for (int i = 0; i < 4; i++) {
        double px, py;
        bp_mat_apply(form_ctm, cx[i], cy[i], &px, &py);
        if (px < sx0) sx0 = px;
        if (px > sx1) sx1 = px;
        if (py < sy0) sy0 = py;
        if (py > sy1) sy1 = py;
    }
    if (out_sx0) *out_sx0 = sx0;
    if (out_sy0) *out_sy0 = sy0;
    if (out_sx1) *out_sx1 = sx1;
    if (out_sy1) *out_sy1 = sy1;
    return !(sx1 < -1.0 || sx0 > (double)surf_w + 1.0 ||
             sy1 < -1.0 || sy0 > (double)surf_h + 1.0);
}


/* ==================== Pixel Premultiply Helpers ==================== */

/* Premultiply cw*ch RGBA8888 pixels by alpha in place, rounding exactly like
 * (v * a + 127) / 255.  Fully opaque vectors are skipped a chunk of eight at
 * a time and fully transparent vectors are written as zero bytes, so RGB left
 * under a zero alpha byte never survives into the premultiplied surface. */
static void bp_premul_rgba8_inplace(uint8_t *px, size_t npx) {
    size_t i = 0;
#if defined(__AVX2__)
    const __m256i amask = _mm256_set1_epi32((int)0xFF000000u);
    for (; i + 8u <= npx; i += 8u) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(px + i * 4u));
        __m256i va = _mm256_and_si256(v, amask);
        if (_mm256_testc_si256(va, amask)) continue; /* all opaque: nothing to do */
        if (_mm256_testz_si256(va, amask)) { /* all transparent: premultiplied pixels are zero */
            _mm256_storeu_si256((__m256i *)(void *)(px + i * 4u), _mm256_setzero_si256());
            continue;
        }
        for (size_t k = i; k < i + 8u; k++) {
            uint32_t a = px[k * 4u + 3u];
            if (a < 255u) {
                px[k * 4u + 0u] = (uint8_t)((px[k * 4u + 0u] * a + 127u) / 255u);
                px[k * 4u + 1u] = (uint8_t)((px[k * 4u + 1u] * a + 127u) / 255u);
                px[k * 4u + 2u] = (uint8_t)((px[k * 4u + 2u] * a + 127u) / 255u);
            }
        }
    }
#elif defined(__aarch64__)
    const uint32x4_t amask = vdupq_n_u32(0xFF000000u);
    const uint32x4_t vzero = vdupq_n_u32(0u);
    for (; i + 4u <= npx; i += 4u) {
        uint32x4_t v = vld1q_u32((const uint32_t *)(const void *)(px + i * 4u));
        uint32x4_t va = vandq_u32(v, amask);
        if (vminvq_u32(va) == 0xFF000000u) continue;
        if (vmaxvq_u32(va) == 0u) {
            vst1q_u32((uint32_t *)(void *)(px + i * 4u), vzero);
            continue;
        }
        for (size_t k = i; k < i + 4u; k++) {
            uint32_t a = px[k * 4u + 3u];
            if (a < 255u) {
                px[k * 4u + 0u] = (uint8_t)((px[k * 4u + 0u] * a + 127u) / 255u);
                px[k * 4u + 1u] = (uint8_t)((px[k * 4u + 1u] * a + 127u) / 255u);
                px[k * 4u + 2u] = (uint8_t)((px[k * 4u + 2u] * a + 127u) / 255u);
            }
        }
    }
#endif
    for (; i < npx; i++) {
        uint32_t a = px[i * 4u + 3u];
        if (a < 255u) {
            px[i * 4u + 0u] = (uint8_t)((px[i * 4u + 0u] * a + 127u) / 255u);
            px[i * 4u + 1u] = (uint8_t)((px[i * 4u + 1u] * a + 127u) / 255u);
            px[i * 4u + 2u] = (uint8_t)((px[i * 4u + 2u] * a + 127u) / 255u);
        }
    }
}

static bool bp_form_group_props(bp_doc *doc, bp_arena *arena, const bp_val *fdict,
                                bool *isolated, bool *knockout);
static bool bp_form_content_ctx_dep(bp_doc *doc, bp_arena *arena, const uint8_t *data, size_t len,
                                    const bp_val *resources, int depth,
                                    int *visited, int *nvis, int vcap);

static bool bp_scan_is_ws(uint8_t c);
static bool bp_scan_is_delim(uint8_t c);

/* ---- Text-bearing transparency groups ----------------------------------------
 * Supersampling a group whose content is text was measured slightly worse than
 * rasterising the group directly: the 4x texture snaps glyph bitmaps on a
 * 4x grid and the 4x4 filter then blurs edges that direct glyph coverage
 * already antialiases.  Vector/image groups keep the supersampled path. */
static bool bp_form_content_has_text(bp_doc *doc, bp_arena *arena, const bp_val *form_stm,
                                     const bp_val *resources, int depth,
                                     int *visited, int *nvis, int vcap) {
    if (!form_stm || form_stm->type != BP_VAL_STREAM || depth > 24) return false;
    size_t len = 0;
    uint8_t *data = bp_decode_stream(doc, arena, form_stm, &len);
    if (!data || len == 0) { free(data); return false; }
    bp_val *xod = bp_dict_get_resolved(doc, arena, resources, "XObject");
    bool found = false;
    size_t i = 0;
    const uint8_t *last_name = NULL;
    size_t last_len = 0;
    bool have_name = false;
    while (i < len && !found) {
        uint8_t c = data[i];
        if (bp_scan_is_ws(c)) { i++; continue; }
        if (c == '%') { while (i < len && data[i] != '\n' && data[i] != '\r') i++; continue; }
        if (c == '(') {
            int nest = 1;
            i++;
            while (i < len && nest > 0) {
                if (data[i] == '\\') { i += 2; continue; }
                if (data[i] == '(') nest++;
                else if (data[i] == ')') nest--;
                i++;
            }
            have_name = false;
            continue;
        }
        if (c == '<') {
            if (i + 1 < len && data[i + 1] == '<') { i += 2; }
            else {
                i++;
                while (i < len && data[i] != '>') i++;
                if (i < len) i++;
            }
            have_name = false;
            continue;
        }
        if (c == '>') {
            if (i + 1 < len && data[i + 1] == '>') i += 2; else i++;
            have_name = false;
            continue;
        }
        if (c == '[' || c == ']' || c == '{' || c == '}') { i++; have_name = false; continue; }
        if (c == '/') {
            size_t s0 = ++i;
            while (i < len && !bp_scan_is_delim(data[i])) i++;
            last_name = data + s0;
            last_len = i - s0;
            have_name = true;
            continue;
        }
        if (bp_scan_is_delim(c)) { i++; have_name = false; continue; }
        size_t s0 = i;
        while (i < len && !bp_scan_is_delim(data[i])) i++;
        size_t tl = i - s0;
        if ((tl == 2 && data[s0] == 'T' && (data[s0 + 1] == 'j' || data[s0 + 1] == 'J')) ||
            (tl == 1 && (data[s0] == '\'' || data[s0] == '"'))) {
            found = true;
            break;
        }
        if (tl == 2 && data[s0] == 'D' && data[s0 + 1] == 'o') {
            if (have_name && last_len > 0 && last_len < 120 && xod && xod->type == BP_VAL_DICT) {
                char key[128];
                memcpy(key, last_name, last_len);
                key[last_len] = '\0';
                bp_val *xo = bp_dict_get_resolved(doc, arena, xod, key);
                if (xo && xo->type == BP_VAL_STREAM) {
                    bp_val *xd = xo->u.stream.dict;
                    bp_val *sub = bp_dict_get_resolved(doc, arena, xd, "Subtype");
                    if (bp_val_is_name(sub, "Form")) {
                        const bp_val *fres = bp_dict_get_resolved(doc, arena, xd, "Resources");
                        if (!fres || fres->type != BP_VAL_DICT) fres = resources;
                        int objn = xo->u.stream.obj_num;
                        bool seen = false;
                        for (int v = 0; v < *nvis; v++) if (visited[v] == objn) { seen = true; break; }
                        if (!seen && objn > 0 && *nvis < vcap) {
                            visited[(*nvis)++] = objn;
                            if (bp_form_content_has_text(doc, arena, xo, fres, depth + 1,
                                                         visited, nvis, vcap)) found = true;
                        }
                    }
                }
            }
            have_name = false;
            continue;
        }
        if (tl == 2 && data[s0] == 'B' && data[s0 + 1] == 'I') {
            i = s0 + 2;
            while (i + 2 < len) {
                if (bp_scan_is_ws(data[i]) && data[i + 1] == 'E' && data[i + 2] == 'I' &&
                    (i + 3 >= len || bp_scan_is_delim(data[i + 3]) || bp_scan_is_ws(data[i + 3]))) {
                    i += 3;
                    break;
                }
                i++;
            }
            have_name = false;
            continue;
        }
        have_name = false;
    }
    free(data);
    return found;
}

static bool bp_render_form_group(bp_doc *doc, bp_arena *arena, const bp_val *form_stm,
                                 const bp_val *form_res, bp_mat form_ctm,
                                 double bx0, double by0, double bx1, double by1,
                                 bool is_group, bool isolated, bool knockout, bool passthrough,
                                 const float *eff_lum, float alpha, bp_blend_mode bm,
                                 bp_surface *surf, int num_threads, int depth,
                                 const bp_gstate *caller_gs);

static bool bp_gstate_is_default_paint(const bp_gstate *gs) {
    if (!gs) return true;
    return gs->fill_cs == BP_CS_GRAY && gs->stroke_cs == BP_CS_GRAY &&
           gs->fill_rgb[0] == 0.0f && gs->fill_rgb[1] == 0.0f && gs->fill_rgb[2] == 0.0f &&
           gs->stroke_rgb[0] == 0.0f && gs->stroke_rgb[1] == 0.0f && gs->stroke_rgb[2] == 0.0f &&
           gs->fill_pat_name[0] == '\0' && gs->stroke_pat_name[0] == '\0' &&
           !gs->lock_color &&
           gs->line_width == 1.0 && gs->line_cap == 0 && gs->line_join == 0 &&
           gs->miter_limit == 10.0 && gs->dash_len == 0 &&
           gs->font_size == 0.0 && gs->render_mode == 0;
}

static uint64_t bp_gstate_paint_hash(const bp_gstate *gs) {
    if (!gs || bp_gstate_is_default_paint(gs)) return 0u;
    uint64_t h = 14695981039346656037ULL;
#define BP_FHASH_BYTES(ptr, n) do { \
        const uint8_t *_b = (const uint8_t *)(ptr); \
        for (size_t _i = 0; _i < (size_t)(n); _i++) { h ^= _b[_i]; h *= 1099511628211ULL; } \
    } while (0)
    BP_FHASH_BYTES(&gs->fill_cs, sizeof(gs->fill_cs));
    BP_FHASH_BYTES(&gs->stroke_cs, sizeof(gs->stroke_cs));
    BP_FHASH_BYTES(gs->fill_rgb, sizeof(gs->fill_rgb));
    BP_FHASH_BYTES(gs->stroke_rgb, sizeof(gs->stroke_rgb));
    BP_FHASH_BYTES(&gs->lock_color, sizeof(gs->lock_color));
    BP_FHASH_BYTES(&gs->line_width, sizeof(gs->line_width));
    BP_FHASH_BYTES(&gs->line_cap, sizeof(gs->line_cap));
    BP_FHASH_BYTES(&gs->line_join, sizeof(gs->line_join));
    BP_FHASH_BYTES(&gs->miter_limit, sizeof(gs->miter_limit));
    BP_FHASH_BYTES(&gs->dash_len, sizeof(gs->dash_len));
    if (gs->dash_len > 0) {
        BP_FHASH_BYTES(&gs->dash_phase, sizeof(gs->dash_phase));
        BP_FHASH_BYTES(gs->dash_arr, (size_t)gs->dash_len * sizeof(double));
    }
    BP_FHASH_BYTES(&gs->font_size, sizeof(gs->font_size));
    BP_FHASH_BYTES(&gs->render_mode, sizeof(gs->render_mode));
    if (gs->fill_pat_name[0]) BP_FHASH_BYTES(gs->fill_pat_name, strlen(gs->fill_pat_name));
    if (gs->stroke_pat_name[0]) BP_FHASH_BYTES(gs->stroke_pat_name, strlen(gs->stroke_pat_name));
#undef BP_FHASH_BYTES
    return h ? h : 1u;
}

static void bp_gstate_make_form_seed(bp_gstate *out, const bp_gstate *caller_gs, bp_mat ctm) {
    *out = *caller_gs;
    out->ctm = ctm;
    out->base_ctm = ctm;
    out->clip_mask = NULL;
    out->clip_owned = false;
    out->clip_has_bbox = false;
    out->text_clip = NULL;
    out->text_clip_owned = false;
    out->smask_dict = NULL;
    out->fill_alpha = 1.0f;
    out->stroke_alpha = 1.0f;
    out->bm = BP_BM_NORMAL;
}

/* ==================== Supersampled transparency-group policy ==================== */

/* A transparency group painted straight onto the page is rasterised into a
 * texture at 3x or 4x the destination size and composited with a 4x4 coverage
 * grid (16 samples per output pixel).  The texture is by far the largest
 * object of the path, so its size adapts to three limits:
 *   - work/latency: the 4x tier is only used while the texture stays small
 *     (<= 5M texels, 20 MB RGBA8); larger groups drop to the 3x tier (<= 12M
 *     texels) and, for very large groups, to 2x (<= 24M texels);
 *   - memory: the texture must fit in min(64 MiB, mem_budget/8), so a tight
 *     budget lowers the tier or skips supersampling instead of over-allocating;
 *   - dimensions: exact ceil(scale * edge) sizes (no power-of-two rounding, so
 *     a 533 px edge costs 2130 px, not 4096 px) capped at 8192 px.
 * Pages that are too large for even the 2x tier use the ordinary form path. */
#define BP_AA_TEXEL_LIMIT_4X 5000000.0
#define BP_AA_TEXEL_LIMIT_3X 12000000.0
#define BP_AA_TEXEL_LIMIT_2X 24000000.0
#define BP_AA_TEX_CAP_BYTES (64u * 1024u * 1024u)
#define BP_AA_TEX_MAX_DIM 8192
#define BP_AA_SCRATCH_CAP_BYTES (32u * 1024u * 1024u)
#define BP_AA_CACHE_CAP_BYTES (32u * 1024u * 1024u)

static size_t bp_aa_budget_share(const bp_doc *doc, size_t cap, unsigned divisor) {
    size_t budget = cap;
    if (doc && doc->mem_budget_bytes > 0) {
        size_t share = doc->mem_budget_bytes / (size_t)divisor;
        if (share < budget) budget = share;
    }
    return budget;
}

static int bp_aa_choose_scale(const bp_doc *doc, double ew, double eh, int *cw_out, int *ch_out) {
    if (!doc || !cw_out || !ch_out || !(ew > 0.0) || !(eh > 0.0)) return 0;
    double area = ew * eh;
    if (!(area > 0.0) || area > 1e12) return 0;
    size_t budget = bp_aa_budget_share(doc, BP_AA_TEX_CAP_BYTES, 8u);
    static const int scales[3] = {4, 3, 2};
    static const double limits[3] = {BP_AA_TEXEL_LIMIT_4X, BP_AA_TEXEL_LIMIT_3X, BP_AA_TEXEL_LIMIT_2X};
    for (int k = 0; k < 3; k++) {
        int s = scales[k];
        if (area * (double)(s * s) > limits[k]) continue;
        double few = ew * (double)s, feh = eh * (double)s;
        if (few > (double)BP_AA_TEX_MAX_DIM || feh > (double)BP_AA_TEX_MAX_DIM) continue;
        int cw = (int)ceil(few), ch = (int)ceil(feh);
        if (cw < 1) cw = 1;
        if (ch < 1) ch = 1;
        size_t bytes = (size_t)cw * (size_t)ch * 4u;
        if (bytes > budget) continue;
        *cw_out = cw;
        *ch_out = ch;
        return s;
    }
    return 0;
}

/* ---- Adaptive cache of presampled AA windows ---------------------------------
 * Key: form object, texture size, tier, src_to_dst matrix and destination window.
 * Policy: a first draw only records the cheap key (no pixel memory is kept).
 * When the same key is seen again the presampled buffer is admitted; it is kept
 * if it fits in min(32 MiB, mem_budget/16), evicting oldest entries otherwise.
 * A later draw with the same key blends the cached buffer directly, skipping
 * both the supersized texture render and the 4x4 sampling. */
static size_t bp_aa_cache_limit(const bp_doc *doc) {
    return bp_aa_budget_share(doc, BP_AA_CACHE_CAP_BYTES, 16u);
}

static bool bp_aa_key_equal(int obj_num, int src_w, int src_h, int tex_scale, bp_mat m,
                            const int win[4], int e_obj, int e_w, int e_h, int e_scale,
                            const double e_m[6], int ex0, int ey0, int ex1, int ey1) {
    return obj_num == e_obj && src_w == e_w && src_h == e_h && tex_scale == e_scale &&
           win[0] == ex0 && win[1] == ey0 && win[2] == ex1 && win[3] == ey1 &&
           memcmp(&m, e_m, sizeof(double) * 6u) == 0;
}

static float *bp_aa_cache_lookup(bp_doc *doc, int obj_num, int src_w, int src_h, int tex_scale,
                                 uint64_t gs_hash, bp_mat src_to_dst, const int win[4]) {
    if (!doc || obj_num <= 0) return NULL;
    float *hit = NULL;
    pthread_mutex_lock(&doc->cache_mu);
    for (int i = 0; i < doc->aa_cache_len; i++) {
        bp_aa_cache_entry *e = &doc->aa_cache[i];
        if (e->gs_hash == gs_hash &&
            bp_aa_key_equal(obj_num, src_w, src_h, tex_scale, src_to_dst, win,
                            e->obj_num, e->src_w, e->src_h, e->tex_scale, e->m,
                            e->x0, e->y0, e->x1, e->y1)) {
            hit = e->rgba;
            break;
        }
    }
    pthread_mutex_unlock(&doc->cache_mu);
    return hit;
}

/* Takes ownership of pre (always freed or cached). */
static void bp_aa_cache_consider(bp_doc *doc, int obj_num, int src_w, int src_h, int tex_scale,
                                 uint64_t gs_hash, bp_mat src_to_dst, const int win[4], float *pre) {
    if (!doc || obj_num <= 0 || !pre) {
        free(pre);
        return;
    }
    size_t bytes = (size_t)(win[2] - win[0]) * (size_t)(win[3] - win[1]) * 4u * sizeof(float);
    size_t limit = bp_aa_cache_limit(doc);
    if (bytes == 0 || bytes > limit) {
        free(pre);
        return;
    }
    pthread_mutex_lock(&doc->cache_mu);
    int seen = -1;
    for (int i = 0; i < doc->aa_seen_len; i++) {
        bp_aa_seen_key *k = &doc->aa_seen[i];
        if (k->gs_hash == gs_hash &&
            bp_aa_key_equal(obj_num, src_w, src_h, tex_scale, src_to_dst, win,
                            k->obj_num, k->src_w, k->src_h, k->tex_scale, k->m,
                            k->x0, k->y0, k->x1, k->y1)) {
            seen = i;
            break;
        }
    }
    if (seen < 0) {
        /* First sighting: remember the key only, keep no pixels. */
        int slot;
        if (doc->aa_seen_len < BP_AA_SEEN_SLOTS) slot = doc->aa_seen_len++;
        else { slot = doc->aa_seen_next; doc->aa_seen_next = (doc->aa_seen_next + 1) % BP_AA_SEEN_SLOTS; }
        bp_aa_seen_key *k = &doc->aa_seen[slot];
        k->obj_num = obj_num; k->src_w = src_w; k->src_h = src_h; k->tex_scale = tex_scale;
        k->gs_hash = gs_hash;
        k->x0 = win[0]; k->y0 = win[1]; k->x1 = win[2]; k->y1 = win[3];
        memcpy(k->m, &src_to_dst, sizeof(double) * 6u);
        pthread_mutex_unlock(&doc->cache_mu);
        free(pre);
        return;
    }
    doc->aa_seen[seen] = doc->aa_seen[doc->aa_seen_len - 1];
    doc->aa_seen_len--;
    /* Second sighting: admit, evicting oldest entries to stay inside the limit. */
    while (doc->aa_cache_len > 0 && doc->aa_cache_bytes + bytes > limit) {
        size_t ev_b = (size_t)(doc->aa_cache[0].x1 - doc->aa_cache[0].x0) *
                      (size_t)(doc->aa_cache[0].y1 - doc->aa_cache[0].y0) * 4u * sizeof(float);
        free(doc->aa_cache[0].rgba);
        doc->aa_cache_bytes = (doc->aa_cache_bytes > ev_b) ? (doc->aa_cache_bytes - ev_b) : 0u;
        memmove(&doc->aa_cache[0], &doc->aa_cache[1],
                (size_t)(doc->aa_cache_len - 1) * sizeof(bp_aa_cache_entry));
        doc->aa_cache_len--;
    }
    if (doc->aa_cache_len >= doc->aa_cache_cap) {
        int new_cap = doc->aa_cache_cap ? doc->aa_cache_cap * 2 : 4;
        bp_aa_cache_entry *na = (bp_aa_cache_entry *)realloc(
            doc->aa_cache, (size_t)new_cap * sizeof(bp_aa_cache_entry));
        if (!na) {
            pthread_mutex_unlock(&doc->cache_mu);
            free(pre);
            return;
        }
        doc->aa_cache = na;
        doc->aa_cache_cap = new_cap;
    }
    bp_aa_cache_entry *e = &doc->aa_cache[doc->aa_cache_len++];
    e->obj_num = obj_num; e->src_w = src_w; e->src_h = src_h; e->tex_scale = tex_scale;
    e->gs_hash = gs_hash;
    e->x0 = win[0]; e->y0 = win[1]; e->x1 = win[2]; e->y1 = win[3];
    memcpy(e->m, &src_to_dst, sizeof(double) * 6u);
    e->rgba = pre;
    doc->aa_cache_bytes += bytes;
    pthread_mutex_unlock(&doc->cache_mu);
}

/* Materialize an all-clip coverage mask as float luminance.  Only needed by
 * compositors that predate the direct uint8 mask path; callers defer it until
 * the form's content has finished rendering so it does not overlap scratch
 * buffers used inside the form. */
static float *bp_clip8_to_lum(const uint8_t *clip_mask, size_t n) {
    if (!clip_mask || n == 0) return NULL;
    float *lum = (float *)malloc(n * sizeof(float));
    if (!lum) return NULL;
    const float inv255 = 1.0f / 255.0f;
    for (size_t i = 0; i < n; i++) lum[i] = (float)clip_mask[i] * inv255;
    return lum;
}

static int bp_exec_content_stream_seeded(bp_doc *doc, bp_arena *arena,
                                         const uint8_t *stream_data, size_t stream_len,
                                         const bp_val *resources, bp_mat base_ctm,
                                         bp_surface *surf, int num_threads, int depth,
                                         const bp_gstate *seed_gs);

static void bp_render_form_xobject_ex_gs(bp_doc *doc, bp_arena *arena, const bp_val *form_stm,
                                         const bp_val *parent_res, bp_mat ctm,
                                         const float *smask_lum, const uint8_t *clip_mask,
                                         float alpha, bp_blend_mode bm,
                                         bp_surface *surf, int num_threads, int depth,
                                         bool allow_cache, const bp_gstate *caller_gs) {
    if (!form_stm || form_stm->type != BP_VAL_STREAM || depth >= 48) return;
    bool has_inherited = !bp_gstate_is_default_paint(caller_gs);
    uint64_t gs_hash = has_inherited ? bp_gstate_paint_hash(caller_gs) : 0u;
    bp_surface_ensure_bg(surf);
    bp_val *fdict = form_stm->u.stream.dict;

    double raw_bbox[4] = {0.0, 0.0, 1000.0, 1000.0};
    bp_val *bbox_val = bp_dict_get(fdict, "BBox");
    if (bbox_val) bp_read_rect(doc, arena, bbox_val, raw_bbox);
    double bx0 = raw_bbox[0] < raw_bbox[2] ? raw_bbox[0] : raw_bbox[2];
    double bx1 = raw_bbox[0] > raw_bbox[2] ? raw_bbox[0] : raw_bbox[2];
    double by0 = raw_bbox[1] < raw_bbox[3] ? raw_bbox[1] : raw_bbox[3];
    double by1 = raw_bbox[1] > raw_bbox[3] ? raw_bbox[1] : raw_bbox[3];
    double bw = bx1 - bx0;
    double bh = by1 - by0;
    if (bw <= 1e-9 || bh <= 1e-9) return;

    bp_mat form_matrix = bp_mat_identity();
    bp_val *mat_val = bp_dict_get(fdict, "Matrix");
    if (mat_val) bp_read_matrix(doc, arena, mat_val, &form_matrix);

    bp_mat form_ctm = bp_mat_mul(form_matrix, ctm);
    double edge_w = hypot(form_ctm.a * bw, form_ctm.b * bw);
    double edge_h = hypot(form_ctm.c * bh, form_ctm.d * bh);
    if (edge_w <= 0.0 || edge_h <= 0.0) return;
    if (depth > 8 && edge_w < 0.05 && edge_h < 0.05) return;

    /* Exact viewport culling: a Form XObject is clipped to its /BBox per ISO 32000-2,
     * so if its transformed /BBox misses [0, surf->w] x [0, surf->h] it contributes nothing. */
    double cx[4] = {bx0, bx1, bx0, bx1};
    double cy[4] = {by0, by0, by1, by1};
    double sx0 = 1e30, sy0 = 1e30, sx1 = -1e30, sy1 = -1e30;
    for (int i = 0; i < 4; i++) {
        double px, py;
        bp_mat_apply(form_ctm, cx[i], cy[i], &px, &py);
        if (px < sx0) sx0 = px;
        if (px > sx1) sx1 = px;
        if (py < sy0) sy0 = py;
        if (py > sy1) sy1 = py;
    }
    if (sx1 < -1.0 || sx0 > (double)surf->w + 1.0 ||
        sy1 < -1.0 || sy0 > (double)surf->h + 1.0) {
        return;
    }

    const bp_val *form_res = bp_dict_get_resolved(doc, arena, fdict, "Resources");
    if (!form_res || form_res->type != BP_VAL_DICT) form_res = parent_res;

    /* Combine smask_lum and clip_mask when both are active.  A clip mask on
     * its own stays an 8-bit plane (eff_clip) and is consumed directly by the
     * compositor where possible; only paths without uint8 mask support need
     * the float copy, materialized after the form has rendered. */
    float *combined_lum = NULL;
    const float *eff_lum = smask_lum;
    const uint8_t *eff_clip = NULL;
    size_t mask_npx = (size_t)surf->w * (size_t)surf->h;
    if (clip_mask && smask_lum) {
        combined_lum = (float *)malloc(mask_npx * sizeof(float));
        if (combined_lum) {
            for (size_t i = 0; i < mask_npx; i++) {
                combined_lum[i] = smask_lum[i] * ((float)clip_mask[i] * (1.0f / 255.0f));
            }
            eff_lum = combined_lum;
        }
    } else if (clip_mask) {
        eff_lum = NULL;
        eff_clip = clip_mask;
    }
#define BP_MATERIALIZE_EFF_CLIP() do { \
        if (eff_clip && !combined_lum) { \
            combined_lum = bp_clip8_to_lum(eff_clip, mask_npx); \
            if (combined_lum) { eff_lum = combined_lum; eff_clip = NULL; } \
        } \
    } while (0)

    /* Transparency groups (ISO 32000-2 11.4.6): non-isolated and knockout groups depend
     * on the current backdrop, and so does any plain form that (transitively) invokes
     * one.  Those cannot use the cached flat bitmap path; composite them on float
     * buffers through bp_render_form_group.  Isolated non-knockout groups that do not
     * contain such a group keep the ordinary isolated offscreen path. */
    bool g_iso = false, g_ko = false;
    bool is_group = bp_form_group_props(doc, arena, fdict, &g_iso, &g_ko);
    bool needs_group_path = (is_group && (!g_iso || g_ko));
    if (!needs_group_path && !is_group) {
        /* A plain (non-group) Form XObject whose own /ExtGState uses a
         * non-Normal blend mode (e.g. /BM /Multiply in highlight annotations)
         * depends on the enclosing backdrop and must not be isolated. */
        bp_val *gsd = bp_dict_get_resolved(doc, arena, form_res, "ExtGState");
        if (gsd && gsd->type == BP_VAL_DICT) {
            for (int gi = 0; gi < gsd->u.dict.len; gi++) {
                bp_val *gse = bp_resolve(doc, arena, gsd->u.dict.kvs[gi].val);
                if (!gse || gse->type != BP_VAL_DICT) continue;
                bp_val *bmv = bp_dict_get_resolved(doc, arena, gse, "BM");
                if (bmv && !bp_val_is_name(bmv, "Normal") && !bp_val_is_name(bmv, "Compatible")) {
                    needs_group_path = true;
                    break;
                }
            }
        }
    }
    if (!needs_group_path) {
        bp_val *xod = bp_dict_get_resolved(doc, arena, form_res, "XObject");
        if (xod && xod->type == BP_VAL_DICT && xod->u.dict.len > 0) {
            size_t scan_len = 0;
            uint8_t *scan = bp_decode_stream(doc, arena, form_stm, &scan_len);
            if (scan) {
                int visited[64];
                int nvis = 0;
                if (form_stm->u.stream.obj_num > 0 && nvis < 64) {
                    visited[nvis++] = form_stm->u.stream.obj_num;
                }
                needs_group_path = bp_form_content_ctx_dep(doc, arena, scan, scan_len, form_res, 0,
                                                           visited, &nvis, 64);
                free(scan);
            }
        }
    }
    if (needs_group_path) {
        /* true: the float-plane group path handled the form.  false: its
         * bounded workspace did not fit (or a buffer was unavailable), leave
         * needs_group_path and render through the bounded offscreen path. */
        BP_MATERIALIZE_EFF_CLIP();
        if (bp_render_form_group(doc, arena, form_stm, form_res, form_ctm, bx0, by0, bx1, by1,
                                 is_group, g_iso, g_ko, !is_group, eff_lum, alpha, bm,
                                 surf, num_threads, depth, has_inherited ? caller_gs : NULL)) {
            free(combined_lum);
            return;
        }
    }

    int max_dim = surf->w > surf->h ? surf->w : surf->h;
    if (max_dim < 64) max_dim = 64;

    /* Whenever the projected form exceeds the 512px cache tier (or the target surface / tight budget),
     * render directly into the viewport-clipped sub-rectangle [ix0..ix1] x [iy0..iy1].
     * This preserves exact 1:1 native pixel sharpness at any zoom level (no half-res downscale blur)
     * and avoids allocating or rasterizing offscreen pixels or uncacheable >4 MiB temporary buffers. */
    bool tight_crop_to_surf = (doc->mem_budget_bytes > 0 &&
                               doc->mem_budget_bytes <= 80u * 1024u * 1024u &&
                               edge_w * edge_h > (double)surf->w * (double)surf->h * 1.15 &&
                               edge_w * edge_h > 256.0 * 256.0);
    double cache_tier_max = 1024.5;
    if (doc->mem_budget_bytes > 0) {
        if (doc->mem_budget_bytes <= 80u * 1024u * 1024u) cache_tier_max = 512.5;
        else if (doc->mem_budget_bytes <= 160u * 1024u * 1024u) cache_tier_max = 768.5;
    }
    bool exceeds_cache_tier = (edge_w > cache_tier_max || edge_h > cache_tier_max);
    bool is_full_identity = (fabs(edge_w - (double)surf->w) <= 1.5 &&
                             fabs(edge_h - (double)surf->h) <= 1.5 &&
                             (size_t)surf->w * (size_t)surf->h <= 512u * 512u);
    if ((exceeds_cache_tier && !is_full_identity) ||
        edge_w > (double)max_dim + 1.5 || edge_h > (double)max_dim + 1.5 ||
        tight_crop_to_surf) {
        int ix0 = (int)floor(sx0) - 1;
        int iy0 = (int)floor(sy0) - 1;
        int ix1 = (int)ceil(sx1) + 1;
        int iy1 = (int)ceil(sy1) + 1;
        if (ix0 < 0) ix0 = 0;
        if (iy0 < 0) iy0 = 0;
        if (ix1 > surf->w) ix1 = surf->w;
        if (iy1 > surf->h) iy1 = surf->h;
        int tw = ix1 - ix0;
        int th = iy1 - iy0;
        if (tw > 0 && th > 0) {
            size_t sz = (size_t)tw * (size_t)th * 4u;
            bp_scratch_buf tmpbuf;
            uint8_t *tmp_rgba = bp_scratch_calloc(sz, &tmpbuf);
            if (tmp_rgba) {
                bp_surface tmp = {tw, th, NULL, false, tmp_rgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
                bp_mat sub_ctm = form_ctm;
                sub_ctm.e -= (double)ix0;
                sub_ctm.f -= (double)iy0;
                size_t flen = 0;
                uint8_t *fdata = bp_decode_stream(doc, arena, form_stm, &flen);
                if (fdata && flen > 0) {
                    if (has_inherited) {
                        bp_gstate fseed;
                        bp_gstate_make_form_seed(&fseed, caller_gs, sub_ctm);
                        bp_exec_content_stream_seeded(doc, arena, fdata, flen, form_res,
                                                      sub_ctm, &tmp, num_threads, depth + 1,
                                                      &fseed);
                    } else {
                        bp_exec_content_stream(doc, arena, fdata, flen, form_res,
                                               sub_ctm, &tmp, num_threads, depth + 1);
                    }
                }
                free(fdata);
                if (eff_clip) bp_composite_surface_offset_clip8(surf, &tmp, ix0, iy0, eff_clip, alpha, bm, num_threads);
                else bp_composite_surface_offset(surf, &tmp, ix0, iy0, eff_lum, alpha, bm, num_threads);
                bp_scratch_free(&tmpbuf);
            }
        }
        free(combined_lum);
        return;
    }

    /* Transparency groups painted straight onto the page are supersampled with
     * a 4x4 coverage grid; bp_aa_choose_scale() picks the texture tier (exact
     * dimensions, work and memory caps). Nested groups inherit the scale
     * through form_ctm and keep ordinary bucket sizes, so only the outermost
     * group uses the larger texture. */
    int cw = 0, ch = 0;
    int aa_scale = 0;
    if (surf->page_target && is_group) {
        /* A full-page axis-aligned transparency group already maps 1:1 to device
         * pixels; supersampling it to 3x (9x pixels) multiplies all nested form
         * compositing and SMask work without improving 1:1 pixel fidelity. */
        bool full_page_1to1 = (fabs(edge_w - (double)surf->w) <= 1.5 &&
                               fabs(edge_h - (double)surf->h) <= 1.5 &&
                               fabs(form_ctm.b) < 1e-4 && fabs(form_ctm.c) < 1e-4 &&
                               (double)surf->w * (double)surf->h >= 250000.0);
        if (!full_page_1to1) {
            aa_scale = bp_aa_choose_scale(doc, edge_w, edge_h, &cw, &ch);
        }
        if (aa_scale > 0) {
            int visited[64];
            int nvis = 0;
            if (form_stm->u.stream.obj_num > 0) visited[nvis++] = form_stm->u.stream.obj_num;
            if (bp_form_content_has_text(doc, arena, form_stm, form_res, 0,
                                         visited, &nvis, 64))
                aa_scale = 0;
        }
    }
    if (aa_scale == 0) {
        if (fabs(edge_w - (double)surf->w) <= 1.5 && fabs(edge_h - (double)surf->h) <= 1.5) {
            cw = surf->w;
            ch = surf->h;
        } else {
            double major = edge_w >= edge_h ? edge_w : edge_h;
            int B;
            if (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 96u * 1024u * 1024u && major > 512.0) {
                B = (int)ceil(major);
                if (B > max_dim) B = max_dim;
            } else {
                B = bp_quantize_bucket(major, max_dim);
            }
            if (B > max_dim) B = max_dim;
            if (edge_w >= edge_h) {
                cw = B;
                ch = (int)(B * (edge_h / edge_w) + 0.5);
                if (ch < 1) ch = 1;
            } else {
                ch = B;
                cw = (int)(B * (edge_w / edge_h) + 0.5);
                if (cw < 1) cw = 1;
            }
        }
    }

    bp_mat px_to_bbox = {
        bw / (double)cw, 0.0,
        0.0, -bh / (double)ch,
        bx0, by1
    };
    bp_mat src_to_dst = bp_mat_mul(px_to_bbox, form_ctm);
    bool is_identity = (cw == surf->w && ch == surf->h &&
                        fabs(src_to_dst.a - 1.0) < 1e-4 && fabs(src_to_dst.d - 1.0) < 1e-4 &&
                        fabs(src_to_dst.b) < 1e-4 && fabs(src_to_dst.c) < 1e-4 &&
                        fabs(src_to_dst.e) < 1e-2 && fabs(src_to_dst.f) < 1e-2);

    int obj_num = form_stm->u.stream.obj_num;
    double cached_bbox[4] = {bx0, by0, bx1, by1};
    uint8_t *cached_u8 = allow_cache ? bp_form_cache_lookup(doc, obj_num, cw, ch, gs_hash, cached_bbox) : NULL;
    float *temp_f32 = NULL;
    bool owns_u8 = false;
    bool is_premul = true;

    int aa_win[4];
    bp_mat aa_d2s;
    bool aa_have_win = false;
    if (aa_scale > 0 && surf->page_target) {
        if (bp_aa_window(surf, cw, ch, src_to_dst, &aa_d2s, aa_win)) {
            aa_have_win = true;
            BP_MATERIALIZE_EFF_CLIP();
            if (allow_cache && obj_num > 0) {
                float *aa_hit = bp_aa_cache_lookup(doc, obj_num, cw, ch, aa_scale, gs_hash, src_to_dst, aa_win);
                if (aa_hit) {
                    bp_aa_blend_window(surf, aa_hit, aa_win, eff_lum, alpha, bm, num_threads);
                    free(combined_lum);
                    return;
                }
            }
        }
    }

    if (!cached_u8) {
        size_t fpx = (size_t)cw * (size_t)ch;
        size_t u8_bytes = fpx * 4u;
        uint8_t *frgba = (uint8_t *)calloc(u8_bytes, 1u);
        if (!frgba) {
            free(combined_lum);
            return;
        }
        bp_surface fsurf = {cw, ch, NULL, false, frgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
        bp_mat f_base = {
            (double)cw / bw, 0.0,
            0.0, -(double)ch / bh,
            -bx0 * (double)cw / bw, by1 * (double)ch / bh
        };
        size_t flen = 0;
        uint8_t *fdata = bp_decode_stream(doc, arena, form_stm, &flen);
        if (fdata && flen > 0) {
            if (has_inherited) {
                bp_gstate fseed;
                bp_gstate_make_form_seed(&fseed, caller_gs, f_base);
                bp_exec_content_stream_seeded(doc, arena, fdata, flen, form_res,
                                              f_base, &fsurf, num_threads, depth + 1,
                                              &fseed);
            } else {
                bp_exec_content_stream(doc, arena, fdata, flen, form_res,
                                       f_base, &fsurf, num_threads, depth + 1);
            }
        }
        free(fdata);

        double bbox_arr[4] = {bx0, by0, bx1, by1};
        bool will_try_cache = (allow_cache && obj_num > 0 && u8_bytes <= BP_FORM_CACHE_MAX_ENTRY_BYTES);
        if (will_try_cache) {
            bp_premul_rgba8_inplace(frgba, fpx);
            cached_u8 = bp_form_cache_insert(doc, obj_num, cw, ch, gs_hash, bbox_arr, frgba, &owns_u8);
        } else if (!is_identity) {
            bp_premul_rgba8_inplace(frgba, fpx);
            cached_u8 = frgba;
            owns_u8 = true;
        } else {
            cached_u8 = frgba;
            owns_u8 = true;
            is_premul = false;
        }
    }

    bp_surface cached_surf = {cw, ch, temp_f32, is_premul, cached_u8, NULL, 0, false, NULL, 1, 0u, 0, false, false};
    if (eff_clip && !is_identity) BP_MATERIALIZE_EFF_CLIP();
    if (aa_scale > 0 && aa_have_win) {
        BP_MATERIALIZE_EFF_CLIP();
        size_t scratch_budget = bp_aa_budget_share(doc, BP_AA_SCRATCH_CAP_BYTES, 16u);
        float *aa_pre = bp_aa_presample_window(surf, &cached_surf, src_to_dst, aa_win,
                                               scratch_budget, num_threads);
        if (aa_pre) {
            bp_aa_blend_window(surf, aa_pre, aa_win, eff_lum, alpha, bm, num_threads);
            if (allow_cache && obj_num > 0)
                bp_aa_cache_consider(doc, obj_num, cw, ch, aa_scale, gs_hash, src_to_dst, aa_win, aa_pre);
            else
                free(aa_pre);
        } else {
            /* No scratch budget or allocation failure: fused sampling + blend. */
            bp_composite_surface_affine_aa(surf, &cached_surf, src_to_dst, eff_lum, alpha, bm, num_threads);
        }
    } else if (is_identity) {
        if (eff_clip) bp_composite_surface_clip8(surf, &cached_surf, eff_clip, alpha, bm, num_threads);
        else bp_composite_surface(surf, &cached_surf, eff_lum, alpha, bm, num_threads);
    } else {
        bp_composite_surface_affine(surf, &cached_surf, src_to_dst, eff_lum, alpha, bm, num_threads);
    }

#undef BP_MATERIALIZE_EFF_CLIP
    if (owns_u8) free(cached_u8);
    free(temp_f32);
    free(combined_lum);
}

static void bp_render_form_xobject_ex(bp_doc *doc, bp_arena *arena, const bp_val *form_stm,
                                      const bp_val *parent_res, bp_mat ctm,
                                      const float *smask_lum, const uint8_t *clip_mask,
                                      float alpha, bp_blend_mode bm,
                                      bp_surface *surf, int num_threads, int depth,
                                      bool allow_cache) {
    bp_render_form_xobject_ex_gs(doc, arena, form_stm, parent_res, ctm,
                                 smask_lum, clip_mask, alpha, bm, surf, num_threads, depth,
                                 allow_cache, NULL);
}

static void bp_render_form_xobject(bp_doc *doc, bp_arena *arena, const bp_val *form_stm,
                                   const bp_val *parent_res, bp_mat ctm,
                                   const float *smask_lum, const uint8_t *clip_mask,
                                   float alpha, bp_blend_mode bm,
                                   bp_surface *surf, int num_threads, int depth,
                                   const bp_gstate *caller_gs) {
    bp_render_form_xobject_ex_gs(doc, arena, form_stm, parent_res, ctm,
                                 smask_lum, clip_mask, alpha, bm, surf, num_threads, depth,
                                 true, caller_gs);
}

static float *bp_render_smask_lum(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                                  const bp_val *smask_dict, const bp_val *parent_res,
                                  bp_mat smask_ctm, const uint8_t *clip_mask,
                                  int w, int h, int num_threads, int depth) {
    if (!smask_dict || smask_dict->type != BP_VAL_DICT) {
        if (!clip_mask) return NULL;
        size_t n = (size_t)w * (size_t)h;
        float *lum = (float *)malloc(n * sizeof(float));
        if (!lum) return NULL;
        for (size_t i = 0; i < n; i++) lum[i] = (float)clip_mask[i] * (1.0f / 255.0f);
        return lum;
    }

    bp_val *g_stm = bp_dict_get_resolved(doc, arena, smask_dict, "G");
    if (!g_stm || g_stm->type != BP_VAL_STREAM) {
        if (!clip_mask) return NULL;
        size_t n = (size_t)w * (size_t)h;
        float *lum = (float *)malloc(n * sizeof(float));
        if (!lum) return NULL;
        for (size_t i = 0; i < n; i++) lum[i] = (float)clip_mask[i] * (1.0f / 255.0f);
        return lum;
    }

    bp_val *s_val = bp_dict_get_resolved(doc, arena, smask_dict, "S");
    bool is_alpha = bp_val_is_name(s_val, "Alpha");

    size_t npx = (size_t)w * (size_t)h;
    float *lum = NULL;

    /* Optional backdrop color /BC.
     * Per ISO 32000-1 Table 144, when /BC is omitted on a /Luminosity mask,
     * the default is the group color space's initial value: black [0] for
     * DeviceGray/DeviceRGB, or white [0 0 0 0] for DeviceCMYK. */
    bool has_bc = false;
    float bc_rgb[3] = {0.0f, 0.0f, 0.0f};
    bp_val *bc_val = bp_dict_get_resolved(doc, arena, smask_dict, "BC");
    if (!is_alpha && bc_val && bc_val->type == BP_VAL_ARRAY && bc_val->u.arr.len > 0) {
        int n = bc_val->u.arr.len;
        if (n == 1) {
            float g = bp_clampf((float)bp_val_num(bp_resolve(doc, arena, bc_val->u.arr.items[0]), 0.0), 0.0f, 1.0f);
            bc_rgb[0] = bc_rgb[1] = bc_rgb[2] = g;
        } else if (n == 3) {
            for (int k = 0; k < 3; k++) {
                bc_rgb[k] = bp_clampf((float)bp_val_num(bp_resolve(doc, arena, bc_val->u.arr.items[k]), 0.0), 0.0f, 1.0f);
            }
        } else if (n >= 4) {
            bp_cmyk_to_rgb(
                (float)bp_val_num(bp_resolve(doc, arena, bc_val->u.arr.items[0]), 0.0),
                (float)bp_val_num(bp_resolve(doc, arena, bc_val->u.arr.items[1]), 0.0),
                (float)bp_val_num(bp_resolve(doc, arena, bc_val->u.arr.items[2]), 0.0),
                (float)bp_val_num(bp_resolve(doc, arena, bc_val->u.arr.items[3]), 0.0),
                bc_rgb);
        }
        has_bc = true;
    } else if (!is_alpha) {
        bp_val *grp = bp_dict_get_resolved(doc, arena, g_stm->u.stream.dict, "Group");
        if (grp && grp->type == BP_VAL_DICT) {
            bp_val *gcs = bp_dict_get_resolved(doc, arena, grp, "CS");
            if (bp_val_is_name(gcs, "DeviceCMYK")) {
                bc_rgb[0] = bc_rgb[1] = bc_rgb[2] = 1.0f;
                has_bc = true;
            }
        }
    }

    /* Fast path when !has_bc and g_stm aligns 1:1 with w x h */
    if (!has_bc && depth + 1 < 48) {
        bp_val *fdict = g_stm->u.stream.dict;
        double raw_bbox[4] = {0.0, 0.0, 1000.0, 1000.0};
        bp_val *bbox_val = bp_dict_get_resolved(doc, arena, fdict, "BBox");
        if (bbox_val) bp_read_rect(doc, arena, bbox_val, raw_bbox);
        double bx0 = raw_bbox[0] < raw_bbox[2] ? raw_bbox[0] : raw_bbox[2];
        double bx1 = raw_bbox[0] > raw_bbox[2] ? raw_bbox[0] : raw_bbox[2];
        double by0 = raw_bbox[1] < raw_bbox[3] ? raw_bbox[1] : raw_bbox[3];
        double by1 = raw_bbox[1] > raw_bbox[3] ? raw_bbox[1] : raw_bbox[3];
        double bw = bx1 - bx0, bh = by1 - by0;
        if (bw > 1e-9 && bh > 1e-9) {
            bp_mat fmat = bp_mat_identity();
            bp_val *mval = bp_dict_get_resolved(doc, arena, fdict, "Matrix");
            if (mval) bp_read_matrix(doc, arena, mval, &fmat);
            bp_mat form_ctm = bp_mat_mul(fmat, smask_ctm);
            double ew = hypot(form_ctm.a * bw, form_ctm.b * bw);
            double eh = hypot(form_ctm.c * bh, form_ctm.d * bh);
            bp_mat px_to_bbox = {bw / (double)w, 0.0, 0.0, -bh / (double)h, bx0, by1};
            bp_mat s2d = bp_mat_mul(px_to_bbox, form_ctm);
            if (fabs(ew - (double)w) <= 1.5 && fabs(eh - (double)h) <= 1.5 &&
                fabs(s2d.a - 1.0) < 1e-4 && fabs(s2d.d - 1.0) < 1e-4 &&
                fabs(s2d.b) < 1e-4 && fabs(s2d.c) < 1e-4 &&
                fabs(s2d.e) < 1e-2 && fabs(s2d.f) < 1e-2) {
                double cb[4];
                uint8_t *cached = bp_form_cache_lookup(doc, g_stm->u.stream.obj_num, w, h, 0u, cb);
                if (cached) {
                    lum = (float *)malloc(npx * sizeof(float));
                    if (!lum) return NULL;
                    const float inv255 = 1.0f / 255.0f;
                    if (is_alpha) {
                        for (size_t i = 0; i < npx; i++) {
                            lum[i] = (float)cached[i * 4u + 3u] * inv255;
                        }
                    } else {
                        for (size_t i = 0; i < npx; i++) {
                            float l = (0.30f * (float)cached[i * 4u + 0u] +
                                       0.59f * (float)cached[i * 4u + 1u] +
                                       0.11f * (float)cached[i * 4u + 2u]) * inv255;
                            lum[i] = bp_clampf(l, 0.0f, 1.0f);
                        }
                    }
                } else if (npx > 256u * 256u) {
                    const bp_val *fres = bp_dict_get_resolved(doc, arena, fdict, "Resources");
                    if (!fres || fres->type != BP_VAL_DICT) fres = parent_res;
                    size_t flen = 0;
                    uint8_t *fdata = bp_decode_stream(doc, arena, g_stm, &flen);
                    /* Fast low-RAM path: if SMask Form is a single Type 5 shading (optional q..Q/cm),
                     * reuse sh_cache directly (zero copy!) or render into a 4 MiB uint8_t buffer. */
                    if (fdata && flen > 0 && flen <= 256) {
                        const uint8_t *p = fdata, *end = fdata + flen;
                        char sh_name[64] = {0};
                        bp_mat local_ctm = form_ctm;
                        double nums[6];
                        int nnums = 0;
                        bool simple_sh = true;
                        bool saw_sh = false;
                        while (p < end) {
                            while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == '\f' || *p == 0)) p++;
                            if (p < end && *p == '%') { while (p < end && *p != '\r' && *p != '\n') p++; continue; }
                            if (p >= end) break;
                            if (*p == '/') {
                                p++;
                                const uint8_t *s0 = p;
                                while (p < end && *p > 32 && *p != '/' && *p != '[' && *p != ']' && *p != '(' && *p != ')' && *p != '<' && *p != '>' && *p != '%') p++;
                                size_t nl = (size_t)(p - s0);
                                if (nl == 0 || nl >= sizeof(sh_name)) { simple_sh = false; break; }
                                memcpy(sh_name, s0, nl);
                                sh_name[nl] = '\0';
                            } else if ((*p >= '0' && *p <= '9') || *p == '+' || *p == '-' || *p == '.') {
                                char nbuf[48];
                                const uint8_t *s0 = p;
                                while (p < end && *p > 32 && *p != '/' && *p != '[' && *p != ']' && *p != '(' && *p != ')' && *p != '<' && *p != '>' && *p != '%') p++;
                                size_t nl = (size_t)(p - s0);
                                if (nl == 0 || nl >= sizeof(nbuf) || nnums >= 6) { simple_sh = false; break; }
                                memcpy(nbuf, s0, nl);
                                nbuf[nl] = '\0';
                                char *ep = NULL;
                                nums[nnums++] = strtod(nbuf, &ep);
                                if (!ep || *ep != '\0') { simple_sh = false; break; }
                            } else {
                                const uint8_t *s0 = p;
                                while (p < end && *p > 32 && *p != '/' && *p != '[' && *p != ']' && *p != '(' && *p != ')' && *p != '<' && *p != '>' && *p != '%') p++;
                                size_t ol = (size_t)(p - s0);
                                if (ol == 1 && (s0[0] == 'q' || s0[0] == 'Q')) {
                                    nnums = 0;
                                } else if (ol == 2 && s0[0] == 'c' && s0[1] == 'm' && nnums == 6 && !saw_sh) {
                                    bp_mat cm = {nums[0], nums[1], nums[2], nums[3], nums[4], nums[5]};
                                    local_ctm = bp_mat_mul(cm, local_ctm);
                                    nnums = 0;
                                } else if (ol == 2 && s0[0] == 's' && s0[1] == 'h' && sh_name[0] && !saw_sh) {
                                    saw_sh = true;
                                    nnums = 0;
                                } else {
                                    simple_sh = false;
                                    break;
                                }
                            }
                        }
                        if (simple_sh && saw_sh && fres && fres->type == BP_VAL_DICT) {
                            bp_val *sh_dict_res = bp_dict_get_resolved(doc, arena, fres, "Shading");
                            bp_val *sh_obj = (sh_dict_res && sh_dict_res->type == BP_VAL_DICT)
                                ? bp_dict_get_resolved(doc, arena, sh_dict_res, sh_name) : NULL;
                            if (sh_obj && sh_obj->type == BP_VAL_STREAM && sh_obj->u.stream.dict &&
                                bp_val_int(bp_dict_get_resolved(doc, arena, sh_obj->u.stream.dict, "ShadingType"), 0) == 5) {
                                uint8_t *cached_sh = bp_sh_cache_lookup(doc, sh_obj->u.stream.obj_num, w, h, local_ctm);
                                uint8_t *mrgba8 = cached_sh;
                                bool owns_mrgba8 = false;
                                if (!mrgba8) {
                                    mrgba8 = (uint8_t *)calloc(npx * 4u, 1);
                                    if (mrgba8) {
                                        bp_render_shading_type5_rgba8(doc, arena, sh_obj, local_ctm, w, h, mrgba8, num_threads);
                                        owns_mrgba8 = true;
                                    }
                                }
                                if (mrgba8) {
                                    lum = (float *)malloc(npx * sizeof(float));
                                    if (lum) {
                                        const float inv255 = 1.0f / 255.0f;
                                        if (is_alpha) {
                                            for (size_t i = 0; i < npx; i++) lum[i] = (float)mrgba8[i * 4u + 3u] * inv255;
                                        } else {
                                            for (size_t i = 0; i < npx; i++) {
                                                float a = (float)mrgba8[i * 4u + 3u] * inv255;
                                                float l = (0.30f * (float)mrgba8[i * 4u + 0u] +
                                                           0.59f * (float)mrgba8[i * 4u + 1u] +
                                                           0.11f * (float)mrgba8[i * 4u + 2u]) * inv255 * a;
                                                lum[i] = bp_clampf(l, 0.0f, 1.0f);
                                            }
                                        }
                                    }
                                    if (owns_mrgba8) free(mrgba8);
                                }
                            }
                        }
                    }

                    if (!lum) {
                        uint8_t *mrgba = (uint8_t *)calloc(npx * 4u, 1u);
                        if (!mrgba) { free(fdata); return NULL; }
                        bp_surface msurf = {w, h, NULL, false, mrgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
                        if (fdata && flen > 0) {
                            bp_exec_content_stream(doc, arena, fdata, flen, fres,
                                                   form_ctm, &msurf, num_threads, depth + 2);
                        }
                        /* RGBA8 and one float per pixel are both 4 bytes, so
                         * convert the rendered mask in place: no second
                         * full-size luminance buffer alongside it. */
                        lum = (float *)mrgba;
                        {
                            const float inv255 = 1.0f / 255.0f;
                            if (is_alpha) {
                                for (size_t i = 0; i < npx; i++) lum[i] = (float)mrgba[i * 4u + 3u] * inv255;
                            } else {
                                for (size_t i = 0; i < npx; i++) {
                                    float a = (float)mrgba[i * 4u + 3u] * inv255;
                                    float l = (0.30f * (float)mrgba[i * 4u + 0u] +
                                               0.59f * (float)mrgba[i * 4u + 1u] +
                                               0.11f * (float)mrgba[i * 4u + 2u]) * inv255 * a;
                                    lum[i] = bp_clampf(l, 0.0f, 1.0f);
                                }
                            }
                        }
                        mrgba = NULL;
                    }
                    free(fdata);
                }
            }
        }
    }

    if (!lum) {
        int nb = (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 64u * 1024u * 1024u && h >= 256) ? 4 : 1;
        int max_bh = (h + nb - 1) / nb;
        uint8_t *mrgba = (uint8_t *)malloc((size_t)w * (size_t)max_bh * 4u);
        /* A single band fills the whole mask, and one float is again the
         * same 4 bytes as one RGBA8 pixel: use the band buffer itself as
         * the luminance output and skip a second full-size allocation. */
        lum = (nb == 1) ? (float *)mrgba : (float *)malloc(npx * sizeof(float));
        if (!mrgba || !lum) {
            free(mrgba);
            if (lum != (float *)mrgba) free(lum);
            return NULL;
        }
        uint8_t bc8[4] = { bp_f32_to_u8(bc_rgb[0]), bp_f32_to_u8(bc_rgb[1]), bp_f32_to_u8(bc_rgb[2]), 255u };
        uint32_t bc32;
        memcpy(&bc32, bc8, 4);
        const float inv255 = 1.0f / 255.0f;
        for (int b = 0; b < nb; b++) {
            int by0 = (h * b) / nb;
            int by1 = (h * (b + 1)) / nb;
            int bh = by1 - by0;
            if (bh <= 0) continue;
            size_t bpx = (size_t)w * (size_t)bh;
            if (has_bc && !is_alpha) {
                for (size_t i = 0; i < bpx; i++) memcpy(mrgba + i * 4u, &bc32, 4);
            } else {
                memset(mrgba, 0, bpx * 4u);
            }
            bp_mat bctm = smask_ctm;
            bctm.f -= (double)by0;
            bp_surface msurf = {w, bh, NULL, false, mrgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
            bp_render_form_xobject_ex(doc, arena, g_stm, parent_res, bctm,
                                      NULL, NULL, 1.0f, BP_BM_NORMAL, &msurf, num_threads, depth + 1,
                                      bpx <= 256u * 256u);
            float *ldst = lum + (size_t)by0 * (size_t)w;
            if (is_alpha) {
                for (size_t i = 0; i < bpx; i++) {
                    ldst[i] = (float)mrgba[i * 4u + 3u] * inv255;
                }
            } else if (has_bc) {
                for (size_t i = 0; i < bpx; i++) {
                    float l = (0.30f * (float)mrgba[i * 4u + 0u] + 0.59f * (float)mrgba[i * 4u + 1u] + 0.11f * (float)mrgba[i * 4u + 2u]) * inv255;
                    ldst[i] = bp_clampf(l, 0.0f, 1.0f);
                }
            } else {
                for (size_t i = 0; i < bpx; i++) {
                    float a = (float)mrgba[i * 4u + 3u] * inv255;
                    float l = (0.30f * (float)mrgba[i * 4u + 0u] + 0.59f * (float)mrgba[i * 4u + 1u] + 0.11f * (float)mrgba[i * 4u + 2u]) * inv255 * a;
                    ldst[i] = bp_clampf(l, 0.0f, 1.0f);
                }
            }
        }
        if (nb > 1) free(mrgba);
    }

    /* Optional transfer function /TR (applies to the entire soft mask including
     * the /BC backdrop outside /G /BBox). */
    bp_val *tr_val = bp_dict_get_resolved(doc, arena, smask_dict, "TR");
    if (tr_val && !bp_val_is_name(tr_val, "Identity")) {
        bp_ps_func *tfn = bp_func_cache_get(fc, doc, arena, tr_val);
        if (tfn) {
            float lut[256];
            for (int k = 0; k < 256; k++) {
                double in = k / 255.0, out = in;
                bp_func_eval(tfn, &in, 1, &out, 1);
                lut[k] = bp_clampf((float)out, 0.0f, 1.0f);
            }
            for (size_t i = 0; i < npx; i++) {
                int idx = (int)(lum[i] * 255.0f + 0.5f);
                if (idx < 0) idx = 0;
                if (idx > 255) idx = 255;
                lum[i] = lut[idx];
            }
        }
    }

    if (clip_mask) {
        for (size_t i = 0; i < npx; i++) {
            lum[i] *= (float)clip_mask[i] * (1.0f / 255.0f);
        }
    }
    return lum;
}

/* Acquire a cached SMask luminance plane from doc->smask_cache when the SMask
 * is an indirect Form XObject without a /TR transfer function. Returns NULL if
 * uncacheable (caller falls back to bp_render_smask_lum). Caller must call
 * bp_doc_smask_release(doc, slot) when slot >= 0. */
static const float *bp_doc_smask_acquire(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                                         const bp_val *smask_dict, const bp_val *parent_res,
                                         bp_mat smask_ctm, int w, int h, int num_threads, int depth,
                                         int *out_slot) {
    *out_slot = -1;
    if (!doc || !smask_dict || smask_dict->type != BP_VAL_DICT || w <= 0 || h <= 0) return NULL;
    if (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 64u * 1024u * 1024u) return NULL;
    uint64_t smask_max_px = (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 256u * 1024u * 1024u)
                            ? (4u << 20) : (16u << 20);
    if ((uint64_t)w * (uint64_t)h > smask_max_px) return NULL;
    bp_val *g_stm = bp_dict_get_resolved(doc, arena, smask_dict, "G");
    if (!g_stm || g_stm->type != BP_VAL_STREAM || g_stm->u.stream.obj_num <= 0) return NULL;
    bp_val *tr_val = bp_dict_get_resolved(doc, arena, smask_dict, "TR");
    if (tr_val && !bp_val_is_name(tr_val, "Identity") && tr_val->type != BP_VAL_NULL) return NULL;
    bp_val *s_val = bp_dict_get_resolved(doc, arena, smask_dict, "S");
    bool is_alpha = (s_val && bp_val_is_name(s_val, "Alpha"));
    float bc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int bc_n = 0;
    bp_val *bc_val = bp_dict_get_resolved(doc, arena, smask_dict, "BC");
    if (bc_val && bc_val->type == BP_VAL_ARRAY) {
        bc_n = bc_val->u.arr.len > 4 ? 4 : bc_val->u.arr.len;
        for (int i = 0; i < bc_n; i++) bc[i] = (float)bp_val_num(bp_resolve(doc, arena, bc_val->u.arr.items[i]), 0.0);
    }
    int g_obj = g_stm->u.stream.obj_num;

    pthread_mutex_lock(&doc->cache_mu);
    for (int i = 0; i < 8; i++) {
        if (doc->smask_cache[i].lum && doc->smask_cache[i].g_obj_num == g_obj &&
            doc->smask_cache[i].is_alpha == is_alpha &&
            doc->smask_cache[i].w == w && doc->smask_cache[i].h == h &&
            doc->smask_cache[i].bc_n == bc_n &&
            memcmp(doc->smask_cache[i].bc, bc, sizeof(bc)) == 0 &&
            memcmp(&doc->smask_cache[i].ctm, &smask_ctm, sizeof(bp_mat)) == 0) {
            doc->smask_cache[i].in_use++;
            const float *ret = doc->smask_cache[i].lum;
            pthread_mutex_unlock(&doc->cache_mu);
            *out_slot = i;
            return ret;
        }
    }
    pthread_mutex_unlock(&doc->cache_mu);

    float *lum = bp_render_smask_lum(doc, arena, fc, smask_dict, parent_res,
                                     smask_ctm, NULL, w, h, num_threads, depth);
    if (!lum) return NULL;

    pthread_mutex_lock(&doc->cache_mu);
    int slot = -1;
    for (int k = 0; k < 8; k++) {
        int idx = (doc->smask_cache_next + k) & 7;
        if (!doc->smask_cache[idx].lum) { slot = idx; break; }
    }
    if (slot < 0) {
        for (int k = 0; k < 8; k++) {
            int idx = (doc->smask_cache_next + k) & 7;
            if (doc->smask_cache[idx].in_use == 0) {
                free(doc->smask_cache[idx].lum);
                slot = idx;
                break;
            }
        }
    }
    if (slot >= 0) {
        doc->smask_cache[slot].g_obj_num = g_obj;
        doc->smask_cache[slot].is_alpha = is_alpha;
        doc->smask_cache[slot].w = w;
        doc->smask_cache[slot].h = h;
        doc->smask_cache[slot].ctm = smask_ctm;
        memcpy(doc->smask_cache[slot].bc, bc, sizeof(bc));
        doc->smask_cache[slot].bc_n = bc_n;
        doc->smask_cache[slot].lum = lum;
        doc->smask_cache[slot].in_use = 1;
        doc->smask_cache_next = (slot + 1) & 7;
        *out_slot = slot;
    }
    pthread_mutex_unlock(&doc->cache_mu);
    return lum;
}

static void bp_doc_smask_release(bp_doc *doc, int slot) {
    if (!doc || slot < 0 || slot >= 8) return;
    pthread_mutex_lock(&doc->cache_mu);
    if (doc->smask_cache[slot].in_use > 0) doc->smask_cache[slot].in_use--;
    pthread_mutex_unlock(&doc->cache_mu);
}

static const float *bp_get_smask_lum_cached(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                                            const bp_val *smask_dict, const bp_val *parent_res,
                                            bp_mat smask_ctm, int w, int h, int num_threads, int depth) {
    if (!smask_dict || !fc) return NULL;
    if (fc->smask_lum && fc->smask_key == smask_dict &&
        fc->smask_w == w && fc->smask_h == h &&
        memcmp(&fc->smask_ctm, &smask_ctm, sizeof(bp_mat)) == 0) {
        return fc->smask_lum;
    }
    float *lum = bp_render_smask_lum(doc, arena, fc, smask_dict, parent_res,
                                     smask_ctm, NULL, w, h, num_threads, depth);
    if (!lum) return NULL;
    free(fc->smask_lum);
    fc->smask_lum = lum;
    fc->smask_key = smask_dict;
    fc->smask_ctm = smask_ctm;
    fc->smask_w = w;
    fc->smask_h = h;
    return lum;
}

static void bp_render_shading(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                              const bp_val *sh_val, const bp_val *resources,
                              bp_mat ctm, bp_mat smask_ctm, const bp_val *smask_dict,
                              const uint8_t *clip_mask, float alpha, bp_blend_mode bm,
                              bp_surface *surf, int num_threads, int depth) {
    if (!sh_val) return;
    bp_surface_ensure_bg(surf);
    if (surf->rgba16 || surf->sbatch) bp_surface_flush_rgba16(surf);
    const bp_val *sh_dict = (sh_val->type == BP_VAL_STREAM) ? sh_val->u.stream.dict : sh_val;
    if (!sh_dict || sh_dict->type != BP_VAL_DICT) return;

    int sh_type = (int)bp_val_int(bp_dict_get_resolved(doc, arena, sh_dict, "ShadingType"), 0);
    if (sh_type == 5 && sh_val->type == BP_VAL_STREAM) {
        int obj_num = sh_val->u.stream.obj_num;
        uint8_t *cached = bp_sh_cache_lookup(doc, obj_num, surf->w, surf->h, ctm);
        bool tight_mem = (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 64u * 1024u * 1024u);
        if (!cached && !smask_dict && !clip_mask && alpha >= 0.9999f && bm == BP_BM_NORMAL && tight_mem) {
            bp_render_shading_type5(doc, arena, sh_val, ctm, NULL, 1.0f, BP_BM_NORMAL, surf, num_threads);
            return;
        }
        /* Evaluate SMask BEFORE allocating shading buffer so mrgba shrinks to lum first */
        float *lum = bp_render_smask_lum(doc, arena, fc, smask_dict, resources,
                                         smask_ctm, clip_mask, surf->w, surf->h, num_threads, depth);
        bool owns = false;
        if (!cached) {
            size_t npx = (size_t)surf->w * (size_t)surf->h;
            uint8_t *srgba8 = (uint8_t *)calloc(npx * 4u, 1u);
            if (!srgba8) { free(lum); return; }
            bp_render_shading_type5_rgba8(doc, arena, sh_val, ctm, surf->w, surf->h, srgba8, num_threads);
            if (obj_num > 0 && !tight_mem && !smask_dict) {
                cached = bp_sh_cache_insert(doc, obj_num, surf->w, surf->h, ctm, srgba8);
            } else {
                cached = srgba8;
                owns = true;
            }
        }
        bp_surface ts = {surf->w, surf->h, NULL, false, cached, NULL, 0, false, NULL, 1, 0u, 0, false, false};
        bp_composite_surface(surf, &ts, lum, alpha, bm, num_threads);
        free(lum);
        if (owns) free(cached);
        return;
    }

    if (smask_dict != NULL) {
        size_t npx = (size_t)surf->w * (size_t)surf->h;
        uint8_t *srgba = (uint8_t *)calloc(npx * 4u, 1u);
        if (!srgba) return;
        bp_surface ts = {surf->w, surf->h, NULL, false, srgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
        if (sh_type == 1) {
            bp_render_shading_type1(doc, arena, sh_dict, ctm, NULL, surf->w, surf->h,
                                    1.0f, BP_BM_NORMAL, &ts, num_threads);
        } else if (sh_type == 2 || sh_type == 3) {
            bp_render_shading_type2_3(doc, arena, sh_dict, ctm, NULL,
                                      1.0f, BP_BM_NORMAL, &ts, num_threads);
        } else if ((sh_type == 4 || sh_type == 6 || sh_type == 7) && sh_val->type == BP_VAL_STREAM) {
            bp_render_shading_mesh_rgba8(doc, arena, sh_val, ctm, surf->w, surf->h, srgba, num_threads);
        }
        float *lum = bp_render_smask_lum(doc, arena, fc, smask_dict, resources,
                                         smask_ctm, clip_mask, surf->w, surf->h, num_threads, depth);
        bp_composite_surface(surf, &ts, lum, alpha, bm, num_threads);
        free(lum);
        free(srgba);
    } else {
        if (sh_type == 1) {
            bp_render_shading_type1(doc, arena, sh_dict, ctm, clip_mask, surf->w, surf->h,
                                    alpha, bm, surf, num_threads);
        } else if (sh_type == 2 || sh_type == 3) {
            bp_render_shading_type2_3(doc, arena, sh_dict, ctm, clip_mask,
                                      alpha, bm, surf, num_threads);
        } else if ((sh_type == 4 || sh_type == 6 || sh_type == 7) && sh_val->type == BP_VAL_STREAM) {
            bp_render_shading_mesh(doc, arena, sh_val, ctm, clip_mask, alpha, bm, surf, num_threads);
        }
    }
}

/* ==================== Streaming Content Stream Tokenizer ==================== */

enum {
    BP_CC_NORMAL = 0x00u,
    BP_CC_WS     = 0x01u,
    BP_CC_DELIM  = 0x02u,
    BP_CC_STOP   = 0x03u, /* WS | DELIM */
    BP_CC_DIGIT  = 0x04u,
    BP_CC_SIGN   = 0x08u,
    BP_CC_DOT    = 0x10u,
    BP_CC_NUM0   = 0x1Cu  /* DIGIT | SIGN | DOT */
};

static const uint8_t bp_cc[256] = {
    /* 0x00 NUL */ BP_CC_WS,    0, 0, 0, 0, 0, 0, 0,
    /* 0x08 BS  */ 0, BP_CC_WS /* \t */, BP_CC_WS /* \n */, 0, BP_CC_WS /* \f */, BP_CC_WS /* \r */, 0, 0,
    /* 0x10     */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x20 SP  */ BP_CC_WS, 0, 0, 0, 0, BP_CC_DELIM /* % */, 0, 0,
    /* 0x28 (   */ BP_CC_DELIM, BP_CC_DELIM /* ) */, 0, BP_CC_SIGN /* + */, 0, BP_CC_SIGN /* - */, BP_CC_DOT /* . */, BP_CC_DELIM /* / */,
    /* 0x30 0-7 */ BP_CC_DIGIT, BP_CC_DIGIT, BP_CC_DIGIT, BP_CC_DIGIT, BP_CC_DIGIT, BP_CC_DIGIT, BP_CC_DIGIT, BP_CC_DIGIT,
    /* 0x38 8-9 */ BP_CC_DIGIT, BP_CC_DIGIT, 0, 0, BP_CC_DELIM /* < */, 0, BP_CC_DELIM /* > */, 0,
    /* 0x40     */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x50     */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, BP_CC_DELIM /* [ */, 0, BP_CC_DELIM /* ] */, 0, 0,
    /* 0x60     */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x70     */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, BP_CC_DELIM /* { */, 0, BP_CC_DELIM /* } */, 0, 0
};

#define BP_OP1(a)       ((uint32_t)(uint8_t)(a))
#define BP_OP2(a, b)    ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8))
#define BP_OP3(a, b, c) ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | ((uint32_t)(uint8_t)(c) << 16))

typedef enum bp_tok_kind {
    TOK_NONE = 0,
    TOK_NUM,
    TOK_NAME,
    TOK_STR,
    TOK_BOOL,
    TOK_NULL,
    TOK_ARRAY,
    TOK_DICT,
    TOK_OP,
    TOK_RAWNUM   /* extraction only: number slice, converted by bp_op_num */
} bp_tok_kind;

typedef struct bp_op_val {
    uint32_t kind;
    uint32_t op_code;
    union {
        double num;
        int64_t b;
        struct { size_t off; size_t len; } str;
        struct { size_t start; size_t count; } arr;
        struct { const uint8_t *ptr; size_t len; } raw; /* TOK_DICT bytes */
    } u;
} bp_op_val;

typedef struct bp_tok_buf {
    uint8_t *str_buf;
    size_t str_len;
    size_t str_cap;

    bp_op_val *arr_buf;
    size_t arr_len;
    size_t arr_cap;
} bp_tok_buf;

static inline const char *bp_op_name(const bp_tok_buf *tb, const bp_op_val *v) {
    return (const char *)(tb->str_buf + v->u.str.off);
}

static void bp_tok_buf_init(bp_tok_buf *tb) {
    tb->str_cap = 4096;
    tb->str_buf = (uint8_t *)malloc(tb->str_cap);
    tb->str_len = 0;

    tb->arr_cap = 256;
    tb->arr_buf = (bp_op_val *)malloc(tb->arr_cap * sizeof(bp_op_val));
    tb->arr_len = 0;
}

static void bp_tok_buf_free(bp_tok_buf *tb) {
    free(tb->str_buf);
    free(tb->arr_buf);
}

static inline void bp_tok_buf_reset(bp_tok_buf *tb) {
    tb->str_len = 0;
    tb->arr_len = 0;
}

static bool bp_tok_append_byte(bp_tok_buf *tb, uint8_t c) {
    if (tb->str_len >= tb->str_cap) {
        size_t nc = tb->str_cap ? tb->str_cap * 2 : 4096;
        uint8_t *nb = (uint8_t *)realloc(tb->str_buf, nc);
        if (!nb) return false;
        tb->str_buf = nb;
        tb->str_cap = nc;
    }
    tb->str_buf[tb->str_len++] = c;
    return true;
}

static bool bp_tok_append_arr(bp_tok_buf *tb, const bp_op_val *v) {
    if (tb->arr_len >= tb->arr_cap) {
        size_t nc = tb->arr_cap ? tb->arr_cap * 2 : 256;
        bp_op_val *nb = (bp_op_val *)realloc(tb->arr_buf, nc * sizeof(bp_op_val));
        if (!nb) return false;
        tb->arr_buf = nb;
        tb->arr_cap = nc;
    }
    tb->arr_buf[tb->arr_len++] = *v;
    return true;
}

static inline bool bp_is_ws(uint8_t c) {
    return (bp_cc[c] & BP_CC_WS) != 0;
}

static inline bool bp_is_delim(uint8_t c) {
    return (bp_cc[c] & BP_CC_DELIM) != 0;
}

static inline int bp_hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ==================== Streaming Content Reader (Zero-Copy Double-Buffer) ==================== */

#define BP_CR_PROD_SIZE     (1024u * 1024u)
#define BP_CR_REFILL_THRESH (65536u)
#define BP_CR_BUF_SIZE      (BP_CR_REFILL_THRESH + BP_CR_PROD_SIZE)

typedef enum bp_cr_mode {
    BP_CR_NONE = 0,
    BP_CR_RAW,
    BP_CR_FLATE,
    BP_CR_MEM
} bp_cr_mode;

typedef struct bp_cr_seg {
    bp_cr_mode mode;
    size_t off;
    size_t len;
    uint8_t *mem_buf;
    size_t mem_len;
} bp_cr_seg;

typedef struct bp_content_reader {
    bp_doc *doc;
    bp_cr_seg *segs;
    int n_segs;
    int cur_idx;

    uint8_t *bufs[2];
    int active_idx;
    uint8_t *buf; /* points to bufs[active_idx] */
    size_t cap;
    bool eof;
    bool need_sep;

    bp_cr_mode mode;
    size_t raw_off;
    size_t raw_rem;
    bp_flate_stream *flate;
    uint8_t *mem_buf;
    size_t mem_pos;
    size_t mem_len;

    /* Background producer thread */
    int prod_idx;
    size_t prod_len;
    bool prod_ready;
    bool prod_eof;
    bool prod_stop;
    bool has_thread;
    pthread_t prod_tid;
    pthread_mutex_t mu;
    pthread_cond_t cv_prod;
    pthread_cond_t cv_cons;
} bp_content_reader;

/* ==================== Transparency groups (ISO 32000-2, 11.4.6 / 11.6.6) ====================
 *
 * A Form XObject with /Group << /S /Transparency >> is a transparency group:
 *   - isolated (/I true): the group starts on a transparent backdrop.
 *   - knockout (/K true): each painted object replaces the group's initial backdrop
 *     inside its own shape instead of compositing with earlier objects.
 *
 * Non-isolated and knockout groups depend on the backdrop they are painted over, so they
 * cannot be cached or flattened by the ordinary offscreen-bitmap form path.  They are
 * composited on full parent-sized straight-RGBA float buffers:
 *   R = content painted over F (a copy of the parent backdrop, or transparent if isolated)
 *   A = content painted over a transparent backdrop (the "twin" isolated rendering)
 * The group object is recovered by removing the backdrop:
 *   Gp = Rp - (1 - aA) * Fp        (premultiplied),   Ga = aA
 * (this holds for any blend modes used inside the group because the backdrop enters the
 * blend linearly with weight (1 - aA)), and then composited over the parent with the
 * /Group's BBox clip, the invocation alpha and blend mode.  An isolated knockout group
 * needs no twin (G = R).  When a non-isolated group has no blend modes inside, R is the
 * same composition and the formula still reduces to the ordinary source-over result.
 *
 * Forms without /Group that (transitively) invoke such a group are context dependent too:
 * a non-isolated group nested in them must see the real parent backdrop.  They are
 * painted through float buffers as well; inside a knockout group a plain Form XObject is
 * transparent to knockout and its painting operators become knockout elements of the
 * enclosing group (handled in the Do operator below).
 */
static bool bp_form_group_props(bp_doc *doc, bp_arena *arena, const bp_val *fdict,
                                bool *isolated, bool *knockout) {
    if (isolated) *isolated = false;
    if (knockout) *knockout = false;
    if (!fdict || fdict->type != BP_VAL_DICT) return false;
    bp_val *g = bp_dict_get_resolved(doc, arena, fdict, "Group");
    if (!g || g->type != BP_VAL_DICT) return false;
    bp_val *s = bp_dict_get_resolved(doc, arena, g, "S");
    if (!bp_val_is_name(s, "Transparency")) return false;
    bp_val *iv = bp_dict_get_resolved(doc, arena, g, "I");
    bp_val *kv = bp_dict_get_resolved(doc, arena, g, "K");
    if (isolated) *isolated = (iv && iv->type == BP_VAL_BOOL && iv->u.b);
    if (knockout) *knockout = (kv && kv->type == BP_VAL_BOOL && kv->u.b);
    return true;
}

/* Lightweight content scanner: does this stream invoke a Form XObject whose rendering
 * depends on the backdrop (a non-isolated or knockout transparency group, directly or
 * through a plain form)?  Only names immediately preceding Do are considered. */
static bool bp_scan_is_ws(uint8_t c) {
    return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32;
}
static bool bp_scan_is_delim(uint8_t c) {
    return bp_scan_is_ws(c) || c == '(' || c == ')' || c == '<' || c == '>' ||
           c == '[' || c == ']' || c == '{' || c == '}' || c == '/' || c == '%';
}

static bool bp_form_content_ctx_dep(bp_doc *doc, bp_arena *arena, const uint8_t *data, size_t len,
                                    const bp_val *resources, int depth,
                                    int *visited, int *nvis, int vcap) {
    if (!data || len == 0 || depth > 24) return false;
    bp_val *xod = bp_dict_get_resolved(doc, arena, resources, "XObject");
    if (!xod || xod->type != BP_VAL_DICT || xod->u.dict.len <= 0) return false;
    size_t i = 0;
    const uint8_t *last_name = NULL;
    size_t last_len = 0;
    bool have_name = false;
    while (i < len) {
        uint8_t c = data[i];
        if (bp_scan_is_ws(c)) { i++; continue; }
        if (c == '%') { while (i < len && data[i] != '\n' && data[i] != '\r') i++; continue; }
        if (c == '(') {
            int nest = 1;
            i++;
            while (i < len && nest > 0) {
                if (data[i] == '\\') { i += 2; continue; }
                if (data[i] == '(') nest++;
                else if (data[i] == ')') nest--;
                i++;
            }
            have_name = false;
            continue;
        }
        if (c == '<') {
            if (i + 1 < len && data[i + 1] == '<') { i += 2; }
            else {
                i++;
                while (i < len && data[i] != '>') i++;
                if (i < len) i++;
            }
            have_name = false;
            continue;
        }
        if (c == '>') {
            if (i + 1 < len && data[i + 1] == '>') i += 2; else i++;
            have_name = false;
            continue;
        }
        if (c == '[' || c == ']' || c == '{' || c == '}') { i++; have_name = false; continue; }
        if (c == '/') {
            size_t s = ++i;
            while (i < len && !bp_scan_is_delim(data[i])) i++;
            last_name = data + s;
            last_len = i - s;
            have_name = true;
            continue;
        }
        size_t s = i;
        while (i < len && !bp_scan_is_delim(data[i])) i++;
        size_t tl = i - s;
        if (tl == 2 && data[s] == 'D' && data[s + 1] == 'o') {
            if (have_name && last_len > 0 && last_len < 120) {
                char key[128];
                memcpy(key, last_name, last_len);
                key[last_len] = '\0';
                bp_val *xo = bp_dict_get_resolved(doc, arena, xod, key);
                if (xo && xo->type == BP_VAL_STREAM) {
                    bp_val *xd = xo->u.stream.dict;
                    bp_val *sub = bp_dict_get_resolved(doc, arena, xd, "Subtype");
                    if (bp_val_is_name(sub, "Form")) {
                        bool iso = false, ko = false;
                        if (bp_form_group_props(doc, arena, xd, &iso, &ko) && (!iso || ko)) return true;
                        int objn = xo->u.stream.obj_num;
                        bool seen = false;
                        for (int v = 0; v < *nvis; v++) if (visited[v] == objn) { seen = true; break; }
                        if (!seen && objn > 0 && *nvis < vcap) {
                            visited[(*nvis)++] = objn;
                            const bp_val *fres = bp_dict_get_resolved(doc, arena, xd, "Resources");
                            if (!fres || fres->type != BP_VAL_DICT) fres = resources;
                            bp_val *fxd = bp_dict_get_resolved(doc, arena, fres, "XObject");
                            if (fxd && fxd->type == BP_VAL_DICT && fxd->u.dict.len > 0) {
                                size_t flen = 0;
                                uint8_t *fdata = bp_decode_stream(doc, arena, xo, &flen);
                                if (fdata) {
                                    bool dep = bp_form_content_ctx_dep(doc, arena, fdata, flen, fres,
                                                                       depth + 1, visited, nvis, vcap);
                                    free(fdata);
                                    if (dep) return true;
                                }
                            }
                        }
                    }
                }
            }
            have_name = false;
            continue;
        }
        if (tl == 2 && data[s] == 'B' && data[s + 1] == 'I') {
            /* Skip inline image binary data up to the closing EI. */
            i = s + 2;
            while (i + 2 < len) {
                if (bp_scan_is_ws(data[i]) && data[i + 1] == 'E' && data[i + 2] == 'I' &&
                    (i + 3 >= len || bp_scan_is_delim(data[i + 3]) || bp_scan_is_ws(data[i + 3]))) {
                    i += 3;
                    break;
                }
                i++;
            }
            have_name = false;
            continue;
        }
        have_name = false;
    }
    return false;
}

/* Float scratch surface helpers for group compositing. */
static bp_surface bp_make_f32_surface(int w, int h, float *buf, int threads) {
    bp_surface s;
    memset(&s, 0, sizeof(s));
    s.w = w;
    s.h = h;
    s.rgba = buf;
    s.premul = false;
    s.sbatch_threads = threads;
    return s;
}

/* Bounded workspace for the transparency-group path.  It paints into full-page
 * float planes: 4 bytes/px for the coverage mask, 20 for an isolated knockout
 * group (mask + result) and 52 for a non-isolated group (mask + backdrop +
 * result + alpha).  Nesting repeats that cost at every depth, so each depth
 * gets cap/(depth+1) bytes; the sum over the 48 permitted XObject levels stays
 * below about 4.5x the cap.  The cap is min(128 MiB, mem_budget/8).  A caller
 * that does not fit returns to the ordinary offscreen form path (isolated
 * rendering, already bounded) instead of attempting the huge allocation. */
#define BP_GROUP_WORK_CAP_BYTES (128u * 1024u * 1024u)
static size_t bp_group_work_limit(const bp_doc *doc, int depth) {
    size_t cap = BP_GROUP_WORK_CAP_BYTES;
    if (doc && doc->mem_budget_bytes > 0) {
        size_t share = doc->mem_budget_bytes / 8u;
        if (share < cap) cap = share;
    }
    unsigned level = depth > 0 ? (unsigned)depth + 1u : 1u;
    if (level > 48u) level = 48u;
    return cap / level;
}

static bool bp_group_work_fits(const bp_doc *doc, int depth, size_t npx, size_t bytes_per_px) {
    if (npx == 0 || bytes_per_px == 0 || npx > SIZE_MAX / bytes_per_px) return false;
    return npx * bytes_per_px <= bp_group_work_limit(doc, depth);
}

/* Device-space coverage of the transformed form /BBox.  The BBox clips the group
 * (including the initial-backdrop restoration of knockout groups): everything outside
 * it must leave the parent untouched. */
static void bp_form_bbox_coverage(bp_mat ctm, double bx0, double by0, double bx1, double by1,
                                  int w, int h, float *cov) {
    double det = ctm.a * ctm.d - ctm.b * ctm.c;
    if (fabs(det) < 1e-12) {
        memset(cov, 0, (size_t)w * (size_t)h * sizeof(float));
        return;
    }
    double inv = 1.0 / det;
    for (int y = 0; y < h; y++) {
        float *row = cov + (size_t)y * (size_t)w;
        double py = (double)y + 0.5 - ctm.f;
        for (int x = 0; x < w; x++) {
            double px = (double)x + 0.5 - ctm.e;
            double u = (ctm.d * px - ctm.b * py) * inv;
            double v = (-ctm.c * px + ctm.a * py) * inv;
            row[x] = (u >= bx0 && u <= bx1 && v >= by0 && v <= by1) ? 1.0f : 0.0f;
        }
    }
}

static int bp_exec_content_stream_impl(bp_doc *doc, bp_arena *arena,
                                       bp_content_reader *cr,
                                       const uint8_t *stream_data, size_t stream_len,
                                       const bp_val *resources, bp_mat base_ctm,
                                       bp_surface *surf, int num_threads, int depth,
                                       const bp_gstate *seed_gs, bp_t3_metrics *t3m,
                                       bp_ko_ctx *ko);

static bool bp_render_form_group(bp_doc *doc, bp_arena *arena, const bp_val *form_stm,
                                 const bp_val *form_res, bp_mat form_ctm,
                                 double bx0, double by0, double bx1, double by1,
                                 bool is_group, bool isolated, bool knockout, bool passthrough,
                                 const float *eff_lum, float alpha, bp_blend_mode bm,
                                 bp_surface *surf, int num_threads, int depth,
                                 const bp_gstate *caller_gs) {
    if (!surf || (!surf->rgba && !surf->rgba8_direct)) return false;
    if (depth >= 48) return false;
    int W = surf->w, H = surf->h;
    size_t npx = (size_t)W * (size_t)H;
    if (npx == 0) return false;

    bool iso_effective = is_group ? isolated : false;
    bool knockout_effective = is_group && knockout;
    /* Cap nested dual-pass non-isolated group depth to prevent 2^N blowup
     * on deeply nested non-isolated/knockout transparency groups. */
    if (!iso_effective && depth >= 4) iso_effective = true;
    /* Refuse before allocating anything: the caller then takes the ordinary
     * offscreen path, which is bounded by the form cache tier / crop. */
    if (!bp_group_work_fits(doc, depth, npx, iso_effective ? 20u : 52u)) return false;

    /* The group's initial backdrop is the destination as it stands now.  A
     * lazy page background must be materialized before that snapshot (or
     * before the deferred rect batch replaces it), not read as zeros. */
    bp_surface_ensure_bg(surf);
    if (surf->rgba16 || surf->sbatch) bp_surface_flush_rgba16(surf);

    float *mask = (float *)malloc(npx * sizeof(float));
    if (!mask) return false;
    bp_form_bbox_coverage(form_ctm, bx0, by0, bx1, by1, W, H, mask);
    if (eff_lum) {
        for (size_t i = 0; i < npx; i++) {
            float l = eff_lum[i];
            if (l < 0.0f) l = 0.0f; else if (l > 1.0f) l = 1.0f;
            mask[i] *= l;
        }
    }

    size_t flen = 0;
    uint8_t *fdata = bp_decode_stream(doc, arena, form_stm, &flen);
    if (!fdata || flen == 0) {
        free(fdata);
        free(mask);
        return false;
    }

    float *Fbuf = NULL, *Rbuf = NULL, *Abuf = NULL;
    bp_surface Fs, Rs, As;
    bool ok = true;

    if (iso_effective) {
        Rbuf = (float *)calloc(npx, 4u * sizeof(float));
        if (!Rbuf) ok = false;
    } else {
        Fbuf = (float *)malloc(npx * 4u * sizeof(float));
        Rbuf = (float *)malloc(npx * 4u * sizeof(float));
        Abuf = (float *)calloc(npx, 4u * sizeof(float));
        if (!Fbuf || !Rbuf || !Abuf) ok = false;
    }
    if (!ok) {
        free(Fbuf); free(Rbuf); free(Abuf); free(fdata); free(mask);
        return false;
    }
    if (iso_effective) {
        Rs = bp_make_f32_surface(W, H, Rbuf, num_threads);
    } else {
        Fs = bp_make_f32_surface(W, H, Fbuf, num_threads);
        Rs = bp_make_f32_surface(W, H, Rbuf, num_threads);
        As = bp_make_f32_surface(W, H, Abuf, num_threads);
        bp_surface_read_straight(surf, Fbuf);
        memcpy(Rbuf, Fbuf, npx * 4u * sizeof(float));
    }

    /* Content seed: a plain (non-group) context-dependent form inherits the invocation
     * nonstroking/stroking alpha and blend mode as graphics state, while a transparency
     * group starts from the default state and receives alpha/blend at composite time. */
    bp_gstate seed;
    const bp_gstate *seed_ptr = NULL;
    if (caller_gs) {
        bp_gstate_make_form_seed(&seed, caller_gs, form_ctm);
        if (!is_group) {
            seed.fill_alpha = alpha <= 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha);
            seed.stroke_alpha = seed.fill_alpha;
            seed.bm = bm;
        }
        seed_ptr = &seed;
    } else if (!is_group) {
        bp_gstate_init_default(&seed, form_ctm);
        seed.fill_alpha = alpha <= 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha);
        seed.stroke_alpha = seed.fill_alpha;
        seed.bm = bm;
        seed_ptr = &seed;
    }

    if (iso_effective) {
        bp_ko_ctx ctx;
        bp_ko_ctx *kp = NULL;
        if (knockout_effective) {
            ctx.group = &Rs;
            ctx.backdrop = NULL;
            ctx.clip = NULL;
            kp = &ctx;
        }
        bp_exec_content_stream_impl(doc, arena, NULL, fdata, flen, form_res, form_ctm,
                                    &Rs, num_threads, depth + 1, seed_ptr, NULL, kp);
        if (Rs.sbatch) bp_surface_flush_sbatch(&Rs, num_threads);
        bp_composite_surface(surf, &Rs, mask, alpha, bm, num_threads);
        bp_surface_free_sbatch(&Rs);
    } else {
        bp_ko_ctx ctxR, ctxA;
        bp_ko_ctx *kpR = NULL;
        if (knockout_effective) {
            ctxR.group = &Rs;
            ctxR.backdrop = &Fs;
            ctxR.clip = NULL;
            kpR = &ctxR;
        }
        bp_exec_content_stream_impl(doc, arena, NULL, fdata, flen, form_res, form_ctm,
                                    &Rs, num_threads, depth + 1, seed_ptr, NULL, kpR);
        if (Rs.sbatch) bp_surface_flush_sbatch(&Rs, num_threads);
        if (knockout_effective) {
            ctxA.group = &As;
            ctxA.backdrop = NULL;
            ctxA.clip = NULL;
            bp_exec_content_stream_impl(doc, arena, NULL, fdata, flen, form_res, form_ctm,
                                        &As, num_threads, depth + 1, seed_ptr, NULL, &ctxA);
            if (As.sbatch) bp_surface_flush_sbatch(&As, num_threads);
        } else {
            bp_exec_content_stream_impl(doc, arena, NULL, fdata, flen, form_res, form_ctm,
                                        &As, num_threads, depth + 1, seed_ptr, NULL, NULL);
            if (As.sbatch) bp_surface_flush_sbatch(&As, num_threads);
        }
        /* Recover the premultiplied group object and store it in As as straight RGBA. */
        for (size_t i = 0; i < npx; i++) {
            float ga = Abuf[i * 4u + 3u];
            if (ga < 0.0f) ga = 0.0f; else if (ga > 1.0f) ga = 1.0f;
            if (ga <= 1e-6f) {
                Abuf[i * 4u + 0u] = 0.0f;
                Abuf[i * 4u + 1u] = 0.0f;
                Abuf[i * 4u + 2u] = 0.0f;
                Abuf[i * 4u + 3u] = 0.0f;
                continue;
            }
            float fa = Fbuf[i * 4u + 3u];
            float ra = Rbuf[i * 4u + 3u];
            float inv_ga = 1.0f / ga;
            for (int c = 0; c < 3; c++) {
                float rp = Rbuf[i * 4u + (size_t)c] * ra;
                float fp = Fbuf[i * 4u + (size_t)c] * fa;
                float gp = rp - (1.0f - ga) * fp;
                float cs = gp * inv_ga;
                if (cs < 0.0f) cs = 0.0f; else if (cs > 1.0f) cs = 1.0f;
                Abuf[i * 4u + (size_t)c] = cs;
            }
            Abuf[i * 4u + 3u] = ga;
        }
        float fa_out = passthrough ? 1.0f : alpha;
        bp_blend_mode bm_out = passthrough ? BP_BM_NORMAL : bm;
        bp_composite_surface(surf, &As, mask, fa_out, bm_out, num_threads);
        bp_surface_free_sbatch(&Rs);
        bp_surface_free_sbatch(&As);
    }

    free(Fbuf);
    free(Rbuf);
    free(Abuf);
    free(fdata);
    free(mask);
    return true;
}

/* A plain (non-group) Form XObject invoked inside a knockout group is transparent to
 * knockout: execute its content as knockout elements of the enclosing group, clipped to
 * its BBox (intersected with any enclosing plain-form BBox masks). */
static void bp_exec_ko_plain_form(bp_doc *doc, bp_arena *arena, const bp_val *xobj,
                                  const bp_val *parent_res, const bp_gstate *gs,
                                  bp_ko_ctx *ko, int num_threads, int depth) {
    if (!xobj || xobj->type != BP_VAL_STREAM || !ko || !ko->group || depth >= 46) return;
    bp_val *fdict = xobj->u.stream.dict;
    double raw_bbox[4] = {0.0, 0.0, 1000.0, 1000.0};
    bp_val *bv = bp_dict_get_resolved(doc, arena, fdict, "BBox");
    if (bv) bp_read_rect(doc, arena, bv, raw_bbox);
    double bx0 = raw_bbox[0] < raw_bbox[2] ? raw_bbox[0] : raw_bbox[2];
    double bx1 = raw_bbox[0] > raw_bbox[2] ? raw_bbox[0] : raw_bbox[2];
    double by0 = raw_bbox[1] < raw_bbox[3] ? raw_bbox[1] : raw_bbox[3];
    double by1 = raw_bbox[1] > raw_bbox[3] ? raw_bbox[1] : raw_bbox[3];
    if (bx1 - bx0 <= 1e-9 || by1 - by0 <= 1e-9) return;
    bp_mat fm = bp_mat_identity();
    bp_val *mv = bp_dict_get_resolved(doc, arena, fdict, "Matrix");
    if (mv) bp_read_matrix(doc, arena, mv, &fm);
    bp_mat fctm = bp_mat_mul(fm, gs->ctm);
    double ex = hypot(fctm.a * (bx1 - bx0), fctm.b * (bx1 - bx0));
    double ey = hypot(fctm.c * (by1 - by0), fctm.d * (by1 - by0));
    if (ex <= 0.0 || ey <= 0.0) return;
    bp_surface *g = ko->group;
    /* Exact viewport culling. */
    double cx[4] = {bx0, bx1, bx0, bx1};
    double cy[4] = {by0, by0, by1, by1};
    double sx0 = 1e30, sy0 = 1e30, sx1 = -1e30, sy1 = -1e30;
    for (int i = 0; i < 4; i++) {
        double px, py;
        bp_mat_apply(fctm, cx[i], cy[i], &px, &py);
        if (px < sx0) sx0 = px;
        if (px > sx1) sx1 = px;
        if (py < sy0) sy0 = py;
        if (py > sy1) sy1 = py;
    }
    if (sx1 < -1.0 || sx0 > (double)g->w + 1.0 || sy1 < -1.0 || sy0 > (double)g->h + 1.0) return;

    const bp_val *fres = bp_dict_get_resolved(doc, arena, fdict, "Resources");
    if (!fres || fres->type != BP_VAL_DICT) fres = parent_res;
    size_t npx = (size_t)g->w * (size_t)g->h;
    if (!bp_group_work_fits(doc, depth, npx, 4u)) return;
    float *mask = (float *)malloc(npx * sizeof(float));
    if (!mask) return;
    bp_form_bbox_coverage(fctm, bx0, by0, bx1, by1, g->w, g->h, mask);
    if (ko->clip) {
        for (size_t i = 0; i < npx; i++) mask[i] *= ko->clip[i];
    }
    size_t flen = 0;
    uint8_t *fdata = bp_decode_stream(doc, arena, xobj, &flen);
    if (fdata && flen > 0) {
        bp_gstate seed = *gs;
        seed.ctm = fctm;
        seed.clip_owned = false;
        seed.text_clip = NULL;
        seed.text_clip_owned = false;
        bp_ko_ctx inner;
        inner.group = ko->group;
        inner.backdrop = ko->backdrop;
        inner.clip = mask;
        bp_exec_content_stream_impl(doc, arena, NULL, fdata, flen, fres, fctm, g,
                                    num_threads, depth + 1, &seed, NULL, &inner);
    }
    free(fdata);
    free(mask);
}

/* Composite one finished knockout element from the scratch surface into the group and
 * clear the scratch surface for the next element. */
static void bp_ko_emit(bp_ko_ctx *ko, bp_surface *elem, float ca, bp_blend_mode bm, int num_threads) {
    if (elem->sbatch) bp_surface_flush_sbatch(elem, num_threads);
    bp_knockout_composite(ko->group, elem, ko->backdrop, ca, bm, ko->clip, num_threads);
    memset(elem->rgba, 0, (size_t)elem->w * (size_t)elem->h * 4u * sizeof(float));
}

/* Knockout element classification for the content interpreter. */
static bool bp_ko_paint_info(uint32_t op_code, const bp_gstate *gs, float *ca, bp_blend_mode *bm) {
    switch (op_code) {
    case BP_OP1('S'):
    case BP_OP1('s'):
        *ca = gs->stroke_alpha;
        break;
    case BP_OP1('f'):
    case BP_OP1('F'):
    case BP_OP2('f', '*'):
    case BP_OP1('B'):
    case BP_OP2('B', '*'):
    case BP_OP1('b'):
    case BP_OP2('b', '*'):
    case BP_OP2('T', 'j'):
    case BP_OP2('T', 'J'):
    case BP_OP1('\''):
    case BP_OP1('"'):
    case BP_OP2('s', 'h'):
    case BP_OP2('B', 'I'):
    case BP_OP2('D', 'o'):
        *ca = gs->fill_alpha;
        break;
    default:
        return false;
    }
    *bm = gs->bm;
    return true;
}

static void bp_cr_close_cur(bp_content_reader *cr) {
    if (cr->flate) {
        bp_flate_stream_close(cr->flate);
        cr->flate = NULL;
    }
    if (cr->mem_buf) {
        free(cr->mem_buf);
        cr->mem_buf = NULL;
    }
    cr->mem_pos = 0;
    cr->mem_len = 0;
    cr->raw_rem = 0;
    cr->mode = BP_CR_NONE;
}

static bool bp_cr_open_next(bp_content_reader *cr) {
    bp_cr_close_cur(cr);
    while (cr->cur_idx < cr->n_segs) {
        bp_cr_seg *seg = &cr->segs[cr->cur_idx++];
        if (seg->mode == BP_CR_RAW) {
            cr->mode = BP_CR_RAW;
            cr->raw_off = seg->off;
            cr->raw_rem = seg->len;
            return true;
        }
        if (seg->mode == BP_CR_FLATE) {
            cr->flate = bp_flate_stream_open(cr->doc, seg->off, seg->len);
            if (cr->flate) {
                cr->mode = BP_CR_FLATE;
                return true;
            }
        }
        if (seg->mode == BP_CR_MEM && seg->mem_buf && seg->mem_len > 0) {
            cr->mode = BP_CR_MEM;
            cr->mem_buf = seg->mem_buf;
            seg->mem_buf = NULL;
            cr->mem_pos = 0;
            cr->mem_len = seg->mem_len;
            return true;
        }
        free(seg->mem_buf);
        seg->mem_buf = NULL;
    }
    return false;
}

static size_t bp_cr_fill_chunk(bp_content_reader *cr, uint8_t *dst, size_t dst_cap, bool *eof_out) {
    size_t pos = 0;
    bool hit_eof = false;
    while (pos < dst_cap) {
        if (cr->need_sep) {
            dst[pos++] = ' ';
            cr->need_sep = false;
            continue;
        }
        if (cr->mode == BP_CR_NONE) {
            if (!bp_cr_open_next(cr)) {
                hit_eof = true;
                break;
            }
        }
        size_t want = dst_cap - pos;
        if (cr->mode == BP_CR_RAW) {
            size_t chunk = want < cr->raw_rem ? want : cr->raw_rem;
            if (chunk > 0) {
                int64_t r = bp_doc_read_bytes(cr->doc, dst + pos, chunk, cr->raw_off);
                if (r > 0) {
                    pos += (size_t)r;
                    cr->raw_off += (size_t)r;
                    cr->raw_rem -= (size_t)r;
                } else {
                    cr->raw_rem = 0;
                }
            }
            if (cr->raw_rem == 0) {
                bp_cr_close_cur(cr);
                if (cr->cur_idx < cr->n_segs) cr->need_sep = true;
            }
        } else if (cr->mode == BP_CR_FLATE) {
            bool seof = false;
            int64_t r = bp_flate_stream_read(cr->flate, dst + pos, want, &seof);
            if (r > 0) pos += (size_t)r;
            if (seof || r <= 0) {
                bp_cr_close_cur(cr);
                if (cr->cur_idx < cr->n_segs) cr->need_sep = true;
            }
        } else if (cr->mode == BP_CR_MEM) {
            size_t avail = cr->mem_len - cr->mem_pos;
            size_t chunk = want < avail ? want : avail;
            if (chunk > 0) {
                memcpy(dst + pos, cr->mem_buf + cr->mem_pos, chunk);
                pos += chunk;
                cr->mem_pos += chunk;
            }
            if (cr->mem_pos >= cr->mem_len) {
                bp_cr_close_cur(cr);
                if (cr->cur_idx < cr->n_segs) cr->need_sep = true;
            }
        }
    }
    *eof_out = hit_eof;
    return pos;
}

static void *bp_cr_producer_worker(void *arg) {
    bp_content_reader *cr = (bp_content_reader *)arg;
    for (;;) {
        pthread_mutex_lock(&cr->mu);
        while (cr->prod_ready && !cr->prod_stop) {
            pthread_cond_wait(&cr->cv_prod, &cr->mu);
        }
        if (cr->prod_stop) {
            pthread_mutex_unlock(&cr->mu);
            break;
        }
        int target_idx = cr->prod_idx;
        pthread_mutex_unlock(&cr->mu);

        bool eof = false;
        size_t got = bp_cr_fill_chunk(cr, cr->bufs[target_idx] + BP_CR_REFILL_THRESH, BP_CR_PROD_SIZE, &eof);

        pthread_mutex_lock(&cr->mu);
        cr->prod_len = got;
        cr->prod_eof = eof;
        cr->prod_ready = true;
        pthread_cond_signal(&cr->cv_cons);
        pthread_mutex_unlock(&cr->mu);
        if (eof) break;
    }
    return NULL;
}

static bool bp_cr_init(bp_content_reader *cr, bp_doc *doc, bp_arena *arena,
                       const bp_val **streams, int n_streams) {
    memset(cr, 0, sizeof(*cr));
    /* The reader maps raw stream bytes directly; encrypted streams must go
     * through bp_decode_stream()/bp_load_page_contents() instead. */
    if (doc && doc->encrypted) return false;
    cr->doc = doc;
    cr->cap = BP_CR_BUF_SIZE;
    cr->bufs[0] = (uint8_t *)malloc(cr->cap);
    cr->bufs[1] = (uint8_t *)malloc(cr->cap);
    cr->buf = cr->bufs[0];
    cr->active_idx = 0;
    cr->prod_idx = 1;
    cr->segs = (bp_cr_seg *)calloc((size_t)(n_streams > 0 ? n_streams : 1), sizeof(bp_cr_seg));
    if (!cr->bufs[0] || !cr->bufs[1] || !cr->segs) {
        free(cr->bufs[0]);
        free(cr->bufs[1]);
        free(cr->segs);
        cr->bufs[0] = cr->bufs[1] = cr->buf = NULL;
        cr->segs = NULL;
        return false;
    }

    /* Pre-resolve stream descriptors on main thread so producer never touches arena */
    for (int i = 0; i < n_streams; i++) {
        const bp_val *stm = streams[i];
        if (!stm || stm->type != BP_VAL_STREAM) continue;
        size_t off = stm->u.stream.data_off;
        size_t len = stm->u.stream.data_len;
        if (off > doc->data_len || len > doc->data_len - off) continue;

        const bp_val *dict = stm->u.stream.dict;
        bp_val *filter_val = dict ? bp_dict_get_resolved(doc, arena, dict, "Filter") : NULL;
        bp_val *dp_val = dict ? bp_dict_get_resolved(doc, arena, dict, "DecodeParms") : NULL;
        if (!dp_val && dict) dp_val = bp_dict_get_resolved(doc, arena, dict, "DP");

        bool is_raw = false;
        bool is_flate = false;
        if (!filter_val) {
            is_raw = true;
        } else if (filter_val->type == BP_VAL_NAME) {
            if (strcmp(filter_val->u.str.s, "FlateDecode") == 0 ||
                strcmp(filter_val->u.str.s, "Fl") == 0) {
                is_flate = true;
            }
        } else if (filter_val->type == BP_VAL_ARRAY && filter_val->u.arr.len == 0) {
            is_raw = true;
        } else if (filter_val->type == BP_VAL_ARRAY && filter_val->u.arr.len == 1) {
            bp_val *fv = bp_resolve(doc, arena, filter_val->u.arr.items[0]);
            if (fv && fv->type == BP_VAL_NAME &&
                (strcmp(fv->u.str.s, "FlateDecode") == 0 || strcmp(fv->u.str.s, "Fl") == 0)) {
                is_flate = true;
            }
            if (dp_val && dp_val->type == BP_VAL_ARRAY && dp_val->u.arr.len > 0) {
                dp_val = bp_resolve(doc, arena, dp_val->u.arr.items[0]);
            }
        }

        if (is_flate && dp_val && dp_val->type == BP_VAL_DICT) {
            int pred = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dp_val, "Predictor"), 1);
            if (pred > 1) is_flate = false;
        }

        bp_cr_seg *seg = &cr->segs[cr->n_segs];
        if (is_raw) {
            seg->mode = BP_CR_RAW;
            seg->off = off;
            seg->len = len;
            cr->n_segs++;
        } else if (is_flate) {
            seg->mode = BP_CR_FLATE;
            seg->off = off;
            seg->len = len;
            cr->n_segs++;
        } else {
            size_t mlen = 0;
            uint8_t *mbuf = bp_decode_stream(doc, arena, stm, &mlen);
            if (mbuf && mlen > 0) {
                seg->mode = BP_CR_MEM;
                seg->mem_buf = mbuf;
                seg->mem_len = mlen;
                cr->n_segs++;
            } else {
                free(mbuf);
            }
        }
    }

    if (cr->n_segs == 0) {
        cr->eof = true;
        return true;
    }

    pthread_mutex_init(&cr->mu, NULL);
    pthread_cond_init(&cr->cv_prod, NULL);
    pthread_cond_init(&cr->cv_cons, NULL);
    if (pthread_create(&cr->prod_tid, NULL, bp_cr_producer_worker, cr) == 0) {
        cr->has_thread = true;
    } else {
        pthread_cond_destroy(&cr->cv_cons);
        pthread_cond_destroy(&cr->cv_prod);
        pthread_mutex_destroy(&cr->mu);
    }
    return true;
}

static void bp_cr_destroy(bp_content_reader *cr) {
    if (!cr) return;
    if (cr->has_thread) {
        pthread_mutex_lock(&cr->mu);
        cr->prod_stop = true;
        pthread_cond_signal(&cr->cv_prod);
        pthread_mutex_unlock(&cr->mu);
        pthread_join(cr->prod_tid, NULL);
        pthread_cond_destroy(&cr->cv_cons);
        pthread_cond_destroy(&cr->cv_prod);
        pthread_mutex_destroy(&cr->mu);
        cr->has_thread = false;
    }
    bp_cr_close_cur(cr);
    if (cr->segs) {
        for (int i = 0; i < cr->n_segs; i++) free(cr->segs[i].mem_buf);
        free(cr->segs);
        cr->segs = NULL;
    }
    free(cr->bufs[0]);
    free(cr->bufs[1]);
    cr->bufs[0] = cr->bufs[1] = cr->buf = NULL;
}

static void bp_cr_refill(bp_content_reader *cr, const uint8_t **pp, const uint8_t **pend) {
    if (!cr || cr->eof) return;
    size_t rem = (size_t)(*pend - *pp);

    if (cr->has_thread) {
        pthread_mutex_lock(&cr->mu);
        while (!cr->prod_ready) {
            pthread_cond_wait(&cr->cv_cons, &cr->mu);
        }
        int new_idx = cr->prod_idx;
        size_t got = cr->prod_len;
        bool peof = cr->prod_eof;
        int old_idx = cr->active_idx;

        if (rem <= BP_CR_REFILL_THRESH) {
            uint8_t *dst_start = cr->bufs[new_idx] + BP_CR_REFILL_THRESH - rem;
            if (rem > 0) memcpy(dst_start, *pp, rem);
            cr->active_idx = new_idx;
            cr->buf = cr->bufs[new_idx];
            if (!peof) {
                cr->prod_idx = old_idx;
                cr->prod_ready = false;
                pthread_cond_signal(&cr->cv_prod);
            }
            pthread_mutex_unlock(&cr->mu);
            cr->eof = peof;
            *pp = dst_start;
            *pend = cr->bufs[new_idx] + BP_CR_REFILL_THRESH + got;
            return;
        }
        /* Rare case: rem > BP_CR_REFILL_THRESH (e.g. inside huge token) */
        if (rem > 0 && *pp != cr->buf) memmove(cr->buf, *pp, rem);
        size_t space = cr->cap - rem;
        size_t take = got < space ? got : space;
        if (take > 0) memcpy(cr->buf + rem, cr->bufs[new_idx] + BP_CR_REFILL_THRESH, take);
        if (take < got) {
            memmove(cr->bufs[new_idx] + BP_CR_REFILL_THRESH,
                    cr->bufs[new_idx] + BP_CR_REFILL_THRESH + take, got - take);
            cr->prod_len = got - take;
            peof = false;
        } else if (!peof) {
            cr->prod_ready = false;
            pthread_cond_signal(&cr->cv_prod);
        }
        pthread_mutex_unlock(&cr->mu);
        cr->eof = peof;
        *pp = cr->buf;
        *pend = cr->buf + rem + take;
        return;
    }

    if (rem > 0 && *pp != cr->buf) {
        memmove(cr->buf, *pp, rem);
    }
    bool peof = false;
    size_t got = bp_cr_fill_chunk(cr, cr->buf + rem, cr->cap - rem, &peof);
    cr->eof = peof;
    *pp = cr->buf;
    *pend = cr->buf + rem + got;
}

static inline void bp_skip_ws_comments_cr(const uint8_t **pp, const uint8_t **pend, bp_content_reader *cr) {
    const uint8_t *p = *pp;
    const uint8_t *end = *pend;
    for (;;) {
        while (p < end && (bp_cc[*p] & BP_CC_WS)) p++;
        if (p < end && *p == '%') {
            p++;
            for (;;) {
                while (p < end && *p != '\n' && *p != '\r') p++;
                if (p < end || !cr || cr->eof) break;
                bp_cr_refill(cr, &p, &end);
                if (p >= end) break;
            }
            continue;
        }
        if (p >= end && cr && !cr->eof) {
            bp_cr_refill(cr, &p, &end);
            if (p < end) continue;
        }
        break;
    }
    *pp = p;
    *pend = end;
}

/* Single-pass number scan shared by the streaming tokenizer and the plain
 * extraction walker. On success *pp advances past the number and *out is the
 * value; on failure *pp is untouched so the caller can rescan as a keyword. */
static inline bool bp_nocr_scan_number(const uint8_t **pp, const uint8_t *end, double *out) {
    static const double inv_pow10[19] = {
        1.0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7, 1e-8, 1e-9,
        1e-10, 1e-11, 1e-12, 1e-13, 1e-14, 1e-15, 1e-16, 1e-17, 1e-18
    };
    const uint8_t *q = *pp;
    int neg = 0;
    if (*q == '-') { neg = 1; q++; }
    else if (*q == '+') { q++; }

    uint64_t int_part = 0;
    int digits = 0;
    double val = 0.0;
    int overflow = 0;
    bool has_digit = false;

    while (q < end && (unsigned)(*q - '0') < 10u) {
        has_digit = true;
        if (digits < 18) {
            int_part = int_part * 10u + (uint64_t)(*q - '0');
            digits++;
        } else {
            if (!overflow) { val = (double)int_part; overflow = 1; }
            val = val * 10.0 + (double)(*q - '0');
        }
        q++;
    }
    if (!overflow) val = (double)int_part;

    if (q < end && *q == '.') {
        q++;
        uint64_t frac_int = 0;
        int frac_digits = 0;
        while (q < end && (unsigned)(*q - '0') < 10u) {
            has_digit = true;
            if (frac_digits < 18) {
                frac_int = frac_int * 10u + (uint64_t)(*q - '0');
                frac_digits++;
            }
            q++;
        }
        if (frac_int != 0) {
            val += (double)frac_int * inv_pow10[frac_digits];
        }
    }

    if (has_digit) {
        if (q < end && (*q == 'e' || *q == 'E')) {
            const uint8_t *ep = q + 1;
            int eneg = 0;
            if (ep < end && *ep == '-') { eneg = 1; ep++; }
            else if (ep < end && *ep == '+') { ep++; }
            if (ep < end && (unsigned)(*ep - '0') < 10u) {
                int expv = 0;
                while (ep < end && (unsigned)(*ep - '0') < 10u) {
                    if (expv < 400) expv = expv * 10 + (*ep - '0');
                    ep++;
                }
                q = ep;
                if (eneg) expv = -expv;
                val *= pow(10.0, (double)expv);
            }
        }
        if (q == end || (bp_cc[*q] & BP_CC_STOP)) {
            *out = neg ? -val : val;
            *pp = q;
            return true;
        }
    }
    return false;
}

/* Same grammar as bp_nocr_scan_number without building the double: extraction
 * stores a slice and converts only when an operator actually reads the value. */
static inline bool bp_nocr_skip_number(const uint8_t **pp, const uint8_t *end) {
    const uint8_t *q = *pp;
    if (*q == '-' || *q == '+') q++;
    bool has_digit = false;
    while (q < end && (unsigned)(*q - '0') < 10u) { has_digit = true; q++; }
    if (q < end && *q == '.') {
        q++;
        while (q < end && (unsigned)(*q - '0') < 10u) { has_digit = true; q++; }
    }
    if (!has_digit) return false;
    if (q < end && (*q == 'e' || *q == 'E')) {
        const uint8_t *ep = q + 1;
        if (ep < end && (*ep == '-' || *ep == '+')) ep++;
        if (ep < end && (unsigned)(*ep - '0') < 10u) {
            while (ep < end && (unsigned)(*ep - '0') < 10u) ep++;
            q = ep;
        }
    }
    if (q == end || (bp_cc[*q] & BP_CC_STOP)) { *pp = q; return true; }
    return false;
}

/* Operator or keyword (true/false/null), shared by both tokenizers. */
static inline bp_op_val bp_nocr_scan_word(const uint8_t **pp, const uint8_t *end,
                                          char op_out[32]) {
    const uint8_t *p = *pp;
    bp_op_val tok;
    tok.kind = TOK_OP;
    tok.op_code = 0;
    uint32_t code = 0;
    size_t n = 0;
    while (p < end && !(bp_cc[*p] & BP_CC_STOP)) {
        if (n < 4) code |= ((uint32_t)*p) << (n * 8u);
        if (n + 1 < 32) op_out[n] = (char)*p;
        n++;
        p++;
    }
    if (n < 32) op_out[n] = '\0';
    else op_out[31] = '\0';
    *pp = p;
    if (n == 4 && memcmp(op_out, "true", 4) == 0) {
        tok.kind = TOK_BOOL; tok.u.b = 1;
    } else if (n == 5 && memcmp(op_out, "false", 5) == 0) {
        tok.kind = TOK_BOOL; tok.u.b = 0;
    } else if (n == 4 && memcmp(op_out, "null", 4) == 0) {
        tok.kind = TOK_NULL;
    } else {
        tok.op_code = (n <= 4) ? code : 0u;
    }
    return tok;
}

static bp_op_val bp_next_token_cr(const uint8_t **pp, const uint8_t **pend,
                                    bp_content_reader *cr, bp_tok_buf *tb, char op_out[32]) {
    bp_op_val tok;
    tok.kind = TOK_NONE;
    op_out[0] = '\0';

retry:
    bp_skip_ws_comments_cr(pp, pend, cr);
    const uint8_t *p = *pp;
    const uint8_t *end = *pend;
    if (p >= end) return tok;

    if (cr && !cr->eof && (size_t)(end - p) < BP_CR_REFILL_THRESH) {
        bp_cr_refill(cr, &p, &end);
        *pp = p;
        *pend = end;
        if (p >= end) return tok;
    }

    uint8_t c = *p;

    /* Name: /... */
    if (c == '/') {
        p++;
        size_t start = tb->str_len;
        while (p < end && !(bp_cc[*p] & BP_CC_STOP)) {
            uint8_t ch = *p++;
            if (ch == '#' && p + 1 < end) {
                int h1 = bp_hex_val(p[0]), h2 = bp_hex_val(p[1]);
                if (h1 >= 0 && h2 >= 0) {
                    ch = (uint8_t)((h1 << 4) | h2);
                    p += 2;
                }
            }
            bp_tok_append_byte(tb, ch);
        }
        size_t n = tb->str_len - start;
        bp_tok_append_byte(tb, '\0');
        tok.kind = TOK_NAME;
        tok.u.str.off = start;
        tok.u.str.len = n;
        *pp = p;
        *pend = end;
        return tok;
    }

    /* Literal string: (...) */
    if (c == '(') {
        p++;
        size_t start = tb->str_len;
        int depth = 1;
        while (depth > 0) {
            if (p >= end) {
                if (cr && !cr->eof) {
                    bp_cr_refill(cr, &p, &end);
                    if (p < end) continue;
                }
                break;
            }
            uint8_t ch = *p++;
            if (ch == '(') {
                depth++;
                bp_tok_append_byte(tb, ch);
            } else if (ch == ')') {
                depth--;
                if (depth > 0) bp_tok_append_byte(tb, ch);
            } else if (ch == '\\') {
                if (p >= end && cr && !cr->eof) bp_cr_refill(cr, &p, &end);
                if (p >= end) break;
                uint8_t esc = *p++;
                if (esc == 'n') bp_tok_append_byte(tb, '\n');
                else if (esc == 'r') bp_tok_append_byte(tb, '\r');
                else if (esc == 't') bp_tok_append_byte(tb, '\t');
                else if (esc == 'b') bp_tok_append_byte(tb, '\b');
                else if (esc == 'f') bp_tok_append_byte(tb, '\f');
                else if (esc == '\r') {
                    if (p >= end && cr && !cr->eof) bp_cr_refill(cr, &p, &end);
                    if (p < end && *p == '\n') p++;
                } else if (esc == '\n') {
                    /* line continuation */
                } else if (esc >= '0' && esc <= '7') {
                    int oct = esc - '0';
                    if (p >= end && cr && !cr->eof) bp_cr_refill(cr, &p, &end);
                    if (p < end && *p >= '0' && *p <= '7') {
                        oct = (oct << 3) | (*p++ - '0');
                        if (p >= end && cr && !cr->eof) bp_cr_refill(cr, &p, &end);
                        if (p < end && *p >= '0' && *p <= '7') {
                            oct = (oct << 3) | (*p++ - '0');
                        }
                    }
                    bp_tok_append_byte(tb, (uint8_t)oct);
                } else {
                    bp_tok_append_byte(tb, esc);
                }
            } else if (ch == '\r') {
                bp_tok_append_byte(tb, '\n');
                if (p >= end && cr && !cr->eof) bp_cr_refill(cr, &p, &end);
                if (p < end && *p == '\n') p++;
            } else {
                bp_tok_append_byte(tb, ch);
            }
        }
        tok.kind = TOK_STR;
        tok.u.str.off = start;
        tok.u.str.len = tb->str_len - start;
        *pp = p;
        *pend = end;
        return tok;
    }

    /* Dict << ... >> or Hex string < ... > */
    if (c == '<') {
        if (p + 1 < end && p[1] == '<') {
            /* The dictionary's bytes are copied into tb->str_buf and reported
             * as an offset and length, like names and strings, so the span
             * stays valid across content-reader refills and token-buffer
             * growth. /ActualText and BDC /OC property lists re-parse it with
             * bp_parse_obj_at(). */
            size_t start = tb->str_len;
            bp_tok_append_byte(tb, '<');
            bp_tok_append_byte(tb, '<');
            p += 2;
            int depth = 1;
            while (depth > 0) {
                if (p >= end) {
                    if (cr && !cr->eof) {
                        bp_cr_refill(cr, &p, &end);
                        if (p < end) continue;
                    }
                    break;
                }
                uint8_t ch = *p;
                if (ch == '<' && p + 1 < end && p[1] == '<') {
                    depth++;
                    bp_tok_append_byte(tb, ch);
                    bp_tok_append_byte(tb, ch);
                    p += 2;
                } else if (ch == '>' && p + 1 < end && p[1] == '>') {
                    depth--;
                    bp_tok_append_byte(tb, ch);
                    bp_tok_append_byte(tb, ch);
                    p += 2;
                } else if (ch == '(') {
                    bp_tok_append_byte(tb, ch);
                    p++;
                    int sd = 1;
                    while (sd > 0) {
                        if (p >= end) {
                            if (cr && !cr->eof) {
                                bp_cr_refill(cr, &p, &end);
                                if (p < end) continue;
                            }
                            break;
                        }
                        uint8_t sc = *p++;
                        bp_tok_append_byte(tb, sc);
                        if (sc == '\\') {
                            if (p >= end && cr && !cr->eof) bp_cr_refill(cr, &p, &end);
                            if (p < end) bp_tok_append_byte(tb, *p++);
                        } else if (sc == '(') sd++;
                        else if (sc == ')') sd--;
                    }
                } else {
                    bp_tok_append_byte(tb, ch);
                    p++;
                }
            }
            tok.kind = TOK_DICT;
            tok.u.str.off = start;
            tok.u.str.len = tb->str_len - start;
            *pp = p;
            *pend = end;
            return tok;
        }
        /* Hex string */
        p++;
        size_t start = tb->str_len;
        int hi = -1;
        for (;;) {
            if (p >= end) {
                if (cr && !cr->eof) {
                    bp_cr_refill(cr, &p, &end);
                    if (p < end) continue;
                }
                break;
            }
            uint8_t ch = *p++;
            if (ch == '>') break;
            int hv = bp_hex_val(ch);
            if (hv >= 0) {
                if (hi < 0) hi = hv;
                else {
                    bp_tok_append_byte(tb, (uint8_t)((hi << 4) | hv));
                    hi = -1;
                }
            }
        }
        if (hi >= 0) bp_tok_append_byte(tb, (uint8_t)(hi << 4));
        tok.kind = TOK_STR;
        tok.u.str.off = start;
        tok.u.str.len = tb->str_len - start;
        *pp = p;
        *pend = end;
        return tok;
    }

    /* Array: [ ... ] (guard recursion depth against hostile deeply nested arrays) */
    if (c == '[') {
        static _Thread_local int tls_tok_arr_depth = 0;
        p++;
        if (tls_tok_arr_depth >= 32) {
            int nest = 1;
            while (p < end && nest > 0) {
                uint8_t ch = *p++;
                if (ch == '[') nest++;
                else if (ch == ']') nest--;
                else if (ch == '%') {
                    while (p < end && *p != '\n' && *p != '\r') p++;
                } else if (ch == '(') {
                    int pn = 1;
                    while (p < end && pn > 0) {
                        uint8_t sc = *p++;
                        if (sc == '\\' && p < end) p++;
                        else if (sc == '(') pn++;
                        else if (sc == ')') pn--;
                    }
                }
            }
            tok.kind = TOK_ARRAY;
            tok.u.arr.start = tb->arr_len;
            tok.u.arr.count = 0;
            *pp = p;
            *pend = end;
            return tok;
        }
        tls_tok_arr_depth++;
        size_t start = tb->arr_len;
        size_t count = 0;
        for (;;) {
            bp_skip_ws_comments_cr(&p, &end, cr);
            if (p >= end) break;
            if (*p == ']') { p++; break; }
            char sub_op[32];
            bp_op_val item = bp_next_token_cr(&p, &end, cr, tb, sub_op);
            if (item.kind == TOK_NONE) break;
            if (item.kind != TOK_OP && item.kind != TOK_ARRAY) {
                bp_tok_append_arr(tb, &item);
                count++;
            }
        }
        tls_tok_arr_depth--;
        tok.kind = TOK_ARRAY;
        tok.u.arr.start = start;
        tok.u.arr.count = count;
        *pp = p;
        *pend = end;
        return tok;
    }

    /* Unexpected closing delimiter or procedure braces */
    if (c == ']' || c == '>' || c == ')' || c == '{' || c == '}') {
        p++;
        *pp = p;
        *pend = end;
        goto retry;
    }

    /* Single-pass Number: starts with +, -, ., or digit */
    if (bp_cc[c] & BP_CC_NUM0) {
        double num = 0.0;
        const uint8_t *q = p;
        if (bp_nocr_scan_number(&q, end, &num)) {
            tok.kind = TOK_NUM;
            tok.u.num = num;
            *pp = q;
            *pend = end;
            return tok;
        }
    }

    /* Operator or keyword (true/false/null) */
    tok = bp_nocr_scan_word(&p, end, op_out);
    *pp = p;
    *pend = end;
    return tok;
}

/* Extraction walks fully decoded content in one buffer and is dominated by
 * plain numbers. Skip the streaming refill machinery and all delimiter/string
 * branches for that common case; everything richer falls back to the full
 * tokenizer at the same cursor. */
static inline bp_op_val bp_next_token_extract(const uint8_t **pp, const uint8_t **pend,
                                              bp_tok_buf *tb, char op_out[32]) {
    const uint8_t *p = *pp;
    const uint8_t *end = *pend;
    bp_op_val tok;
    tok.kind = TOK_NONE;
    tok.op_code = 0;
    op_out[0] = '\0';
    for (;;) {
        while (p < end && (bp_cc[*p] & BP_CC_WS)) p++;
        if (p < end && *p == '%') {
            p++;
            while (p < end && *p != '\n' && *p != '\r') p++;
            continue;
        }
        break;
    }
    if (p >= end) { *pp = p; *pend = end; return tok; }
    uint8_t c = *p;
    if (bp_cc[c] & BP_CC_NUM0) {
        const uint8_t *q = p;
        if (bp_nocr_skip_number(&q, end)) {
            tok.kind = TOK_RAWNUM;
            tok.u.raw.ptr = p;
            tok.u.raw.len = (size_t)(q - p);
            *pp = q;
            *pend = end;
            return tok;
        }
    } else if (!(bp_cc[c] & BP_CC_STOP)) {
        tok = bp_nocr_scan_word(&p, end, op_out);
        *pp = p;
        *pend = end;
        return tok;
    }
    return bp_next_token_cr(pp, pend, NULL, tb, op_out);
}

static inline double bp_op_num(const bp_op_val *ops, int n_ops, int idx, double def) {
    if (idx < 0 || idx >= n_ops) return def;
    const bp_op_val *op = &ops[idx];
    if (op->kind == TOK_NUM) return op->u.num;
    if (op->kind == TOK_RAWNUM) {
        double v = 0.0;
        const uint8_t *q = op->u.raw.ptr;
        if (bp_nocr_scan_number(&q, q + op->u.raw.len, &v)) return v;
    }
    return def;
}

/* ==================== Path & Paint Helpers ==================== */

static void bp_path_bbox_dev(const bp_path *p, bp_mat ctm, double *ox0, double *oy0, double *ox1, double *oy1) {
    double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
    for (int i = 0; i < p->pt_len; i++) {
        double dx, dy;
        bp_mat_apply(ctm, p->pts[i].x, p->pts[i].y, &dx, &dy);
        if (dx < x0) x0 = dx;
        if (dy < y0) y0 = dy;
        if (dx > x1) x1 = dx;
        if (dy > y1) y1 = dy;
    }
    *ox0 = x0; *oy0 = y0; *ox1 = x1; *oy1 = y1;
}

static bool bp_path_is_axis_rect_dev(const bp_path *p, bp_mat ctm,
                                     double *ox0, double *oy0, double *ox1, double *oy1) {
    if (!p || p->sub_len != 1) return false;
    int cnt = BP_SUB_COUNT(&p->subs[0]);
    if (cnt != 4 && cnt != 5) return false;
    int st = p->subs[0].start;
    double x[5], y[5];
    for (int i = 0; i < cnt; i++) {
        bp_mat_apply(ctm, p->pts[st + i].x, p->pts[st + i].y, &x[i], &y[i]);
    }
    if (cnt == 5) {
        if (fabs(x[4] - x[0]) > 1e-4 || fabs(y[4] - y[0]) > 1e-4) return false;
    }
    double xmin = x[0], xmax = x[0], ymin = y[0], ymax = y[0];
    for (int i = 1; i < 4; i++) {
        if (x[i] < xmin) xmin = x[i];
        if (x[i] > xmax) xmax = x[i];
        if (y[i] < ymin) ymin = y[i];
        if (y[i] > ymax) ymax = y[i];
    }
    if (xmax - xmin <= 1e-6 || ymax - ymin <= 1e-6) return false;
    bool seen[4] = {false, false, false, false};
    for (int i = 0; i < 4; i++) {
        int bx = (fabs(x[i] - xmin) < 1e-4) ? 0 : ((fabs(x[i] - xmax) < 1e-4) ? 1 : -1);
        int by = (fabs(y[i] - ymin) < 1e-4) ? 0 : ((fabs(y[i] - ymax) < 1e-4) ? 1 : -1);
        if (bx < 0 || by < 0) return false;
        seen[by * 2 + bx] = true;
    }
    if (!(seen[0] && seen[1] && seen[2] && seen[3])) return false;
    *ox0 = xmin; *oy0 = ymin; *ox1 = xmax; *oy1 = ymax;
    return true;
}

/* General content-stream fallback for PatternType 1 tiling patterns:
 * handles PaintType 2 (uncolored), images/forms/text/shadings inside pattern
 * cells, and overlapping cells (BBox > XStep/YStep) in strict PDF order. */
static void bp_render_tiling_pattern_general(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                                             const bp_val *pat_stm, const bp_val *parent_res,
                                             bp_mat base_ctm, double rx0, double ry0, double rx1, double ry1,
                                             const uint8_t *eff_clip, const bp_val *smask_dict,
                                             bp_mat smask_ctm, const float pat_rgb[3],
                                             float alpha, bp_blend_mode bm,
                                             bp_surface *surf, int num_threads, int depth) {
    if (!doc || !arena || !pat_stm || pat_stm->type != BP_VAL_STREAM || !pat_stm->u.stream.dict) return;
    if (depth >= 12) return;
    static _Thread_local int tl_pat_objs[16];
    static _Thread_local int tl_pat_sp = 0;
    int pat_obj_num = pat_stm->u.stream.obj_num;
    if (tl_pat_sp >= 16) return;
    if (pat_obj_num > 0) {
        for (int i = 0; i < tl_pat_sp; i++) {
            if (tl_pat_objs[i] == pat_obj_num) return;
        }
    }
    const bp_val *dict = pat_stm->u.stream.dict;

    double bbox[4] = {0.0, 0.0, 0.0, 0.0};
    bp_val *bbox_val = bp_dict_get_resolved(doc, arena, dict, "BBox");
    if (!bbox_val || !bp_read_rect(doc, arena, bbox_val, bbox)) return;
    if (bbox[0] > bbox[2]) { double t = bbox[0]; bbox[0] = bbox[2]; bbox[2] = t; }
    if (bbox[1] > bbox[3]) { double t = bbox[1]; bbox[1] = bbox[3]; bbox[3] = t; }
    if (bbox[2] - bbox[0] <= 1e-9 || bbox[3] - bbox[1] <= 1e-9) return;

    double xstep = fabs(bp_val_num(bp_dict_get_resolved(doc, arena, dict, "XStep"), 0.0));
    double ystep = fabs(bp_val_num(bp_dict_get_resolved(doc, arena, dict, "YStep"), 0.0));
    if (xstep <= 1e-9 || ystep <= 1e-9) return;

    int paint_type = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "PaintType"), 1);
    bp_mat pmat = bp_mat_identity();
    bp_val *mval = bp_dict_get_resolved(doc, arena, dict, "Matrix");
    if (mval) bp_read_matrix(doc, arena, mval, &pmat);

    bp_mat pat_ctm = bp_mat_mul(pmat, base_ctm);
    bp_mat inv_pat;
    if (!bp_mat_invert(pat_ctm, &inv_pat)) return;

    if (rx0 > rx1) { double t = rx0; rx0 = rx1; rx1 = t; }
    if (ry0 > ry1) { double t = ry0; ry0 = ry1; ry1 = t; }
    int ix0 = (int)floor(rx0), iy0 = (int)floor(ry0);
    int ix1 = (int)ceil(rx1),  iy1 = (int)ceil(ry1);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > surf->w) ix1 = surf->w;
    if (iy1 > surf->h) iy1 = surf->h;
    int tw = ix1 - ix0, th = iy1 - iy0;
    if (tw <= 0 || th <= 0) return;

    double cx[4] = {(double)ix0, (double)ix1, (double)ix0, (double)ix1};
    double cy[4] = {(double)iy0, (double)iy0, (double)iy1, (double)iy1};
    double pminx = 1e300, pminy = 1e300, pmaxx = -1e300, pmaxy = -1e300;
    for (int i = 0; i < 4; i++) {
        double px, py;
        bp_mat_apply(inv_pat, cx[i], cy[i], &px, &py);
        if (px < pminx) pminx = px;
        if (px > pmaxx) pmaxx = px;
        if (py < pminy) pminy = py;
        if (py > pmaxy) pmaxy = py;
    }

    double fkx0 = floor((pminx - bbox[2]) / xstep);
    double fkx1 = ceil((pmaxx - bbox[0]) / xstep);
    double fky0 = floor((pminy - bbox[3]) / ystep);
    double fky1 = ceil((pmaxy - bbox[1]) / ystep);

    if (!isfinite(fkx0) || !isfinite(fkx1) || !isfinite(fky0) || !isfinite(fky1)) return;
    if (fkx1 - fkx0 > 2000.0 || fky1 - fky0 > 2000.0) return;
    int kx0 = (int)fkx0, kx1 = (int)fkx1;
    int ky0 = (int)fky0, ky1 = (int)fky1;
    int64_t ncells = (int64_t)(kx1 - kx0 + 1) * (int64_t)(ky1 - ky0 + 1);
    if (ncells <= 0 || ncells > 65536) return;

    size_t stm_len = 0;
    uint8_t *stm_data = bp_decode_stream(doc, arena, pat_stm, &stm_len);
    if (!stm_data || stm_len == 0) { free(stm_data); return; }

    bp_val *pat_res = bp_dict_get_resolved(doc, arena, dict, "Resources");
    if (!pat_res) pat_res = (bp_val *)parent_res;

    size_t tnpx = (size_t)tw * (size_t)th;
    uint8_t *trgba = (uint8_t *)calloc(tnpx * 4u, 1u);
    if (!trgba) { free(stm_data); return; }
    bp_surface ts = {tw, th, NULL, false, trgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};

    bp_gstate seed;
    bp_gstate_init_default(&seed, bp_mat_identity());
    if (paint_type == 2 && pat_rgb) {
        seed.lock_color = true;
        seed.fill_rgb[0] = seed.stroke_rgb[0] = pat_rgb[0];
        seed.fill_rgb[1] = seed.stroke_rgb[1] = pat_rgb[1];
        seed.fill_rgb[2] = seed.stroke_rgb[2] = pat_rgb[2];
    }

    bool need_bbox_clip = true;
    uint8_t *cell_clip = need_bbox_clip ? (uint8_t *)malloc(tnpx) : NULL;
    bp_path clip_p;
    bp_path_init(&clip_p);

    tl_pat_objs[tl_pat_sp++] = pat_obj_num;
    for (int ky = ky0; ky <= ky1; ky++) {
        for (int kx = kx0; kx <= kx1; kx++) {
            double tx = (double)kx * xstep;
            double ty = (double)ky * ystep;
            bp_mat ctm = pat_ctm;
            ctm.e += pat_ctm.a * tx + pat_ctm.c * ty - (double)ix0;
            ctm.f += pat_ctm.b * tx + pat_ctm.d * ty - (double)iy0;
            seed.ctm = ctm;
            seed.clip_mask = NULL;
            seed.clip_has_bbox = false;
            if (cell_clip) {
                memset(cell_clip, 255, tnpx);
                bp_path_reset(&clip_p);
                bp_path_rect(&clip_p, bbox[0], bbox[1], bbox[2] - bbox[0], bbox[3] - bbox[1]);
                bp_rast_clip_path_mt(&clip_p, ctm, false, cell_clip, tw, th, 1);
                seed.clip_mask = cell_clip;
            }
            bp_exec_content_stream_impl(doc, arena, NULL, stm_data, stm_len,
                                        pat_res, ctm, &ts, 1, depth + 1,
                                        (paint_type == 2 || cell_clip) ? &seed : NULL, NULL, NULL);
        }
    }
    tl_pat_sp--;
    bp_path_free(&clip_p);
    free(cell_clip);
    free(stm_data);

    if (ts.sbatch) bp_surface_flush_sbatch(&ts, 1);
    if (ts.rgba16) bp_surface_flush_rgba16(&ts);
    bp_surface_ensure_bg(surf);

    float *smask_lum = smask_dict
        ? bp_render_smask_lum(doc, arena, fc, smask_dict, parent_res, smask_ctm,
                              NULL, surf->w, surf->h, num_threads, depth)
        : NULL;

    const float inv255 = 1.0f / 255.0f;
    for (int y = 0; y < th; y++) {
        int dy = iy0 + y;
        for (int x = 0; x < tw; x++) {
            int dx = ix0 + x;
            size_t si = ((size_t)y * (size_t)tw + (size_t)x) * 4u;
            uint8_t sa8 = trgba[si + 3u];
            if (sa8 == 0) continue;
            size_t di = (size_t)dy * (size_t)surf->w + (size_t)dx;
            float a = (float)sa8 * inv255 * alpha;
            if (eff_clip) {
                uint8_t cm = eff_clip[di];
                if (cm == 0) continue;
                a *= (float)cm * inv255;
            }
            if (smask_lum) a *= smask_lum[di];
            if (a <= 1e-7f) continue;
            float sr = (float)trgba[si + 0u] * inv255;
            float sg = (float)trgba[si + 1u] * inv255;
            float sb = (float)trgba[si + 2u] * inv255;
            bp_composite_pixel(surf, di, sr, sg, sb, a, bm);
        }
    }

    free(smask_lum);
    free(trgba);
}

static void bp_paint_fill(bp_doc *doc, bp_arena *arena, bp_res_cache *rc, bp_func_cache *fc,
                          const bp_val *resources, const bp_gstate *gs, const bp_path *path,
                          bool even_odd, bp_mat base_ctm, bp_surface *surf, int num_threads, int depth) {
    if (path->pt_len <= 0) return;
    bp_surface_ensure_bg(surf);

    if (gs->fill_cs == BP_CS_PATTERN && gs->fill_pat_name[0]) {
        bp_val *pat_val = bp_res_lookup(rc, doc, arena, resources, "Pattern", gs->fill_pat_name);
        if (!pat_val) return;
        double rx0, ry0, rx1, ry1;
        bool is_rect = bp_path_is_axis_rect_dev(path, gs->ctm, &rx0, &ry0, &rx1, &ry1);
        if (!is_rect) {
            bp_path_bbox_dev(path, gs->ctm, &rx0, &ry0, &rx1, &ry1);
        }
        if (rx0 < 0.0) rx0 = 0.0;
        if (ry0 < 0.0) ry0 = 0.0;
        if (rx1 > surf->w) rx1 = (double)surf->w;
        if (ry1 > surf->h) ry1 = (double)surf->h;
        if (rx0 >= rx1 || ry0 >= ry1) return;

        uint8_t *pat_clip = NULL;
        const uint8_t *eff_clip = gs->clip_mask;
        if (!is_rect || pat_val->type != BP_VAL_STREAM) {
            size_t npx = (size_t)surf->w * (size_t)surf->h;
            pat_clip = (uint8_t *)malloc(npx);
            if (!pat_clip) return;
            if (gs->clip_mask) memcpy(pat_clip, gs->clip_mask, npx);
            else memset(pat_clip, 255, npx);
            bp_rast_clip_path_mt(path, gs->ctm, even_odd, pat_clip, surf->w, surf->h, num_threads);
            eff_clip = pat_clip;
        }

        if (surf->rgba16 || surf->sbatch) bp_surface_flush_rgba16(surf);
        if (pat_val->type == BP_VAL_STREAM) {
            int trc = -1;
            if (!gs->smask_dict) {
                trc = bp_render_tiling_pattern_fill(doc, arena, pat_val, base_ctm, gs->ctm,
                                                    rx0, ry0, rx1, ry1, eff_clip,
                                                    gs->fill_alpha, gs->bm, surf, num_threads);
            }
            if (trc != 0) {
                bp_render_tiling_pattern_general(doc, arena, fc, pat_val, resources, base_ctm,
                                                 rx0, ry0, rx1, ry1, eff_clip, gs->smask_dict,
                                                 gs->smask_ctm, gs->fill_rgb, gs->fill_alpha,
                                                 gs->bm, surf, num_threads, depth);
            }
        } else if (pat_val->type == BP_VAL_DICT) {
            int ptype = (int)bp_val_int(bp_dict_get_resolved(doc, arena, pat_val, "PatternType"), 0);
            if (ptype == 2) {
                bp_val *sh_val = bp_dict_get_resolved(doc, arena, pat_val, "Shading");
                bp_mat pmat = bp_mat_identity();
                bp_val *mval = bp_dict_get_resolved(doc, arena, pat_val, "Matrix");
                if (mval) bp_read_matrix(doc, arena, mval, &pmat);
                bp_mat sh_ctm = bp_mat_mul(pmat, base_ctm);
                float bg_rgb[3];
                if (bp_shading_background_rgb(doc, arena, sh_val, bg_rgb)) {
                    /* /Background is the backdrop of a shading pattern: paint it
                       over the whole filled path first, so parts outside the
                       shading's extended coverage show it.  Not for sh. */
                    if (gs->smask_dict || gs->fill_alpha < 0.9999f || gs->bm != BP_BM_NORMAL) {
                        /* Translucent, blended or soft-masked fill: build backdrop
                           and shading in one layer so the pattern is composited once. */
                        size_t npx = (size_t)surf->w * (size_t)surf->h;
                        uint8_t *bg8 = (uint8_t *)calloc(npx * 4u, 1u);
                        if (bg8) {
                            /* bg8 already receives the painted /Background, so the
                               surface has no deferred background of its own. */
                            bp_surface ts = {surf->w, surf->h, NULL, false, bg8, NULL, 0, false, NULL, 1, 0u, 0, false, false};
                            bp_rast_fill_path(path, gs->ctm, even_odd, bg_rgb[0], bg_rgb[1], bg_rgb[2],
                                              1.0f, BP_BM_NORMAL, gs->clip_mask, &ts, num_threads);
                            bp_render_shading(doc, arena, fc, sh_val, resources, sh_ctm, gs->smask_ctm,
                                              NULL, eff_clip, 1.0f, BP_BM_NORMAL, &ts, num_threads, depth);
                            float *lum = gs->smask_dict
                                ? bp_render_smask_lum(doc, arena, fc, gs->smask_dict, resources,
                                                      gs->smask_ctm, NULL, surf->w, surf->h, num_threads, depth)
                                : NULL;
                            bp_composite_surface(surf, &ts, lum, gs->fill_alpha, gs->bm, num_threads);
                            free(lum);
                            free(bg8);
                            free(pat_clip);
                            return;
                        }
                    }
                    bp_rast_fill_path(path, gs->ctm, even_odd, bg_rgb[0], bg_rgb[1], bg_rgb[2],
                                      gs->fill_alpha, gs->bm, gs->clip_mask, surf, num_threads);
                }
                bp_render_shading(doc, arena, fc, sh_val, resources, sh_ctm, gs->smask_ctm,
                                  gs->smask_dict, eff_clip, gs->fill_alpha, gs->bm, surf, num_threads, depth);
            }
        }
        free(pat_clip);
        return;
    }

    if (gs->clip_has_bbox) {
        if (gs->clip_x0 >= gs->clip_x1 || gs->clip_y0 >= gs->clip_y1) return;
        if (!gs->smask_dict && path->pt_len > 0 && path->pt_len <= 256) {
            double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
            for (int i = 0; i < path->pt_len; i++) {
                double dx, dy;
                bp_mat_apply(gs->ctm, path->pts[i].x, path->pts[i].y, &dx, &dy);
                if (dx < minx) minx = dx;
                if (dx > maxx) maxx = dx;
                if (dy < miny) miny = dy;
                if (dy > maxy) maxy = dy;
            }
            if (maxx < (double)gs->clip_x0 || minx > (double)gs->clip_x1 ||
                maxy < (double)gs->clip_y0 || miny > (double)gs->clip_y1) {
                return;
            }
        }
    }
    if (gs->smask_dict != NULL) {
        int bx0 = 0, by0 = 0, bx1 = surf->w, by1 = surf->h;
        if (!gs->clip_mask && path->pt_len > 0) {
            double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
            for (int i = 0; i < path->pt_len; i++) {
                double dx, dy;
                bp_mat_apply(gs->ctm, path->pts[i].x, path->pts[i].y, &dx, &dy);
                if (dx < minx) minx = dx;
                if (dx > maxx) maxx = dx;
                if (dy < miny) miny = dy;
                if (dy > maxy) maxy = dy;
            }
            bx0 = (int)floor(minx) - 1; if (bx0 < 0) bx0 = 0;
            by0 = (int)floor(miny) - 1; if (by0 < 0) by0 = 0;
            bx1 = (int)ceil(maxx) + 1;  if (bx1 > surf->w) bx1 = surf->w;
            by1 = (int)ceil(maxy) + 1;  if (by1 > surf->h) by1 = surf->h;
            if (bx0 >= bx1 || by0 >= by1) return;
        }
        int tw = bx1 - bx0, th = by1 - by0;
        size_t npx = (size_t)tw * (size_t)th;
        bp_scratch_buf sbuf;
        uint8_t *srgba = bp_scratch_calloc(npx * 4u, &sbuf);
        if (!srgba) return;
        bp_surface ts = {tw, th, NULL, false, srgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
        bp_mat sub_ctm = gs->ctm;
        sub_ctm.e -= (double)bx0;
        sub_ctm.f -= (double)by0;
        bp_rast_fill_path(path, sub_ctm, even_odd,
                          gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2], 1.0f,
                          BP_BM_NORMAL, gs->clip_mask, &ts, num_threads);
        const float *lum = bp_get_smask_lum_cached(doc, arena, fc, gs->smask_dict, resources,
                                                   gs->smask_ctm, surf->w, surf->h, num_threads, depth);
        bp_composite_surface_offset(surf, &ts, bx0, by0, lum, gs->fill_alpha, gs->bm, num_threads);
        bp_scratch_free(&sbuf);
    } else if (gs->clip_has_bbox) {
        bp_rast_fill_path_clipped(path, gs->ctm, even_odd,
                                  gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2], gs->fill_alpha,
                                  gs->bm, gs->clip_mask, gs->clip_y0, gs->clip_y1, surf, num_threads);
    } else {
        bp_rast_fill_path(path, gs->ctm, even_odd,
                          gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2], gs->fill_alpha,
                          gs->bm, gs->clip_mask, surf, num_threads);
    }
}

static void bp_paint_stroke(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                            const bp_val *resources, const bp_gstate *gs, const bp_path *path,
                            bp_surface *surf, int num_threads, int depth) {
    if (path->pt_len <= 0) return;
    if (gs->clip_has_bbox) {
        if (gs->clip_x0 >= gs->clip_x1 || gs->clip_y0 >= gs->clip_y1) return;
        if (!gs->smask_dict && path->pt_len <= 256) {
            double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
            for (int i = 0; i < path->pt_len; i++) {
                double dx, dy;
                bp_mat_apply(gs->ctm, path->pts[i].x, path->pts[i].y, &dx, &dy);
                if (dx < minx) minx = dx;
                if (dx > maxx) maxx = dx;
                if (dy < miny) miny = dy;
                if (dy > maxy) maxy = dy;
            }
            double sc = bp_mat_scale(gs->ctm);
            double pad = 0.5 * gs->line_width * sc * (gs->line_join == 0 ? fmax(gs->miter_limit, 1.0) : 1.5) + 2.0;
            if (maxx + pad < (double)gs->clip_x0 || minx - pad > (double)gs->clip_x1 ||
                maxy + pad < (double)gs->clip_y0 || miny - pad > (double)gs->clip_y1) {
                return;
            }
        }
    }
    bp_surface_ensure_bg(surf);
    if (gs->stroke_cs == BP_CS_PATTERN && gs->stroke_pat_name[0]) {
        bp_val *pat_dict = bp_dict_get_resolved(doc, arena, resources, "Pattern");
        bp_val *pat_val = (pat_dict && pat_dict->type == BP_VAL_DICT)
                          ? bp_dict_get_resolved(doc, arena, pat_dict, gs->stroke_pat_name)
                          : NULL;
        if (!pat_val) return;
        size_t npx = (size_t)surf->w * (size_t)surf->h;
        uint8_t *mrgba = (uint8_t *)calloc(npx * 4u, 1u);
        uint8_t *sclip = (uint8_t *)malloc(npx);
        if (!mrgba || !sclip) { free(mrgba); free(sclip); return; }
        bp_surface msurf = {surf->w, surf->h, NULL, false, mrgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
        bp_rast_stroke_path(path, gs->ctm,
                            gs->line_width, gs->line_cap, gs->line_join, gs->miter_limit,
                            gs->dash_arr, gs->dash_len, gs->dash_phase,
                            1.0f, 1.0f, 1.0f, 1.0f, BP_BM_NORMAL, gs->clip_mask, &msurf, num_threads);
        if (msurf.sbatch) bp_surface_flush_sbatch(&msurf, num_threads);
        if (msurf.rgba16) bp_surface_flush_rgba16(&msurf);
        for (size_t i = 0; i < npx; i++) sclip[i] = mrgba[i * 4u + 3u];
        free(mrgba);

        if (surf->rgba16 || surf->sbatch) bp_surface_flush_rgba16(surf);
        if (pat_val->type == BP_VAL_STREAM) {
            int trc = -1;
            if (!gs->smask_dict) {
                trc = bp_render_tiling_pattern_fill(doc, arena, pat_val, gs->base_ctm, gs->ctm,
                                                    0.0, 0.0, (double)surf->w, (double)surf->h, sclip,
                                                    gs->stroke_alpha, gs->bm, surf, num_threads);
            }
            if (trc != 0) {
                bp_render_tiling_pattern_general(doc, arena, fc, pat_val, resources, gs->base_ctm,
                                                 0.0, 0.0, (double)surf->w, (double)surf->h, sclip,
                                                 gs->smask_dict, gs->smask_ctm, gs->stroke_rgb,
                                                 gs->stroke_alpha, gs->bm, surf, num_threads, depth);
            }
        } else if (pat_val->type == BP_VAL_DICT) {
            int ptype = (int)bp_val_int(bp_dict_get_resolved(doc, arena, pat_val, "PatternType"), 0);
            if (ptype == 2) {
                bp_val *sh_val = bp_dict_get_resolved(doc, arena, pat_val, "Shading");
                bp_mat pmat = bp_mat_identity();
                bp_val *mval = bp_dict_get_resolved(doc, arena, pat_val, "Matrix");
                if (mval) bp_read_matrix(doc, arena, mval, &pmat);
                bp_mat sh_ctm = bp_mat_mul(pmat, gs->base_ctm);
                bp_render_shading(doc, arena, fc, sh_val, resources, sh_ctm, gs->smask_ctm,
                                  gs->smask_dict, sclip, gs->stroke_alpha, gs->bm, surf, num_threads, depth);
            }
        }
        free(sclip);
        return;
    }
    if (gs->smask_dict != NULL) {
        int bx0 = 0, by0 = 0, bx1 = surf->w, by1 = surf->h;
        if (!gs->clip_mask && path->pt_len > 0) {
            double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
            for (int i = 0; i < path->pt_len; i++) {
                double dx, dy;
                bp_mat_apply(gs->ctm, path->pts[i].x, path->pts[i].y, &dx, &dy);
                if (dx < minx) minx = dx;
                if (dx > maxx) maxx = dx;
                if (dy < miny) miny = dy;
                if (dy > maxy) maxy = dy;
            }
            double sc = bp_mat_scale(gs->ctm);
            double pad = 0.5 * gs->line_width * sc * (gs->line_join == 0 ? fmax(gs->miter_limit, 1.0) : 1.5) + 2.0;
            bx0 = (int)floor(minx - pad); if (bx0 < 0) bx0 = 0;
            by0 = (int)floor(miny - pad); if (by0 < 0) by0 = 0;
            bx1 = (int)ceil(maxx + pad);  if (bx1 > surf->w) bx1 = surf->w;
            by1 = (int)ceil(maxy + pad);  if (by1 > surf->h) by1 = surf->h;
            if (bx0 >= bx1 || by0 >= by1) return;
        }
        int tw = bx1 - bx0, th = by1 - by0;
        size_t npx = (size_t)tw * (size_t)th;
        bp_scratch_buf sbuf;
        uint8_t *srgba = bp_scratch_calloc(npx * 4u, &sbuf);
        if (!srgba) return;
        bp_surface ts = {tw, th, NULL, false, srgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
        bp_mat sub_ctm = gs->ctm;
        sub_ctm.e -= (double)bx0;
        sub_ctm.f -= (double)by0;
        bp_rast_stroke_path(path, sub_ctm,
                            gs->line_width, gs->line_cap, gs->line_join, gs->miter_limit,
                            gs->dash_arr, gs->dash_len, gs->dash_phase,
                            gs->stroke_rgb[0], gs->stroke_rgb[1], gs->stroke_rgb[2], 1.0f,
                            BP_BM_NORMAL, gs->clip_mask, &ts, num_threads);
        const float *lum = bp_get_smask_lum_cached(doc, arena, fc, gs->smask_dict, resources,
                                                   gs->smask_ctm, surf->w, surf->h, num_threads, depth);
        bp_composite_surface_offset(surf, &ts, bx0, by0, lum, gs->stroke_alpha, gs->bm, num_threads);
        bp_scratch_free(&sbuf);
    } else {
        bp_rast_stroke_path(path, gs->ctm,
                            gs->line_width, gs->line_cap, gs->line_join, gs->miter_limit,
                            gs->dash_arr, gs->dash_len, gs->dash_phase,
                            gs->stroke_rgb[0], gs->stroke_rgb[1], gs->stroke_rgb[2], gs->stroke_alpha,
                            gs->bm, gs->clip_mask, surf, num_threads);
    }
}

static void bp_apply_pending_clip(bp_surface *surf, bp_gstate *gs, const bp_path *path, int pending_clip, int w, int h, int num_threads) {
    if (pending_clip == 0 || path->pt_len <= 0) return;
    /* The clip mask is edited in place; settle queued zero-length strokes that
     * kept a reference to the previous mask first. */
    if (surf && surf->sbatch) bp_surface_flush_sbatch(surf, surf->sbatch_threads);
    /* Update tight device-space clip bounding box (monotonically shrinking). */
    double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
    for (int i = 0; i < path->pt_len; i++) {
        double dx, dy;
        bp_mat_apply(gs->ctm, path->pts[i].x, path->pts[i].y, &dx, &dy);
        if (dx < minx) minx = dx;
        if (dx > maxx) maxx = dx;
        if (dy < miny) miny = dy;
        if (dy > maxy) maxy = dy;
    }
    int px0 = (int)floor(minx) - 1; if (px0 < 0) px0 = 0;
    int py0 = (int)floor(miny) - 1; if (py0 < 0) py0 = 0;
    int px1 = (int)ceil(maxx) + 1;  if (px1 > w) px1 = w;
    int py1 = (int)ceil(maxy) + 1;  if (py1 > h) py1 = h;
    if (gs->clip_has_bbox) {
        if (px0 > gs->clip_x0) gs->clip_x0 = px0;
        if (py0 > gs->clip_y0) gs->clip_y0 = py0;
        if (px1 < gs->clip_x1) gs->clip_x1 = px1;
        if (py1 < gs->clip_y1) gs->clip_y1 = py1;
    } else {
        gs->clip_has_bbox = true;
        gs->clip_x0 = px0; gs->clip_y0 = py0;
        gs->clip_x1 = px1; gs->clip_y1 = py1;
    }
    if (bp_gstate_ensure_clip_owned(gs, w, h)) {
        if (gs->clip_x0 >= gs->clip_x1 || gs->clip_y0 >= gs->clip_y1) {
            memset(gs->clip_mask, 0, (size_t)w * (size_t)h);
        } else {
            bp_rast_clip_path_mt(path, gs->ctm, pending_clip == 2, gs->clip_mask, w, h, num_threads);
        }
    }
}

/* ==================== Text Rendering Mode Clipping (modes 4-7) ==================== */

/* Appends src transformed by m to dst, preserving subpath closure and winding. */
static void bp_text_clip_append(bp_path *dst, const bp_path *src, bp_mat m) {
    if (!dst || !src || src->sub_len <= 0) return;
    for (int si = 0; si < src->sub_len; si++) {
        const bp_subpath *sub = &src->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt <= 0) continue;
        const bp_pt *pts = &src->pts[sub->start];
        double x, y;
        bp_mat_apply(m, pts[0].x, pts[0].y, &x, &y);
        bp_path_move(dst, x, y);
        for (int i = 1; i < cnt; i++) {
            bp_mat_apply(m, pts[i].x, pts[i].y, &x, &y);
            bp_path_line(dst, x, y);
        }
        if (BP_SUB_CLOSED(sub)) bp_path_close(dst);
    }
}

/* Drops the accumulator of this graphics state: freed when owned, otherwise it
 * is the parent's path shared through q and is only unlinked. */
static void bp_text_clip_reset(bp_gstate *gs) {
    if (!gs) return;
    if (gs->text_clip_owned && gs->text_clip) {
        bp_path_free(gs->text_clip);
        free(gs->text_clip);
    }
    gs->text_clip = NULL;
    gs->text_clip_owned = false;
}

/* Returns an accumulator this graphics state may append to. A path shared with
 * the parent through q is copied first so Q restores the parent's accumulation. */
static bp_path *bp_text_clip_writable(bp_gstate *gs) {
    if (gs->text_clip_owned && gs->text_clip) return gs->text_clip;
    bp_path *np = (bp_path *)calloc(1, sizeof(*np));
    if (!np) return NULL;
    bp_path_init(np);
    if (gs->text_clip) {
        bp_mat id = bp_mat_identity();
        bp_text_clip_append(np, gs->text_clip, id);
    }
    gs->text_clip = np;
    gs->text_clip_owned = true;
    return np;
}

/* Adds the user-space glyph outlines of one text-showing operation to the
 * current text object's clip (device space, so later text matrices and CTMs mix
 * correctly). Nothing is clipped until ET. */
static void bp_text_clip_add(bp_gstate *gs, const bp_path *user_path) {
    if (!gs || !user_path || user_path->sub_len <= 0) return;
    bp_path *dst = bp_text_clip_writable(gs);
    if (!dst) return;
    bp_text_clip_append(dst, user_path, gs->ctm);
}

/* ET: intersects the accumulated glyph outlines with the existing clip mask,
 * then clears the accumulator. All glyphs of the text object count as one path
 * (nonzero winding), so they combine as a union. */
static void bp_text_clip_end(bp_surface *surf, bp_gstate *gs, int w, int h) {
    if (surf && surf->sbatch) bp_surface_flush_sbatch(surf, surf->sbatch_threads);
    if (!gs || !gs->text_clip) return;
    if (gs->text_clip->sub_len > 0 && w > 0 && h > 0 &&
        bp_gstate_ensure_clip_owned(gs, w, h)) {
        bp_mat id = bp_mat_identity();
        bp_rast_clip_path(gs->text_clip, id, false, gs->clip_mask, w, h);
    }
    bp_text_clip_reset(gs);
}

static inline bool bp_next_op_is_ET(const uint8_t *p, const uint8_t *end) {
    while (p < end && (bp_cc[*p] & BP_CC_WS)) p++;
    return (p + 2 <= end && p[0] == 'E' && p[1] == 'T' &&
            (p + 2 == end || (bp_cc[p[2]] & BP_CC_STOP)));
}

static inline bool bp_text_is_subpixel(const bp_gstate *gs) {
    /* Type 3 CharProcs can paint anywhere regardless of nominal font size. */
    if (gs->type3_font) return false;
    if (gs->font_size <= 0.0) return true;
    /* Device-space vector spanning the glyph body: text-space +y (the glyph
     * height) for horizontal writing, text-space +x (the column width) for
     * vertical writing, where the pen advances along y instead. */
    double c, d;
    if (bp_font_vertical(gs->pdf_font)) {
        c = gs->tm.a * gs->ctm.a + gs->tm.b * gs->ctm.c;
        d = gs->tm.a * gs->ctm.b + gs->tm.b * gs->ctm.d;
    } else {
        c = gs->tm.c * gs->ctm.a + gs->tm.d * gs->ctm.c;
        d = gs->tm.c * gs->ctm.b + gs->tm.d * gs->ctm.d;
    }
    return (c * c + d * d) * (gs->font_size * gs->font_size) < 0.25;
}

static inline bool bp_text_skip_tiny(const bp_gstate *gs) {
    /* The subpixel early-outs only hold for plain fill (0) and invisible (3)
     * text. Stroked glyphs still paint with the line width however small the
     * font is, and modes 4-7 must keep building the text clip path. Invalid
     * modes are treated as fill, like the painting code does. */
    int m = gs->render_mode;
    return (m <= 0 || m == 3 || m > 7) && bp_text_is_subpixel(gs);
}

static void bp_show_type3(bp_doc *doc, bp_arena *arena, const bp_val *fallback_resources,
                          bp_gstate *gs, const uint8_t *bytes, size_t len,
                          bp_surface *surf, int num_threads, int depth);
static int bp_exec_content_stream_glyph(bp_doc *doc, bp_arena *arena,
                                        const uint8_t *stream_data, size_t stream_len,
                                        const bp_val *resources, const bp_gstate *seed_gs,
                                        bp_surface *surf, int num_threads, int depth,
                                        bp_t3_metrics *metrics);

/* TJ array number: subtract num/1000 * Tfs from the current pen coordinate
 * along the writing direction (ISO 32000-1, 9.4.3). Horizontal writing moves
 * x and scales the move by Tz; vertical writing moves y by the same amount
 * without Tz, since Tz only scales the glyph's horizontal coordinate. */
static inline void bp_tj_adjust(bp_gstate *gs, double num) {
    double d = -(num / 1000.0) * gs->font_size;
    bp_mat m_adv = bp_font_vertical(gs->pdf_font)
        ? (bp_mat){1.0, 0.0, 0.0, 1.0, 0.0, d}
        : (bp_mat){1.0, 0.0, 0.0, 1.0, d * (gs->h_scale / 100.0), 0.0};
    gs->tm = bp_mat_mul(m_adv, gs->tm);
}

static void bp_draw_text_bytes(bp_doc *doc, bp_arena *arena, bp_res_cache *rc, bp_func_cache *fc,
                               const bp_val *resources, bp_mat base_ctm,
                               int num_threads, int depth,
                               bp_gstate *gs, const uint8_t *bytes, size_t len,
                               bp_surface *surf, const uint8_t *p_after, const uint8_t *end_buf) {
    if (!bytes || len == 0) return;
    bp_surface_ensure_bg(surf);
    int mode = gs->render_mode;
    if (mode < 0 || mode > 7) mode = 0; /* out-of-range Tr behaves as fill */
    bool plain_mode = (mode == 0 || mode == 3);
    /* Fill colour in /Pattern space: mode 0 must paint glyph outlines through
     * bp_paint_fill so the tiling/shading pattern fills them; the solid-colour
     * fast paths below only know gs->fill_rgb. */
    bool pattern_fill = (mode == 0 && gs->fill_cs == BP_CS_PATTERN && gs->fill_pat_name[0]);
    /* The subpixel skip is only safe for plain fill / invisible text. */
    if (p_after && plain_mode && !pattern_fill && bp_text_skip_tiny(gs) && bp_next_op_is_ET(p_after, end_buf)) {
        return;
    }
    if (gs->type3_font) {
        /* Native Type 3 path: no font cache / face lookup, and no font-size-based
         * subpixel or offscreen culling (see bp_show_type3). */
        bp_show_type3(doc, arena, resources, gs, bytes, len, surf, num_threads, depth);
        return;
    }
    if (!doc->fonts) {
        pthread_mutex_lock(&doc->cache_mu);
        if (!doc->fonts) doc->fonts = bp_font_cache_create(NULL);
        pthread_mutex_unlock(&doc->cache_mu);
        if (!doc->fonts) return;
    }
    /* Vertical writing mode (WMode 1 CMap): the pen advances along text-space
     * y by the negative w1y displacement instead of along x. Tz and Ts sit
     * between the glyph coordinates and Tm; text_to_user is [Th 0; 0 1; 0 Ts]
     * followed by Tm without the CTM, text_to_dev adds the CTM. bp_font_run()
     * returns the run's displacement along the writing direction and already
     * includes Tc/Tw. */
    const bool vertical = bp_font_vertical(gs->pdf_font);
    bp_mat text_to_user;
    if (gs->h_scale == 100.0 && gs->text_rise == 0.0) {
        text_to_user = gs->tm;
    } else {
        bp_mat trm_local = {
            gs->h_scale / 100.0, 0.0,
            0.0, 1.0,
            0.0, gs->text_rise
        };
        text_to_user = bp_mat_mul(trm_local, gs->tm);
    }
    bp_mat text_to_dev = bp_mat_mul(text_to_user, gs->ctm);

    /* Fast device-bbox offscreen culling for standalone CAD/blueprint text
     * labels. The box is laid out along +x, so it only fits horizontal runs;
     * vertical runs take the unculled path. Only plain fill is culled: a stroked
     * glyph can reach the page from outside its nominal box through the line
     * width. */
    if (plain_mode && !pattern_fill && !vertical && p_after && bp_next_op_is_ET(p_after, end_buf)) {
        double fs = fabs(gs->font_size);
        if (fs > 0.0 && fs < 1e6) {
            double uw = (double)len * (fs * 1.25 + fabs(gs->char_space) + fabs(gs->word_space)) + fs;
            double uy0 = -0.5 * fs;
            double uy1 = 1.4 * fs;
            double cx[4], cy[4];
            bp_mat_apply(text_to_dev, -0.5 * fs, uy0, &cx[0], &cy[0]);
            bp_mat_apply(text_to_dev, uw,        uy0, &cx[1], &cy[1]);
            bp_mat_apply(text_to_dev, -0.5 * fs, uy1, &cx[2], &cy[2]);
            bp_mat_apply(text_to_dev, uw,        uy1, &cx[3], &cy[3]);
            double minx = fmin(fmin(cx[0], cx[1]), fmin(cx[2], cx[3]));
            double maxx = fmax(fmax(cx[0], cx[1]), fmax(cx[2], cx[3]));
            double miny = fmin(fmin(cy[0], cy[1]), fmin(cy[2], cy[3]));
            double maxy = fmax(fmax(cy[0], cy[1]), fmax(cy[2], cy[3]));
            if (maxx < -4.0 || minx > (double)surf->w + 4.0 ||
                maxy < -4.0 || miny > (double)surf->h + 4.0) {
                return;
            }
        }
    }

    if (!plain_mode || pattern_fill) {
        /* Text rendering modes 1, 2 (stroke; fill then stroke) and 4, 5, 6, 7
         * (also add the glyphs to the text object's clip), and mode 0 with a
         * /Pattern fill colour: embedded glyph outlines become ordinary
         * user-space paths, painted with the current fill / stroke state
         * (alpha, blend, soft mask, pattern, clip mask). */
        bool do_fill = pattern_fill || (mode == 2 || mode == 4 || mode == 6);
        bool do_stroke = (mode == 1 || mode == 2 || mode == 5 || mode == 6);
        bool do_clip = (mode >= 4);
        bp_path gpath;
        bp_path_init(&gpath);
        double adv = 0.0;
        bool have_outline = false;
        if (!gs->pdf_font && gs->font_name[0]) {
            bp_val *fdict = bp_res_lookup(rc, doc, arena, resources, "Font", gs->font_name);
            if (fdict && fdict->type == BP_VAL_DICT) {
                gs->pdf_font = bp_pdf_font_get_outline(doc, arena, fdict);
            }
        }
        if (gs->pdf_font) {
            bp_font_paint paint;
            memset(&paint, 0, sizeof(paint));
            paint.cache = doc->fonts;
            paint.base = gs->base_font;
            paint.matrix = text_to_dev;
            paint.blend = gs->bm;
            paint.clip = gs->clip_mask;
            paint.surface = surf;
            paint.outline = &gpath;
            paint.text_to_user = text_to_user;
            paint.ctm = gs->ctm;
            bp_font_run(gs->pdf_font, bytes, len, gs->font_size, gs->char_space, gs->word_space,
                        &paint, NULL, 0, &adv);
            have_outline = paint.outline_ok;
        }
        if (have_outline) {
            if (do_clip) bp_text_clip_add(gs, &gpath);
            if (do_fill) {
                bp_paint_fill(doc, arena, rc, fc, resources, gs, &gpath, false, base_ctm,
                              surf, num_threads, depth);
            }
            if (do_stroke) {
                bp_paint_stroke(doc, arena, fc, resources, gs, &gpath, surf, num_threads, depth);
            }
            bp_mat m_adv = vertical ? (bp_mat){1.0, 0.0, 0.0, 1.0, 0.0, adv}
                                    : (bp_mat){1.0, 0.0, 0.0, 1.0, adv * (gs->h_scale / 100.0), 0.0};
            gs->tm = bp_mat_mul(m_adv, gs->tm);
            bp_path_free(&gpath);
            return;
        }
        bp_path_free(&gpath);
        /* Collection-font fallback (or an unresolved embedded glyph): keep the
         * historical solid-colour painting below. Mode 7 paints nothing, like
         * mode 3, and no clip is accumulated for these glyphs. */
        if (mode == 7) mode = 3;
    }

    double adv = 0.0;
    if (gs->pdf_font) {
        bool stroke = mode == 1 || mode == 5;
        bp_font_paint paint = {doc->fonts, gs->base_font, text_to_dev,
            stroke ? gs->stroke_rgb : gs->fill_rgb,
            mode == 3 ? 0 : (stroke ? gs->stroke_alpha : gs->fill_alpha),
            gs->bm, gs->clip_mask, surf, NULL, {0,0,0,0,0,0}, {0,0,0,0,0,0}, false};
        bp_font_run(gs->pdf_font, bytes, len, gs->font_size, gs->char_space, gs->word_space,
                    &paint, NULL, 0, &adv);
        /* Horizontal: x displacement scaled by Tz. Vertical: y displacement
         * by w1y + Tc + Tw, not touched by Tz. */
        bp_mat m_adv = vertical ? (bp_mat){1.0, 0.0, 0.0, 1.0, 0.0, adv}
                                : (bp_mat){1.0, 0.0, 0.0, 1.0, adv * gs->h_scale / 100, 0.0};
        gs->tm = bp_mat_mul(m_adv, gs->tm);
        return;
    }

    if (mode == 3) {
        bp_rast_draw_text(doc->fonts, gs->base_font, bytes, len,
                          text_to_dev, gs->font_size,
                          0.0f, 0.0f, 0.0f, 0.0f, gs->bm,
                          gs->clip_mask, surf, &adv, true);
    } else if (mode == 1 || mode == 5) {
        bp_rast_draw_text(doc->fonts, gs->base_font, bytes, len,
                          text_to_dev, gs->font_size,
                          gs->stroke_rgb[0], gs->stroke_rgb[1], gs->stroke_rgb[2], gs->stroke_alpha,
                          gs->bm, gs->clip_mask, surf, &adv, true);
    } else {
        bp_rast_draw_text(doc->fonts, gs->base_font, bytes, len,
                          text_to_dev, gs->font_size,
                          gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2], gs->fill_alpha,
                          gs->bm, gs->clip_mask, surf, &adv, true);
    }

    double extra = (gs->char_space * (double)len) * (gs->h_scale / 100.0);
    if (gs->word_space != 0.0) {
        for (size_t i = 0; i < len; i++) {
            if (bytes[i] == ' ') extra += gs->word_space * (gs->h_scale / 100.0);
        }
    }
    double total_adv = adv * (gs->h_scale / 100.0) + extra;
    bp_mat m_adv = {1.0, 0.0, 0.0, 1.0, total_adv, 0.0};
    gs->tm = bp_mat_mul(m_adv, gs->tm);
}

/* ==================== Inline Images (BI ... ID ... EI) ==================== */

#define BP_INLINE_DICT_CAP   (64u * 1024u)           /* raw inline dictionary text incl. << >> */
#define BP_INLINE_DATA_CAP   (16u * 1024u * 1024u)   /* buffered inline image payload */

typedef struct bp_inl_buf {
    uint8_t *data;
    size_t len, cap, limit;
    bool failed;            /* limit reached or allocation failed; keep scanning */
} bp_inl_buf;

static void bp_inl_buf_free(bp_inl_buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

static inline void bp_inl_buf_putc(bp_inl_buf *b, uint8_t c) {
    if (b->failed) return;
    if (b->len >= b->cap) {
        size_t ncap = b->cap ? b->cap * 2u : 512u;
        if (ncap > b->limit) ncap = b->limit;
        if (b->len >= ncap) { b->failed = true; return; }
        uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
        if (!nd) { b->failed = true; return; }
        b->data = nd;
        b->cap = ncap;
    }
    b->data[b->len++] = c;
}

/* Make at least n bytes visible at *pp, pulling from the content reader
 * (which may relocate the buffer).  Returns false only when fewer than n
 * bytes remain before the end of the stream/slice. */
static inline bool bp_inl_ensure(const uint8_t **pp, const uint8_t **pend,
                                 bp_content_reader *cr, size_t n) {
    while ((size_t)(*pend - *pp) < n) {
        if (!cr || cr->eof) return false;
        size_t before = (size_t)(*pend - *pp);
        bp_cr_refill(cr, pp, pend);
        if ((size_t)(*pend - *pp) <= before) return false;
    }
    return true;
}

/* Read inline-dictionary source up to the top-level ID operator, copying the
 * raw bytes into `out` when non-NULL.  Bare words, names, numbers, literal and
 * hex strings, nested dictionaries/arrays and comments are consumed as
 * values, so an ID-like sequence inside a value never ends the dictionary.
 * Returns true with *pp just past "ID"; false means end of stream first. */
static bool bp_inl_scan_dict(const uint8_t **pp, const uint8_t **pend,
                             bp_content_reader *cr, bp_inl_buf *out) {
    int ddepth = 0, adepth = 0;
    for (;;) {
        if (!bp_inl_ensure(pp, pend, cr, 1)) return false;
        uint8_t c = **pp;
        if (bp_cc[c] & BP_CC_WS) {
            if (out) bp_inl_buf_putc(out, c);
            (*pp)++;
            continue;
        }
        if (c == '%') { /* comment up to end of line */
            while (bp_inl_ensure(pp, pend, cr, 1) && **pp != '\n' && **pp != '\r') {
                if (out) bp_inl_buf_putc(out, **pp);
                (*pp)++;
            }
            continue;
        }
        if (c == '(') { /* literal string with escapes and balanced parentheses */
            int sd = 0;
            do {
                if (!bp_inl_ensure(pp, pend, cr, 1)) return false;
                uint8_t ch = **pp;
                (*pp)++;
                if (out) bp_inl_buf_putc(out, ch);
                if (ch == '\\') {
                    if (bp_inl_ensure(pp, pend, cr, 1)) {
                        if (out) bp_inl_buf_putc(out, **pp);
                        (*pp)++;
                    }
                } else if (ch == '(') {
                    sd++;
                } else if (ch == ')') {
                    sd--;
                }
            } while (sd > 0);
            continue;
        }
        if (c == '<') {
            if (bp_inl_ensure(pp, pend, cr, 2) && (*pp)[1] == '<') {
                ddepth++;
                if (out) { bp_inl_buf_putc(out, '<'); bp_inl_buf_putc(out, '<'); }
                *pp += 2;
            } else { /* hex string, copied through its closing '>' */
                for (;;) {
                    if (!bp_inl_ensure(pp, pend, cr, 1)) return false;
                    uint8_t ch = **pp;
                    (*pp)++;
                    if (out) bp_inl_buf_putc(out, ch);
                    if (ch == '>') break;
                }
            }
            continue;
        }
        if (c == '>') {
            if (bp_inl_ensure(pp, pend, cr, 2) && (*pp)[1] == '>') {
                if (ddepth > 0) ddepth--;
                if (out) { bp_inl_buf_putc(out, '>'); bp_inl_buf_putc(out, '>'); }
                *pp += 2;
            } else {
                if (out) bp_inl_buf_putc(out, c);
                (*pp)++;
            }
            continue;
        }
        if (c == '[' || c == ']') {
            if (c == '[') { if (adepth < 64) adepth++; }
            else if (adepth > 0) adepth--;
            if (out) bp_inl_buf_putc(out, c);
            (*pp)++;
            continue;
        }
        if (c == '/') { /* name: body runs to the next stop byte */
            if (out) bp_inl_buf_putc(out, c);
            (*pp)++;
            while (bp_inl_ensure(pp, pend, cr, 1) && !(bp_cc[**pp] & BP_CC_STOP)) {
                if (out) bp_inl_buf_putc(out, **pp);
                (*pp)++;
            }
            continue;
        }
        if (bp_cc[c] & BP_CC_DELIM) { /* stray ')', '>', '{', '}' */
            if (out) bp_inl_buf_putc(out, c);
            (*pp)++;
            continue;
        }
        /* Number or bare word: consume the whole token, then check for ID. */
        uint8_t tok[4] = {0, 0, 0, 0};
        size_t tn = 0;
        while (bp_inl_ensure(pp, pend, cr, 1) && !(bp_cc[**pp] & BP_CC_STOP)) {
            uint8_t ch = **pp;
            (*pp)++;
            if (tn < sizeof(tok)) tok[tn] = ch;
            tn++;
            if (out) bp_inl_buf_putc(out, ch);
        }
        if (tn == 2 && tok[0] == 'I' && tok[1] == 'D' && ddepth == 0 && adepth == 0) {
            if (out && !out->failed) out->len -= 2; /* drop the ID just copied */
            return true;
        }
    }
}

/* One whitespace byte separates ID from the data (CR LF counts as one). */
static void bp_inl_skip_id_sep(const uint8_t **pp, const uint8_t **pend, bp_content_reader *cr) {
    if (bp_inl_ensure(pp, pend, cr, 1) && bp_is_ws(**pp)) {
        uint8_t first = **pp;
        (*pp)++;
        if (first == '\r' && bp_inl_ensure(pp, pend, cr, 1) && **pp == '\n') (*pp)++;
    }
}

/* Find the EI operator terminating inline data.  When `out` is non-NULL the
 * payload bytes preceding EI are copied into it (bounded by out->limit; once
 * the limit is hit copying stops but scanning for EI continues so the content
 * stream stays in sync).  EI must be preceded by whitespace and followed by
 * whitespace, a delimiter or the true end of stream; `tail_is_eof` tells
 * whether the end of the memory slice is such a true end (false for a prefix
 * scanned by the pbin seam finder).  JPEG payloads (first filter DCT or SOI
 * magic FF D8) only accept EI after the EOI marker FF D9, so " EI " bytes
 * inside JPEG comments/APPn data cannot truncate the image.  `min_bytes`
 * forces that many leading bytes to be payload (inline /L length hint). */
static bool bp_inl_scan_data(const uint8_t **pp, const uint8_t **pend, bp_content_reader *cr,
                             bool tail_is_eof, bool force_jpeg, size_t min_bytes,
                             bp_inl_buf *out) {
    bool jpeg = force_jpeg;
    if (!jpeg && bp_inl_ensure(pp, pend, cr, 2)) {
        const uint8_t *q = *pp;
        jpeg = (q[0] == 0xFF && q[1] == 0xD8);
    }
    bool eoi = !jpeg;
    uint8_t prev = ' ';
    size_t forced = min_bytes;
    for (;;) {
        if (!bp_inl_ensure(pp, pend, cr, 1)) return false;
        uint8_t c = **pp;
        if (forced > 0) {
            forced--;
        } else if (c == 'E' && eoi && bp_is_ws(prev)) {
            if (!bp_inl_ensure(pp, pend, cr, 2)) return false;
            if ((*pp)[1] == 'I') {
                bool follower_ok = false;
                if (bp_inl_ensure(pp, pend, cr, 3)) {
                    uint8_t f = (*pp)[2];
                    follower_ok = bp_is_ws(f) || bp_is_delim(f);
                } else if ((size_t)(*pend - *pp) == 2) {
                    follower_ok = tail_is_eof && (!cr || cr->eof);
                }
                if (follower_ok) { *pp += 2; return true; }
            }
        }
        if (out) bp_inl_buf_putc(out, c);
        if (!eoi && prev == 0xFF && c == 0xD9) eoi = true;
        prev = c;
        (*pp)++;
    }
}

/* Skip one inline image (after BI): dictionary up to ID, then data up to EI. */
static bool bp_inl_skip_scan(const uint8_t **pp, const uint8_t **pend, bp_content_reader *cr,
                             bool tail_is_eof) {
    if (!bp_inl_scan_dict(pp, pend, cr, NULL)) return false;
    bp_inl_skip_id_sep(pp, pend, cr);
    return bp_inl_scan_data(pp, pend, cr, tail_is_eof, false, 0, NULL);
}

static void bp_skip_inline_image(const uint8_t **pp, const uint8_t **pend, bp_content_reader *cr) {
    (void)bp_inl_skip_scan(pp, pend, cr, true);
}

/* Inline dictionary abbreviations (PDF 32000 Table 93) -> Image XObject keys. */
static const char *bp_inl_canon_key(const char *k) {
    if (strcmp(k, "BPC") == 0) return "BitsPerComponent";
    if (strcmp(k, "CS") == 0) return "ColorSpace";
    if (strcmp(k, "D") == 0) return "Decode";
    if (strcmp(k, "DP") == 0) return "DecodeParms";
    if (strcmp(k, "F") == 0) return "Filter";
    if (strcmp(k, "H") == 0) return "Height";
    if (strcmp(k, "IM") == 0) return "ImageMask";
    if (strcmp(k, "I") == 0) return "Interpolate";
    if (strcmp(k, "W") == 0) return "Width";
    return k;
}

/* Re-key a parsed inline dictionary.  Later duplicates win, as in the
 * document parser; values are shared, not copied. */
static bp_val *bp_inl_canon_dict(bp_arena *arena, const bp_val *raw) {
    if (!raw || raw->type != BP_VAL_DICT) return NULL;
    bp_val *d = (bp_val *)bp_arena_alloc(arena, sizeof(bp_val));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));
    d->type = BP_VAL_DICT;
    int n = raw->u.dict.len;
    if (n > 0) {
        bp_dict_kv *kvs = (bp_dict_kv *)bp_arena_alloc(arena, (size_t)n * sizeof(bp_dict_kv));
        if (!kvs) return NULL;
        int cnt = 0;
        for (int i = 0; i < n; i++) {
            const char *ck = bp_inl_canon_key(raw->u.dict.kvs[i].key);
            int found = -1;
            for (int j = 0; j < cnt; j++) {
                if (strcmp(kvs[j].key, ck) == 0) { found = j; break; }
            }
            if (found >= 0) kvs[found].val = raw->u.dict.kvs[i].val;
            else { kvs[cnt].key = ck; kvs[cnt].val = raw->u.dict.kvs[i].val; cnt++; }
        }
        d->u.dict.kvs = kvs;
        d->u.dict.len = cnt;
        d->u.dict.cap = cnt;
    }
    return d;
}

/* True when the first filter to be applied is DCTDecode, i.e. the stored
 * payload is a bare JPEG stream. */
static bool bp_inl_first_filter_is_dct(bp_doc *doc, bp_arena *arena, const bp_val *dict) {
    bp_val *f = bp_dict_get_resolved(doc, arena, dict, "Filter");
    if (!f) return false;
    if (f->type == BP_VAL_ARRAY) {
        if (f->u.arr.len <= 0) return false;
        f = bp_resolve(doc, arena, f->u.arr.items[0]);
    }
    return bp_val_is_name(f, "DCTDecode") || bp_val_is_name(f, "DCT");
}

/* Paint an inline image stream exactly like an Image XObject shown with Do:
 * same CTM, fill alpha, blend mode and stencil fill colour; under a soft mask
 * or clip mask the image is painted into a temporary surface first. */
static void bp_paint_inline_stream(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                                   const bp_val *resources, bp_gstate *gs, const bp_val *stm,
                                   bp_surface *surf, int num_threads, int depth) {
    if (!stm || stm->type != BP_VAL_STREAM) return;
    bp_surface_ensure_bg(surf);
    if (gs->clip_mask || gs->smask_dict) {
        size_t npx = (size_t)surf->w * (size_t)surf->h;
        bp_scratch_buf irbuf;
        uint8_t *irgba = bp_scratch_calloc(npx * 4u, &irbuf);
        if (!irgba) return;
        bp_surface isurf = {surf->w, surf->h, NULL, false, irgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
        bp_render_image_xobject_fill(doc, arena, stm, gs->ctm, 1.0f, BP_BM_NORMAL, &isurf, num_threads,
                                     gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2]);
        if (gs->smask_dict) {
            float *lum = bp_render_smask_lum(doc, arena, fc, gs->smask_dict, resources,
                                             gs->smask_ctm, gs->clip_mask, surf->w, surf->h,
                                             num_threads, depth);
            bp_composite_surface(surf, &isurf, lum, gs->fill_alpha, gs->bm, num_threads);
            free(lum);
        } else {
            bp_composite_surface_clip8(surf, &isurf, gs->clip_mask, gs->fill_alpha, gs->bm, num_threads);
        }
        bp_scratch_free(&irbuf);
    } else {
        bp_render_image_xobject_fill(doc, arena, stm, gs->ctm, gs->fill_alpha, gs->bm, surf, num_threads,
                                     gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2]);
    }
}

/* Parse one inline image starting just after the BI operator, advance *pp
 * past its EI and paint it.  Every read goes through bp_inl_ensure(), so the
 * content reader may refill between any two bytes; the dictionary text and
 * the buffered payload are capped by BP_INLINE_DICT_CAP / BP_INLINE_DATA_CAP.
 * Malformed images paint nothing but still leave *pp after EI when one is
 * found. */
static void bp_inline_image_op(bp_doc *doc, bp_arena *arena, bp_func_cache *fc,
                               const bp_val *resources, bp_gstate *gs, bp_surface *surf,
                               int num_threads, int depth,
                               const uint8_t **pp, const uint8_t **pend, bp_content_reader *cr) {
    bp_inl_buf db = {0, 0, 0, BP_INLINE_DICT_CAP, false};
    bp_inl_buf payload = {0, 0, 0, BP_INLINE_DATA_CAP, false};
    bp_inl_buf_putc(&db, '<');
    bp_inl_buf_putc(&db, '<');
    bool have_id = bp_inl_scan_dict(pp, pend, cr, &db);
    if (!have_id) {
        bp_inl_buf_free(&db);
        return;
    }
    bp_inl_skip_id_sep(pp, pend, cr);
    if (db.failed) { /* dictionary over cap or out of memory: skip payload */
        (void)bp_inl_scan_data(pp, pend, cr, true, false, 0, NULL);
        bp_inl_buf_free(&db);
        return;
    }
    bp_inl_buf_putc(&db, '>');
    bp_inl_buf_putc(&db, '>');
    if (db.failed) {
        (void)bp_inl_scan_data(pp, pend, cr, true, false, 0, NULL);
        bp_inl_buf_free(&db);
        return;
    }
    size_t dpos = 0;
    bp_val *raw_dict = bp_parse_obj_at(doc, arena, db.data, db.len, &dpos);
    bp_inl_buf_free(&db);
    bp_val *cdict = bp_inl_canon_dict(arena, raw_dict);
    if (!cdict) {
        (void)bp_inl_scan_data(pp, pend, cr, true, false, 0, NULL);
        return;
    }
    /* Optional inline length: /L (kept as "L") or a full /Length key. */
    size_t hint = 0;
    bp_val *lv = bp_dict_get_resolved(doc, arena, cdict, "L");
    if (!lv) lv = bp_dict_get_resolved(doc, arena, cdict, "Length");
    if (lv) {
        int64_t li = bp_val_int(lv, -1);
        if (li > 0 && (uint64_t)li <= (uint64_t)BP_INLINE_DATA_CAP) hint = (size_t)li;
    }
    bool jpeg = bp_inl_first_filter_is_dct(doc, arena, cdict);
    bool have_ei = bp_inl_scan_data(pp, pend, cr, true, jpeg, hint, &payload);
    if (!have_ei || payload.failed || payload.len == 0) {
        bp_inl_buf_free(&payload);
        return;
    }
    /* Synthetic image stream: the dictionary the decoder reads on an Image
     * XObject plus a bounded in-memory payload (u.stream.mem_data). */
    bp_val *stm = (bp_val *)bp_arena_alloc(arena, sizeof(bp_val));
    if (stm) {
        memset(stm, 0, sizeof(*stm));
        stm->type = BP_VAL_STREAM;
        stm->u.stream.dict = cdict;
        stm->u.stream.data_off = 0;
        stm->u.stream.data_len = payload.len;
        stm->u.stream.mem_data = payload.data;
        stm->u.stream.obj_num = -1;
        bp_paint_inline_stream(doc, arena, fc, resources, gs, stm, surf, num_threads, depth);
    }
    bp_inl_buf_free(&payload);
}

/* ==================== Optional Content (OCG / OCMD) ====================
 *
 * Visibility follows the default configuration dictionary /OCProperties /D
 * of the catalog. An optional content group (OCG) is on unless it is listed
 * in /OFF, is listed in /ON, or /BaseState is /OFF. An optional content
 * membership dictionary (OCMD) combines its /OCGs with /P (AllOn, AnyOn,
 * AnyOff, AllOff; AnyOn when absent) or follows its /VE visibility
 * expression (/And, /Or, /Not over OCGs, nested expressions allowed).
 * OCGs are identified by the object number of their reference, as /OFF, /ON
 * and /OCGs list them; a direct dictionary has no object number and only
 * sees /BaseState. There is no interactive layer UI, so /ON, /OFF and
 * /Order outside /D are ignored. Everything else fails open (visible).
 */
#define BP_OC_EVAL_DEPTH 32

typedef struct bp_oc_state {
    bp_val *defaults;      /* /D dictionary, NULL when the page has none */
    bool defaults_ready;
    int depth;             /* open BMC/BDC frames outside a hidden sequence */
    int skip;              /* nesting depth inside a hidden sequence, 0 = visible */
} bp_oc_state;

static bool bp_oc_val_on(bp_doc *doc, bp_arena *arena, const bp_val *defaults,
                         bp_val *v, int depth, int *budget);
static bool bp_oc_ve_on(bp_doc *doc, bp_arena *arena, const bp_val *defaults,
                        bp_val *ve, int depth, int *budget);

static bp_val *bp_oc_defaults(bp_doc *doc, bp_arena *arena) {
    bp_val *catalog = bp_load_obj(doc, arena, doc->root_obj_num);
    if (!catalog || catalog->type != BP_VAL_DICT) return NULL;
    bp_val *props = bp_dict_get_resolved(doc, arena, catalog, "OCProperties");
    if (!props || props->type != BP_VAL_DICT) return NULL;
    bp_val *d = bp_dict_get_resolved(doc, arena, props, "D");
    return (d && d->type == BP_VAL_DICT) ? d : NULL;
}

/* Is item one of the references in defaults[key] (/OFF or /ON)? */
static bool bp_oc_listed(bp_doc *doc, bp_arena *arena, const bp_val *defaults,
                         const char *key, bp_val *item) {
    bp_val *arr = bp_dict_get_resolved(doc, arena, defaults, key);
    if (!arr || arr->type != BP_VAL_ARRAY || !item) return false;
    bool item_ref = (item->type == BP_VAL_REF);
    for (int i = 0; i < arr->u.arr.len; i++) {
        bp_val *e = arr->u.arr.items[i];
        if (item_ref) {
            if (e && e->type == BP_VAL_REF && e->u.ref.num == item->u.ref.num) return true;
        } else if (e && e->type != BP_VAL_REF && e == item) {
            return true;
        }
    }
    return false;
}

static bool bp_oc_ocg_on(bp_doc *doc, bp_arena *arena, const bp_val *defaults,
                         bp_val *ident) {
    if (!defaults) return true;
    if (bp_oc_listed(doc, arena, defaults, "OFF", ident)) return false;
    if (bp_oc_listed(doc, arena, defaults, "ON", ident)) return true;
    bp_val *bs = bp_dict_get_resolved(doc, arena, defaults, "BaseState");
    return !bp_val_is_name(bs, "OFF");
}

/* One operand of a /VE expression: a nested array, or an OCG / OCMD
 * reference whose reference identity must be kept for /OFF and /ON. */
static bool bp_oc_ve_operand_on(bp_doc *doc, bp_arena *arena, const bp_val *defaults,
                                bp_val *raw, int depth, int *budget) {
    if (!raw || *budget <= 0) return true;
    if (raw->type == BP_VAL_REF) {
        bp_val *r = bp_resolve(doc, arena, raw);
        if (!r) return true;
        if (r->type == BP_VAL_ARRAY) return bp_oc_ve_on(doc, arena, defaults, r, depth + 1, budget);
        if (r->type == BP_VAL_DICT) return bp_oc_val_on(doc, arena, defaults, raw, depth + 1, budget);
        return true;
    }
    if (raw->type == BP_VAL_ARRAY) return bp_oc_ve_on(doc, arena, defaults, raw, depth + 1, budget);
    if (raw->type == BP_VAL_DICT) return bp_oc_val_on(doc, arena, defaults, raw, depth + 1, budget);
    return true;
}

static bool bp_oc_ve_on(bp_doc *doc, bp_arena *arena, const bp_val *defaults,
                        bp_val *ve, int depth, int *budget) {
    if (depth > BP_OC_EVAL_DEPTH || !ve || --(*budget) <= 0) return true;
    if (ve->type == BP_VAL_REF) {
        bp_val *r = bp_resolve(doc, arena, ve);
        if (!r) return true;
        if (r->type == BP_VAL_DICT) return bp_oc_val_on(doc, arena, defaults, ve, depth + 1, budget);
        if (r->type != BP_VAL_ARRAY) return true;
        ve = r;
    }
    if (ve->type == BP_VAL_DICT) return bp_oc_val_on(doc, arena, defaults, ve, depth + 1, budget);
    if (ve->type != BP_VAL_ARRAY || ve->u.arr.len <= 0) return true;
    bp_val *opv = ve->u.arr.items[0];
    if (opv && opv->type == BP_VAL_REF) opv = bp_resolve(doc, arena, opv);
    if (!opv || opv->type != BP_VAL_NAME) return true;
    const char *op = opv->u.str.s;
    int n = ve->u.arr.len - 1;
    if (strcmp(op, "Not") == 0) {
        if (n < 1) return true;
        return !bp_oc_ve_operand_on(doc, arena, defaults, ve->u.arr.items[1], depth + 1, budget);
    }
    if (strcmp(op, "And") == 0) {
        for (int i = 1; i <= n; i++)
            if (!bp_oc_ve_operand_on(doc, arena, defaults, ve->u.arr.items[i], depth + 1, budget))
                return false;
        return true;
    }
    if (strcmp(op, "Or") == 0) {
        for (int i = 1; i <= n; i++)
            if (bp_oc_ve_operand_on(doc, arena, defaults, ve->u.arr.items[i], depth + 1, budget))
                return true;
        return false;
    }
    return true;
}

/* ident is the value as written in the file (reference or direct dict); dict
 * is its resolved dictionary. */
static bool bp_oc_dict_on(bp_doc *doc, bp_arena *arena, const bp_val *defaults,
                          bp_val *ident, bp_val *dict, int depth, int *budget) {
    if (--(*budget) <= 0) return true;
    bp_val *ve = bp_dict_get(dict, "VE");
    if (ve) return bp_oc_ve_on(doc, arena, defaults, ve, depth + 1, budget);
    bp_val *ocgs_raw = bp_dict_get(dict, "OCGs");
    bp_val *pol_raw = bp_dict_get(dict, "P");
    if (ocgs_raw || pol_raw) {
        bp_val *ocgs = bp_resolve(doc, arena, ocgs_raw);
        if (!ocgs) return true;
        bp_val *polv = bp_resolve(doc, arena, pol_raw);
        const char *pol = (polv && polv->type == BP_VAL_NAME) ? polv->u.str.s : "AnyOn";
        int n = 0;
        int on = 0;
        if (ocgs->type == BP_VAL_ARRAY) {
            n = ocgs->u.arr.len;
            if (n <= 0) return true;
            for (int i = 0; i < n; i++) {
                if (bp_oc_val_on(doc, arena, defaults, ocgs->u.arr.items[i], depth + 1, budget)) on++;
            }
        } else if (ocgs->type == BP_VAL_DICT) {
            n = 1;
            on = bp_oc_val_on(doc, arena, defaults, ocgs_raw, depth + 1, budget) ? 1 : 0;
        } else {
            return true;
        }
        if (strcmp(pol, "AllOn") == 0) return on == n;
        if (strcmp(pol, "AnyOff") == 0) return on < n;
        if (strcmp(pol, "AllOff") == 0) return on == 0;
        return on > 0; /* AnyOn, the default policy */
    }
    return bp_oc_ocg_on(doc, arena, defaults, ident);
}

static bool bp_oc_val_on(bp_doc *doc, bp_arena *arena, const bp_val *defaults,
                         bp_val *v, int depth, int *budget) {
    if (depth > BP_OC_EVAL_DEPTH || !v || --(*budget) <= 0) return true;
    if (v->type == BP_VAL_REF) {
        bp_val *r = bp_resolve(doc, arena, v);
        if (!r) return true;
        if (r->type == BP_VAL_DICT) return bp_oc_dict_on(doc, arena, defaults, v, r, depth, budget);
        if (r->type == BP_VAL_ARRAY) return bp_oc_val_on(doc, arena, defaults, r, depth + 1, budget);
        return true;
    }
    if (v->type == BP_VAL_DICT) return bp_oc_dict_on(doc, arena, defaults, v, v, depth, budget);
    if (v->type == BP_VAL_ARRAY) {
        for (int i = 0; i < v->u.arr.len; i++) {
            if (!bp_oc_val_on(doc, arena, defaults, v->u.arr.items[i], depth + 1, budget)) return false;
        }
        return true;
    }
    return true;
}

/* An XObject's /OC entry (OCG or OCMD). Absent means visible. */
static bool bp_oc_xobject_on(bp_doc *doc, bp_arena *arena, const bp_val *xdict) {
    bp_val *oc = bp_dict_get(xdict, "OC");
    if (!oc) return true;
    bp_val *defaults = bp_oc_defaults(doc, arena);
    int budget = 256;
    return bp_oc_val_on(doc, arena, defaults, oc, 0, &budget);
}

/* Visibility of a marked-content sequence open by BDC with tag /OC. The
 * property operand is a name in the /Properties resource subdictionary or an
 * inline dictionary; both may hold an OCG, an OCMD, or an array. */
static bool bp_oc_bdc_on(bp_doc *doc, bp_arena *arena, const bp_val *resources,
                         const bp_tok_buf *tb, const bp_op_val *tag, const bp_op_val *prop,
                         const bp_val *defaults) {
    if (!tag || !prop || tag->kind != TOK_NAME || !tb || !tb->str_buf) return true;
    if (tag->u.str.len != 2 || memcmp(tb->str_buf + tag->u.str.off, "OC", 2) != 0) return true;
    if (prop->kind == TOK_NAME) {
        bp_val *props = bp_dict_get_resolved(doc, arena, resources, "Properties");
        if (!props || props->type != BP_VAL_DICT) return true;
        bp_val *raw = bp_dict_get(props, bp_op_name(tb, prop));
        if (!raw) return true;
        int budget = 256;
        return bp_oc_val_on(doc, arena, defaults, raw, 0, &budget);
    }
    if (prop->kind == TOK_DICT) {
        if (prop->u.str.len == 0) return true;
        size_t pos = 0;
        bp_val *v = bp_parse_obj_at(doc, arena, tb->str_buf + prop->u.str.off,
                                    prop->u.str.len, &pos);
        if (!v) return true;
        int budget = 256;
        return bp_oc_val_on(doc, arena, defaults, v, 0, &budget);
    }
    return true;
}

/* Feed one operator to the marked-content visibility state. Returns true only
 * when the operator is ordinary content outside every hidden sequence; BMC,
 * BDC and EMC themselves return false after updating the state. A hidden
 * sequence is skipped up to its matching EMC (nested BMC/BDC counted), which
 * leaves the graphics state exactly as it was at the opening BDC. */
static inline bool bp_oc_is_text_op(uint32_t op_code) {
    return op_code == BP_OP2('B', 'T') || op_code == BP_OP2('E', 'T') ||
           op_code == BP_OP2('T', 'f') || op_code == BP_OP2('T', 'd') ||
           op_code == BP_OP2('T', 'D') || op_code == BP_OP2('T', 'm') ||
           op_code == BP_OP2('T', '*') || op_code == BP_OP2('T', 'c') ||
           op_code == BP_OP2('T', 'w') || op_code == BP_OP2('T', 'z') ||
           op_code == BP_OP2('T', 'L') || op_code == BP_OP2('T', 's') ||
           op_code == BP_OP2('T', 'r') || op_code == BP_OP2('T', 'j') ||
           op_code == BP_OP2('T', 'J') || op_code == BP_OP1('\'') ||
           op_code == BP_OP1('"');
}

static inline bool bp_oc_is_text_show_op(uint32_t op_code) {
    return op_code == BP_OP2('T', 'j') || op_code == BP_OP2('T', 'J') ||
           op_code == BP_OP1('\'') || op_code == BP_OP1('"');
}

static bool bp_oc_gate(bp_doc *doc, bp_arena *arena, const bp_val *resources,
                       const bp_tok_buf *tb, const bp_op_val *ops, int n_ops,
                       uint32_t op_code, bp_oc_state *st) {
    bool bmc = op_code == BP_OP3('B', 'M', 'C');
    bool bdc = op_code == BP_OP3('B', 'D', 'C');
    bool emc = op_code == BP_OP3('E', 'M', 'C');
    if (st->skip > 0) {
        if (bmc || bdc) {
            if (st->skip < 1000000) st->skip++;
        } else if (emc) {
            st->skip--;
            if (st->skip == 0 && st->depth > 0) st->depth--;
        } else if (bp_oc_is_text_op(op_code)) {
            return true;
        }
        return false;
    }
    if (bmc) {
        st->depth++;
        return false;
    }
    if (emc) {
        if (st->depth > 0) st->depth--;
        return false;
    }
    if (!bdc) return true;
    bool visible = true;
    if (n_ops >= 2) {
        if (!st->defaults_ready) {
            st->defaults = bp_oc_defaults(doc, arena);
            st->defaults_ready = true;
        }
        visible = bp_oc_bdc_on(doc, arena, resources, tb, &ops[n_ops - 2], &ops[n_ops - 1],
                               st->defaults);
    }
    st->depth++;
    if (!visible) st->skip = 1;
    return false;
}

/* Fill-and-stroke painting operators inside a knockout group are two elements: the fill
 * is composited (knocking out the initial backdrop in the filled shape), then the stroke
 * is composited as its own element with the stroking alpha. */
static void bp_paint_fillstroke_ko(bp_doc *doc, bp_arena *arena, bp_res_cache *rc, bp_func_cache *fc,
                                   const bp_val *resources, bp_gstate *gs, bp_path *path,
                                   bool evenodd, bp_mat base_ctm, bp_surface *surf,
                                   int num_threads, int depth, bp_ko_ctx *ko) {
    bp_paint_fill(doc, arena, rc, fc, resources, gs, path, evenodd, base_ctm, surf, num_threads, depth);
    bp_ko_emit(ko, surf, gs->fill_alpha, gs->bm, num_threads);
    bp_paint_stroke(doc, arena, fc, resources, gs, path, surf, num_threads, depth);
    bp_ko_emit(ko, surf, gs->stroke_alpha, gs->bm, num_threads);
}

/* ISO 32000-1 §11.7.4.4: fill-and-stroke (B, B*, b, b*) treats the fill and stroke
 * as a single non-isolated knockout group so the fill does not show through a
 * semi-transparent stroke where they overlap. */
static void bp_paint_fillstroke(bp_doc *doc, bp_arena *arena, bp_res_cache *rc, bp_func_cache *fc,
                                const bp_val *resources, bp_gstate *gs, bp_path *path,
                                bool evenodd, bp_mat base_ctm, bp_surface *surf,
                                int num_threads, int depth, bp_ko_ctx *ko) {
    if (ko) {
        bp_paint_fillstroke_ko(doc, arena, rc, fc, resources, gs, path, evenodd, base_ctm, surf,
                               num_threads, depth, ko);
        return;
    }
    if ((gs->stroke_alpha < 0.9999f || gs->bm != BP_BM_NORMAL) &&
        gs->fill_alpha > 1e-7f && gs->stroke_alpha > 1e-7f &&
        !gs->smask_dict && surf && surf->w > 0 && surf->h > 0 &&
        (uint64_t)surf->w * (uint64_t)surf->h <= (16u << 20)) {
        size_t npx = (size_t)surf->w * (size_t)surf->h;
        uint8_t *frgba = (uint8_t *)calloc(npx * 4u, 1u);
        uint8_t *srgba = (uint8_t *)calloc(npx * 4u, 1u);
        if (frgba && srgba) {
            bp_surface fsurf = {surf->w, surf->h, NULL, false, frgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
            bp_surface ssurf = {surf->w, surf->h, NULL, false, srgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
            float save_fa = gs->fill_alpha, save_sa = gs->stroke_alpha;
            bp_blend_mode save_bm = gs->bm;
            gs->fill_alpha = 1.0f;
            gs->stroke_alpha = 1.0f;
            gs->bm = BP_BM_NORMAL;
            bp_paint_fill(doc, arena, rc, fc, resources, gs, path, evenodd, base_ctm, &fsurf, num_threads, depth);
            bp_paint_stroke(doc, arena, fc, resources, gs, path, &ssurf, num_threads, depth);
            gs->fill_alpha = save_fa;
            gs->stroke_alpha = save_sa;
            gs->bm = save_bm;
            for (size_t i = 0; i < npx; i++) {
                uint8_t sa = srgba[i * 4u + 3u];
                if (sa == 0u) continue;
                uint8_t fa = frgba[i * 4u + 3u];
                if (fa == 0u) continue;
                if (sa == 255u) {
                    frgba[i * 4u + 3u] = 0u;
                } else {
                    frgba[i * 4u + 3u] = (uint8_t)(((unsigned)fa * (255u - (unsigned)sa) + 127u) / 255u);
                }
            }
            bp_composite_surface(surf, &fsurf, NULL, gs->fill_alpha, gs->bm, num_threads);
            bp_composite_surface(surf, &ssurf, NULL, gs->stroke_alpha, gs->bm, num_threads);
            free(frgba);
            free(srgba);
            return;
        }
        free(frgba);
        free(srgba);
    }
    bp_paint_fill(doc, arena, rc, fc, resources, gs, path, evenodd, base_ctm, surf, num_threads, depth);
    bp_paint_stroke(doc, arena, fc, resources, gs, path, surf, num_threads, depth);
}

/* Cold operator handler (kept out-of-line so hot interpreter loop keeps locals in registers) */
#if defined(__clang__) || defined(__GNUC__)
__attribute__((noinline))
#endif
static void bp_exec_cold_op(bp_doc *doc, bp_arena *arena, bp_res_cache *rc, bp_func_cache *fc,
                            const bp_val *resources, bp_mat base_ctm, bp_surface *surf,
                            int num_threads, int depth,
                            bp_gstate *gs_stack, int *gs_top_io,
                            bp_path *path, int *pending_clip_io,
                            const bp_op_val *ops, int n_ops, const bp_tok_buf *tb,
                            uint32_t op_code, bp_t3_metrics *t3m, bp_ko_ctx *ko) {
    int gs_top = *gs_top_io;
    bp_gstate *gs = &gs_stack[gs_top];

    switch (op_code) {
    case BP_OP1('c'):
        if (n_ops >= 6) {
            double sc = bp_mat_scale(gs->ctm);
            double flat = (sc > 1e-6) ? (0.25 / sc) : 0.25;
            if (flat < 1e-6) flat = 1e-6;
            if (flat > 100.0) flat = 100.0;
            bp_path_cubic(path,
                          bp_op_num(ops, n_ops, n_ops - 6, 0.0),
                          bp_op_num(ops, n_ops, n_ops - 5, 0.0),
                          bp_op_num(ops, n_ops, n_ops - 4, 0.0),
                          bp_op_num(ops, n_ops, n_ops - 3, 0.0),
                          bp_op_num(ops, n_ops, n_ops - 2, 0.0),
                          bp_op_num(ops, n_ops, n_ops - 1, 0.0),
                          flat);
        }
        break;
    case BP_OP1('v'):
        if (n_ops >= 4) {
            double sc = bp_mat_scale(gs->ctm);
            double flat = (sc > 1e-6) ? (0.25 / sc) : 0.25;
            if (flat < 1e-6) flat = 1e-6;
            if (flat > 100.0) flat = 100.0;
            bp_path_cubic(path,
                          path->cur_x, path->cur_y,
                          bp_op_num(ops, n_ops, n_ops - 4, 0.0),
                          bp_op_num(ops, n_ops, n_ops - 3, 0.0),
                          bp_op_num(ops, n_ops, n_ops - 2, 0.0),
                          bp_op_num(ops, n_ops, n_ops - 1, 0.0),
                          flat);
        }
        break;
    case BP_OP1('y'):
        if (n_ops >= 4) {
            double sc = bp_mat_scale(gs->ctm);
            double flat = (sc > 1e-6) ? (0.25 / sc) : 0.25;
            if (flat < 1e-6) flat = 1e-6;
            if (flat > 100.0) flat = 100.0;
            double x3 = bp_op_num(ops, n_ops, n_ops - 2, 0.0);
            double y3 = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
            bp_path_cubic(path,
                          bp_op_num(ops, n_ops, n_ops - 4, 0.0),
                          bp_op_num(ops, n_ops, n_ops - 3, 0.0),
                          x3, y3, x3, y3, flat);
        }
        break;
    case BP_OP2('f', '*'):
        if (gs->fill_alpha > 1e-7f || gs->fill_cs == BP_CS_PATTERN) {
            bp_paint_fill(doc, arena, rc, fc, resources, gs, path, true, base_ctm, surf, num_threads, depth);
        }
        if (*pending_clip_io != 0) {
            bp_apply_pending_clip(surf, gs, path, *pending_clip_io, surf->w, surf->h, num_threads);
            *pending_clip_io = 0;
        }
        bp_path_reset(path);
        break;
    case BP_OP1('s'):
        bp_path_close(path);
        if (gs->stroke_alpha > 1e-7f) {
            bp_paint_stroke(doc, arena, fc, resources, gs, path, surf, num_threads, depth);
        }
        if (*pending_clip_io != 0) {
            bp_apply_pending_clip(surf, gs, path, *pending_clip_io, surf->w, surf->h, num_threads);
            *pending_clip_io = 0;
        }
        bp_path_reset(path);
        break;
    case BP_OP1('B'):
        bp_paint_fillstroke(doc, arena, rc, fc, resources, gs, path, false, base_ctm, surf,
                            num_threads, depth, ko);
        if (*pending_clip_io != 0) {
            bp_apply_pending_clip(surf, gs, path, *pending_clip_io, surf->w, surf->h, num_threads);
            *pending_clip_io = 0;
        }
        bp_path_reset(path);
        break;
    case BP_OP2('B', '*'):
        bp_paint_fillstroke(doc, arena, rc, fc, resources, gs, path, true, base_ctm, surf,
                            num_threads, depth, ko);
        if (*pending_clip_io != 0) {
            bp_apply_pending_clip(surf, gs, path, *pending_clip_io, surf->w, surf->h, num_threads);
            *pending_clip_io = 0;
        }
        bp_path_reset(path);
        break;
    case BP_OP1('b'):
        bp_path_close(path);
        bp_paint_fillstroke(doc, arena, rc, fc, resources, gs, path, false, base_ctm, surf,
                            num_threads, depth, ko);
        if (*pending_clip_io != 0) {
            bp_apply_pending_clip(surf, gs, path, *pending_clip_io, surf->w, surf->h, num_threads);
            *pending_clip_io = 0;
        }
        bp_path_reset(path);
        break;
    case BP_OP2('b', '*'):
        bp_path_close(path);
        bp_paint_fillstroke(doc, arena, rc, fc, resources, gs, path, true, base_ctm, surf,
                            num_threads, depth, ko);
        if (*pending_clip_io != 0) {
            bp_apply_pending_clip(surf, gs, path, *pending_clip_io, surf->w, surf->h, num_threads);
            *pending_clip_io = 0;
        }
        bp_path_reset(path);
        break;
    case BP_OP1('n'):
        if (*pending_clip_io != 0) {
            bp_apply_pending_clip(surf, gs, path, *pending_clip_io, surf->w, surf->h, num_threads);
            *pending_clip_io = 0;
        }
        bp_path_reset(path);
        break;
    case BP_OP1('W'):
        *pending_clip_io = 1;
        break;
    case BP_OP2('W', '*'):
        *pending_clip_io = 2;
        break;
    /* q, Q, cm, w, g, G, rg, RG, Td handled directly in hot switch below */
    case BP_OP2('T', 'D'):
        if (n_ops >= 2) {
            double tx = bp_op_num(ops, n_ops, n_ops - 2, 0.0);
            double ty = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
            gs->leading = -ty;
            bp_mat t = {1.0, 0.0, 0.0, 1.0, tx, ty};
            gs->tlm = bp_mat_mul(t, gs->tlm);
            gs->tm = gs->tlm;
        }
        break;
    case BP_OP2('T', '*'): {
        bp_mat t = {1.0, 0.0, 0.0, 1.0, 0.0, -gs->leading};
        gs->tlm = bp_mat_mul(t, gs->tlm);
        gs->tm = gs->tlm;
        break;
    }
    case BP_OP2('T', 'c'):
        gs->char_space = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        break;
    case BP_OP2('T', 'w'):
        gs->word_space = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        break;
    case BP_OP2('T', 'z'):
        gs->h_scale = bp_op_num(ops, n_ops, n_ops - 1, 100.0);
        break;
    case BP_OP2('T', 'L'):
        gs->leading = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        break;
    case BP_OP2('T', 'r'):
        gs->render_mode = (int)bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        break;
    case BP_OP2('T', 's'):
        gs->text_rise = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        break;
    /* Type 3 glyph-width / glyph-bbox operators: meaningful only while executing a
     * CharProc (t3m != NULL); ignored anywhere else, as before. */
    case BP_OP2('d', '0'):
        if (t3m && n_ops >= 2) {
            t3m->have_width = true;
            t3m->have_bbox = false;
            t3m->wx = bp_op_num(ops, n_ops, n_ops - 2, 0.0);
            t3m->wy = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        }
        break;
    case BP_OP2('d', '1'):
        /* ISO 32000-1 9.6.5: color operators after d1 are ignored */
        gs->lock_color = true;
        if (t3m && n_ops >= 6) {
            t3m->have_width = true;
            t3m->have_bbox = true;
            t3m->wx = bp_op_num(ops, n_ops, n_ops - 6, 0.0);
            t3m->wy = bp_op_num(ops, n_ops, n_ops - 5, 0.0);
            t3m->bbox[0] = bp_op_num(ops, n_ops, n_ops - 4, 0.0);
            t3m->bbox[1] = bp_op_num(ops, n_ops, n_ops - 3, 0.0);
            t3m->bbox[2] = bp_op_num(ops, n_ops, n_ops - 2, 0.0);
            t3m->bbox[3] = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        }
        break;
    case BP_OP1('\''): {
        bp_mat t = {1.0, 0.0, 0.0, 1.0, 0.0, -gs->leading};
        gs->tlm = bp_mat_mul(t, gs->tlm);
        gs->tm = gs->tlm;
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_STR) {
            bp_draw_text_bytes(doc, arena, rc, fc, resources, base_ctm, num_threads, depth, gs,
                               tb->str_buf + ops[n_ops - 1].u.str.off,
                               ops[n_ops - 1].u.str.len, surf, NULL, NULL);
        }
        break;
    }
    case BP_OP1('"'):
        if (n_ops >= 3) {
            gs->word_space = bp_op_num(ops, n_ops, n_ops - 3, 0.0);
            gs->char_space = bp_op_num(ops, n_ops, n_ops - 2, 0.0);
            bp_mat t = {1.0, 0.0, 0.0, 1.0, 0.0, -gs->leading};
            gs->tlm = bp_mat_mul(t, gs->tlm);
            gs->tm = gs->tlm;
            if (ops[n_ops - 1].kind == TOK_STR) {
                bp_draw_text_bytes(doc, arena, rc, fc, resources, base_ctm, num_threads, depth, gs,
                                   tb->str_buf + ops[n_ops - 1].u.str.off,
                                   ops[n_ops - 1].u.str.len, surf, NULL, NULL);
            }
        }
        break;
    /* q, Q, cm, w handled in hot switch */
    case BP_OP1('J'):
        gs->line_cap = (int)bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        break;
    case BP_OP1('j'):
        gs->line_join = (int)bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        break;
    case BP_OP1('M'):
        gs->miter_limit = bp_op_num(ops, n_ops, n_ops - 1, 10.0);
        break;
    case BP_OP1('d'):
        if (n_ops >= 2 && ops[n_ops - 2].kind == TOK_ARRAY) {
            size_t st = ops[n_ops - 2].u.arr.start;
            size_t cnt = ops[n_ops - 2].u.arr.count;
            if (cnt > 16) cnt = 16;
            gs->dash_len = (int)cnt;
            for (size_t k = 0; k < cnt; k++) {
                gs->dash_arr[k] = (tb->arr_buf[st + k].kind == TOK_NUM) ? tb->arr_buf[st + k].u.num : 0.0;
            }
            gs->dash_phase = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        }
        break;
    case BP_OP2('g', 's'):
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
            bp_val *gsd = bp_res_lookup(rc, doc, arena, resources, "ExtGState", bp_op_name(tb, &ops[n_ops - 1]));
            if (gsd && gsd->type == BP_VAL_DICT) {
                bp_val *v;
                if ((v = bp_dict_get_resolved(doc, arena, gsd, "ca")) != NULL) {
                    gs->fill_alpha = (float)bp_clampd(bp_val_num(v, gs->fill_alpha), 0.0, 1.0);
                }
                if ((v = bp_dict_get_resolved(doc, arena, gsd, "CA")) != NULL) {
                    gs->stroke_alpha = (float)bp_clampd(bp_val_num(v, gs->stroke_alpha), 0.0, 1.0);
                }
                if ((v = bp_dict_get_resolved(doc, arena, gsd, "BM")) != NULL) {
                    if (v->type == BP_VAL_ARRAY) {
                        for (int k = 0; k < v->u.arr.len; k++) {
                            bp_val *item = bp_resolve(doc, arena, v->u.arr.items[k]);
                            bp_blend_mode cand = bp_parse_blend_mode(item);
                            if (cand != BP_BM_NORMAL || bp_val_is_name(item, "Normal") || bp_val_is_name(item, "Compatible")) {
                                gs->bm = cand;
                                break;
                            }
                        }
                    } else {
                        gs->bm = bp_parse_blend_mode(v);
                    }
                }
                if ((v = bp_dict_get_resolved(doc, arena, gsd, "SMask")) != NULL) {
                    if (bp_val_is_name(v, "None")) {
                        gs->smask_dict = NULL;
                    } else if (v->type == BP_VAL_DICT) {
                        gs->smask_dict = v;
                        gs->smask_ctm = gs->ctm;
                    }
                }
                if ((v = bp_dict_get_resolved(doc, arena, gsd, "LW")) != NULL) {
                    gs->line_width = bp_val_num(v, gs->line_width);
                }
                if ((v = bp_dict_get_resolved(doc, arena, gsd, "LC")) != NULL) {
                    gs->line_cap = (int)bp_val_int(v, gs->line_cap);
                }
                if ((v = bp_dict_get_resolved(doc, arena, gsd, "LJ")) != NULL) {
                    gs->line_join = (int)bp_val_int(v, gs->line_join);
                }
                if ((v = bp_dict_get_resolved(doc, arena, gsd, "ML")) != NULL) {
                    gs->miter_limit = bp_val_num(v, gs->miter_limit);
                }
            }
        }
        break;
    /* g, G, rg, RG handled in hot switch */
    case BP_OP1('k'):
        if (gs->lock_color) break;
        if (n_ops >= 4) {
            gs->fill_cs = BP_CS_CMYK;
            gs->fill_cs_obj = NULL;
            bp_cmyk_to_rgb(
                (float)bp_op_num(ops, n_ops, n_ops - 4, 0.0),
                (float)bp_op_num(ops, n_ops, n_ops - 3, 0.0),
                (float)bp_op_num(ops, n_ops, n_ops - 2, 0.0),
                (float)bp_op_num(ops, n_ops, n_ops - 1, 0.0),
                gs->fill_rgb);
        }
        break;
    case BP_OP1('K'):
        if (gs->lock_color) break;
        if (n_ops >= 4) {
            gs->stroke_cs = BP_CS_CMYK;
            gs->stroke_cs_obj = NULL;
            bp_cmyk_to_rgb(
                (float)bp_op_num(ops, n_ops, n_ops - 4, 0.0),
                (float)bp_op_num(ops, n_ops, n_ops - 3, 0.0),
                (float)bp_op_num(ops, n_ops, n_ops - 2, 0.0),
                (float)bp_op_num(ops, n_ops, n_ops - 1, 0.0),
                gs->stroke_rgb);
        }
        break;
    case BP_OP2('c', 's'):
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
            const char *cname = bp_op_name(tb, &ops[n_ops - 1]);
            if (strcmp(cname, "DeviceGray") == 0) { gs->fill_cs = BP_CS_GRAY; gs->fill_cs_obj = NULL; }
            else if (strcmp(cname, "DeviceRGB") == 0) { gs->fill_cs = BP_CS_RGB; gs->fill_cs_obj = NULL; }
            else if (strcmp(cname, "DeviceCMYK") == 0) { gs->fill_cs = BP_CS_CMYK; gs->fill_cs_obj = NULL; }
            else if (strcmp(cname, "Pattern") == 0) { gs->fill_cs = BP_CS_PATTERN; gs->fill_cs_obj = NULL; }
            else {
                bp_val *cs_val = bp_res_lookup(rc, doc, arena, resources, "ColorSpace", cname);
                gs->fill_cs = bp_classify_cs(doc, arena, cs_val, &gs->fill_cs_obj);
            }
            bp_set_cs_initial_color(doc, arena, fc, gs->fill_cs, gs->fill_cs_obj, gs->fill_rgb);
        }
        break;
    case BP_OP2('C', 'S'):
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
            const char *cname = bp_op_name(tb, &ops[n_ops - 1]);
            if (strcmp(cname, "DeviceGray") == 0) { gs->stroke_cs = BP_CS_GRAY; gs->stroke_cs_obj = NULL; }
            else if (strcmp(cname, "DeviceRGB") == 0) { gs->stroke_cs = BP_CS_RGB; gs->stroke_cs_obj = NULL; }
            else if (strcmp(cname, "DeviceCMYK") == 0) { gs->stroke_cs = BP_CS_CMYK; gs->stroke_cs_obj = NULL; }
            else if (strcmp(cname, "Pattern") == 0) { gs->stroke_cs = BP_CS_PATTERN; gs->stroke_cs_obj = NULL; }
            else {
                bp_val *cs_val = bp_res_lookup(rc, doc, arena, resources, "ColorSpace", cname);
                gs->stroke_cs = bp_classify_cs(doc, arena, cs_val, &gs->stroke_cs_obj);
            }
            bp_set_cs_initial_color(doc, arena, fc, gs->stroke_cs, gs->stroke_cs_obj, gs->stroke_rgb);
        }
        break;
    case BP_OP2('s', 'c'):
    case BP_OP3('s', 'c', 'n'):
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
            snprintf(gs->fill_pat_name, sizeof(gs->fill_pat_name), "%s", bp_op_name(tb, &ops[n_ops - 1]));
            if (n_ops > 1) {
                double comps[16];
                int nc = 0;
                for (int k = 0; k < n_ops - 1 && nc < 16; k++) {
                    if (ops[k].kind == TOK_NUM) comps[nc++] = ops[k].u.num;
                }
                if (nc > 0) bp_eval_color(doc, arena, fc, gs->fill_cs, gs->fill_cs_obj, comps, nc, gs->fill_rgb);
            }
        } else {
            double comps[16];
            int nc = 0;
            for (int k = 0; k < n_ops && nc < 16; k++) {
                if (ops[k].kind == TOK_NUM) comps[nc++] = ops[k].u.num;
            }
            bp_eval_color(doc, arena, fc, gs->fill_cs, gs->fill_cs_obj, comps, nc, gs->fill_rgb);
        }
        break;
    case BP_OP2('S', 'C'):
    case BP_OP3('S', 'C', 'N'):
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
            snprintf(gs->stroke_pat_name, sizeof(gs->stroke_pat_name), "%s", bp_op_name(tb, &ops[n_ops - 1]));
            if (n_ops > 1) {
                double comps[16];
                int nc = 0;
                for (int k = 0; k < n_ops - 1 && nc < 16; k++) {
                    if (ops[k].kind == TOK_NUM) comps[nc++] = ops[k].u.num;
                }
                if (nc > 0) bp_eval_color(doc, arena, fc, gs->stroke_cs, gs->stroke_cs_obj, comps, nc, gs->stroke_rgb);
            }
        } else {
            double comps[16];
            int nc = 0;
            for (int k = 0; k < n_ops && nc < 16; k++) {
                if (ops[k].kind == TOK_NUM) comps[nc++] = ops[k].u.num;
            }
            bp_eval_color(doc, arena, fc, gs->stroke_cs, gs->stroke_cs_obj, comps, nc, gs->stroke_rgb);
        }
        break;
    case BP_OP2('s', 'h'):
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
            bp_val *sh_val = bp_res_lookup(rc, doc, arena, resources, "Shading", bp_op_name(tb, &ops[n_ops - 1]));
            bp_render_shading(doc, arena, fc, sh_val, resources, gs->ctm, gs->smask_ctm,
                              gs->smask_dict, gs->clip_mask, gs->fill_alpha, gs->bm,
                              surf, num_threads, depth);
        }
        break;
    case BP_OP2('D', 'o'):
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
            bp_val *xobj = bp_res_lookup(rc, doc, arena, resources, "XObject", bp_op_name(tb, &ops[n_ops - 1]));
            if (xobj && xobj->type == BP_VAL_STREAM) {
                if (!bp_oc_xobject_on(doc, arena, xobj->u.stream.dict)) break;
                bp_val *sub = bp_dict_get_resolved(doc, arena, xobj->u.stream.dict, "Subtype");
                if (bp_val_is_name(sub, "Image")) {
                    bp_val *im_v = bp_dict_get_resolved(doc, arena, xobj->u.stream.dict, "ImageMask");
                    bool is_stencil_pat = (gs->fill_cs == BP_CS_PATTERN && gs->fill_pat_name[0] &&
                                           im_v && im_v->type == BP_VAL_BOOL && im_v->u.b);
                    if (is_stencil_pat) {
                        bp_val *pat_val = bp_res_lookup(rc, doc, arena, resources, "Pattern", gs->fill_pat_name);
                        if (pat_val) {
                            size_t npx = (size_t)surf->w * (size_t)surf->h;
                            uint8_t *mrgba = (uint8_t *)calloc(npx * 4u, 1u);
                            uint8_t *sclip = (uint8_t *)malloc(npx);
                            if (mrgba && sclip) {
                                bp_surface msurf = {surf->w, surf->h, NULL, false, mrgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
                                bp_render_image_xobject_fill(doc, arena, xobj, gs->ctm, 1.0f, BP_BM_NORMAL, &msurf, num_threads,
                                                             1.0f, 1.0f, 1.0f);
                                if (gs->clip_mask) {
                                    for (size_t i = 0; i < npx; i++) {
                                        sclip[i] = (uint8_t)(((unsigned)mrgba[i * 4u + 3u] * (unsigned)gs->clip_mask[i] + 127u) / 255u);
                                    }
                                } else {
                                    for (size_t i = 0; i < npx; i++) sclip[i] = mrgba[i * 4u + 3u];
                                }
                                free(mrgba);
                                mrgba = NULL;
                                bp_surface_ensure_bg(surf);
                                if (surf->rgba16 || surf->sbatch) bp_surface_flush_rgba16(surf);
                                if (pat_val->type == BP_VAL_STREAM) {
                                    int trc = -1;
                                    if (!gs->smask_dict) {
                                        trc = bp_render_tiling_pattern_fill(doc, arena, pat_val, gs->base_ctm, gs->ctm,
                                                                            0.0, 0.0, (double)surf->w, (double)surf->h, sclip,
                                                                            gs->fill_alpha, gs->bm, surf, num_threads);
                                    }
                                    if (trc != 0) {
                                        bp_render_tiling_pattern_general(doc, arena, fc, pat_val, resources, gs->base_ctm,
                                                                         0.0, 0.0, (double)surf->w, (double)surf->h, sclip,
                                                                         gs->smask_dict, gs->smask_ctm, gs->fill_rgb,
                                                                         gs->fill_alpha, gs->bm, surf, num_threads, depth);
                                    }
                                } else if (pat_val->type == BP_VAL_DICT) {
                                    int ptype = (int)bp_val_int(bp_dict_get_resolved(doc, arena, pat_val, "PatternType"), 0);
                                    if (ptype == 2) {
                                        bp_val *sh_val = bp_dict_get_resolved(doc, arena, pat_val, "Shading");
                                        bp_mat pmat = bp_mat_identity();
                                        bp_val *mval = bp_dict_get_resolved(doc, arena, pat_val, "Matrix");
                                        if (mval) bp_read_matrix(doc, arena, mval, &pmat);
                                        bp_mat sh_ctm = bp_mat_mul(pmat, gs->base_ctm);
                                        bp_render_shading(doc, arena, fc, sh_val, resources, sh_ctm, gs->smask_ctm,
                                                          gs->smask_dict, sclip, gs->fill_alpha, gs->bm, surf, num_threads, depth);
                                    }
                                }
                            }
                            free(mrgba);
                            free(sclip);
                        }
                    } else if (gs->clip_mask || gs->smask_dict) {
                        size_t npx = (size_t)surf->w * (size_t)surf->h;
                        bp_scratch_buf irbuf;
                        uint8_t *irgba = bp_scratch_calloc(npx * 4u, &irbuf);
                        if (irgba) {
                            bp_surface isurf = {surf->w, surf->h, NULL, false, irgba, NULL, 0, false, NULL, 1, 0u, 0, false, false};
                            bp_render_image_xobject_fill(doc, arena, xobj, gs->ctm, 1.0f, BP_BM_NORMAL, &isurf, num_threads,
                                                         gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2]);
                            if (gs->smask_dict) {
                                float *lum = bp_render_smask_lum(doc, arena, fc, gs->smask_dict, resources,
                                                                 gs->smask_ctm, gs->clip_mask, surf->w, surf->h,
                                                                 num_threads, depth);
                                bp_composite_surface(surf, &isurf, lum, gs->fill_alpha, gs->bm, num_threads);
                                free(lum);
                            } else {
                                bp_composite_surface_clip8(surf, &isurf, gs->clip_mask, gs->fill_alpha, gs->bm, num_threads);
                            }
                            bp_scratch_free(&irbuf);
                        }
                    } else {
                        bp_render_image_xobject_fill(doc, arena, xobj, gs->ctm, gs->fill_alpha, gs->bm, surf, num_threads,
                                                     gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2]);
                    }
                } else if (bp_val_is_name(sub, "Form")) {
                    if (xobj->u.stream.data_len == 0 && !bp_dict_get(xobj->u.stream.dict, "Group")) break;
                    bool fg_iso = false, fg_ko = false;
                    if (ko && !bp_form_group_props(doc, arena, xobj->u.stream.dict, &fg_iso, &fg_ko)) {
                        /* Plain forms inside a knockout group expose their painting
                         * operators as knockout elements of the enclosing group. */
                        bp_exec_ko_plain_form(doc, arena, xobj, resources, gs, ko, num_threads, depth);
                    } else if (bp_form_bbox_screen_bounds(doc, arena, xobj->u.stream.dict, gs->ctm,
                                                   surf->w, surf->h, NULL, NULL, NULL, NULL)) {
                        const float *lum = NULL;
                        float *owned_lum = NULL;
                        int sm_slot = -1;
                        if (gs->smask_dict) {
                            lum = bp_doc_smask_acquire(doc, arena, fc, gs->smask_dict, resources,
                                                       gs->smask_ctm, surf->w, surf->h, num_threads, depth, &sm_slot);
                            if (lum && sm_slot < 0) owned_lum = (float *)lum;
                            if (!lum) {
                                owned_lum = bp_render_smask_lum(doc, arena, fc, gs->smask_dict, resources,
                                                                gs->smask_ctm, NULL, surf->w, surf->h, num_threads, depth);
                                lum = owned_lum;
                            }
                        }
                        bp_render_form_xobject(doc, arena, xobj, resources, gs->ctm,
                                               lum, gs->clip_mask, gs->fill_alpha, gs->bm,
                                               surf, num_threads, depth, gs);
                        if (sm_slot >= 0) bp_doc_smask_release(doc, sm_slot);
                        free(owned_lum);
                    }
                }
            }
        }
        break;
    default:
        break;
    }
}

/* ==================== Compact Axis-Aligned Rectangle Batch ==================== */

typedef struct bp_dev_rect {
    float x0, y0, x1, y1;
} bp_dev_rect;

typedef struct bp_dev_rect16 {
    uint16_t x0, y0, x1, y1; /* Q12.4 fixed-point with +64.0f bias: [-64, 4031.9375] */
} bp_dev_rect16;

#define BP_RB_BIAS 64.0f
#define BP_RB_SCALE 16.0f
#define BP_RB_INV_SCALE (1.0f / 16.0f)

typedef struct bp_rect_batch {
    bp_dev_rect *rects;
    bp_dev_rect16 *rects16;
    bool use_f32;
    int surf_h;
    int len;
    int cap;
    bp_mat ctm;
} bp_rect_batch;

static void bp_rect_batch_promote_f32(bp_rect_batch *rb) {
    if (rb->use_f32) return;
    int cap = rb->cap > 0 ? rb->cap : 64;
    bp_dev_rect *nr = (bp_dev_rect *)malloc((size_t)cap * sizeof(bp_dev_rect));
    if (!nr) return;
    for (int i = 0; i < rb->len; i++) {
        bp_dev_rect16 q = rb->rects16[i];
        nr[i] = (bp_dev_rect){
            (float)q.x0 * BP_RB_INV_SCALE - BP_RB_BIAS,
            (float)q.y0 * BP_RB_INV_SCALE - BP_RB_BIAS,
            (float)q.x1 * BP_RB_INV_SCALE - BP_RB_BIAS,
            (float)q.y1 * BP_RB_INV_SCALE - BP_RB_BIAS
        };
    }
    free(rb->rects16);
    rb->rects16 = NULL;
    rb->rects = nr;
    rb->cap = cap;
    rb->use_f32 = true;
}

static void bp_rect_batch_grow(bp_rect_batch *rb) {
    int ncap = rb->cap ? (rb->cap >= 262144 ? rb->cap + (rb->cap >> 2) : rb->cap * 2) : 64;
    if (rb->use_f32) {
        bp_dev_rect *nr = (bp_dev_rect *)realloc(rb->rects, (size_t)ncap * sizeof(bp_dev_rect));
        if (!nr) return;
        rb->rects = nr;
    } else {
        bp_dev_rect16 *nr = (bp_dev_rect16 *)realloc(rb->rects16, (size_t)ncap * sizeof(bp_dev_rect16));
        if (!nr) return;
        rb->rects16 = nr;
    }
    rb->cap = ncap;
}

static inline void bp_rect_batch_push(bp_rect_batch *rb, float x0, float y0, float x1, float y1) {
    if (rb->surf_h > 0 && (y1 < -64.0f || y0 > (float)rb->surf_h + 64.0f)) {
        return;
    }
    if (!rb->use_f32 &&
        (x0 < -63.0f || y0 < -63.0f || x1 > 4030.0f || y1 > 4030.0f)) {
        bp_rect_batch_promote_f32(rb);
    }
    if (rb->len == rb->cap) {
        bp_rect_batch_grow(rb);
        if (rb->len == rb->cap) return;
    }
    if (rb->use_f32) {
        rb->rects[rb->len++] = (bp_dev_rect){x0, y0, x1, y1};
    } else {
        rb->rects16[rb->len++] = (bp_dev_rect16){
            (uint16_t)((x0 + BP_RB_BIAS) * BP_RB_SCALE + 0.5f),
            (uint16_t)((y0 + BP_RB_BIAS) * BP_RB_SCALE + 0.5f),
            (uint16_t)((x1 + BP_RB_BIAS) * BP_RB_SCALE + 0.5f),
            (uint16_t)((y1 + BP_RB_BIAS) * BP_RB_SCALE + 0.5f)
        };
    }
}

static inline void bp_rect_batch_get(const bp_rect_batch *rb, int i,
                                     float *x0, float *y0, float *x1, float *y1) {
    if (rb->use_f32) {
        const bp_dev_rect *r = &rb->rects[i];
        *x0 = r->x0; *y0 = r->y0; *x1 = r->x1; *y1 = r->y1;
    } else {
        bp_dev_rect16 q = rb->rects16[i];
        *x0 = (float)q.x0 * BP_RB_INV_SCALE - BP_RB_BIAS;
        *y0 = (float)q.y0 * BP_RB_INV_SCALE - BP_RB_BIAS;
        *x1 = (float)q.x1 * BP_RB_INV_SCALE - BP_RB_BIAS;
        *y1 = (float)q.y1 * BP_RB_INV_SCALE - BP_RB_BIAS;
    }
}

static void bp_rect_batch_flush_to_path(bp_rect_batch *rb, bp_path *path) {
    if (rb->len <= 0) return;
    bp_mat inv;
    if (bp_mat_invert(rb->ctm, &inv)) {
        for (int i = 0; i < rb->len; i++) {
            float rx0, ry0, rx1, ry1;
            bp_rect_batch_get(rb, i, &rx0, &ry0, &rx1, &ry1);
            double x0, y0, x1, y1;
            bp_mat_apply(inv, (double)rx0, (double)ry0, &x0, &y0);
            bp_mat_apply(inv, (double)rx1, (double)ry1, &x1, &y1);
            /* Normalise in user space, like bp_path_rect() does for `re`
             * operands: normalising device corners first reverses the winding
             * under a y-flipped CTM, so a later identical rectangle cancels
             * it in a non-zero fill. */
            double ux0 = x0 < x1 ? x0 : x1;
            double ux1 = x0 > x1 ? x0 : x1;
            double uy0 = y0 < y1 ? y0 : y1;
            double uy1 = y0 > y1 ? y0 : y1;
            bp_path_rect(path, ux0, uy0, ux1 - ux0, uy1 - uy0);
        }
    }
    rb->len = 0;
}

BP_ALWAYS_INLINE void bp_rect_batch_add_box_cov_band(uint16_t *cov, int w, int y_lo, int y_hi,
                                                     int cov_y0, float x0, float y0, float x1, float y1,
                                                     float weight) {
    if (x1 <= 0.0f || x0 >= (float)w || y1 <= (float)y_lo || y0 >= (float)y_hi || weight <= 0.0f) return;
    if (x0 < 0.0f) x0 = 0.0f;
    if (x1 > (float)w) x1 = (float)w;
    if (y0 < (float)y_lo) y0 = (float)y_lo;
    if (y1 > (float)y_hi) y1 = (float)y_hi;
    int ix0 = (int)x0;
    int iy0 = (int)y0;
    int ix1 = (int)x1;
    if ((float)ix1 < x1) ix1++;
    int iy1 = (int)y1;
    if ((float)iy1 < y1) iy1++;
    if (ix1 > w) ix1 = w;
    if (iy1 > y_hi) iy1 = y_hi;
    if (ix1 == ix0 + 1 && iy1 == iy0 + 1) {
        uint16_t *cell = cov + (size_t)(iy0 - cov_y0) * (size_t)w + (size_t)ix0;
        if (*cell < 65535u) {
            uint32_t add = (uint32_t)((x1 - x0) * (y1 - y0) * weight * 65535.0f + 0.5f);
            uint32_t sum = (uint32_t)*cell + add;
            *cell = sum > 65535u ? 65535u : (uint16_t)sum;
        }
        return;
    }
    for (int py = iy0; py < iy1; py++) {
        float cy0 = (float)py;
        float cy1 = cy0 + 1.0f;
        float oy = (y1 < cy1 ? y1 : cy1) - (y0 > cy0 ? y0 : cy0);
        if (oy <= 0.0f) continue;
        float wy = oy * weight * 65535.0f;
        uint16_t *row = cov + (size_t)(py - cov_y0) * (size_t)w;
        for (int px = ix0; px < ix1; px++) {
            if (row[px] == 65535u) continue;
            float cx0 = (float)px;
            float cx1 = cx0 + 1.0f;
            float ox = (x1 < cx1 ? x1 : cx1) - (x0 > cx0 ? x0 : cx0);
            if (ox <= 0.0f) continue;
            uint32_t add = (uint32_t)(ox * wy + 0.5f);
            uint32_t sum = (uint32_t)row[px] + add;
            row[px] = sum > 65535u ? 65535u : (uint16_t)sum;
        }
    }
}

static void bp_rect_batch_composite_band(bp_surface *surf, const uint8_t *clip_mask,
                                         const uint16_t *cov, int cov_y0, int y_lo, int y_hi,
                                         int x_lo, int x_hi,
                                         float r, float g, float b, float alpha) {
    int w = surf->w;
    if (x_lo < 0) x_lo = 0;
    if (x_hi > w) x_hi = w;
    if (x_lo >= x_hi || y_lo >= y_hi) return;
    const float inv65535 = 1.0f / 65535.0f;
    if (!surf->rgba && surf->rgba8_direct) {
        uint8_t *dst8 = surf->rgba8_direct;
        uint8_t r8 = bp_f32_to_u8(r), g8 = bp_f32_to_u8(g), b8 = bp_f32_to_u8(b);
        for (int py = y_lo; py < y_hi; py++) {
            size_t row_off = (size_t)py * (size_t)w;
            const uint16_t *crow = cov + (size_t)(py - cov_y0) * (size_t)w;
            for (int px = x_lo; px < x_hi; px++) {
                uint16_t cv = crow[px];
                if (cv == 0u) continue;
                size_t i = row_off + (size_t)px;
                float c = (float)cv * inv65535;
                if (clip_mask) {
                    uint8_t cm = clip_mask[i];
                    if (cm == 0) continue;
                    c *= (float)cm * (1.0f / 255.0f);
                }
                float sa = c * alpha;
                if (sa <= 0.0f) continue;
                uint8_t *d = dst8 + i * 4u;
                if (sa >= 0.9999f) {
                    d[0] = r8; d[1] = g8; d[2] = b8; d[3] = 255u;
                } else if (d[3] == 255u) {
                    float inv = 1.0f - sa;
                    float sa255 = sa * 255.0f;
                    d[0] = (uint8_t)(r * sa255 + (float)d[0] * inv + 0.5f);
                    d[1] = (uint8_t)(g * sa255 + (float)d[1] * inv + 0.5f);
                    d[2] = (uint8_t)(b * sa255 + (float)d[2] * inv + 0.5f);
                } else {
                    bp_composite_pixel(surf, (int)i, r, g, b, sa, BP_BM_NORMAL);
                }
            }
        }
        return;
    }
    float *dst = surf->rgba;
    for (int py = y_lo; py < y_hi; py++) {
        size_t row_off = (size_t)py * (size_t)w;
        const uint16_t *crow = cov + (size_t)(py - cov_y0) * (size_t)w;
        for (int px = x_lo; px < x_hi; px++) {
            uint16_t cv = crow[px];
            if (cv == 0u) continue;
            size_t i = row_off + (size_t)px;
            float c = (float)cv * inv65535;
            if (clip_mask) {
                uint8_t cm = clip_mask[i];
                if (cm == 0) continue;
                c *= (float)cm * (1.0f / 255.0f);
            }
            float sa = c * alpha;
            if (sa <= 0.0f) continue;
            float *d = dst + i * 4u;
            float da = d[3];
            if (sa >= 0.9999f) {
                d[0] = r; d[1] = g; d[2] = b; d[3] = 1.0f;
            } else {
                float inv = 1.0f - sa;
                float oa = sa + da * inv;
                if (oa > 1e-7f) {
                    float inv_oa = 1.0f / oa;
                    d[0] = (r * sa + d[0] * da * inv) * inv_oa;
                    d[1] = (g * sa + d[1] * da * inv) * inv_oa;
                    d[2] = (b * sa + d[2] * da * inv) * inv_oa;
                    d[3] = oa;
                }
            }
        }
    }
}

typedef struct bp_rb_band_task {
    const bp_rect_batch *rb;
    bp_surface          *surf;
    const uint8_t       *clip_mask;
    uint16_t            *cov;
    int                  cov_y0;
    int                  cov_y1;
    int                  y_lo;
    int                  y_hi;
    int                  x_lo;
    int                  x_hi;
    float                r, g, b, alpha;
    float                half_w;
    bool                 is_stroke;
} bp_rb_band_task;

static BP_NOINLINE void bp_rb_band_fill_r16(const bp_dev_rect16 * restrict rq, int len,
                                            uint16_t * restrict cov, int w, int cov_y0, int y_lo, int y_hi,
                                            uint16_t q_lo, uint16_t q_hi) {
    for (int i = 0; i < len; i++) {
        bp_dev_rect16 q = rq[i];
        if (q.y1 < q_lo || q.y0 > q_hi) continue;
        float x0 = (float)q.x0 * BP_RB_INV_SCALE - BP_RB_BIAS;
        float y0 = (float)q.y0 * BP_RB_INV_SCALE - BP_RB_BIAS;
        float x1 = (float)q.x1 * BP_RB_INV_SCALE - BP_RB_BIAS;
        float y1 = (float)q.y1 * BP_RB_INV_SCALE - BP_RB_BIAS;
        bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, x0, y0, x1, y1, 1.0f);
    }
}

static BP_NOINLINE void bp_rb_band_stroke_r16(const bp_dev_rect16 * restrict rq, int len,
                                              uint16_t * restrict cov, int w, int cov_y0, int y_lo, int y_hi,
                                              uint16_t q_lo, uint16_t q_hi, float hw) {
    float two_hw = 2.0f * hw;
    for (int i = 0; i < len; i++) {
        bp_dev_rect16 q = rq[i];
        if (q.y1 < q_lo || q.y0 > q_hi) continue;
        float x0 = (float)q.x0 * BP_RB_INV_SCALE - BP_RB_BIAS;
        float y0 = (float)q.y0 * BP_RB_INV_SCALE - BP_RB_BIAS;
        float x1 = (float)q.x1 * BP_RB_INV_SCALE - BP_RB_BIAS;
        float y1 = (float)q.y1 * BP_RB_INV_SCALE - BP_RB_BIAS;
        bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, x0 - hw, y0 - hw, x1 + hw, y0 + hw, 1.0f);
        bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, x0 - hw, y1 - hw, x1 + hw, y1 + hw, 1.0f);
        if (y1 - y0 > two_hw) {
            bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, x0 - hw, y0 + hw, x0 + hw, y1 - hw, 1.0f);
            bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, x1 - hw, y0 + hw, x1 + hw, y1 - hw, 1.0f);
        }
    }
}

static BP_NOINLINE void bp_rb_band_fill_f32(const bp_dev_rect * restrict rf, int len,
                                            uint16_t * restrict cov, int w, int cov_y0, int y_lo, int y_hi,
                                            float fy_lo, float fy_hi) {
    for (int i = 0; i < len; i++) {
        const bp_dev_rect *r = &rf[i];
        if (r->y1 <= fy_lo || r->y0 >= fy_hi) continue;
        bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, r->x0, r->y0, r->x1, r->y1, 1.0f);
    }
}

static BP_NOINLINE void bp_rb_band_stroke_f32(const bp_dev_rect * restrict rf, int len,
                                              uint16_t * restrict cov, int w, int cov_y0, int y_lo, int y_hi,
                                              float fy_lo, float fy_hi, float hw) {
    float two_hw = 2.0f * hw;
    for (int i = 0; i < len; i++) {
        const bp_dev_rect *r = &rf[i];
        if (r->y1 <= fy_lo || r->y0 >= fy_hi) continue;
        float x0 = r->x0, y0 = r->y0, x1 = r->x1, y1 = r->y1;
        bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, x0 - hw, y0 - hw, x1 + hw, y0 + hw, 1.0f);
        bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, x0 - hw, y1 - hw, x1 + hw, y1 + hw, 1.0f);
        if (y1 - y0 > two_hw) {
            bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, x0 - hw, y0 + hw, x0 + hw, y1 - hw, 1.0f);
            bp_rect_batch_add_box_cov_band(cov, w, y_lo, y_hi, cov_y0, x1 - hw, y0 + hw, x1 + hw, y1 - hw, 1.0f);
        }
    }
}

static void *bp_rb_band_worker(void *arg) {
    bp_rb_band_task *t = (bp_rb_band_task *)arg;
    const bp_rect_batch *rb = t->rb;
    uint16_t *cov = t->cov;
    int w = t->surf->w;
    int cov_y0 = t->cov_y0;
    int y_lo = t->y_lo;
    int y_hi = t->y_hi;
    if (y_lo < cov_y0) y_lo = cov_y0;
    if (y_hi > t->cov_y1) y_hi = t->cov_y1;
    if (y_lo >= y_hi) return NULL;
    float hw = t->half_w;
    float fy_lo = (float)y_lo - hw;
    float fy_hi = (float)y_hi + hw;
    int len = rb->len;

    if (!rb->use_f32) {
        float qlo_f = (fy_lo + BP_RB_BIAS) * BP_RB_SCALE - 1.0f;
        float qhi_f = (fy_hi + BP_RB_BIAS) * BP_RB_SCALE + 1.0f;
        uint16_t q_lo = qlo_f <= 0.0f ? 0u : (qlo_f >= 65535.0f ? 65535u : (uint16_t)qlo_f);
        uint16_t q_hi = qhi_f <= 0.0f ? 0u : (qhi_f >= 65535.0f ? 65535u : (uint16_t)qhi_f);
        if (!t->is_stroke) {
            bp_rb_band_fill_r16(rb->rects16, len, cov, w, cov_y0, y_lo, y_hi, q_lo, q_hi);
        } else {
            bp_rb_band_stroke_r16(rb->rects16, len, cov, w, cov_y0, y_lo, y_hi, q_lo, q_hi, hw);
        }
    } else {
        if (!t->is_stroke) {
            bp_rb_band_fill_f32(rb->rects, len, cov, w, cov_y0, y_lo, y_hi, fy_lo, fy_hi);
        } else {
            bp_rb_band_stroke_f32(rb->rects, len, cov, w, cov_y0, y_lo, y_hi, fy_lo, fy_hi, hw);
        }
    }

    bp_rect_batch_composite_band(t->surf, t->clip_mask, cov, cov_y0, y_lo, y_hi,
                                 t->x_lo, t->x_hi,
                                 t->r, t->g, t->b, t->alpha);
    return NULL;
}

static bool bp_rect_batch_dispatch(const bp_rect_batch *rb, bp_surface *surf,
                                   const uint8_t *clip_mask, float r, float g, float b, float alpha,
                                   float half_w, bool is_stroke, int num_threads) {
    if (surf->rgba16 || surf->sbatch) bp_surface_flush_rgba16(surf);
    size_t npx = (size_t)surf->w * (size_t)surf->h;

    /* An opaque, unclipped batch made of one rectangle that covers the whole
     * destination is just a solid background: skip coverage and blending. */
    if (!is_stroke && !clip_mask && alpha >= 0.9999f && rb->len == 1 &&
        surf->rgba8_direct && !surf->premul) {
        float x0, y0, x1, y1;
        bp_rect_batch_get(rb, 0, &x0, &y0, &x1, &y1);
        if (x0 <= 0.0f && y0 <= 0.0f && x1 >= (float)surf->w && y1 >= (float)surf->h) {
            uint8_t r8 = bp_f32_to_u8(r), g8 = bp_f32_to_u8(g), b8 = bp_f32_to_u8(b);
            uint32_t px = (uint32_t)r8 | ((uint32_t)g8 << 8) | ((uint32_t)b8 << 16) | 0xFF000000u;
            int fill_nt = num_threads;
            if (surf->pending_bg) {
                surf->pending_bg = false;
                if (npx >= (8u << 20) && fill_nt > 2) fill_nt = 2;
            }
            bp_fill_pixels_parallel(surf->rgba8_direct, npx, px, fill_nt);
            /* Every pixel now has alpha 255; the final background flatten
             * has nothing left to do. */
            surf->all_opaque = true;
            return true;
        }
    }
    bp_surface_ensure_bg(surf);

    /* Fast path for a single small fill rectangle (e.g. millions of tiny squares
     * in helipuerto): composite directly onto the 1..16 covered pixels without
     * allocating a row coverage buffer or scanning the page width. */
    if (!is_stroke && rb->len == 1 && !surf->rgba && surf->rgba8_direct && !surf->premul) {
        float x0, y0, x1, y1;
        bp_rect_batch_get(rb, 0, &x0, &y0, &x1, &y1);
        if (x1 <= 0.0f || x0 >= (float)surf->w || y1 <= 0.0f || y0 >= (float)surf->h) return true;
        if (x0 < 0.0f) x0 = 0.0f;
        if (x1 > (float)surf->w) x1 = (float)surf->w;
        if (y0 < 0.0f) y0 = 0.0f;
        if (y1 > (float)surf->h) y1 = (float)surf->h;
        int ix0 = (int)x0, iy0 = (int)y0;
        int ix1 = (int)x1; if ((float)ix1 < x1) ix1++;
        int iy1 = (int)y1; if ((float)iy1 < y1) iy1++;
        if (ix1 > surf->w) ix1 = surf->w;
        if (iy1 > surf->h) iy1 = surf->h;
        if (ix1 - ix0 <= 4 && iy1 - iy0 <= 4) {
            uint8_t *dst8 = surf->rgba8_direct;
            uint8_t r8 = bp_f32_to_u8(r), g8 = bp_f32_to_u8(g), b8 = bp_f32_to_u8(b);
            for (int py = iy0; py < iy1; py++) {
                float cy0 = (float)py, cy1 = cy0 + 1.0f;
                float oy = (y1 < cy1 ? y1 : cy1) - (y0 > cy0 ? y0 : cy0);
                if (oy <= 0.0f) continue;
                size_t row_off = (size_t)py * (size_t)surf->w;
                for (int px = ix0; px < ix1; px++) {
                    float cx0 = (float)px, cx1 = cx0 + 1.0f;
                    float ox = (x1 < cx1 ? x1 : cx1) - (x0 > cx0 ? x0 : cx0);
                    if (ox <= 0.0f) continue;
                    size_t i = row_off + (size_t)px;
                    uint32_t cv = (uint32_t)(ox * oy * 65535.0f + 0.5f);
                    if (cv == 0u) continue;
                    if (cv > 65535u) cv = 65535u;
                    float c = (float)cv * (1.0f / 65535.0f);
                    if (clip_mask) {
                        uint8_t cm = clip_mask[i];
                        if (cm == 0) continue;
                        c *= (float)cm * (1.0f / 255.0f);
                    }
                    float sa = c * alpha;
                    if (sa <= 0.0f) continue;
                    uint8_t *d = dst8 + i * 4u;
                    if (sa >= 0.9999f) {
                        d[0] = r8; d[1] = g8; d[2] = b8; d[3] = 255u;
                    } else if (d[3] == 255u) {
                        float inv = 1.0f - sa;
                        float sa255 = sa * 255.0f;
                        d[0] = (uint8_t)(r * sa255 + (float)d[0] * inv + 0.5f);
                        d[1] = (uint8_t)(g * sa255 + (float)d[1] * inv + 0.5f);
                        d[2] = (uint8_t)(b * sa255 + (float)d[2] * inv + 0.5f);
                    } else {
                        bp_composite_pixel(surf, (int)i, r, g, b, sa, BP_BM_NORMAL);
                    }
                }
            }
            return true;
        }
    }

    /* Coverage is only written and read on rows the batch can reach.
     * Bounding the zeroed buffer to those rows avoids touching a full-page
     * coverage plane for small vector fills and keeps the temporary small. */
    float bx_lo = (float)surf->w, bx_hi = 0.0f;
    float by_lo = (float)surf->h, by_hi = 0.0f;
    float pad = is_stroke ? half_w : 0.0f;
    for (int i = 0; i < rb->len; i++) {
        float x0, y0, x1, y1;
        bp_rect_batch_get(rb, i, &x0, &y0, &x1, &y1);
        /* A stroke reaches half_w past the rectangle, so a rectangle outside
         * the surface can still paint inside it: test the expanded box. */
        if (x1 + pad <= 0.0f || x0 - pad >= (float)surf->w ||
            y1 + pad <= 0.0f || y0 - pad >= (float)surf->h) continue;
        if (x0 - pad < bx_lo) bx_lo = x0 - pad;
        if (x1 + pad > bx_hi) bx_hi = x1 + pad;
        if (y0 - pad < by_lo) by_lo = y0 - pad;
        if (y1 + pad > by_hi) by_hi = y1 + pad;
    }
    if (bx_lo < 0.0f) bx_lo = 0.0f;
    if (bx_hi > (float)surf->w) bx_hi = (float)surf->w;
    if (by_lo < 0.0f) by_lo = 0.0f;
    if (by_hi > (float)surf->h) by_hi = (float)surf->h;
    int bx0 = (int)floorf(bx_lo);
    int bx1 = (int)ceilf(bx_hi);
    int by0 = (int)floorf(by_lo);
    int by1 = (int)ceilf(by_hi);
    if (bx0 < 0) bx0 = 0;
    if (bx1 > surf->w) bx1 = surf->w;
    if (by0 < 0) by0 = 0;
    if (by1 > surf->h) by1 = surf->h;
    if (bx0 >= bx1 || by0 >= by1) return true;
    size_t band_px = (size_t)surf->w * (size_t)(by1 - by0);
    uint16_t *cov = (uint16_t *)calloc(band_px, sizeof(uint16_t));
    if (!cov) return false;

    int nt = (rb->len >= 16384 && num_threads >= 2 && surf->h >= 32) ? num_threads : 1;
    if (nt > 16) nt = 16;
    if (nt == 1) {
        bp_rb_band_task task = { rb, surf, clip_mask, cov, by0, by1, by0, by1, bx0, bx1, r, g, b, alpha, half_w, is_stroke };
        bp_rb_band_worker(&task);
    } else {
        bp_rb_band_task tasks[16];
        for (int t = 0; t < nt; t++) {
            int tlo = (surf->h * t) / nt, thi = (surf->h * (t + 1)) / nt;
            if (thi <= by0 || tlo >= by1) { tlo = by0; thi = by0; }
            else { if (tlo < by0) tlo = by0; if (thi > by1) thi = by1; }
            tasks[t] = (bp_rb_band_task){
                rb, surf, clip_mask, cov,
                by0, by1, tlo, thi, bx0, bx1,
                r, g, b, alpha, half_w, is_stroke
            };
        }
        bp_pool_run_range(nt, bp_rb_band_worker, tasks, sizeof(tasks[0]));
    }
    free(cov);
    return true;
}

static bool bp_rect_batch_paint_fill(const bp_rect_batch *rb, const bp_gstate *gs,
                                     bp_surface *surf, int num_threads) {
    if (rb->len <= 0 || gs->fill_cs == BP_CS_PATTERN || gs->smask_dict != NULL || gs->bm != BP_BM_NORMAL) {
        return false;
    }
    if (surf->sbatch) bp_surface_flush_sbatch(surf, surf->sbatch_threads);
    if (rb->len == 1 && gs->fill_alpha >= 1.0f && !surf->rgba && !surf->rgba16 &&
        !surf->premul && surf->rgba8_direct) {
        float x0, y0, x1, y1;
        bp_rect_batch_get(rb, 0, &x0, &y0, &x1, &y1);
        if (x0 <= 0.0f && y0 <= 0.0f && x1 >= (float)surf->w && y1 >= (float)surf->h) {
            uint8_t col[4] = {
                bp_f32_to_u8(gs->fill_rgb[0]),
                bp_f32_to_u8(gs->fill_rgb[1]),
                bp_f32_to_u8(gs->fill_rgb[2]),
                255u
            };
            uint32_t px32;
            memcpy(&px32, col, 4);
            size_t npx = (size_t)surf->w * (size_t)surf->h;
            uint8_t *dst = surf->rgba8_direct;
            const uint8_t *cm = gs->clip_mask;
            if (!cm) {
                if (surf->pending_bg) {
                    surf->pending_bg_px = px32;
                    surf->pending_bg_threads = num_threads;
                    surf->all_opaque = true;
                    return true;
                }
                bp_fill_pixels_parallel(dst, npx, px32, num_threads);
                surf->all_opaque = true;
                return true;
            }
            bp_surface_ensure_bg(surf);
            uint32_t *d32 = (uint32_t *)dst;
            size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
            uint32x4_t vpx = vdupq_n_u32(px32);
            for (; i + 16u <= npx; i += 16u) {
                uint8x16_t vm = vld1q_u8(cm + i);
                if (vmaxvq_u8(vm) == 0u) continue;
                if (vminvq_u8(vm) == 255u) {
                    vst1q_u32(d32 + i, vpx);
                    vst1q_u32(d32 + i + 4u, vpx);
                    vst1q_u32(d32 + i + 8u, vpx);
                    vst1q_u32(d32 + i + 12u, vpx);
                    continue;
                }
                for (size_t k = i; k < i + 16u; k++) {
                    uint8_t m = cm[k];
                    if (m == 0u) continue;
                    if (m == 255u) {
                        d32[k] = px32;
                    } else {
                        uint8_t *p = dst + k * 4u;
                        unsigned inv = 255u - (unsigned)m;
                        p[0] = (uint8_t)(((unsigned)col[0] * m + (unsigned)p[0] * inv + 127u) / 255u);
                        p[1] = (uint8_t)(((unsigned)col[1] * m + (unsigned)p[1] * inv + 127u) / 255u);
                        p[2] = (uint8_t)(((unsigned)col[2] * m + (unsigned)p[2] * inv + 127u) / 255u);
                        p[3] = 255u;
                    }
                }
            }
#endif
            for (; i < npx; i++) {
                uint8_t m = cm[i];
                if (m == 0u) continue;
                if (m == 255u) {
                    d32[i] = px32;
                } else {
                    uint8_t *p = dst + i * 4u;
                    unsigned inv = 255u - (unsigned)m;
                    p[0] = (uint8_t)(((unsigned)col[0] * m + (unsigned)p[0] * inv + 127u) / 255u);
                    p[1] = (uint8_t)(((unsigned)col[1] * m + (unsigned)p[1] * inv + 127u) / 255u);
                    p[2] = (uint8_t)(((unsigned)col[2] * m + (unsigned)p[2] * inv + 127u) / 255u);
                    p[3] = 255u;
                }
            }
            return true;
        }
    }
    return bp_rect_batch_dispatch(rb, surf, gs->clip_mask,
                                  gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2], gs->fill_alpha,
                                  0.0f, false, num_threads);
}

static bool bp_rect_batch_paint_stroke(const bp_rect_batch *rb, const bp_gstate *gs,
                                       bp_surface *surf, int num_threads) {
    if (rb->len <= 0 || gs->dash_len > 0 || gs->smask_dict != NULL || gs->bm != BP_BM_NORMAL) {
        return false;
    }
    if (surf->sbatch) bp_surface_flush_sbatch(surf, surf->sbatch_threads);
    double scale = bp_mat_scale(gs->ctm);
    double lw_px = gs->line_width * scale;
    if (lw_px <= 0.0) lw_px = 0.5;
    float eff_alpha = gs->stroke_alpha;
    float half_w = (float)(lw_px * 0.5);
    if (half_w < 0.25f) {
        eff_alpha *= (float)(lw_px / 0.5);
        half_w = 0.25f;
    }
    if (eff_alpha <= 1e-6f) return true;
    return bp_rect_batch_dispatch(rb, surf, gs->clip_mask,
                                  gs->stroke_rgb[0], gs->stroke_rgb[1], gs->stroke_rgb[2], eff_alpha,
                                  half_w, true, num_threads);
}

/* ==================== Content Stream Interpreter ==================== */

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static inline bool bp_swar_is_4_digits(const uint8_t *q, uint32_t *sub_out) {
    uint32_t w;
    memcpy(&w, q, 4);
    uint32_t sub = w - 0x30303030u;
    uint32_t add = w + 0x46464646u;
    if (((w | sub | add) & 0x80808080u) != 0u) return false;
    *sub_out = sub;
    return true;
}

static inline uint32_t bp_swar_val_4_digits(uint32_t sub) {
    uint32_t t = ((sub & 0x00FF00FFu) * 10u) + ((sub >> 8) & 0x00FF00FFu);
    return ((t & 0xFFFFu) * 100u) + (t >> 16);
}
#endif

static int bp_exec_content_stream_impl(bp_doc *doc, bp_arena *arena,
                                       bp_content_reader *cr,
                                       const uint8_t *stream_data, size_t stream_len,
                                       const bp_val *resources, bp_mat base_ctm,
                                       bp_surface *surf_in, int num_threads, int depth,
                                       const bp_gstate *seed_gs, bp_t3_metrics *t3m,
                                       bp_ko_ctx *ko) {
    if (!doc || !surf_in || (!surf_in->rgba && !surf_in->rgba8_direct)) return -1;
    bp_surface *surf = surf_in; /* may be redirected to the knockout element scratch surface */
    if (depth >= 48) return 0;
    if (!cr && (!stream_data || stream_len == 0)) return 0;

    bp_gstate gs_stack[BP_MAX_GSTATE];
    int gs_top = 0;
    if (seed_gs) {
        /* Type 3 CharProc: inherit the graphics state that was current at the
         * text-showing operator (colours, alpha, line parameters, soft mask, clip),
         * only the CTM is replaced by the caller's glyph-space matrix. */
        gs_stack[0] = *seed_gs;
        gs_stack[0].clip_owned = false;        /* caller's clip mask is shared, never freed here */
        gs_stack[0].text_clip = NULL;          /* a CharProc cannot add to the caller's text clip */
        gs_stack[0].text_clip_owned = false;
        gs_stack[0].type3_budget = seed_gs->type3_budget;
    } else {
        bp_gstate_init_default(&gs_stack[0], base_ctm);
    }

    bp_path path;
    bp_path_init(&path);
    bp_rect_batch rbatch;
    memset(&rbatch, 0, sizeof(rbatch));
    rbatch.surf_h = surf->h;
    double stag_x[16], stag_y[16];
    int stag_n = 0;
    bp_mat flat_ctm = {0};
    double cached_flat = -1.0;
    bool stag_closed = false;
    int pending_clip = 0;
    bp_oc_state oc;
    memset(&oc, 0, sizeof(oc));

#define BP_FLUSH_STAG() do { \
    if (stag_n > 0) { \
        bp_path_move(&path, stag_x[0], stag_y[0]); \
        for (int _sk = 1; _sk < stag_n; _sk++) bp_path_line(&path, stag_x[_sk], stag_y[_sk]); \
        if (stag_closed) bp_path_close(&path); \
        stag_n = 0; \
        stag_closed = false; \
    } \
} while (0)

    bp_op_val ops[BP_MAX_OPS];
    int n_ops = 0;

    /* Knockout element scratch surface (allocated on first painting operator). */
    bp_surface ko_tmp;
    memset(&ko_tmp, 0, sizeof(ko_tmp));
    bool ko_tmp_ready = false;
    bool ko_pending = false;
    float ko_pending_ca = 1.0f;
    bp_blend_mode ko_pending_bm = BP_BM_NORMAL;

    bp_tok_buf tb;
    bp_tok_buf_init(&tb);

    bp_res_cache rc;
    memset(&rc, 0, sizeof(rc));

    bp_func_cache fc;
    memset(&fc, 0, sizeof(fc));

    const uint8_t *p;
    const uint8_t *end;
    if (cr) {
        p = cr->buf;
        end = cr->buf;
        bp_cr_refill(cr, &p, &end);
    } else {
        p = stream_data;
        end = stream_data + stream_len;
    }
    const uint8_t *safe_end = (cr && !cr->eof && (size_t)(end - p) > BP_CR_REFILL_THRESH)
                              ? (end - BP_CR_REFILL_THRESH) : end;
    const uint8_t *fast_end = ((size_t)(safe_end - p) > 64u) ? (safe_end - 64u) : p;
    char op[32];

    for (;;) {
        uint32_t op_code = 0;
        if (p < fast_end && (*p == ' ' || *p == '\n')) p++;
        while (p < fast_end && (bp_cc[*p] & BP_CC_WS)) p++;
        if (p < fast_end) {
            uint8_t c = *p;
            if (bp_cc[c] & BP_CC_NUM0) {
                static const double inv_pow10[19] = {
                    1.0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7, 1e-8, 1e-9,
                    1e-10, 1e-11, 1e-12, 1e-13, 1e-14, 1e-15, 1e-16, 1e-17, 1e-18
                };
                static const uint64_t pow10_u64[16] = {
                    1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL,
                    100000000ULL, 1000000000ULL, 10000000000ULL, 100000000000ULL,
                    1000000000000ULL, 10000000000000ULL, 100000000000000ULL, 1000000000000000ULL
                };
                /* p < fast_end guarantees >= 65 bytes remain before end */
                const uint8_t *q = p;
                int neg = 0;
                if (*q == '-') { neg = 1; q++; }
                else if (*q == '+') { q++; }
                const uint8_t *istart = q;
                uint64_t int_part = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                uint32_t sw_sub;
                if (bp_swar_is_4_digits(q, &sw_sub)) {
                    int_part = bp_swar_val_4_digits(sw_sub);
                    q += 4;
                }
#endif
                const uint8_t *ilim = istart + 19;
                while ((unsigned)(*q - '0') < 10u && q < ilim) {
                    int_part = int_part * 10u + (uint64_t)(*q - '0');
                    q++;
                }
                size_t idig = (size_t)(q - istart);
                if (idig <= 18u) {
                    double val;
                    size_t fdig = 0;
                    if (*q == '.') {
                        q++;
                        const uint8_t *fstart = q;
                        uint64_t frac_int = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                        if (bp_swar_is_4_digits(q, &sw_sub)) {
                            frac_int = bp_swar_val_4_digits(sw_sub);
                            q += 4;
                        }
#endif
                        const uint8_t *flim = fstart + 19;
                        while ((unsigned)(*q - '0') < 10u && q < flim) {
                            frac_int = frac_int * 10u + (uint64_t)(*q - '0');
                            q++;
                        }
                        fdig = (size_t)(q - fstart);
                        if (fdig > 18u) goto slow_tok;
                        if (idig + fdig <= 15u) {
                            uint64_t mant = int_part * pow10_u64[fdig] + frac_int;
                            val = (double)mant * inv_pow10[fdig];
                        } else {
                            val = (double)int_part + (double)frac_int * inv_pow10[fdig];
                        }
                    } else {
                        val = (double)int_part;
                    }
                    if ((idig + fdig) > 0 && (bp_cc[*q] & BP_CC_STOP)) {
                        if (n_ops < BP_MAX_OPS) {
                            ops[n_ops].kind = TOK_NUM;
                            ops[n_ops].u.num = neg ? -val : val;
                            n_ops++;
                        }
                        p = q;
                        continue;
                    }
                }
            } else if (!(bp_cc[c] & BP_CC_DELIM)) {
                uint8_t c1 = p[1];
                if (bp_cc[c1] & BP_CC_STOP) {
                    p += 1;
                    op_code = (uint32_t)c;
                    goto dispatch_op;
                }
                uint8_t c2 = p[2];
                if (bp_cc[c2] & BP_CC_STOP) {
                    p += 2;
                    op_code = (uint32_t)c | ((uint32_t)c1 << 8);
                    goto dispatch_op;
                }
                if (bp_cc[p[3]] & BP_CC_STOP) {
                    p += 3;
                    op_code = (uint32_t)c | ((uint32_t)c1 << 8) | ((uint32_t)c2 << 16);
                    goto dispatch_op;
                }
            } else if (c == '/') {
                const uint8_t *q = p + 1;
                const uint8_t *qlim = p + 48;
                while (q < qlim && !(bp_cc[*q] & BP_CC_STOP) && *q != '#') q++;
                if (q < qlim && *q != '#') {
                    size_t n = (size_t)(q - (p + 1));
                    if (tb.str_len + n + 1 <= tb.str_cap && n_ops < BP_MAX_OPS) {
                        size_t off = tb.str_len;
                        memcpy(tb.str_buf + off, p + 1, n);
                        tb.str_buf[off + n] = '\0';
                        tb.str_len += n + 1;
                        ops[n_ops].kind = TOK_NAME;
                        ops[n_ops].u.str.off = off;
                        ops[n_ops].u.str.len = n;
                        n_ops++;
                        p = q;
                        continue;
                    }
                }
            } else if (c == '(') {
                const uint8_t *q = p + 1;
                const uint8_t *qlim = p + 56;
                while (q < qlim && *q != ')' && *q != '(' && *q != '\\' && *q != '\r') q++;
                if (q < qlim && *q == ')') {
                    size_t n = (size_t)(q - (p + 1));
                    if (tb.str_len + n <= tb.str_cap && n_ops < BP_MAX_OPS) {
                        size_t off = tb.str_len;
                        if (n > 0) memcpy(tb.str_buf + off, p + 1, n);
                        tb.str_len += n;
                        ops[n_ops].kind = TOK_STR;
                        ops[n_ops].u.str.off = off;
                        ops[n_ops].u.str.len = n;
                        n_ops++;
                        p = q + 1;
                        continue;
                    }
                }
            } else if (c == '[') {
                /* Fast path for simple single-string arrays like [(text)] */
                const uint8_t *q = p + 1;
                const uint8_t *qlim = p + 62;
                while (q < qlim && (bp_cc[*q] & BP_CC_WS)) q++;
                if (q < qlim && *q == '(') {
                    const uint8_t *s0 = q + 1;
                    const uint8_t *s1 = s0;
                    while (s1 < qlim && *s1 != ')' && *s1 != '(' && *s1 != '\\' && *s1 != '\r') s1++;
                    if (s1 < qlim && *s1 == ')') {
                        const uint8_t *r = s1 + 1;
                        while (r < qlim && (bp_cc[*r] & BP_CC_WS)) r++;
                        if (r < qlim && *r == ']') {
                            size_t n = (size_t)(s1 - s0);
                            if (tb.str_len + n <= tb.str_cap && tb.arr_len + 1 <= tb.arr_cap && n_ops < BP_MAX_OPS) {
                                size_t soff = tb.str_len;
                                if (n > 0) memcpy(tb.str_buf + soff, s0, n);
                                tb.str_len += n;
                                size_t aidx = tb.arr_len++;
                                tb.arr_buf[aidx].kind = TOK_STR;
                                tb.arr_buf[aidx].u.str.off = soff;
                                tb.arr_buf[aidx].u.str.len = n;
                                ops[n_ops].kind = TOK_ARRAY;
                                ops[n_ops].u.arr.start = aidx;
                                ops[n_ops].u.arr.count = 1;
                                n_ops++;
                                p = r + 1;
                                continue;
                            }
                        }
                    }
                }
            }
        }

    slow_tok:;
        bp_op_val tok = bp_next_token_cr(&p, &end, cr, &tb, op);
        safe_end = (cr && !cr->eof && (size_t)(end - p) > BP_CR_REFILL_THRESH)
                   ? (end - BP_CR_REFILL_THRESH) : end;
        fast_end = ((size_t)(safe_end - p) > 64u) ? (safe_end - 64u) : p;
        if (tok.kind == TOK_NONE) break;
        if (tok.kind != TOK_OP) {
            if (n_ops < BP_MAX_OPS) {
                ops[n_ops++] = tok;
            }
            continue;
        }
        op_code = tok.op_code;

    dispatch_op:;
        if (ko_pending) {
            /* Finish the previous knockout element before any further operator. */
            surf = surf_in;
            if (ko_tmp.sbatch) bp_surface_flush_sbatch(&ko_tmp, num_threads);
            bp_knockout_composite(ko->group, &ko_tmp, ko->backdrop, ko_pending_ca, ko_pending_bm,
                                  ko->clip, num_threads);
            ko_pending = false;
        }
        if (oc.skip > 0 && op_code == BP_OP2('B', 'I')) {
            /* A hidden sequence may hold an inline image whose binary data
             * looks like operators; consume it whole before resuming the
             * token scan up to the matching EMC. */
            bp_skip_inline_image(&p, &end, cr);
            safe_end = (cr && !cr->eof && (size_t)(end - p) > BP_CR_REFILL_THRESH)
                       ? (end - BP_CR_REFILL_THRESH) : end;
            fast_end = ((size_t)(safe_end - p) > 64u) ? (safe_end - 64u) : p;
            n_ops = 0;
            if (tb.str_len || tb.arr_len) bp_tok_buf_reset(&tb);
            continue;
        }
        if (!bp_oc_gate(doc, arena, resources, &tb, ops, n_ops, op_code, &oc)) {
            n_ops = 0;
            if (tb.str_len || tb.arr_len) bp_tok_buf_reset(&tb);
            continue;
        }
        bp_gstate *gs = &gs_stack[gs_top];
        int oc_saved_rm = -1;
        if (oc.skip > 0 && bp_oc_is_text_show_op(op_code)) {
            oc_saved_rm = gs->render_mode;
            gs->render_mode = 3;
        }

        if (ko) {
            float ko_ca = 1.0f;
            bp_blend_mode ko_bm = BP_BM_NORMAL;
            if (bp_ko_paint_info(op_code, gs, &ko_ca, &ko_bm)) {
                /* Each painting operator is one knockout element: paint it on a
                 * transparent scratch surface; it is knocked into the group when
                 * the next operator is reached (or when the stream ends). */
                if (!ko_tmp_ready) {
                    size_t knpx = (size_t)surf_in->w * (size_t)surf_in->h;
                    /* Same workspace bound as the group buffers: without the
                     * scratch surface the element paints straight into the
                     * group (ordinary source-over), never an unbounded cube. */
                    if (bp_group_work_fits(doc, depth, knpx, 4u * sizeof(float))) {
                        float *kbuf = (float *)malloc(knpx * 4u * sizeof(float));
                        if (kbuf) {
                            ko_tmp = bp_make_f32_surface(surf_in->w, surf_in->h, kbuf, num_threads);
                            ko_tmp_ready = true;
                        }
                    }
                }
                if (ko_tmp_ready) {
                    memset(ko_tmp.rgba, 0, (size_t)surf_in->w * (size_t)surf_in->h * 4u * sizeof(float));
                    surf = &ko_tmp;
                    ko_pending = true;
                    ko_pending_ca = ko_ca;
                    ko_pending_bm = ko_bm;
                }
            }
        }

        switch (op_code) {
        /* ---- Path Construction (hottest ops first) ---- */
        case BP_OP1('m'):
            if (n_ops >= 2) {
                double x = (ops[n_ops - 2].kind == TOK_NUM) ? ops[n_ops - 2].u.num : 0.0;
                double y = (ops[n_ops - 1].kind == TOK_NUM) ? ops[n_ops - 1].u.num : 0.0;
                if (path.pt_len == 0 && stag_n == 0 &&
                    (rbatch.len == 0 ||
                     (fabs(gs->ctm.b) < 1e-12 && fabs(gs->ctm.c) < 1e-12 &&
                      memcmp(&rbatch.ctm, &gs->ctm, sizeof(bp_mat)) == 0))) {
                    stag_x[0] = x;
                    stag_y[0] = y;
                    stag_n = 1;
                    stag_closed = false;
                    break;
                }
                if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
                BP_FLUSH_STAG();
                bp_path_move(&path, x, y);
            }
            break;
        case BP_OP1('l'):
            if (n_ops >= 2) {
                double x = (ops[n_ops - 2].kind == TOK_NUM) ? ops[n_ops - 2].u.num : 0.0;
                double y = (ops[n_ops - 1].kind == TOK_NUM) ? ops[n_ops - 1].u.num : 0.0;
                if (stag_n > 0 && stag_n < 16 && !stag_closed && path.pt_len == 0) {
                    stag_x[stag_n] = x;
                    stag_y[stag_n] = y;
                    stag_n++;
                    break;
                }
                if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
                BP_FLUSH_STAG();
                bp_path_line(&path, x, y);
            }
            break;
        case BP_OP1('c'):
            if (n_ops >= 6) {
                if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
                BP_FLUSH_STAG();
                if (cached_flat < 0.0 ||
                    gs->ctm.a != flat_ctm.a || gs->ctm.b != flat_ctm.b ||
                    gs->ctm.c != flat_ctm.c || gs->ctm.d != flat_ctm.d) {
                    flat_ctm = gs->ctm;
                    double sc = bp_mat_scale(gs->ctm);
                    cached_flat = (sc > 1e-6) ? (0.25 / sc) : 0.25;
                    if (cached_flat < 1e-6) cached_flat = 1e-6;
                    if (cached_flat > 100.0) cached_flat = 100.0;
                }
                bp_path_cubic(&path,
                              (ops[n_ops - 6].kind == TOK_NUM) ? ops[n_ops - 6].u.num : 0.0,
                              (ops[n_ops - 5].kind == TOK_NUM) ? ops[n_ops - 5].u.num : 0.0,
                              (ops[n_ops - 4].kind == TOK_NUM) ? ops[n_ops - 4].u.num : 0.0,
                              (ops[n_ops - 3].kind == TOK_NUM) ? ops[n_ops - 3].u.num : 0.0,
                              (ops[n_ops - 2].kind == TOK_NUM) ? ops[n_ops - 2].u.num : 0.0,
                              (ops[n_ops - 1].kind == TOK_NUM) ? ops[n_ops - 1].u.num : 0.0,
                              cached_flat);
            }
            break;
        case BP_OP1('v'):
            if (n_ops >= 4) {
                if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
                BP_FLUSH_STAG();
                if (cached_flat < 0.0 ||
                    gs->ctm.a != flat_ctm.a || gs->ctm.b != flat_ctm.b ||
                    gs->ctm.c != flat_ctm.c || gs->ctm.d != flat_ctm.d) {
                    flat_ctm = gs->ctm;
                    double sc = bp_mat_scale(gs->ctm);
                    cached_flat = (sc > 1e-6) ? (0.25 / sc) : 0.25;
                    if (cached_flat < 1e-6) cached_flat = 1e-6;
                    if (cached_flat > 100.0) cached_flat = 100.0;
                }
                bp_path_cubic(&path, path.cur_x, path.cur_y,
                              (ops[n_ops - 4].kind == TOK_NUM) ? ops[n_ops - 4].u.num : 0.0,
                              (ops[n_ops - 3].kind == TOK_NUM) ? ops[n_ops - 3].u.num : 0.0,
                              (ops[n_ops - 2].kind == TOK_NUM) ? ops[n_ops - 2].u.num : 0.0,
                              (ops[n_ops - 1].kind == TOK_NUM) ? ops[n_ops - 1].u.num : 0.0,
                              cached_flat);
            }
            break;
        case BP_OP1('y'):
            if (n_ops >= 4) {
                if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
                BP_FLUSH_STAG();
                if (cached_flat < 0.0 ||
                    gs->ctm.a != flat_ctm.a || gs->ctm.b != flat_ctm.b ||
                    gs->ctm.c != flat_ctm.c || gs->ctm.d != flat_ctm.d) {
                    flat_ctm = gs->ctm;
                    double sc = bp_mat_scale(gs->ctm);
                    cached_flat = (sc > 1e-6) ? (0.25 / sc) : 0.25;
                    if (cached_flat < 1e-6) cached_flat = 1e-6;
                    if (cached_flat > 100.0) cached_flat = 100.0;
                }
                double x3 = (ops[n_ops - 2].kind == TOK_NUM) ? ops[n_ops - 2].u.num : 0.0;
                double y3 = (ops[n_ops - 1].kind == TOK_NUM) ? ops[n_ops - 1].u.num : 0.0;
                bp_path_cubic(&path,
                              (ops[n_ops - 4].kind == TOK_NUM) ? ops[n_ops - 4].u.num : 0.0,
                              (ops[n_ops - 3].kind == TOK_NUM) ? ops[n_ops - 3].u.num : 0.0,
                              x3, y3, x3, y3, cached_flat);
            }
            break;
        case BP_OP2('r', 'e'):
            if (n_ops >= 4) {
                double x = (ops[n_ops - 4].kind == TOK_NUM) ? ops[n_ops - 4].u.num : 0.0;
                double y = (ops[n_ops - 3].kind == TOK_NUM) ? ops[n_ops - 3].u.num : 0.0;
                double w = (ops[n_ops - 2].kind == TOK_NUM) ? ops[n_ops - 2].u.num : 0.0;
                double h = (ops[n_ops - 1].kind == TOK_NUM) ? ops[n_ops - 1].u.num : 0.0;
                if (stag_n == 0 && fabs(gs->ctm.b) < 1e-12 && fabs(gs->ctm.c) < 1e-12) {
                    double dx0 = gs->ctm.a * x + gs->ctm.e;
                    double dx1 = gs->ctm.a * (x + w) + gs->ctm.e;
                    double dy0 = gs->ctm.d * y + gs->ctm.f;
                    double dy1 = gs->ctm.d * (y + h) + gs->ctm.f;
                    if (dx0 > dx1) { double t = dx0; dx0 = dx1; dx1 = t; }
                    if (dy0 > dy1) { double t = dy0; dy0 = dy1; dy1 = t; }
                    double pad = gs->line_width * bp_mat_scale(gs->ctm) * 2.0 + 4.0;
                    if (pad < 8.0) pad = 8.0;
                    if (dx1 < -pad || dx0 > (double)surf->w + pad ||
                        dy1 < -pad || dy0 > (double)surf->h + pad) {
                        break;
                    }
                    if (path.pt_len == 0) {
                        if (rbatch.len == 0) {
                            rbatch.ctm = gs->ctm;
                            bp_rect_batch_push(&rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                            break;
                        } else if (memcmp(&rbatch.ctm, &gs->ctm, sizeof(bp_mat)) == 0) {
                            bp_rect_batch_push(&rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                            break;
                        }
                    }
                }
                if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
                BP_FLUSH_STAG();
                bp_path_rect(&path, x, y, w, h);
            }
            break;
        case BP_OP1('h'):
            if (stag_n == 4 && !stag_closed && path.pt_len == 0 &&
                fabs(gs->ctm.b) < 1e-12 && fabs(gs->ctm.c) < 1e-12) {
                /* Check if 4 staged vertices form an axis-aligned rectangle */
                bool e01_h = fabs(stag_y[0] - stag_y[1]) < 1e-9;
                bool e01_v = fabs(stag_x[0] - stag_x[1]) < 1e-9;
                bool is_rect = false;
                if (e01_h && fabs(stag_x[1] - stag_x[2]) < 1e-9 &&
                    fabs(stag_y[2] - stag_y[3]) < 1e-9 && fabs(stag_x[3] - stag_x[0]) < 1e-9) {
                    is_rect = true;
                } else if (e01_v && fabs(stag_y[1] - stag_y[2]) < 1e-9 &&
                           fabs(stag_x[2] - stag_x[3]) < 1e-9 && fabs(stag_y[3] - stag_y[0]) < 1e-9) {
                    is_rect = true;
                }
                if (is_rect) {
                    double ux0 = stag_x[0] < stag_x[2] ? stag_x[0] : stag_x[2];
                    double ux1 = stag_x[0] > stag_x[2] ? stag_x[0] : stag_x[2];
                    double uy0 = stag_y[0] < stag_y[2] ? stag_y[0] : stag_y[2];
                    double uy1 = stag_y[0] > stag_y[2] ? stag_y[0] : stag_y[2];
                    double dx0 = gs->ctm.a * ux0 + gs->ctm.e;
                    double dx1 = gs->ctm.a * ux1 + gs->ctm.e;
                    double dy0 = gs->ctm.d * uy0 + gs->ctm.f;
                    double dy1 = gs->ctm.d * uy1 + gs->ctm.f;
                    if (dx0 > dx1) { double t = dx0; dx0 = dx1; dx1 = t; }
                    if (dy0 > dy1) { double t = dy0; dy0 = dy1; dy1 = t; }
                    stag_n = 0;
                    stag_closed = false;
                    double pad = gs->line_width * bp_mat_scale(gs->ctm) * 2.0 + 4.0;
                    if (pad < 8.0) pad = 8.0;
                    if (dx1 < -pad || dx0 > (double)surf->w + pad ||
                        dy1 < -pad || dy0 > (double)surf->h + pad) {
                        break;
                    }
                    if (rbatch.len == 0) rbatch.ctm = gs->ctm;
                    if (memcmp(&rbatch.ctm, &gs->ctm, sizeof(bp_mat)) == 0) {
                        bp_rect_batch_push(&rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                        break;
                    }
                    bp_rect_batch_flush_to_path(&rbatch, &path);
                    bp_path_rect(&path, ux0, uy0, ux1 - ux0, uy1 - uy0);
                    break;
                }
            }
            if (stag_n >= 3 && !stag_closed && path.pt_len == 0 && rbatch.len == 0) {
                stag_closed = true;
                break;
            }
            if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
            BP_FLUSH_STAG();
            bp_path_close(&path);
            break;

        /* ---- Hot Path Painting ---- */
        case BP_OP1('f'):
        case BP_OP1('F'):
            if (stag_n == 0 && rbatch.len > 0 && path.pt_len == 0 && pending_clip == 0 &&
                (gs->fill_alpha <= 1e-7f || bp_rect_batch_paint_fill(&rbatch, gs, surf, num_threads))) {
                rbatch.len = 0;
                break;
            }
            if (stag_n >= 3 && path.pt_len == 0 && rbatch.len == 0 && pending_clip == 0 &&
                !gs->smask_dict && gs->fill_cs != BP_CS_PATTERN) {
                if (gs->fill_alpha <= 1e-7f) {
                    stag_n = 0;
                    stag_closed = false;
                    break;
                }
                double dx[16], dy[16];
                double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
                bp_mat cm = gs->ctm;
                for (int k = 0; k < stag_n; k++) {
                    double px = cm.a * stag_x[k] + cm.c * stag_y[k] + cm.e;
                    double py = cm.b * stag_x[k] + cm.d * stag_y[k] + cm.f;
                    dx[k] = px;
                    dy[k] = py;
                    if (px < minx) minx = px;
                    if (px > maxx) maxx = px;
                    if (py < miny) miny = py;
                    if (py > maxy) maxy = py;
                }
                if (maxx <= 0.0 || minx >= (double)surf->w || maxy <= 0.0 || miny >= (double)surf->h) {
                    stag_n = 0;
                    stag_closed = false;
                    break;
                }
                if (maxx - minx <= 1.2 && maxy - miny <= 1.2) {
                    double area2 = 0.0;
                    for (int k = 0; k < stag_n; k++) {
                        int j = (k + 1 == stag_n) ? 0 : (k + 1);
                        area2 += dx[k] * dy[j] - dx[j] * dy[k];
                    }
                    double area = 0.5 * fabs(area2);
                    int ix = (int)floor(0.5 * (minx + maxx));
                    int iy = (int)floor(0.5 * (miny + maxy));
                    if (ix >= 0 && ix < surf->w && iy >= 0 && iy < surf->h) {
                        int idx = iy * surf->w + ix;
                        if (!gs->clip_mask || gs->clip_mask[idx]) {
                            float cov = (float)(area > 1.0 ? 1.0 : area);
                            if (cov > 1e-6f) {
                                /* Direct pixel write: settle deferred background first. */
                                bp_surface_ensure_bg(surf);
                                bp_composite_pixel(surf, idx,
                                                   gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2],
                                                   gs->fill_alpha * cov, gs->bm);
                            }
                        }
                    }
                    stag_n = 0;
                    stag_closed = false;
                    break;
                }
            }
            if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
            BP_FLUSH_STAG();
            if (gs->fill_alpha > 1e-7f || gs->fill_cs == BP_CS_PATTERN) {
                bp_paint_fill(doc, arena, &rc, &fc, resources, gs, &path, false, base_ctm, surf, num_threads, depth);
            }
            if (pending_clip != 0) {
                bp_apply_pending_clip(surf, gs, &path, pending_clip, surf->w, surf->h, num_threads);
                pending_clip = 0;
            }
            bp_path_reset(&path);
            break;
        case BP_OP1('S'):
            if (stag_n == 0 && rbatch.len > 0 && path.pt_len == 0 && pending_clip == 0 &&
                (gs->stroke_alpha <= 1e-7f || bp_rect_batch_paint_stroke(&rbatch, gs, surf, num_threads))) {
                rbatch.len = 0;
                break;
            }
            if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
            BP_FLUSH_STAG();
            if (gs->stroke_alpha > 1e-7f) {
                bp_paint_stroke(doc, arena, &fc, resources, gs, &path, surf, num_threads, depth);
            }
            if (pending_clip != 0) {
                bp_apply_pending_clip(surf, gs, &path, pending_clip, surf->w, surf->h, num_threads);
                pending_clip = 0;
            }
            bp_path_reset(&path);
            break;

        /* ---- Hot GState Operators ---- */
        case BP_OP1('q'):
            if (gs_top + 1 < BP_MAX_GSTATE) {
                gs_stack[gs_top + 1] = *gs;
                gs_stack[gs_top + 1].clip_owned = false;
                gs_stack[gs_top + 1].text_clip_owned = false;
                gs_top++;
            }
            break;
        case BP_OP1('Q'):
            if (gs_top > 0) {
                if (gs->clip_owned && gs->clip_mask) {
                    if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);
                    free(gs->clip_mask);
                }
                bp_text_clip_reset(gs);
                gs_top--;
            }
            break;
        case BP_OP2('c', 'm'):
            if (n_ops >= 6) {
                bp_mat m = {
                    bp_op_num(ops, n_ops, n_ops - 6, 1.0),
                    bp_op_num(ops, n_ops, n_ops - 5, 0.0),
                    bp_op_num(ops, n_ops, n_ops - 4, 0.0),
                    bp_op_num(ops, n_ops, n_ops - 3, 1.0),
                    bp_op_num(ops, n_ops, n_ops - 2, 0.0),
                    bp_op_num(ops, n_ops, n_ops - 1, 0.0)
                };
                gs->ctm = bp_mat_mul(m, gs->ctm);
            }
            break;
        case BP_OP1('w'): {
            double lw = bp_op_num(ops, n_ops, n_ops - 1, 1.0);
            gs->line_width = lw >= 0.0 ? lw : 0.0;
            break;
        }
        case BP_OP1('g'): {
            if (gs->lock_color) break;
            float g = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
            gs->fill_cs = BP_CS_GRAY;
            gs->fill_cs_obj = NULL;
            gs->fill_rgb[0] = gs->fill_rgb[1] = gs->fill_rgb[2] = g;
            break;
        }
        case BP_OP1('G'): {
            if (gs->lock_color) break;
            float g = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
            gs->stroke_cs = BP_CS_GRAY;
            gs->stroke_cs_obj = NULL;
            gs->stroke_rgb[0] = gs->stroke_rgb[1] = gs->stroke_rgb[2] = g;
            break;
        }
        case BP_OP2('r', 'g'):
            if (gs->lock_color) break;
            if (n_ops >= 3) {
                gs->fill_cs = BP_CS_RGB;
                gs->fill_cs_obj = NULL;
                gs->fill_rgb[0] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 3, 0.0), 0.0f, 1.0f);
                gs->fill_rgb[1] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 2, 0.0), 0.0f, 1.0f);
                gs->fill_rgb[2] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
            }
            break;
        case BP_OP2('R', 'G'):
            if (gs->lock_color) break;
            if (n_ops >= 3) {
                gs->stroke_cs = BP_CS_RGB;
                gs->stroke_cs_obj = NULL;
                gs->stroke_rgb[0] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 3, 0.0), 0.0f, 1.0f);
                gs->stroke_rgb[1] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 2, 0.0), 0.0f, 1.0f);
                gs->stroke_rgb[2] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
            }
            break;
        case BP_OP2('c', 's'):
            if (gs->lock_color) break;
            if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
                const char *cname = bp_op_name(&tb, &ops[n_ops - 1]);
                size_t clen = ops[n_ops - 1].u.str.len;
                if (clen == 9 && memcmp(cname, "DeviceRGB", 9) == 0) {
                    gs->fill_cs = BP_CS_RGB; gs->fill_cs_obj = NULL;
                } else if (clen == 10 && memcmp(cname, "DeviceGray", 10) == 0) {
                    gs->fill_cs = BP_CS_GRAY; gs->fill_cs_obj = NULL;
                } else if (clen == 10 && memcmp(cname, "DeviceCMYK", 10) == 0) {
                    gs->fill_cs = BP_CS_CMYK; gs->fill_cs_obj = NULL;
                } else if (clen == 7 && memcmp(cname, "Pattern", 7) == 0) {
                    gs->fill_cs = BP_CS_PATTERN; gs->fill_cs_obj = NULL;
                } else {
                    bp_val *cs_val = bp_res_lookup(&rc, doc, arena, resources, "ColorSpace", cname);
                    gs->fill_cs = bp_classify_cs(doc, arena, cs_val, &gs->fill_cs_obj);
                }
                bp_set_cs_initial_color(doc, arena, &fc, gs->fill_cs, gs->fill_cs_obj, gs->fill_rgb);
            }
            break;
        case BP_OP2('C', 'S'):
            if (gs->lock_color) break;
            if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
                const char *cname = bp_op_name(&tb, &ops[n_ops - 1]);
                size_t clen = ops[n_ops - 1].u.str.len;
                if (clen == 9 && memcmp(cname, "DeviceRGB", 9) == 0) {
                    gs->stroke_cs = BP_CS_RGB; gs->stroke_cs_obj = NULL;
                } else if (clen == 10 && memcmp(cname, "DeviceGray", 10) == 0) {
                    gs->stroke_cs = BP_CS_GRAY; gs->stroke_cs_obj = NULL;
                } else if (clen == 10 && memcmp(cname, "DeviceCMYK", 10) == 0) {
                    gs->stroke_cs = BP_CS_CMYK; gs->stroke_cs_obj = NULL;
                } else if (clen == 7 && memcmp(cname, "Pattern", 7) == 0) {
                    gs->stroke_cs = BP_CS_PATTERN; gs->stroke_cs_obj = NULL;
                } else {
                    bp_val *cs_val = bp_res_lookup(&rc, doc, arena, resources, "ColorSpace", cname);
                    gs->stroke_cs = bp_classify_cs(doc, arena, cs_val, &gs->stroke_cs_obj);
                }
                bp_set_cs_initial_color(doc, arena, &fc, gs->stroke_cs, gs->stroke_cs_obj, gs->stroke_rgb);
            }
            break;
        case BP_OP2('s', 'c'):
        case BP_OP3('s', 'c', 'n'):
            if (gs->lock_color) break;
            if (gs->fill_cs == BP_CS_RGB && n_ops >= 3 && ops[n_ops - 1].kind == TOK_NUM) {
                gs->fill_rgb[0] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 3, 0.0), 0.0f, 1.0f);
                gs->fill_rgb[1] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 2, 0.0), 0.0f, 1.0f);
                gs->fill_rgb[2] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
            } else if (gs->fill_cs == BP_CS_GRAY && n_ops >= 1 && ops[n_ops - 1].kind == TOK_NUM) {
                float gv = bp_clampf((float)ops[n_ops - 1].u.num, 0.0f, 1.0f);
                gs->fill_rgb[0] = gs->fill_rgb[1] = gs->fill_rgb[2] = gv;
            } else if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
                snprintf(gs->fill_pat_name, sizeof(gs->fill_pat_name), "%s", bp_op_name(&tb, &ops[n_ops - 1]));
                if (n_ops > 1) {
                    double comps[16];
                    int nc = 0;
                    for (int k = 0; k < n_ops - 1 && nc < 16; k++) {
                        if (ops[k].kind == TOK_NUM) comps[nc++] = ops[k].u.num;
                    }
                    if (nc > 0) bp_eval_color(doc, arena, &fc, gs->fill_cs, gs->fill_cs_obj, comps, nc, gs->fill_rgb);
                }
            } else {
                double comps[16];
                int nc = 0;
                for (int k = 0; k < n_ops && nc < 16; k++) {
                    if (ops[k].kind == TOK_NUM) comps[nc++] = ops[k].u.num;
                }
                bp_eval_color(doc, arena, &fc, gs->fill_cs, gs->fill_cs_obj, comps, nc, gs->fill_rgb);
            }
            break;
        case BP_OP2('S', 'C'):
        case BP_OP3('S', 'C', 'N'):
            if (gs->lock_color) break;
            if (gs->stroke_cs == BP_CS_RGB && n_ops >= 3 && ops[n_ops - 1].kind == TOK_NUM) {
                gs->stroke_rgb[0] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 3, 0.0), 0.0f, 1.0f);
                gs->stroke_rgb[1] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 2, 0.0), 0.0f, 1.0f);
                gs->stroke_rgb[2] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
            } else if (gs->stroke_cs == BP_CS_GRAY && n_ops >= 1 && ops[n_ops - 1].kind == TOK_NUM) {
                float gv = bp_clampf((float)ops[n_ops - 1].u.num, 0.0f, 1.0f);
                gs->stroke_rgb[0] = gs->stroke_rgb[1] = gs->stroke_rgb[2] = gv;
            } else if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
                snprintf(gs->stroke_pat_name, sizeof(gs->stroke_pat_name), "%s", bp_op_name(&tb, &ops[n_ops - 1]));
                if (n_ops > 1) {
                    double comps[16];
                    int nc = 0;
                    for (int k = 0; k < n_ops - 1 && nc < 16; k++) {
                        if (ops[k].kind == TOK_NUM) comps[nc++] = ops[k].u.num;
                    }
                    if (nc > 0) bp_eval_color(doc, arena, &fc, gs->stroke_cs, gs->stroke_cs_obj, comps, nc, gs->stroke_rgb);
                }
            } else {
                double comps[16];
                int nc = 0;
                for (int k = 0; k < n_ops && nc < 16; k++) {
                    if (ops[k].kind == TOK_NUM) comps[nc++] = ops[k].u.num;
                }
                bp_eval_color(doc, arena, &fc, gs->stroke_cs, gs->stroke_cs_obj, comps, nc, gs->stroke_rgb);
            }
            break;

        /* ---- Hot Text Operators ---- */
        case BP_OP2('B', 'T'):
            bp_text_clip_reset(gs); /* a new text object starts a new text clip path */
            gs->tm = bp_mat_identity();
            gs->tlm = bp_mat_identity();
            break;
        case BP_OP2('E', 'T'):
            bp_text_clip_end(surf, gs, surf->w, surf->h);
            break;
        case BP_OP2('T', 'd'):
            if (n_ops >= 2) {
                bp_mat t = {1.0, 0.0, 0.0, 1.0,
                            bp_op_num(ops, n_ops, n_ops - 2, 0.0),
                            bp_op_num(ops, n_ops, n_ops - 1, 0.0)};
                gs->tlm = bp_mat_mul(t, gs->tlm);
                gs->tm = gs->tlm;
            }
            break;
        case BP_OP2('T', 'f'):
            if (n_ops >= 2 && ops[n_ops - 2].kind == TOK_NAME) {
                const char *fname = bp_op_name(&tb, &ops[n_ops - 2]);
                gs->font_size = bp_op_num(ops, n_ops, n_ops - 1, 12.0);
                bp_select_font(doc, arena, &rc, resources, gs,
                               (const uint8_t *)fname, strlen(fname));
            }
            break;
        case BP_OP2('T', 'm'):
            if (n_ops >= 6) {
                bp_mat t = {
                    bp_op_num(ops, n_ops, n_ops - 6, 1.0),
                    bp_op_num(ops, n_ops, n_ops - 5, 0.0),
                    bp_op_num(ops, n_ops, n_ops - 4, 0.0),
                    bp_op_num(ops, n_ops, n_ops - 3, 1.0),
                    bp_op_num(ops, n_ops, n_ops - 2, 0.0),
                    bp_op_num(ops, n_ops, n_ops - 1, 0.0)
                };
                gs->tm = t;
                gs->tlm = t;
            }
            break;
        case BP_OP2('T', 'j'):
            if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_STR) {
                if (bp_text_skip_tiny(gs) && bp_next_op_is_ET(p, end)) {
                    break;
                }
                bp_draw_text_bytes(doc, arena, &rc, &fc, resources, base_ctm, num_threads, depth, gs,
                                   tb.str_buf + ops[n_ops - 1].u.str.off,
                                   ops[n_ops - 1].u.str.len, surf, p, end);
            }
            break;
        case BP_OP2('T', 'J'):
            if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_ARRAY) {
                if (bp_text_skip_tiny(gs) && bp_next_op_is_ET(p, end)) {
                    break;
                }
                size_t st = ops[n_ops - 1].u.arr.start;
                size_t cnt = ops[n_ops - 1].u.arr.count;
                for (size_t k = 0; k < cnt; k++) {
                    bp_op_val *it = &tb.arr_buf[st + k];
                    if (it->kind == TOK_STR) {
                        bp_draw_text_bytes(doc, arena, &rc, &fc, resources, base_ctm, num_threads, depth, gs,
                                           tb.str_buf + it->u.str.off,
                                           it->u.str.len, surf,
                                           (k + 1 == cnt) ? p : NULL, end);
                    } else if (it->kind == TOK_NUM) {
                        bp_tj_adjust(gs, it->u.num);
                    }
                }
            }
            break;
        case BP_OP2('B', 'I'):
            if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
            BP_FLUSH_STAG();
            bp_inline_image_op(doc, arena, &fc, resources, gs, surf, num_threads, depth,
                               &p, &end, cr);
            safe_end = (cr && !cr->eof && (size_t)(end - p) > BP_CR_REFILL_THRESH)
                       ? (end - BP_CR_REFILL_THRESH) : end;
            fast_end = ((size_t)(safe_end - p) > 64u) ? (safe_end - 64u) : p;
            break;
        default:
            if (rbatch.len > 0) bp_rect_batch_flush_to_path(&rbatch, &path);
            BP_FLUSH_STAG();
            bp_exec_cold_op(doc, arena, &rc, &fc, resources, base_ctm, surf,
                            num_threads, depth, gs_stack, &gs_top,
                            &path, &pending_clip, ops, n_ops, &tb, op_code, t3m, ko);
            break;
        }
        if (oc_saved_rm >= 0) gs_stack[gs_top].render_mode = oc_saved_rm;

        n_ops = 0;
        if (tb.str_len || tb.arr_len) bp_tok_buf_reset(&tb);
    }

    if (ko_pending) {
        surf = surf_in;
        if (ko_tmp.sbatch) bp_surface_flush_sbatch(&ko_tmp, num_threads);
        bp_knockout_composite(ko->group, &ko_tmp, ko->backdrop, ko_pending_ca, ko_pending_bm,
                              ko->clip, num_threads);
        ko_pending = false;
    }
    if (ko_tmp_ready) {
        bp_surface_free_sbatch(&ko_tmp);
        free(ko_tmp.rgba);
        ko_tmp.rgba = NULL;
    }

#undef BP_FLUSH_STAG

    if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);
    while (gs_top >= 0) {
        if (gs_stack[gs_top].clip_owned && gs_stack[gs_top].clip_mask) {
            free(gs_stack[gs_top].clip_mask);
        }
        bp_text_clip_reset(&gs_stack[gs_top]);
        gs_top--;
    }

    bp_func_cache_destroy(&fc);
    free(rbatch.rects);
    free(rbatch.rects16);
    bp_path_free(&path);
    bp_tok_buf_free(&tb);
    return 0;
}

int bp_exec_content_stream(bp_doc *doc, bp_arena *arena,
                           const uint8_t *stream_data, size_t stream_len,
                           const bp_val *resources, bp_mat base_ctm,
                           bp_surface *surf, int num_threads, int depth) {
    return bp_exec_content_stream_impl(doc, arena, NULL, stream_data, stream_len,
                                       resources, base_ctm, surf, num_threads, depth,
                                       NULL, NULL, NULL);
}

static int bp_exec_content_stream_seeded(bp_doc *doc, bp_arena *arena,
                                         const uint8_t *stream_data, size_t stream_len,
                                         const bp_val *resources, bp_mat base_ctm,
                                         bp_surface *surf, int num_threads, int depth,
                                         const bp_gstate *seed_gs) {
    return bp_exec_content_stream_impl(doc, arena, NULL, stream_data, stream_len,
                                       resources, base_ctm, surf, num_threads, depth,
                                       seed_gs, NULL, NULL);
}

/* Execute one Type 3 glyph description with the existing interpreter: seeded gstate,
 * its own resource scope, and a fresh path / clip stack owned by the callee. */
static int bp_exec_content_stream_glyph(bp_doc *doc, bp_arena *arena,
                                        const uint8_t *stream_data, size_t stream_len,
                                        const bp_val *resources, const bp_gstate *seed_gs,
                                        bp_surface *surf, int num_threads, int depth,
                                        bp_t3_metrics *metrics) {
    return bp_exec_content_stream_impl(doc, arena, NULL, stream_data, stream_len,
                                       resources, seed_gs->ctm, surf, num_threads, depth,
                                       seed_gs, metrics, NULL);
}

/* ==================== Native Type 3 Text Showing ==================== */

/* Paint a string with a Type 3 font by executing each glyph's CharProc through the
 * normal content-stream interpreter in glyph space:
 *
 *   glyph_to_device = FontMatrix * scale(Tfs) * translate(pen, 0)
 *                                 * [Th 0 0 1 0 Trise] * Tm * CTM
 *
 * The CharProc inherits everything except the CTM from the text-showing graphics
 * state (colours, alpha, blend, soft mask, line parameters, clip mask) and resolves
 * named resources through the font's /Resources when present, otherwise through the
 * resources in effect where Tf selected the font. Pen advancement uses
 * w0 = Widths[code] * FontMatrix.a (the horizontal component for rotated matrices),
 * tx = (w0 * Tfs + Tc + Tw[code == 32]) * Th, matching bp_font_run().
 *
 * Recursion is bounded twice: type3_depth limits nested CharProc text to
 * BP_TYPE3_MAX_NESTING and type3_budget caps the total glyph paintings started by one
 * top-level text-showing operation. Once a bound is hit, remaining glyphs still advance
 * the text matrix but are not painted. */
static void bp_show_type3(bp_doc *doc, bp_arena *arena, const bp_val *fallback_resources,
                          bp_gstate *gs, const uint8_t *bytes, size_t len,
                          bp_surface *surf, int num_threads, int depth) {
    bp_val *font = (bp_val *)gs->type3_font;
    if (!font || !bytes || len == 0) return;
    bp_val *charprocs = bp_dict_get_resolved(doc, arena, font, "CharProcs");
    if (!charprocs || charprocs->type != BP_VAL_DICT) return;

    /* Glyph space -> text space. Default per spec: 1/1000 unit. */
    bp_mat fm = {0.001, 0.0, 0.0, 0.001, 0.0, 0.0};
    bp_val *fmv = bp_dict_get_resolved(doc, arena, font, "FontMatrix");
    if (fmv) {
        bp_mat tmp;
        if (bp_read_matrix(doc, arena, fmv, &tmp)) fm = tmp;
    }

    /* Resources for named objects inside CharProcs: the font's own /Resources if it has
     * one, else the resources of the context where the font was selected (page, form,
     * annotation appearance, ...), falling back to the caller's current resources. */
    const bp_val *gres = bp_dict_get_resolved(doc, arena, font, "Resources");
    if (!gres || gres->type != BP_VAL_DICT) gres = gs->type3_resources;
    if (!gres || gres->type != BP_VAL_DICT) gres = fallback_resources;

    const char *enc[256];
    bp_t3_build_encoding(doc, arena, font, enc);

    bp_val *widths = bp_dict_get_resolved(doc, arena, font, "Widths");
    bool have_widths = widths && widths->type == BP_VAL_ARRAY;
    bp_val *fcv = bp_dict_get_resolved(doc, arena, font, "FirstChar");
    int first_char = (int)bp_val_int(fcv, 0);
    double missing_width = 0.0;
    bp_val *fdsc = bp_dict_get_resolved(doc, arena, font, "FontDescriptor");
    if (fdsc && fdsc->type == BP_VAL_DICT)
        missing_width = bp_val_num(bp_dict_get_resolved(doc, arena, fdsc, "MissingWidth"), 0.0);

    bp_mat text_to_dev;
    if (gs->h_scale == 100.0 && gs->text_rise == 0.0) {
        text_to_dev = bp_mat_mul(gs->tm, gs->ctm);
    } else {
        bp_mat trm_local = {gs->h_scale / 100.0, 0.0, 0.0, 1.0, 0.0, gs->text_rise};
        text_to_dev = bp_mat_mul(bp_mat_mul(trm_local, gs->tm), gs->ctm);
    }

    uint32_t local_budget = BP_TYPE3_GLYPH_BUDGET;
    uint32_t *budget = gs->type3_budget ? gs->type3_budget : &local_budget;
    /* Only rendering mode 3 (neither fill nor stroke text) has any effect on
     * text shown with a Type 3 font (ISO 32000-1 9.3.6, 9.6.5): the glyph
     * description is not executed, but the pen still advances below. Modes 4
     * to 7 do not add Type 3 glyphs to the caller's text clip and mode 7
     * paints like mode 0 rather than being skipped. A CharProc's own graphics
     * and nested text still see render_mode inherited as graphics state. */
    bool may_paint = gs->type3_depth < BP_TYPE3_MAX_NESTING &&
                     gs->render_mode != 3;

    const double fs = gs->font_size;
    double pen = 0.0;
    for (size_t i = 0; i < len; i++) {
        unsigned code = bytes[i];

        /* Advance width in glyph space from /Widths; d0/d1 wx is the fallback when
         * /Widths has no usable entry, then /FontDescriptor /MissingWidth, then 0. */
        double glyph_w = -1.0;
        if (have_widths) {
            int wi = (int)code - first_char;
            if (wi >= 0 && wi < widths->u.arr.len) {
                double wn = bp_val_num(bp_resolve(doc, arena, widths->u.arr.items[wi]), -1.0);
                if (isfinite(wn) && wn >= 0.0) glyph_w = wn;
            }
        }

        bp_t3_metrics met;
        memset(&met, 0, sizeof(met));
        if (may_paint && *budget > 0 && fs != 0.0) {
            bp_val *cp = bp_t3_find_charproc(doc, arena, charprocs, enc[code]);
            if (!cp) cp = bp_t3_find_charproc(doc, arena, charprocs, ".notdef");
            if (cp) {
                size_t clen = 0;
                uint8_t *cdata = bp_decode_stream(doc, arena, cp, &clen);
                if (cdata && clen > 0) {
                    (*budget)--;
                    bp_mat pen_m = {1.0, 0.0, 0.0, 1.0, pen, 0.0};
                    bp_mat origin = bp_mat_mul(pen_m, text_to_dev);
                    bp_mat fs_m = {fs, 0.0, 0.0, fs, 0.0, 0.0};
                    bp_gstate seed = *gs;
                    seed.ctm = bp_mat_mul(fm, bp_mat_mul(fs_m, origin));
                    seed.tm = bp_mat_identity();
                    seed.tlm = bp_mat_identity();
                    seed.clip_owned = false;          /* share caller's clip, never free it */
                    seed.text_clip = NULL;            /* CharProc text clipping stays local to the glyph */
                    seed.text_clip_owned = false;
                    seed.type3_font = NULL;           /* text inside a CharProc does not inherit this Type 3 font */
                    seed.type3_resources = NULL;
                    seed.pdf_font = NULL;
                    seed.font_res_dict = NULL;
                    seed.type3_depth = gs->type3_depth + 1;
                    seed.type3_budget = budget;
                    bp_exec_content_stream_glyph(doc, arena, cdata, clen, gres, &seed, surf,
                                                 num_threads, depth + 1, &met);
                }
                free(cdata);
            }
        }

        double wx = glyph_w;
        if (wx < 0.0) wx = met.have_width ? met.wx : missing_width;
        if (!isfinite(wx)) wx = 0.0;
        /* Horizontal component of the transformed displacement only (simple font). */
        pen += (wx * fm.a) * fs + gs->char_space + (code == 32 ? gs->word_space : 0.0);
    }

    bp_mat adv = {1.0, 0.0, 0.0, 1.0, pen * (gs->h_scale / 100.0), 0.0};
    gs->tm = bp_mat_mul(adv, gs->tm);
}

/* ==================== Page Geometry & Contents Loader ==================== */

static bp_mat bp_compute_page_ctm(const bp_page_resolved *page, int wpx, int hpx,
                                  const bp_render_opts *opts) {
    const double *box = page->has_crop_box ? page->crop_box : page->media_box;
    double x0 = box[0] < box[2] ? box[0] : box[2];
    double x1 = box[0] > box[2] ? box[0] : box[2];
    double y0 = box[1] < box[3] ? box[1] : box[3];
    double y1 = box[1] > box[3] ? box[1] : box[3];
    double bw = x1 - x0;
    double bh = y1 - y0;
    if (bw <= 1e-9) bw = 612.0;
    if (bh <= 1e-9) bh = 792.0;

    int rot = ((page->rotate % 360) + 360) % 360;
    bp_mat pdf_to_norm;
    if (rot == 90) {
        pdf_to_norm = (bp_mat){0.0, 1.0 / bw, 1.0 / bh, 0.0, -y0 / bh, -x0 / bw};
    } else if (rot == 180) {
        pdf_to_norm = (bp_mat){-1.0 / bw, 0.0, 0.0, 1.0 / bh, x1 / bw, -y0 / bh};
    } else if (rot == 270) {
        pdf_to_norm = (bp_mat){0.0, -1.0 / bw, -1.0 / bh, 0.0, y1 / bh, x1 / bw};
    } else {
        pdf_to_norm = (bp_mat){1.0 / bw, 0.0, 0.0, -1.0 / bh, -x0 / bw, y1 / bh};
    }

    double vx0 = 0.0, vy0 = 0.0, vx1 = 1.0, vy1 = 1.0;
    if (opts && opts->use_viewport && opts->vx1 > opts->vx0 && opts->vy1 > opts->vy0) {
        vx0 = opts->vx0;
        vy0 = opts->vy0;
        vx1 = opts->vx1;
        vy1 = opts->vy1;
    }
    double vw = vx1 - vx0;
    double vh = vy1 - vy0;
    bp_mat norm_to_px = {
        (double)wpx / vw, 0.0,
        0.0, (double)hpx / vh,
        -vx0 * (double)wpx / vw, -vy0 * (double)hpx / vh
    };
    return bp_mat_mul(pdf_to_norm, norm_to_px);
}

static uint8_t *bp_load_page_contents(bp_doc *doc, bp_arena *arena, const bp_val *page_dict, size_t *out_len) {
    *out_len = 0;
    bp_val *contents = bp_dict_get_resolved(doc, arena, page_dict, "Contents");
    if (!contents) return NULL;

    if (contents->type == BP_VAL_STREAM) {
        return bp_decode_stream(doc, arena, contents, out_len);
    }

    if (contents->type == BP_VAL_ARRAY) {
        size_t total = 0, cap = 0;
        uint8_t *buf = NULL;
        for (int i = 0; i < contents->u.arr.len; i++) {
            bp_val *item = bp_resolve(doc, arena, contents->u.arr.items[i]);
            if (!item || item->type != BP_VAL_STREAM) continue;
            size_t clen = 0;
            uint8_t *chunk = bp_decode_stream(doc, arena, item, &clen);
            if (!chunk || clen == 0) { free(chunk); continue; }
            size_t need = total + clen + 2u;
            if (need > cap) {
                size_t ncap = cap ? cap * 2 : 4096;
                while (ncap < need) ncap *= 2;
                uint8_t *nb = (uint8_t *)realloc(buf, ncap);
                if (!nb) { free(chunk); free(buf); return NULL; }
                buf = nb;
                cap = ncap;
            }
            if (total > 0) buf[total++] = ' ';
            memcpy(buf + total, chunk, clen);
            total += clen;
            free(chunk);
        }
        *out_len = total;
        return buf;
    }
    return NULL;
}

/* ==================== Parallel Content Stream Engine (Large FlateDecode) ==================== */

#define BP_PBIN_MAX_SLOTS 64
#define BP_PBIN_RING_SLOTS 20
/* Two banks are enough to overlap wave N's replay with wave N+1's decode and
 * bound what the pipeline may hold to one parsed wave plus one in replay. */
#define BP_PBIN_REPLAY_BANKS 4
/* Upper bound on the raw token bytes one bank may copy for the replay thread
 * (so at most 2 x this is ever held by the pipeline). Dense vector content
 * expands several times under Flate, and a full wave of 21 chunks has been
 * seen to need ~22 MiB of raw copies, so the cap leaves room for that
 * expansion and such waves stay on the replay thread instead of being
 * serialised into the coordinator. A wave that does not fit, or any copy
 * that cannot be allocated, is still painted synchronously by the
 * coordinator instead of growing the bank. */
#define BP_PBIN_BANK_RAW_CAP (64u * 1024u * 1024u)

enum {
    BP_PBIN_NUMS       = 0,
    BP_PBIN_NAME       = 1,
    BP_PBIN_STR        = 2,
    BP_PBIN_STR_ARR    = 3,
    BP_PBIN_RAW_SEQ    = 4,
    BP_PBIN_POLY_FILL  = 5,
    BP_PBIN_TEXT_BLOCK = 6,
    BP_PBIN_POLY_STROKE = 7,
    BP_PBIN_DOT_STROKE = 8,
    BP_PBIN_ELLIPSE_CLIP = 9,
    BP_PBIN_POLY_CLIP  = 10,
    BP_PBIN_SEG_STROKE = 11,
    BP_PBIN_RECT_FILL  = 12
};

typedef struct bp_pbin_cmd {
    uint32_t op_code;
    uint32_t arg_off;
    uint32_t str_off;
    uint16_t str_len;
    uint8_t  n_args;
    uint8_t  kind;
} bp_pbin_cmd;

typedef struct bp_pbin_slot {
    bp_pbin_cmd *cmds;
    size_t cmds_len;
    size_t cmds_cap;
    double *nums;
    size_t nums_len;
    size_t nums_cap;
    const uint8_t *raw;
    size_t raw_len;
    uint8_t *raw_own;      /* per-slot frozen copy of raw bytes (async replay) */
    size_t raw_own_cap;
    size_t head_off;
    size_t tail_off;
    size_t tail_len;
    uint64_t global_off;
    bool active;
    bool ok;
    bool has_full_raw;
    bool tail_in_own;
    const bp_dlist_tj_elem *tjs; /* display-list TJ elements (wired replay only) */
} bp_pbin_slot;

typedef struct bp_pbin_ctx {
    bp_doc *doc;
    bp_arena *arena;
    const bp_val *resources;
    bp_mat base_ctm;
    bp_surface *surf;
    int num_threads;
    int depth;

    bp_gstate gs_stack[BP_MAX_GSTATE];
    int gs_top;
    bp_path path;
    bp_rect_batch rbatch;
    double stag_x[16], stag_y[16];
    int stag_n;
    bool stag_closed;
    int pending_clip;

    bp_tok_buf tb;
    bp_res_cache rc;
    bp_func_cache fc;

    /* Double-buffered parsed slots: the inflate/parse pipeline fills one bank
     * while a dedicated replay thread paints the other, so parsing overlaps
     * the serial replay of the previous wave. Each bank is bounded: raw token
     * copies are charged against bank_raw_cap and released as soon as their
     * wave is painted; cmds/nums are trimmed back to small floors after every
     * replay. When a wave cannot be copied into its bank (budget exhausted or
     * allocation failure) it is replayed synchronously on the coordinator,
     * which keeps bank lifetime and painting order identical to serial. */
    bp_pbin_slot slots[BP_PBIN_REPLAY_BANKS][BP_PBIN_MAX_SLOTS];
    int n_slots;
    _Atomic int slot_bank;
    size_t bank_raw_cap;                               /* per-bank copy budget */
    _Atomic size_t bank_raw_used[BP_PBIN_REPLAY_BANKS]; /* charged this wave */
    _Atomic int bank_fallback[BP_PBIN_REPLAY_BANKS];   /* wave must replay inline */
    pthread_t replay_tid;
    pthread_mutex_t replay_mu;
    pthread_cond_t replay_cv;
    pthread_cond_t replay_free_cv;
    int rq[BP_PBIN_REPLAY_BANKS];
    int rq_head, rq_tail, rq_n;
    bool replay_thread;
    bool replay_stop;
    int replay_err;
    bool ring_mode;
    _Atomic int ring_slot_state[BP_PBIN_MAX_SLOTS]; /* 0=free, 1=ready */
    _Atomic int ring_next_z;
    _Atomic int ring_waiters;

    uint8_t *seam_buf;
    size_t seam_len;
    size_t seam_cap;

    bp_oc_state oc;
    bp_clip_aa *aa;
    bp_clip_batch_item *cbatch_pool;
} bp_pbin_ctx;

enum { BP_CLIP_BATCH_CAP = 1024 };

static void bp_pbin_aa_finish(bp_pbin_ctx *ctx) {
    if (!ctx || !ctx->aa) return;
    bp_clip_aa_finish(ctx->aa, ctx->surf);
    ctx->aa = NULL;
}

static inline bool bp_pbin_ensure_cmd(bp_pbin_slot *s, size_t need) {
    if (s->cmds_len + need <= s->cmds_cap) return true;
    size_t ncap = s->cmds_cap ? s->cmds_cap * 2u : 8192u;
    while (ncap < s->cmds_len + need) ncap *= 2u;
    bp_pbin_cmd *nc = (bp_pbin_cmd *)realloc(s->cmds, ncap * sizeof(bp_pbin_cmd));
    if (!nc) return false;
    s->cmds = nc;
    s->cmds_cap = ncap;
    return true;
}

static inline bool bp_pbin_ensure_num(bp_pbin_slot *s, size_t need) {
    if (s->nums_len + need <= s->nums_cap) return true;
    size_t ncap = s->nums_cap ? s->nums_cap * 2u : 32768u;
    while (ncap < s->nums_len + need) ncap *= 2u;
    double *nn = (double *)realloc(s->nums, ncap * sizeof(double));
    if (!nn) return false;
    s->nums = nn;
    s->nums_cap = ncap;
    return true;
}

#define BP_PBIN_STAGE_CAP 32
static inline int bp_pbin_stage_flush(bp_pbin_slot *s, bp_pbin_cmd *stg, int *st_n) {
    int n = *st_n;
    if (n <= 0) return 0;
    if (!bp_pbin_ensure_cmd(s, (size_t)n)) return -1;
    memcpy(s->cmds + s->cmds_len, stg, (size_t)n * sizeof(*stg));
    s->cmds_len += (size_t)n;
    *st_n = 0;
    return 0;
}
static inline bp_pbin_cmd *bp_pbin_tail_at(bp_pbin_cmd *stg, bp_pbin_slot *s, size_t idx) {
    if (idx < s->cmds_len) return &s->cmds[idx];
    return &stg[idx - s->cmds_len];
}

/* Polygon with "faithful straight" curve sides: a cubic whose two control
 * points both sit on the end points of its chord has both control distances
 * 0, so the flattening test accepts it as flat on the first frame and it
 * contributes exactly the straight segment between its end points.  That
 * covers "c" with all four control coordinates equal to the endpoints, "v"
 * whose implicit first control is the current point, and "y" whose implicit
 * second control is the target.  Generators emit millions of 8-gon fills this
 * way; folding them into BP_PBIN_POLY_FILL replays each as one command
 * instead of move + 7-8 curve calls + close.  Straight l sides are accepted
 * too, so the trailing command (cmds[tot-1]) may be a line or a curve;
 * pure-l polygons are folded by the caller. */
static bool bp_pbin_fold_curve_poly(bp_pbin_slot *s, bp_pbin_cmd *stg, int *stg_n,
                                    size_t tot, uint32_t op_code) {
    if (tot < 4) return false;
    size_t idx = tot;
    bp_pbin_cmd *last = bp_pbin_tail_at(stg, s, idx - 1);
    if (last->op_code == BP_OP1('h') && last->kind == BP_PBIN_NUMS) idx--;
    if (idx == 0) return false;
    last = bp_pbin_tail_at(stg, s, idx - 1);
    if (last->kind != BP_PBIN_NUMS ||
        (last->op_code != BP_OP1('c') && last->op_code != BP_OP1('v') && last->op_code != BP_OP1('y') &&
         last->op_code != BP_OP1('l'))) {
        return false;
    }
    size_t scan = idx;
    int nseg = 0;
    while (scan > 0 && nseg < 15) {
        const bp_pbin_cmd *sc = bp_pbin_tail_at(stg, s, scan - 1);
        if (sc->kind != BP_PBIN_NUMS) break;
        if (sc->op_code == BP_OP1('l') && sc->n_args == 2) { scan--; nseg++; }
        else if (sc->op_code == BP_OP1('c') && sc->n_args == 6) { scan--; nseg++; }
        else if ((sc->op_code == BP_OP1('v') || sc->op_code == BP_OP1('y')) && sc->n_args == 4) { scan--; nseg++; }
        else break;
    }
    if (nseg < 2 || nseg > 15 || scan == 0) return false;
    const bp_pbin_cmd *mcmd = bp_pbin_tail_at(stg, s, scan - 1);
    if (mcmd->op_code != BP_OP1('m') || mcmd->kind != BP_PBIN_NUMS || mcmd->n_args != 2) return false;
    size_t m_idx = scan - 1;
    if (m_idx >= s->cmds_len) return false;
    /* The argument block must be contiguous and end at nums_len. */
    if (mcmd->arg_off + 2u > (uint32_t)s->nums_len) return false;
    uint32_t pos = mcmd->arg_off + 2u;
    for (size_t k = m_idx + 1; k < idx; k++) {
        const bp_pbin_cmd *kc = bp_pbin_tail_at(stg, s, k);
        if (kc->arg_off != pos) return false;
        pos += kc->n_args;
    }
    if (pos != (uint32_t)s->nums_len) return false;
    bool prev_clean = false;
    if (m_idx > 0) {
        const bp_pbin_cmd *pr = bp_pbin_tail_at(stg, s, m_idx - 1);
        prev_clean = (pr->kind == BP_PBIN_POLY_FILL ||
                      pr->kind == BP_PBIN_TEXT_BLOCK ||
                      pr->op_code == BP_OP2('r', 'g') ||
                      pr->op_code == BP_OP1('g') ||
                      pr->op_code == BP_OP2('s', 'c') ||
                      pr->op_code == BP_OP3('s', 'c', 'n') ||
                      pr->op_code == BP_OP1('f') ||
                      pr->op_code == BP_OP1('F') ||
                      pr->op_code == BP_OP1('S') ||
                      pr->op_code == BP_OP2('E', 'T'));
    }
    if (!prev_clean) return false;
    /* Pass 1: verify every curve side is degenerate to its chord.  "On the
     * end point" allows for the last-bit rounding of the fast decimal reader:
     * equal coordinates written differently ("4123.74" vs "4123.7400") differ
     * by 1-2 ulp.  The budget stays far below the smallest cubic flatness the
     * replay uses (1e-6 user units), so a side passing this test is still
     * accepted as flat on the first frame, which emits exactly one line to
     * its end point. */
    const double *mv = s->nums + mcmd->arg_off;
    double sx = mv[0], sy = mv[1];
    for (size_t k = m_idx + 1; k < idx; k++) {
        const bp_pbin_cmd *kc = bp_pbin_tail_at(stg, s, k);
        const double *v = s->nums + kc->arg_off;
        if (kc->op_code == BP_OP1('l')) {
            sx = v[0]; sy = v[1];
            continue;
        }
        double ex, ey, c1x, c1y, c2x, c2y;
        if (kc->op_code == BP_OP1('c')) {
            c1x = v[0]; c1y = v[1]; c2x = v[2]; c2y = v[3];
            ex = v[4]; ey = v[5];
        } else if (kc->op_code == BP_OP1('v')) {
            c1x = sx; c1y = sy; c2x = v[0]; c2y = v[1];
            ex = v[2]; ey = v[3];
        } else {
            c1x = v[0]; c1y = v[1]; c2x = ex = v[2]; c2y = ey = v[3];
        }
        double m = fabs(sx);
        if (fabs(sy) > m) m = fabs(sy);
        if (fabs(ex) > m) m = fabs(ex);
        if (fabs(ey) > m) m = fabs(ey);
        double eps = 4e-15 * m;
        if (eps < 1e-9) eps = 1e-9;
        if (eps > 5e-7) eps = 5e-7;
        bool at_start1 = fabs(c1x - sx) <= eps && fabs(c1y - sy) <= eps;
        bool at_end1 = fabs(c1x - ex) <= eps && fabs(c1y - ey) <= eps;
        bool at_start2 = fabs(c2x - sx) <= eps && fabs(c2y - sy) <= eps;
        bool at_end2 = fabs(c2x - ex) <= eps && fabs(c2y - ey) <= eps;
        if (!((at_start1 || at_end1) && (at_start2 || at_end2))) return false;
        sx = ex; sy = ey;
    }
    /* Pass 2: compact vertices in place (dest <= source). */
    size_t wr = mcmd->arg_off + 2u;
    for (size_t k = m_idx + 1; k < idx; k++) {
        const bp_pbin_cmd *kc = bp_pbin_tail_at(stg, s, k);
        const double *v = s->nums + kc->arg_off;
        if (kc->op_code == BP_OP1('l')) {
            s->nums[wr++] = v[0];
            s->nums[wr++] = v[1];
        } else if (kc->op_code == BP_OP1('c')) {
            s->nums[wr++] = v[4];
            s->nums[wr++] = v[5];
        } else {
            s->nums[wr++] = v[2];
            s->nums[wr++] = v[3];
        }
    }
    bp_pbin_cmd *mc = &s->cmds[m_idx];
    mc->op_code = op_code;
    mc->kind = BP_PBIN_POLY_FILL;
    mc->n_args = (uint8_t)(nseg + 1);
    mc->str_off = 0;
    mc->str_len = 0;
    size_t keep = m_idx + 1;
    if (keep >= s->cmds_len) *stg_n = (int)(keep - s->cmds_len);
    else { s->cmds_len = keep; *stg_n = 0; }
    s->nums_len = wr;
    return true;
}

static bool bp_pbin_seam_reserve(bp_pbin_ctx *ctx, size_t need) {
    if (need <= ctx->seam_cap) return true;
    size_t ncap = ctx->seam_cap ? ctx->seam_cap * 2u : 4096u;
    while (ncap < need) ncap *= 2u;
    uint8_t *nb = (uint8_t *)realloc(ctx->seam_buf, ncap);
    if (!nb) return false;
    ctx->seam_buf = nb;
    ctx->seam_cap = ncap;
    return true;
}

static inline bool bp_pbin_is_non_op_word(const uint8_t *s, size_t n) {
    if (n == 4 && (memcmp(s, "true", 4) == 0 || memcmp(s, "null", 4) == 0)) return true;
    if (n == 5 && memcmp(s, "false", 5) == 0) return true;
    return false;
}

/* Scan a raw PDF content slice to find the last clean top-level operator boundary
 * and determine whether the entire slice ended cleanly at top-level with no pending operands. */
static size_t bp_pbin_scan_seam(const uint8_t *buf, size_t len, bool *ended_clean) {
    size_t p = 0;
    size_t last_safe = 0;
    int arr_depth = 0;
    int dict_depth = 0;
    bool saw_tok = false;
    bool last_was_op = false;
    bool clean = true;

    while (p < len) {
        while (p < len && (bp_cc[buf[p]] & BP_CC_WS)) p++;
        if (p >= len) break;
        uint8_t c = buf[p];
        if (c == '%') {
            p++;
            while (p < len && buf[p] != '\n' && buf[p] != '\r') p++;
            if (p >= len) { clean = false; break; }
            continue;
        }
        saw_tok = true;
        if (c == '(') {
            p++;
            int depth = 1;
            while (p < len && depth > 0) {
                uint8_t ch = buf[p++];
                if (ch == '\\') {
                    if (p >= len) { clean = false; goto done; }
                    p++;
                } else if (ch == '(') {
                    depth++;
                } else if (ch == ')') {
                    depth--;
                }
            }
            if (depth != 0) { clean = false; break; }
            last_was_op = false;
        } else if (c == '<') {
            if (p + 1 < len && buf[p + 1] == '<') {
                dict_depth++;
                p += 2;
                last_was_op = false;
            } else {
                p++;
                while (p < len && buf[p] != '>') p++;
                if (p >= len) { clean = false; break; }
                p++;
                last_was_op = false;
            }
        } else if (c == '>') {
            if (p + 1 < len && buf[p + 1] == '>') {
                dict_depth--;
                if (dict_depth < 0) { clean = false; break; }
                p += 2;
                last_was_op = false;
            } else {
                clean = false;
                break;
            }
        } else if (c == '[') {
            arr_depth++;
            p++;
            last_was_op = false;
        } else if (c == ']') {
            arr_depth--;
            if (arr_depth < 0) { clean = false; break; }
            p++;
            last_was_op = false;
        } else if (c == '/') {
            p++;
            while (p < len && !(bp_cc[buf[p]] & BP_CC_STOP)) p++;
            if (p >= len) { clean = false; break; }
            last_was_op = false;
        } else {
            size_t t0 = p;
            while (p < len && !(bp_cc[buf[p]] & BP_CC_STOP)) p++;
            if (p >= len) { clean = false; break; }
            size_t tn = p - t0;
            if ((bp_cc[buf[t0]] & BP_CC_NUM0) || bp_pbin_is_non_op_word(buf + t0, tn)) {
                last_was_op = false;
            } else if (tn == 2 && buf[t0] == 'B' && buf[t0 + 1] == 'I') {
                /* Inline image: skip dictionary + payload + EI inside this
                 * buffer so the clean boundary moves past it; if any part is
                 * missing the seam is not clean and the raw path takes over. */
                bool skipped = false;
                if (arr_depth == 0 && dict_depth == 0) {
                    const uint8_t *ip = buf + p;
                    const uint8_t *ie = buf + len;
                    if (bp_inl_skip_scan(&ip, &ie, NULL, false)) {
                        p = (size_t)(ip - buf);
                        last_was_op = true;
                        last_safe = p;
                        skipped = true;
                    }
                }
                if (!skipped) { clean = false; break; }
            } else if (arr_depth == 0 && dict_depth == 0) {
                last_was_op = true;
                last_safe = p;
            } else {
                last_was_op = false;
            }
        }
    }
done:
    *ended_clean = clean && arr_depth == 0 && dict_depth == 0 && (!saw_tok || last_was_op);
    return last_safe;
}

static inline void bp_pbin_flush_stag(bp_pbin_ctx *ctx) {
    if (ctx->stag_n > 0) {
        bp_path_move(&ctx->path, ctx->stag_x[0], ctx->stag_y[0]);
        for (int k = 1; k < ctx->stag_n; k++) bp_path_line(&ctx->path, ctx->stag_x[k], ctx->stag_y[k]);
        if (ctx->stag_closed) bp_path_close(&ctx->path);
        ctx->stag_n = 0;
        ctx->stag_closed = false;
    }
}

static inline bool bp_stag_is_aa_rect(const double *sx, const double *sy, int n,
                                      double *ux0, double *uy0, double *ux1, double *uy1) {
    if (n < 4 || n > 8) return false;
    double rx[8], ry[8];
    int rn = 0;
    if (n == 4) {
        for (int k = 0; k < 4; k++) { rx[k] = sx[k]; ry[k] = sy[k]; }
        rn = 4;
    } else {
        for (int k = 0; k < n; k++) {
            double px = sx[k], py = sy[k];
            int kp = (k + n - 1) % n;
            int kn = (k + 1) % n;
            double ax = sx[kp], ay = sy[kp];
            double bx = sx[kn], by = sy[kn];
            bool on_h = fabs(ay - py) < 1e-9 && fabs(by - py) < 1e-9 &&
                        ((ax <= px && px <= bx) || (bx <= px && px <= ax));
            bool on_v = fabs(ax - px) < 1e-9 && fabs(bx - px) < 1e-9 &&
                        ((ay <= py && py <= by) || (by <= py && py <= ay));
            if (on_h || on_v) continue;
            if (fabs(ax - px) >= 1e-9 && fabs(ay - py) >= 1e-9) return false;
            if (rn >= 8) return false;
            rx[rn] = px; ry[rn] = py; rn++;
        }
        if (rn != 4) return false;
    }
    bool e01_h = fabs(ry[0] - ry[1]) < 1e-9;
    bool e01_v = fabs(rx[0] - rx[1]) < 1e-9;
    bool ok = (e01_h && fabs(rx[1] - rx[2]) < 1e-9 && fabs(ry[2] - ry[3]) < 1e-9 && fabs(rx[3] - rx[0]) < 1e-9) ||
              (e01_v && fabs(ry[1] - ry[2]) < 1e-9 && fabs(rx[2] - rx[3]) < 1e-9 && fabs(ry[3] - ry[0]) < 1e-9);
    if (!ok) return false;
    *ux0 = rx[0] < rx[2] ? rx[0] : rx[2];
    *ux1 = rx[0] > rx[2] ? rx[0] : rx[2];
    *uy0 = ry[0] < ry[2] ? ry[0] : ry[2];
    *uy1 = ry[0] > ry[2] ? ry[0] : ry[2];
    return true;
}

/* Execute a single parsed operator (used for seams and fallback/raw slices). */
static void bp_pbin_exec_one_op(bp_pbin_ctx *ctx, uint32_t op_code,
                                const bp_op_val *ops, int n_ops,
                                const uint8_t **pp, const uint8_t *end) {
    if (ctx->oc.skip > 0 && op_code == BP_OP2('B', 'I')) {
        if (pp) bp_skip_inline_image(pp, &end, NULL);
        return;
    }
    if (!bp_oc_gate(ctx->doc, ctx->arena, ctx->resources, &ctx->tb, ops, n_ops,
                    op_code, &ctx->oc)) return;
    bp_gstate *gs = &ctx->gs_stack[ctx->gs_top];
    if (ctx->oc.skip > 0 && bp_oc_is_text_show_op(op_code)) {
        int saved_rm = gs->render_mode;
        gs->render_mode = 3;
        bp_exec_cold_op(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources,
                        ctx->base_ctm, ctx->surf, ctx->num_threads, ctx->depth,
                        ctx->gs_stack, &ctx->gs_top, &ctx->path, &ctx->pending_clip,
                        ops, n_ops, &ctx->tb, op_code, NULL, NULL);
        ctx->gs_stack[ctx->gs_top].render_mode = saved_rm;
        return;
    }
    switch (op_code) {
    case BP_OP1('m'):
        if (n_ops >= 2) {
            double x = (ops[n_ops - 2].kind == TOK_NUM) ? ops[n_ops - 2].u.num : 0.0;
            double y = (ops[n_ops - 1].kind == TOK_NUM) ? ops[n_ops - 1].u.num : 0.0;
            if (ctx->path.pt_len == 0 && ctx->stag_n == 0 &&
                (ctx->rbatch.len == 0 ||
                 (fabs(gs->ctm.b) < 1e-12 && fabs(gs->ctm.c) < 1e-12 &&
                  memcmp(&ctx->rbatch.ctm, &gs->ctm, sizeof(bp_mat)) == 0))) {
                ctx->stag_x[0] = x;
                ctx->stag_y[0] = y;
                ctx->stag_n = 1;
                ctx->stag_closed = false;
                return;
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            bp_path_move(&ctx->path, x, y);
        }
        return;
    case BP_OP1('l'):
        if (n_ops >= 2) {
            double x = (ops[n_ops - 2].kind == TOK_NUM) ? ops[n_ops - 2].u.num : 0.0;
            double y = (ops[n_ops - 1].kind == TOK_NUM) ? ops[n_ops - 1].u.num : 0.0;
            if (ctx->stag_n > 0 && ctx->stag_n < 16 && !ctx->stag_closed && ctx->path.pt_len == 0) {
                ctx->stag_x[ctx->stag_n] = x;
                ctx->stag_y[ctx->stag_n] = y;
                ctx->stag_n++;
                return;
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            bp_path_line(&ctx->path, x, y);
        }
        return;
    case BP_OP2('r', 'e'):
        if (n_ops >= 4) {
            double x = (ops[n_ops - 4].kind == TOK_NUM) ? ops[n_ops - 4].u.num : 0.0;
            double y = (ops[n_ops - 3].kind == TOK_NUM) ? ops[n_ops - 3].u.num : 0.0;
            double w = (ops[n_ops - 2].kind == TOK_NUM) ? ops[n_ops - 2].u.num : 0.0;
            double h = (ops[n_ops - 1].kind == TOK_NUM) ? ops[n_ops - 1].u.num : 0.0;
            if (ctx->stag_n == 0 && fabs(gs->ctm.b) < 1e-12 && fabs(gs->ctm.c) < 1e-12) {
                double dx0 = gs->ctm.a * x + gs->ctm.e;
                double dx1 = gs->ctm.a * (x + w) + gs->ctm.e;
                double dy0 = gs->ctm.d * y + gs->ctm.f;
                double dy1 = gs->ctm.d * (y + h) + gs->ctm.f;
                if (dx0 > dx1) { double t = dx0; dx0 = dx1; dx1 = t; }
                if (dy0 > dy1) { double t = dy0; dy0 = dy1; dy1 = t; }
                double pad = gs->line_width * bp_mat_scale(gs->ctm) * 2.0 + 4.0;
                if (pad < 8.0) pad = 8.0;
                if (dx1 < -pad || dx0 > (double)ctx->surf->w + pad ||
                    dy1 < -pad || dy0 > (double)ctx->surf->h + pad) {
                    return;
                }
                if (ctx->path.pt_len == 0) {
                    if (ctx->rbatch.len == 0) {
                        ctx->rbatch.ctm = gs->ctm;
                        bp_rect_batch_push(&ctx->rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                        return;
                    } else if (memcmp(&ctx->rbatch.ctm, &gs->ctm, sizeof(bp_mat)) == 0) {
                        bp_rect_batch_push(&ctx->rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                        return;
                    }
                }
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            bp_path_rect(&ctx->path, x, y, w, h);
        }
        return;
    case BP_OP1('h'):
        if (ctx->stag_n >= 4 && ctx->stag_n <= 8 && !ctx->stag_closed && ctx->path.pt_len == 0 &&
            fabs(gs->ctm.b) < 1e-12 && fabs(gs->ctm.c) < 1e-12) {
            double ux0, uy0, ux1, uy1;
            if (bp_stag_is_aa_rect(ctx->stag_x, ctx->stag_y, ctx->stag_n, &ux0, &uy0, &ux1, &uy1)) {
                double dx0 = gs->ctm.a * ux0 + gs->ctm.e;
                double dx1 = gs->ctm.a * ux1 + gs->ctm.e;
                double dy0 = gs->ctm.d * uy0 + gs->ctm.f;
                double dy1 = gs->ctm.d * uy1 + gs->ctm.f;
                if (dx0 > dx1) { double t = dx0; dx0 = dx1; dx1 = t; }
                if (dy0 > dy1) { double t = dy0; dy0 = dy1; dy1 = t; }
                ctx->stag_n = 0;
                ctx->stag_closed = false;
                double pad = gs->line_width * bp_mat_scale(gs->ctm) * 2.0 + 4.0;
                if (pad < 8.0) pad = 8.0;
                if (dx1 < -pad || dx0 > (double)ctx->surf->w + pad ||
                    dy1 < -pad || dy0 > (double)ctx->surf->h + pad) {
                    return;
                }
                if (ctx->rbatch.len == 0) ctx->rbatch.ctm = gs->ctm;
                if (memcmp(&ctx->rbatch.ctm, &gs->ctm, sizeof(bp_mat)) == 0) {
                    bp_rect_batch_push(&ctx->rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                    return;
                }
                bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
                bp_path_rect(&ctx->path, ux0, uy0, ux1 - ux0, uy1 - uy0);
                return;
            }
        }
        if (ctx->stag_n >= 3 && !ctx->stag_closed && ctx->path.pt_len == 0 && ctx->rbatch.len == 0) {
            ctx->stag_closed = true;
            return;
        }
        if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
        bp_pbin_flush_stag(ctx);
        bp_path_close(&ctx->path);
        return;
    case BP_OP1('f'):
    case BP_OP1('F'):
        if (ctx->stag_n == 0 && ctx->rbatch.len > 0 && ctx->path.pt_len == 0 && ctx->pending_clip == 0 &&
            (gs->fill_alpha <= 1e-7f || bp_rect_batch_paint_fill(&ctx->rbatch, gs, ctx->surf, ctx->num_threads))) {
            ctx->rbatch.len = 0;
            return;
        }
        if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
        bp_pbin_flush_stag(ctx);
        if (gs->fill_alpha > 1e-7f || gs->fill_cs == BP_CS_PATTERN) {
            bp_paint_fill(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, gs,
                          &ctx->path, false, ctx->base_ctm, ctx->surf, ctx->num_threads, ctx->depth);
        }
        if (ctx->pending_clip != 0) {
            bp_apply_pending_clip(ctx->surf, gs, &ctx->path, ctx->pending_clip, ctx->surf->w, ctx->surf->h, ctx->num_threads);
            ctx->pending_clip = 0;
        }
        bp_path_reset(&ctx->path);
        return;
    case BP_OP1('S'):
        if (ctx->stag_n == 0 && ctx->rbatch.len > 0 && ctx->path.pt_len == 0 && ctx->pending_clip == 0 &&
            (gs->stroke_alpha <= 1e-7f || bp_rect_batch_paint_stroke(&ctx->rbatch, gs, ctx->surf, ctx->num_threads))) {
            ctx->rbatch.len = 0;
            return;
        }
        if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
        bp_pbin_flush_stag(ctx);
        if (gs->stroke_alpha > 1e-7f) {
            bp_paint_stroke(ctx->doc, ctx->arena, &ctx->fc, ctx->resources, gs,
                            &ctx->path, ctx->surf, ctx->num_threads, ctx->depth);
        }
        if (ctx->pending_clip != 0) {
            bp_apply_pending_clip(ctx->surf, gs, &ctx->path, ctx->pending_clip, ctx->surf->w, ctx->surf->h, ctx->num_threads);
            ctx->pending_clip = 0;
        }
        bp_path_reset(&ctx->path);
        return;
    case BP_OP1('q'):
        if (ctx->gs_top + 1 < BP_MAX_GSTATE) {
            ctx->gs_stack[ctx->gs_top + 1] = *gs;
            ctx->gs_stack[ctx->gs_top + 1].clip_owned = false;
            ctx->gs_stack[ctx->gs_top + 1].text_clip_owned = false;
            ctx->gs_top++;
        }
        return;
    case BP_OP1('Q'):
        if (ctx->gs_top > 0) {
            if (gs->clip_owned && gs->clip_mask) {
                if (ctx->surf->sbatch) bp_surface_flush_sbatch(ctx->surf, ctx->num_threads);
                free(gs->clip_mask);
            }
            bp_text_clip_reset(gs);
            ctx->gs_top--;
        }
        return;
    case BP_OP2('c', 'm'):
        if (n_ops >= 6) {
            bp_mat m = {
                bp_op_num(ops, n_ops, n_ops - 6, 1.0), bp_op_num(ops, n_ops, n_ops - 5, 0.0),
                bp_op_num(ops, n_ops, n_ops - 4, 0.0), bp_op_num(ops, n_ops, n_ops - 3, 1.0),
                bp_op_num(ops, n_ops, n_ops - 2, 0.0), bp_op_num(ops, n_ops, n_ops - 1, 0.0)
            };
            gs->ctm = bp_mat_mul(m, gs->ctm);
        }
        return;
    case BP_OP1('w'): {
        double lw = bp_op_num(ops, n_ops, n_ops - 1, 1.0);
        gs->line_width = lw >= 0.0 ? lw : 0.0;
        return;
    }
    case BP_OP1('g'): {
        float g = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
        gs->fill_cs = BP_CS_GRAY; gs->fill_cs_obj = NULL;
        gs->fill_rgb[0] = gs->fill_rgb[1] = gs->fill_rgb[2] = g;
        return;
    }
    case BP_OP1('G'): {
        float g = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
        gs->stroke_cs = BP_CS_GRAY; gs->stroke_cs_obj = NULL;
        gs->stroke_rgb[0] = gs->stroke_rgb[1] = gs->stroke_rgb[2] = g;
        return;
    }
    case BP_OP2('r', 'g'):
        if (n_ops >= 3) {
            gs->fill_cs = BP_CS_RGB; gs->fill_cs_obj = NULL;
            gs->fill_rgb[0] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 3, 0.0), 0.0f, 1.0f);
            gs->fill_rgb[1] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 2, 0.0), 0.0f, 1.0f);
            gs->fill_rgb[2] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
        }
        return;
    case BP_OP2('R', 'G'):
        if (n_ops >= 3) {
            gs->stroke_cs = BP_CS_RGB; gs->stroke_cs_obj = NULL;
            gs->stroke_rgb[0] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 3, 0.0), 0.0f, 1.0f);
            gs->stroke_rgb[1] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 2, 0.0), 0.0f, 1.0f);
            gs->stroke_rgb[2] = bp_clampf((float)bp_op_num(ops, n_ops, n_ops - 1, 0.0), 0.0f, 1.0f);
        }
        return;
    case BP_OP2('B', 'T'):
        bp_text_clip_reset(gs); /* a new text object starts a new text clip path */
        gs->tm = bp_mat_identity();
        gs->tlm = bp_mat_identity();
        return;
    case BP_OP2('E', 'T'):
        bp_text_clip_end(ctx->surf, gs, ctx->surf->w, ctx->surf->h);
        return;
    case BP_OP2('T', 'd'):
        if (n_ops >= 2) {
            bp_mat t = {1.0, 0.0, 0.0, 1.0,
                        bp_op_num(ops, n_ops, n_ops - 2, 0.0),
                        bp_op_num(ops, n_ops, n_ops - 1, 0.0)};
            gs->tlm = bp_mat_mul(t, gs->tlm);
            gs->tm = gs->tlm;
        }
        return;
    case BP_OP2('T', 'f'):
        if (n_ops >= 2 && ops[n_ops - 2].kind == TOK_NAME) {
            const char *fname = bp_op_name(&ctx->tb, &ops[n_ops - 2]);
            gs->font_size = bp_op_num(ops, n_ops, n_ops - 1, 12.0);
            bp_select_font(ctx->doc, ctx->arena, &ctx->rc, ctx->resources, gs,
                           (const uint8_t *)fname, strlen(fname));
        }
        return;
    case BP_OP2('T', 'm'):
        if (n_ops >= 6) {
            bp_mat t = {
                bp_op_num(ops, n_ops, n_ops - 6, 1.0), bp_op_num(ops, n_ops, n_ops - 5, 0.0),
                bp_op_num(ops, n_ops, n_ops - 4, 0.0), bp_op_num(ops, n_ops, n_ops - 3, 1.0),
                bp_op_num(ops, n_ops, n_ops - 2, 0.0), bp_op_num(ops, n_ops, n_ops - 1, 0.0)
            };
            gs->tm = t;
            gs->tlm = t;
        }
        return;
    case BP_OP2('T', 'j'):
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_STR) {
            const uint8_t *pa = pp ? *pp : NULL;
            if (pa && bp_text_skip_tiny(gs) && bp_next_op_is_ET(pa, end)) return;
            bp_draw_text_bytes(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, ctx->base_ctm, ctx->num_threads,
                               ctx->depth, gs, ctx->tb.str_buf + ops[n_ops - 1].u.str.off,
                               ops[n_ops - 1].u.str.len, ctx->surf, pa, end);
        }
        return;
    case BP_OP2('T', 'J'):
        if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_ARRAY) {
            const uint8_t *pa = pp ? *pp : NULL;
            if (pa && bp_text_skip_tiny(gs) && bp_next_op_is_ET(pa, end)) return;
            size_t st = ops[n_ops - 1].u.arr.start;
            size_t cnt = ops[n_ops - 1].u.arr.count;
            for (size_t k = 0; k < cnt; k++) {
                bp_op_val *it = &ctx->tb.arr_buf[st + k];
                if (it->kind == TOK_STR) {
                    bp_draw_text_bytes(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, ctx->base_ctm, ctx->num_threads,
                                       ctx->depth, gs, ctx->tb.str_buf + it->u.str.off,
                                       it->u.str.len, ctx->surf, (k + 1 == cnt) ? pa : NULL, end);
                } else if (it->kind == TOK_NUM) {
                    bp_tj_adjust(gs, it->u.num);
                }
            }
        }
        return;
    case BP_OP2('B', 'I'):
        if (pp) {
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            bp_inline_image_op(ctx->doc, ctx->arena, &ctx->fc, ctx->resources, gs, ctx->surf,
                               ctx->num_threads, ctx->depth, pp, &end, NULL);
        }
        return;
    default:
        if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
        bp_pbin_flush_stag(ctx);
        bp_exec_cold_op(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources,
                        ctx->base_ctm, ctx->surf, ctx->num_threads, ctx->depth,
                        ctx->gs_stack, &ctx->gs_top, &ctx->path, &ctx->pending_clip,
                        ops, n_ops, &ctx->tb, op_code, NULL, NULL);
        return;
    }
}

static bool bp_page_quad(const double *v, bp_mat m, int w, int h);

static void bp_pbin_exec_raw_slice(bp_pbin_ctx *ctx, const uint8_t *buf, size_t len) {
    if (!buf || len == 0) return;
    const uint8_t *p = buf;
    const uint8_t *end = buf + len;
    bp_op_val ops[BP_MAX_OPS];
    int n_ops = 0;
    char op[32];
    for (;;) {
        bp_op_val tok = bp_next_token_cr(&p, &end, NULL, &ctx->tb, op);
        if (tok.kind == TOK_NONE) break;
        if (tok.kind != TOK_OP) {
            if (n_ops < BP_MAX_OPS) ops[n_ops++] = tok;
            continue;
        }
        if (ctx->aa && ctx->gs_top >= 0) {
            bp_gstate *rgs = &ctx->gs_stack[ctx->gs_top];
            uint32_t rop = tok.op_code;
            if (rop == BP_OP1('n') && ctx->pending_clip != 0) {
                if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
                bp_pbin_flush_stag(ctx);
                if (ctx->path.pt_len > 0 && rgs->clip_mask && ctx->surf->rgba8_direct &&
                    !ctx->surf->rgba && !ctx->surf->rgba16 && !ctx->surf->premul &&
                    bp_gstate_ensure_clip_owned(rgs, ctx->surf->w, ctx->surf->h)) {
                    bp_clip_row *srows = (bp_clip_row *)malloc(3u * (size_t)ctx->surf->h * sizeof(*srows));
                    if (srows) {
                        int ay0 = 0, ay1 = ctx->surf->h;
                        bp_clip_aa_init_rows(ctx->aa, srows, &ay0, &ay1);
                        uint8_t scol[4] = {0};
                        float scf[3] = {0};
                        if (bp_clip_aa_get_color(ctx->aa, scf)) {
                            for (int j = 0; j < 3; j++) scol[j] = bp_f32_to_u8(scf[j]);
                            scol[3] = 255;
                        }
                        bool aa_ok = true;
                        bool shrunk = bp_clip_aa_shrink_rows(&ctx->path, rgs->ctm, ctx->pending_clip == 2,
                                                             ctx->surf, ctx->aa, rgs->clip_mask, srows,
                                                             scol[3] ? scol : NULL, &ay0, &ay1, &aa_ok);
                        free(srows);
                        if (!aa_ok) {
                            bp_clip_aa_destroy(ctx->aa);
                            ctx->aa = NULL;
                        }
                        if (shrunk) {
                            ctx->pending_clip = 0;
                            bp_path_reset(&ctx->path);
                            n_ops = 0;
                            if (ctx->tb.str_len || ctx->tb.arr_len) bp_tok_buf_reset(&ctx->tb);
                            continue;
                        }
                    }
                }
                if (ctx->aa && ctx->path.pt_len > 0 &&
                    !bp_clip_aa_shrink(&ctx->path, rgs->ctm, ctx->pending_clip == 2,
                                       ctx->surf, ctx->aa)) {
                    bp_clip_aa_destroy(ctx->aa);
                    ctx->aa = NULL;
                }
            } else if (!ctx->oc.skip && (rop == BP_OP1('f') || rop == BP_OP1('F') || rop == BP_OP2('f', '*'))) {
                bool full = false;
                if (ctx->pending_clip == 0) {
                    if (ctx->rbatch.len == 1 && !ctx->stag_n && !ctx->path.pt_len) {
                        float rx0, ry0, rx1, ry1;
                        bp_rect_batch_get(&ctx->rbatch, 0, &rx0, &ry0, &rx1, &ry1);
                        full = rx0 <= 0 && ry0 <= 0 && rx1 >= ctx->surf->w && ry1 >= ctx->surf->h;
                    } else if (!ctx->rbatch.len && !ctx->path.pt_len && ctx->stag_n == 4 && !ctx->stag_closed) {
                        double qv[8];
                        for (int q = 0; q < 4; q++) {
                            qv[2*q] = ctx->stag_x[q];
                            qv[2*q+1] = ctx->stag_y[q];
                        }
                        full = bp_page_quad(qv, rgs->ctm, ctx->surf->w, ctx->surf->h);
                    }
                }
                if (!full) {
                    if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
                    bp_pbin_flush_stag(ctx);
                    if (ctx->pending_clip == 0 && ctx->path.pt_len > 0) {
                        double bx0, by0, bx1, by1;
                        full = bp_path_is_axis_rect_dev(&ctx->path, rgs->ctm, &bx0, &by0, &bx1, &by1) &&
                               bx0 <= 0 && by0 <= 0 && bx1 >= ctx->surf->w && by1 >= ctx->surf->h;
                    }
                }
                if (full && rgs->fill_cs != BP_CS_PATTERN && rgs->fill_alpha >= 1.0f &&
                    rgs->bm == BP_BM_NORMAL && !rgs->smask_dict) {
                    /* An opaque full-page fill covers every live sample of the
                     * clip run: record it as the live colour and drop the
                     * redundant paint instead of rasterising it under the
                     * binary clip mask (same contract as the parsed path). */
                    float cf[3] = { rgs->fill_rgb[0], rgs->fill_rgb[1], rgs->fill_rgb[2] };
                    bp_clip_aa_set_color(ctx->aa, cf);
                    ctx->rbatch.len = 0;
                    ctx->stag_n = 0;
                    ctx->stag_closed = false;
                    bp_path_reset(&ctx->path);
                    n_ops = 0;
                    if (ctx->tb.str_len || ctx->tb.arr_len) bp_tok_buf_reset(&ctx->tb);
                    continue;
                }
                bp_pbin_aa_finish(ctx);
            } else {
                bool raw_safe = (rop == BP_OP1('m') || rop == BP_OP1('l') || rop == BP_OP1('c') ||
                                 rop == BP_OP1('v') || rop == BP_OP1('y') || rop == BP_OP1('h') ||
                                 rop == BP_OP1('W') || rop == BP_OP2('W', '*') || rop == BP_OP2('r', 'e') ||
                                 rop == BP_OP2('r', 'g') || rop == BP_OP1('g') || rop == BP_OP2('c', 's') ||
                                 rop == BP_OP2('r', 'i') || rop == BP_OP2('s', 'c') || rop == BP_OP3('s', 'c', 'n') ||
                                 rop == BP_OP1('q') || rop == BP_OP2('c', 'm') ||
                                 rop == BP_OP3('B', 'M', 'C') || rop == BP_OP3('B', 'D', 'C') || rop == BP_OP3('E', 'M', 'C') ||
                                 (rop == BP_OP1('Q') && ctx->gs_top > 0 &&
                                  ctx->gs_stack[ctx->gs_top - 1].clip_mask == rgs->clip_mask));
                if (!raw_safe) bp_pbin_aa_finish(ctx);
            }
        }
        bp_pbin_exec_one_op(ctx, tok.op_code, ops, n_ops, &p, end);
        n_ops = 0;
        if (ctx->tb.str_len || ctx->tb.arr_len) bp_tok_buf_reset(&ctx->tb);
    }
}

/* Freeze the raw bytes needed by async replay for a parsed chunk.
 * When s->ok==true and either full==false or referenced strings are small,
 * compact only head + tail + referenced cmd->str slices into s->raw_own
 * (~500 B instead of ~350 KB), avoiding hundreds of MB of memcpy traffic. */
static void bp_pbin_freeze_raw(bp_pbin_ctx *ctx, int bank, bp_pbin_slot *s,
                               const uint8_t *data, size_t len, bool full) {
    bool can_compact = s->ok;
    size_t str_bytes = 0;
    if (can_compact && full) {
        for (size_t i = 0; i < s->cmds_len; i++) {
            uint8_t k = s->cmds[i].kind;
            if (s->cmds[i].str_len > 0 && k != BP_PBIN_DOT_STROKE && k != BP_PBIN_SEG_STROKE && k != BP_PBIN_RECT_FILL) {
                str_bytes += s->cmds[i].str_len;
            }
        }
        size_t hlen0 = s->head_off;
        size_t tlen0 = (len > s->tail_off) ? (len - s->tail_off) : 0u;
        if (hlen0 + tlen0 + str_bytes >= len / 2u) can_compact = false;
    }
    if (can_compact) {
        size_t hlen = s->head_off;
        size_t tlen = (len > s->tail_off) ? (len - s->tail_off) : 0u;
        size_t need = hlen + tlen + str_bytes;
        s->has_full_raw = false;
        s->tail_in_own = true;
        s->tail_len = tlen;
        if (need == 0) {
            s->raw = NULL;
            return;
        }
        bool copy = ctx->ring_mode || atomic_load_explicit(&ctx->bank_fallback[bank], memory_order_relaxed) == 0;
        if (copy && !ctx->ring_mode) {
            size_t used = atomic_fetch_add_explicit(&ctx->bank_raw_used[bank], need, memory_order_relaxed);
            if (need > ctx->bank_raw_cap || used > ctx->bank_raw_cap - need) copy = false;
        }
        if (copy) {
            if (!s->raw_own || s->raw_own_cap < need) {
                uint8_t *nb = (uint8_t *)malloc(need);
                if (nb) {
                    free(s->raw_own);
                    s->raw_own = nb;
                    s->raw_own_cap = need;
                } else {
                    copy = false;
                }
            }
            if (copy) {
                if (hlen > 0) memcpy(s->raw_own, data, hlen);
                if (tlen > 0) memcpy(s->raw_own + hlen, data + s->tail_off, tlen);
                if (str_bytes > 0) {
                    size_t pos = hlen + tlen;
                    for (size_t i = 0; i < s->cmds_len; i++) {
                        uint8_t k = s->cmds[i].kind;
                        uint16_t sl = s->cmds[i].str_len;
                        if (sl > 0 && k != BP_PBIN_DOT_STROKE && k != BP_PBIN_SEG_STROKE && k != BP_PBIN_RECT_FILL) {
                            memcpy(s->raw_own + pos, data + s->cmds[i].str_off, sl);
                            s->cmds[i].str_off = (uint32_t)pos;
                            pos += sl;
                        }
                    }
                }
                s->raw = s->raw_own;
                return;
            }
        }
        atomic_store_explicit(&ctx->bank_fallback[bank], 1, memory_order_relaxed);
        s->raw = data;
        s->has_full_raw = true;
        s->tail_in_own = false;
        s->tail_len = 0;
        return;
    }
    s->has_full_raw = true;
    s->tail_in_own = false;
    s->tail_len = 0;
    if (len == 0) {
        s->raw = data;
        return;
    }
    bool copy = ctx->ring_mode || atomic_load_explicit(&ctx->bank_fallback[bank], memory_order_relaxed) == 0;
    if (copy && !ctx->ring_mode) {
        size_t used = atomic_fetch_add_explicit(&ctx->bank_raw_used[bank], len, memory_order_relaxed);
        if (len > ctx->bank_raw_cap || used > ctx->bank_raw_cap - len) copy = false;
    }
    if (copy && s->raw_own && s->raw_own_cap >= len) {
        memcpy(s->raw_own, data, len);
        s->raw = s->raw_own;
        return;
    }
    uint8_t *nb = copy ? (uint8_t *)malloc(len) : NULL;
    if (nb) {
        memcpy(nb, data, len);
        free(s->raw_own);
        s->raw_own = nb;
        s->raw_own_cap = len;
        s->raw = nb;
    } else {
        atomic_store_explicit(&ctx->bank_fallback[bank], 1, memory_order_relaxed);
        s->raw = data;
    }
}

/* Worker callback: runs IN PARALLEL across 4..16 threads on decoded wave chunks. */
static inline bool bp_pbin_fast_dec(const uint8_t **pp, const uint8_t *fast_end, double *out) {
    static const double inv10[10] = {
        1.0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7, 1e-8, 1e-9
    };
    const uint8_t *p = *pp;
    while (p < fast_end && (bp_cc[*p] & BP_CC_WS)) p++;
    if (p >= fast_end) return false;
    const uint8_t *q = p;
    int neg = 0;
    if (*q == '-') { neg = 1; q++; }
    else if (*q == '+') { q++; }
    uint64_t mant = 0;
    const uint8_t *istart = q;
    unsigned dig;
    while ((dig = (unsigned)(*q - '0')) < 10u) {
        mant = mant * 10u + (uint64_t)dig;
        q++;
    }
    size_t idig = (size_t)(q - istart);
    if (idig > 12u) return false;
    double val;
    size_t fdig = 0;
    if (*q == '.') {
        q++;
        while (fdig < 8u && (dig = (unsigned)(*q - '0')) < 10u) {
            mant = mant * 10u + (uint64_t)dig;
            q++;
            fdig++;
        }
        if ((unsigned)(*q - '0') < 10u) return false;
        val = (double)mant * inv10[fdig];
    } else {
        val = (double)mant;
    }
    if ((idig + fdig) == 0u || !(bp_cc[*q] & BP_CC_STOP)) return false;
    *out = neg ? -val : val;
    *pp = q;
    return true;
}

static int bp_pbin_on_chunk(int tid, uint64_t global_off,
                            const uint8_t *data, size_t len, void *vctx) {
    bp_pbin_ctx *ctx = (bp_pbin_ctx *)vctx;
    int bank = 0;
    int slot_idx = tid;
    if (ctx->ring_mode) {
        if (tid < 0) return -1;
        slot_idx = tid % BP_PBIN_RING_SLOTS;
        if (atomic_load_explicit(&ctx->ring_slot_state[slot_idx], memory_order_acquire) != 0) {
            pthread_mutex_lock(&ctx->replay_mu);
            atomic_fetch_add_explicit(&ctx->ring_waiters, 1, memory_order_relaxed);
            while (atomic_load_explicit(&ctx->ring_slot_state[slot_idx], memory_order_acquire) != 0 &&
                   ctx->replay_err == 0) {
                pthread_cond_wait(&ctx->replay_free_cv, &ctx->replay_mu);
            }
            atomic_fetch_sub_explicit(&ctx->ring_waiters, 1, memory_order_relaxed);
            int rerr = ctx->replay_err;
            pthread_mutex_unlock(&ctx->replay_mu);
            if (rerr != 0) return -1;
        }
    } else {
        if (tid < 0 || tid >= BP_PBIN_MAX_SLOTS) return -1;
        bank = atomic_load_explicit(&ctx->slot_bank, memory_order_acquire);
    }
    bp_pbin_slot *s = &ctx->slots[bank][slot_idx];
    s->raw = data;
    s->raw_len = len;
    s->global_off = global_off;
    s->cmds_len = 0;
    s->nums_len = 0;
    s->head_off = 0;
    s->tail_off = 0;
    s->tail_len = 0;
    s->active = (len > 0 && data != NULL);
    s->ok = false;
    s->has_full_raw = true;
    s->tail_in_own = false;
    bool needs_raw = false;

    if (len == 0 || !data) {
        goto ring_publish;
    }
    if (len < 128u) {
        bp_pbin_freeze_raw(ctx, bank, s, data, len, true);
        goto ring_publish;
    }

    static const double inv_pow10[19] = {
        1.0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7, 1e-8, 1e-9,
        1e-10, 1e-11, 1e-12, 1e-13, 1e-14, 1e-15, 1e-16, 1e-17, 1e-18
    };
    static const uint64_t pow10_u64[16] = {
        1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL,
        100000000ULL, 1000000000ULL, 10000000000ULL, 100000000000ULL,
        1000000000000ULL, 10000000000000ULL, 100000000000000ULL, 1000000000000000ULL
    };

    const uint8_t *p = data;
    const uint8_t *end = data + len;
    const uint8_t *fast_end = end - 64u;

    /* For chunks after byte 0, advance head_off to right after the first likely top-level operator.
     * on_wave verifies the combined seam rigorously with bp_pbin_scan_seam and falls back if unclean. */
    if (global_off > 0) {
        const uint8_t *lim = data + (len < 4096u ? len - 64u : 4096u);
        /* Skip potential partial token at byte 0 */
        while (p < lim && !(bp_cc[*p] & BP_CC_WS)) p++;
        bool found_op = false;
        while (p < lim) {
            while (p < lim && (bp_cc[*p] & BP_CC_WS)) p++;
            if (p >= lim) break;
            uint8_t c = *p;
            if (c == '(' || c == '<' || c == '[' || c == '%' || c == '/' || (bp_cc[c] & BP_CC_NUM0)) {
                /* Skip token coarsely */
                if (c == '(') {
                    p++;
                    int dp = 1;
                    while (p < lim && dp > 0) {
                        if (*p == '\\') { p += 2; continue; }
                        if (*p == '(') dp++;
                        else if (*p == ')') dp--;
                        p++;
                    }
                } else if (c == '%') {
                    while (p < lim && *p != '\n' && *p != '\r') p++;
                } else if (c == '<') {
                    p++;
                    while (p < lim && *p != '>') p++;
                    if (p < lim) p++;
                } else if (c == '[') {
                    p++;
                    while (p < lim && *p != ']') p++;
                    if (p < lim) p++;
                } else {
                    p++;
                    while (p < lim && !(bp_cc[*p] & BP_CC_STOP)) p++;
                }
                continue;
            }
            if (!(bp_cc[c] & BP_CC_DELIM)) {
                const uint8_t *t0 = p;
                while (p < lim && !(bp_cc[*p] & BP_CC_STOP)) p++;
                size_t tn = (size_t)(p - t0);
                if (tn >= 1 && tn <= 3 && !bp_pbin_is_non_op_word(t0, tn) &&
                    !(tn == 2 && t0[0] == 'B' && t0[1] == 'I') &&
                    !(tn == 2 && t0[0] == 'I' && t0[1] == 'D') &&
                    !(tn == 2 && t0[0] == 'E' && t0[1] == 'I') &&
                    p < lim && (bp_cc[*p] & BP_CC_WS)) {
                    p++;
                    s->head_off = (size_t)(p - data);
                    found_op = true;
                    break;
                }
            } else {
                p++;
            }
        }
        if (!found_op) { bp_pbin_freeze_raw(ctx, bank, s, data, len, true); goto ring_publish; }
    }

    p = data + s->head_off;
    const uint8_t *op_start = p;
    size_t last_good_end = s->head_off;

    double tmp_nums[16];
    int tmp_n = 0;
    uint32_t tmp_str_off = 0;
    uint16_t tmp_str_len = 0;
    uint8_t tmp_kind = BP_PBIN_NUMS;
    bool tmp_complex = false;
    uint32_t last_tf_off = 0;
    uint16_t last_tf_len = 0;
    bool have_last_tf = false;
    bool tf_repeat = false;
    bp_pbin_cmd stg[BP_PBIN_STAGE_CAP];
    int stg_n = 0;

    while (p < fast_end) {
        if (*p == ' ' || *p == '\n') p++;
        while (p < fast_end && (bp_cc[*p] & BP_CC_WS)) p++;
        if (p >= fast_end) break;

        uint8_t c = *p;
        if (bp_cc[c] & BP_CC_NUM0) {
            const uint8_t *q = p;
            int neg = 0;
            if (*q == '-') { neg = 1; q++; }
            else if (*q == '+') { q++; }
            const uint8_t *istart = q;
            const uint8_t *ilim = istart + 18;
            uint64_t mant = 0;
            unsigned dig;
            size_t idig;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            {
                uint64_t raw8;
                memcpy(&raw8, q, 8);
                uint64_t sub = raw8 - 0x3030303030303030ULL;
                uint64_t bad = (sub | (sub + 0x0606060606060606ULL)) & 0xF0F0F0F0F0F0F0F0ULL;
                if (__builtin_expect(bad != 0ULL, 1)) {
                    unsigned nd = (unsigned)(__builtin_ctzll(bad) >> 3);
                    if (nd > 0u) {
                        uint64_t u = sub << ((8u - nd) << 3);
                        u = ((u & 0x00FF00FF00FF00FFULL) * 10u) + ((u >> 8) & 0x00FF00FF00FF00FFULL);
                        u = ((u & 0x0000FFFF0000FFFFULL) * 100u) + ((u >> 16) & 0x0000FFFF0000FFFFULL);
                        mant = ((u & 0x00000000FFFFFFFFULL) * 10000u) + (u >> 32);
                        q += nd;
                    }
                    idig = nd;
                } else {
                    while (q + 4 <= ilim && (unsigned)(q[3] - '0') < 10u &&
                           (unsigned)(*q - '0') < 10u) {
                        uint32_t sub4;
                        if (!bp_swar_is_4_digits(q, &sub4)) break;
                        mant = mant * 10000u + (uint64_t)bp_swar_val_4_digits(sub4);
                        q += 4;
                    }
                    while (q < ilim && (dig = (unsigned)(*q - '0')) < 10u) {
                        mant = mant * 10u + (uint64_t)dig;
                        q++;
                    }
                    idig = (size_t)(q - istart);
                }
            }
#else
            while (q < ilim && (dig = (unsigned)(*q - '0')) < 10u) {
                mant = mant * 10u + (uint64_t)dig;
                q++;
            }
            idig = (size_t)(q - istart);
#endif
            if (idig <= 18u && (q < ilim || (unsigned)(*q - '0') >= 10u)) {
                double val;
                size_t fdig = 0;
                if (*q == '.') {
                    q++;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                    if (__builtin_expect(idig <= 8u, 1)) {
                        uint64_t raw8;
                        memcpy(&raw8, q, 8);
                        uint64_t sub = raw8 - 0x3030303030303030ULL;
                        uint64_t bad = (sub | (sub + 0x0606060606060606ULL)) & 0xF0F0F0F0F0F0F0F0ULL;
                        if (__builtin_expect(bad != 0ULL, 1)) {
                            unsigned nd = (unsigned)(__builtin_ctzll(bad) >> 3);
                            if (nd > 0u) {
                                uint64_t u = sub << ((8u - nd) << 3);
                                u = ((u & 0x00FF00FF00FF00FFULL) * 10u) + ((u >> 8) & 0x00FF00FF00FF00FFULL);
                                u = ((u & 0x0000FFFF0000FFFFULL) * 100u) + ((u >> 16) & 0x0000FFFF0000FFFFULL);
                                uint64_t frac = ((u & 0x00000000FFFFFFFFULL) * 10000u) + (u >> 32);
                                val = (double)(mant * pow10_u64[nd] + frac) * inv_pow10[nd];
                                fdig = nd;
                                q += nd;
                            } else {
                                val = (double)mant;
                            }
                            goto num_done_frac;
                        }
                    }
#endif
                    if (idig <= 13u && (unsigned)(q[0] - '0') >= 10u) {
                        val = (double)mant;
                    } else if (idig <= 13u && (unsigned)(q[1] - '0') >= 10u) {
                        val = (double)(mant * 10u + (uint64_t)(unsigned)(q[0] - '0')) * 0.1;
                        fdig = 1;
                        q += 1;
                    } else if (idig <= 13u && (unsigned)(q[2] - '0') >= 10u) {
                        val = (double)(mant * 100u + (uint64_t)(unsigned)(q[0] - '0') * 10u +
                                       (uint64_t)(unsigned)(q[1] - '0')) * 0.01;
                        fdig = 2;
                        q += 2;
                    } else if (idig <= 12u && (unsigned)(q[3] - '0') >= 10u) {
                        val = (double)(mant * 1000u + (uint64_t)(unsigned)(q[0] - '0') * 100u +
                                       (uint64_t)(unsigned)(q[1] - '0') * 10u +
                                       (uint64_t)(unsigned)(q[2] - '0')) * 1e-3;
                        fdig = 3;
                        q += 3;
                    } else {
                    const uint8_t *fstart = q;
                    if (idig <= 15u) {
                        const uint8_t *mlim = fstart + (15u - idig);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                        while (q + 4 <= mlim && (unsigned)(q[3] - '0') < 10u &&
                               (unsigned)(*q - '0') < 10u) {
                            uint32_t sub4;
                            if (!bp_swar_is_4_digits(q, &sub4)) break;
                            mant = mant * 10000u + (uint64_t)bp_swar_val_4_digits(sub4);
                            q += 4;
                        }
#endif
                        while (q < mlim && (dig = (unsigned)(*q - '0')) < 10u) {
                            mant = mant * 10u + (uint64_t)dig;
                            q++;
                        }
                        if ((unsigned)(*q - '0') >= 10u) {
                            fdig = (size_t)(q - fstart);
                            val = (double)mant * inv_pow10[fdig];
                        } else {
                            /* >15 total digits: fall back to split int + frac */
                            uint64_t frac_int = mant - (mant / pow10_u64[(size_t)(q - fstart)]) * pow10_u64[(size_t)(q - fstart)];
                            uint64_t int_part = mant / pow10_u64[(size_t)(q - fstart)];
                            const uint8_t *flim = fstart + 18;
                            while (q < flim && (dig = (unsigned)(*q - '0')) < 10u) {
                                frac_int = frac_int * 10u + (uint64_t)dig;
                                q++;
                            }
                            if ((unsigned)(*q - '0') < 10u) { tmp_complex = true; goto skip_complex_tok; }
                            fdig = (size_t)(q - fstart);
                            val = (double)int_part + (double)frac_int * inv_pow10[fdig];
                        }
                    } else {
                        uint64_t frac_int = 0;
                        const uint8_t *flim = fstart + 18;
                        while (q < flim && (dig = (unsigned)(*q - '0')) < 10u) {
                            frac_int = frac_int * 10u + (uint64_t)dig;
                            q++;
                        }
                        if ((unsigned)(*q - '0') < 10u) { tmp_complex = true; goto skip_complex_tok; }
                        fdig = (size_t)(q - fstart);
                        val = (double)mant + (double)frac_int * inv_pow10[fdig];
                    }
                    }
                num_done_frac:;
                } else {
                    val = (double)mant;
                }
                if ((idig + fdig) > 0 && (bp_cc[*q] & BP_CC_STOP)) {
                    if (tmp_n < 16 && tmp_kind <= BP_PBIN_NAME) {
                        tmp_nums[tmp_n++] = neg ? -val : val;
                    } else {
                        tmp_complex = true;
                    }
                    p = q;
                    continue;
                }
            }
            tmp_complex = true;
            goto skip_complex_tok;
        } else if (!(bp_cc[c] & BP_CC_DELIM)) {
            uint8_t c1 = p[1];
            uint32_t op_code = 0;
            size_t oplen = 0;
            if (bp_cc[c1] & BP_CC_STOP) {
                op_code = (uint32_t)c;
                oplen = 1;
            } else {
                uint8_t c2 = p[2];
                if (bp_cc[c2] & BP_CC_STOP) {
                    op_code = (uint32_t)c | ((uint32_t)c1 << 8);
                    oplen = 2;
                } else if (bp_cc[p[3]] & BP_CC_STOP) {
                    op_code = (uint32_t)c | ((uint32_t)c1 << 8) | ((uint32_t)c2 << 16);
                    oplen = 3;
                }
            }
            if (oplen == 0) {
                /* Longer word like true/false/null or rare >3-char op */
                const uint8_t *t0 = p;
                while (p < fast_end && !(bp_cc[*p] & BP_CC_STOP)) p++;
                if (bp_pbin_is_non_op_word(t0, (size_t)(p - t0))) {
                    tmp_complex = true;
                    continue;
                }
                bp_pbin_freeze_raw(ctx, bank, s, data, len, true);
                goto ring_publish; /* bail to sequential */
            }
            if (op_code == BP_OP2('B', 'I')) { bp_pbin_freeze_raw(ctx, bank, s, data, len, true); goto ring_publish; } /* bail on inline image */
            p += oplen;

            if (!tmp_complex && tmp_kind == BP_PBIN_NUMS) {
                /* Collapse degenerate straight-line cubics (v, y, c whose control
                 * points coincide with endpoints) into plain 'l' segments so they
                 * stay out of bp_exec_cold_op and fold into BP_PBIN_POLY_STROKE. */
                if (op_code == BP_OP1('v') && tmp_n == 4 &&
                    tmp_nums[0] == tmp_nums[2] && tmp_nums[1] == tmp_nums[3]) {
                    op_code = BP_OP1('l');
                    tmp_n = 2;
                } else if (op_code == BP_OP1('y') && tmp_n == 4) {
                    size_t tot_p = s->cmds_len + (size_t)stg_n;
                    if (tot_p > 0 && s->nums_len >= 2u) {
                        const bp_pbin_cmd *pcmd = bp_pbin_tail_at(stg, s, tot_p - 1);
                        if (pcmd->kind == BP_PBIN_NUMS && pcmd->n_args == 2 &&
                            (pcmd->op_code == BP_OP1('m') || pcmd->op_code == BP_OP1('l')) &&
                            s->nums[s->nums_len - 2u] == tmp_nums[0] &&
                            s->nums[s->nums_len - 1u] == tmp_nums[1]) {
                            op_code = BP_OP1('l');
                            tmp_nums[0] = tmp_nums[2];
                            tmp_nums[1] = tmp_nums[3];
                            tmp_n = 2;
                        }
                    }
                } else if (op_code == BP_OP1('c') && tmp_n == 6 &&
                           tmp_nums[2] == tmp_nums[4] && tmp_nums[3] == tmp_nums[5]) {
                    size_t tot_p = s->cmds_len + (size_t)stg_n;
                    if (tot_p > 0 && s->nums_len >= 2u) {
                        const bp_pbin_cmd *pcmd = bp_pbin_tail_at(stg, s, tot_p - 1);
                        if (pcmd->kind == BP_PBIN_NUMS && pcmd->n_args == 2 &&
                            (pcmd->op_code == BP_OP1('m') || pcmd->op_code == BP_OP1('l')) &&
                            s->nums[s->nums_len - 2u] == tmp_nums[0] &&
                            s->nums[s->nums_len - 1u] == tmp_nums[1]) {
                            op_code = BP_OP1('l');
                            tmp_nums[0] = tmp_nums[4];
                            tmp_nums[1] = tmp_nums[5];
                            tmp_n = 2;
                        }
                    }
                }
            }
            if (tmp_complex) {
                if (bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                if (!bp_pbin_ensure_cmd(s, 1)) return -1;
                size_t raw_span = (size_t)(p - op_start);
                if (raw_span > 65535u) { bp_pbin_freeze_raw(ctx, bank, s, data, len, true); goto ring_publish; }
                bp_pbin_cmd *cmd = &s->cmds[s->cmds_len++];
                cmd->op_code = op_code;
                cmd->arg_off = 0;
                cmd->str_off = (uint32_t)(op_start - data);
                cmd->str_len = (uint16_t)raw_span;
                cmd->n_args = 0;
                cmd->kind = BP_PBIN_RAW_SEQ;
                have_last_tf = false;
                tf_repeat = false;
            } else if (op_code == BP_OP1('m') || op_code == BP_OP1('l') || op_code == BP_OP1('h')) {
                /* Tight inline subpath parser for m -> (l|deg-v|deg-y|deg-c)* -> [h] [f|F]:
                 * bypasses outer tokenizer, staging buffer, and backward scan on dense
                 * vector streams (e.g. abismo's 425MB of polygons & subdivided rects). */
                if (op_code == BP_OP1('m') && tmp_n == 2 && tmp_kind == BP_PBIN_NUMS) {
                    const uint8_t *tp = p;
                    double vx[32], vy[32];
                    vx[0] = tmp_nums[0];
                    vy[0] = tmp_nums[1];
                    int nv = 1;
                    bool closed = false;
                    uint8_t fill_op = 0;
                    bool ok_inline = false;
                    while (tp < fast_end) {
                        if (*tp == ' ' || *tp == '\n') tp++;
                        while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                        if (tp >= fast_end) break;
                        uint8_t opch = *tp;
                        if (opch == 'h' && (bp_cc[tp[1]] & BP_CC_STOP)) {
                            closed = true; tp++; ok_inline = (nv >= 3); break;
                        }
                        if ((opch == 'f' || opch == 'F') && (bp_cc[tp[1]] & BP_CC_STOP)) {
                            fill_op = opch; tp++; ok_inline = (nv >= 3); break;
                        }
                        double seg[6];
                        if (!bp_pbin_fast_dec(&tp, fast_end, &seg[0])) break;
                        if (!bp_pbin_fast_dec(&tp, fast_end, &seg[1])) break;
                        if (tp < fast_end && (*tp == ' ' || *tp == '\n')) tp++;
                        while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                        if (tp >= fast_end) break;
                        opch = *tp;
                        if (opch == 'l' && (bp_cc[tp[1]] & BP_CC_STOP)) {
                            if (nv >= 32) break;
                            vx[nv] = seg[0]; vy[nv] = seg[1]; nv++; tp++;
                            continue;
                        }
                        int sn = 2;
                        while (sn < 6 && bp_pbin_fast_dec(&tp, fast_end, &seg[sn])) sn++;
                        while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                        if (tp >= fast_end) break;
                        opch = *tp;
                        if (!(bp_cc[tp[1]] & BP_CC_STOP)) break;
                        if (sn == 4 && opch == 'v' && seg[0] == seg[2] && seg[1] == seg[3]) {
                            if (nv >= 32) break;
                            vx[nv] = seg[2]; vy[nv] = seg[3]; nv++; tp++;
                        } else if (sn == 4 && opch == 'y' && seg[0] == vx[nv - 1] && seg[1] == vy[nv - 1]) {
                            if (nv >= 32) break;
                            vx[nv] = seg[2]; vy[nv] = seg[3]; nv++; tp++;
                        } else if (sn == 6 && opch == 'c' &&
                                   seg[0] == vx[nv - 1] && seg[1] == vy[nv - 1] &&
                                   seg[2] == seg[4] && seg[3] == seg[5]) {
                            if (nv >= 32) break;
                            vx[nv] = seg[4]; vy[nv] = seg[5]; nv++; tp++;
                        } else {
                            break;
                        }
                    }
                    if (ok_inline) {
                        size_t tot_i = s->cmds_len + (size_t)stg_n;
                        bool prev_clean = false;
                        bool prev_no_open = (tot_i == 0);
                        if (tot_i > 0) {
                            const bp_pbin_cmd *pr = bp_pbin_tail_at(stg, s, tot_i - 1);
                            uint32_t po = pr->op_code;
                            prev_no_open = (po != BP_OP1('m') && po != BP_OP1('l') && po != BP_OP1('c') &&
                                            po != BP_OP1('v') && po != BP_OP1('y'));
                            prev_clean = (pr->kind == BP_PBIN_POLY_FILL ||
                                          pr->kind == BP_PBIN_TEXT_BLOCK ||
                                          po == BP_OP2('r', 'g') || po == BP_OP1('g') ||
                                          po == BP_OP2('s', 'c') || po == BP_OP3('s', 'c', 'n') ||
                                          po == BP_OP1('f') || po == BP_OP1('F') ||
                                          po == BP_OP1('S') || po == BP_OP2('E', 'T'));
                        }
                        if (closed && prev_clean) {
                            const uint8_t *tp2 = tp;
                            while (tp2 < fast_end && (bp_cc[*tp2] & BP_CC_WS)) tp2++;
                            if (tp2 + 1 < fast_end && (*tp2 == 'f' || *tp2 == 'F') && (bp_cc[tp2[1]] & BP_CC_STOP)) {
                                fill_op = *tp2;
                                tp = tp2 + 1;
                            }
                        }
                        if (fill_op != 0 && prev_clean) {
                            /* Check if a 4-vertex filled polygon is an axis-aligned rectangle;
                             * if so, coalesce consecutive AA rects into BP_PBIN_RECT_FILL. */
                            if (nv == 4 &&
                                ((vx[0] == vx[1] && vy[1] == vy[2] && vx[2] == vx[3] && vy[3] == vy[0]) ||
                                 (vy[0] == vy[1] && vx[1] == vx[2] && vy[2] == vy[3] && vx[3] == vx[0]))) {
                                double ux0 = vx[0] < vx[2] ? vx[0] : vx[2];
                                double ux1 = vx[0] > vx[2] ? vx[0] : vx[2];
                                double uy0 = vy[0] < vy[2] ? vy[0] : vy[2];
                                double uy1 = vy[0] > vy[2] ? vy[0] : vy[2];
                                if (stg_n == 0 && s->cmds_len > 0 &&
                                    s->cmds[s->cmds_len - 1].kind == BP_PBIN_RECT_FILL &&
                                    s->cmds[s->cmds_len - 1].str_len < 65535u &&
                                    s->cmds[s->cmds_len - 1].arg_off + (uint32_t)s->cmds[s->cmds_len - 1].str_len * 4u == (uint32_t)s->nums_len) {
                                    if (!bp_pbin_ensure_num(s, 4u)) return -1;
                                    s->nums[s->nums_len++] = ux0;
                                    s->nums[s->nums_len++] = uy0;
                                    s->nums[s->nums_len++] = ux1 - ux0;
                                    s->nums[s->nums_len++] = uy1 - uy0;
                                    s->cmds[s->cmds_len - 1].str_len++;
                                    p = tp;
                                    goto cmd_emitted;
                                }
                                if (tot_i > 0 && bp_pbin_tail_at(stg, s, tot_i - 1)->kind == BP_PBIN_POLY_FILL) {
                                    if (stg_n > 0 && bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                                    if (!bp_pbin_ensure_cmd(s, 1)) return -1;
                                    if (!bp_pbin_ensure_num(s, 4u)) return -1;
                                    uint32_t aoff_r = (uint32_t)s->nums_len;
                                    s->nums[s->nums_len++] = ux0;
                                    s->nums[s->nums_len++] = uy0;
                                    s->nums[s->nums_len++] = ux1 - ux0;
                                    s->nums[s->nums_len++] = uy1 - uy0;
                                    bp_pbin_cmd *rf = &s->cmds[s->cmds_len++];
                                    rf->op_code = (fill_op == 'f') ? BP_OP1('f') : BP_OP1('F');
                                    rf->arg_off = aoff_r;
                                    rf->str_off = 0;
                                    rf->str_len = 1;
                                    rf->n_args = 4;
                                    rf->kind = BP_PBIN_RECT_FILL;
                                    p = tp;
                                    /* Greedy-slurp consecutive 4-vertex AA squares:
                                     * x0 y0 m x1 y1 l x2 y2 l x3 y3 l [h] f/F */
                                    uint16_t rf_cnt = 1;
                                    double *np = s->nums + s->nums_len;
                                    double *np_end = s->nums + s->nums_cap;
                                    while (p < fast_end && rf_cnt < 65535u) {
                                        const uint8_t *rp = p;
                                        double qx0, qy0, qx1, qy1, qx2, qy2, qx3, qy3;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &qx0)) break;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &qy0)) break;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'm' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &qx1)) break;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &qy1)) break;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'l' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &qx2)) break;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &qy2)) break;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'l' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &qx3)) break;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &qy3)) break;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'l' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 < fast_end && rp[0] == 'h' && (bp_cc[rp[1]] & BP_CC_STOP)) {
                                            rp++;
                                            if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                            while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        }
                                        if (rp + 1 >= fast_end || (rp[0] != 'f' && rp[0] != 'F') || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (!((qx0 == qx1 && qy1 == qy2 && qx2 == qx3 && qy3 == qy0) ||
                                              (qy0 == qy1 && qx1 == qx2 && qy2 == qy3 && qx3 == qx0))) break;
                                        if (np + 4u > np_end) {
                                            s->nums_len = (size_t)(np - s->nums);
                                            if (!bp_pbin_ensure_num(s, 4096u)) return -1;
                                            np = s->nums + s->nums_len;
                                            np_end = s->nums + s->nums_cap;
                                        }
                                        double rx0 = qx0 < qx2 ? qx0 : qx2;
                                        double rx1 = qx0 > qx2 ? qx0 : qx2;
                                        double ry0 = qy0 < qy2 ? qy0 : qy2;
                                        double ry1 = qy0 > qy2 ? qy0 : qy2;
                                        np[0] = rx0; np[1] = ry0; np[2] = rx1 - rx0; np[3] = ry1 - ry0;
                                        np += 4;
                                        rf_cnt++;
                                        p = rp;
                                    }
                                    s->nums_len = (size_t)(np - s->nums);
                                    rf->str_len = rf_cnt;
                                    goto cmd_emitted;
                                }
                            }
                            if (stg_n >= BP_PBIN_STAGE_CAP && bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                            if (!bp_pbin_ensure_num(s, (size_t)(nv * 2))) return -1;
                            uint32_t aoff_p = (uint32_t)s->nums_len;
                            for (int k = 0; k < nv; k++) {
                                s->nums[s->nums_len++] = vx[k];
                                s->nums[s->nums_len++] = vy[k];
                            }
                            bp_pbin_cmd *cmd = &stg[stg_n++];
                            cmd->op_code = (fill_op == 'f') ? BP_OP1('f') : BP_OP1('F');
                            cmd->arg_off = aoff_p;
                            cmd->str_off = 0;
                            cmd->str_len = 0;
                            cmd->n_args = (uint8_t)nv;
                            cmd->kind = BP_PBIN_POLY_FILL;
                            p = tp;
                            goto cmd_emitted;
                        }
                        if (closed && prev_no_open && nv >= 4 && nv <= 8) {
                            /* Fast exact check for 5-vertex subdivided AA rectangles
                             * (one edge split in two: e.g. abismo's millions of m l l l l h). */
                            if (nv == 5 &&
                                ((vy[0] == vy[1] && vy[1] == vy[2] && vx[2] == vx[3] && vy[3] == vy[4] && vx[4] == vx[0] &&
                                  ((vx[0] <= vx[1] && vx[1] <= vx[2]) || (vx[2] <= vx[1] && vx[1] <= vx[0]))) ||
                                 (vx[0] == vx[1] && vx[1] == vx[2] && vy[2] == vy[3] && vx[3] == vx[4] && vy[4] == vy[0] &&
                                  ((vy[0] <= vy[1] && vy[1] <= vy[2]) || (vy[2] <= vy[1] && vy[1] <= vy[0]))))) {
                                if (stg_n >= BP_PBIN_STAGE_CAP && bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                                if (!bp_pbin_ensure_num(s, 4)) return -1;
                                uint32_t aoff_r = (uint32_t)s->nums_len;
                                double ux0 = vx[0] < vx[3] ? vx[0] : vx[3];
                                double ux1 = vx[0] > vx[3] ? vx[0] : vx[3];
                                double uy0 = vy[0] < vy[3] ? vy[0] : vy[3];
                                double uy1 = vy[0] > vy[3] ? vy[0] : vy[3];
                                s->nums[s->nums_len++] = ux0;
                                s->nums[s->nums_len++] = uy0;
                                s->nums[s->nums_len++] = ux1 - ux0;
                                s->nums[s->nums_len++] = uy1 - uy0;
                                bp_pbin_cmd *cmd = &stg[stg_n++];
                                cmd->op_code = BP_OP2('r', 'e');
                                cmd->arg_off = aoff_r;
                                cmd->str_off = 0;
                                cmd->str_len = 0;
                                cmd->n_args = 4;
                                cmd->kind = BP_PBIN_NUMS;
                                p = tp;
                                goto cmd_emitted;
                            }
                            double rx[8], ry[8];
                            int rn = 0;
                            bool all_aa = true;
                            for (int k = 0; k < nv; k++) {
                                double px = vx[k], py = vy[k];
                                int kp = (k == 0) ? (nv - 1) : (k - 1);
                                int kn = (k + 1 == nv) ? 0 : (k + 1);
                                double ax = vx[kp], ay = vy[kp];
                                double bx = vx[kn], by = vy[kn];
                                bool on_h = fabs(ay - py) < 1e-9 && fabs(by - py) < 1e-9 &&
                                            ((ax <= px && px <= bx) || (bx <= px && px <= ax));
                                bool on_v = fabs(ax - px) < 1e-9 && fabs(bx - px) < 1e-9 &&
                                            ((ay <= py && py <= by) || (by <= py && py <= ay));
                                if (on_h || on_v) continue;
                                if (fabs(ax - px) >= 1e-9 && fabs(ay - py) >= 1e-9) { all_aa = false; break; }
                                rx[rn] = px; ry[rn] = py; rn++;
                            }
                            if (all_aa && rn == 4) {
                                bool e01_h = fabs(ry[0] - ry[1]) < 1e-9;
                                bool e01_v = fabs(rx[0] - rx[1]) < 1e-9;
                                bool is_rect = (e01_h && fabs(rx[1] - rx[2]) < 1e-9 && fabs(ry[2] - ry[3]) < 1e-9 && fabs(rx[3] - rx[0]) < 1e-9) ||
                                               (e01_v && fabs(ry[1] - ry[2]) < 1e-9 && fabs(rx[2] - rx[3]) < 1e-9 && fabs(ry[3] - ry[0]) < 1e-9);
                                if (is_rect) {
                                    if (stg_n >= BP_PBIN_STAGE_CAP && bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                                    if (!bp_pbin_ensure_num(s, 4)) return -1;
                                    uint32_t aoff_r = (uint32_t)s->nums_len;
                                    double ux0 = rx[0] < rx[2] ? rx[0] : rx[2];
                                    double ux1 = rx[0] > rx[2] ? rx[0] : rx[2];
                                    double uy0 = ry[0] < ry[2] ? ry[0] : ry[2];
                                    double uy1 = ry[0] > ry[2] ? ry[0] : ry[2];
                                    s->nums[s->nums_len++] = ux0;
                                    s->nums[s->nums_len++] = uy0;
                                    s->nums[s->nums_len++] = ux1 - ux0;
                                    s->nums[s->nums_len++] = uy1 - uy0;
                                    bp_pbin_cmd *cmd = &stg[stg_n++];
                                    cmd->op_code = BP_OP2('r', 'e');
                                    cmd->arg_off = aoff_r;
                                    cmd->str_off = 0;
                                    cmd->str_len = 0;
                                    cmd->n_args = 4;
                                    cmd->kind = BP_PBIN_NUMS;
                                    p = tp;
                                    goto cmd_emitted;
                                }
                            }
                        }
                    }
                }
                /* Stage short path-construction sequences (m/l/h) outside the command
                 * array.  The vast majority collapse into a rect or small polygon at h/f;
                 * deferring their command records avoids writing and discarding them. */
                if (op_code == BP_OP1('h') && tmp_n == 0 && tmp_kind == BP_PBIN_NUMS) {
                    size_t tot = s->cmds_len + (size_t)stg_n;
                    if (tot >= 4) {
                        bp_pbin_cmd *c0 = bp_pbin_tail_at(stg, s, tot - 4);
                        bp_pbin_cmd *c1 = bp_pbin_tail_at(stg, s, tot - 3);
                        bp_pbin_cmd *c2 = bp_pbin_tail_at(stg, s, tot - 2);
                        bp_pbin_cmd *c3 = bp_pbin_tail_at(stg, s, tot - 1);
                        bool prev_ok = (tot == 4);
                        if (!prev_ok) {
                            uint32_t po = bp_pbin_tail_at(stg, s, tot - 5)->op_code;
                            prev_ok = (po != BP_OP1('m') && po != BP_OP1('l') && po != BP_OP1('c') &&
                                       po != BP_OP1('v') && po != BP_OP1('y'));
                        }
                        if (prev_ok &&
                            c0->op_code == BP_OP1('m') && c0->kind == BP_PBIN_NUMS && c0->n_args == 2 &&
                            c1->op_code == BP_OP1('l') && c1->kind == BP_PBIN_NUMS && c1->n_args == 2 &&
                            c2->op_code == BP_OP1('l') && c2->kind == BP_PBIN_NUMS && c2->n_args == 2 &&
                            c3->op_code == BP_OP1('l') && c3->kind == BP_PBIN_NUMS && c3->n_args == 2 &&
                            c0->arg_off + 8u == (uint32_t)s->nums_len) {
                            double *v = s->nums + c0->arg_off;
                            double x0 = v[0], y0 = v[1], x1 = v[2], y1 = v[3];
                            double x2 = v[4], y2 = v[5], x3 = v[6], y3 = v[7];
                            bool e01_h = fabs(y0 - y1) < 1e-9;
                            bool e01_v = fabs(x0 - x1) < 1e-9;
                            bool is_rect = (e01_h && fabs(x1 - x2) < 1e-9 && fabs(y2 - y3) < 1e-9 && fabs(x3 - x0) < 1e-9) ||
                                           (e01_v && fabs(y1 - y2) < 1e-9 && fabs(x2 - x3) < 1e-9 && fabs(y3 - y0) < 1e-9);
                            if (is_rect) {
                                double ux0 = x0 < x2 ? x0 : x2;
                                double ux1 = x0 > x2 ? x0 : x2;
                                double uy0 = y0 < y2 ? y0 : y2;
                                double uy1 = y0 > y2 ? y0 : y2;
                                v[0] = ux0; v[1] = uy0; v[2] = ux1 - ux0; v[3] = uy1 - uy0;
                                c0->op_code = BP_OP2('r', 'e');
                                c0->n_args = 4;
                                size_t keep = tot - 3u;
                                if (keep >= s->cmds_len) stg_n = (int)(keep - s->cmds_len);
                                else { s->cmds_len = keep; stg_n = 0; }
                                s->nums_len -= 4u;
                                goto cmd_emitted;
                            }
                        }
                    }
                    /* Fold a closed pure-line subpath (m + 2..30 l + h) into
                     * one BP_PBIN_POLY_STROKE command; the h below is still
                     * staged and closes the path again, which is idempotent,
                     * so strokes and clips are unchanged. */
                    if (tot >= 3) {
                        size_t scan = tot, nl = 0;
                        while (scan > 0 && nl < 31) {
                            const bp_pbin_cmd *cl = bp_pbin_tail_at(stg, s, scan - 1);
                            if (cl->kind == BP_PBIN_NUMS && cl->op_code == BP_OP1('l')) { scan--; nl++; }
                            else break;
                        }
                        if (nl >= 2 && nl <= 30 && scan > 0) {
                            bp_pbin_cmd *mc = bp_pbin_tail_at(stg, s, scan - 1);
                            if (mc->kind == BP_PBIN_NUMS && mc->op_code == BP_OP1('m') && mc->n_args == 2 &&
                                mc->arg_off + (uint32_t)((nl + 1) * 2) == (uint32_t)s->nums_len) {
                                /* Collapse collinear axis-aligned midpoints on closed 5..8 vertex
                                 * polygons into a canonical `re` (e.g. subdivided rectangle edges). */
                                if (nl >= 4 && nl <= 7) {
                                    bool prev_ok = (scan == 1);
                                    if (!prev_ok) {
                                        uint32_t po = bp_pbin_tail_at(stg, s, scan - 2)->op_code;
                                        prev_ok = (po != BP_OP1('m') && po != BP_OP1('l') && po != BP_OP1('c') &&
                                                   po != BP_OP1('v') && po != BP_OP1('y'));
                                    }
                                    if (prev_ok) {
                                        double *v = s->nums + mc->arg_off;
                                        int nv = (int)(nl + 1);
                                        double rx[8], ry[8];
                                        int rn = 0;
                                        bool all_aa = true;
                                        for (int k = 0; k < nv; k++) {
                                            double px = v[k * 2], py = v[k * 2 + 1];
                                            int kp = (k == 0) ? (nv - 1) : (k - 1);
                                            int kn = (k + 1 == nv) ? 0 : (k + 1);
                                            double ax = v[kp * 2], ay = v[kp * 2 + 1];
                                            double bx = v[kn * 2], by = v[kn * 2 + 1];
                                            bool on_h = fabs(ay - py) < 1e-9 && fabs(by - py) < 1e-9 &&
                                                        ((ax <= px && px <= bx) || (bx <= px && px <= ax));
                                            bool on_v = fabs(ax - px) < 1e-9 && fabs(bx - px) < 1e-9 &&
                                                        ((ay <= py && py <= by) || (by <= py && py <= ay));
                                            if (on_h || on_v) continue;
                                            if (fabs(ax - px) >= 1e-9 && fabs(ay - py) >= 1e-9) { all_aa = false; break; }
                                            rx[rn] = px; ry[rn] = py; rn++;
                                        }
                                        if (all_aa && rn == 4) {
                                            bool e01_h = fabs(ry[0] - ry[1]) < 1e-9;
                                            bool e01_v = fabs(rx[0] - rx[1]) < 1e-9;
                                            bool is_rect = (e01_h && fabs(rx[1] - rx[2]) < 1e-9 && fabs(ry[2] - ry[3]) < 1e-9 && fabs(rx[3] - rx[0]) < 1e-9) ||
                                                           (e01_v && fabs(ry[1] - ry[2]) < 1e-9 && fabs(rx[2] - rx[3]) < 1e-9 && fabs(ry[3] - ry[0]) < 1e-9);
                                            if (is_rect) {
                                                double ux0 = rx[0] < rx[2] ? rx[0] : rx[2];
                                                double ux1 = rx[0] > rx[2] ? rx[0] : rx[2];
                                                double uy0 = ry[0] < ry[2] ? ry[0] : ry[2];
                                                double uy1 = ry[0] > ry[2] ? ry[0] : ry[2];
                                                v[0] = ux0; v[1] = uy0; v[2] = ux1 - ux0; v[3] = uy1 - uy0;
                                                mc->op_code = BP_OP2('r', 'e');
                                                mc->n_args = 4;
                                                size_t keep = scan;
                                                if (keep >= s->cmds_len) stg_n = (int)(keep - s->cmds_len);
                                                else { s->cmds_len = keep; stg_n = 0; }
                                                s->nums_len = mc->arg_off + 4u;
                                                goto cmd_emitted;
                                            }
                                        }
                                    }
                                }
                                mc->kind = BP_PBIN_POLY_STROKE;
                                mc->op_code = op_code;
                                mc->n_args = (uint8_t)((nl + 1) | 0x80u);
                                size_t keep = scan;
                                if (keep >= s->cmds_len) stg_n = (int)(keep - s->cmds_len);
                                else { s->cmds_len = keep; stg_n = 0; }
                            }
                        }
                    }
                }
                uint32_t aoff = (uint32_t)s->nums_len;
                if (tmp_n > 0) {
                    if (!bp_pbin_ensure_num(s, (size_t)tmp_n)) return -1;
                    for (int k = 0; k < tmp_n; k++) s->nums[s->nums_len++] = tmp_nums[k];
                }
                if (stg_n >= BP_PBIN_STAGE_CAP) {
                    if (bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                }
                bp_pbin_cmd *cmd = &stg[stg_n++];
                cmd->op_code = op_code;
                cmd->arg_off = aoff;
                cmd->str_off = tmp_str_off;
                cmd->str_len = tmp_str_len;
                cmd->n_args = (uint8_t)tmp_n;
                cmd->kind = tmp_kind;
            } else if ((op_code == BP_OP1('f') || op_code == BP_OP1('F')) &&
                       tmp_n == 0 && tmp_kind == BP_PBIN_NUMS) {
                size_t tot = s->cmds_len + (size_t)stg_n;
                bool done = false;
                /* Fold isolated x y w h re f/F runs into a batched BP_PBIN_RECT_FILL command. */
                if (tot >= 2) {
                    bp_pbin_cmd *rc_cmd = bp_pbin_tail_at(stg, s, tot - 1);
                    if (rc_cmd->kind == BP_PBIN_NUMS && rc_cmd->op_code == BP_OP2('r', 'e') &&
                        rc_cmd->n_args == 4 && rc_cmd->arg_off + 4u == (uint32_t)s->nums_len) {
                        const bp_pbin_cmd *pr = bp_pbin_tail_at(stg, s, tot - 2);
                        bool prev_clean = (pr->kind == BP_PBIN_RECT_FILL ||
                                           pr->kind == BP_PBIN_DOT_STROKE ||
                                           pr->kind == BP_PBIN_SEG_STROKE ||
                                           pr->kind == BP_PBIN_POLY_FILL ||
                                           pr->kind == BP_PBIN_TEXT_BLOCK ||
                                           (pr->kind == BP_PBIN_NUMS &&
                                            (pr->op_code == BP_OP1('S') ||
                                             pr->op_code == BP_OP1('s') ||
                                             pr->op_code == BP_OP1('f') ||
                                             pr->op_code == BP_OP1('F') ||
                                             pr->op_code == BP_OP2('f', '*') ||
                                             pr->op_code == BP_OP1('n') ||
                                             pr->op_code == BP_OP2('r', 'g') ||
                                             pr->op_code == BP_OP1('g') ||
                                             pr->op_code == BP_OP2('R', 'G') ||
                                             pr->op_code == BP_OP1('G') ||
                                             pr->op_code == BP_OP2('s', 'c') ||
                                             pr->op_code == BP_OP3('s', 'c', 'n') ||
                                             pr->op_code == BP_OP2('c', 'm') ||
                                             pr->op_code == BP_OP1('q') ||
                                             pr->op_code == BP_OP1('Q') ||
                                             pr->op_code == BP_OP2('E', 'T'))));
                        if (prev_clean) {
                            /* Only fold into BP_PBIN_RECT_FILL when at least a second
                             * consecutive x y w h re f/F follows, so single-rect
                             * color-per-rect streams (e.g. abismo) stay in staging. */
                            const uint8_t *rp = p;
                            double rx, ry, rw, rh;
                            bool has_second = false;
                            if (rp < fast_end &&
                                bp_pbin_fast_dec(&rp, fast_end, &rx) &&
                                bp_pbin_fast_dec(&rp, fast_end, &ry) &&
                                bp_pbin_fast_dec(&rp, fast_end, &rw) &&
                                bp_pbin_fast_dec(&rp, fast_end, &rh)) {
                                while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                if (rp + 2 < fast_end && rp[0] == 'r' && rp[1] == 'e' && (bp_cc[rp[2]] & BP_CC_STOP)) {
                                    rp += 2;
                                    while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                    if (rp + 1 < fast_end && (rp[0] == 'f' || rp[0] == 'F') && (bp_cc[rp[1]] & BP_CC_STOP)) {
                                        rp++;
                                        has_second = true;
                                    }
                                }
                            }
                            if (has_second) {
                                uint32_t rf_aoff = rc_cmd->arg_off;
                                if (stg_n > 0) stg_n--;
                                else s->cmds_len--;
                                if (stg_n > 0 && bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                                if (!bp_pbin_ensure_cmd(s, 1)) return -1;
                                if (!bp_pbin_ensure_num(s, 4u)) return -1;
                                bp_pbin_cmd *rf = &s->cmds[s->cmds_len++];
                                rf->op_code = op_code;
                                rf->arg_off = rf_aoff;
                                rf->str_off = 0;
                                rf->str_len = 2;
                                rf->n_args = 4;
                                rf->kind = BP_PBIN_RECT_FILL;
                                s->nums[s->nums_len++] = rx;
                                s->nums[s->nums_len++] = ry;
                                s->nums[s->nums_len++] = rw;
                                s->nums[s->nums_len++] = rh;
                                p = rp;
                                uint16_t rf_cnt = 2;
                                size_t nlen = s->nums_len;
                                double *np = s->nums + nlen;
                                double *np_end = s->nums + s->nums_cap;
                                while (p < fast_end && rf_cnt < 65535u) {
                                    rp = p;
                                    if (!bp_pbin_fast_dec(&rp, fast_end, &rx)) break;
                                    if (!bp_pbin_fast_dec(&rp, fast_end, &ry)) break;
                                    if (!bp_pbin_fast_dec(&rp, fast_end, &rw)) break;
                                    if (!bp_pbin_fast_dec(&rp, fast_end, &rh)) break;
                                    if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                    while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                    if (rp + 2 >= fast_end || rp[0] != 'r' || rp[1] != 'e' || !(bp_cc[rp[2]] & BP_CC_STOP)) break;
                                    rp += 2;
                                    if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                    while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                    if (rp + 1 >= fast_end || (rp[0] != 'f' && rp[0] != 'F') || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                    rp++;
                                    if (np + 4u > np_end) {
                                        s->nums_len = (size_t)(np - s->nums);
                                        if (!bp_pbin_ensure_num(s, 4096u)) return -1;
                                        np = s->nums + s->nums_len;
                                        np_end = s->nums + s->nums_cap;
                                    }
                                    np[0] = rx; np[1] = ry; np[2] = rw; np[3] = rh;
                                    np += 4;
                                    rf_cnt++;
                                    p = rp;
                                }
                                s->nums_len = (size_t)(np - s->nums);
                                rf->str_len = rf_cnt;
                                goto cmd_emitted;
                            }
                        }
                    }
                }
                if (tot >= 3) {
                    size_t idx = tot;
                    bp_pbin_cmd *last = bp_pbin_tail_at(stg, s, idx - 1);
                    if (last->op_code == BP_OP1('h') && last->kind == BP_PBIN_NUMS) idx--;
                    /* A folded stroke subpath closed by h and followed by f/F
                     * is a polygon fill; its vertices are already compacted
                     * in nums, so drop the redundant h and fill it directly. */
                    if (idx > 0 && bp_pbin_tail_at(stg, s, idx - 1)->kind == BP_PBIN_POLY_STROKE) {
                        size_t m_idx = idx - 1;
                        bool prev_clean = false;
                        if (m_idx > 0) {
                            const bp_pbin_cmd *pr = bp_pbin_tail_at(stg, s, m_idx - 1);
                            prev_clean = (pr->kind == BP_PBIN_POLY_FILL ||
                                          pr->kind == BP_PBIN_TEXT_BLOCK ||
                                          pr->op_code == BP_OP2('r', 'g') ||
                                          pr->op_code == BP_OP1('g') ||
                                          pr->op_code == BP_OP2('s', 'c') ||
                                          pr->op_code == BP_OP3('s', 'c', 'n') ||
                                          pr->op_code == BP_OP1('f') ||
                                          pr->op_code == BP_OP1('F') ||
                                          pr->op_code == BP_OP1('S') ||
                                          pr->op_code == BP_OP2('E', 'T'));
                        }
                        if (prev_clean) {
                            bp_pbin_cmd *mc = bp_pbin_tail_at(stg, s, m_idx);
                            mc->kind = BP_PBIN_POLY_FILL;
                            mc->op_code = op_code;
                            mc->n_args &= 0x3fu;
                            size_t keep = m_idx + 1;
                            if (keep >= s->cmds_len) stg_n = (int)(keep - s->cmds_len);
                            else { s->cmds_len = keep; stg_n = 0; }
                            goto cmd_emitted;
                        }
                    }
                    int nv = 0;
                    while (idx > 0 && nv < 15) {
                        bp_pbin_cmd *cl = bp_pbin_tail_at(stg, s, idx - 1);
                        if (cl->op_code == BP_OP1('l') && cl->kind == BP_PBIN_NUMS && cl->n_args == 2) {
                            idx--; nv++;
                        } else break;
                    }
                    if (nv >= 2 && idx > 0) {
                        bp_pbin_cmd *cm = bp_pbin_tail_at(stg, s, idx - 1);
                        if (cm->op_code == BP_OP1('m') && cm->kind == BP_PBIN_NUMS && cm->n_args == 2) {
                            size_t m_idx = idx - 1;
                            bool prev_clean = false;
                            if (m_idx > 0) {
                                bp_pbin_cmd *pr = bp_pbin_tail_at(stg, s, m_idx - 1);
                                prev_clean = (pr->kind == BP_PBIN_POLY_FILL ||
                                 pr->kind == BP_PBIN_TEXT_BLOCK ||
                                 pr->op_code == BP_OP2('r', 'g') ||
                                 pr->op_code == BP_OP1('g') ||
                                 pr->op_code == BP_OP2('s', 'c') ||
                                 pr->op_code == BP_OP3('s', 'c', 'n') ||
                                 pr->op_code == BP_OP1('f') ||
                                 pr->op_code == BP_OP1('F') ||
                                 pr->op_code == BP_OP1('S') ||
                                 pr->op_code == BP_OP2('E', 'T'));
                            }
                            if (prev_clean &&
                                cm->arg_off + (uint32_t)((nv + 1) * 2) == (uint32_t)s->nums_len) {
                                cm->op_code = op_code;
                                cm->kind = BP_PBIN_POLY_FILL;
                                cm->n_args = (uint8_t)(nv + 1);
                                size_t keep = m_idx + 1;
                                if (keep >= s->cmds_len) stg_n = (int)(keep - s->cmds_len);
                                else { s->cmds_len = keep; stg_n = 0; }
                                done = true;
                            }
                        }
                    }
                }
                if (!done && bp_pbin_fold_curve_poly(s, stg, &stg_n, tot, op_code)) done = true;
                if (done) goto cmd_emitted;
                if (bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                if (!bp_pbin_ensure_cmd(s, 1)) return -1;
                bp_pbin_cmd *cmd = &s->cmds[s->cmds_len++];
                cmd->op_code = op_code;
                cmd->arg_off = (uint32_t)s->nums_len;
                cmd->str_off = tmp_str_off;
                cmd->str_len = tmp_str_len;
                cmd->n_args = 0;
                cmd->kind = tmp_kind;
            } else {
                /* Drop empty /Tag BMC EMC pairs (pure no-op in PDF). */
                if (op_code == BP_OP3('E', 'M', 'C') && tmp_n == 0 && tmp_kind == BP_PBIN_NUMS) {
                    size_t tot = s->cmds_len + (size_t)stg_n;
                    if (tot > 0) {
                        const bp_pbin_cmd *prev = bp_pbin_tail_at(stg, s, tot - 1);
                        if (prev->op_code == BP_OP3('B', 'M', 'C') && prev->kind == BP_PBIN_NAME) {
                            if (stg_n > 0) stg_n--;
                            else s->cmds_len--;
                            goto cmd_emitted;
                        }
                    }
                }
                /* Fold closed 4-cubic or 8-cubic axis-aligned ellipse clip (m + 4/8*c + W/W* + n)
                 * into one BP_PBIN_ELLIPSE_CLIP command carrying 4 doubles (cx, cy, rx, ry). */
                if (op_code == BP_OP1('n') && tmp_n == 0 && tmp_kind == BP_PBIN_NUMS) {
                    size_t tot = s->cmds_len + (size_t)stg_n;
                    if (tot >= 7) {
                        const bp_pbin_cmd *wc = bp_pbin_tail_at(stg, s, tot - 1);
                        if (wc->kind == BP_PBIN_NUMS && wc->n_args == 0 &&
                            (wc->op_code == BP_OP1('W') || wc->op_code == BP_OP2('W', '*'))) {
                            size_t idx = tot - 1;
                            if (idx > 0) {
                                const bp_pbin_cmd *hc = bp_pbin_tail_at(stg, s, idx - 1);
                                if (hc->kind == BP_PBIN_NUMS && hc->op_code == BP_OP1('h') && hc->n_args == 0) {
                                    idx--;
                                }
                            }
                            int cn = 0;
                            while (idx > 0 && cn < 8) {
                                const bp_pbin_cmd *cc = bp_pbin_tail_at(stg, s, idx - 1);
                                if (cc->kind == BP_PBIN_NUMS && cc->op_code == BP_OP1('c') && cc->n_args == 6) {
                                    idx--; cn++;
                                } else break;
                            }
                            if ((cn == 4 || cn == 8) && idx > 0) {
                                bp_pbin_cmd *mc = bp_pbin_tail_at(stg, s, idx - 1);
                                if (mc->kind == BP_PBIN_NUMS && mc->op_code == BP_OP1('m') && mc->n_args == 2 &&
                                    mc->arg_off + (uint32_t)(2 + cn * 6) == (uint32_t)s->nums_len) {
                                    bool prev_clean = false;
                                    if (idx > 1) {
                                        const bp_pbin_cmd *pr = bp_pbin_tail_at(stg, s, idx - 2);
                                        prev_clean = (pr->kind == BP_PBIN_ELLIPSE_CLIP ||
                                                      pr->kind == BP_PBIN_POLY_CLIP ||
                                                      pr->kind == BP_PBIN_POLY_FILL ||
                                                      pr->kind == BP_PBIN_DOT_STROKE ||
                                                      pr->kind == BP_PBIN_TEXT_BLOCK ||
                                                      (pr->kind == BP_PBIN_RAW_SEQ &&
                                                       (pr->op_code == BP_OP3('B', 'M', 'C') ||
                                                        pr->op_code == BP_OP3('B', 'D', 'C') ||
                                                        pr->op_code == BP_OP3('E', 'M', 'C'))) ||
                                                      (pr->kind == BP_PBIN_NUMS &&
                                                       (pr->op_code == BP_OP1('f') || pr->op_code == BP_OP1('F') ||
                                                        pr->op_code == BP_OP2('f', '*') || pr->op_code == BP_OP1('S') ||
                                                        pr->op_code == BP_OP1('n') || pr->op_code == BP_OP3('E', 'M', 'C') ||
                                                        pr->op_code == BP_OP3('B', 'M', 'C') || pr->op_code == BP_OP3('B', 'D', 'C') ||
                                                        pr->op_code == BP_OP2('E', 'T') || pr->op_code == BP_OP1('q') ||
                                                        pr->op_code == BP_OP1('Q') || pr->op_code == BP_OP2('r', 'g') ||
                                                        pr->op_code == BP_OP2('s', 'c') || pr->op_code == BP_OP3('s', 'c', 'n'))));
                                    }
                                    if (prev_clean) {
                                        const double *v = s->nums + mc->arg_off;
                                        double sx = v[0], sy = v[1];
                                        double minx = sx, maxx = sx, miny = sy, maxy = sy;
                                        for (int ci = 0; ci < cn; ci++) {
                                            double ex = v[2 + ci * 6 + 4], ey = v[2 + ci * 6 + 5];
                                            if (ex < minx) minx = ex;
                                            if (ex > maxx) maxx = ex;
                                            if (ey < miny) miny = ey;
                                            if (ey > maxy) maxy = ey;
                                        }
                                        double ecx = 0.5 * (minx + maxx), ecy = 0.5 * (miny + maxy);
                                        double erx = 0.5 * (maxx - minx), ery = 0.5 * (maxy - miny);
                                        double last_ex = v[2 + (cn - 1) * 6 + 4], last_ey = v[2 + (cn - 1) * 6 + 5];
                                        if (erx > 1.0 && ery > 1.0 &&
                                            fabs(last_ex - sx) <= 1e-2 && fabs(last_ey - sy) <= 1e-2) {
                                            double inv_rx = 1.0 / erx, inv_ry = 1.0 / ery;
                                            double px = sx, py = sy;
                                            int sdir = 0;
                                            bool ell_ok = true;
                                            for (int ci = 0; ci < cn; ci++) {
                                                const double *cv = v + 2 + ci * 6;
                                                double ex = cv[4], ey = cv[5];
                                                double nx = (ex - ecx) * inv_rx, ny = (ey - ecy) * inv_ry;
                                                if (fabs(nx * nx + ny * ny - 1.0) > 5e-4) { ell_ok = false; break; }
                                                double cr = (px - ecx) * (ey - ecy) - (py - ecy) * (ex - ecx);
                                                if (fabs(cr) < 1e-6 * erx * ery) { ell_ok = false; break; }
                                                int sd = (cr > 0.0) ? 1 : -1;
                                                if (sdir == 0) sdir = sd;
                                                else if (sd != sdir) { ell_ok = false; break; }
                                                double mx = 0.125 * px + 0.375 * cv[0] + 0.375 * cv[2] + 0.125 * ex;
                                                double my = 0.125 * py + 0.375 * cv[1] + 0.375 * cv[3] + 0.125 * ey;
                                                double mnx = (mx - ecx) * inv_rx, mny = (my - ecy) * inv_ry;
                                                if (fabs(mnx * mnx + mny * mny - 1.0) > 2e-3) { ell_ok = false; break; }
                                                px = ex; py = ey;
                                            }
                                            if (ell_ok) {
                                                uint32_t wop = wc->op_code;
                                                uint32_t aoff = mc->arg_off;
                                                size_t keep = idx; /* keep mc slot */
                                                if (keep >= s->cmds_len) stg_n = (int)(keep - s->cmds_len);
                                                else { s->cmds_len = keep; stg_n = 0; }
                                                bp_pbin_cmd *ec = bp_pbin_tail_at(stg, s, idx - 1);
                                                ec->op_code = wop;
                                                ec->arg_off = aoff;
                                                ec->str_off = 0;
                                                ec->str_len = 0;
                                                ec->n_args = 4;
                                                ec->kind = BP_PBIN_ELLIPSE_CLIP;
                                                s->nums[aoff + 0] = ecx;
                                                s->nums[aoff + 1] = ecy;
                                                s->nums[aoff + 2] = erx;
                                                s->nums[aoff + 3] = ery;
                                                s->nums_len = (size_t)aoff + 4u;
                                                goto cmd_emitted;
                                            }
                                        }
                                    }
                                }
                            }
                            /* Also fold BP_PBIN_POLY_STROKE(h) + W/W* + n or pure-line
                             * m + 2..31 l + [h] + W/W* + n into one BP_PBIN_POLY_CLIP. */
                            if (cn == 0 && idx > 0) {
                                bp_pbin_cmd *ps = bp_pbin_tail_at(stg, s, idx - 1);
                                if (ps->kind == BP_PBIN_POLY_STROKE && ps->op_code == BP_OP1('h') && (ps->n_args & 0x3fu) >= 3) {
                                    bool prev_clean = false;
                                    if (idx > 1) {
                                        const bp_pbin_cmd *pr = bp_pbin_tail_at(stg, s, idx - 2);
                                        prev_clean = (pr->kind == BP_PBIN_ELLIPSE_CLIP ||
                                                      pr->kind == BP_PBIN_POLY_CLIP ||
                                                      pr->kind == BP_PBIN_POLY_FILL ||
                                                      pr->kind == BP_PBIN_DOT_STROKE ||
                                                      pr->kind == BP_PBIN_TEXT_BLOCK ||
                                                      (pr->kind == BP_PBIN_RAW_SEQ &&
                                                       (pr->op_code == BP_OP3('B', 'M', 'C') ||
                                                        pr->op_code == BP_OP3('B', 'D', 'C') ||
                                                        pr->op_code == BP_OP3('E', 'M', 'C'))) ||
                                                      (pr->kind == BP_PBIN_NUMS &&
                                                       (pr->op_code == BP_OP1('f') || pr->op_code == BP_OP1('F') ||
                                                        pr->op_code == BP_OP2('f', '*') || pr->op_code == BP_OP1('S') ||
                                                        pr->op_code == BP_OP1('n') || pr->op_code == BP_OP3('E', 'M', 'C') ||
                                                        pr->op_code == BP_OP3('B', 'M', 'C') || pr->op_code == BP_OP3('B', 'D', 'C') ||
                                                        pr->op_code == BP_OP2('E', 'T') || pr->op_code == BP_OP1('q') ||
                                                        pr->op_code == BP_OP1('Q') || pr->op_code == BP_OP2('r', 'g') ||
                                                        pr->op_code == BP_OP2('s', 'c') || pr->op_code == BP_OP3('s', 'c', 'n'))));
                                    }
                                    if (prev_clean) {
                                        uint32_t wop = wc->op_code;
                                        size_t keep = idx;
                                        if (keep >= s->cmds_len) stg_n = (int)(keep - s->cmds_len);
                                        else { s->cmds_len = keep; stg_n = 0; }
                                        bp_pbin_cmd *pc = bp_pbin_tail_at(stg, s, idx - 1);
                                        pc->op_code = wop;
                                        pc->n_args = (uint8_t)(ps->n_args & 0x3fu);
                                        pc->kind = BP_PBIN_POLY_CLIP;
                                        goto cmd_emitted;
                                    }
                                }
                            }
                            if (cn == 0) {
                                size_t pidx = idx;
                                int nl = 0;
                                while (pidx > 0 && nl < 31) {
                                    const bp_pbin_cmd *lc = bp_pbin_tail_at(stg, s, pidx - 1);
                                    if (lc->kind == BP_PBIN_NUMS && lc->op_code == BP_OP1('l') && lc->n_args == 2) {
                                        pidx--; nl++;
                                    } else break;
                                }
                                if (nl >= 2 && pidx > 0) {
                                    bp_pbin_cmd *mc = bp_pbin_tail_at(stg, s, pidx - 1);
                                    int nv = nl + 1;
                                    if (mc->kind == BP_PBIN_NUMS && mc->op_code == BP_OP1('m') && mc->n_args == 2 &&
                                        mc->arg_off + (uint32_t)(nv * 2) == (uint32_t)s->nums_len) {
                                        bool prev_clean = false;
                                        if (pidx > 1) {
                                            const bp_pbin_cmd *pr = bp_pbin_tail_at(stg, s, pidx - 2);
                                            prev_clean = (pr->kind == BP_PBIN_ELLIPSE_CLIP ||
                                                          pr->kind == BP_PBIN_POLY_CLIP ||
                                                          pr->kind == BP_PBIN_POLY_FILL ||
                                                          pr->kind == BP_PBIN_DOT_STROKE ||
                                                          pr->kind == BP_PBIN_TEXT_BLOCK ||
                                                          (pr->kind == BP_PBIN_RAW_SEQ &&
                                                           (pr->op_code == BP_OP3('B', 'M', 'C') ||
                                                            pr->op_code == BP_OP3('B', 'D', 'C') ||
                                                            pr->op_code == BP_OP3('E', 'M', 'C'))) ||
                                                          (pr->kind == BP_PBIN_NUMS &&
                                                           (pr->op_code == BP_OP1('f') || pr->op_code == BP_OP1('F') ||
                                                            pr->op_code == BP_OP2('f', '*') || pr->op_code == BP_OP1('S') ||
                                                            pr->op_code == BP_OP1('n') || pr->op_code == BP_OP3('E', 'M', 'C') ||
                                                            pr->op_code == BP_OP3('B', 'M', 'C') || pr->op_code == BP_OP3('B', 'D', 'C') ||
                                                            pr->op_code == BP_OP2('E', 'T') || pr->op_code == BP_OP1('q') ||
                                                            pr->op_code == BP_OP1('Q') || pr->op_code == BP_OP2('r', 'g') ||
                                                            pr->op_code == BP_OP2('s', 'c') || pr->op_code == BP_OP3('s', 'c', 'n'))));
                                        }
                                        if (prev_clean) {
                                            uint32_t wop = wc->op_code;
                                            uint32_t aoff = mc->arg_off;
                                            size_t keep = pidx;
                                            if (keep >= s->cmds_len) stg_n = (int)(keep - s->cmds_len);
                                            else { s->cmds_len = keep; stg_n = 0; }
                                            bp_pbin_cmd *pc = bp_pbin_tail_at(stg, s, pidx - 1);
                                            pc->op_code = wop;
                                            pc->arg_off = aoff;
                                            pc->str_off = 0;
                                            pc->str_len = 0;
                                            pc->n_args = (uint8_t)nv;
                                            pc->kind = BP_PBIN_POLY_CLIP;
                                            goto cmd_emitted;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                /* Fold a stroked pure-line subpath (m + 2..14 l + S) into one
                 * BP_PBIN_POLY_STROKE command; the S is still emitted below and
                 * strokes the path that command lays down, so the paint order
                 * is unchanged. */
                if (op_code == BP_OP1('S') && tmp_n == 0 && tmp_kind == BP_PBIN_NUMS) {
                    size_t tot = s->cmds_len + (size_t)stg_n;
                    /* Fold isolated zero-length dot (m x y + l x y + S) into a batched
                     * BP_PBIN_DOT_STROKE command with 2 nums per dot. */
                    if (stg_n >= 2 && tot >= 3) {
                        bp_pbin_cmd *mc = &stg[stg_n - 2];
                        bp_pbin_cmd *lc = &stg[stg_n - 1];
                        if (mc->kind == BP_PBIN_NUMS && mc->op_code == BP_OP1('m') && mc->n_args == 2 &&
                            lc->kind == BP_PBIN_NUMS && lc->op_code == BP_OP1('l') && lc->n_args == 2 &&
                            mc->arg_off + 4u == (uint32_t)s->nums_len) {
                            const bp_pbin_cmd *pr = bp_pbin_tail_at(stg, s, tot - 3);
                            bool prev_clean = (pr->kind == BP_PBIN_DOT_STROKE ||
                                               pr->kind == BP_PBIN_SEG_STROKE ||
                                               pr->kind == BP_PBIN_RECT_FILL ||
                                               pr->kind == BP_PBIN_POLY_FILL ||
                                               (pr->kind == BP_PBIN_NUMS &&
                                                (pr->op_code == BP_OP1('S') ||
                                                 pr->op_code == BP_OP1('s') ||
                                                 pr->op_code == BP_OP1('f') ||
                                                 pr->op_code == BP_OP1('F') ||
                                                 pr->op_code == BP_OP2('f', '*') ||
                                                 pr->op_code == BP_OP1('n') ||
                                                 pr->op_code == BP_OP1('w') ||
                                                 pr->op_code == BP_OP1('J') ||
                                                 pr->op_code == BP_OP1('j') ||
                                                 pr->op_code == BP_OP2('R', 'G') ||
                                                 pr->op_code == BP_OP1('G') ||
                                                 pr->op_code == BP_OP2('r', 'g') ||
                                                 pr->op_code == BP_OP1('g') ||
                                                 pr->op_code == BP_OP2('c', 'm') ||
                                                 pr->op_code == BP_OP1('q') ||
                                                 pr->op_code == BP_OP1('Q'))));
                            if (prev_clean) {
                                const double *v = s->nums + mc->arg_off;
                                if (v[0] == v[2] && v[1] == v[3]) {
                                    stg_n -= 2;
                                    if (stg_n > 0 && bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                                    if (!bp_pbin_ensure_cmd(s, 1)) return -1;
                                    bp_pbin_cmd *dc = &s->cmds[s->cmds_len++];
                                    dc->op_code = BP_OP1('S');
                                    dc->arg_off = mc->arg_off;
                                    dc->str_off = 0;
                                    dc->str_len = 1;
                                    dc->n_args = 2;
                                    dc->kind = BP_PBIN_DOT_STROKE;
                                    s->nums_len -= 2u;
                                    uint16_t d_cnt = 1;
                                    double *np = s->nums + s->nums_len;
                                    double *np_end = s->nums + s->nums_cap;
                                    while (p < fast_end && d_cnt < 65535u) {
                                        const uint8_t *rp = p;
                                        double x1, y1, x2, y2;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        const uint8_t *x1_s = rp;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &x1)) break;
                                        size_t x1_len = (size_t)(rp - x1_s);
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        const uint8_t *y1_s = rp;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &y1)) break;
                                        size_t y1_len = (size_t)(rp - y1_s);
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'm' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                                        if (rp + x1_len < fast_end && x1_len > 0u && x1_len <= 8u &&
                                            (bp_cc[rp[x1_len]] & BP_CC_STOP)) {
                                            uint64_t _a, _b;
                                            memcpy(&_a, x1_s, 8); memcpy(&_b, rp, 8);
                                            uint64_t _m = (~0ULL) >> ((8u - x1_len) << 3);
                                            if (((_a ^ _b) & _m) == 0ULL) { rp += x1_len; goto dot_x2_ok; }
                                        }
#endif
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &x2) || x2 != x1) break;
                                    dot_x2_ok:
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                                        if (rp + y1_len < fast_end && y1_len > 0u && y1_len <= 8u &&
                                            (bp_cc[rp[y1_len]] & BP_CC_STOP)) {
                                            uint64_t _a, _b;
                                            memcpy(&_a, y1_s, 8); memcpy(&_b, rp, 8);
                                            uint64_t _m = (~0ULL) >> ((8u - y1_len) << 3);
                                            if (((_a ^ _b) & _m) == 0ULL) { rp += y1_len; goto dot_y2_ok; }
                                        }
#endif
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &y2) || y2 != y1) break;
                                    dot_y2_ok:
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'l' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'S' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (np + 2u > np_end) {
                                            s->nums_len = (size_t)(np - s->nums);
                                            if (!bp_pbin_ensure_num(s, 4096u)) return -1;
                                            np = s->nums + s->nums_len;
                                            np_end = s->nums + s->nums_cap;
                                        }
                                        np[0] = x1; np[1] = y1;
                                        np += 2;
                                        d_cnt++;
                                        p = rp;
                                    }
                                    s->nums_len = (size_t)(np - s->nums);
                                    dc->str_len = d_cnt;
                                    goto cmd_emitted;
                                } else {
                                    stg_n -= 2;
                                    if (stg_n > 0 && bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                                    if (!bp_pbin_ensure_cmd(s, 1)) return -1;
                                    bp_pbin_cmd *sc = &s->cmds[s->cmds_len++];
                                    sc->op_code = BP_OP1('S');
                                    sc->arg_off = mc->arg_off;
                                    sc->str_off = 0;
                                    sc->str_len = 1;
                                    sc->n_args = 4;
                                    sc->kind = BP_PBIN_SEG_STROKE;
                                    uint16_t s_cnt = 1;
                                    double *np = s->nums + s->nums_len;
                                    double *np_end = s->nums + s->nums_cap;
                                    while (p < fast_end && s_cnt < 65535u) {
                                        const uint8_t *rp = p;
                                        double x1, y1, x2, y2;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        const uint8_t *x1_s = rp;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &x1)) break;
                                        size_t x1_len = (size_t)(rp - x1_s);
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        const uint8_t *y1_s = rp;
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &y1)) break;
                                        size_t y1_len = (size_t)(rp - y1_s);
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'm' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                                        if (rp + x1_len < fast_end && x1_len > 0u && x1_len <= 8u &&
                                            (bp_cc[rp[x1_len]] & BP_CC_STOP)) {
                                            uint64_t _a, _b;
                                            memcpy(&_a, x1_s, 8); memcpy(&_b, rp, 8);
                                            uint64_t _m = (~0ULL) >> ((8u - x1_len) << 3);
                                            if (((_a ^ _b) & _m) == 0ULL) { x2 = x1; rp += x1_len; goto seg_x2_ok; }
                                        }
#endif
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &x2)) break;
                                    seg_x2_ok:
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                                        if (rp + y1_len < fast_end && y1_len > 0u && y1_len <= 8u &&
                                            (bp_cc[rp[y1_len]] & BP_CC_STOP)) {
                                            uint64_t _a, _b;
                                            memcpy(&_a, y1_s, 8); memcpy(&_b, rp, 8);
                                            uint64_t _m = (~0ULL) >> ((8u - y1_len) << 3);
                                            if (((_a ^ _b) & _m) == 0ULL) { y2 = y1; rp += y1_len; goto seg_y2_ok; }
                                        }
#endif
                                        if (!bp_pbin_fast_dec(&rp, fast_end, &y2)) break;
                                    seg_y2_ok:
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'l' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (rp < fast_end && (*rp == ' ' || *rp == '\n')) rp++;
                                        while (rp < fast_end && (bp_cc[*rp] & BP_CC_WS)) rp++;
                                        if (rp + 1 >= fast_end || rp[0] != 'S' || !(bp_cc[rp[1]] & BP_CC_STOP)) break;
                                        rp++;
                                        if (np + 4u > np_end) {
                                            s->nums_len = (size_t)(np - s->nums);
                                            if (!bp_pbin_ensure_num(s, 4096u)) return -1;
                                            np = s->nums + s->nums_len;
                                            np_end = s->nums + s->nums_cap;
                                        }
                                        np[0] = x1; np[1] = y1; np[2] = x2; np[3] = y2;
                                        np += 4;
                                        s_cnt++;
                                        p = rp;
                                    }
                                    s->nums_len = (size_t)(np - s->nums);
                                    sc->str_len = s_cnt;
                                    goto cmd_emitted;
                                }
                            }
                        }
                    }
                    if (tot >= 3) {
                        size_t scan = tot, nl = 0;
                        while (scan > 0 && nl < 15) {
                            const bp_pbin_cmd *cl = bp_pbin_tail_at(stg, s, scan - 1);
                            if (cl->kind == BP_PBIN_NUMS && cl->op_code == BP_OP1('l')) { scan--; nl++; }
                            else break;
                        }
                        if (nl >= 2 && nl <= 14 && scan > 0) {
                            bp_pbin_cmd *mc = bp_pbin_tail_at(stg, s, scan - 1);
                            if (mc->kind == BP_PBIN_NUMS && mc->op_code == BP_OP1('m') && mc->n_args == 2 &&
                                mc->arg_off + (uint32_t)((nl + 1) * 2) == (uint32_t)s->nums_len) {
                                mc->kind = BP_PBIN_POLY_STROKE;
                                mc->op_code = op_code;
                                mc->n_args = (uint8_t)(nl + 1);
                                size_t keep = scan;
                                if (keep >= s->cmds_len) stg_n = (int)(keep - s->cmds_len);
                                else { s->cmds_len = keep; stg_n = 0; }
                            }
                        }
                    }
                }
                if (bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
                if (!bp_pbin_ensure_cmd(s, 1)) return -1;
                if (op_code == BP_OP1('q') || op_code == BP_OP1('Q') || op_code == BP_OP2('D', 'o')) {
                    have_last_tf = false;
                    tf_repeat = false;
                }
                /* Fold /DeviceRGB cs r g b (scn|sc) -> r g b rg (and /DeviceRGB CS r g b (SCN|SC) -> RG):
                 * avoids BP_PBIN_NAME, keeps needs_raw=false, and skips cs+scn dispatch in replay. */
                if ((op_code == BP_OP2('c', 's') || op_code == BP_OP2('C', 'S')) &&
                    tmp_kind == BP_PBIN_NAME && tmp_n == 0 && tmp_str_len == 9 &&
                    memcmp(data + tmp_str_off, "DeviceRGB", 9) == 0) {
                    const uint8_t *tp = p;
                    double c0 = 0.0, c1 = 0.0, c2 = 0.0;
                    if (bp_pbin_fast_dec(&tp, fast_end, &c0) &&
                        bp_pbin_fast_dec(&tp, fast_end, &c1) &&
                        bp_pbin_fast_dec(&tp, fast_end, &c2)) {
                        while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                        bool is_fill = (op_code == BP_OP2('c', 's'));
                        size_t clen = 0;
                        if (is_fill && tp + 3 < fast_end && tp[0] == 's' && tp[1] == 'c' && tp[2] == 'n' && (bp_cc[tp[3]] & BP_CC_STOP)) clen = 3;
                        else if (is_fill && tp + 2 < fast_end && tp[0] == 's' && tp[1] == 'c' && (bp_cc[tp[2]] & BP_CC_STOP)) clen = 2;
                        else if (!is_fill && tp + 3 < fast_end && tp[0] == 'S' && tp[1] == 'C' && tp[2] == 'N' && (bp_cc[tp[3]] & BP_CC_STOP)) clen = 3;
                        else if (!is_fill && tp + 2 < fast_end && tp[0] == 'S' && tp[1] == 'C' && (bp_cc[tp[2]] & BP_CC_STOP)) clen = 2;
                        if (clen > 0 && bp_pbin_ensure_num(s, 3)) {
                            uint32_t aoff_c = (uint32_t)s->nums_len;
                            s->nums[s->nums_len++] = c0;
                            s->nums[s->nums_len++] = c1;
                            s->nums[s->nums_len++] = c2;
                            bp_pbin_cmd *cmd = &s->cmds[s->cmds_len++];
                            cmd->op_code = is_fill ? BP_OP2('r', 'g') : BP_OP2('R', 'G');
                            cmd->arg_off = aoff_c;
                            cmd->str_off = 0;
                            cmd->str_len = 0;
                            cmd->n_args = 3;
                            cmd->kind = BP_PBIN_NUMS;
                            tmp_kind = BP_PBIN_NUMS;
                            p = tp + clen;
                            goto cmd_emitted;
                        }
                    }
                }
                /* Inline fast-path for repeated BT /sameFont size Tf (tx ty Td | a..f Tm) [(...)]TJ|(...)Tj ET
                 * blocks (e.g. abismo's 100MB+ label stream): avoids 4 intermediate commands,
                 * 4 stage flushes, and 12-16 tokenizer iterations per text block. */
                if (op_code == BP_OP2('B', 'T') && tmp_n == 0 && tmp_kind == BP_PBIN_NUMS &&
                    have_last_tf && last_tf_len > 0 && last_tf_len <= 32) {
                    const uint8_t *tp = p;
                    while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                    if (tp + 1 + last_tf_len < fast_end && tp[0] == '/' &&
                        memcmp(tp + 1, data + last_tf_off, last_tf_len) == 0 &&
                        (bp_cc[tp[1 + last_tf_len]] & BP_CC_STOP)) {
                        tp += 1 + last_tf_len;
                        double tb_nums[7];
                        if (bp_pbin_fast_dec(&tp, fast_end, &tb_nums[0])) {
                            while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                            if (tp + 2 < fast_end && tp[0] == 'T' && tp[1] == 'f' && (bp_cc[tp[2]] & BP_CC_STOP)) {
                                tp += 2;
                                int tn = 0;
                                while (tn < 6 && bp_pbin_fast_dec(&tp, fast_end, &tb_nums[1 + tn])) tn++;
                                uint32_t tm_op = 0;
                                if (tn == 2 || tn == 6) {
                                    while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                                    if (tp + 2 < fast_end && tp[0] == 'T' && (bp_cc[tp[2]] & BP_CC_STOP)) {
                                        if (tn == 2 && tp[1] == 'd') { tm_op = BP_OP2('T', 'd'); tp += 2; }
                                        else if (tn == 6 && tp[1] == 'm') { tm_op = BP_OP2('T', 'm'); tp += 2; }
                                    }
                                }
                                if (tm_op != 0) {
                                    while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                                    const uint8_t *so = tp;
                                    bool ok_str = false;
                                    uint8_t expect_j = 0;
                                    if (tp < fast_end && *tp == '[') {
                                        tp++;
                                        int pd = 0;
                                        while (tp < fast_end) {
                                            uint8_t ch = *tp++;
                                            if (pd == 0) {
                                                if (ch == ']') { ok_str = true; break; }
                                                if (ch == '(') pd = 1;
                                                else if (ch == '[') { ok_str = false; break; }
                                            } else {
                                                if (ch == '\\') { if (tp < fast_end) tp++; }
                                                else if (ch == '(') pd++;
                                                else if (ch == ')') pd--;
                                            }
                                        }
                                        expect_j = 'J';
                                    } else if (tp < fast_end && *tp == '(') {
                                        so = tp + 1;
                                        tp++;
                                        int pd = 1;
                                        while (tp < fast_end && pd > 0) {
                                            uint8_t ch = *tp++;
                                            if (ch == '\\') { if (tp < fast_end) tp++; }
                                            else if (ch == '(') pd++;
                                            else if (ch == ')') pd--;
                                        }
                                        if (pd == 0) { ok_str = true; expect_j = 'j'; }
                                    }
                                    if (ok_str) {
                                        const uint8_t *se = (expect_j == 'j') ? (tp - 1) : tp;
                                        while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                                        if (tp + 2 < fast_end && tp[0] == 'T' && tp[1] == expect_j && (bp_cc[tp[2]] & BP_CC_STOP)) {
                                            tp += 2;
                                            while (tp < fast_end && (bp_cc[*tp] & BP_CC_WS)) tp++;
                                            if (tp + 2 < fast_end && tp[0] == 'E' && tp[1] == 'T' && (bp_cc[tp[2]] & BP_CC_STOP)) {
                                                size_t slen = (size_t)(se - so);
                                                int total_n = 1 + tn;
                                                if (slen <= 65535u && bp_pbin_ensure_num(s, (size_t)total_n)) {
                                                    uint32_t aoff_tb = (uint32_t)s->nums_len;
                                                    for (int k = 0; k < total_n; k++) s->nums[s->nums_len++] = tb_nums[k];
                                                    bp_pbin_cmd *cmd = &s->cmds[s->cmds_len++];
                                                    cmd->op_code = tm_op;
                                                    cmd->arg_off = aoff_tb;
                                                    cmd->str_off = (uint32_t)(so - data);
                                                    cmd->str_len = (uint16_t)slen;
                                                    cmd->n_args = (uint8_t)total_n;
                                                    cmd->kind = BP_PBIN_TEXT_BLOCK;
                                                    needs_raw = true;
                                                    p = tp + 2;
                                                    goto cmd_emitted;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                /* Coalesce BT + same-font Tf + (Tm|Td) + (Tj|TJ) + ET -> BP_PBIN_TEXT_BLOCK */
                if (op_code == BP_OP2('E', 'T') && tmp_n == 0 && tmp_kind == BP_PBIN_NUMS &&
                    have_last_tf && s->cmds_len >= 4) {
                    bp_pbin_cmd *c_bt = &s->cmds[s->cmds_len - 4];
                    bp_pbin_cmd *c_tf = &s->cmds[s->cmds_len - 3];
                    bp_pbin_cmd *c_tm = &s->cmds[s->cmds_len - 2];
                    bp_pbin_cmd *c_tj = &s->cmds[s->cmds_len - 1];
                    if (c_bt->op_code == BP_OP2('B', 'T') && c_bt->kind == BP_PBIN_NUMS && c_bt->n_args == 0 &&
                        c_tf->op_code == BP_OP2('T', 'f') && c_tf->kind == BP_PBIN_NAME && c_tf->n_args == 1 &&
                        tf_repeat && c_tf->str_len == last_tf_len &&
                        memcmp(data + c_tf->str_off, data + last_tf_off, last_tf_len) == 0 &&
                        ((c_tm->op_code == BP_OP2('T', 'm') && c_tm->n_args == 6) ||
                         (c_tm->op_code == BP_OP2('T', 'd') && c_tm->n_args == 2)) &&
                        c_tm->kind == BP_PBIN_NUMS &&
                        c_tf->arg_off + 1u == c_tm->arg_off &&
                        (c_tj->op_code == BP_OP2('T', 'j') || c_tj->op_code == BP_OP2('T', 'J')) &&
                        (c_tj->kind == BP_PBIN_STR || c_tj->kind == BP_PBIN_STR_ARR)) {
                        c_bt->op_code = c_tm->op_code;
                        c_bt->kind = BP_PBIN_TEXT_BLOCK;
                        c_bt->arg_off = c_tf->arg_off;
                        c_bt->n_args = (uint8_t)(1u + c_tm->n_args);
                        c_bt->str_off = c_tj->str_off;
                        c_bt->str_len = c_tj->str_len;
                        s->cmds_len -= 3u;
                        goto cmd_emitted;
                    }
                }
                if (op_code == BP_OP2('T', 'f') && tmp_kind == BP_PBIN_NAME && tmp_n == 1) {
                    /* tf_repeat is true only when this Tf re-selects the font already
                     * active in gs.  TEXT_BLOCK replay does not execute Tf, so only
                     * such repeat blocks may be coalesced: a font change (or first
                     * use) must stay a Tf command. */
                    tf_repeat = have_last_tf && tmp_str_len == last_tf_len &&
                                memcmp(data + tmp_str_off, data + last_tf_off, tmp_str_len) == 0;
                    if (!tf_repeat) {
                        last_tf_off = tmp_str_off;
                        last_tf_len = tmp_str_len;
                        have_last_tf = true;
                    }
                }
                uint32_t aoff = (uint32_t)s->nums_len;
                if (tmp_n > 0) {
                    if (!bp_pbin_ensure_num(s, (size_t)tmp_n)) return -1;
                    for (int k = 0; k < tmp_n; k++) s->nums[s->nums_len++] = tmp_nums[k];
                }
                bp_pbin_cmd *cmd = &s->cmds[s->cmds_len++];
                cmd->op_code = op_code;
                cmd->arg_off = aoff;
                cmd->str_off = tmp_str_off;
                cmd->str_len = tmp_str_len;
                cmd->n_args = (uint8_t)tmp_n;
                cmd->kind = tmp_kind;
            }
        cmd_emitted:
            if (tmp_complex || tmp_kind != BP_PBIN_NUMS) needs_raw = true;
            tmp_n = 0;
            tmp_str_off = 0;
            tmp_str_len = 0;
            tmp_kind = BP_PBIN_NUMS;
            tmp_complex = false;
            last_good_end = (size_t)(p - data);
            op_start = p;
            continue;
        } else if (c == '/') {
            const uint8_t *q = p + 1;
            const uint8_t *qlim = p + 48;
            while (q < qlim && !(bp_cc[*q] & BP_CC_STOP) && *q != '#') q++;
            if (q < qlim && *q != '#' && tmp_kind == BP_PBIN_NUMS && tmp_n == 0) {
                tmp_str_off = (uint32_t)((p + 1) - data);
                tmp_str_len = (uint16_t)(q - (p + 1));
                tmp_kind = BP_PBIN_NAME;
                p = q;
                continue;
            }
            tmp_complex = true;
            p++;
            while (p < fast_end && !(bp_cc[*p] & BP_CC_STOP)) p++;
            continue;
        } else if (c == '(') {
            const uint8_t *q = p + 1;
            const uint8_t *qlim = (p + 56 < fast_end) ? (p + 56) : fast_end;
            while (q < qlim && *q != ')' && *q != '(' && *q != '\\' && *q != '\r') q++;
            if (q < qlim && *q == ')' && tmp_kind == BP_PBIN_NUMS && tmp_n == 0) {
                tmp_str_off = (uint32_t)((p + 1) - data);
                tmp_str_len = (uint16_t)(q - (p + 1));
                tmp_kind = BP_PBIN_STR;
                p = q + 1;
                continue;
            }
            /* General literal string */
            tmp_complex = true;
            p++;
            int dp = 1;
            while (p < fast_end && dp > 0) {
                uint8_t ch = *p++;
                if (ch == '\\') { if (p < fast_end) p++; }
                else if (ch == '(') dp++;
                else if (ch == ')') dp--;
            }
            if (dp != 0) break;
            continue;
        } else if (c == '[') {
            const uint8_t *q = p + 1;
            const uint8_t *qlim = (p + 62 < fast_end) ? (p + 62) : fast_end;
            while (q < qlim && (bp_cc[*q] & BP_CC_WS)) q++;
            if (q < qlim && *q == '(' && tmp_kind == BP_PBIN_NUMS && tmp_n == 0) {
                const uint8_t *s0 = q + 1;
                const uint8_t *s1 = s0;
                while (s1 < qlim && *s1 != ')' && *s1 != '(' && *s1 != '\\' && *s1 != '\r') s1++;
                if (s1 < qlim && *s1 == ')') {
                    const uint8_t *r = s1 + 1;
                    while (r < qlim && (bp_cc[*r] & BP_CC_WS)) r++;
                    if (r < qlim && *r == ']') {
                        tmp_str_off = (uint32_t)(s0 - data);
                        tmp_str_len = (uint16_t)(s1 - s0);
                        tmp_kind = BP_PBIN_STR_ARR;
                        p = r + 1;
                        continue;
                    }
                }
            }
            /* General array */
            tmp_complex = true;
            p++;
            int ad = 1;
            while (p < fast_end && ad > 0) {
                uint8_t ch = *p++;
                if (ch == '[') ad++;
                else if (ch == ']') ad--;
                else if (ch == '(') {
                    int dp = 1;
                    while (p < fast_end && dp > 0) {
                        uint8_t sc = *p++;
                        if (sc == '\\') { if (p < fast_end) p++; }
                        else if (sc == '(') dp++;
                        else if (sc == ')') dp--;
                    }
                } else if (ch == '<') {
                    while (p < fast_end && *p != '>') p++;
                    if (p < fast_end) p++;
                }
            }
            if (ad != 0) break;
            continue;
        } else if (c == '<') {
            if (p[1] == '<') {
                /* Inline dictionary (e.g. BDC property lists): skip the
                 * balanced << ... >> as one complex token; the operator that
                 * consumes it becomes a RAW_SEQ and the rest of the chunk
                 * still replays from the parsed command list. */
                tmp_complex = true;
                p += 2;
                int dd = 1;
                while (p < fast_end && dd > 0) {
                    uint8_t ch = *p++;
                    if (ch == '<') {
                        if (p < fast_end && *p == '<') { dd++; p++; }
                        else {
                            while (p < fast_end && *p != '>') p++;
                            if (p < fast_end) p++;
                        }
                    } else if (ch == '>') {
                        if (p < fast_end && *p == '>') { dd--; p++; }
                    } else if (ch == '(') {
                        int dp = 1;
                        while (p < fast_end && dp > 0) {
                            uint8_t sc = *p++;
                            if (sc == '\\') { if (p < fast_end) p++; }
                            else if (sc == '(') dp++;
                            else if (sc == ')') dp--;
                        }
                    } else if (ch == '%') {
                        while (p < fast_end && *p != '\n' && *p != '\r') p++;
                    }
                }
                if (dd != 0) break;
                continue;
            }
            tmp_complex = true;
            p++;
            while (p < fast_end && *p != '>') p++;
            if (p >= fast_end) break;
            p++;
            continue;
        } else if (c == '%') {
            p++;
            while (p < fast_end && *p != '\n' && *p != '\r') p++;
            continue;
        } else {
            bp_pbin_freeze_raw(ctx, bank, s, data, len, true);
            goto ring_publish; /* unexpected delimiter (e.g. stray ')', ']', '>') -> bail */
        }

    skip_complex_tok:
        while (p < fast_end && !(bp_cc[*p] & BP_CC_STOP)) p++;
    }

    if (bp_pbin_stage_flush(s, stg, &stg_n)) return -1;
    s->tail_off = last_good_end;
    s->ok = true;
    bp_pbin_freeze_raw(ctx, bank, s, data, len, needs_raw);
ring_publish:
    if (ctx->ring_mode) {
        atomic_store_explicit(&ctx->ring_slot_state[slot_idx], 1, memory_order_seq_cst);
        if (tid == atomic_load_explicit(&ctx->ring_next_z, memory_order_seq_cst)) {
            pthread_mutex_lock(&ctx->replay_mu);
            pthread_cond_signal(&ctx->replay_cv);
            pthread_mutex_unlock(&ctx->replay_mu);
        }
    }
    return 0;
}

/* A full opaque paint can be delayed across intersecting path clips. Pixels
 * leaving the clip receive the previous color; those remaining are overwritten
 * by the next paint. Flush before anything else can observe the surface. */
static bool bp_page_quad(const double *v, bp_mat m, int w, int h) {
    if (m.b != 0 || m.c != 0) return false;
    unsigned seen = 0, first = 0, prev = 0;
    for (int i = 0; i < 4; i++) {
        double x = m.a * v[2*i] + m.e, y = m.d * v[2*i+1] + m.f;
        if (!(x <= 0 || x >= w) || !(y <= 0 || y >= h)) return false;
        int j = (i+1) % 4;
        if (v[2*i] != v[2*j] && v[2*i+1] != v[2*j+1]) return false;
        unsigned corner = (x > 0) + 2u*(y > 0);
        if (!i) first = corner;
        else if ((prev ^ corner) == 3) return false;
        prev = corner;
        seen |= 1u << corner;
    }
    return seen == 15 && (prev ^ first) != 3;
}

static void bp_finish_clip_run(bp_surface *surf, bp_gstate *gs, bp_clip_row *rows,
                               const uint8_t color[4]) {
    /* Writes rgba8_direct directly; settle any deferred background first. */
    if (color[3]) bp_surface_ensure_bg(surf);
    if (color[3]) {
        uint32_t col32;
        memcpy(&col32, color, 4);
        const uint8_t * restrict cmask = gs->clip_mask;
        uint8_t * restrict dst = surf->rgba8_direct;
        const int w = surf->w, h = surf->h;
#if defined(__ARM_NEON) || defined(__aarch64__)
        const uint32x4_t vcol = vdupq_n_u32(col32);
#endif
        for (int y = 0; y < h; y++) {
            int x = rows[y].lo, x1 = rows[y].hi;
            if (x >= x1) continue;
            size_t off = (size_t)y * (size_t)w;
            const uint8_t * restrict mrow = cmask + off;
            uint32_t * restrict prow = (uint32_t *)(void *)(dst + 4u * off);
#if defined(__ARM_NEON) || defined(__aarch64__)
            for (; x + 16 <= x1; x += 16) {
                uint8x16_t m = vld1q_u8(mrow + x);
                if (vmaxvq_u8(m) == 0u) continue;
                if (vminvq_u8(m) != 0u) {
                    vst1q_u32(prow + x +  0, vcol);
                    vst1q_u32(prow + x +  4, vcol);
                    vst1q_u32(prow + x +  8, vcol);
                    vst1q_u32(prow + x + 12, vcol);
                    continue;
                }
                for (int k = 0; k < 16; k++) {
                    if (mrow[x + k]) prow[x + k] = col32;
                }
            }
#endif
            for (; x < x1; x++) {
                if (mrow[x]) prow[x] = col32;
            }
        }
    }
    free(rows);
}

/* Replay pre-parsed binary commands on main thread (zero ASCII / zero float parsing). */
static void bp_pbin_replay_slot(bp_pbin_ctx *ctx, const bp_pbin_slot *s) {
    const bp_pbin_cmd *cmds = s->cmds;
    size_t n_cmds = s->cmds_len;
    const double *nums = s->nums;
    const uint8_t *raw = s->raw;
    static const uint8_t k_et_bytes[2] = {'E', 'T'};
    const double sw_d = (double)ctx->surf->w;
    const double sh_d = (double)ctx->surf->h;
    const int sw_i = ctx->surf->w;
    const int sh_i = ctx->surf->h;
    uint8_t * const rgba8 = (!ctx->surf->rgba && !ctx->surf->rgba16 && !ctx->surf->premul)
                            ? ctx->surf->rgba8_direct : NULL;

    bp_gstate *gs;
    bool ctm_aa;
    double ctm_td_s2;
    double re_pad;
    bool re_stroke_skip;
    bool rbatch_ctm_ok;
#define BP_PBIN_REFRESH_GS() do { \
    gs = &ctx->gs_stack[ctx->gs_top]; \
    ctm_aa = (fabs(gs->ctm.b) < 1e-12 && fabs(gs->ctm.c) < 1e-12); \
    ctm_td_s2 = gs->ctm.c * gs->ctm.c + gs->ctm.d * gs->ctm.d; \
    double _sa = fabs(gs->ctm.a), _sd = fabs(gs->ctm.d); \
    double _smax = ctm_aa ? (_sa > _sd ? _sa : _sd) : bp_mat_scale(gs->ctm); \
    re_pad = gs->line_width * _smax * 2.0 + 4.0; \
    if (re_pad < 8.0) re_pad = 8.0; \
    double _scale = ctm_aa ? (0.5 * (_sa + _sd)) : _smax; \
    double _lw_px = gs->line_width * _scale; \
    if (_lw_px <= 0.0) _lw_px = 0.5; \
    float _eff_a = gs->stroke_alpha; \
    if (_lw_px * 0.5 < 0.25) _eff_a *= (float)(_lw_px / 0.5); \
    re_stroke_skip = (gs->dash_len == 0 && gs->smask_dict == NULL && gs->bm == BP_BM_NORMAL && _eff_a <= 1e-6f); \
    rbatch_ctm_ok = (ctx->rbatch.len > 0 && \
                     ctx->rbatch.ctm.a == gs->ctm.a && ctx->rbatch.ctm.d == gs->ctm.d && \
                     ctx->rbatch.ctm.e == gs->ctm.e && ctx->rbatch.ctm.f == gs->ctm.f && \
                     ctx->rbatch.ctm.b == gs->ctm.b && ctx->rbatch.ctm.c == gs->ctm.c); \
} while (0)
    BP_PBIN_REFRESH_GS();
    bp_clip_row *rows = NULL;
    int rows_ay0 = 0, rows_ay1 = sh_i;
    uint8_t color[4] = {0};
    float color_f[3] = {0};
    bp_clip_batch_item *cbatch = ctx->cbatch_pool;
    int cbatch_n = 0;
    double raw_c[32][6];
    double raw_mx = 0.0, raw_my = 0.0, raw_flat = 0.25;
    int raw_cn = 0;
    bool sbatch_dirty = (ctx->surf->sbatch != NULL);
#define BP_MAT_RAW_C() do { \
    if (raw_cn > 0) { \
        bp_path_move(&ctx->path, raw_mx, raw_my); \
        for (int _rc = 0; _rc < raw_cn; _rc++) { \
            bp_path_cubic(&ctx->path, raw_c[_rc][0], raw_c[_rc][1], \
                          raw_c[_rc][2], raw_c[_rc][3], raw_c[_rc][4], raw_c[_rc][5], raw_flat); \
        } \
        raw_cn = 0; \
    } \
} while (0)
#define BP_FLUSH_CBATCH() do { \
    if (cbatch_n > 0) { \
        bool _aa_ok = true; \
        if (rows && ctx->aa) { \
            bp_clip_aa_shrink_batch(cbatch, cbatch_n, ctx->surf, ctx->aa, \
                                    gs->clip_mask, rows, &rows_ay0, &rows_ay1, \
                                    ctx->num_threads, &_aa_ok); \
            if (!_aa_ok) { \
                bp_clip_aa_destroy(ctx->aa); \
                ctx->aa = NULL; \
            } \
        } \
        cbatch_n = 0; \
    } \
} while (0)
    if (ctx->aa && rgba8) {
        rows = malloc(3u * (size_t)sh_i * sizeof(*rows));
        if (rows) {
            bp_clip_aa_init_rows(ctx->aa, rows, &rows_ay0, &rows_ay1);
            if (bp_clip_aa_get_color(ctx->aa, color_f)) {
                for (int j = 0; j < 3; j++) color[j] = bp_f32_to_u8(color_f[j]);
                color[3] = 255;
            }
        }
    }
    for (size_t ci = 0; ci < n_cmds; ci++) {
        const bp_pbin_cmd *cmd = &cmds[ci];
        uint8_t kind = cmd->kind;
        /* Marked-content commands carry their state through exec_one_op; a
         * raw sequence gates each of its own operators there. Every other fast
         * command is dropped while a hidden sequence is open. */
        if (kind != BP_PBIN_RAW_SEQ) {
            uint32_t ocop = cmd->op_code;
            if (ocop == BP_OP3('B', 'M', 'C')) {
                if (ctx->oc.skip > 0) { if (ctx->oc.skip < 1000000) ctx->oc.skip++; }
                else ctx->oc.depth++;
                continue;
            }
            if (ocop == BP_OP3('E', 'M', 'C')) {
                if (ctx->oc.skip > 0) {
                    ctx->oc.skip--;
                    if (ctx->oc.skip == 0 && ctx->oc.depth > 0) ctx->oc.depth--;
                } else if (ctx->oc.depth > 0) {
                    ctx->oc.depth--;
                }
                continue;
            }
            if (ocop == BP_OP3('B', 'D', 'C')) {
                bp_pbin_exec_one_op(ctx, ocop, NULL, 0, NULL, NULL);
                continue;
            }
            if (ctx->oc.skip > 0) continue;
        } else {
            uint32_t ocop = cmd->op_code;
            /* /Name << /Lang (es) >> BDC reaches us as a raw sequence: it is
             * marked content, not a paint, so execute it without retiring the
             * pending clip run. Only /OC BDC can ever toggle optional content. */
            if (ocop == BP_OP3('B', 'M', 'C')) {
                if (ctx->oc.skip > 0) { if (ctx->oc.skip < 1000000) ctx->oc.skip++; }
                else ctx->oc.depth++;
                continue;
            }
            if (ocop == BP_OP3('E', 'M', 'C')) {
                if (ctx->oc.skip > 0) {
                    ctx->oc.skip--;
                    if (ctx->oc.skip == 0 && ctx->oc.depth > 0) ctx->oc.depth--;
                } else if (ctx->oc.depth > 0) {
                    ctx->oc.depth--;
                }
                continue;
            }
            if (ocop == BP_OP3('B', 'D', 'C')) {
                if (ctx->oc.skip > 0) {
                    if (ctx->oc.skip < 1000000) ctx->oc.skip++;
                    continue;
                }
                const uint8_t *rp = raw + cmd->str_off;
                size_t rl = cmd->str_len;
                while (rl > 0 && (bp_cc[*rp] & BP_CC_WS)) { rp++; rl--; }
                if (!(rl >= 3 && rp[0] == '/' && rp[1] == 'O' && rp[2] == 'C' &&
                      (rl == 3 || (bp_cc[rp[3]] & BP_CC_STOP)))) {
                    ctx->oc.depth++;
                    continue;
                }
                bp_pbin_exec_raw_slice(ctx, raw + cmd->str_off, cmd->str_len);
                BP_PBIN_REFRESH_GS();
                continue;
            }
            if (ctx->oc.skip > 0) continue;
        }
        /* The 'n' fast path can intersect the clip mask in place: settle queued
         * zero-length strokes that reference the mask before it changes. */
        if ((cmd->op_code == BP_OP1('n') || kind == BP_PBIN_ELLIPSE_CLIP || kind == BP_PBIN_POLY_CLIP) && ctx->surf->sbatch)
            bp_surface_flush_sbatch(ctx->surf, ctx->num_threads);
        if (rgba8 && (rows || cmd->op_code == BP_OP1('n') || kind == BP_PBIN_ELLIPSE_CLIP || kind == BP_PBIN_POLY_CLIP)) {
            uint32_t op = cmd->op_code;
            bool simple = kind == BP_PBIN_NUMS;
            bool safe = simple && (op == BP_OP1('m') || op == BP_OP1('l') || op == BP_OP1('c') ||
                op == BP_OP1('v') || op == BP_OP1('y') || op == BP_OP1('h') || op == BP_OP1('W') ||
                op == BP_OP2('W','*') || op == BP_OP2('r','e') || op == BP_OP2('r','g') || op == BP_OP1('g'));
            safe |= (kind == BP_PBIN_ELLIPSE_CLIP || kind == BP_PBIN_POLY_CLIP) ||
                    (kind == BP_PBIN_POLY_STROKE && op == BP_OP1('h')) ||
                    (kind == BP_PBIN_NAME && (op == BP_OP2('c','s') || op == BP_OP2('r','i'))) ||
                    (simple && (op == BP_OP2('s','c') || op == BP_OP3('s','c','n') ||
                                op == BP_OP1('q') || op == BP_OP1('Q') || op == BP_OP2('c','m')));
            if (kind == BP_PBIN_POLY_CLIP && raw_cn == 0 && !ctx->path.pt_len &&
                !ctx->stag_n && !ctx->rbatch.len && gs->fill_alpha == 1 && !gs->smask_dict &&
                gs->bm == BP_BM_NORMAL && sw_i > 1 && sh_i > 1 && sh_i <= 65536 &&
                bp_gstate_ensure_clip_owned(gs, sw_i, sh_i)) {
                if (!rows) {
                    rows = malloc(3u * (size_t)sh_i * sizeof(*rows));
                    if (rows) {
                        for (int y = 0; y < sh_i; y++) rows[y] = (bp_clip_row){0, sw_i};
                        if (!ctx->aa) ctx->aa = bp_clip_aa_create(sw_i, sh_i);
                    }
                }
                if (rows && ctx->aa && ctx->num_threads > 1 && sh_i >= 64) {
                    if (!cbatch) cbatch = (bp_clip_batch_item *)calloc(BP_CLIP_BATCH_CAP, sizeof(*cbatch));
                    if (cbatch) {
                        int nv = (int)cmd->n_args;
                        bp_clip_batch_item *it = &cbatch[cbatch_n++];
                        it->raw_cn = 0;
                        it->pre_ellipse = false;
                        bp_path *p = &it->path;
                        if (p->pt_cap < nv) {
                            int nc = nv < 32 ? 32 : nv;
                            bp_pt *np = (bp_pt *)realloc(p->pts, (size_t)nc * sizeof(bp_pt));
                            if (np) { p->pts = np; p->pt_cap = nc; }
                        }
                        if (p->sub_cap < 1) {
                            bp_subpath *ns = (bp_subpath *)realloc(p->subs, 4u * sizeof(bp_subpath));
                            if (ns) { p->subs = ns; p->sub_cap = 4; }
                        }
                        if (p->pt_cap >= nv && p->sub_cap >= 1) {
                            memcpy(p->pts, nums + cmd->arg_off, (size_t)nv * 2u * sizeof(double));
                            p->pt_len = nv;
                            p->sub_len = 1;
                            p->subs[0].start = 0;
                            p->subs[0].count_closed = (uint32_t)nv | BP_SUB_CLOSED_BIT;
                            it->ctm = gs->ctm;
                            it->even_odd = (op == BP_OP2('W', '*'));
                            it->have_color = bp_clip_aa_get_color(ctx->aa, it->prev_color_f);
                            memcpy(it->prev_color, color, 4);
                            if (cbatch_n >= BP_CLIP_BATCH_CAP) BP_FLUSH_CBATCH();
                            continue;
                        }
                        cbatch_n--;
                    }
                }
            }
            if (kind == BP_PBIN_ELLIPSE_CLIP && raw_cn == 0 && !ctx->path.pt_len &&
                !ctx->stag_n && !ctx->rbatch.len && gs->fill_alpha == 1 && !gs->smask_dict &&
                gs->bm == BP_BM_NORMAL && sw_i > 1 && sh_i > 1 && sh_i <= 65536 &&
                fabs(gs->ctm.b) < 1e-9 && fabs(gs->ctm.c) < 1e-9 &&
                bp_gstate_ensure_clip_owned(gs, sw_i, sh_i)) {
                if (!rows) {
                    rows = malloc(3u * (size_t)sh_i * sizeof(*rows));
                    if (rows) {
                        for (int y = 0; y < sh_i; y++) rows[y] = (bp_clip_row){0, sw_i};
                        if (!ctx->aa) ctx->aa = bp_clip_aa_create(sw_i, sh_i);
                    }
                }
                if (rows && ctx->aa && ctx->num_threads > 1 && sh_i >= 64) {
                    if (!cbatch) cbatch = (bp_clip_batch_item *)calloc(BP_CLIP_BATCH_CAP, sizeof(*cbatch));
                    if (cbatch) {
                        const double *ev = nums + cmd->arg_off;
                        bp_clip_batch_item *it = &cbatch[cbatch_n++];
                        it->raw_cn = 0;
                        it->pre_ellipse = true;
                        it->ell_cx = gs->ctm.a * ev[0] + gs->ctm.e;
                        it->ell_cy = gs->ctm.d * ev[1] + gs->ctm.f;
                        it->ell_rx = fabs(gs->ctm.a) * ev[2];
                        it->ell_ry = fabs(gs->ctm.d) * ev[3];
                        it->ctm = gs->ctm;
                        it->even_odd = (op == BP_OP2('W', '*'));
                        it->have_color = bp_clip_aa_get_color(ctx->aa, it->prev_color_f);
                        memcpy(it->prev_color, color, 4);
                        if (cbatch_n >= BP_CLIP_BATCH_CAP) BP_FLUSH_CBATCH();
                        continue;
                    }
                }
            }
            /* Q restoring a different clip mask changes which pixels a pending
             * clip run retires; only a neutral Q may stay inside the run. */
            if (op == BP_OP1('Q') && (ctx->gs_top <= 0 ||
                ctx->gs_stack[ctx->gs_top - 1].clip_mask != gs->clip_mask))
                safe = false;
            if (simple && op == BP_OP1('n') && ctx->pending_clip && (ctx->path.pt_len || raw_cn > 0) &&
                !ctx->stag_n && !ctx->rbatch.len && gs->fill_alpha == 1 && !gs->smask_dict &&
                gs->bm == BP_BM_NORMAL && sw_i > 1 && sh_i > 1 && sh_i <= 65536 &&
                bp_gstate_ensure_clip_owned(gs, sw_i, sh_i)) {
                if (!rows) {
                    rows = malloc(3u * (size_t)sh_i * sizeof(*rows));
                    if (rows) {
                        for (int y = 0; y < sh_i; y++) rows[y] = (bp_clip_row){0,sw_i};
                        if (!ctx->aa) ctx->aa = bp_clip_aa_create(sw_i, sh_i);
                    }
                }
                if (rows && ctx->aa) {
                    if (ctx->num_threads > 1 && sh_i >= 64 &&
                        (raw_cn > 0 || (ctx->path.sub_len == 1 && ctx->path.pt_len >= 3))) {
                        if (!cbatch) cbatch = (bp_clip_batch_item *)calloc(BP_CLIP_BATCH_CAP, sizeof(*cbatch));
                        if (cbatch) {
                            bp_clip_batch_item *it = &cbatch[cbatch_n++];
                            if (raw_cn > 0) {
                                it->raw_cn = raw_cn;
                                it->raw_mx = raw_mx;
                                it->raw_my = raw_my;
                                it->raw_flat = raw_flat;
                                memcpy(it->raw_c, raw_c, (size_t)raw_cn * 6u * sizeof(double));
                                raw_cn = 0;
                            } else {
                                it->raw_cn = 0;
                                bp_path tmp_p = it->path;
                                it->path = ctx->path;
                                ctx->path = tmp_p;
                                bp_path_reset(&ctx->path);
                            }
                            it->ctm = gs->ctm;
                            it->even_odd = (ctx->pending_clip == 2);
                            it->have_color = bp_clip_aa_get_color(ctx->aa, it->prev_color_f);
                            memcpy(it->prev_color, color, 4);
                            ctx->pending_clip = 0;
                            if (cbatch_n >= BP_CLIP_BATCH_CAP) BP_FLUSH_CBATCH();
                            continue;
                        }
                    }
                    BP_MAT_RAW_C();
                    BP_FLUSH_CBATCH();
                    bool aa_ok = true;
                    if (bp_clip_aa_shrink_rows(&ctx->path, gs->ctm, ctx->pending_clip == 2,
                            ctx->surf, ctx->aa, gs->clip_mask, rows, color[3] ? color : NULL,
                            &rows_ay0, &rows_ay1, &aa_ok)) {
                        if (!aa_ok) {
                            bp_clip_aa_destroy(ctx->aa);
                            ctx->aa = NULL;
                        }
                        ctx->pending_clip = 0;
                        bp_path_reset(&ctx->path);
                        continue;
                    }
                    if (!aa_ok) {
                        bp_clip_aa_destroy(ctx->aa);
                        ctx->aa = NULL;
                    }
                } else if (rows) {
                    BP_MAT_RAW_C();
                    BP_FLUSH_CBATCH();
                    if (bp_clip_shrink(&ctx->path, gs->ctm, ctx->pending_clip == 2,
                        gs->clip_mask, ctx->surf, rows, color[3] ? color : NULL,
                        &rows_ay0, &rows_ay1)) {
                        ctx->pending_clip = 0;
                        bp_path_reset(&ctx->path);
                        continue;
                    }
                }
            }
            bool fstar = (op == BP_OP2('f', '*'));
            bool plain_fill = (op == BP_OP1('f') || op == BP_OP1('F'));
            /* An even-odd fill of a full-page quad is the same opaque paint as
             * f/F here (a quad has one winding whatever the fill rule), and it
             * must keep the pending clip run alive rather than flush it early. */
            bool quad_staged = !ctx->rbatch.len &&
                ((ctx->stag_n == 4 && !ctx->path.pt_len) ||
                 (fstar && ctx->path.pt_len == 4 && !ctx->stag_n));
            bool empty_path = !ctx->stag_n && !ctx->path.pt_len;
            bool opaque_fill = gs->fill_alpha >= 1.0f && gs->bm == BP_BM_NORMAL && !gs->smask_dict;
            if (rows && !ctx->pending_clip && gs->fill_cs != BP_CS_PATTERN && opaque_fill &&
                (plain_fill || fstar) && (empty_path || quad_staged)) {
                bool full = false;
                if (simple && ctx->rbatch.len == 1) {
                    float x0,y0,x1,y1;
                    bp_rect_batch_get(&ctx->rbatch, 0, &x0,&y0,&x1,&y1);
                    full = x0 <= 0 && y0 <= 0 && x1 >= sw_i && y1 >= sh_i;
                } else if (kind == BP_PBIN_POLY_FILL && cmd->n_args == 4 && !ctx->rbatch.len) {
                    full = bp_page_quad(nums + cmd->arg_off, gs->ctm, sw_i, sh_i);
                } else if (quad_staged) {
                    double qv[8];
                    if (ctx->path.pt_len == 4) {
                        for (int q = 0; q < 4; q++) {
                            qv[2*q] = ctx->path.pts[q].x;
                            qv[2*q+1] = ctx->path.pts[q].y;
                        }
                    } else {
                        for (int q = 0; q < 4; q++) {
                            qv[2*q] = ctx->stag_x[q];
                            qv[2*q+1] = ctx->stag_y[q];
                        }
                    }
                    full = bp_page_quad(qv, gs->ctm, sw_i, sh_i);
                }
                if (full) {
                    if (!color[3] && ctx->surf->sbatch) bp_surface_flush_sbatch(ctx->surf, ctx->surf->sbatch_threads);
                    for (int j = 0; j < 3; j++) {
                        color[j] = bp_f32_to_u8(gs->fill_rgb[j]);
                        color_f[j] = gs->fill_rgb[j];
                    }
                    color[3] = 255;
                    if (ctx->aa) bp_clip_aa_set_color(ctx->aa, color_f);
                    bp_path_reset(&ctx->path);
                    ctx->stag_n = 0;
                    ctx->stag_closed = false;
                    ctx->rbatch.len = 0;
                    continue;
                }
            }
            bool raw_full_paint = false;
            if (rows && !safe) {
                BP_MAT_RAW_C();
                BP_FLUSH_CBATCH();
                if (ctx->aa && (op == BP_OP1('f') || op == BP_OP1('F') || op == BP_OP2('f', '*')) &&
                    ctx->stag_n == 4 && ctx->path.pt_len == 0 && ctx->rbatch.len == 0) {
                    double qv[8];
                    for (int q = 0; q < 4; q++) { qv[2*q] = ctx->stag_x[q]; qv[2*q+1] = ctx->stag_y[q]; }
                    raw_full_paint = bp_page_quad(qv, gs->ctm, sw_i, sh_i);
                }
                bp_finish_clip_run(ctx->surf, gs, rows, color);
                rows = NULL;
                color[3] = 0;
                if (raw_full_paint) {
                    float cf[3] = { gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2] };
                    bp_clip_aa_set_color(ctx->aa, cf);
                }
            }
            if (!rows && ctx->aa && !safe && !raw_full_paint) bp_pbin_aa_finish(ctx);
        }
        if (kind == BP_PBIN_TEXT_BLOCK) {
            const double *v = nums + cmd->arg_off;
            double fs = v[0];
            gs->font_size = fs;
            /* Fast path: subpixel plain text with no active text clip needs no
             * clip reset/end calls at all. */
            if (!gs->type3_font && !gs->text_clip) {
                int rmode = gs->render_mode;
                if (rmode == 0 || rmode == 3 || rmode < 0 || rmode > 7) {
                    if (fs <= 0.0) continue;
                    if (cmd->op_code == BP_OP2('T', 'd')) {
                        if (ctm_td_s2 * (fs * fs) < 0.25) continue;
                    } else {
                        double tc = v[3] * gs->ctm.a + v[4] * gs->ctm.c;
                        double td = v[3] * gs->ctm.b + v[4] * gs->ctm.d;
                        if ((tc * tc + td * td) * (fs * fs) < 0.25) continue;
                    }
                }
            }
            /* Coalesced BT ... ET: begin the text object's clip accumulator here
             * and apply it after the showing op, exactly as the BT / ET pair
             * would have done before coalescing. */
            if (gs->text_clip) bp_text_clip_reset(gs);
            if (gs->type3_font) {
                /* Type 3 CharProcs can paint outside the nominal text box, so the
                 * font-size subpixel skips below are unsafe here; only a singular
                 * glyph matrix (fs == 0) is dropped (and still advances nothing). */
                if (fs != 0.0) {
                    bp_mat tm = (cmd->op_code == BP_OP2('T', 'd'))
                        ? (bp_mat){1.0, 0.0, 0.0, 1.0, v[1], v[2]}
                        : (bp_mat){v[1], v[2], v[3], v[4], v[5], v[6]};
                    gs->tm = tm;
                    gs->tlm = tm;
                    bp_draw_text_bytes(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, ctx->base_ctm, ctx->num_threads,
                                       ctx->depth, gs, raw + cmd->str_off, cmd->str_len,
                                       ctx->surf, k_et_bytes, k_et_bytes + 2);
                }
                bp_text_clip_end(ctx->surf, gs, ctx->surf->w, ctx->surf->h);
                continue;
            }
            /* The subpixel skips only describe plain fill/invisible text; stroked
             * glyphs depend on the line width and clip modes need their outline
             * path whatever the font size, so those modes always draw here. */
            int rmode = gs->render_mode;
            bool plain = (rmode == 0 || rmode == 3 || rmode < 0 || rmode > 7);
            if (fs > 0.0) {
                if (cmd->op_code == BP_OP2('T', 'd')) {
                    if (!plain || ctm_td_s2 * (fs * fs) >= 0.25) {
                        bp_mat tm = {1.0, 0.0, 0.0, 1.0, v[1], v[2]};
                        gs->tm = tm;
                        gs->tlm = tm;
                        bp_draw_text_bytes(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, ctx->base_ctm, ctx->num_threads,
                                           ctx->depth, gs, raw + cmd->str_off, cmd->str_len,
                                           ctx->surf, k_et_bytes, k_et_bytes + 2);
                    }
                } else {
                    double tc = v[3] * gs->ctm.a + v[4] * gs->ctm.c;
                    double td = v[3] * gs->ctm.b + v[4] * gs->ctm.d;
                    if (!plain || (tc * tc + td * td) * (fs * fs) >= 0.25) {
                        bp_mat tm = {v[1], v[2], v[3], v[4], v[5], v[6]};
                        gs->tm = tm;
                        gs->tlm = tm;
                        bp_draw_text_bytes(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, ctx->base_ctm, ctx->num_threads,
                                           ctx->depth, gs, raw + cmd->str_off, cmd->str_len,
                                           ctx->surf, k_et_bytes, k_et_bytes + 2);
                    }
                }
            }
            bp_text_clip_end(ctx->surf, gs, ctx->surf->w, ctx->surf->h);
            continue;
        }
        if (kind == BP_PBIN_DOT_STROKE) {
            const double *v = nums + cmd->arg_off;
            int cnt = (cmd->str_len > 0) ? (int)cmd->str_len : 1;
            if (ctx->path.pt_len == 0 && ctx->stag_n == 0 && ctx->rbatch.len == 0 &&
                ctx->pending_clip == 0) {
                if (!re_stroke_skip && gs->stroke_alpha > 1e-7f &&
                    !gs->smask_dict && gs->stroke_cs != BP_CS_PATTERN) {
                    bp_rast_dot_stroke_many(v, cnt, gs->ctm, gs->line_width, gs->line_cap,
                                            gs->dash_arr, gs->dash_len,
                                            gs->stroke_rgb[0], gs->stroke_rgb[1], gs->stroke_rgb[2], gs->stroke_alpha,
                                            gs->bm, gs->clip_mask, ctx->surf, ctx->num_threads);
                    sbatch_dirty = true;
                    continue;
                }
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            for (int di = 0; di < cnt; di++) {
                bp_path_move(&ctx->path, v[di * 2], v[di * 2 + 1]);
                bp_path_line(&ctx->path, v[di * 2], v[di * 2 + 1]);
                if (gs->stroke_alpha > 1e-7f) {
                    bp_paint_stroke(ctx->doc, ctx->arena, &ctx->fc, ctx->resources, gs,
                                    &ctx->path, ctx->surf, ctx->num_threads, ctx->depth);
                }
                if (ctx->pending_clip != 0) {
                    bp_apply_pending_clip(ctx->surf, gs, &ctx->path, ctx->pending_clip, ctx->surf->w, ctx->surf->h, ctx->num_threads);
                    ctx->pending_clip = 0;
                }
                bp_path_reset(&ctx->path);
            }
            continue;
        }
        if (kind == BP_PBIN_SEG_STROKE) {
            const double *v = nums + cmd->arg_off;
            int cnt = (cmd->str_len > 0) ? (int)cmd->str_len : 1;
            if (ctx->path.pt_len == 0 && ctx->stag_n == 0 && ctx->rbatch.len == 0 &&
                ctx->pending_clip == 0) {
                if (!re_stroke_skip && gs->stroke_alpha > 1e-7f &&
                    !gs->smask_dict && gs->stroke_cs != BP_CS_PATTERN) {
                    if (bp_rast_seg_stroke_many(v, cnt, gs->ctm, gs->line_width, gs->line_cap,
                                                gs->dash_arr, gs->dash_len,
                                                gs->stroke_rgb[0], gs->stroke_rgb[1], gs->stroke_rgb[2], gs->stroke_alpha,
                                                gs->bm, gs->clip_mask, ctx->surf, ctx->num_threads)) {
                        sbatch_dirty = true;
                        continue;
                    }
                }
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            for (int di = 0; di < cnt; di++) {
                bp_path_move(&ctx->path, v[di * 4], v[di * 4 + 1]);
                bp_path_line(&ctx->path, v[di * 4 + 2], v[di * 4 + 3]);
                if (gs->stroke_alpha > 1e-7f) {
                    bp_paint_stroke(ctx->doc, ctx->arena, &ctx->fc, ctx->resources, gs,
                                    &ctx->path, ctx->surf, ctx->num_threads, ctx->depth);
                }
                if (ctx->pending_clip != 0) {
                    bp_apply_pending_clip(ctx->surf, gs, &ctx->path, ctx->pending_clip, ctx->surf->w, ctx->surf->h, ctx->num_threads);
                    ctx->pending_clip = 0;
                }
                bp_path_reset(&ctx->path);
            }
            continue;
        }
        /* Append a folded subpath to the current path, flushing staged
         * subpaths and batched rectangles first to keep path order intact. */
        if (kind == BP_PBIN_POLY_STROKE) {
            const double *v = nums + cmd->arg_off;
            int nv = (int)(cmd->n_args & 0x3fu);
            if (nv >= 2) {
                if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
                rbatch_ctm_ok = false;
                bp_pbin_flush_stag(ctx);
                bp_path_move(&ctx->path, v[0], v[1]);
                for (int k = 1; k < nv; k++) bp_path_line(&ctx->path, v[k * 2], v[k * 2 + 1]);
                if (cmd->n_args & 0x80u) bp_path_close(&ctx->path);
            }
            continue;
        }
        if (kind == BP_PBIN_ELLIPSE_CLIP) {
            const double *v = nums + cmd->arg_off;
            double ecx = v[0], ecy = v[1], erx = v[2], ery = v[3];
            bool eo = (cmd->op_code == BP_OP2('W', '*'));
            if (raw_cn == 0 && ctx->path.pt_len == 0 && rows && ctx->aa &&
                ctx->num_threads > 1 && sh_i >= 64 &&
                fabs(gs->ctm.b) < 1e-9 && fabs(gs->ctm.c) < 1e-9) {
                if (!cbatch) cbatch = (bp_clip_batch_item *)calloc(BP_CLIP_BATCH_CAP, sizeof(*cbatch));
                if (cbatch) {
                    bp_clip_batch_item *it = &cbatch[cbatch_n++];
                    it->raw_cn = 0;
                    it->pre_ellipse = true;
                    it->ell_cx = gs->ctm.a * ecx + gs->ctm.e;
                    it->ell_cy = gs->ctm.d * ecy + gs->ctm.f;
                    it->ell_rx = fabs(gs->ctm.a) * erx;
                    it->ell_ry = fabs(gs->ctm.d) * ery;
                    it->ctm = gs->ctm;
                    it->even_odd = eo;
                    it->have_color = bp_clip_aa_get_color(ctx->aa, it->prev_color_f);
                    memcpy(it->prev_color, color, 4);
                    if (cbatch_n >= BP_CLIP_BATCH_CAP) BP_FLUSH_CBATCH();
                    continue;
                }
            }
            /* Fallback: reconstruct 4-cubic ellipse path */
            BP_MAT_RAW_C();
            BP_FLUSH_CBATCH();
            bp_path_reset(&ctx->path);
            const double k = 0.5522847498307933984;
            double kx = erx * k, ky = ery * k;
            double sc = bp_mat_scale(gs->ctm);
            double flat = (sc > 1e-6) ? (0.25 / sc) : 0.25;
            bp_path_move(&ctx->path, ecx + erx, ecy);
            bp_path_cubic(&ctx->path, ecx + erx, ecy + ky, ecx + kx, ecy + ery, ecx, ecy + ery, flat);
            bp_path_cubic(&ctx->path, ecx - kx, ecy + ery, ecx - erx, ecy + ky, ecx - erx, ecy, flat);
            bp_path_cubic(&ctx->path, ecx - erx, ecy - ky, ecx - kx, ecy - ery, ecx, ecy - ery, flat);
            bp_path_cubic(&ctx->path, ecx + kx, ecy - ery, ecx + erx, ecy - ky, ecx + erx, ecy, flat);
            bp_path_close(&ctx->path);
            ctx->pending_clip = eo ? 2 : 1;
            if (!gs->clip_mask) {
                gs->clip_mask = (uint8_t *)malloc((size_t)sw_i * (size_t)sh_i);
                if (gs->clip_mask) memset(gs->clip_mask, 255, (size_t)sw_i * (size_t)sh_i);
            }
            if (gs->clip_mask) {
                if (rows && ctx->aa) {
                    bool aa_ok = true;
                    if (!bp_clip_aa_shrink_rows(&ctx->path, gs->ctm, eo, ctx->surf, ctx->aa,
                                                gs->clip_mask, rows, color[3] ? color : NULL,
                                                &rows_ay0, &rows_ay1, &aa_ok) || !aa_ok) {
                        bp_clip_aa_destroy(ctx->aa);
                        ctx->aa = NULL;
                    }
                } else if (rows) {
                    if (bp_clip_shrink(&ctx->path, gs->ctm, eo, gs->clip_mask, ctx->surf, rows,
                                       color[3] ? color : NULL, &rows_ay0, &rows_ay1)) {
                        ctx->pending_clip = 0;
                        bp_path_reset(&ctx->path);
                        continue;
                    }
                    bp_finish_clip_run(ctx->surf, gs, rows, color);
                    rows = NULL;
                    bp_rast_clip_path_mt(&ctx->path, gs->ctm, eo, gs->clip_mask, sw_i, sh_i, ctx->num_threads);
                } else {
                    bp_rast_clip_path_mt(&ctx->path, gs->ctm, eo, gs->clip_mask, sw_i, sh_i, ctx->num_threads);
                }
            }
            ctx->pending_clip = 0;
            bp_path_reset(&ctx->path);
            continue;
        }
        if (kind == BP_PBIN_POLY_CLIP) {
            const double *v = nums + cmd->arg_off;
            int nv = (int)cmd->n_args;
            bool eo = (cmd->op_code == BP_OP2('W', '*'));
            BP_MAT_RAW_C();
            BP_FLUSH_CBATCH();
            bp_path_reset(&ctx->path);
            bp_path_move(&ctx->path, v[0], v[1]);
            for (int k = 1; k < nv; k++) bp_path_line(&ctx->path, v[k * 2], v[k * 2 + 1]);
            bp_path_close(&ctx->path);
            ctx->pending_clip = eo ? 2 : 1;
            if (!gs->clip_mask) {
                gs->clip_mask = (uint8_t *)malloc((size_t)sw_i * (size_t)sh_i);
                if (gs->clip_mask) memset(gs->clip_mask, 255, (size_t)sw_i * (size_t)sh_i);
            }
            if (gs->clip_mask) {
                if (rows && ctx->aa) {
                    bool aa_ok = true;
                    if (!bp_clip_aa_shrink_rows(&ctx->path, gs->ctm, eo, ctx->surf, ctx->aa,
                                                gs->clip_mask, rows, color[3] ? color : NULL,
                                                &rows_ay0, &rows_ay1, &aa_ok) || !aa_ok) {
                        bp_clip_aa_destroy(ctx->aa);
                        ctx->aa = NULL;
                    }
                } else if (rows) {
                    if (bp_clip_shrink(&ctx->path, gs->ctm, eo, gs->clip_mask, ctx->surf, rows,
                                       color[3] ? color : NULL, &rows_ay0, &rows_ay1)) {
                        ctx->pending_clip = 0;
                        bp_path_reset(&ctx->path);
                        continue;
                    }
                    bp_finish_clip_run(ctx->surf, gs, rows, color);
                    rows = NULL;
                    bp_rast_clip_path_mt(&ctx->path, gs->ctm, eo, gs->clip_mask, sw_i, sh_i, ctx->num_threads);
                } else {
                    bp_rast_clip_path_mt(&ctx->path, gs->ctm, eo, gs->clip_mask, sw_i, sh_i, ctx->num_threads);
                }
            }
            ctx->pending_clip = 0;
            bp_path_reset(&ctx->path);
            continue;
        }
        if (kind == BP_PBIN_RECT_FILL) {
            const double *v = nums + cmd->arg_off;
            int cnt = (cmd->str_len > 0) ? (int)cmd->str_len : 1;
            if (ctx->path.pt_len == 0 && ctx->stag_n == 0 && ctx->rbatch.len == 0 &&
                ctx->pending_clip == 0 && !gs->smask_dict && gs->fill_cs != BP_CS_PATTERN) {
                if (gs->fill_alpha <= 1e-7f) continue;
                if (ctm_aa && rgba8 && gs->bm == BP_BM_NORMAL && !ctx->surf->rgba &&
                    !ctx->surf->rgba16 && !ctx->surf->premul && ctx->surf->all_opaque) {
                    if (sbatch_dirty && ctx->surf->sbatch) {
                        bp_surface_flush_sbatch(ctx->surf, ctx->surf->sbatch_threads);
                        sbatch_dirty = false;
                    }
                    bp_surface_ensure_bg(ctx->surf);
                    bp_mat cm = gs->ctm;
                    float fa = gs->fill_alpha;
                    float fr255 = gs->fill_rgb[0] * 255.0f;
                    float fg255 = gs->fill_rgb[1] * 255.0f;
                    float fb255 = gs->fill_rgb[2] * 255.0f;
                    uint8_t px_arr[4] = {
                        bp_f32_to_u8(gs->fill_rgb[0]),
                        bp_f32_to_u8(gs->fill_rgb[1]),
                        bp_f32_to_u8(gs->fill_rgb[2]),
                        255u
                    };
                    uint32_t px32;
                    memcpy(&px32, px_arr, 4);
                    uint32_t *rgba32 = (uint32_t *)rgba8;
                    const uint8_t *cmask = gs->clip_mask;
                    bool pushed_large = false;
                    for (int ri = 0; ri < cnt; ri++) {
                        const double *q = v + (size_t)ri * 4u;
                        double dx0 = cm.a * q[0] + cm.e;
                        double dx1 = cm.a * (q[0] + q[2]) + cm.e;
                        double dy0 = cm.d * q[1] + cm.f;
                        double dy1 = cm.d * (q[1] + q[3]) + cm.f;
                        if (dx0 > dx1) { double t = dx0; dx0 = dx1; dx1 = t; }
                        if (dy0 > dy1) { double t = dy0; dy0 = dy1; dy1 = t; }
                        if (dx1 <= 0.0 || dx0 >= sw_d || dy1 <= 0.0 || dy0 >= sh_d) continue;
                        double bw = dx1 - dx0, bh = dy1 - dy0;
                        double area = bw * bh;
                        if (area <= 1e-6) continue;
                        if (bw <= 1.2 && bh <= 1.2 && !pushed_large) {
                            double cx = 0.5 * (dx0 + dx1);
                            double cy = 0.5 * (dy0 + dy1);
                            int ix = (cx >= 0.0) ? (int)cx : (int)floor(cx);
                            int iy = (cy >= 0.0) ? (int)cy : (int)floor(cy);
                            if ((unsigned)ix < (unsigned)sw_i && (unsigned)iy < (unsigned)sh_i) {
                                int idx = iy * sw_i + ix;
                                if (rgba32[idx] == px32) continue;
                                float sa = fa * (float)(area > 1.0 ? 1.0 : area);
                                if (cmask) {
                                    uint8_t mv = cmask[idx];
                                    if (!mv) continue;
                                    if (mv != 255u) sa *= (float)mv * (1.0f / 255.0f);
                                }
                                uint8_t *d = rgba8 + (size_t)idx * 4u;
                                float inv = 1.0f - sa;
                                float cr = fr255 * sa + (float)d[0] * inv + 0.5f;
                                float cg = fg255 * sa + (float)d[1] * inv + 0.5f;
                                float cb = fb255 * sa + (float)d[2] * inv + 0.5f;
                                d[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                                d[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                                d[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                            }
                            continue;
                        }
                        if (!pushed_large) {
                            ctx->rbatch.ctm = gs->ctm;
                            rbatch_ctm_ok = true;
                            pushed_large = true;
                        }
                        bp_rect_batch_push(&ctx->rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                    }
                    if (ctx->rbatch.len > 0) {
                        bp_rect_batch_paint_fill(&ctx->rbatch, gs, ctx->surf, ctx->num_threads);
                        ctx->rbatch.len = 0;
                    }
                    continue;
                }
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            for (int ri = 0; ri < cnt; ri++) {
                const double *q = v + (size_t)ri * 4u;
                bp_path_rect(&ctx->path, q[0], q[1], q[2], q[3]);
                if (gs->fill_alpha > 1e-7f || gs->fill_cs == BP_CS_PATTERN) {
                    bp_paint_fill(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, gs,
                                  &ctx->path, false, ctx->base_ctm, ctx->surf, ctx->num_threads, ctx->depth);
                }
                if (ctx->pending_clip != 0) {
                    bp_apply_pending_clip(ctx->surf, gs, &ctx->path, ctx->pending_clip, ctx->surf->w, ctx->surf->h, ctx->num_threads);
                    ctx->pending_clip = 0;
                }
                bp_path_reset(&ctx->path);
            }
            continue;
        }
        if (kind == BP_PBIN_POLY_FILL) {
            const double *v = nums + cmd->arg_off;
            int nv = cmd->n_args;
            if (ctx->path.pt_len == 0 && ctx->stag_n == 0 && ctx->rbatch.len == 0 &&
                ctx->pending_clip == 0 && !gs->smask_dict && gs->fill_cs != BP_CS_PATTERN) {
                if (gs->fill_alpha <= 1e-7f) continue;
                bp_mat cm = gs->ctm;
                if (nv == 3 && ctm_aa) {
                    double x0 = cm.a * v[0] + cm.e, y0 = cm.d * v[1] + cm.f;
                    double x1 = cm.a * v[2] + cm.e, y1 = cm.d * v[3] + cm.f;
                    double x2 = cm.a * v[4] + cm.e, y2 = cm.d * v[5] + cm.f;
                    double minx = x0 < x1 ? x0 : x1; if (x2 < minx) minx = x2;
                    double maxx = x0 > x1 ? x0 : x1; if (x2 > maxx) maxx = x2;
                    if (maxx <= 0.0 || minx >= sw_d) continue;
                    double miny = y0 < y1 ? y0 : y1; if (y2 < miny) miny = y2;
                    double maxy = y0 > y1 ? y0 : y1; if (y2 > maxy) maxy = y2;
                    if (maxy <= 0.0 || miny >= sh_d) continue;
                    double bw = maxx - minx, bh = maxy - miny;
                    if (bw * bh <= 1e-6) continue;
                    if (bw <= 1.2 && bh <= 1.2) {
                        double area = 0.5 * fabs((x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0));
                        if (area <= 1e-6) continue;
                        double cx = 0.5 * (minx + maxx);
                        double cy = 0.5 * (miny + maxy);
                        int ix = (cx >= 0.0) ? (int)cx : (int)floor(cx);
                        int iy = (cy >= 0.0) ? (int)cy : (int)floor(cy);
                        if ((unsigned)ix < (unsigned)sw_i && (unsigned)iy < (unsigned)sh_i) {
                            int idx = iy * sw_i + ix;
                            if (!gs->clip_mask || gs->clip_mask[idx]) {
                                float cov = (float)(area > 1.0 ? 1.0 : area);
                                float sa = gs->fill_alpha * cov;
                                /* Direct pixel write: settle deferred background first. */
                                bp_surface_ensure_bg(ctx->surf);
                                if (rgba8 && gs->bm == BP_BM_NORMAL && !ctx->surf->sbatch) {
                                    uint8_t *d = rgba8 + (size_t)idx * 4u;
                                    if (sa >= 0.9999f) {
                                        d[0] = bp_f32_to_u8(gs->fill_rgb[0]);
                                        d[1] = bp_f32_to_u8(gs->fill_rgb[1]);
                                        d[2] = bp_f32_to_u8(gs->fill_rgb[2]);
                                        d[3] = 255u;
                                    } else if (d[3] == 255u) {
                                        float inv = 1.0f - sa;
                                        float sa255 = sa * 255.0f;
                                        float cr = gs->fill_rgb[0] * sa255 + (float)d[0] * inv + 0.5f;
                                        float cg = gs->fill_rgb[1] * sa255 + (float)d[1] * inv + 0.5f;
                                        float cb = gs->fill_rgb[2] * sa255 + (float)d[2] * inv + 0.5f;
                                        d[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                                        d[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                                        d[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                                    } else {
                                        bp_composite_pixel(ctx->surf, idx,
                                                           gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2],
                                                           sa, BP_BM_NORMAL);
                                    }
                                } else {
                                    bp_composite_pixel(ctx->surf, idx,
                                                       gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2],
                                                       sa, gs->bm);
                                }
                            }
                        }
                        continue;
                    }
                } else if (ctm_aa) {
                    double uminx = v[0], umaxx = v[0];
                    double uminy = v[1], umaxy = v[1];
                    for (int k = 1; k < nv; k++) {
                        double vx = v[k * 2], vy = v[k * 2 + 1];
                        if (vx < uminx) uminx = vx;
                        else if (vx > umaxx) umaxx = vx;
                        if (vy < uminy) uminy = vy;
                        else if (vy > umaxy) umaxy = vy;
                    }
                    double minx = cm.a * uminx + cm.e, maxx = cm.a * umaxx + cm.e;
                    if (minx > maxx) { double t = minx; minx = maxx; maxx = t; }
                    if (maxx <= 0.0 || minx >= sw_d) continue;
                    double miny = cm.d * uminy + cm.f, maxy = cm.d * umaxy + cm.f;
                    if (miny > maxy) { double t = miny; miny = maxy; maxy = t; }
                    if (maxy <= 0.0 || miny >= sh_d) continue;
                    double bw = maxx - minx, bh = maxy - miny;
                    if (bw * bh <= 1e-6) continue;
                    if (bw <= 1.2 && bh <= 1.2) {
                        /* Shift by (v[0], v[1]) so shoelace avoids catastrophic cancellation
                         * at large user-space coordinates. */
                        double x0 = v[0], y0 = v[1];
                        double area2 = 0.0;
                        double px = v[2] - x0, py = v[3] - y0;
                        for (int k = 2; k < nv; k++) {
                            double qx = v[k * 2] - x0, qy = v[k * 2 + 1] - y0;
                            area2 += px * qy - qx * py;
                            px = qx; py = qy;
                        }
                        double area = 0.5 * fabs(area2) * fabs(cm.a * cm.d);
                        if (area <= 1e-6) continue;
                        double cx = 0.5 * (minx + maxx);
                        double cy = 0.5 * (miny + maxy);
                        int ix = (cx >= 0.0) ? (int)cx : (int)floor(cx);
                        int iy = (cy >= 0.0) ? (int)cy : (int)floor(cy);
                        if ((unsigned)ix < (unsigned)sw_i && (unsigned)iy < (unsigned)sh_i) {
                            int idx = iy * sw_i + ix;
                            if (!gs->clip_mask || gs->clip_mask[idx]) {
                                float cov = (float)(area > 1.0 ? 1.0 : area);
                                float sa = gs->fill_alpha * cov;
                                if (sbatch_dirty && ctx->surf->sbatch) {
                                    bp_surface_flush_sbatch(ctx->surf, ctx->surf->sbatch_threads);
                                    sbatch_dirty = false;
                                }
                                if (ctx->surf->pending_bg) bp_surface_ensure_bg(ctx->surf);
                                if (rgba8 && gs->bm == BP_BM_NORMAL && rgba8[(size_t)idx * 4u + 3u] == 255u && sa < 0.9999f) {
                                    uint8_t *d = rgba8 + (size_t)idx * 4u;
                                    float inv = 1.0f - sa;
                                    float sa255 = sa * 255.0f;
                                    float cr = gs->fill_rgb[0] * sa255 + (float)d[0] * inv + 0.5f;
                                    float cg = gs->fill_rgb[1] * sa255 + (float)d[1] * inv + 0.5f;
                                    float cb = gs->fill_rgb[2] * sa255 + (float)d[2] * inv + 0.5f;
                                    d[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                                    d[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                                    d[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                                } else {
                                    bp_composite_pixel(ctx->surf, idx,
                                                       gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2],
                                                       sa, gs->bm);
                                }
                            }
                        }
                        continue;
                    }
                } else {
                    double dx[32], dy[32];
                    double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
                    for (int k = 0; k < nv; k++) {
                        double px = cm.a * v[k * 2] + cm.c * v[k * 2 + 1] + cm.e;
                        double py = cm.b * v[k * 2] + cm.d * v[k * 2 + 1] + cm.f;
                        dx[k] = px; dy[k] = py;
                        if (px < minx) minx = px;
                        if (px > maxx) maxx = px;
                        if (py < miny) miny = py;
                        if (py > maxy) maxy = py;
                    }
                    if (maxx <= 0.0 || minx >= sw_d || maxy <= 0.0 || miny >= sh_d) continue;
                    double bw = maxx - minx, bh = maxy - miny;
                    if (bw * bh <= 1e-6) continue;
                    if (bw <= 1.2 && bh <= 1.2) {
                        double area2 = 0.0;
                        for (int k = 0; k < nv - 1; k++) {
                            area2 += dx[k] * dy[k + 1] - dx[k + 1] * dy[k];
                        }
                        area2 += dx[nv - 1] * dy[0] - dx[0] * dy[nv - 1];
                        double area = 0.5 * fabs(area2);
                        if (area <= 1e-6) continue;
                        double cx = 0.5 * (minx + maxx);
                        double cy = 0.5 * (miny + maxy);
                        int ix = (cx >= 0.0) ? (int)cx : (int)floor(cx);
                        int iy = (cy >= 0.0) ? (int)cy : (int)floor(cy);
                        if ((unsigned)ix < (unsigned)sw_i && (unsigned)iy < (unsigned)sh_i) {
                            int idx = iy * sw_i + ix;
                            if (!gs->clip_mask || gs->clip_mask[idx]) {
                                float cov = (float)(area > 1.0 ? 1.0 : area);
                                float sa = gs->fill_alpha * cov;
                                /* Direct pixel write: settle deferred background first. */
                                if (sbatch_dirty && ctx->surf->sbatch) {
                                    bp_surface_flush_sbatch(ctx->surf, ctx->surf->sbatch_threads);
                                    sbatch_dirty = false;
                                }
                                if (ctx->surf->pending_bg) bp_surface_ensure_bg(ctx->surf);
                                if (rgba8 && gs->bm == BP_BM_NORMAL && rgba8[(size_t)idx * 4u + 3u] == 255u && sa < 0.9999f) {
                                    uint8_t *d = rgba8 + (size_t)idx * 4u;
                                    float inv = 1.0f - sa;
                                    float sa255 = sa * 255.0f;
                                    float cr = gs->fill_rgb[0] * sa255 + (float)d[0] * inv + 0.5f;
                                    float cg = gs->fill_rgb[1] * sa255 + (float)d[1] * inv + 0.5f;
                                    float cb = gs->fill_rgb[2] * sa255 + (float)d[2] * inv + 0.5f;
                                    d[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                                    d[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                                    d[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                                } else {
                                    bp_composite_pixel(ctx->surf, idx,
                                                       gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2],
                                                       sa, gs->bm);
                                }
                            }
                        }
                        continue;
                    }
                }
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            bp_path_move(&ctx->path, v[0], v[1]);
            for (int k = 1; k < nv; k++) bp_path_line(&ctx->path, v[k * 2], v[k * 2 + 1]);
            bp_path_close(&ctx->path);
            if (gs->fill_alpha > 1e-7f || gs->fill_cs == BP_CS_PATTERN) {
                bp_paint_fill(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, gs,
                              &ctx->path, false, ctx->base_ctm, ctx->surf, ctx->num_threads, ctx->depth);
            }
            if (ctx->pending_clip != 0) {
                bp_apply_pending_clip(ctx->surf, gs, &ctx->path, ctx->pending_clip, ctx->surf->w, ctx->surf->h, ctx->num_threads);
                ctx->pending_clip = 0;
            }
            bp_path_reset(&ctx->path);
            continue;
        }
        if (kind == BP_PBIN_RAW_SEQ) {
            bp_pbin_exec_raw_slice(ctx, raw + cmd->str_off, cmd->str_len);
            sbatch_dirty = (ctx->surf->sbatch != NULL);
            BP_PBIN_REFRESH_GS();
            continue;
        }
        if (kind == BP_DLIST_KIND_TJ) {
            /* Display-list TJ array: strings and numeric adjustments in order. */
            if (cmd->op_code == BP_OP2('T', 'J') && s->tjs) {
                const bp_dlist_tj_elem *el = s->tjs + cmd->arg_off;
                uint32_t cnt = cmd->str_len;
                bool next_et = (ci + 1 < n_cmds && cmds[ci + 1].op_code == BP_OP2('E', 'T'));
                if (next_et && bp_text_skip_tiny(gs)) continue;
                for (uint32_t k = 0; k < cnt; k++) {
                    if (el[k].str_len_flag & BP_DLIST_TJ_STR_BIT) {
                        uint32_t sl = el[k].str_len_flag & ~BP_DLIST_TJ_STR_BIT;
                        bool pass_et = next_et && (k + 1 == cnt);
                        bp_draw_text_bytes(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, ctx->base_ctm, ctx->num_threads,
                                           ctx->depth, gs, raw + el[k].str_off, sl, ctx->surf,
                                           pass_et ? k_et_bytes : NULL, pass_et ? (k_et_bytes + 2) : NULL);
                    } else {
                        bp_tj_adjust(gs, el[k].num);
                    }
                }
            }
            continue;
        }
        const double *a = nums + cmd->arg_off;
        int na = cmd->n_args;
        if (kind == BP_DLIST_KIND_DASH) {
            /* Display-list dash array: numeric args are the dash values then the phase. */
            if (cmd->op_code == BP_OP1('d') && na >= 1) {
                int nd = na - 1;
                if (nd > 16) nd = 16;
                gs->dash_len = nd;
                for (int k = 0; k < nd; k++) gs->dash_arr[k] = a[k];
                gs->dash_phase = a[na - 1];
            }
            continue;
        }

        if (raw_cn > 0 && !(kind == BP_PBIN_NUMS &&
            (cmd->op_code == BP_OP1('c') || cmd->op_code == BP_OP1('W') ||
             cmd->op_code == BP_OP2('W', '*')))) {
            BP_MAT_RAW_C();
        }
        switch (cmd->op_code) {
        case BP_OP1('c'):
            if (na >= 6 && rows && ctx->aa && ctx->num_threads > 1 && sh_i >= 64 &&
                ctx->rbatch.len == 0 && ctx->path.pt_len == 0) {
                double sc = bp_mat_scale(gs->ctm);
                double flat = (sc > 1e-6) ? (0.25 / sc) : 0.25;
                if (flat < 1e-6) flat = 1e-6;
                if (flat > 100.0) flat = 100.0;
                if (raw_cn == 0 && ctx->stag_n == 1) {
                    raw_mx = ctx->stag_x[0];
                    raw_my = ctx->stag_y[0];
                    ctx->stag_n = 0;
                    ctx->stag_closed = false;
                    raw_flat = flat;
                    memcpy(raw_c[0], a + (na - 6), 6u * sizeof(double));
                    raw_cn = 1;
                    break;
                } else if (raw_cn > 0 && raw_cn < 32 && flat == raw_flat) {
                    memcpy(raw_c[raw_cn++], a + (na - 6), 6u * sizeof(double));
                    break;
                }
            }
            BP_MAT_RAW_C();
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            if (na >= 6) {
                double sc = bp_mat_scale(gs->ctm);
                double flat = (sc > 1e-6) ? (0.25 / sc) : 0.25;
                if (flat < 1e-6) flat = 1e-6;
                if (flat > 100.0) flat = 100.0;
                bp_path_cubic(&ctx->path, a[na - 6], a[na - 5], a[na - 4], a[na - 3], a[na - 2], a[na - 1], flat);
            }
            break;
        case BP_OP1('m'):
            if (na >= 2) {
                double x = a[na - 2], y = a[na - 1];
                if (ctx->path.pt_len == 0 && ctx->stag_n == 0 &&
                    (ctx->rbatch.len == 0 ||
                     (fabs(gs->ctm.b) < 1e-12 && fabs(gs->ctm.c) < 1e-12 &&
                      memcmp(&ctx->rbatch.ctm, &gs->ctm, sizeof(bp_mat)) == 0))) {
                    ctx->stag_x[0] = x;
                    ctx->stag_y[0] = y;
                    ctx->stag_n = 1;
                    ctx->stag_closed = false;
                    break;
                }
                if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
                bp_pbin_flush_stag(ctx);
                bp_path_move(&ctx->path, x, y);
            }
            break;
        case BP_OP1('l'):
            if (na >= 2) {
                double x = a[na - 2], y = a[na - 1];
                if (ctx->stag_n > 0 && ctx->stag_n < 16 && !ctx->stag_closed && ctx->path.pt_len == 0) {
                    ctx->stag_x[ctx->stag_n] = x;
                    ctx->stag_y[ctx->stag_n] = y;
                    ctx->stag_n++;
                    break;
                }
                if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
                bp_pbin_flush_stag(ctx);
                bp_path_line(&ctx->path, x, y);
            }
            break;
        case BP_OP2('r', 'e'):
            if (na >= 4) {
                double x = a[na - 4], y = a[na - 3], w = a[na - 2], h = a[na - 1];
                if (ctx->stag_n == 0 && ctm_aa) {
                    double dx0 = gs->ctm.a * x + gs->ctm.e;
                    double dx1 = gs->ctm.a * (x + w) + gs->ctm.e;
                    double dy0 = gs->ctm.d * y + gs->ctm.f;
                    double dy1 = gs->ctm.d * (y + h) + gs->ctm.f;
                    if (dx0 > dx1) { double t = dx0; dx0 = dx1; dx1 = t; }
                    if (dy0 > dy1) { double t = dy0; dy0 = dy1; dy1 = t; }
                    if (dx1 < -re_pad || dx0 > sw_d + re_pad ||
                        dy1 < -re_pad || dy0 > sh_d + re_pad) {
                        break;
                    }
                    if (ctx->path.pt_len == 0) {
                        if (rbatch_ctm_ok) {
                            bp_rect_batch_push(&ctx->rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                            break;
                        } else if (ctx->rbatch.len == 0) {
                            ctx->rbatch.ctm = gs->ctm;
                            rbatch_ctm_ok = true;
                            bp_rect_batch_push(&ctx->rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                            break;
                        }
                    }
                } else if (ctx->stag_n == 0) {
                    /* Off-screen cull for rotated/sheared closed re subpaths */
                    double xm = x + 0.5 * w, ym = y + 0.5 * h;
                    double cx = gs->ctm.a * xm + gs->ctm.c * ym + gs->ctm.e;
                    double cy = gs->ctm.b * xm + gs->ctm.d * ym + gs->ctm.f;
                    double hx = 0.5 * (fabs(gs->ctm.a * w) + fabs(gs->ctm.c * h));
                    double hy = 0.5 * (fabs(gs->ctm.b * w) + fabs(gs->ctm.d * h));
                    if (cx + hx < -re_pad || cx - hx > sw_d + re_pad ||
                        cy + hy < -re_pad || cy - hy > sh_d + re_pad) {
                        break;
                    }
                }
                if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
                rbatch_ctm_ok = false;
                bp_pbin_flush_stag(ctx);
                bp_path_rect(&ctx->path, x, y, w, h);
            }
            break;
        case BP_OP1('h'):
            if (ctx->stag_n >= 4 && ctx->stag_n <= 8 && !ctx->stag_closed && ctx->path.pt_len == 0 &&
                fabs(gs->ctm.b) < 1e-12 && fabs(gs->ctm.c) < 1e-12) {
                double ux0, uy0, ux1, uy1;
                if (bp_stag_is_aa_rect(ctx->stag_x, ctx->stag_y, ctx->stag_n, &ux0, &uy0, &ux1, &uy1)) {
                    double dx0 = gs->ctm.a * ux0 + gs->ctm.e;
                    double dx1 = gs->ctm.a * ux1 + gs->ctm.e;
                    double dy0 = gs->ctm.d * uy0 + gs->ctm.f;
                    double dy1 = gs->ctm.d * uy1 + gs->ctm.f;
                    if (dx0 > dx1) { double t = dx0; dx0 = dx1; dx1 = t; }
                    if (dy0 > dy1) { double t = dy0; dy0 = dy1; dy1 = t; }
                    ctx->stag_n = 0;
                    ctx->stag_closed = false;
                    double pad = gs->line_width * bp_mat_scale(gs->ctm) * 2.0 + 4.0;
                    if (pad < 8.0) pad = 8.0;
                    if (dx1 < -pad || dx0 > (double)ctx->surf->w + pad ||
                        dy1 < -pad || dy0 > (double)ctx->surf->h + pad) {
                        break;
                    }
                    if (ctx->rbatch.len == 0) ctx->rbatch.ctm = gs->ctm;
                    if (memcmp(&ctx->rbatch.ctm, &gs->ctm, sizeof(bp_mat)) == 0) {
                        bp_rect_batch_push(&ctx->rbatch, (float)dx0, (float)dy0, (float)dx1, (float)dy1);
                        break;
                    }
                    bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
                    bp_path_rect(&ctx->path, ux0, uy0, ux1 - ux0, uy1 - uy0);
                    break;
                }
            }
            if (ctx->stag_n >= 3 && !ctx->stag_closed && ctx->path.pt_len == 0 && ctx->rbatch.len == 0) {
                ctx->stag_closed = true;
                break;
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            bp_path_close(&ctx->path);
            break;
        case BP_OP1('f'):
        case BP_OP1('F'):
            if (ctx->stag_n == 0 && ctx->rbatch.len > 0 && ctx->path.pt_len == 0 && ctx->pending_clip == 0 &&
                (gs->fill_alpha <= 1e-7f || bp_rect_batch_paint_fill(&ctx->rbatch, gs, ctx->surf, ctx->num_threads))) {
                ctx->rbatch.len = 0;
                break;
            }
            if (ctx->stag_n >= 3 && ctx->path.pt_len == 0 && ctx->rbatch.len == 0 && ctx->pending_clip == 0 &&
                !gs->smask_dict && gs->fill_cs != BP_CS_PATTERN) {
                if (gs->fill_alpha <= 1e-7f) {
                    ctx->stag_n = 0;
                    ctx->stag_closed = false;
                    break;
                }
                double dx[16], dy[16];
                double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
                bp_mat cm = gs->ctm;
                for (int k = 0; k < ctx->stag_n; k++) {
                    double px = cm.a * ctx->stag_x[k] + cm.c * ctx->stag_y[k] + cm.e;
                    double py = cm.b * ctx->stag_x[k] + cm.d * ctx->stag_y[k] + cm.f;
                    dx[k] = px; dy[k] = py;
                    if (px < minx) minx = px;
                    if (px > maxx) maxx = px;
                    if (py < miny) miny = py;
                    if (py > maxy) maxy = py;
                }
                if (maxx <= 0.0 || minx >= (double)ctx->surf->w || maxy <= 0.0 || miny >= (double)ctx->surf->h) {
                    ctx->stag_n = 0;
                    ctx->stag_closed = false;
                    break;
                }
                if (maxx - minx <= 1.2 && maxy - miny <= 1.2) {
                    double area2 = 0.0;
                    for (int k = 0; k < ctx->stag_n; k++) {
                        int j = (k + 1 == ctx->stag_n) ? 0 : (k + 1);
                        area2 += dx[k] * dy[j] - dx[j] * dy[k];
                    }
                    double area = 0.5 * fabs(area2);
                    int ix = (int)floor(0.5 * (minx + maxx));
                    int iy = (int)floor(0.5 * (miny + maxy));
                    if (ix >= 0 && ix < ctx->surf->w && iy >= 0 && iy < ctx->surf->h) {
                        int idx = iy * ctx->surf->w + ix;
                        if (!gs->clip_mask || gs->clip_mask[idx]) {
                            float cov = (float)(area > 1.0 ? 1.0 : area);
                            if (cov > 1e-6f) {
                                /* Direct pixel write: settle deferred background first. */
                                bp_surface_ensure_bg(ctx->surf);
                                bp_composite_pixel(ctx->surf, idx,
                                                   gs->fill_rgb[0], gs->fill_rgb[1], gs->fill_rgb[2],
                                                   gs->fill_alpha * cov, gs->bm);
                            }
                        }
                    }
                    ctx->stag_n = 0;
                    ctx->stag_closed = false;
                    break;
                }
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            if (ctx->path.pt_len > 0) {
                if (gs->fill_alpha > 1e-7f || gs->fill_cs == BP_CS_PATTERN) {
                    bp_paint_fill(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, gs,
                                  &ctx->path, false, ctx->base_ctm, ctx->surf, ctx->num_threads, ctx->depth);
                }
                if (ctx->pending_clip != 0) {
                    bp_apply_pending_clip(ctx->surf, gs, &ctx->path, ctx->pending_clip, ctx->surf->w, ctx->surf->h, ctx->num_threads);
                    ctx->pending_clip = 0;
                }
                bp_path_reset(&ctx->path);
            } else {
                ctx->pending_clip = 0;
            }
            break;
        case BP_OP1('S'):
            /* Staged zero-length single segment with an otherwise empty path:
             * a degenerate subpath (ISO 32000-1 8.5.3.2), painted by its cap
             * alone. Skip path materialisation and the generic stroke path. */
            if (ctx->stag_n == 2 && !ctx->stag_closed && ctx->path.pt_len == 0 && ctx->rbatch.len == 0 &&
                ctx->pending_clip == 0 && ctx->stag_x[0] == ctx->stag_x[1] && ctx->stag_y[0] == ctx->stag_y[1]) {
                if (re_stroke_skip || gs->stroke_alpha <= 1e-7f) {
                    ctx->stag_n = 0;
                    break;
                }
                if (!gs->smask_dict && gs->stroke_cs != BP_CS_PATTERN) {
                    bp_rast_dot_stroke(ctx->stag_x[0], ctx->stag_y[0], gs->ctm, gs->line_width, gs->line_cap,
                                       gs->dash_arr, gs->dash_len,
                                       gs->stroke_rgb[0], gs->stroke_rgb[1], gs->stroke_rgb[2], gs->stroke_alpha,
                                       gs->bm, gs->clip_mask, ctx->surf, ctx->num_threads);
                    ctx->stag_n = 0;
                    break;
                }
            }
            if (ctx->stag_n == 0 && ctx->rbatch.len > 0 && ctx->path.pt_len == 0 && ctx->pending_clip == 0 &&
                (re_stroke_skip || gs->stroke_alpha <= 1e-7f || bp_rect_batch_paint_stroke(&ctx->rbatch, gs, ctx->surf, ctx->num_threads))) {
                ctx->rbatch.len = 0;
                break;
            }
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            if (ctx->path.pt_len > 0) {
                if (gs->stroke_alpha > 1e-7f) {
                    bp_paint_stroke(ctx->doc, ctx->arena, &ctx->fc, ctx->resources, gs,
                                    &ctx->path, ctx->surf, ctx->num_threads, ctx->depth);
                }
                if (ctx->pending_clip != 0) {
                    bp_apply_pending_clip(ctx->surf, gs, &ctx->path, ctx->pending_clip, ctx->surf->w, ctx->surf->h, ctx->num_threads);
                    ctx->pending_clip = 0;
                }
                bp_path_reset(&ctx->path);
            } else {
                ctx->pending_clip = 0;
            }
            break;
        case BP_OP1('q'):
            if (ctx->gs_top + 1 < BP_MAX_GSTATE) {
                ctx->gs_stack[ctx->gs_top + 1] = *gs;
                ctx->gs_stack[ctx->gs_top + 1].clip_owned = false;
                ctx->gs_stack[ctx->gs_top + 1].text_clip_owned = false;
                ctx->gs_top++;
                gs = &ctx->gs_stack[ctx->gs_top];
            }
            break;
        case BP_OP1('Q'):
            if (ctx->gs_top > 0) {
                if (gs->clip_owned && gs->clip_mask) {
                    if (ctx->surf->sbatch) bp_surface_flush_sbatch(ctx->surf, ctx->num_threads);
                    free(gs->clip_mask);
                }
                bp_text_clip_reset(gs);
                ctx->gs_top--;
                BP_PBIN_REFRESH_GS();
            }
            break;
        case BP_OP2('c', 'm'):
            if (na >= 6) {
                bp_mat m = {a[na - 6], a[na - 5], a[na - 4], a[na - 3], a[na - 2], a[na - 1]};
                gs->ctm = bp_mat_mul(m, gs->ctm);
                BP_PBIN_REFRESH_GS();
            }
            break;
        case BP_OP1('w'):
            if (na >= 1) {
                gs->line_width = a[na - 1] >= 0.0 ? a[na - 1] : 0.0;
                BP_PBIN_REFRESH_GS();
            }
            break;
        case BP_OP1('g'):
            if (na >= 1) {
                float gv = bp_clampf((float)a[na - 1], 0.0f, 1.0f);
                gs->fill_cs = BP_CS_GRAY; gs->fill_cs_obj = NULL;
                gs->fill_rgb[0] = gs->fill_rgb[1] = gs->fill_rgb[2] = gv;
            }
            break;
        case BP_OP1('G'):
            if (na >= 1) {
                float gv = bp_clampf((float)a[na - 1], 0.0f, 1.0f);
                gs->stroke_cs = BP_CS_GRAY; gs->stroke_cs_obj = NULL;
                gs->stroke_rgb[0] = gs->stroke_rgb[1] = gs->stroke_rgb[2] = gv;
            }
            break;
        case BP_OP2('r', 'g'):
            if (na >= 3) {
                gs->fill_cs = BP_CS_RGB; gs->fill_cs_obj = NULL;
                gs->fill_rgb[0] = bp_clampf((float)a[na - 3], 0.0f, 1.0f);
                gs->fill_rgb[1] = bp_clampf((float)a[na - 2], 0.0f, 1.0f);
                gs->fill_rgb[2] = bp_clampf((float)a[na - 1], 0.0f, 1.0f);
            }
            break;
        case BP_OP2('R', 'G'):
            if (na >= 3) {
                gs->stroke_cs = BP_CS_RGB; gs->stroke_cs_obj = NULL;
                gs->stroke_rgb[0] = bp_clampf((float)a[na - 3], 0.0f, 1.0f);
                gs->stroke_rgb[1] = bp_clampf((float)a[na - 2], 0.0f, 1.0f);
                gs->stroke_rgb[2] = bp_clampf((float)a[na - 1], 0.0f, 1.0f);
            }
            break;
        case BP_OP2('c', 's'):
            if (cmd->kind == BP_PBIN_NAME) {
                const uint8_t *cn = raw + cmd->str_off;
                size_t cl = cmd->str_len;
                if (cl == 9 && memcmp(cn, "DeviceRGB", 9) == 0) {
                    gs->fill_cs = BP_CS_RGB; gs->fill_cs_obj = NULL;
                } else if (cl == 10 && memcmp(cn, "DeviceGray", 10) == 0) {
                    gs->fill_cs = BP_CS_GRAY; gs->fill_cs_obj = NULL;
                } else if (cl == 10 && memcmp(cn, "DeviceCMYK", 10) == 0) {
                    gs->fill_cs = BP_CS_CMYK; gs->fill_cs_obj = NULL;
                } else if (cl == 7 && memcmp(cn, "Pattern", 7) == 0) {
                    gs->fill_cs = BP_CS_PATTERN; gs->fill_cs_obj = NULL;
                } else {
                    char tmpn[64];
                    size_t cp = cl < 63 ? cl : 63;
                    memcpy(tmpn, cn, cp); tmpn[cp] = '\0';
                    bp_val *cs_val = bp_res_lookup(&ctx->rc, ctx->doc, ctx->arena, ctx->resources, "ColorSpace", tmpn);
                    gs->fill_cs = bp_classify_cs(ctx->doc, ctx->arena, cs_val, &gs->fill_cs_obj);
                }
                bp_set_cs_initial_color(ctx->doc, ctx->arena, &ctx->fc, gs->fill_cs, gs->fill_cs_obj, gs->fill_rgb);
            }
            break;
        case BP_OP2('C', 'S'):
            if (cmd->kind == BP_PBIN_NAME) {
                const uint8_t *cn = raw + cmd->str_off;
                size_t cl = cmd->str_len;
                if (cl == 9 && memcmp(cn, "DeviceRGB", 9) == 0) {
                    gs->stroke_cs = BP_CS_RGB; gs->stroke_cs_obj = NULL;
                } else if (cl == 10 && memcmp(cn, "DeviceGray", 10) == 0) {
                    gs->stroke_cs = BP_CS_GRAY; gs->stroke_cs_obj = NULL;
                } else if (cl == 10 && memcmp(cn, "DeviceCMYK", 10) == 0) {
                    gs->stroke_cs = BP_CS_CMYK; gs->stroke_cs_obj = NULL;
                } else if (cl == 7 && memcmp(cn, "Pattern", 7) == 0) {
                    gs->stroke_cs = BP_CS_PATTERN; gs->stroke_cs_obj = NULL;
                } else {
                    char tmpn[64];
                    size_t cp = cl < 63 ? cl : 63;
                    memcpy(tmpn, cn, cp); tmpn[cp] = '\0';
                    bp_val *cs_val = bp_res_lookup(&ctx->rc, ctx->doc, ctx->arena, ctx->resources, "ColorSpace", tmpn);
                    gs->stroke_cs = bp_classify_cs(ctx->doc, ctx->arena, cs_val, &gs->stroke_cs_obj);
                }
                bp_set_cs_initial_color(ctx->doc, ctx->arena, &ctx->fc, gs->stroke_cs, gs->stroke_cs_obj, gs->stroke_rgb);
            }
            break;
        case BP_OP2('s', 'c'):
        case BP_OP3('s', 'c', 'n'):
            if (cmd->kind == BP_PBIN_NAME) {
                size_t cp = cmd->str_len < sizeof(gs->fill_pat_name) - 1 ? cmd->str_len : sizeof(gs->fill_pat_name) - 1;
                memcpy(gs->fill_pat_name, raw + cmd->str_off, cp);
                gs->fill_pat_name[cp] = '\0';
            } else if (gs->fill_cs == BP_CS_RGB && na >= 3) {
                gs->fill_rgb[0] = bp_clampf((float)a[na - 3], 0.0f, 1.0f);
                gs->fill_rgb[1] = bp_clampf((float)a[na - 2], 0.0f, 1.0f);
                gs->fill_rgb[2] = bp_clampf((float)a[na - 1], 0.0f, 1.0f);
            } else if (gs->fill_cs == BP_CS_GRAY && na >= 1) {
                float gv = bp_clampf((float)a[na - 1], 0.0f, 1.0f);
                gs->fill_rgb[0] = gs->fill_rgb[1] = gs->fill_rgb[2] = gv;
            } else {
                bp_eval_color(ctx->doc, ctx->arena, &ctx->fc, gs->fill_cs, gs->fill_cs_obj, a, na, gs->fill_rgb);
            }
            break;
        case BP_OP2('S', 'C'):
        case BP_OP3('S', 'C', 'N'):
            if (cmd->kind == BP_PBIN_NAME) {
                size_t cp = cmd->str_len < sizeof(gs->stroke_pat_name) - 1 ? cmd->str_len : sizeof(gs->stroke_pat_name) - 1;
                memcpy(gs->stroke_pat_name, raw + cmd->str_off, cp);
                gs->stroke_pat_name[cp] = '\0';
            } else if (gs->stroke_cs == BP_CS_RGB && na >= 3) {
                gs->stroke_rgb[0] = bp_clampf((float)a[na - 3], 0.0f, 1.0f);
                gs->stroke_rgb[1] = bp_clampf((float)a[na - 2], 0.0f, 1.0f);
                gs->stroke_rgb[2] = bp_clampf((float)a[na - 1], 0.0f, 1.0f);
            } else if (gs->stroke_cs == BP_CS_GRAY && na >= 1) {
                float gv = bp_clampf((float)a[na - 1], 0.0f, 1.0f);
                gs->stroke_rgb[0] = gs->stroke_rgb[1] = gs->stroke_rgb[2] = gv;
            } else {
                bp_eval_color(ctx->doc, ctx->arena, &ctx->fc, gs->stroke_cs, gs->stroke_cs_obj, a, na, gs->stroke_rgb);
            }
            break;
        case BP_OP2('B', 'T'):
            bp_text_clip_reset(gs); /* a new text object starts a new text clip path */
            gs->tm = bp_mat_identity();
            gs->tlm = bp_mat_identity();
            break;
        case BP_OP2('E', 'T'):
            bp_text_clip_end(ctx->surf, gs, ctx->surf->w, ctx->surf->h);
            break;
        case BP_OP2('T', 'd'):
            if (na >= 2) {
                bp_mat t = {1.0, 0.0, 0.0, 1.0, a[na - 2], a[na - 1]};
                gs->tlm = bp_mat_mul(t, gs->tlm);
                gs->tm = gs->tlm;
            }
            break;
        case BP_OP2('T', 'f'):
            if (cmd->kind == BP_PBIN_NAME && na >= 1) {
                gs->font_size = a[na - 1];
                bp_select_font(ctx->doc, ctx->arena, &ctx->rc, ctx->resources, gs,
                               raw + cmd->str_off, cmd->str_len);
            }
            break;
        case BP_OP2('T', 'm'):
            if (na >= 6) {
                bp_mat t = {a[na - 6], a[na - 5], a[na - 4], a[na - 3], a[na - 2], a[na - 1]};
                gs->tm = t;
                gs->tlm = t;
            }
            break;
        case BP_OP1('\''):
            /* ' : T* then show string */
            if (cmd->kind == BP_PBIN_STR) {
                bp_mat t_nl = {1.0, 0.0, 0.0, 1.0, 0.0, -gs->leading};
                gs->tlm = bp_mat_mul(t_nl, gs->tlm);
                gs->tm = gs->tlm;
                bp_draw_text_bytes(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, ctx->base_ctm, ctx->num_threads,
                                   ctx->depth, gs, raw + cmd->str_off, cmd->str_len, ctx->surf, NULL, NULL);
            }
            break;
        case BP_OP1('"'):
            /* " : set word and character spacing, T* then show string */
            if (cmd->kind == BP_PBIN_STR && na >= 2) {
                gs->word_space = a[na - 2];
                gs->char_space = a[na - 1];
                bp_mat t_nl = {1.0, 0.0, 0.0, 1.0, 0.0, -gs->leading};
                gs->tlm = bp_mat_mul(t_nl, gs->tlm);
                gs->tm = gs->tlm;
                bp_draw_text_bytes(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, ctx->base_ctm, ctx->num_threads,
                                   ctx->depth, gs, raw + cmd->str_off, cmd->str_len, ctx->surf, NULL, NULL);
            }
            break;
        case BP_OP2('T', 'j'):
        case BP_OP2('T', 'J'):
            if (cmd->kind == BP_PBIN_STR || cmd->kind == BP_PBIN_STR_ARR) {
                bool next_et = (ci + 1 < n_cmds && cmds[ci + 1].op_code == BP_OP2('E', 'T'));
                if (next_et && bp_text_skip_tiny(gs)) break;
                bp_draw_text_bytes(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources, ctx->base_ctm, ctx->num_threads,
                                   ctx->depth, gs, raw + cmd->str_off, cmd->str_len, ctx->surf,
                                   next_et ? k_et_bytes : NULL, next_et ? (k_et_bytes + 2) : NULL);
            }
            break;
        default: {
            if (ctx->rbatch.len > 0) bp_rect_batch_flush_to_path(&ctx->rbatch, &ctx->path);
            bp_pbin_flush_stag(ctx);
            bp_op_val cops[20];
            int cn = 0;
            if (cmd->kind == BP_PBIN_NAME) {
                size_t off = ctx->tb.str_len;
                if (off + cmd->str_len + 1 <= ctx->tb.str_cap) {
                    memcpy(ctx->tb.str_buf + off, raw + cmd->str_off, cmd->str_len);
                    ctx->tb.str_buf[off + cmd->str_len] = '\0';
                    ctx->tb.str_len += cmd->str_len + 1;
                    cops[cn].kind = TOK_NAME;
                    cops[cn].u.str.off = off;
                    cops[cn].u.str.len = cmd->str_len;
                    cn++;
                }
            } else if (cmd->kind == BP_PBIN_STR) {
                size_t off = ctx->tb.str_len;
                if (off + cmd->str_len <= ctx->tb.str_cap) {
                    if (cmd->str_len > 0) memcpy(ctx->tb.str_buf + off, raw + cmd->str_off, cmd->str_len);
                    ctx->tb.str_len += cmd->str_len;
                    cops[cn].kind = TOK_STR;
                    cops[cn].u.str.off = off;
                    cops[cn].u.str.len = cmd->str_len;
                    cn++;
                }
            }
            for (int k = 0; k < na && cn < 20; k++) {
                cops[cn].kind = TOK_NUM;
                cops[cn].u.num = a[k];
                cn++;
            }
            bp_exec_cold_op(ctx->doc, ctx->arena, &ctx->rc, &ctx->fc, ctx->resources,
                            ctx->base_ctm, ctx->surf, ctx->num_threads, ctx->depth,
                            ctx->gs_stack, &ctx->gs_top, &ctx->path, &ctx->pending_clip,
                            cops, cn, &ctx->tb, cmd->op_code, NULL, NULL);
            if (ctx->tb.str_len || ctx->tb.arr_len) bp_tok_buf_reset(&ctx->tb);
            BP_PBIN_REFRESH_GS();
            break;
        }
        }
    }
    BP_MAT_RAW_C();
    BP_FLUSH_CBATCH();
    if (cbatch) ctx->cbatch_pool = cbatch;
    if (rows) {
        if (ctx->aa) free(rows);
        else bp_finish_clip_run(ctx->surf, gs, rows, color);
    }
#undef BP_MAT_RAW_C
#undef BP_FLUSH_CBATCH
#undef BP_PBIN_REFRESH_GS
}

static int bp_pbin_replay_one_slot(bp_pbin_ctx *ctx, bp_pbin_slot *s) {
    if (!s->active) return 0;
    s->active = false;

    if (s->ok) {
        /* Combine previous tail + this chunk's head_off into seam_buf */
        if (s->head_off > 0) {
            if (!bp_pbin_seam_reserve(ctx, ctx->seam_len + s->head_off)) return -1;
            memcpy(ctx->seam_buf + ctx->seam_len, s->raw, s->head_off);
            ctx->seam_len += s->head_off;
        }
        bool seam_clean = false;
        bp_pbin_scan_seam(ctx->seam_buf, ctx->seam_len, &seam_clean);
        if (seam_clean) {
            if (ctx->seam_len > 0) {
                bp_pbin_exec_raw_slice(ctx, ctx->seam_buf, ctx->seam_len);
                ctx->seam_len = 0;
            }
            bp_pbin_replay_slot(ctx, s);
            if (ctx->doc->mem_budget_bytes > 0 && ctx->doc->mem_budget_bytes <= 512u * 1024u * 1024u) {
                size_t keep_cmds = 2048u, keep_nums = 8192u;
                if (s->cmds_cap > keep_cmds) {
                    bp_pbin_cmd *sc = (bp_pbin_cmd *)realloc(s->cmds, keep_cmds * sizeof(bp_pbin_cmd));
                    if (sc) { s->cmds = sc; s->cmds_cap = keep_cmds; }
                }
                if (s->nums_cap > keep_nums) {
                    double *sn = (double *)realloc(s->nums, keep_nums * sizeof(double));
                    if (sn) { s->nums = sn; s->nums_cap = keep_nums; }
                }
            }
            const uint8_t *tptr = s->tail_in_own ? (s->raw + s->head_off) : (s->raw + s->tail_off);
            size_t tlen = s->tail_in_own ? s->tail_len : (s->raw_len - s->tail_off);
            if (tlen > 0) {
                if (!bp_pbin_seam_reserve(ctx, tlen)) return -1;
                memcpy(ctx->seam_buf, tptr, tlen);
                ctx->seam_len = tlen;
            }
            goto slot_done;
        }
        if (!s->has_full_raw) return -1;
        /* Seam was not clean (e.g. split inside string/comment/array): append remainder and execute sequentially */
        size_t rem_len = s->raw_len - s->head_off;
        if (rem_len > 0) {
            if (!bp_pbin_seam_reserve(ctx, ctx->seam_len + rem_len)) return -1;
            memcpy(ctx->seam_buf + ctx->seam_len, s->raw + s->head_off, rem_len);
            ctx->seam_len += rem_len;
        }
    } else {
        if (s->raw_len > 0) {
            if (!bp_pbin_seam_reserve(ctx, ctx->seam_len + s->raw_len)) return -1;
            memcpy(ctx->seam_buf + ctx->seam_len, s->raw, s->raw_len);
            ctx->seam_len += s->raw_len;
        }
    }

    bool dummy_clean = false;
    size_t safe_end = bp_pbin_scan_seam(ctx->seam_buf, ctx->seam_len, &dummy_clean);
    if (safe_end > 0) {
        bp_pbin_exec_raw_slice(ctx, ctx->seam_buf, safe_end);
        size_t left = ctx->seam_len - safe_end;
        if (left > 0) memmove(ctx->seam_buf, ctx->seam_buf + safe_end, left);
        ctx->seam_len = left;
    }
slot_done:;
    if (ctx->doc->mem_budget_bytes > 0 && ctx->doc->mem_budget_bytes <= 512u * 1024u * 1024u) {
        free(s->raw_own);
        s->raw_own = NULL;
        s->raw_own_cap = 0;
    }
    return 0;
}

/* Coordinating-thread wave callback: verifies seams and replays all pre-parsed chunks in order. */
static int bp_pbin_replay_wave(bp_pbin_ctx *ctx, int bank) {
    for (int t = 0; t < ctx->n_slots; t++) {
        if (bp_pbin_replay_one_slot(ctx, &ctx->slots[bank][t]) != 0) return -1;
    }
    return 0;
}

static void *bp_pbin_ring_replay_main(void *arg) {
    bp_pbin_ctx *ctx = (bp_pbin_ctx *)arg;
    int z = 0;
    for (;;) {
        int si = z % BP_PBIN_RING_SLOTS;
        atomic_store_explicit(&ctx->ring_next_z, z, memory_order_seq_cst);
        if (atomic_load_explicit(&ctx->ring_slot_state[si], memory_order_seq_cst) != 1) {
            pthread_mutex_lock(&ctx->replay_mu);
            while (atomic_load_explicit(&ctx->ring_slot_state[si], memory_order_acquire) != 1 &&
                   !ctx->replay_stop) {
                pthread_cond_wait(&ctx->replay_cv, &ctx->replay_mu);
            }
            bool ready = (atomic_load_explicit(&ctx->ring_slot_state[si], memory_order_acquire) == 1);
            pthread_mutex_unlock(&ctx->replay_mu);
            if (!ready) break;
        }
        int wrc = bp_pbin_replay_one_slot(ctx, &ctx->slots[0][si]);
        if (wrc != 0) {
            pthread_mutex_lock(&ctx->replay_mu);
            ctx->replay_err = -1;
            pthread_cond_broadcast(&ctx->replay_free_cv);
            pthread_mutex_unlock(&ctx->replay_mu);
            break;
        }
        z++;
        atomic_store_explicit(&ctx->ring_slot_state[si], 0, memory_order_release);
        if (atomic_load_explicit(&ctx->ring_waiters, memory_order_acquire) > 0) {
            pthread_mutex_lock(&ctx->replay_mu);
            pthread_cond_broadcast(&ctx->replay_free_cv);
            pthread_mutex_unlock(&ctx->replay_mu);
        }
    }
    return NULL;
}

static void *bp_pbin_replay_main(void *arg) {
    bp_pbin_ctx *ctx = (bp_pbin_ctx *)arg;
    pthread_mutex_lock(&ctx->replay_mu);
    for (;;) {
        while (ctx->rq_n == 0 && !ctx->replay_stop) {
            pthread_cond_wait(&ctx->replay_cv, &ctx->replay_mu);
        }
        if (ctx->rq_n == 0) break;
        int bank = ctx->rq[ctx->rq_head];
        ctx->rq_head = (ctx->rq_head + 1) % BP_PBIN_REPLAY_BANKS;
        pthread_mutex_unlock(&ctx->replay_mu);
        int wrc = bp_pbin_replay_wave(ctx, bank);
        pthread_mutex_lock(&ctx->replay_mu);
        if (wrc != 0) ctx->replay_err = -1;
        ctx->rq_n--;
        pthread_cond_broadcast(&ctx->replay_free_cv);
    }
    pthread_mutex_unlock(&ctx->replay_mu);
    return NULL;
}

static bool bp_pbin_replay_start(bp_pbin_ctx *ctx) {
    if (ctx->replay_thread) return true;
    if (pthread_mutex_init(&ctx->replay_mu, NULL) != 0) return false;
    if (pthread_cond_init(&ctx->replay_cv, NULL) != 0) {
        pthread_mutex_destroy(&ctx->replay_mu);
        return false;
    }
    if (pthread_cond_init(&ctx->replay_free_cv, NULL) != 0) {
        pthread_cond_destroy(&ctx->replay_cv);
        pthread_mutex_destroy(&ctx->replay_mu);
        return false;
    }
    ctx->rq_head = 0;
    ctx->rq_tail = 0;
    ctx->rq_n = 0;
    ctx->replay_stop = false;
    ctx->replay_err = 0;
    atomic_store_explicit(&ctx->slot_bank, 0, memory_order_release);
    if (pthread_create(&ctx->replay_tid, NULL, bp_pbin_replay_main, ctx) != 0) {
        pthread_cond_destroy(&ctx->replay_free_cv);
        pthread_cond_destroy(&ctx->replay_cv);
        pthread_mutex_destroy(&ctx->replay_mu);
        return false;
    }
    ctx->replay_thread = true;
    return true;
}

static int bp_pbin_replay_drain(bp_pbin_ctx *ctx) {
    if (!ctx->replay_thread) return 0;
    pthread_mutex_lock(&ctx->replay_mu);
    while (ctx->rq_n > 0) {
        pthread_cond_wait(&ctx->replay_free_cv, &ctx->replay_mu);
    }
    int err = ctx->replay_err;
    pthread_mutex_unlock(&ctx->replay_mu);
    return err;
}

static void bp_pbin_replay_stop(bp_pbin_ctx *ctx) {
    if (!ctx->replay_thread) return;
    pthread_mutex_lock(&ctx->replay_mu);
    ctx->replay_stop = true;
    pthread_cond_broadcast(&ctx->replay_cv);
    pthread_mutex_unlock(&ctx->replay_mu);
    pthread_join(ctx->replay_tid, NULL);
    pthread_cond_destroy(&ctx->replay_free_cv);
    pthread_cond_destroy(&ctx->replay_cv);
    pthread_mutex_destroy(&ctx->replay_mu);
    ctx->replay_thread = false;
}

/* Called by bp_par_flate_run on the coordinator thread once a wave's slots are
 * parsed. When every chunk was copied into the current bank the wave is queued
 * and the call returns as soon as the other bank is free for the next decode,
 * so the replay thread paints this wave while the workers parse the next one.
 * When the wave could not be copied (bank budget exhausted or allocation
 * failure) the pending replays are drained first, then this wave is painted
 * here synchronously, exactly like the serial path: the raw pointers of the
 * uncopied chunks still refer to the wave's chunk buffers, which stay intact
 * until the next decode. The bank stays current so the next wave reuses it. */
static int bp_pbin_on_wave(uint64_t total_out_so_far, void *vctx) {
    (void)total_out_so_far;
    bp_pbin_ctx *ctx = (bp_pbin_ctx *)vctx;
    int bank = atomic_load_explicit(&ctx->slot_bank, memory_order_acquire);
    if (!ctx->replay_thread ||
        atomic_load_explicit(&ctx->bank_fallback[bank], memory_order_relaxed) != 0) {
        if (ctx->replay_thread && bp_pbin_replay_drain(ctx) != 0) return -1;
        int wrc = bp_pbin_replay_wave(ctx, bank);
        atomic_store_explicit(&ctx->bank_raw_used[bank], 0, memory_order_relaxed);
        atomic_store_explicit(&ctx->bank_fallback[bank], 0, memory_order_relaxed);
        return wrc;
    }
    pthread_mutex_lock(&ctx->replay_mu);
    while (ctx->rq_n >= BP_PBIN_REPLAY_BANKS) {
        pthread_cond_wait(&ctx->replay_free_cv, &ctx->replay_mu);
    }
    ctx->rq[ctx->rq_tail] = bank;
    ctx->rq_tail = (ctx->rq_tail + 1) % BP_PBIN_REPLAY_BANKS;
    ctx->rq_n++;
    pthread_cond_signal(&ctx->replay_cv);
    /* Wait until this wave is the only one in flight: the other bank's replay
     * has then completed and that bank can be handed to the next decode. */
    while (ctx->rq_n >= BP_PBIN_REPLAY_BANKS) {
        pthread_cond_wait(&ctx->replay_free_cv, &ctx->replay_mu);
    }
    int next = (bank + 1) % BP_PBIN_REPLAY_BANKS;
    /* `next` is free (only `bank` is queued): start it with a clean budget.
     * The release store below pairs with the acquire load in on_chunk; the
     * pool's dispatch lock provides the happens-before edge to the workers. */
    atomic_store_explicit(&ctx->bank_raw_used[next], 0, memory_order_relaxed);
    atomic_store_explicit(&ctx->bank_fallback[next], 0, memory_order_relaxed);
    pthread_mutex_unlock(&ctx->replay_mu);
    atomic_store_explicit(&ctx->slot_bank, next, memory_order_release);
    return 0;
}

static bool bp_stm_is_plain_flate(bp_doc *doc, bp_arena *arena, const bp_val *stm) {
    if (!stm || stm->type != BP_VAL_STREAM) return false;
    size_t off = stm->u.stream.data_off;
    size_t len = stm->u.stream.data_len;
    if (off > doc->data_len || len > doc->data_len - off) return false;
    const bp_val *dict = stm->u.stream.dict;
    bp_val *filter_val = dict ? bp_dict_get_resolved(doc, arena, dict, "Filter") : NULL;
    bp_val *dp_val = dict ? bp_dict_get_resolved(doc, arena, dict, "DecodeParms") : NULL;
    if (!dp_val && dict) dp_val = bp_dict_get_resolved(doc, arena, dict, "DP");
    bool is_flate = false;
    if (filter_val && filter_val->type == BP_VAL_NAME) {
        if (strcmp(filter_val->u.str.s, "FlateDecode") == 0 || strcmp(filter_val->u.str.s, "Fl") == 0) {
            is_flate = true;
        }
    } else if (filter_val && filter_val->type == BP_VAL_ARRAY && filter_val->u.arr.len == 1) {
        bp_val *fv = bp_resolve(doc, arena, filter_val->u.arr.items[0]);
        if (fv && fv->type == BP_VAL_NAME &&
            (strcmp(fv->u.str.s, "FlateDecode") == 0 || strcmp(fv->u.str.s, "Fl") == 0)) {
            is_flate = true;
        }
        if (dp_val && dp_val->type == BP_VAL_ARRAY && dp_val->u.arr.len > 0) {
            dp_val = bp_resolve(doc, arena, dp_val->u.arr.items[0]);
        }
    }
    if (!is_flate) return false;
    if (dp_val && dp_val->type == BP_VAL_DICT) {
        int pred = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dp_val, "Predictor"), 1);
        if (pred > 1) return false;
    }
    return true;
}

static int bp_try_exec_content_streams_parallel(bp_doc *doc, bp_arena *arena,
                                                const bp_val **stm_list, int n_stms,
                                                const bp_val *resources,
                                                bp_mat base_ctm, bp_surface *surf,
                                                int num_threads, int depth) {
    if (!doc || !stm_list || n_stms <= 0 || !surf || (!surf->rgba && !surf->rgba8_direct)) return 1;
    if (doc->encrypted) return 1; /* raw-file parallel inflate bypasses decryption */

    size_t flate_bytes = 0;
    for (int si = 0; si < n_stms; si++) {
        if (bp_stm_is_plain_flate(doc, arena, stm_list[si]) &&
            stm_list[si]->u.stream.data_len >= 512u * 1024u) {
            flate_bytes += stm_list[si]->u.stream.data_len;
        }
    }
    if (flate_bytes < 4u * 1024u * 1024u) return 1;

    int nt = num_threads;
    if (nt > 16) nt = 16;
    if (nt < 2) return 1;

    bp_pbin_ctx *ctx = (bp_pbin_ctx *)calloc(1, sizeof(bp_pbin_ctx));
    if (!ctx) return 1;
    ctx->doc = doc;
    ctx->arena = arena;
    ctx->resources = resources;
    ctx->base_ctm = base_ctm;
    ctx->surf = surf;
    ctx->num_threads = num_threads;
    ctx->depth = depth;
    ctx->n_slots = BP_PBIN_MAX_SLOTS;
    /* Bank budget: 12 MiB of raw copies normally, or 1/32 of the document
     * memory budget when that is tighter, so the async copies stay a minor
     * share of RAM and oversized waves fall back to synchronous replay on
     * their own. */
    bool tight_mem = (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 512u * 1024u * 1024u);
    ctx->bank_raw_cap = tight_mem ? (16u * 1024u * 1024u) : BP_PBIN_BANK_RAW_CAP;
    if (doc->mem_budget_bytes > 0) {
        size_t share = doc->mem_budget_bytes / 32u;
        if (doc->mem_budget_bytes <= 256u * 1024u * 1024u && share > 4u * 1024u * 1024u)
            share = 4u * 1024u * 1024u;
        if (share < ctx->bank_raw_cap) ctx->bank_raw_cap = share;
    }
    bp_gstate_init_default(&ctx->gs_stack[0], base_ctm);
    bp_path_init(&ctx->path);
    ctx->rbatch.surf_h = surf->h;
    bp_tok_buf_init(&ctx->tb);

    int rc = 0;
    for (int si = 0; si < n_stms && rc == 0; si++) {
        const bp_val *stm = stm_list[si];
        if (si > 0) {
            if (!bp_pbin_seam_reserve(ctx, ctx->seam_len + 1u)) { rc = -1; break; }
            ctx->seam_buf[ctx->seam_len++] = ' ';
        }
        bool ran_par = false;
        if (bp_stm_is_plain_flate(doc, arena, stm) && stm->u.stream.data_len >= 512u * 1024u) {
            bp_par_flate_opts o;
            memset(&o, 0, sizeof(o));
            if (doc->owns_mmap && doc->fd >= 0) {
                o.use_pread = true;
                o.fd = doc->fd;
                o.file_off = stm->u.stream.data_off;
            } else {
                o.src = doc->data + stm->u.stream.data_off;
            }
            o.src_len = stm->u.stream.data_len;
            o.num_threads = nt;
            o.work_steal = true;
            o.pass_chunk_idx = true;
            bool use_ring = (!tight_mem && nt >= 4 && stm->u.stream.data_len >= 32u * 1024u * 1024u);
            if (use_ring) {
                if (ctx->replay_thread) bp_pbin_replay_stop(ctx);
                ctx->ring_mode = true;
                for (int ri = 0; ri < BP_PBIN_RING_SLOTS; ri++) {
                    atomic_store_explicit(&ctx->ring_slot_state[ri], 0, memory_order_relaxed);
                }
                atomic_store_explicit(&ctx->ring_next_z, 0, memory_order_relaxed);
                atomic_store_explicit(&ctx->ring_waiters, 0, memory_order_relaxed);
                o.num_threads = (nt > 4) ? (nt - 1) : nt;
                if (stm->u.stream.data_len < 256u * 1024u * 1024u && doc->data) {
                    o.use_pread = false;
                    o.src = doc->data + stm->u.stream.data_off;
                }
                o.chunk_comp_bytes = 256u * 1024u;
                o.on_chunk = bp_pbin_on_chunk;
                o.on_wave = NULL;
                o.ctx = ctx;
                if (pthread_mutex_init(&ctx->replay_mu, NULL) != 0) { ctx->ring_mode = false; rc = 1; break; }
                if (pthread_cond_init(&ctx->replay_cv, NULL) != 0) {
                    pthread_mutex_destroy(&ctx->replay_mu); ctx->ring_mode = false; rc = 1; break;
                }
                if (pthread_cond_init(&ctx->replay_free_cv, NULL) != 0) {
                    pthread_cond_destroy(&ctx->replay_cv); pthread_mutex_destroy(&ctx->replay_mu);
                    ctx->ring_mode = false; rc = 1; break;
                }
                ctx->replay_stop = false;
                ctx->replay_err = 0;
                if (pthread_create(&ctx->replay_tid, NULL, bp_pbin_ring_replay_main, ctx) != 0) {
                    pthread_cond_destroy(&ctx->replay_free_cv); pthread_cond_destroy(&ctx->replay_cv);
                    pthread_mutex_destroy(&ctx->replay_mu); ctx->ring_mode = false; rc = 1; break;
                }
                ctx->replay_thread = true;
                uint64_t total_out = 0;
                int prc = bp_par_flate_run(&o, &total_out);
                bp_pbin_replay_stop(ctx);
                int rerr = ctx->replay_err;
                ctx->ring_mode = false;
                if (rerr != 0) prc = -1;
                if (prc == 0) {
                    ran_par = true;
                } else if (si == 0 && total_out == 0) {
                    rc = 1;
                    break;
                }
            } else {
                if (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 256u * 1024u * 1024u)
                    o.chunk_comp_bytes = 64u * 1024u;
                else if (tight_mem && stm->u.stream.data_len >= 32u * 1024u * 1024u)
                    o.chunk_comp_bytes = 60u * 1024u;
                else if (stm->u.stream.data_len >= 2u * 1024u * 1024u &&
                         stm->u.stream.data_len < 8u * 1024u * 1024u)
                    o.chunk_comp_bytes = 256u * 1024u;
                else
                    o.chunk_comp_bytes = 96u * 1024u;
                o.on_chunk = bp_pbin_on_chunk;
                o.on_wave = bp_pbin_on_wave;
                o.ctx = ctx;

                if (!bp_pbin_replay_start(ctx)) { rc = 1; break; }
                uint64_t total_out = 0;
                int prc = bp_par_flate_run(&o, &total_out);
                if (bp_pbin_replay_drain(ctx) != 0) prc = -1;
                if (prc == 0) {
                    ran_par = true;
                } else if (si == 0 && total_out == 0) {
                    rc = 1;
                    break;
                }
            }
        }
        if (!ran_par) {
            size_t dlen = 0;
            uint8_t *dec = bp_decode_stream(doc, arena, stm, &dlen);
            if (dec && dlen > 0) {
                if (!bp_pbin_seam_reserve(ctx, ctx->seam_len + dlen)) {
                    free(dec);
                    rc = -1;
                    break;
                }
                memcpy(ctx->seam_buf + ctx->seam_len, dec, dlen);
                ctx->seam_len += dlen;
                bool dummy_clean = false;
                size_t safe_end = bp_pbin_scan_seam(ctx->seam_buf, ctx->seam_len, &dummy_clean);
                if (safe_end > 0) {
                    bp_pbin_exec_raw_slice(ctx, ctx->seam_buf, safe_end);
                    size_t left = ctx->seam_len - safe_end;
                    if (left > 0) memmove(ctx->seam_buf, ctx->seam_buf + safe_end, left);
                    ctx->seam_len = left;
                }
            }
            free(dec);
        }
    }
    (void)bp_pbin_replay_drain(ctx);
    if (rc == 0 && ctx->seam_len > 0) {
        bp_pbin_exec_raw_slice(ctx, ctx->seam_buf, ctx->seam_len);
        ctx->seam_len = 0;
    }
    bp_pbin_aa_finish(ctx);
    bp_pbin_replay_stop(ctx);

    for (int b = 0; b < BP_PBIN_REPLAY_BANKS; b++) {
        for (int t = 0; t < BP_PBIN_MAX_SLOTS; t++) {
            free(ctx->slots[b][t].cmds);
            free(ctx->slots[b][t].nums);
            free(ctx->slots[b][t].raw_own);
        }
    }
    free(ctx->seam_buf);
    if (ctx->surf->sbatch) bp_surface_flush_sbatch(ctx->surf, ctx->num_threads);
    while (ctx->gs_top >= 0) {
        if (ctx->gs_stack[ctx->gs_top].clip_owned && ctx->gs_stack[ctx->gs_top].clip_mask) {
            free(ctx->gs_stack[ctx->gs_top].clip_mask);
        }
        bp_text_clip_reset(&ctx->gs_stack[ctx->gs_top]);
        ctx->gs_top--;
    }
    bp_func_cache_destroy(&ctx->fc);
    if (ctx->cbatch_pool) {
        for (int i = 0; i < BP_CLIP_BATCH_CAP; i++) bp_path_free(&ctx->cbatch_pool[i].path);
        free(ctx->cbatch_pool);
        ctx->cbatch_pool = NULL;
    }
    free(ctx->rbatch.rects);
    free(ctx->rbatch.rects16);
    bp_path_free(&ctx->path);
    bp_tok_buf_free(&ctx->tb);
    free(ctx);
    return rc;
}


/* ==================== Reusable Display-List Replay ==================== */

_Static_assert(sizeof(bp_dlist_cmd) == sizeof(bp_pbin_cmd), "display-list command layout must match replay command");
_Static_assert(offsetof(bp_dlist_cmd, op_code) == offsetof(bp_pbin_cmd, op_code), "cmd.op_code");
_Static_assert(offsetof(bp_dlist_cmd, arg_off) == offsetof(bp_pbin_cmd, arg_off), "cmd.arg_off");
_Static_assert(offsetof(bp_dlist_cmd, str_off) == offsetof(bp_pbin_cmd, str_off), "cmd.str_off");
_Static_assert(offsetof(bp_dlist_cmd, str_len) == offsetof(bp_pbin_cmd, str_len), "cmd.str_len");
_Static_assert(offsetof(bp_dlist_cmd, n_args) == offsetof(bp_pbin_cmd, n_args), "cmd.n_args");
_Static_assert(offsetof(bp_dlist_cmd, kind) == offsetof(bp_pbin_cmd, kind), "cmd.kind");

/* Replay an immutable page display list at the requested CTM/resolution.  The
 * commands, numeric arguments, decoded byte pool and TJ elements are used in
 * place (no copy, no parsing, no decompression).  The replay state machine is
 * the same one the parallel Flate path uses for pre-parsed chunks; display-
 * list only kinds (BP_DLIST_KIND_TJ / BP_DLIST_KIND_DASH) and the quoted text
 * operators are handled explicitly in bp_pbin_replay_slot(). */
static void bp_exec_dlist_page(bp_doc *doc, bp_arena *arena, const bp_val *resources,
                               const bp_dlist_page *page, bp_mat base_ctm,
                               bp_surface *surf, int num_threads, int depth) {
    if (!doc || !arena || !page || !surf || (!surf->rgba && !surf->rgba8_direct)) return;
    bp_pbin_ctx *ctx = (bp_pbin_ctx *)calloc(1, sizeof(bp_pbin_ctx));
    if (!ctx) return;
    ctx->doc = doc;
    ctx->arena = arena;
    ctx->resources = resources;
    ctx->base_ctm = base_ctm;
    ctx->surf = surf;
    ctx->num_threads = num_threads;
    ctx->depth = depth;
    ctx->n_slots = 1;
    bp_gstate_init_default(&ctx->gs_stack[0], base_ctm);
    bp_path_init(&ctx->path);
    ctx->rbatch.surf_h = surf->h;
    bp_tok_buf_init(&ctx->tb);

    bp_pbin_slot slot;
    memset(&slot, 0, sizeof(slot));
    size_t n_cmds = 0, n_nums = 0, n_raw = 0;
    slot.cmds = (bp_pbin_cmd *)(void *)bp_dlist_page_commands(page, &n_cmds);
    slot.cmds_len = n_cmds;
    slot.nums = (double *)(void *)bp_dlist_page_nums(page, &n_nums);
    slot.nums_len = n_nums;
    slot.raw = bp_dlist_page_strings(page, &n_raw);
    slot.raw_len = n_raw;
    slot.tjs = bp_dlist_page_tj(page, NULL);
    slot.ok = true;
    bp_pbin_replay_slot(ctx, &slot);
    bp_pbin_aa_finish(ctx);

    if (ctx->surf->sbatch) bp_surface_flush_sbatch(ctx->surf, ctx->num_threads);
    while (ctx->gs_top >= 0) {
        if (ctx->gs_stack[ctx->gs_top].clip_owned && ctx->gs_stack[ctx->gs_top].clip_mask) {
            free(ctx->gs_stack[ctx->gs_top].clip_mask);
        }
        bp_text_clip_reset(&ctx->gs_stack[ctx->gs_top]);
        ctx->gs_top--;
    }
    bp_func_cache_destroy(&ctx->fc);
    if (ctx->cbatch_pool) {
        for (int i = 0; i < BP_CLIP_BATCH_CAP; i++) bp_path_free(&ctx->cbatch_pool[i].path);
        free(ctx->cbatch_pool);
        ctx->cbatch_pool = NULL;
    }
    free(ctx->rbatch.rects);
    free(ctx->rbatch.rects16);
    bp_path_free(&ctx->path);
    bp_tok_buf_free(&ctx->tb);
    free(ctx);
}

/* ==================== Public Render API ==================== */

/* Paint annotations that carry a normal appearance stream (/AP /N), per
 * ISO 32000-1 12.5.5 Algorithm 8.1: transform the appearance BBox by the
 * form /Matrix, fit that box to the annotation /Rect, then paint the Form.
 * Hidden (F bit 2) and NoView (F bit 6) annotations are not displayed. */
static void bp_render_annotations(bp_doc *doc, bp_arena *arena, const bp_page_resolved *page,
                                  bp_mat base_ctm, bp_surface *surf, int num_threads) {
    bp_val *annots = bp_dict_get_resolved(doc, arena, page->page_dict, "Annots");
    if (!annots || annots->type != BP_VAL_ARRAY) return;
    for (int i = 0; i < annots->u.arr.len; i++) {
        bp_val *ad = bp_resolve(doc, arena, annots->u.arr.items[i]);
        if (!ad || ad->type != BP_VAL_DICT) continue;
        bp_val *fv = bp_dict_get_resolved(doc, arena, ad, "F");
        int64_t flags = (fv && (fv->type == BP_VAL_INT || fv->type == BP_VAL_REAL))
                            ? bp_val_int(fv, 0) : 0;
        if (flags & (int64_t)(2 | 32)) continue; /* Hidden or NoView */
        if (!bp_oc_xobject_on(doc, arena, ad)) continue;
        double rect[4];
        if (!bp_read_rect(doc, arena, bp_dict_get(ad, "Rect"), rect)) continue;
        double rx0 = rect[0] < rect[2] ? rect[0] : rect[2];
        double rx1 = rect[0] > rect[2] ? rect[0] : rect[2];
        double ry0 = rect[1] < rect[3] ? rect[1] : rect[3];
        double ry1 = rect[1] > rect[3] ? rect[1] : rect[3];
        if (rx1 - rx0 <= 1e-9 || ry1 - ry0 <= 1e-9) continue;

        bp_val *ap = bp_dict_get_resolved(doc, arena, ad, "AP");
        if (!ap || ap->type != BP_VAL_DICT) continue;
        bp_val *n = bp_dict_get_resolved(doc, arena, ap, "N");
        bp_val *astm = NULL;
        if (n && n->type == BP_VAL_STREAM) {
            astm = n;
        } else if (n && n->type == BP_VAL_DICT) {
            /* Appearance state dictionary: pick /AS, or the sole entry. */
            bp_val *as = bp_dict_get_resolved(doc, arena, ad, "AS");
            if (as && as->type == BP_VAL_NAME) {
                astm = bp_resolve(doc, arena, bp_dict_get(n, as->u.str.s));
            }
            if ((!astm || astm->type != BP_VAL_STREAM) && n->u.dict.len == 1) {
                astm = bp_resolve(doc, arena, n->u.dict.kvs[0].val);
            }
        }
        if (!astm || astm->type != BP_VAL_STREAM) continue;

        double bbox[4];
        if (!bp_read_rect(doc, arena, bp_dict_get(astm->u.stream.dict, "BBox"), bbox)) continue;
        bp_mat am = bp_mat_identity();
        bp_val *mv = bp_dict_get(astm->u.stream.dict, "Matrix");
        if (mv) bp_read_matrix(doc, arena, mv, &am);

        /* Upright bounding box of the appearance BBox after /Matrix. */
        double cx[4], cy[4];
        bp_mat_apply(am, bbox[0], bbox[1], &cx[0], &cy[0]);
        bp_mat_apply(am, bbox[2], bbox[1], &cx[1], &cy[1]);
        bp_mat_apply(am, bbox[0], bbox[3], &cx[2], &cy[2]);
        bp_mat_apply(am, bbox[2], bbox[3], &cx[3], &cy[3]);
        double tx0 = cx[0], tx1 = cx[0], ty0 = cy[0], ty1 = cy[0];
        for (int k = 1; k < 4; k++) {
            if (cx[k] < tx0) tx0 = cx[k];
            if (cx[k] > tx1) tx1 = cx[k];
            if (cy[k] < ty0) ty0 = cy[k];
            if (cy[k] > ty1) ty1 = cy[k];
        }
        if (tx1 - tx0 <= 1e-9 || ty1 - ty0 <= 1e-9) continue;

        bp_mat fit;
        fit.a = (rx1 - rx0) / (tx1 - tx0);
        fit.b = 0.0;
        fit.c = 0.0;
        fit.d = (ry1 - ry0) / (ty1 - ty0);
        fit.e = rx0 - tx0 * fit.a;
        fit.f = ry0 - ty0 * fit.d;
        bp_mat annot_ctm = bp_mat_mul(fit, base_ctm);
        /* The page canvas is cleared lazily: only an annotation that really
         * paints needs it materialized before compositing. */
        bp_surface_ensure_bg(surf);
        bp_render_form_xobject_ex(doc, arena, astm, page->resources, annot_ctm, NULL, NULL,
                                  1.0f, BP_BM_NORMAL, surf, num_threads, 0, true);
    }
}

/* True when the page dictionary carries a transparency group (/Group with
 * /S /Transparency).  Only such pages composite against a transparent
 * canvas with the render background flattened underneath at the end; ordinary
 * pages keep the background as their initial backdrop. */
static bool bp_bm_val_is_non_normal(bp_doc *doc, bp_arena *arena, bp_val *v) {
    v = bp_resolve(doc, arena, v);
    if (!v) return false;
    if (v->type == BP_VAL_NAME) {
        return bp_parse_blend_mode(v) != BP_BM_NORMAL;
    }
    if (v->type == BP_VAL_ARRAY) {
        int lim = v->u.arr.len < 32 ? v->u.arr.len : 32;
        for (int i = 0; i < lim; i++) {
            bp_val *item = bp_resolve(doc, arena, v->u.arr.items[i]);
            if (!item || item->type != BP_VAL_NAME) continue;
            bp_blend_mode cand = bp_parse_blend_mode(item);
            if (cand != BP_BM_NORMAL) return true;
            if (bp_val_is_name(item, "Normal") || bp_val_is_name(item, "Compatible")) return false;
        }
    }
    return false;
}

static bool bp_resources_has_non_normal_bm(bp_doc *doc, const bp_val *resources, int depth) {
    if (!resources || resources->type != BP_VAL_DICT || depth > 4) return false;
    bp_arena tmp;
    bp_arena_init(&tmp, 2048);
    bool found = false;
    bp_val *egs = bp_dict_get_resolved(doc, &tmp, resources, "ExtGState");
    if (egs && egs->type == BP_VAL_DICT) {
        int lim = egs->u.dict.len < 256 ? egs->u.dict.len : 256;
        for (int i = 0; i < lim && !found; i++) {
            bp_val *gsd = bp_resolve(doc, &tmp, egs->u.dict.kvs[i].val);
            if (gsd && gsd->type == BP_VAL_DICT) {
                bp_val *bm = bp_dict_get(gsd, "BM");
                if (bm && bp_bm_val_is_non_normal(doc, &tmp, bm)) found = true;
            }
        }
    }
    if (!found && depth < 4) {
        bp_val *xobjs = bp_dict_get_resolved(doc, &tmp, resources, "XObject");
        if (xobjs && xobjs->type == BP_VAL_DICT) {
            int lim = xobjs->u.dict.len < 64 ? xobjs->u.dict.len : 64;
            for (int i = 0; i < lim && !found; i++) {
                bp_val *xo = bp_resolve(doc, &tmp, xobjs->u.dict.kvs[i].val);
                if (xo && xo->type == BP_VAL_STREAM && xo->u.stream.dict) {
                    bp_val *sub = bp_dict_get_resolved(doc, &tmp, xo->u.stream.dict, "Subtype");
                    if (bp_val_is_name(sub, "Form")) {
                        bp_val *fres = bp_dict_get_resolved(doc, &tmp, xo->u.stream.dict, "Resources");
                        if (fres && fres != resources &&
                            bp_resources_has_non_normal_bm(doc, fres, depth + 1)) {
                            found = true;
                        }
                    }
                }
            }
        }
    }
    bp_arena_free(&tmp);
    return found;
}

static bool bp_page_has_transparency_group(bp_doc *doc, bp_arena *arena, const bp_val *page_dict) {
    bp_val *g = bp_dict_get_resolved(doc, arena, page_dict, "Group");
    if (!g) return false;
    return bp_val_is_name(bp_dict_get_resolved(doc, arena, g, "S"), "Transparency");
}

int bp_render_page_uncached(bp_doc *doc, int page_idx, int wpx, int hpx,
                            const bp_render_opts *opts, uint8_t *rgba_out) {
#ifdef __APPLE__
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
    if (!doc || !rgba_out || wpx <= 0 || hpx <= 0) return -1;
    if (page_idx < 0 || page_idx >= doc->page_count) return -1;

    /* Initialize font cache only if custom font_dir is requested; otherwise lazy on first visible text */
    if (opts && opts->font_dir && opts->font_dir[0]) {
        pthread_mutex_lock(&doc->cache_mu);
        if (!doc->fonts) {
            doc->fonts = bp_font_cache_create(opts->font_dir);
        }
        pthread_mutex_unlock(&doc->cache_mu);
    }

    bp_arena arena;
    bp_arena_init(&arena, 64 * 1024);

    bp_page_resolved page;
    if (bp_resolve_page(doc, &arena, page_idx, &page) != 0) {
        bp_arena_free(&arena);
        return -1;
    }

    bp_mat base_ctm = bp_compute_page_ctm(&page, wpx, hpx, opts);

    float bg[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (opts && opts->bg_rgba != 0) {
        bg[0] = ((opts->bg_rgba >> 24) & 0xFFu) / 255.0f;
        bg[1] = ((opts->bg_rgba >> 16) & 0xFFu) / 255.0f;
        bg[2] = ((opts->bg_rgba >> 8) & 0xFFu) / 255.0f;
        bg[3] = (opts->bg_rgba & 0xFFu) / 255.0f;
    }

    int num_threads = bp_get_num_threads(doc, opts);

    bp_val *contents = bp_dict_get_resolved(doc, &arena, page.page_dict, "Contents");
    const bp_val *stm_stack[64];
    const bp_val **stm_list = stm_stack;
    const bp_val **stm_heap = NULL;
    int n_stms = 0;
    size_t total_raw = 0;

    if (contents) {
        if (contents->type == BP_VAL_STREAM) {
            stm_stack[0] = contents;
            n_stms = 1;
            total_raw = contents->u.stream.data_len;
        } else if (contents->type == BP_VAL_ARRAY) {
            int cap = contents->u.arr.len;
            if (cap > 64) {
                stm_heap = (const bp_val **)malloc((size_t)cap * sizeof(const bp_val *));
                if (stm_heap) stm_list = stm_heap;
                else cap = 64;
            }
            for (int i = 0; i < contents->u.arr.len && n_stms < cap; i++) {
                bp_val *it = bp_resolve(doc, &arena, contents->u.arr.items[i]);
                if (it && it->type == BP_VAL_STREAM) {
                    stm_list[n_stms++] = it;
                    total_raw += it->u.stream.data_len;
                }
            }
        }
    }

    /* Direct-to-RGBA8888 rendering: zero 16 MiB float framebuffer allocation and zero conversion pass. */
    uint8_t bg8[4] = {
        bp_f32_to_u8(bg[0]),
        bp_f32_to_u8(bg[1]),
        bp_f32_to_u8(bg[2]),
        bp_f32_to_u8(bg[3])
    };
    uint32_t bg32;
    memcpy(&bg32, bg8, 4);

    /* Banded low-RAM rendering for extreme tight memory budgets (<= 40 MiB):
     * keeps nested group/SMask/clip buffers small while writing directly into rgba_out slices. */
    int n_bands = 1;
    if (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 40u * 1024u * 1024u &&
        n_stms > 0 && hpx >= 512) {
        if (total_raw <= 64u * 1024u && (doc->xref_cap > 500000 || doc->data_len <= 2u * 1024u * 1024u)) {
            n_bands = 4;
        } else if (total_raw <= 12u * 1024u * 1024u && doc->data_len <= 16u * 1024u * 1024u) {
            n_bands = 2;
        }
    }

    bool transparent_canvas = bp_page_has_transparency_group(doc, &arena, page.page_dict) ||
                              bp_resources_has_non_normal_bm(doc, page.resources, 0);
    uint32_t canvas_bg = transparent_canvas ? 0u : bg32;
    bool canvas_opaque = !transparent_canvas && bg8[3] == 255u;

    if (n_bands > 1) {
        /* A page transparency group composites over a transparent canvas and
         * gets the background flattened underneath at the end; an ordinary
         * page starts on the background itself.  Either pending clear is
         * materialized lazily by the usual first-paint rules. */
        bool use_stream_cr = !doc->encrypted && (total_raw > 512u * 1024u);
        size_t stream_len = 0;
        uint8_t *stream_data = use_stream_cr ? NULL : bp_load_page_contents(doc, &arena, page.page_dict, &stream_len);
        for (int b = 0; b < n_bands; b++) {
            int y0 = (hpx * b) / n_bands;
            int y1 = (hpx * (b + 1)) / n_bands;
            int bh = y1 - y0;
            if (bh <= 0) continue;
            bp_mat band_ctm = base_ctm;
            band_ctm.f -= (double)y0;
            bp_surface bsurf = {wpx, bh, NULL, false, rgba_out + (size_t)y0 * (size_t)wpx * 4u, NULL, 0, canvas_opaque, NULL, num_threads, canvas_bg, num_threads, true, true};
            bp_arena band_arena;
            bp_arena_init(&band_arena, 16 * 1024);
            if (use_stream_cr) {
                bp_content_reader cr;
                if (bp_cr_init(&cr, doc, &band_arena, stm_list, n_stms)) {
                    bp_exec_content_stream_impl(doc, &band_arena, &cr, NULL, 0,
                                                page.resources, band_ctm, &bsurf, num_threads, 0,
                                                NULL, NULL, NULL);
                    bp_cr_destroy(&cr);
                }
            } else if (stream_data && stream_len > 0) {
                bp_exec_content_stream_impl(doc, &band_arena, NULL, stream_data, stream_len,
                                            page.resources, band_ctm, &bsurf, num_threads, 0,
                                            NULL, NULL, NULL);
            }
            if (bsurf.rgba16 || bsurf.sbatch) bp_surface_flush_rgba16(&bsurf);
            bp_render_annotations(doc, &band_arena, &page, band_ctm, &bsurf, num_threads);
            bp_surface_free_sbatch(&bsurf);
            bp_surface_flush_rgba16(&bsurf);
            bp_surface_flatten_bg(&bsurf, bg32);
            bp_arena_free(&band_arena);
        }
        free(stream_data);
        free(stm_heap);
        bp_arena_free(&arena);
        if (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 48u * 1024u * 1024u) {
            bp_trim_caches(doc);
        }
        return 0;
    }

    /* Page transparency groups start transparent (all_opaque stays false) and
     * get the background composited underneath once, after the page is
     * complete; ordinary pages keep the background as their initial backdrop. */
    bp_surface surf = {wpx, hpx, NULL, false, rgba_out, NULL, 0, canvas_opaque, NULL, num_threads,
                       canvas_bg, doc->num_threads, true, true};

    /* Reusable page display list: first sight renders normally and remembers
     * the page; second sight decodes the content once, admits it and replays
     * from the cached list; later renders (zoom/pan) replay directly.  Pages
     * with unsupported operators become negative markers and always take the
     * normal path below unchanged. */
    bool done_dlist = false;
    if (n_stms > 0 && total_raw > 0) {
        bp_dlist *dl = bp_dlist_slot_acquire(&doc->dlist, doc->mem_budget_bytes);
        bp_dlist_page *dpage = NULL;
        int dstat = bp_dlist_prepare(dl, page_idx, &dpage);
        if (dstat == BP_DLIST_ADMIT) {
            size_t dlen = 0;
            uint8_t *dbuf = bp_load_page_contents(doc, &arena, page.page_dict, &dlen);
            if (dbuf) dstat = bp_dlist_admit(dl, page_idx, dbuf, dlen, &dpage);
            free(dbuf);
        }
        if (dstat == BP_DLIST_REPLAY && dpage) {
            bp_exec_dlist_page(doc, &arena, page.resources, dpage, base_ctm, &surf, num_threads, 0);
            bp_dlist_page_release(dpage);
            done_dlist = true;
        }
    }

    if (n_stms > 0 && !done_dlist) {
        bool done_par = false;
        if (total_raw >= 4u * 1024u * 1024u && num_threads >= 2 &&
            (doc->mem_budget_bytes == 0 || doc->mem_budget_bytes >= 96u * 1024u * 1024u)) {
            /* Parallel streams share the surface, so settle the background
             * before more than one thread can paint into it. */
            bp_surface_ensure_bg(&surf);
            if (bp_try_exec_content_streams_parallel(doc, &arena, stm_list, n_stms,
                                                     page.resources, base_ctm, &surf, num_threads, 0) == 0) {
                done_par = true;
            }
        }
        if (!done_par && !doc->encrypted && total_raw > 512u * 1024u) {
            bp_content_reader cr;
            if (bp_cr_init(&cr, doc, &arena, stm_list, n_stms)) {
                bp_exec_content_stream_impl(doc, &arena, &cr, NULL, 0,
                                            page.resources, base_ctm, &surf, num_threads, 0,
                                            NULL, NULL, NULL);
                bp_cr_destroy(&cr);
            }
        } else if (!done_par) {
            size_t stream_len = 0;
            uint8_t *stream_data = bp_load_page_contents(doc, &arena, page.page_dict, &stream_len);
            if (stream_data && stream_len > 0) {
                bp_exec_content_stream_impl(doc, &arena, NULL, stream_data, stream_len,
                                            page.resources, base_ctm, &surf, num_threads, 0,
                                            NULL, NULL, NULL);
            }
            free(stream_data);
        }
    }
    if (surf.rgba16 || surf.sbatch) bp_surface_flush_rgba16(&surf);
    bp_render_annotations(doc, &arena, &page, base_ctm, &surf, num_threads);
    bp_surface_free_sbatch(&surf);
    bp_surface_flush_rgba16(&surf);
    bp_surface_flatten_bg(&surf, bg32);
    free(stm_heap);

    bp_arena_free(&arena);

    if (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 48u * 1024u * 1024u) {
        bp_trim_caches(doc);
    }
    return 0;
}

/* ==================== Text Extraction & Search ==================== */

typedef struct bp_span_vec {
    bp_text_span *items;
    int len;
    int cap;
    bool failed;   /* an output allocation failed: extraction is incomplete */
} bp_span_vec;

static void bp_span_vec_push(bp_span_vec *v, const char *utf8, size_t utf8_len,
                             double x0, double y0, double x1, double y1, double fs) {
    if (!utf8 || utf8_len == 0) return;
    if (v->len >= v->cap) {
        int nc = v->cap ? v->cap * 2 : 64;
        bp_text_span *ni = (bp_text_span *)realloc(v->items, (size_t)nc * sizeof(bp_text_span));
        if (!ni) { v->failed = true; return; }
        v->items = ni;
        v->cap = nc;
    }
    char *copy = (char *)malloc(utf8_len + 1u);
    if (!copy) { v->failed = true; return; }
    memcpy(copy, utf8, utf8_len);
    copy[utf8_len] = '\0';

    bp_text_span *sp = &v->items[v->len++];
    sp->text = copy;
    sp->x0 = bp_clampd(x0 < x1 ? x0 : x1, 0.0, 1.0);
    sp->y0 = bp_clampd(y0 < y1 ? y0 : y1, 0.0, 1.0);
    sp->x1 = bp_clampd(x0 > x1 ? x0 : x1, 0.0, 1.0);
    sp->y1 = bp_clampd(y0 > y1 ? y0 : y1, 0.0, 1.0);
    sp->font_size = fs;
}

static size_t bp_pdf_str_to_utf8(const uint8_t *src, size_t len, char *dst, size_t dst_cap) {
    size_t out = 0;
    if (len >= 2 && src[0] == 0xFE && src[1] == 0xFF) {
        /* UTF-16BE */
        for (size_t i = 2; i + 1 < len && out + 4 < dst_cap; i += 2) {
            uint32_t cp = ((uint32_t)src[i] << 8) | src[i + 1];
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < len) {
                uint32_t lo = ((uint32_t)src[i + 2] << 8) | src[i + 3];
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                    i += 2;
                }
            }
            if (cp < 0x80) dst[out++] = (char)cp;
            else if (cp < 0x800) {
                dst[out++] = (char)(0xC0 | (cp >> 6));
                dst[out++] = (char)(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                dst[out++] = (char)(0xE0 | (cp >> 12));
                dst[out++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                dst[out++] = (char)(0x80 | (cp & 0x3F));
            } else {
                dst[out++] = (char)(0xF0 | (cp >> 18));
                dst[out++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                dst[out++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                dst[out++] = (char)(0x80 | (cp & 0x3F));
            }
        }
        return out;
    }
    /* PDFDocEncoding / Latin-1 -> UTF-8 */
    for (size_t i = 0; i < len && out + 3 < dst_cap; i++) {
        uint8_t c = src[i];
        if (c < 0x80) {
            if (c >= 0x20 || c == '\t' || c == '\n' || c == '\r') {
                dst[out++] = (char)c;
            }
        } else {
            dst[out++] = (char)(0xC0 | (c >> 6));
            dst[out++] = (char)(0x80 | (c & 0x3F));
        }
    }
    return out;
}

static size_t bp_extract_run(bp_gstate *gs, const uint8_t *s, size_t len, char *out,
                             size_t cap, double fs, double *advance, bool *text_truncated) {
    double d = 0.5 * fs * len;
    bool vertical = bp_font_vertical(gs->pdf_font);
    bool cut = false;
    size_t n;
    if (gs->pdf_font) {
        n = bp_font_run_text(gs->pdf_font, s, len, fs, gs->char_space, gs->word_space,
                             out, cap, &d, &cut);
    } else {
        n = bp_pdf_str_to_utf8(s, len, out, cap);
    }
    if (text_truncated) *text_truncated = cut;
    /* Displacement along the writing direction: horizontal advances along +x
     * scaled by Tz; vertical advances along text-space y (normally negative:
     * w1y*Tfs + Tc + Tw per glyph) and is not scaled by Tz. */
    *advance = vertical ? d : d * gs->h_scale / 100;
    return n;
}

/* Push one span whose box is given in text-showing space: origin at the pen,
 * coordinates already scaled to text-space units (x includes Tz, y includes
 * Ts), mapped through text_to_norm = Tm x CTM. All four corners are mapped so
 * rotated or sheared text and CTMs still yield a tight axis-aligned box. */
static void bp_push_span_box(bp_span_vec *vec, const char *utf8, size_t ulen,
                             const bp_mat *text_to_norm, double x0, double y0,
                             double x1, double y1, double fs) {
    if (!utf8 || ulen == 0) return;
    double xs[4], ys[4];
    bp_mat_apply(*text_to_norm, x0, y0, &xs[0], &ys[0]);
    bp_mat_apply(*text_to_norm, x1, y0, &xs[1], &ys[1]);
    bp_mat_apply(*text_to_norm, x1, y1, &xs[2], &ys[2]);
    bp_mat_apply(*text_to_norm, x0, y1, &xs[3], &ys[3]);
    double minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for (int i = 1; i < 4; i++) {
        if (xs[i] < minx) minx = xs[i];
        if (xs[i] > maxx) maxx = xs[i];
        if (ys[i] < miny) miny = ys[i];
        if (ys[i] > maxy) maxy = ys[i];
    }
    bp_span_vec_push(vec, utf8, ulen, minx, miny, maxx, maxy, fs);
}

/* Box of a shown run in text-showing space, shared by Tj, ', ", TJ and the
 * Form XObject path (all of which funnel into bp_extract_stream_text).
 *   text_to_norm  Tm x CTM at the start of the show operation
 *   vertical      WMode 1 writing (the pen moves along y)
 *   lo, hi        extreme pen coordinates along the writing direction over
 *                 the run: starts and ends of every shown string, including
 *                 TJ numeric adjustments (lo <= 0 <= hi for a glyph run)
 *   fs            signed font size and rise Ts, both in text-space units
 * Horizontal glyphs sit on the baseline: for a positive fs, y in
 * [rise - 0.20 fs, rise + 0.85 fs].  A negative /Tfs mirrors the glyph in its
 * own space (advances also run the other way), so the band becomes
 * [rise - 0.85 |fs|, rise + 0.20 |fs|].
 * Vertical glyphs are centred on the column, x in [-0.50 |fs|, +0.50 |fs|],
 * and each glyph cell hangs from its vertical origin at the pen: with the
 * default /DW2 vy = 880 the origin is at pen - 0.88 fs and the cell extends
 * one em along +y * fs, giving [pen - 0.88 fs, pen + 0.12 fs] for fs > 0 and
 * [pen - 0.12 |fs|, pen + 0.88 |fs|] for fs < 0. The final pen sits one glyph
 * step past the last glyph's origin, so the far edge of the last cell is at
 * the end-of-run pen shifted by the trailing offset (downward writing) or
 * the leading offset (upward writing); both offsets flip sign with fs. */
static void bp_run_box_local(bool vertical, double lo, double hi, double fs, double rise,
                             double *x0, double *y0, double *x1, double *y1) {
    /* Signed fs: a negative /Tfs mirrors glyphs in their own space while the
     * pen advance carries the same sign.  Boxes are returned ordered. */
    double mag = fabs(fs);
    bool flipped = fs < 0.0;
    if (!vertical) {
        *x0 = lo < hi ? lo : hi;
        *x1 = lo < hi ? hi : lo;
        if (flipped) {
            *y0 = rise - 0.85 * mag;
            *y1 = rise + 0.20 * mag;
        } else {
            *y0 = rise - 0.20 * mag;
            *y1 = rise + 0.85 * mag;
        }
    } else {
        *x0 = -0.50 * mag;
        *x1 = 0.50 * mag;
        /* Offset of the extreme-pen band from the glyph-origin cell: downward
         * writing (w1y < 0) uses the trailing edge at +0.12 fs, upward
         * writing (w1y > 0) the leading edge at -0.88 fs; a negative fs
         * mirrors the cell, swapping those offsets to +0.88 and -0.12. */
        double off = hi <= 0.0 ? (flipped ? 0.88 : 0.12)
                               : (flipped ? -0.12 : -0.88);
        *y0 = lo + off * mag + rise;
        *y1 = hi + off * mag + rise;
    }
}

static void bp_push_run_box(bp_span_vec *vec, const char *utf8, size_t ulen,
                            const bp_mat *text_to_norm, bool vertical, double lo, double hi,
                            double fs, double rise) {
    if (!utf8 || ulen == 0) return;
    double x0, y0, x1, y1;
    bp_run_box_local(vertical, lo, hi, fs, rise, &x0, &y0, &x1, &y1);
    bp_push_span_box(vec, utf8, ulen, text_to_norm, x0, y0, x1, y1, fabs(fs));
}

#define BP_TEXT_MAX_FORMS BP_EXTRACT_BUDGET_FORMS
#define BP_TEXT_MAX_OPS   BP_EXTRACT_BUDGET_OPS
#define BP_TEXT_MAX_SPANS BP_EXTRACT_BUDGET_RUNS
#define BP_TEXT_RUN_BYTES BP_EXTRACT_BUDGET_RUN_TEXT
#define BP_TEXT_NO_TEXT_CACHE 64

/* ---- Marked-content /ActualText replacement ----
 * A marked-content sequence with /ActualText replaces everything it encloses:
 * the enclosed text and graphics are not emitted, and the replacement string
 * is emitted once when the sequence closes. An outer replacement shadows any
 * nested one. Geometry is accumulated from the enclosed glyph cells and
 * painted path bounds; the quad path also keeps the affine frame of the first
 * ornament so a rotated replacement keeps oriented corners. */
#define BP_ACTUAL_DEPTH 256

typedef struct bp_actual_geom {
    bool has;                  /* at least one point captured */
    double x0, y0, x1, y1;     /* normalized axis-aligned bounds */
    bool framed;               /* affine frame below is invertible */
    double fx, fy;             /* frame origin in normalized page coords */
    double ux, uy, vx, vy;     /* frame axes: origin + a*u + b*v */
    double i00, i01, i10, i11; /* inverse of [u v] for projecting points */
    double a0, b0, a1, b1;     /* captured bounds in frame coordinates */
} bp_actual_geom;

typedef struct bp_actual_frame {
    bool owner;                /* replacement emitted when this frame closes */
    char *text;                /* decoded replacement (owner only; may be empty) */
    size_t text_len;
    uint32_t cp_count;
    double font_size;
    bool vertical;
    bool has_text_font;        /* a shown run supplied font_size/vertical */
    bool text_frame;           /* quad orientation came from a shown run */
    bp_actual_geom geom;
    double fb_x[4], fb_y[4];   /* cell used when the sequence has no geometry */
} bp_actual_frame;

typedef struct bp_text_ctx bp_text_ctx;

/* ---- Character-quad sink (bp_extract_char_quads) ----
 * One cluster per decoded character code. `text` stores the clusters'
 * UTF-8 back to back; each quad records its byte slice. The span and quad
 * paths share the operator walk and font decoder but have separate outputs,
 * so the existing span extraction, word merge and search cache are untouched. */
typedef struct bp_char_sink {
    bp_char_quad *quads;
    int len;
    int cap;
    char *text;
    size_t text_len;
    size_t text_cap;
    uint32_t flags;        /* BP_EXTRACT_FLAG_CLUSTERS / _TEXT / _ALLOC */
} bp_char_sink;

typedef struct bp_chars_ctx {
    bp_char_sink *sink;
    bp_mat tm_norm;        /* Tm x CTM at the start of the shown string */
    double fs;             /* effective absolute font size */
    double fs_signed;      /* signed /Tfs: negative mirrors the cell bands */
    double th;             /* Tz / 100 */
    double rise;           /* Ts in text space */
    bool vertical;
    double pen_x, pen_y;   /* local pen after emitted clusters; x is Tz-scaled */
    bp_text_ctx *tctx;     /* active /ActualText owner, if any */
    bool captured;         /* this run fed the owner's geometry */
} bp_chars_ctx;

struct bp_text_ctx {
    int forms_visited;
    int ops_seen;
    int runs_seen;         /* shown strings/runs in quad mode (span mode uses vec->len) */
    bool budget_hit;
    uint32_t flags;        /* BP_EXTRACT_FLAG_* hit by the shared walk */
    bp_char_sink *chars;   /* NULL: span extraction; non-NULL: quad extraction */
    int no_text_forms[BP_TEXT_NO_TEXT_CACHE];
    int n_no_text;
    bp_actual_frame actual[BP_ACTUAL_DEPTH];
    int actual_len;        /* BMC/BDC frames open in the current stream */
    int actual_owner;      /* index of the active replacement frame, or -1 */
    int actual_extra;      /* BMC/BDC frames beyond BP_ACTUAL_DEPTH */
    unsigned long long content_seq; /* text/path/image activity (Form cache guard) */
};

static void bp_text_budget_hit(bp_text_ctx *tctx, uint32_t flag) {
    tctx->flags |= flag;
    tctx->budget_hit = true;
}

/* ---- /ActualText decoding and geometry helpers ---- */

/* ActualText is a PDF text string: UTF-16BE with a BOM, UTF-8 with a BOM
 * (PDF 2.0), or PDFDocEncoding. Unlike a font's ToUnicode text, its whitespace
 * (notably the line feed KiCad writes into <0A>) must be kept verbatim. */
static uint32_t bp_pdfdoc_cp(uint8_t c) {
    static const uint16_t low[8] = {
        0x02D8, 0x02C7, 0x02C6, 0x02D9, 0x02DD, 0x02DB, 0x02DA, 0x02DC
    };
    static const uint16_t high[31] = {
        0x2022, 0x2020, 0x2021, 0x2026, 0x2014, 0x2013, 0x0192, 0x2044,
        0x2039, 0x203A, 0x2212, 0x2030, 0x201E, 0x201C, 0x201D, 0x2018,
        0x2019, 0x201A, 0x2122, 0xFB01, 0xFB02, 0x0141, 0x0152, 0x0160,
        0x0178, 0x017D, 0x0131, 0x0142, 0x0153, 0x0161, 0x017E
    };
    if (c >= 0x18 && c <= 0x1F) return low[c - 0x18];
    if (c >= 0x80 && c <= 0x9E) return high[c - 0x80];
    if (c == 0x7F || c == 0x9F || c == 0xAD) return 0xFFFD;
    if (c == 0xA0) return 0x20AC;
    return c;
}

static void bp_actual_put_utf8(char *dst, size_t *n, uint32_t cp) {
    if (cp < 0x80) {
        dst[(*n)++] = (char)cp;
    } else if (cp < 0x800) {
        dst[(*n)++] = (char)(0xC0 | (cp >> 6));
        dst[(*n)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        dst[(*n)++] = (char)(0xE0 | (cp >> 12));
        dst[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[(*n)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        dst[(*n)++] = (char)(0xF0 | (cp >> 18));
        dst[(*n)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        dst[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[(*n)++] = (char)(0x80 | (cp & 0x3F));
    }
}

static void bp_actual_append_cp(char *dst, size_t *n, uint32_t cp) {
    if (cp == 0) return;                       /* C strings cannot carry NUL */
    if (cp < 0x20 && cp != '\t' && cp != '\n' && cp != '\r') return;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    bp_actual_put_utf8(dst, n, cp);
}

static size_t bp_actual_decode_utf8(const uint8_t *s, size_t len, char *dst, size_t n) {
    size_t i = 0;
    while (i < len) {
        uint8_t c = s[i];
        uint32_t cp = 0xFFFD;
        size_t take = 1;
        if (c < 0x80) {
            cp = c;
        } else if (c >= 0xC2 && c <= 0xDF && i + 1 < len &&
                   (s[i + 1] & 0xC0) == 0x80) {
            cp = ((uint32_t)(c & 0x1F) << 6) | (s[i + 1] & 0x3F);
            take = 2;
        } else if (c >= 0xE0 && c <= 0xEF && i + 2 < len &&
                   (s[i + 1] & 0xC0) == 0x80 && (s[i + 2] & 0xC0) == 0x80) {
            uint32_t v = ((uint32_t)(c & 0x0F) << 12) |
                         ((uint32_t)(s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
            if (v >= 0x800 && !(v >= 0xD800 && v <= 0xDFFF)) { cp = v; take = 3; }
        } else if (c >= 0xF0 && c <= 0xF4 && i + 3 < len &&
                   (s[i + 1] & 0xC0) == 0x80 && (s[i + 2] & 0xC0) == 0x80 &&
                   (s[i + 3] & 0xC0) == 0x80) {
            uint32_t v = ((uint32_t)(c & 0x07) << 18) |
                         ((uint32_t)(s[i + 1] & 0x3F) << 12) |
                         ((uint32_t)(s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F);
            if (v >= 0x10000 && v <= 0x10FFFF) { cp = v; take = 4; }
        }
        bp_actual_append_cp(dst, &n, cp);
        i += take;
    }
    return n;
}

/* Decode a PDF string value into UTF-8. Returns false only on allocation
 * failure; a valid but empty text string yields *out_len == 0 and true. */
static bool bp_actual_decode(const bp_val *v, char **out, size_t *out_len) {
    *out = NULL;
    *out_len = 0;
    if (!v || v->type != BP_VAL_STR) return false;
    const uint8_t *s = (const uint8_t *)v->u.str.s;
    size_t slen = v->u.str.len;
    if (slen > (SIZE_MAX - 16u) / 3u) return false;
    char *dst = (char *)malloc(slen * 3u + 16u);
    if (!dst) return false;
    size_t n = 0;
    if (slen >= 2 && s[0] == 0xFE && s[1] == 0xFF) {
        for (size_t i = 2; i < slen;) {
            uint32_t cp;
            if (i + 1 >= slen) { cp = 0xFFFD; i++; }
            else {
                cp = ((uint32_t)s[i] << 8) | s[i + 1];
                i += 2;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (i + 1 < slen) {
                        uint32_t lo = ((uint32_t)s[i] << 8) | s[i + 1];
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                            i += 2;
                        } else cp = 0xFFFD;
                    } else cp = 0xFFFD;
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) cp = 0xFFFD;
            }
            bp_actual_append_cp(dst, &n, cp);
        }
    } else if (slen >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF) {
        n = bp_actual_decode_utf8(s + 3, slen - 3, dst, n);
    } else {
        for (size_t i = 0; i < slen; i++) {
            bp_actual_append_cp(dst, &n, bp_pdfdoc_cp(s[i]));
        }
    }
    dst[n] = '\0';
    *out = dst;
    *out_len = n;
    return true;
}

static uint32_t bp_actual_cp_count(const char *s, size_t len) {
    uint32_t n = 0;
    for (size_t i = 0; i < len; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) n++;
    }
    return n;
}

static void bp_actual_geom_add(bp_actual_geom *g, double x, double y);

/* Install an affine frame for the oriented replacement quad. Geometry that
 * was already collected (for example a path painted before the first text
 * run) is re-projected from its page-space bounds. */
static void bp_actual_geom_set_frame(bp_actual_geom *g, const bp_mat *m) {
    double det = m->a * m->d - m->b * m->c;
    if (fabs(det) < 1e-300) {
        g->framed = false;
        return;
    }
    g->fx = m->e; g->fy = m->f;
    g->ux = m->a; g->uy = m->b;
    g->vx = m->c; g->vy = m->d;
    double id = 1.0 / det;
    g->i00 =  m->d * id;
    g->i01 = -m->c * id;
    g->i10 = -m->b * id;
    g->i11 =  m->a * id;
    g->framed = true;
    if (g->has) {
        double x[4] = {g->x0, g->x1, g->x1, g->x0};
        double y[4] = {g->y0, g->y0, g->y1, g->y1};
        g->has = false;
        for (int k = 0; k < 4; k++) bp_actual_geom_add(g, x[k], y[k]);
    }
}

static void bp_actual_geom_init(bp_actual_geom *g, const bp_mat *m) {
    memset(g, 0, sizeof(*g));
    bp_actual_geom_set_frame(g, m);
}

static void bp_actual_geom_add(bp_actual_geom *g, double x, double y) {
    if (!g->has) {
        g->has = true;
        g->x0 = g->x1 = x;
        g->y0 = g->y1 = y;
        if (g->framed) {
            double dx = x - g->fx, dy = y - g->fy;
            g->a0 = g->a1 = g->i00 * dx + g->i01 * dy;
            g->b0 = g->b1 = g->i10 * dx + g->i11 * dy;
        }
        return;
    }
    if (x < g->x0) g->x0 = x;
    if (x > g->x1) g->x1 = x;
    if (y < g->y0) g->y0 = y;
    if (y > g->y1) g->y1 = y;
    if (g->framed) {
        double dx = x - g->fx, dy = y - g->fy;
        double a = g->i00 * dx + g->i01 * dy;
        double b = g->i10 * dx + g->i11 * dy;
        if (a < g->a0) g->a0 = a;
        if (a > g->a1) g->a1 = a;
        if (b < g->b0) g->b0 = b;
        if (b > g->b1) g->b1 = b;
    }
}

static void bp_actual_geom_add_quad(bp_actual_geom *g, const double *x, const double *y) {
    for (int k = 0; k < 4; k++) bp_actual_geom_add(g, x[k], y[k]);
}

/* A replacement sequence with no drawn content still has a position: the
 * text pen at the opening BDC, with the cell of one half-em character.
 * fs is signed: a negative /Tfs puts that half-em cell on the other side of
 * the pen and mirrors its band, matching what a shown glyph would occupy. */
static void bp_actual_fallback_cell(const bp_mat *m, bool vertical, double fs, double th,
                                    double rise, double fx[4], double fy[4]) {
    double lo, hi;
    if (!vertical) {
        lo = 0.0;
        hi = 0.5 * fs * th;
    } else {
        double step = -fs;         /* one default downward /DW2 step at this size */
        lo = step < 0.0 ? step : 0.0;
        hi = step > 0.0 ? step : 0.0;
    }
    double x0, y0, x1, y1;
    bp_run_box_local(vertical, lo, hi, fs, rise, &x0, &y0, &x1, &y1);
    const double lx[4] = {x0, x1, x1, x0};
    const double ly[4] = {y1, y1, y0, y0};
    for (int k = 0; k < 4; k++) bp_mat_apply(*m, lx[k], ly[k], &fx[k], &fy[k]);
}

static void bp_actual_frame_init(bp_actual_frame *f, const bp_mat *text_to_norm,
                                 bool vertical, double fs, double th, double rise) {
    /* fs is signed for the fallback cell; the frame reports |fs|. */
    memset(f, 0, sizeof(*f));
    f->font_size = fabs(fs);
    f->vertical = vertical;
    bp_actual_geom_init(&f->geom, text_to_norm);
    bp_actual_fallback_cell(text_to_norm, vertical, fs, th, rise, f->fb_x, f->fb_y);
}

/* The first shown run fixes the replacement's text-space frame. BDC may have
 * opened before BT/Tm, so the frame captured at BDC is only a provisional
 * page/text-state frame; graphic-only sequences keep using page axes. */
static void bp_actual_note_text_frame(bp_text_ctx *tctx, const bp_mat *m) {
    if (tctx->actual_owner < 0) return;
    bp_actual_frame *f = &tctx->actual[tctx->actual_owner];
    if (f->text_frame) return;
    f->text_frame = true;
    bp_actual_geom_set_frame(&f->geom, m);
}

/* Append one decoded cluster and its oriented cell quad to the sink. Budgets
 * are checked before growing either array, so an aborted append never leaves a
 * partial cluster: sink->text and sink->quads always describe the same prefix. */
static bool bp_chars_append_cell(bp_char_sink *s, const char *utf8, size_t utf8_len,
                                 uint32_t codepoint_count, const double qx[4],
                                 const double qy[4], double fs, bool vertical) {
    if (!utf8 || utf8_len == 0) return true;
    if (s->len >= (int)BP_EXTRACT_BUDGET_CLUSTERS) {
        s->flags |= BP_EXTRACT_FLAG_CLUSTERS;
        return false;
    }
    if (s->text_len > BP_EXTRACT_BUDGET_TEXT_BYTES ||
        utf8_len > (size_t)BP_EXTRACT_BUDGET_TEXT_BYTES - s->text_len) {
        s->flags |= BP_EXTRACT_FLAG_TEXT;
        return false;
    }
    if (s->len >= s->cap) {
        int nc = s->cap ? s->cap * 2 : 64;
        if ((unsigned)nc > BP_EXTRACT_BUDGET_CLUSTERS) nc = (int)BP_EXTRACT_BUDGET_CLUSTERS;
        bp_char_quad *nq = (bp_char_quad *)realloc(s->quads, (size_t)nc * sizeof(*nq));
        if (!nq) { s->flags |= BP_EXTRACT_FLAG_ALLOC; return false; }
        s->quads = nq;
        s->cap = nc;
    }
    size_t need = s->text_len + utf8_len + 1u;
    if (need > s->text_cap) {
        size_t nc = s->text_cap ? s->text_cap * 2u : 4096u;
        while (nc < need) nc *= 2u;
        if (nc > (size_t)BP_EXTRACT_BUDGET_TEXT_BYTES + 1u) {
            nc = (size_t)BP_EXTRACT_BUDGET_TEXT_BYTES + 1u;
        }
        char *nt = (char *)realloc(s->text, nc);
        if (!nt) { s->flags |= BP_EXTRACT_FLAG_ALLOC; return false; }
        s->text = nt;
        s->text_cap = nc;
    }

    bp_char_quad *q = &s->quads[s->len];
    memset(q, 0, sizeof(*q));
    for (int k = 0; k < 4; k++) {
        q->x[k] = bp_clampd(qx[k], 0.0, 1.0);
        q->y[k] = bp_clampd(qy[k], 0.0, 1.0);
    }
    q->x0 = q->x[0]; q->x1 = q->x[0];
    q->y0 = q->y[0]; q->y1 = q->y[0];
    for (int k = 1; k < 4; k++) {
        if (q->x[k] < q->x0) q->x0 = q->x[k];
        if (q->x[k] > q->x1) q->x1 = q->x[k];
        if (q->y[k] < q->y0) q->y0 = q->y[k];
        if (q->y[k] > q->y1) q->y1 = q->y[k];
    }
    q->font_size = fs;
    q->text_start = (uint32_t)s->text_len;
    q->text_len = (uint32_t)utf8_len;
    q->codepoint_count = codepoint_count;
    q->flags = (vertical ? BP_CHAR_FLAG_VERTICAL : 0u) |
               (codepoint_count > 1 ? BP_CHAR_FLAG_LIGATURE : 0u);
    q->writing_mode = vertical ? 1u : 0u;

    memcpy(s->text + s->text_len, utf8, utf8_len);
    s->text_len += utf8_len;
    s->text[s->text_len] = '\0';
    s->len++;
    return true;
}

static bool bp_chars_emit(void *vctx, const char *utf8, size_t utf8_len,
                          uint32_t codepoint_count, uint32_t code, double advance) {
    (void)code;
    bp_chars_ctx *ctx = (bp_chars_ctx *)vctx;
    if (!utf8 || utf8_len == 0) return true;

    /* Text cell in local text-showing space. The four corners are the local
     * TL, TR, BR, BL of the cell; after mapping they stay with the glyph when
     * Tm, CTM or the page /Rotate turns it.  A negative /Tfs mirrors the cell
     * bands in the glyph's own space, exactly as bp_run_box_local() does. */
    double xmin, xmax, ymin, ymax;
    bool flipped = ctx->fs_signed < 0.0;
    if (!ctx->vertical) {
        double dx = advance * ctx->th;
        double x2 = ctx->pen_x + dx;
        xmin = ctx->pen_x < x2 ? ctx->pen_x : x2;
        xmax = ctx->pen_x > x2 ? ctx->pen_x : x2;
        if (flipped) {          /* ascent below the baseline rise, descent above */
            ymin = ctx->rise - 0.85 * ctx->fs;
            ymax = ctx->rise + 0.20 * ctx->fs;
        } else {
            ymin = ctx->rise - 0.20 * ctx->fs;
            ymax = ctx->rise + 0.85 * ctx->fs;
        }
        ctx->pen_x = x2;
    } else {
        double xa = -0.50 * ctx->fs * ctx->th, xb = 0.50 * ctx->fs * ctx->th;
        xmin = xa < xb ? xa : xb;
        xmax = xa > xb ? xa : xb;
        double off = advance <= 0.0
                         ? (flipped ? 0.88 : 0.12)   /* downward (w1y < 0) */
                         : (flipped ? -0.12 : -0.88); /* upward */
        if (advance <= 0.0) { /* downward: cell hangs below the pen */
            ymin = ctx->pen_y + advance + off * ctx->fs + ctx->rise;
            ymax = ctx->pen_y + off * ctx->fs + ctx->rise;
        } else {              /* upward: cell rises above the pen */
            ymin = ctx->pen_y + off * ctx->fs + ctx->rise;
            ymax = ctx->pen_y + advance + off * ctx->fs + ctx->rise;
        }
        ctx->pen_y += advance;
    }

    const double lx[4] = {xmin, xmax, xmax, xmin};
    const double ly[4] = {ymax, ymax, ymin, ymin};
    double qx[4], qy[4];
    for (int k = 0; k < 4; k++) {
        bp_mat_apply(ctx->tm_norm, lx[k], ly[k], &qx[k], &qy[k]);
    }

    /* Inside /ActualText this cell is geometry of the replacement, not a
     * cluster of its own. Budgets therefore count emitted clusters only. */
    if (ctx->tctx && ctx->tctx->chars && ctx->tctx->actual_owner >= 0) {
        bp_actual_geom_add_quad(&ctx->tctx->actual[ctx->tctx->actual_owner].geom, qx, qy);
        ctx->captured = true;
        return true;
    }
    return bp_chars_append_cell(ctx->sink, utf8, utf8_len, codepoint_count, qx, qy,
                                ctx->fs, ctx->vertical);
}

/* Capture the cell box of one shown run (Tj/TJ) as geometry of the active
 * /ActualText replacement. ulen is irrelevant: even undecodable glyphs draw
 * and therefore contribute their cells. */
static void bp_actual_capture_run(bp_text_ctx *tctx, const bp_mat *text_to_norm,
                                  bool vertical, double lo, double hi, double fs,
                                  double rise) {
    if (tctx->actual_owner < 0) return;
    bp_actual_frame *f = &tctx->actual[tctx->actual_owner];
    if (!f->has_text_font) {
        /* BDC commonly opens before BT/Tf; take size and writing mode from
         * the first shown run rather than the stale default font at BDC.
         * fs is signed for the cell geometry; the reported size stays abs. */
        f->font_size = fabs(fs);
        f->vertical = vertical;
        f->has_text_font = true;
    }
    bp_actual_note_text_frame(tctx, text_to_norm);
    double x0, y0, x1, y1;
    bp_run_box_local(vertical, lo, hi, fs, rise, &x0, &y0, &x1, &y1);
    const double lx[4] = {x0, x1, x1, x0};
    const double ly[4] = {y1, y1, y0, y0};
    double qx[4], qy[4];
    for (int k = 0; k < 4; k++) bp_mat_apply(*text_to_norm, lx[k], ly[k], &qx[k], &qy[k]);
    bp_actual_geom_add_quad(&f->geom, qx, qy);
}

static void bp_actual_capture_box(bp_text_ctx *tctx, double x0, double y0,
                                  double x1, double y1) {
    if (tctx->actual_owner < 0) return;
    const double x[4] = {x0, x1, x1, x0};
    const double y[4] = {y0, y0, y1, y1};
    bp_actual_geom_add_quad(&tctx->actual[tctx->actual_owner].geom, x, y);
}

/* Decode one shown string into clusters and move the text matrix by the whole
 * run's advance, exactly as the span path does. Returns false only when the
 * sink aborted (its flags say why); the caller then stops the walk. */
static bool bp_chars_run_string(bp_text_ctx *tctx, bp_gstate *gs,
                                const uint8_t *s, size_t len) {
    if (len == 0) return true;
    bp_char_sink *sink = tctx->chars;
    /* A visible negative /Tfs (paired with negative /Tz on some pages, e.g.
     * "-14.944 Tf -100 Tz") flips the glyph advance direction in text space.
     * Keep the signed size for advances and the absolute one for cell height. */
    double fs_abs = fabs(gs->font_size) > 1e-6 ? fabs(gs->font_size) : 12.0;
    double fs = fabs(gs->font_size) > 1e-6 ? gs->font_size : 12.0;
    bp_chars_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sink = sink;
    ctx.tctx = tctx;
    ctx.tm_norm = bp_mat_mul(gs->tm, gs->ctm);
    ctx.fs = fs_abs;
    ctx.fs_signed = fs;
    ctx.th = gs->h_scale / 100.0;
    ctx.rise = gs->text_rise;
    ctx.vertical = bp_font_vertical(gs->pdf_font) ? true : false;
    if (tctx->actual_owner >= 0) {
        bp_actual_frame *af = &tctx->actual[tctx->actual_owner];
        if (!af->has_text_font) {
            af->font_size = fs_abs;
            af->vertical = ctx.vertical;
            af->has_text_font = true;
        }
        bp_actual_note_text_frame(tctx, &ctx.tm_norm);
    }

    bool complete = true;
    double total_advance = 0.0;
    if (gs->pdf_font) {
        complete = bp_font_walk_glyphs(gs->pdf_font, s, len, fs, gs->char_space, gs->word_space,
                                       bp_chars_emit, &ctx, &total_advance);
    } else {
        /* No decodable font (Type 3 or unresolved): same raw-byte fallback as
         * bp_extract_run(), one cluster per printable byte and half an em
         * of advance. */
        for (size_t i = 0; i < len; i++) {
            char ubuf[8];
            size_t n = bp_pdf_str_to_utf8(s + i, 1, ubuf, sizeof(ubuf));
            double adv = 0.5 * fs; /* fs is signed here */
            total_advance += adv;
            if (n == 0) { ctx.pen_x += adv * ctx.th; continue; }
            if (!bp_chars_emit(&ctx, ubuf, n, 1, s[i], adv)) {
                complete = false;
                break;
            }
        }
    }
    if (tctx->actual_owner >= 0 && !ctx.captured) {
        /* The font produced no cluster (unresolved glyphs), but the shown
         * string still occupies a cell inside the replacement. */
        bp_actual_capture_run(tctx, &ctx.tm_norm, ctx.vertical,
                              total_advance < 0.0 ? total_advance : 0.0,
                              total_advance > 0.0 ? total_advance : 0.0,
                              fs, ctx.rise);
    }
    if (total_advance != 0.0) {
        bp_mat adv = ctx.vertical
                         ? (bp_mat){1.0, 0.0, 0.0, 1.0, 0.0, total_advance}
                         : (bp_mat){1.0, 0.0, 0.0, 1.0, total_advance * ctx.th, 0.0};
        gs->tm = bp_mat_mul(adv, gs->tm);
    }
    return complete;
}

static bool bp_text_form_known_empty(const bp_text_ctx *tctx, int obj_num) {
    if (obj_num <= 0) return false;
    for (int i = 0; i < tctx->n_no_text; i++) {
        if (tctx->no_text_forms[i] == obj_num) return true;
    }
    return false;
}

static void bp_text_form_mark_empty(bp_text_ctx *tctx, int obj_num) {
    if (obj_num <= 0 || tctx->n_no_text >= BP_TEXT_NO_TEXT_CACHE) return;
    if (!bp_text_form_known_empty(tctx, obj_num)) {
        tctx->no_text_forms[tctx->n_no_text++] = obj_num;
    }
}

/* ---- Marked-content operator helpers ---- */

/* Resolve the property list of BDC/DP to its /ActualText value. The operand
 * is either an inline dictionary or a name in the current /Properties
 * resource subdictionary. Returns NULL when there is no valid string. */
static const bp_val *bp_actual_value(bp_doc *doc, bp_arena *arena, bp_res_cache *rc,
                                     const bp_val *resources, const bp_tok_buf *tb,
                                     const bp_op_val *prop) {
    if (!prop) return NULL;
    const bp_val *dict = NULL;
    if (prop->kind == TOK_DICT) {
        if (tb && tb->str_buf && prop->u.str.len > 0) {
            size_t pos = 0;
            bp_val *v = bp_parse_obj_at(doc, arena, tb->str_buf + prop->u.str.off,
                                        prop->u.str.len, &pos);
            if (v && v->type == BP_VAL_DICT) dict = v;
        }
    } else if (prop->kind == TOK_NAME) {
        bp_val *v = bp_res_lookup(rc, doc, arena, resources, "Properties",
                                  bp_op_name(tb, prop));
        if (v) {
            v = bp_resolve(doc, arena, v);
            if (v && v->type == BP_VAL_DICT) dict = v;
        }
    }
    if (!dict) return NULL;
    const bp_val *av = bp_dict_get_resolved(doc, arena, dict, "ActualText");
    return (av && av->type == BP_VAL_STR) ? av : NULL;
}

/* Emit a completed replacement frame. Empty /ActualText suppresses its
 * content and emits nothing; a non-empty one becomes one span (or, in quad
 * mode, one cluster that expands to its Unicode scalars). */
static void bp_actual_emit_frame(bp_text_ctx *tctx, bp_span_vec *vec,
                                 bp_actual_frame *f) {
    if (!f->owner || f->text_len == 0 || !f->text) return;
    bp_actual_geom *g = &f->geom;
    bool used_fallback = !g->has;
    if (used_fallback) bp_actual_geom_add_quad(g, f->fb_x, f->fb_y);

    if (tctx->chars) {
        double qx[4], qy[4];
        if (g->framed && (f->text_frame || used_fallback)) {
            /* Frame v follows local +y (up in PDF text space), so the
             * projected top edge is b1 and the bottom edge is b0. */
            const double aa[4] = {g->a0, g->a1, g->a1, g->a0};
            const double bb[4] = {g->b1, g->b1, g->b0, g->b0};
            for (int k = 0; k < 4; k++) {
                qx[k] = g->fx + aa[k] * g->ux + bb[k] * g->vx;
                qy[k] = g->fy + aa[k] * g->uy + bb[k] * g->vy;
            }
        } else {
            const double ax[4] = {g->x0, g->x1, g->x1, g->x0};
            const double ay[4] = {g->y0, g->y0, g->y1, g->y1};
            memcpy(qx, ax, sizeof(qx));
            memcpy(qy, ay, sizeof(qy));
        }
        if (!bp_chars_append_cell(tctx->chars, f->text, f->text_len, f->cp_count,
                                  qx, qy, f->font_size, f->vertical)) {
            tctx->budget_hit = true;
        }
    } else {
        if (vec->len >= (int)BP_TEXT_MAX_SPANS) {
            bp_text_budget_hit(tctx, BP_EXTRACT_FLAG_RUNS);
            return;
        }
        bp_span_vec_push(vec, f->text, f->text_len, g->x0, g->y0, g->x1, g->y1,
                         f->font_size);
        if (vec->failed) bp_text_budget_hit(tctx, BP_EXTRACT_FLAG_ALLOC);
    }
}

static void bp_actual_push(bp_text_ctx *tctx, bp_doc *doc, bp_arena *arena,
                           bp_res_cache *rc, const bp_val *resources,
                           const bp_tok_buf *tb, const bp_op_val *prop,
                           const bp_gstate *gs) {
    if (tctx->actual_extra > 0) {
        tctx->actual_extra++;
        return;
    }
    if (tctx->actual_len >= BP_ACTUAL_DEPTH) {
        tctx->actual_extra = 1;
        return;
    }
    bp_actual_frame *f = &tctx->actual[tctx->actual_len++];
    /* Signed size orients the fallback cell; the frame stores |fs|. */
    double fs = fabs(gs->font_size) > 1e-6 ? gs->font_size : 12.0;
    bool vertical = bp_font_vertical(gs->pdf_font) ? true : false;
    bp_mat tn = bp_mat_mul(gs->tm, gs->ctm);
    bp_actual_frame_init(f, &tn, vertical, fs, gs->h_scale / 100.0, gs->text_rise);

    /* An enclosing replacement already covers this sequence, including any
     * nested /ActualText of its own. */
    if (tctx->actual_owner >= 0) return;
    const bp_val *av = bp_actual_value(doc, arena, rc, resources, tb, prop);
    if (!av) return;
    char *txt = NULL;
    size_t tlen = 0;
    if (!bp_actual_decode(av, &txt, &tlen)) {
        bp_text_budget_hit(tctx, BP_EXTRACT_FLAG_ALLOC);
        return;
    }
    f->owner = true;
    f->text = txt;
    f->text_len = tlen;
    f->cp_count = bp_actual_cp_count(txt, tlen);
    tctx->actual_owner = tctx->actual_len - 1;
}

static void bp_actual_pop(bp_text_ctx *tctx, bp_span_vec *vec, bool emit) {
    if (tctx->actual_extra > 0) {
        tctx->actual_extra--;
        return;
    }
    if (tctx->actual_len <= 0) return;
    int idx = tctx->actual_len - 1;
    bp_actual_frame *f = &tctx->actual[idx];
    if (tctx->actual_owner == idx) {
        if (emit && !tctx->budget_hit) bp_actual_emit_frame(tctx, vec, f);
        tctx->actual_owner = -1;
    }
    free(f->text);
    f->text = NULL;
    f->text_len = 0;
    tctx->actual_len--;
}

/* DP marks a point rather than a sequence. With no enclosing replacement its
 * /ActualText is emitted at once, using the same cell fallback as an empty
 * BDC...EMC. MP has no property list and is ignored. */
static void bp_actual_point(bp_text_ctx *tctx, bp_span_vec *vec, bp_doc *doc,
                            bp_arena *arena, bp_res_cache *rc, const bp_val *resources,
                            const bp_tok_buf *tb, const bp_op_val *prop,
                            const bp_gstate *gs) {
    if (tctx->actual_owner >= 0) return;
    const bp_val *av = bp_actual_value(doc, arena, rc, resources, tb, prop);
    if (!av) return;
    char *txt = NULL;
    size_t tlen = 0;
    if (!bp_actual_decode(av, &txt, &tlen)) {
        bp_text_budget_hit(tctx, BP_EXTRACT_FLAG_ALLOC);
        return;
    }
    if (tlen == 0) { free(txt); return; }
    bp_actual_frame f;
    /* Signed size orients the fallback cell; the frame stores |fs|. */
    double fs = fabs(gs->font_size) > 1e-6 ? gs->font_size : 12.0;
    bool vertical = bp_font_vertical(gs->pdf_font) ? true : false;
    bp_mat tn = bp_mat_mul(gs->tm, gs->ctm);
    bp_actual_frame_init(&f, &tn, vertical, fs, gs->h_scale / 100.0, gs->text_rise);
    f.owner = true;
    f.text = txt;
    f.text_len = tlen;
    f.cp_count = bp_actual_cp_count(txt, tlen);
    bp_actual_emit_frame(tctx, vec, &f);
    free(txt);
}

/* ---- Path bounds for graphic-only replacements ----
 * ActualText is also used for outlined text and plotted vector strokes. Keep
 * the current path's bounds in normalized page space so a paint inside the
 * sequence gives the replacement a real box. Curves use their control-point
 * hull, which is tight enough for a highlight and exact for line/rectangle
 * paths. */
typedef struct bp_actual_path {
    bool has;
    double x0, y0, x1, y1;
} bp_actual_path;

static void bp_actual_path_xy(bp_actual_path *pb, const bp_mat *ctm, double x, double y) {
    double nx, ny;
    bp_mat_apply(*ctm, x, y, &nx, &ny);
    if (!pb->has) {
        pb->has = true;
        pb->x0 = pb->x1 = nx;
        pb->y0 = pb->y1 = ny;
        return;
    }
    if (nx < pb->x0) pb->x0 = nx;
    if (nx > pb->x1) pb->x1 = nx;
    if (ny < pb->y0) pb->y0 = ny;
    if (ny > pb->y1) pb->y1 = ny;
}

static void bp_actual_path_pair(bp_actual_path *pb, const bp_mat *ctm,
                                const bp_op_val *ops, int n_ops, int first) {
    bp_actual_path_xy(pb, ctm, bp_op_num(ops, n_ops, first, 0.0),
                      bp_op_num(ops, n_ops, first + 1, 0.0));
}

static bool bp_stream_has_marked_props(const uint8_t *d, size_t n) {
    for (size_t i = 0; i + 3 <= n; i++) {
        if (d[i] == 'B' && d[i + 1] == 'D' && d[i + 2] == 'C') return true;
        if (d[i] == 'D' && d[i + 1] == 'P') return true;
    }
    return false;
}

/* PDF name equal to /ActualText after #xx unescaping. Other marked-content
 * properties (/Span <</MCID 0>>, /OC ...) never contribute replacement text,
 * so their streams must not pay for tracking every painted path point. */
static bool bp_stream_names_actualtext(const uint8_t *d, size_t n) {
    static const char want[] = "ActualText";
    for (size_t i = 0; i < n; i++) {
        if (d[i] != '/') continue;
        size_t p = i + 1, k = 0;
        while (p < n && !(bp_cc[d[p]] & BP_CC_STOP)) {
            uint8_t ch = d[p++];
            if (ch == '#' && p + 1 < n) {
                int h1 = bp_hex_val(d[p]), h2 = bp_hex_val(d[p + 1]);
                if (h1 >= 0 && h2 >= 0) { ch = (uint8_t)((h1 << 4) | h2); p += 2; }
            }
            if (k >= 10 || ch != (uint8_t)want[k]) { k = 11; break; }
            k++;
        }
        if (k == 10) return true;
    }
    return false;
}

/* A named property list can carry /ActualText in the page resources while
 * the stream itself only says /Span /P1 BDC. */
static bool bp_resources_name_actualtext(bp_doc *doc, bp_arena *arena,
                                         const bp_val *resources) {
    if (!resources || resources->type != BP_VAL_DICT) return false;
    bp_val *props = bp_dict_get_resolved(doc, arena, resources, "Properties");
    if (!props || props->type != BP_VAL_DICT) return false;
    for (int i = 0; i < props->u.dict.len; i++) {
        bp_val *v = bp_resolve(doc, arena, props->u.dict.kvs[i].val);
        if (v && v->type == BP_VAL_DICT && bp_dict_get(v, "ActualText")) return true;
    }
    return false;
}

/* Resources and names repeat for every text object while each /Tf resolves
 * the font dictionary again into a fresh arena copy. Remember successful
 * extraction fonts by (resources, name) so the structural fingerprint walk
 * only runs when a font is first seen in the stream. */
#define BP_TEXT_TF_CACHE 8
#define BP_TEXT_TF_NAME 256
typedef struct bp_text_tf_slot {
    const bp_val *resources;
    uint32_t hash;
    size_t len;
    bp_pdf_font *font;
    char name[BP_TEXT_TF_NAME];
} bp_text_tf_slot;

static inline uint32_t bp_text_tf_hash(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

/* Operator classes for the extraction walk: 0 = irrelevant to text, 1 = a
 * text/graphics operator the walk handles, 2 = path construction/painting
 * (only read while ActualText geometry tracking is on). One table lookup
 * skips the long painter operator set that dominates real page streams. */
static const uint8_t bp_extract_op_class[65536] = {
    [BP_OP1('q')] = 1, [BP_OP1('Q')] = 1, [BP_OP2('D','P')] = 1, [BP_OP2('M','P')] = 1,
    [BP_OP2('c','m')] = 1, [BP_OP2('B','T')] = 1, [BP_OP2('T','c')] = 1,
    [BP_OP2('T','w')] = 1, [BP_OP2('T','z')] = 1, [BP_OP2('T','L')] = 1,
    [BP_OP2('T','f')] = 1, [BP_OP2('T','s')] = 1, [BP_OP2('T','d')] = 1,
    [BP_OP2('T','D')] = 1, [BP_OP2('T','m')] = 1, [BP_OP2('T','*')] = 1,
    [BP_OP2('T','j')] = 1, [BP_OP1('\'')] = 1, [BP_OP1('"')] = 1,
    [BP_OP2('T','J')] = 1, [BP_OP2('D','o')] = 1, [BP_OP2('B','I')] = 1,
    [BP_OP1('m')] = 2, [BP_OP1('l')] = 2, [BP_OP1('c')] = 2, [BP_OP1('v')] = 2,
    [BP_OP1('y')] = 2, [BP_OP2('r','e')] = 2, [BP_OP1('f')] = 2, [BP_OP1('F')] = 2,
    [BP_OP2('f','*')] = 2, [BP_OP1('S')] = 2, [BP_OP1('s')] = 2, [BP_OP1('B')] = 2,
    [BP_OP2('B','*')] = 2, [BP_OP1('b')] = 2, [BP_OP2('b','*')] = 2, [BP_OP1('n')] = 2
};

static void bp_extract_stream_text(bp_doc *doc, bp_arena *arena,
                                   const uint8_t *stream_data, size_t stream_len,
                                   const bp_val *resources, bp_mat base_ctm,
                                   bp_span_vec *vec, int depth, bp_text_ctx *tctx) {
    if (!stream_data || stream_len == 0) return;
    if (depth >= (int)BP_EXTRACT_BUDGET_FORM_DEPTH) {
        bp_text_budget_hit(tctx, BP_EXTRACT_FLAG_DEPTH);
        return;
    }
    if (tctx->budget_hit) return;
    if (!tctx->chars ? vec->len >= (int)BP_TEXT_MAX_SPANS
                     : tctx->runs_seen >= (int)BP_TEXT_MAX_SPANS) {
        bp_text_budget_hit(tctx, BP_EXTRACT_FLAG_RUNS);
        return;
    }

    bp_gstate gs_stack[BP_MAX_GSTATE];
    int gs_top = 0;
    bp_gstate_init_default(&gs_stack[0], base_ctm);

    int actual_base = tctx->actual_len;
    int actual_extra_base = tctx->actual_extra;
    bool track_paths = tctx->actual_owner >= 0 ||
                       bp_stream_names_actualtext(stream_data, stream_len) ||
                       bp_resources_name_actualtext(doc, arena, resources);
    bp_actual_path path_b;
    memset(&path_b, 0, sizeof(path_b));

    bp_op_val ops[BP_MAX_OPS];
    int n_ops = 0;
    bp_tok_buf tb;
    bp_tok_buf_init(&tb);
    bp_res_cache rc;
    memset(&rc, 0, sizeof(rc));
    bp_text_tf_slot tf_cache[BP_TEXT_TF_CACHE];
    memset(tf_cache, 0, sizeof(tf_cache));

    const uint8_t *p = stream_data;
    const uint8_t *end = stream_data + stream_len;
    char op[32];
    char ubuf[BP_TEXT_RUN_BYTES];

    for (;;) {
        /* A recursive Form may have hit a budget; stop this walk too instead
         * of appending text after the point where extraction was cut. */
        if (tctx->budget_hit) break;
        bp_op_val tok = bp_next_token_extract(&p, &end, &tb, op);
        if (tok.kind == TOK_NONE) break;
        if (tok.kind != TOK_OP) {
            if (n_ops < BP_MAX_OPS) ops[n_ops++] = tok;
            continue;
        }
        bool over_ops = ++tctx->ops_seen > (int)BP_TEXT_MAX_OPS;
        bool over_runs = tctx->chars ? tctx->runs_seen >= (int)BP_TEXT_MAX_SPANS
                                     : vec->len >= (int)BP_TEXT_MAX_SPANS;
        if (over_ops || over_runs) {
            bp_text_budget_hit(tctx, (over_ops ? BP_EXTRACT_FLAG_OPS : 0u) |
                                     (over_runs ? BP_EXTRACT_FLAG_RUNS : 0u));
            break;
        }
        bp_gstate *gs = &gs_stack[gs_top];
        uint32_t op_code = tok.op_code;
        bool track_now = track_paths || tctx->actual_owner >= 0;
        uint8_t op_class = 0;
        if (op_code == BP_OP3('B','M','C') || op_code == BP_OP3('B','D','C') ||
            op_code == BP_OP3('E','M','C')) op_class = 1;
        else if (op_code <= 0xFFFFu) op_class = bp_extract_op_class[op_code];

        if (op_class == 0 || (op_class == 2 && !track_now)) {
            /* Painting/graphics operators outside ActualText capture. */
        } else if (op_code == BP_OP1('q')) {
            if (gs_top + 1 < BP_MAX_GSTATE) { gs_stack[gs_top + 1] = *gs; gs_top++; }
        } else if (op_code == BP_OP1('Q')) {
            if (gs_top > 0) gs_top--;
        } else if (op_code == BP_OP3('B','M','C')) {
            bp_actual_push(tctx, doc, arena, &rc, resources, &tb, NULL, gs);
        } else if (op_code == BP_OP3('B','D','C')) {
            const bp_op_val *prop = (n_ops >= 2 && ops[n_ops - 2].kind == TOK_NAME)
                                        ? &ops[n_ops - 1] : NULL;
            bp_actual_push(tctx, doc, arena, &rc, resources, &tb, prop, gs);
        } else if (op_code == BP_OP3('E','M','C')) {
            /* A Form XObject's content is its own marked-content stream. */
            if (tctx->actual_len > actual_base) bp_actual_pop(tctx, vec, true);
        } else if (op_code == BP_OP2('D','P')) {
            const bp_op_val *prop = (n_ops >= 2 && ops[n_ops - 2].kind == TOK_NAME)
                                        ? &ops[n_ops - 1] : NULL;
            bp_actual_point(tctx, vec, doc, arena, &rc, resources, &tb, prop, gs);
        } else if (op_code == BP_OP2('M','P')) {
            /* Marked point without a property list: nothing to replace. */
        } else if (op_code == BP_OP2('c','m') && n_ops >= 6) {
            bp_mat m = {
                bp_op_num(ops, n_ops, n_ops - 6, 1.0), bp_op_num(ops, n_ops, n_ops - 5, 0.0),
                bp_op_num(ops, n_ops, n_ops - 4, 0.0), bp_op_num(ops, n_ops, n_ops - 3, 1.0),
                bp_op_num(ops, n_ops, n_ops - 2, 0.0), bp_op_num(ops, n_ops, n_ops - 1, 0.0)
            };
            gs->ctm = bp_mat_mul(m, gs->ctm);
        } else if (op_code == BP_OP2('B','T')) {
            gs->tm = bp_mat_identity();
            gs->tlm = bp_mat_identity();
        } else if (op_code == BP_OP2('T','c')) {
            gs->char_space = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        } else if (op_code == BP_OP2('T','w')) {
            gs->word_space = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        } else if (op_code == BP_OP2('T','z')) {
            gs->h_scale = bp_op_num(ops, n_ops, n_ops - 1, 100.0);
        } else if (op_code == BP_OP2('T','L')) {
            gs->leading = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        } else if (op_code == BP_OP2('T','f') && n_ops >= 2) {
            gs->font_size = bp_op_num(ops, n_ops, n_ops - 1, 12.0);
            const char *name = ops[n_ops - 2].kind == TOK_NAME ? bp_op_name(&tb, &ops[n_ops - 2]) : NULL;
            bp_pdf_font *font = NULL;
            size_t nlen = name ? strlen(name) : 0;
            uint32_t nhash = bp_text_tf_hash(name, nlen);
            bp_text_tf_slot *slot = NULL;
            if (name && nlen < BP_TEXT_TF_NAME) {
                slot = &tf_cache[nhash & (BP_TEXT_TF_CACHE - 1)];
                if (slot->font && slot->resources == resources && slot->hash == nhash &&
                    slot->len == nlen && memcmp(slot->name, name, nlen) == 0) {
                    font = slot->font;
                }
            }
            if (!font) {
                bp_val *dict = bp_res_lookup(&rc, doc, arena, resources, "Font", name);
                font = bp_pdf_font_get(doc, arena, dict, false);
                if (slot && font) {
                    slot->resources = resources;
                    slot->hash = nhash;
                    slot->len = nlen;
                    slot->font = font;
                    memcpy(slot->name, name, nlen);
                }
            }
            gs->pdf_font = font;
        } else if (op_code == BP_OP2('T','s')) {
            gs->text_rise = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
        } else if (op_code == BP_OP2('T','d') && n_ops >= 2) {
            bp_mat t = {1.0, 0.0, 0.0, 1.0,
                        bp_op_num(ops, n_ops, n_ops - 2, 0.0),
                        bp_op_num(ops, n_ops, n_ops - 1, 0.0)};
            gs->tlm = bp_mat_mul(t, gs->tlm);
            gs->tm = gs->tlm;
        } else if (op_code == BP_OP2('T','D') && n_ops >= 2) {
            double tx = bp_op_num(ops, n_ops, n_ops - 2, 0.0);
            double ty = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
            gs->leading = -ty;
            bp_mat t = {1.0, 0.0, 0.0, 1.0, tx, ty};
            gs->tlm = bp_mat_mul(t, gs->tlm);
            gs->tm = gs->tlm;
        } else if (op_code == BP_OP2('T','m') && n_ops >= 6) {
            bp_mat t = {
                bp_op_num(ops, n_ops, n_ops - 6, 1.0), bp_op_num(ops, n_ops, n_ops - 5, 0.0),
                bp_op_num(ops, n_ops, n_ops - 4, 0.0), bp_op_num(ops, n_ops, n_ops - 3, 1.0),
                bp_op_num(ops, n_ops, n_ops - 2, 0.0), bp_op_num(ops, n_ops, n_ops - 1, 0.0)
            };
            gs->tm = t;
            gs->tlm = t;
        } else if (op_code == BP_OP2('T','*')) {
            bp_mat t = {1.0, 0.0, 0.0, 1.0, 0.0, -gs->leading};
            gs->tlm = bp_mat_mul(t, gs->tlm);
            gs->tm = gs->tlm;
        } else if (op_code == BP_OP2('T','j') || op_code == BP_OP1('\'') || op_code == BP_OP1('\"')) {
            if (op_code == BP_OP1('\"') && n_ops >= 3) {
                gs->word_space = bp_op_num(ops, n_ops, n_ops - 3, 0.0);
                gs->char_space = bp_op_num(ops, n_ops, n_ops - 2, 0.0);
            }
            if (op_code == BP_OP1('\'') || op_code == BP_OP1('\"')) {
                bp_mat t = {1.0, 0.0, 0.0, 1.0, 0.0, -gs->leading};
                gs->tlm = bp_mat_mul(t, gs->tlm);
                gs->tm = gs->tlm;
            }
            if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_STR) {
                const uint8_t *s = tb.str_buf + ops[n_ops - 1].u.str.off;
                size_t slen = ops[n_ops - 1].u.str.len;
                if (slen > 0) tctx->content_seq++;
                if (tctx->chars) {
                    if (!bp_chars_run_string(tctx, gs, s, slen)) {
                        tctx->budget_hit = true;
                        break;
                    }
                    tctx->runs_seen++;
                } else {
                    double adv;
                    /* Signed size drives pen advances and mirrors the glyph
                     * box when /Tfs is negative (see bp_run_box_local). */
                    double fs = fabs(gs->font_size) > 1e-6 ? gs->font_size : 12.0;
                    bool vertical = bp_font_vertical(gs->pdf_font);
                    bool cut = false;
                    bool actual = tctx->actual_owner >= 0;
                    size_t ulen = bp_extract_run(gs, s, slen, ubuf, sizeof(ubuf), fs, &adv, &cut);
                    if (cut && !actual) tctx->flags |= BP_EXTRACT_FLAG_TEXT;
                    bp_mat text_to_norm = bp_mat_mul(gs->tm, gs->ctm);
                    if (actual) {
                        if (slen > 0) {
                            bp_actual_capture_run(tctx, &text_to_norm, vertical,
                                                  adv < 0.0 ? adv : 0.0, adv > 0.0 ? adv : 0.0,
                                                  fs, gs->text_rise);
                        }
                    } else {
                        bp_push_run_box(vec, ubuf, ulen, &text_to_norm, vertical,
                                        adv < 0.0 ? adv : 0.0, adv > 0.0 ? adv : 0.0,
                                        fs, gs->text_rise);
                    }
                    bp_mat m_adv = vertical ? (bp_mat){1.0, 0.0, 0.0, 1.0, 0.0, adv}
                                            : (bp_mat){1.0, 0.0, 0.0, 1.0, adv, 0.0};
                    gs->tm = bp_mat_mul(m_adv, gs->tm);
                }
            }
        } else if (op_code == BP_OP2('T','J')) {
            if (n_ops >= 1 && ops[n_ops - 1].kind == TOK_ARRAY) {
                size_t st = ops[n_ops - 1].u.arr.start;
                size_t cnt = ops[n_ops - 1].u.arr.count;
                /* Signed size gives the text-space pen advance and box
                 * orientation; stored span sizes stay absolute. */
                double fs = fabs(gs->font_size) > 1e-6 ? gs->font_size : 12.0;
                bool vertical = bp_font_vertical(gs->pdf_font);
                if (tctx->chars) {
                    bool aborted = false;
                    for (size_t k = 0; k < cnt; k++) {
                        bp_op_val *it = &tb.arr_buf[st + k];
                        if (it->kind == TOK_STR) {
                            const uint8_t *s = tb.str_buf + it->u.str.off;
                            size_t slen = it->u.str.len;
                            if (slen > 0) tctx->content_seq++;
                            if (!bp_chars_run_string(tctx, gs, s, slen)) {
                                aborted = true;
                                break;
                            }
                        } else if (it->kind == TOK_NUM) {
                            /* A numeric gap moves the pen only; unlike the span
                             * path it does not invent a space cluster. */
                            double d = -(it->u.num / 1000.0) * fs;
                            double tx = vertical ? 0.0 : d * (gs->h_scale / 100.0);
                            double ty = vertical ? d : 0.0;
                            bp_mat adv = {1.0, 0.0, 0.0, 1.0, tx, ty};
                            gs->tm = bp_mat_mul(adv, gs->tm);
                        }
                    }
                    if (aborted) { tctx->budget_hit = true; break; }
                    tctx->runs_seen++;
                } else {
                    size_t ulen = 0;
                    double pen = 0.0, pen_lo = 0.0, pen_hi = 0.0;
                    bool actual = tctx->actual_owner >= 0;
                    bool any_show = false;
                    bp_mat start_mat = bp_mat_mul(gs->tm, gs->ctm);
                    for (size_t k = 0; k < cnt; k++) {
                        bp_op_val *it = &tb.arr_buf[st + k];
                        if (it->kind == TOK_STR) {
                            const uint8_t *s = tb.str_buf + it->u.str.off;
                            size_t slen = it->u.str.len;
                            if (slen > 0) { any_show = true; tctx->content_seq++; }
                            double adv;
                            bool cut = false;
                            ulen += bp_extract_run(gs, s, slen, ubuf + ulen,
                                                   sizeof(ubuf) - ulen, fs, &adv, &cut);
                            if (cut && !actual) tctx->flags |= BP_EXTRACT_FLAG_TEXT;
                            pen += adv;
                            if (pen < pen_lo) pen_lo = pen;
                            if (pen > pen_hi) pen_hi = pen;
                            bp_mat m_adv = vertical ? (bp_mat){1.0, 0.0, 0.0, 1.0, 0.0, adv}
                                                    : (bp_mat){1.0, 0.0, 0.0, 1.0, adv, 0.0};
                            gs->tm = bp_mat_mul(m_adv, gs->tm);
                        } else if (it->kind == TOK_NUM) {
                            if (it->u.num < -150.0 && !actual) {
                                if (ulen + 2 < sizeof(ubuf)) ubuf[ulen++] = ' ';
                                else tctx->flags |= BP_EXTRACT_FLAG_TEXT;
                            }
                            /* Same adjustment as bp_tj_adjust() in the renderers:
                             * along y for vertical writing, Tz-scaled x otherwise. */
                            double d = -(it->u.num / 1000.0) * fs;
                            double tx = vertical ? 0.0 : d * (gs->h_scale / 100.0);
                            double ty = vertical ? d : 0.0;
                            /* pen is in text-space units, so horizontal moves
                             * include the same Tz factor as the Tm step. */
                            pen += vertical ? d : tx;
                            if (pen < pen_lo) pen_lo = pen;
                            if (pen > pen_hi) pen_hi = pen;
                            bp_mat adv = {1.0, 0.0, 0.0, 1.0, tx, ty};
                            gs->tm = bp_mat_mul(adv, gs->tm);
                        }
                    }
                    if (actual) {
                        if (any_show) {
                            bp_actual_capture_run(tctx, &start_mat, vertical, pen_lo, pen_hi,
                                                  fs, gs->text_rise);
                        }
                    } else {
                        bp_push_run_box(vec, ubuf, ulen, &start_mat, vertical, pen_lo, pen_hi,
                                        fs, gs->text_rise);
                    }
                }
            }
        } else if (op_code == BP_OP2('D','o') && n_ops >= 1 && ops[n_ops - 1].kind == TOK_NAME) {
            if (tctx->forms_visited >= (int)BP_TEXT_MAX_FORMS) {
                bp_text_budget_hit(tctx, BP_EXTRACT_FLAG_FORMS);
                break;
            }
            bp_val *xobj = bp_res_lookup(&rc, doc, arena, resources, "XObject", bp_op_name(&tb, &ops[n_ops - 1]));
            if (xobj && xobj->type == BP_VAL_STREAM) {
                bp_val *sub = bp_dict_get_resolved(doc, arena, xobj->u.stream.dict, "Subtype");
                if (bp_val_is_name(sub, "Form") &&
                    xobj->u.stream.data_len > BP_EXTRACT_BUDGET_FORM_BYTES) {
                    /* Oversized Form: skip it as before, but record that the
                     * page result is not known to be complete. */
                    tctx->flags |= BP_EXTRACT_FLAG_FORM_SIZE;
                } else if (bp_val_is_name(sub, "Form")) {
                    int fobj = xobj->u.stream.obj_num;
                    if (tctx->actual_owner < 0 && bp_text_form_known_empty(tctx, fobj)) {
                        /* Already walked this Form XObject and proved it contributes
                         * nothing outside an /ActualText replacement. */
                    } else {
                        const bp_val *own_res = bp_dict_get_resolved(doc, arena, xobj->u.stream.dict, "Resources");
                        const bp_val *fres = (own_res && own_res->type == BP_VAL_DICT) ? own_res : resources;
                        bool f_has_font_or_xobj = false;
                        if (fres && fres->type == BP_VAL_DICT) {
                            if (bp_dict_get_resolved(doc, arena, fres, "Font") ||
                                bp_dict_get_resolved(doc, arena, fres, "XObject")) {
                                f_has_font_or_xobj = true;
                            }
                        }
                        bp_mat fm = bp_mat_identity();
                        bp_val *mv = bp_dict_get_resolved(doc, arena, xobj->u.stream.dict, "Matrix");
                        if (mv) bp_read_matrix(doc, arena, mv, &fm);
                        size_t flen = 0;
                        uint8_t *fdata = bp_decode_stream(doc, arena, xobj, &flen);
                        /* A Form without /Font or /XObject that also has no BDC/DP
                         * cannot show text, carry /ActualText or paint paths for an
                         * enclosing replacement: outside an /ActualText sequence it
                         * is skipped without spending a Form visit, as before the
                         * ActualText walk. Forms that can contribute still count, and
                         * an empty-form cache is never trusted while a replacement is
                         * open because such a Form may contribute path geometry. */
                        if (tctx->actual_owner < 0 && !f_has_font_or_xobj &&
                            !(fdata && flen > 0 && bp_stream_has_marked_props(fdata, flen))) {
                            bp_text_form_mark_empty(tctx, fobj);
                            free(fdata);
                        } else {
                            tctx->forms_visited++;
                            int before_len = vec->len;
                            int before_clusters = tctx->chars ? tctx->chars->len : 0;
                            bool before_hit = tctx->budget_hit;
                            unsigned long long before_content = tctx->content_seq;
                            if (fdata && flen > 0) {
                                bp_extract_stream_text(doc, arena, fdata, flen, fres,
                                                       bp_mat_mul(fm, gs->ctm), vec, depth + 1, tctx);
                            }
                            free(fdata);
                            /* When an enclosing /ActualText is active, the Form can
                             * contribute geometry without adding a span or cluster;
                             * it must not be cached as empty. */
                            if (tctx->actual_owner < 0 &&
                                vec->len == before_len &&
                                (!tctx->chars || tctx->chars->len == before_clusters) &&
                                tctx->content_seq == before_content &&
                                !tctx->budget_hit && !before_hit) {
                                bp_text_form_mark_empty(tctx, fobj);
                            }
                        }
                    }
                }
            }
        } else if (track_now && n_ops >= 2 &&
                   (op_code == BP_OP1('m') || op_code == BP_OP1('l'))) {
            bp_actual_path_pair(&path_b, &gs->ctm, ops, n_ops, n_ops - 2);
        } else if (track_now && n_ops >= 6 && op_code == BP_OP1('c')) {
            for (int j = n_ops - 6; j <= n_ops - 2; j += 2)
                bp_actual_path_pair(&path_b, &gs->ctm, ops, n_ops, j);
        } else if (track_now && n_ops >= 4 &&
                   (op_code == BP_OP1('v') || op_code == BP_OP1('y'))) {
            bp_actual_path_pair(&path_b, &gs->ctm, ops, n_ops, n_ops - 4);
            bp_actual_path_pair(&path_b, &gs->ctm, ops, n_ops, n_ops - 2);
        } else if (track_now && n_ops >= 4 && op_code == BP_OP2('r','e')) {
            double x = bp_op_num(ops, n_ops, n_ops - 4, 0.0);
            double y = bp_op_num(ops, n_ops, n_ops - 3, 0.0);
            double w = bp_op_num(ops, n_ops, n_ops - 2, 0.0);
            double h = bp_op_num(ops, n_ops, n_ops - 1, 0.0);
            bp_actual_path_xy(&path_b, &gs->ctm, x, y);
            bp_actual_path_xy(&path_b, &gs->ctm, x + w, y);
            bp_actual_path_xy(&path_b, &gs->ctm, x + w, y + h);
            bp_actual_path_xy(&path_b, &gs->ctm, x, y + h);
        } else if (track_now &&
                   (op_code == BP_OP1('f') || op_code == BP_OP1('F') || op_code == BP_OP2('f','*') ||
                    op_code == BP_OP1('S') || op_code == BP_OP1('s') ||
                    op_code == BP_OP1('B') || op_code == BP_OP2('B','*') ||
                    op_code == BP_OP1('b') || op_code == BP_OP2('b','*'))) {
            if (path_b.has) {
                tctx->content_seq++;
                bp_actual_capture_box(tctx, path_b.x0, path_b.y0, path_b.x1, path_b.y1);
            }
            path_b.has = false;
        } else if (track_now && op_code == BP_OP1('n')) {
            path_b.has = false;
        } else if (op_code == BP_OP2('B','I')) {
            tctx->content_seq++;
            bp_skip_inline_image(&p, &end, NULL);
        }

        n_ops = 0;
        bp_tok_buf_reset(&tb);
    }
    /* A stream's marked-content sequences cannot leak into its caller. Close
     * any frames this stream left open (emit only on a normal end, never
     * after a budget cut), then restore its scope floor. */
    bool cut = tctx->budget_hit;
    while (tctx->actual_len > actual_base) bp_actual_pop(tctx, vec, !cut);
    tctx->actual_extra = actual_extra_base;
    bp_tok_buf_free(&tb);
}

/* ---- Reading-order decision for extracted spans ----
 *
 * The reference text extractor (Poppler's pdftotext) reads a page top to
 * bottom, line by line, except where the content stream already walks two
 * side-by-side columns down one side and then down the other: there it keeps
 * that column order.  Industrial manuals and datasheets put tables and figures
 * in the stream out of line order, so trusting stream order everywhere scores
 * badly, while sorting column-major pages line by line interleaves the two
 * columns and loses the order as well.
 *
 * Extraction therefore coalesces glyph-per-span word fragments first, in
 * stream order, and then sorts the words line by line with
 * bp_layout_order_lines() unless bp_layout_stream_is_column_major() recognises
 * a column walk (a vertical split whose two sides the stream visits in order,
 * without jumping back up inside a side).  Merging before the sort keeps a
 * word whole when the stream emits its glyphs together; a sort run first would
 * put the last word of one line beside the first word of the next. */

static void bp_extract_report_init(bp_extract_report *report, int status, uint32_t flags) {
    if (!report) return;
    report->status = status;
    report->flags = flags;
}

static void bp_char_sink_free(bp_char_sink *s) {
    free(s->quads);
    free(s->text);
    memset(s, 0, sizeof(*s));
}

/* Shared page walk for span and quad extraction. Exactly one of out_spans /
 * out_chars is requested. Budget stops are reported through report->flags;
 * the output is then the valid prefix accumulated before the stop. */
static int bp_extract_core(bp_doc *doc, int page_idx, bool want_chars,
                           bp_text_span **out_spans, int *out_count,
                           bp_char_page **out_chars, bp_extract_report *out_report) {
    bp_extract_report_init(out_report, BP_EXTRACT_STATUS_INVALID, 0);
    if (!doc || (want_chars ? !out_chars : (!out_spans || !out_count))) {
        return BP_EXTRACT_STATUS_INVALID;
    }
    /* A user-password session may not copy text when /P clears bit 5 and bit 2. */
    if (!bp_doc_may_extract(doc)) return BP_EXTRACT_STATUS_INVALID;
    if (page_idx < 0 || page_idx >= doc->page_count) return BP_EXTRACT_STATUS_INVALID;

    bp_arena arena;
    bp_arena_init(&arena, 32 * 1024);

    bp_page_resolved page;
    if (bp_resolve_page(doc, &arena, page_idx, &page) != 0) {
        bp_arena_free(&arena);
        return BP_EXTRACT_STATUS_INVALID;
    }

    /* Guard against decompressing massive multi-hundred-MB vector-only streams (e.g. CAD/quadtree
     * sheets) into RAM during text extraction: skip streams > 4 MiB raw, reported as a bounded skip
     * with BP_EXTRACT_FLAG_CONTENT_SIZE rather than an empty successful extraction. Pages without
     * /Font or /XObject still take this walk: /ActualText may describe plotted vector outlines
     * (KiCad schematics) or sit on an otherwise empty marked-content sequence. */
    bp_val *contents = bp_dict_get_resolved(doc, &arena, page.page_dict, "Contents");
    size_t total_raw = 0;
    if (contents) {
        if (contents->type == BP_VAL_STREAM) {
            total_raw = contents->u.stream.data_len;
        } else if (contents->type == BP_VAL_ARRAY) {
            for (int i = 0; i < contents->u.arr.len; i++) {
                bp_val *it = bp_resolve(doc, &arena, contents->u.arr.items[i]);
                if (it && it->type == BP_VAL_STREAM) total_raw += it->u.stream.data_len;
            }
        }
    }
    bp_span_vec vec;
    memset(&vec, 0, sizeof(vec));
    bp_char_sink sink;
    memset(&sink, 0, sizeof(sink));
    uint32_t flags = 0;

    if (total_raw != 0) {
        if (total_raw > BP_EXTRACT_BUDGET_CONTENT_BYTES) {
            flags = BP_EXTRACT_FLAG_CONTENT_SIZE;
        } else {
            bp_mat norm_ctm = bp_compute_page_ctm(&page, 1, 1, NULL);
            size_t slen = 0;
            uint8_t *sdata = bp_load_page_contents(doc, &arena, page.page_dict, &slen);
            if (sdata && slen > 0) {
                bp_text_ctx tctx;
                memset(&tctx, 0, sizeof(tctx));
                tctx.chars = want_chars ? &sink : NULL;
                tctx.actual_owner = -1;
                bp_extract_stream_text(doc, &arena, sdata, slen, page.resources, norm_ctm,
                                       &vec, 0, &tctx);
                flags |= tctx.flags;
            }
            free(sdata);
            flags |= sink.flags;
            if (vec.failed) flags |= BP_EXTRACT_FLAG_ALLOC;
        }
    }
    bp_arena_free(&arena);

    if (flags & BP_EXTRACT_FLAG_ALLOC) {
        bp_free_text_spans(vec.items, vec.len);
        bp_char_sink_free(&sink);
        bp_extract_report_init(out_report, BP_EXTRACT_STATUS_ALLOC,
                               flags | BP_EXTRACT_FLAG_ALLOC);
        return BP_EXTRACT_STATUS_ALLOC;
    }

    if (want_chars) {
        if (!sink.text) {
            sink.text = (char *)malloc(1);
            if (!sink.text) {
                bp_char_sink_free(&sink);
                flags |= BP_EXTRACT_FLAG_ALLOC;
                bp_extract_report_init(out_report, BP_EXTRACT_STATUS_ALLOC, flags);
                return BP_EXTRACT_STATUS_ALLOC;
            }
            sink.text[0] = '\0';
        }
        bp_char_page *pg = (bp_char_page *)calloc(1, sizeof(*pg));
        if (!pg) {
            bp_char_sink_free(&sink);
            flags |= BP_EXTRACT_FLAG_ALLOC;
            bp_extract_report_init(out_report, BP_EXTRACT_STATUS_ALLOC, flags);
            return BP_EXTRACT_STATUS_ALLOC;
        }
        pg->text = sink.text;
        pg->text_len = sink.text_len;
        pg->quads = sink.quads;
        pg->quad_count = sink.len;
        *out_chars = pg;
    } else {
        /* Put the page into reading order (see the decision note above), then
         * coalesce glyph-per-span word fragments into whole words.  The merge
         * preserves each word's union box, so no word loses geometry;
         * whitespace spans stay barriers and word-space gaps never coalesce.
         * Quad extraction skips this: its array must stay aligned with text. */
        if (vec.len > 1) {
            vec.len = bp_layout_merge(vec.items, vec.len);
            if (vec.len > 1 && !bp_layout_stream_is_column_major(vec.items, vec.len))
                bp_layout_order_lines(vec.items, vec.len);
        }
        *out_spans = vec.items;
        *out_count = vec.len;
    }

    int status = (flags & BP_EXTRACT_FLAG_TRUNCATED) ? BP_EXTRACT_STATUS_TRUNCATED
                                                     : BP_EXTRACT_STATUS_OK;
    bp_extract_report_init(out_report, status, flags);
    return status;
}

int bp_extract_text_ex(bp_doc *doc, int page_idx, bp_text_span **out_spans,
                       int *out_count, bp_extract_report *out_report) {
    if (!out_spans || !out_count) {
        bp_extract_report_init(out_report, BP_EXTRACT_STATUS_INVALID, 0);
        return BP_EXTRACT_STATUS_INVALID;
    }
    *out_spans = NULL;
    *out_count = 0;
    return bp_extract_core(doc, page_idx, false, out_spans, out_count, NULL, out_report);
}

int bp_extract_text(bp_doc *doc, int page_idx, bp_text_span **out_spans, int *out_count) {
    if (!out_spans || !out_count) return BP_EXTRACT_STATUS_INVALID;
    int rc = bp_extract_text_ex(doc, page_idx, out_spans, out_count, NULL);
    /* Historical contract: a readable page returns 0 even when extraction
     * stopped at a budget or failed to allocate. Only callers of
     * bp_extract_text_ex see either condition (-3 or 1). */
    return rc == BP_EXTRACT_STATUS_INVALID ? BP_EXTRACT_STATUS_INVALID : BP_EXTRACT_STATUS_OK;
}

int bp_extract_char_quads(bp_doc *doc, int page_idx, bp_char_page **out_page,
                          bp_extract_report *out_report) {
    if (!out_page) {
        bp_extract_report_init(out_report, BP_EXTRACT_STATUS_INVALID, 0);
        return BP_EXTRACT_STATUS_INVALID;
    }
    *out_page = NULL;
    return bp_extract_core(doc, page_idx, true, NULL, NULL, out_page, out_report);
}

void bp_free_char_quads(bp_char_page *page) {
    if (!page) return;
    free(page->text);
    free(page->quads);
    free(page);
}

void bp_free_text_spans(bp_text_span *spans, int count) {
    if (!spans) return;
    for (int i = 0; i < count; i++) free(spans[i].text);
    free(spans);
}

/* Public entry point. All matching now lives in bp_layout.c: bp_layout_search()
 * orders each page's spans with bp_layout_order() and matches Unicode-aware
 * queries across spans (split words, line/column/table-cell boundaries,
 * dehyphenation). It never calls back into bp_search_text(), so this is a
 * plain delegation with no recursion. bp_layout_search() scans every page
 * with no hidden page-count or wall-clock cap; callers that need a bounded
 * search use bp_layout_search_ex() and its coverage report.
 *
 * Return codes follow bp_layout.h and keep the old contract for callers that
 * only distinguish success from bad arguments:
 *   0   complete: every page was scanned and extracted (hits may still be
 *       capped by max_hits)
 *  -1   invalid arguments, or a user-password session whose /P flags
 *       withhold copying (the legacy code for this function)
 *  -2   valid, incomplete: some page failed text extraction; *out_hits and
 *       *out_count still hold everything found on the pages that worked
 *  -3   allocation failure; any hits returned so far are still valid
 * bp_free_search_hits() releases *out_hits on every code. */
int bp_search_text(bp_doc *doc, const char *query, bp_search_hit **out_hits,
                   int *out_count, int max_hits) {
    return bp_layout_search(doc, query, out_hits, out_count, max_hits);
}

void bp_free_search_hits(bp_search_hit *hits) {
    free(hits);
}
