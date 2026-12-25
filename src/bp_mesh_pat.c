/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_internal.h"
#include "bp_par_flate.h"
#include "bp_pool.h"
#include <float.h>
#ifdef __AVX2__
#include <immintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

/* ==================== Common Color Space & Function Helpers ==================== */

typedef enum bp_cs_kind {
    BP_CS_GRAY = 0,
    BP_CS_RGB  = 1,
    BP_CS_CMYK = 2,
    BP_CS_TINT = 3,
    BP_CS_INDEXED = 4,
    BP_CS_CALRGB = 5
} bp_cs_kind;

typedef struct bp_cs_info {
    bp_cs_kind kind;
    int n_comps;
    bp_cs_kind alt_kind;
    int alt_comps;
    bp_ps_func *tint_fn;
    int hival;
    uint8_t *lookup;
    size_t lookup_len;
    double cal_gamma[3];
    double cal_mat[9];
    double cal_wp[3];
} bp_cs_info;

static void bp_cs_destroy(bp_cs_info *cs) {
    if (!cs) return;
    if (cs->tint_fn) {
        bp_func_free(cs->tint_fn);
        cs->tint_fn = NULL;
    }
    if (cs->lookup) {
        free(cs->lookup);
        cs->lookup = NULL;
    }
}

static bool bp_cs_parse_basic(bp_doc *doc, bp_arena *arena, bp_val *cs_val,
                              bp_cs_kind *kind_out, int *comps_out, int depth) {
    if (depth > 8) return false;
    cs_val = bp_resolve(doc, arena, cs_val);
    if (!cs_val) return false;

    if (cs_val->type == BP_VAL_NAME) {
        const char *name = cs_val->u.str.s;
        if (strcmp(name, "DeviceGray") == 0 || strcmp(name, "CalGray") == 0 ||
            strcmp(name, "G") == 0) {
            *kind_out = BP_CS_GRAY;
            *comps_out = 1;
            return true;
        }
        if (strcmp(name, "DeviceRGB") == 0 || strcmp(name, "CalRGB") == 0 ||
            strcmp(name, "RGB") == 0) {
            *kind_out = BP_CS_RGB;
            *comps_out = 3;
            return true;
        }
        if (strcmp(name, "DeviceCMYK") == 0 || strcmp(name, "CMYK") == 0) {
            *kind_out = BP_CS_CMYK;
            *comps_out = 4;
            return true;
        }
        return false;
    }

    if (cs_val->type == BP_VAL_ARRAY && cs_val->u.arr.len >= 1) {
        bp_val *tag = bp_resolve(doc, arena, cs_val->u.arr.items[0]);
        if (!tag || tag->type != BP_VAL_NAME) return false;
        const char *t = tag->u.str.s;
        if (strcmp(t, "DeviceGray") == 0 || strcmp(t, "CalGray") == 0) {
            *kind_out = BP_CS_GRAY;
            *comps_out = 1;
            return true;
        }
        if (strcmp(t, "DeviceRGB") == 0 || strcmp(t, "CalRGB") == 0) {
            *kind_out = BP_CS_RGB;
            *comps_out = 3;
            return true;
        }
        if (strcmp(t, "DeviceCMYK") == 0) {
            *kind_out = BP_CS_CMYK;
            *comps_out = 4;
            return true;
        }
        if (strcmp(t, "ICCBased") == 0 && cs_val->u.arr.len >= 2) {
            bp_val *icc = bp_resolve(doc, arena, cs_val->u.arr.items[1]);
            if (icc && icc->type == BP_VAL_STREAM) {
                bp_val *alt = bp_dict_get_resolved(doc, arena, icc->u.stream.dict, "Alternate");
                if (alt && bp_cs_parse_basic(doc, arena, alt, kind_out, comps_out, depth + 1)) {
                    return true;
                }
                int n = (int)bp_val_int(bp_dict_get_resolved(doc, arena, icc->u.stream.dict, "N"), 3);
                if (n == 1) { *kind_out = BP_CS_GRAY; *comps_out = 1; return true; }
                if (n == 4) { *kind_out = BP_CS_CMYK; *comps_out = 4; return true; }
                *kind_out = BP_CS_RGB; *comps_out = 3; return true;
            }
        }
    }
    return false;
}

static bool bp_parse_calrgb_dict(bp_doc *doc, bp_arena *arena, bp_val *cs_val,
                                 double gamma_out[3], double mat_out[9], double wp_out[3]) {
    gamma_out[0] = gamma_out[1] = gamma_out[2] = 1.0;
    mat_out[0] = 1.0; mat_out[1] = 0.0; mat_out[2] = 0.0;
    mat_out[3] = 0.0; mat_out[4] = 1.0; mat_out[5] = 0.0;
    mat_out[6] = 0.0; mat_out[7] = 0.0; mat_out[8] = 1.0;
    wp_out[0] = 0.9505; wp_out[1] = 1.0; wp_out[2] = 1.0890;
    if (!cs_val || cs_val->type != BP_VAL_ARRAY || cs_val->u.arr.len < 2) return false;
    bp_val *d = bp_resolve(doc, arena, cs_val->u.arr.items[1]);
    if (!d || d->type != BP_VAL_DICT) return false;
    bp_val *gv = bp_dict_get_resolved(doc, arena, d, "Gamma");
    if (gv && gv->type == BP_VAL_ARRAY && gv->u.arr.len >= 3) {
        for (int i = 0; i < 3; i++) {
            double v = bp_val_num(bp_resolve(doc, arena, gv->u.arr.items[i]), 1.0);
            if (v > 0.0 && isfinite(v)) gamma_out[i] = v;
        }
    }
    bp_val *mv = bp_dict_get_resolved(doc, arena, d, "Matrix");
    if (mv && mv->type == BP_VAL_ARRAY && mv->u.arr.len >= 9) {
        for (int i = 0; i < 9; i++) {
            double v = bp_val_num(bp_resolve(doc, arena, mv->u.arr.items[i]), mat_out[i]);
            if (isfinite(v)) mat_out[i] = v;
        }
    }
    bp_val *wv = bp_dict_get_resolved(doc, arena, d, "WhitePoint");
    if (wv && wv->type == BP_VAL_ARRAY && wv->u.arr.len >= 3) {
        for (int i = 0; i < 3; i++) {
            double v = bp_val_num(bp_resolve(doc, arena, wv->u.arr.items[i]), wp_out[i]);
            if (v > 1e-6 && isfinite(v)) wp_out[i] = v;
        }
    }
    return true;
}

static inline float bp_linear_to_srgb(double v) {
    if (v <= 0.0) return 0.0f;
    if (v >= 1.0) return 1.0f;
    if (v <= 0.0031308) return (float)(12.92 * v);
    return (float)(1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

static inline void bp_calrgb_to_rgb(const bp_cs_info *cs, const double *c,
                                    float *r, float *g, float *b) {
    double a = c[0] < 0.0 ? 0.0 : (c[0] > 1.0 ? 1.0 : c[0]);
    double bb = c[1] < 0.0 ? 0.0 : (c[1] > 1.0 ? 1.0 : c[1]);
    double cc = c[2] < 0.0 ? 0.0 : (c[2] > 1.0 ? 1.0 : c[2]);
    double ag = (cs->cal_gamma[0] == 1.0) ? a : pow(a, cs->cal_gamma[0]);
    double bg = (cs->cal_gamma[1] == 1.0) ? bb : pow(bb, cs->cal_gamma[1]);
    double cg = (cs->cal_gamma[2] == 1.0) ? cc : pow(cc, cs->cal_gamma[2]);
    const double *m = cs->cal_mat;
    double X = m[0] * ag + m[3] * bg + m[6] * cg;
    double Y = m[1] * ag + m[4] * bg + m[7] * cg;
    double Z = m[2] * ag + m[5] * bg + m[8] * cg;
    /* Adapt whitepoint to D65 if needed */
    if (cs->cal_wp[0] > 1e-6 && cs->cal_wp[1] > 1e-6 && cs->cal_wp[2] > 1e-6) {
        X *= 0.9505 / cs->cal_wp[0];
        Y *= 1.0000 / cs->cal_wp[1];
        Z *= 1.0890 / cs->cal_wp[2];
    }
    double rl =  3.2406 * X - 1.5372 * Y - 0.4986 * Z;
    double gl = -0.9689 * X + 1.8758 * Y + 0.0415 * Z;
    double bl =  0.0557 * X - 0.2040 * Y + 1.0570 * Z;
    *r = bp_linear_to_srgb(rl);
    *g = bp_linear_to_srgb(gl);
    *b = bp_linear_to_srgb(bl);
}

static bool bp_cs_init(bp_doc *doc, bp_arena *arena, bp_val *cs_val, bp_cs_info *out) {
    memset(out, 0, sizeof(*out));
    cs_val = bp_resolve(doc, arena, cs_val);
    if (!cs_val) {
        out->kind = BP_CS_RGB;
        out->n_comps = 3;
        return false;
    }

    if (cs_val->type == BP_VAL_ARRAY && cs_val->u.arr.len >= 2) {
        bp_val *t0 = bp_resolve(doc, arena, cs_val->u.arr.items[0]);
        if (t0 && t0->type == BP_VAL_NAME && strcmp(t0->u.str.s, "CalRGB") == 0) {
            if (bp_parse_calrgb_dict(doc, arena, cs_val, out->cal_gamma, out->cal_mat, out->cal_wp)) {
                out->kind = BP_CS_CALRGB;
                out->n_comps = 3;
                return true;
            }
        }
    }

    if (bp_cs_parse_basic(doc, arena, cs_val, &out->kind, &out->n_comps, 0)) {
        return true;
    }

    if (cs_val->type == BP_VAL_ARRAY && cs_val->u.arr.len >= 1) {
        bp_val *tag = bp_resolve(doc, arena, cs_val->u.arr.items[0]);
        if (tag && tag->type == BP_VAL_NAME) {
            if ((strcmp(tag->u.str.s, "Separation") == 0 || strcmp(tag->u.str.s, "DeviceN") == 0) &&
                cs_val->u.arr.len >= 4) {
                int n_in = 1;
                if (strcmp(tag->u.str.s, "DeviceN") == 0) {
                    bp_val *names = bp_resolve(doc, arena, cs_val->u.arr.items[1]);
                    if (!names || names->type != BP_VAL_ARRAY || names->u.arr.len <= 0 ||
                        names->u.arr.len > BP_MAX_CS_COMPS) {
                        out->kind = BP_CS_RGB;
                        out->n_comps = 3;
                        return false;
                    }
                    n_in = names->u.arr.len;
                }
                bp_val *alt = bp_resolve(doc, arena, cs_val->u.arr.items[2]);
                bp_val *tint = cs_val->u.arr.items[3];
                bool alt_calrgb = false;
                if (alt && alt->type == BP_VAL_ARRAY && alt->u.arr.len >= 2) {
                    bp_val *at = bp_resolve(doc, arena, alt->u.arr.items[0]);
                    if (at && at->type == BP_VAL_NAME && strcmp(at->u.str.s, "CalRGB") == 0 &&
                        bp_parse_calrgb_dict(doc, arena, alt, out->cal_gamma, out->cal_mat, out->cal_wp)) {
                        out->alt_kind = BP_CS_CALRGB;
                        out->alt_comps = 3;
                        alt_calrgb = true;
                    }
                }
                if (!alt_calrgb &&
                    (!bp_cs_parse_basic(doc, arena, alt, &out->alt_kind, &out->alt_comps, 0) ||
                     out->alt_comps <= 0 || out->alt_comps > BP_MAX_CS_COMPS)) {
                    out->alt_kind = BP_CS_RGB;
                    out->alt_comps = 3;
                }
                out->tint_fn = bp_func_compile(doc, arena, tint);
                if (out->tint_fn) {
                    out->kind = BP_CS_TINT;
                    out->n_comps = n_in;
                    return true;
                }
            } else if (strcmp(tag->u.str.s, "Indexed") == 0 && cs_val->u.arr.len >= 4) {
                bp_val *base = cs_val->u.arr.items[1];
                int hival = (int)bp_val_int(bp_resolve(doc, arena, cs_val->u.arr.items[2]), 255);
                if (hival < 0) hival = 0;
                if (hival > 255) hival = 255;
                if (!bp_cs_parse_basic(doc, arena, base, &out->alt_kind, &out->alt_comps, 0)) {
                    out->alt_kind = BP_CS_RGB;
                    out->alt_comps = 3;
                }
                bp_val *lut = bp_resolve(doc, arena, cs_val->u.arr.items[3]);
                if (lut && lut->type == BP_VAL_STREAM) {
                    out->lookup = bp_decode_stream(doc, arena, lut, &out->lookup_len);
                } else if (lut && lut->type == BP_VAL_STR && lut->u.str.len > 0) {
                    out->lookup_len = lut->u.str.len;
                    out->lookup = (uint8_t *)malloc(out->lookup_len);
                    if (out->lookup) memcpy(out->lookup, lut->u.str.s, out->lookup_len);
                }
                out->hival = hival;
                out->kind = BP_CS_INDEXED;
                out->n_comps = 1;
                return out->lookup != NULL;
            }
        }
    }

    out->kind = BP_CS_RGB;
    out->n_comps = 3;
    return false;
}

static inline void bp_basic_to_rgb(bp_cs_kind kind, const double *c,
                                   float *r, float *g, float *b) {
    switch (kind) {
        case BP_CS_GRAY: {
            float v = bp_clampf((float)c[0], 0.0f, 1.0f);
            *r = v; *g = v; *b = v;
            break;
        }
        case BP_CS_CMYK: {
            float C = bp_clampf((float)c[0], 0.0f, 1.0f);
            float M = bp_clampf((float)c[1], 0.0f, 1.0f);
            float Y = bp_clampf((float)c[2], 0.0f, 1.0f);
            float K = bp_clampf((float)c[3], 0.0f, 1.0f);
            float c1 = 1.0f - C, m1 = 1.0f - M, y1 = 1.0f - Y, k1 = 1.0f - K;
            float c1r = 1.0f - C * (1.0f + 0.35f * C);
            if (c1r < 0.0f) c1r = 0.0f;
            float rr, gg, bb, x;
            x = c1 * m1 * y1 * k1; rr = c1r * m1 * y1 * k1; gg = x; bb = x;
            x = c1 * m1 * y1 * K;  rr += 0.1373f * x; gg += 0.1216f * x; bb += 0.1255f * x;
            x = c1 * m1 * Y  * k1; rr += x;           gg += 0.9490f * x;
            x = c1 * m1 * Y  * K;  rr += 0.1098f * x; gg += 0.1020f * x;
            x = c1 * M  * y1 * k1; rr += 0.9255f * x;                    bb += 0.5490f * x;
            x = c1 * M  * y1 * K;  rr += 0.1412f * x;
            x = c1 * M  * Y  * k1; rr += 0.9294f * x; gg += 0.1098f * x; bb += 0.1412f * x;
            x = c1 * M  * Y  * K;  rr += 0.1333f * x;
            x = C  * m1 * y1 * k1;                    gg += 0.6784f * x; bb += 0.9373f * x;
            x = C  * m1 * y1 * K;                     gg += 0.0588f * x; bb += 0.1412f * x;
            x = C  * m1 * Y  * k1;                    gg += 0.6510f * x; bb += 0.3137f * x;
            x = C  * m1 * Y  * K;                     gg += 0.0745f * x;
            x = C  * M  * y1 * k1; rr += 0.1804f * x; gg += 0.1922f * x; bb += 0.5725f * x;
            x = C  * M  * y1 * K;                                        bb += 0.0078f * x;
            x = C  * M  * Y  * k1; rr += 0.2118f * x; gg += 0.2119f * x; bb += 0.2235f * x;
            *r = bp_clampf(rr, 0.0f, 1.0f);
            *g = bp_clampf(gg, 0.0f, 1.0f);
            *b = bp_clampf(bb, 0.0f, 1.0f);
            break;
        }
        default: {
            *r = bp_clampf((float)c[0], 0.0f, 1.0f);
            *g = bp_clampf((float)c[1], 0.0f, 1.0f);
            *b = bp_clampf((float)c[2], 0.0f, 1.0f);
            break;
        }
    }
}

static inline void bp_cs_to_rgb(const bp_cs_info *cs, const double *c,
                                float *r, float *g, float *b) {
    if (cs->kind == BP_CS_CALRGB) {
        bp_calrgb_to_rgb(cs, c, r, g, b);
        return;
    }
    if (cs->kind == BP_CS_TINT && cs->tint_fn) {
        double alt[BP_MAX_CS_COMPS] = {0};
        int n_in = cs->n_comps;
        int n_alt = cs->alt_comps;
        if (n_in < 1) n_in = 1;
        if (n_in > BP_MAX_CS_COMPS) n_in = BP_MAX_CS_COMPS;
        if (n_alt < 1) n_alt = 1;
        if (n_alt > BP_MAX_CS_COMPS) n_alt = BP_MAX_CS_COMPS;
        bp_func_eval(cs->tint_fn, c, n_in, alt, n_alt);
        if (cs->alt_kind == BP_CS_CALRGB) {
            bp_calrgb_to_rgb(cs, alt, r, g, b);
        } else {
            bp_basic_to_rgb(cs->alt_kind, alt, r, g, b);
        }
        return;
    }
    if (cs->kind == BP_CS_INDEXED && cs->lookup) {
        int idx = (int)lrint(c[0]);
        if (idx < 0) idx = 0;
        if (idx > cs->hival) idx = cs->hival;
        size_t off = (size_t)idx * (size_t)cs->alt_comps;
        double base[4] = {0};
        if (off + (size_t)cs->alt_comps <= cs->lookup_len) {
            for (int k = 0; k < cs->alt_comps && k < 4; k++) {
                base[k] = (double)cs->lookup[off + (size_t)k] / 255.0;
            }
        }
        bp_basic_to_rgb(cs->alt_kind, base, r, g, b);
        return;
    }
    bp_basic_to_rgb(cs->kind, c, r, g, b);
}

typedef struct bp_sh_func_set {
    bp_ps_func *single;
    bp_ps_func *arr[8];
    int n_arr;
    bool identity;
} bp_sh_func_set;

static void bp_sh_func_destroy(bp_sh_func_set *fs) {
    if (!fs) return;
    if (fs->single) {
        bp_func_free(fs->single);
        fs->single = NULL;
    }
    for (int i = 0; i < fs->n_arr; i++) {
        if (fs->arr[i]) {
            bp_func_free(fs->arr[i]);
            fs->arr[i] = NULL;
        }
    }
    fs->n_arr = 0;
}

static bool bp_sh_func_init(bp_doc *doc, bp_arena *arena, bp_val *fn_val, bp_sh_func_set *out) {
    memset(out, 0, sizeof(*out));
    fn_val = bp_resolve(doc, arena, fn_val);
    if (!fn_val) return false;
    if (bp_val_is_name(fn_val, "Identity")) {
        out->identity = true;
        return true;
    }
    if (fn_val->type == BP_VAL_ARRAY) {
        int n = fn_val->u.arr.len;
        if (n <= 0 || n > 8) return false;
        out->n_arr = n;
        for (int i = 0; i < n; i++) {
            bp_val *item = bp_resolve(doc, arena, fn_val->u.arr.items[i]);
            if (!item) { bp_sh_func_destroy(out); return false; }
            out->arr[i] = bp_func_compile(doc, arena, item);
            if (!out->arr[i] || bp_func_inputs(out->arr[i]) != 1) {
                bp_sh_func_destroy(out);
                return false;
            }
        }
        return true;
    }
    out->single = bp_func_compile(doc, arena, fn_val);
    if (!out->single || bp_func_inputs(out->single) != 1) {
        bp_sh_func_destroy(out);
        return false;
    }
    return true;
}

static inline void bp_sh_func_eval(const bp_sh_func_set *fs, double t,
                                   double *out, int n_out) {
    if (fs->identity) {
        for (int i = 0; i < n_out; i++) out[i] = t;
        return;
    }
    if (fs->n_arr > 0) {
        int n = n_out < fs->n_arr ? n_out : fs->n_arr;
        for (int i = 0; i < n; i++) {
            bp_func_eval(fs->arr[i], &t, 1, &out[i], 1);
        }
        return;
    }
    if (fs->single) {
        bp_func_eval(fs->single, &t, 1, out, n_out);
    }
}

static bool bp_read_bool_pair(bp_doc *doc, bp_arena *arena, bp_val *arr, bool out[2]) {
    out[0] = false;
    out[1] = false;
    arr = bp_resolve(doc, arena, arr);
    if (!arr || arr->type != BP_VAL_ARRAY || arr->u.arr.len < 2) return false;
    for (int i = 0; i < 2; i++) {
        bp_val *v = bp_resolve(doc, arena, arr->u.arr.items[i]);
        if (!v) continue;
        if (v->type == BP_VAL_BOOL) out[i] = (v->u.b != 0);
        else if (v->type == BP_VAL_INT) out[i] = (v->u.i != 0);
    }
    return true;
}

static bool bp_read_num_array(bp_doc *doc, bp_arena *arena, bp_val *arr,
                              double *out, int max_n, int *len_out) {
    arr = bp_resolve(doc, arena, arr);
    if (!arr || arr->type != BP_VAL_ARRAY) return false;
    int n = arr->u.arr.len;
    if (n > max_n) n = max_n;
    for (int i = 0; i < n; i++) {
        bp_val *v = bp_resolve(doc, arena, arr->u.arr.items[i]);
        out[i] = bp_val_num(v, 0.0);
    }
    if (len_out) *len_out = n;
    return true;
}

/* Resolve the optional /Background colour of a shading dictionary to RGB in
 * the shading's colour space.  Returns false when the entry is absent or
 * unusable.  The caller paints it before the shading, only for shading
 * patterns: /Background has no effect for the sh operator. */
bool bp_shading_background_rgb(bp_doc *doc, bp_arena *arena, const bp_val *sh_val, float rgb[3]) {
    if (!doc || !arena || !sh_val || !rgb) return false;
    bp_val *sh_dict = bp_resolve(doc, arena, (bp_val *)sh_val);
    if (!sh_dict) return false;
    if (sh_dict->type == BP_VAL_STREAM) sh_dict = sh_dict->u.stream.dict;
    if (!sh_dict || sh_dict->type != BP_VAL_DICT) return false;
    bp_val *bg_val = bp_dict_get_resolved(doc, arena, sh_dict, "Background");
    if (!bg_val) return false;
    bp_cs_info cs;
    bp_cs_init(doc, arena, bp_dict_get_resolved(doc, arena, sh_dict, "ColorSpace"), &cs);
    double comps[BP_MAX_CS_COMPS] = {0};
    int n = 0;
    bool ok = cs.n_comps > 0 && cs.n_comps <= BP_MAX_CS_COMPS &&
              bp_read_num_array(doc, arena, bg_val, comps, BP_MAX_CS_COMPS, &n) &&
              n >= cs.n_comps;
    if (ok) bp_cs_to_rgb(&cs, comps, &rgb[0], &rgb[1], &rgb[2]);
    bp_cs_destroy(&cs);
    return ok;
}

/* ==================== 1. Shading Type 2 (Axial) & Type 3 (Radial) ==================== */

#define BP_SH23_LUT_N 1024

typedef struct bp_sh23_job {
    int y0, y1;
    int sh_type;
    bp_mat inv_ctm;
    bool has_bbox;
    double bbox[4];
    double x0, y0_c, r0;
    double x1, y1_c, r1;
    double dx, dy, dr, denom_axial, A_rad;
    double dom0, dom_span;
    bool ext0, ext1;
    const bp_sh_func_set *fn;
    const bp_cs_info *cs;
    const float (*rgb_lut)[4];
    const uint8_t *clip_mask;
    float alpha;
    bp_blend_mode bm;
    bp_surface *surf;
} bp_sh23_job;

static inline void bp_sh23_lut_sample(const float (*lut)[4], double sv,
                                      float *cr, float *cg, float *cb) {
    float f = (float)(sv * (double)(BP_SH23_LUT_N - 1));
    int k = (int)f;
    if (k < 0) k = 0;
    if (k >= BP_SH23_LUT_N - 1) {
        *cr = lut[BP_SH23_LUT_N - 1][0];
        *cg = lut[BP_SH23_LUT_N - 1][1];
        *cb = lut[BP_SH23_LUT_N - 1][2];
        return;
    }
    float t = f - (float)k;
    *cr = lut[k][0] + (lut[k + 1][0] - lut[k][0]) * t;
    *cg = lut[k][1] + (lut[k + 1][1] - lut[k][1]) * t;
    *cb = lut[k][2] + (lut[k + 1][2] - lut[k][2]) * t;
}

#if defined(__ARM_NEON) || defined(__aarch64__)
/* Fast vectorised loop for concentric radial shading with LUT, opaque NORMAL fill, no clip/bbox.
 * Handles both rgba8_direct (u8) and rgba (f32) surfaces, computing 4 pixels per iteration via
 * 2x float64x2_t vsqrtq_f64 when ext0 && ext1. */
static void bp_sh23_conc_fast(const bp_sh23_job *j, bp_mat inv, int w, double inv_dr,
                              const float (*lut)[4], double r0) {
    const bool ext0 = j->ext0, ext1 = j->ext1;
    const bool is_f32 = (j->surf->rgba != NULL);
    uint8_t *out8 = j->surf->rgba8_direct;
    float *outf = j->surf->rgba;
    const float32x4_t v_half = vdupq_n_f32(0.5f), v_255 = vdupq_n_f32(255.0f);
    const float32x4_t v_zero = vdupq_n_f32(0.0f), v_one = vdupq_n_f32(1.0f);
    const float32x4_t v_r0f = vdupq_n_f32((float)r0);
    const float32x4_t v_inv_drf = vdupq_n_f32((float)inv_dr);
    const float32x4_t v_lutnf = vdupq_n_f32((float)(BP_SH23_LUT_N - 1));
    const float32x4_t v_da4f = vdupq_n_f32((float)(inv.a * 4.0));
    const float32x4_t v_db4f = vdupq_n_f32((float)(inv.b * 4.0));
    const float a03[4] = {0.0f, (float)inv.a, (float)(inv.a * 2.0), (float)(inv.a * 3.0)};
    const float b03[4] = {0.0f, (float)inv.b, (float)(inv.b * 2.0), (float)(inv.b * 3.0)};
    const float32x4_t v_a03 = vld1q_f32(a03), v_b03 = vld1q_f32(b03);

    for (int py = j->y0; py < j->y1; py++) {
        const double cy = (double)py + 0.5;
        double qx = inv.a * 0.5 + inv.c * cy + inv.e - j->x0;
        double qy = inv.b * 0.5 + inv.d * cy + inv.f - j->y0_c;
        int px = 0;
        if (ext0 && ext1 && fabs(qx) < 1e6 && fabs(qy) < 1e6 &&
            fabs(qx + (double)w * inv.a) < 1e6 && fabs(qy + (double)w * inv.b) < 1e6) {
            float32x4_t vqx = vaddq_f32(vdupq_n_f32((float)qx), v_a03);
            float32x4_t vqy = vaddq_f32(vdupq_n_f32((float)qy), v_b03);
            uint8_t * restrict dp8 = is_f32 ? NULL : (out8 + (size_t)py * (size_t)w * 4u);
            float * restrict dpf = is_f32 ? (outf + (size_t)py * (size_t)w * 4u) : NULL;
            for (; px + 4 <= w; px += 4) {
                float32x4_t dist = vsqrtq_f32(vfmaq_f32(vmulq_f32(vqy, vqy), vqx, vqx));
                float32x4_t sv = vminq_f32(vmaxq_f32(vmulq_f32(vsubq_f32(dist, v_r0f), v_inv_drf), v_zero), v_one);
                float32x4_t vf = vmulq_f32(sv, v_lutnf);
                float fs[4];
                vst1q_f32(fs, vf);
                for (int lane = 0; lane < 4; lane++) {
                    float f = fs[lane];
                    int k = (int)f;
                    if (k < 0) k = 0;
                    float32x4_t l0;
                    if (k >= BP_SH23_LUT_N - 1) {
                        l0 = vld1q_f32(lut[BP_SH23_LUT_N - 1]);
                    } else {
                        float t = f - (float)k;
                        l0 = vld1q_f32(lut[k]);
                        float32x4_t l1 = vld1q_f32(lut[k + 1]);
                        l0 = vfmaq_n_f32(l0, vsubq_f32(l1, l0), t);
                    }
                    if (is_f32) {
                        vst1q_f32(dpf, vsetq_lane_f32(1.0f, l0, 3));
                        dpf += 4;
                    } else {
                        float32x4_t c = vminq_f32(vmaxq_f32(l0, v_zero), v_one);
                        uint32x4_t u = vcvtq_u32_f32(vfmaq_f32(v_half, c, v_255));
                        uint16x4_t h = vqmovn_u32(u);
                        uint8x8_t b = vqmovn_u16(vcombine_u16(h, h));
                        uint32_t o = (vget_lane_u32(vreinterpret_u32_u8(b), 0) & 0x00FFFFFFu) | 0xFF000000u;
                        memcpy(dp8, &o, 4u);
                        dp8 += 4;
                    }
                }
                vqx = vaddq_f32(vqx, v_da4f);
                vqy = vaddq_f32(vqy, v_db4f);
            }
            qx += (double)px * inv.a;
            qy += (double)px * inv.b;
        }
        uint8_t * restrict dp8 = is_f32 ? NULL : (out8 + ((size_t)py * (size_t)w + (size_t)px) * 4u);
        float * restrict dpf = is_f32 ? (outf + ((size_t)py * (size_t)w + (size_t)px) * 4u) : NULL;
        for (; px < w; px++, qx += inv.a, qy += inv.b) {
            double qy2 = qy * qy;
            double dist = sqrt(__builtin_fma(qx, qx, qy2));
            double sv = (dist - r0) * inv_dr;
            if (sv < 0.0) {
                if (!ext0) { if (is_f32) dpf += 4; else dp8 += 4; continue; }
                sv = 0.0;
            } else if (sv > 1.0) {
                if (!ext1) { if (is_f32) dpf += 4; else dp8 += 4; continue; }
                sv = 1.0;
            }
            float f = (float)(sv * (double)(BP_SH23_LUT_N - 1));
            int k = (int)f;
            if (k < 0) k = 0;
            float32x4_t l0;
            if (k >= BP_SH23_LUT_N - 1) {
                l0 = vld1q_f32(lut[BP_SH23_LUT_N - 1]);
            } else {
                float t = f - (float)k;
                l0 = vld1q_f32(lut[k]);
                float32x4_t l1 = vld1q_f32(lut[k + 1]);
                l0 = vfmaq_n_f32(l0, vsubq_f32(l1, l0), t);
            }
            if (is_f32) {
                vst1q_f32(dpf, vsetq_lane_f32(1.0f, l0, 3));
                dpf += 4;
            } else {
                float32x4_t c = vminq_f32(vmaxq_f32(l0, v_zero), v_one);
                uint32x4_t u = vcvtq_u32_f32(vfmaq_f32(v_half, c, v_255));
                uint16x4_t h = vqmovn_u32(u);
                uint8x8_t b = vqmovn_u16(vcombine_u16(h, h));
                uint32_t o = (vget_lane_u32(vreinterpret_u32_u8(b), 0) & 0x00FFFFFFu) | 0xFF000000u;
                memcpy(dp8, &o, 4u);
                dp8 += 4;
            }
        }
    }
}
#endif

static void *bp_sh23_worker(void *arg) {
    const bp_sh23_job *j = (const bp_sh23_job *)arg;
    bp_surface *surf = j->surf;
    const int w = surf->w;
    const bp_mat inv = j->inv_ctm;
    const bool has_bbox = j->has_bbox;
    const double *bbox = j->bbox;
    const double dom0 = j->dom0;
    const double dom_span = j->dom_span;
    const int n_comps = j->cs->n_comps;
    const float (*lut)[4] = j->rgb_lut;
    const bool opaque_normal = (!j->clip_mask && j->alpha >= 0.9999f && j->bm == BP_BM_NORMAL);

    if (j->sh_type == 2) {
        const double inv_den = 1.0 / j->denom_axial;
        const double ds_dx = (inv.a * j->dx + inv.b * j->dy) * inv_den;
        const double ds_dy = (inv.c * j->dx + inv.d * j->dy) * inv_den;
        const double s_base = ((inv.e - j->x0) * j->dx + (inv.f - j->y0_c) * j->dy) * inv_den;

        for (int py = j->y0; py < j->y1; py++) {
            const double cy = (double)py + 0.5;
            double sx = inv.a * 0.5 + inv.c * cy + inv.e;
            double sy = inv.b * 0.5 + inv.d * cy + inv.f;
            double s = s_base + 0.5 * ds_dx + cy * ds_dy;
            int idx = py * w;

            for (int px = 0; px < w; px++, idx++, sx += inv.a, sy += inv.b, s += ds_dx) {
                float ca = j->alpha;
                if (j->clip_mask) {
                    uint8_t cm = j->clip_mask[idx];
                    if (cm == 0) continue;
                    ca *= (float)cm * (1.0f / 255.0f);
                }
                if (has_bbox) {
                    if (sx < bbox[0] || sx > bbox[2] || sy < bbox[1] || sy > bbox[3]) continue;
                }

                double sv = s;
                if (sv < 0.0) {
                    if (!j->ext0) continue;
                    sv = 0.0;
                } else if (sv > 1.0) {
                    if (!j->ext1) continue;
                    sv = 1.0;
                }

                float cr, cg, cb;
                if (lut) {
                    bp_sh23_lut_sample(lut, sv, &cr, &cg, &cb);
                } else {
                    double t = dom0 + sv * dom_span;
                    double comps[BP_MAX_CS_COMPS] = {0};
                    bp_sh_func_eval(j->fn, t, comps, n_comps);
                    bp_cs_to_rgb(j->cs, comps, &cr, &cg, &cb);
                }
                if (opaque_normal) {
                    if (surf->rgba) {
                        float *dp = &surf->rgba[(size_t)idx * 4u];
                        dp[0] = cr; dp[1] = cg; dp[2] = cb; dp[3] = 1.0f;
                    } else {
                        uint8_t *dp = &surf->rgba8_direct[(size_t)idx * 4u];
                        dp[0] = bp_f32_to_u8(cr); dp[1] = bp_f32_to_u8(cg);
                        dp[2] = bp_f32_to_u8(cb); dp[3] = 255u;
                    }
                } else {
                    bp_composite_pixel(surf, idx, cr, cg, cb, ca, j->bm);
                }
            }
        }
    } else {
        /* ShadingType 3: Radial (exact ISO 32000-2 quadratic solver) */
        const double dx = j->dx, dy = j->dy, dr = j->dr;
        const double r0 = j->r0;
        const bool concentric = (fabs(dx) < 1e-12 && fabs(dy) < 1e-12 && dr > 1e-12 && r0 >= 0.0);

        if (concentric && lut) {
            const double inv_dr = 1.0 / dr;
#if defined(__ARM_NEON) || defined(__aarch64__)
            if (opaque_normal && !j->clip_mask && !has_bbox) {
                bp_sh23_conc_fast(j, inv, w, inv_dr, lut, r0);
                return NULL;
            }
#endif
            for (int py = j->y0; py < j->y1; py++) {
                const double cy = (double)py + 0.5;
                double qx = inv.a * 0.5 + inv.c * cy + inv.e - j->x0;
                double qy = inv.b * 0.5 + inv.d * cy + inv.f - j->y0_c;
                int idx = py * w;
                for (int px = 0; px < w; px++, idx++, qx += inv.a, qy += inv.b) {
                    float ca = j->alpha;
                    if (j->clip_mask) {
                        uint8_t cm = j->clip_mask[idx];
                        if (cm == 0) continue;
                        ca *= (float)cm * (1.0f / 255.0f);
                    }
                    if (has_bbox) {
                        double sx = qx + j->x0, sy = qy + j->y0_c;
                        if (sx < bbox[0] || sx > bbox[2] || sy < bbox[1] || sy > bbox[3]) continue;
                    }
                    double dist = sqrt(qx * qx + qy * qy);
                    double sv = (dist - r0) * inv_dr;
                    if (sv < 0.0) {
                        if (!j->ext0) continue;
                        sv = 0.0;
                    } else if (sv > 1.0) {
                        if (!j->ext1) continue;
                        sv = 1.0;
                    }
                    float cr, cg, cb;
                    bp_sh23_lut_sample(lut, sv, &cr, &cg, &cb);
                    if (opaque_normal) {
                        if (surf->rgba) {
                            float *dp = &surf->rgba[(size_t)idx * 4u];
                            dp[0] = cr; dp[1] = cg; dp[2] = cb; dp[3] = 1.0f;
                        } else {
                            uint8_t *dp = &surf->rgba8_direct[(size_t)idx * 4u];
                            dp[0] = bp_f32_to_u8(cr); dp[1] = bp_f32_to_u8(cg);
                            dp[2] = bp_f32_to_u8(cb); dp[3] = 255u;
                        }
                    } else {
                        bp_composite_pixel(surf, idx, cr, cg, cb, ca, j->bm);
                    }
                }
            }
            return NULL;
        }

        const double A = j->A_rad;
        const double r0_sq = r0 * r0;
        const double r0_dr = r0 * dr;
        const double a_scale = dx * dx + dy * dy + dr * dr + 1e-12;
        const bool is_linear = (fabs(A) < 1e-12 * a_scale);

        for (int py = j->y0; py < j->y1; py++) {
            const double cy = (double)py + 0.5;
            double sx = inv.a * 0.5 + inv.c * cy + inv.e;
            double sy = inv.b * 0.5 + inv.d * cy + inv.f;
            int idx = py * w;

            for (int px = 0; px < w; px++, idx++, sx += inv.a, sy += inv.b) {
                float ca = j->alpha;
                if (j->clip_mask) {
                    uint8_t cm = j->clip_mask[idx];
                    if (cm == 0) continue;
                    ca *= (float)cm * (1.0f / 255.0f);
                }
                if (has_bbox) {
                    if (sx < bbox[0] || sx > bbox[2] || sy < bbox[1] || sy > bbox[3]) continue;
                }

                double qx = sx - j->x0;
                double qy = sy - j->y0_c;
                double b = qx * dx + qy * dy + r0_dr;
                double C = qx * qx + qy * qy - r0_sq;

                double sv = 0.0;
                bool valid = false;

                if (is_linear) {
                    if (fabs(b) > 1e-15) {
                        double s = C / (2.0 * b);
                        if (r0 + s * dr >= -1e-9) {
                            if (s >= 0.0 && s <= 1.0) { sv = s; valid = true; }
                            else if (s < 0.0 && j->ext0) { sv = 0.0; valid = true; }
                            else if (s > 1.0 && j->ext1) { sv = 1.0; valid = true; }
                        }
                    }
                } else {
                    double disc4 = b * b - A * C;
                    if (disc4 < 0.0) {
                        double tol = 1e-12 * (b * b + fabs(A * C) + 1.0);
                        if (disc4 < -tol) continue;
                        disc4 = 0.0;
                    }
                    double sq = sqrt(disc4);
                    double s1, s2;
                    if (b >= 0.0) {
                        double q = b + sq;
                        s1 = (q != 0.0) ? (q / A) : 0.0;
                        s2 = (q != 0.0) ? (C / q) : 0.0;
                    } else {
                        double q = b - sq;
                        s1 = (q != 0.0) ? (q / A) : 0.0;
                        s2 = (q != 0.0) ? (C / q) : 0.0;
                    }
                    double s_hi = s1 >= s2 ? s1 : s2;
                    double s_lo = s1 >= s2 ? s2 : s1;

                    if (r0 + s_hi * dr >= -1e-9) {
                        if (s_hi >= 0.0 && s_hi <= 1.0) { sv = s_hi; valid = true; }
                        else if (s_hi < 0.0 && j->ext0) { sv = 0.0; valid = true; }
                        else if (s_hi > 1.0 && j->ext1) { sv = 1.0; valid = true; }
                    }
                    if (!valid && r0 + s_lo * dr >= -1e-9) {
                        if (s_lo >= 0.0 && s_lo <= 1.0) { sv = s_lo; valid = true; }
                        else if (s_lo < 0.0 && j->ext0) { sv = 0.0; valid = true; }
                        else if (s_lo > 1.0 && j->ext1) { sv = 1.0; valid = true; }
                    }
                }

                if (!valid) continue;

                float cr, cg, cb;
                if (lut) {
                    bp_sh23_lut_sample(lut, sv, &cr, &cg, &cb);
                } else {
                    double t = dom0 + sv * dom_span;
                    double comps[BP_MAX_CS_COMPS] = {0};
                    bp_sh_func_eval(j->fn, t, comps, n_comps);
                    bp_cs_to_rgb(j->cs, comps, &cr, &cg, &cb);
                }
                if (opaque_normal) {
                    if (surf->rgba) {
                        float *dp = &surf->rgba[(size_t)idx * 4u];
                        dp[0] = cr; dp[1] = cg; dp[2] = cb; dp[3] = 1.0f;
                    } else {
                        uint8_t *dp = &surf->rgba8_direct[(size_t)idx * 4u];
                        dp[0] = bp_f32_to_u8(cr); dp[1] = bp_f32_to_u8(cg);
                        dp[2] = bp_f32_to_u8(cb); dp[3] = 255u;
                    }
                } else {
                    bp_composite_pixel(surf, idx, cr, cg, cb, ca, j->bm);
                }
            }
        }
    }
    return NULL;
}

int bp_render_shading_type2_3(bp_doc *doc, bp_arena *arena, const bp_val *sh_dict,
                              bp_mat ctm, const uint8_t *clip_mask,
                              float alpha, bp_blend_mode bm, bp_surface *surf, int num_threads) {
    if (!doc || !arena || !sh_dict || !surf || (!surf->rgba && !surf->rgba8_direct) || surf->w <= 0 || surf->h <= 0) {
        return -1;
    }

    bp_val *resolved = bp_resolve(doc, arena, (bp_val *)sh_dict);
    if (!resolved) return -1;
    if (resolved->type == BP_VAL_STREAM) resolved = resolved->u.stream.dict;
    if (!resolved || resolved->type != BP_VAL_DICT) return -1;

    int sh_type = (int)bp_val_int(bp_dict_get_resolved(doc, arena, resolved, "ShadingType"), 0);
    if (sh_type != 2 && sh_type != 3) return -1;

    bp_mat inv_ctm;
    if (!bp_mat_invert(ctm, &inv_ctm)) return 0;

    double coords[6] = {0};
    int coords_len = 0;
    bp_val *coords_val = bp_dict_get_resolved(doc, arena, resolved, "Coords");
    if (!bp_read_num_array(doc, arena, coords_val, coords, 6, &coords_len)) return -1;
    if ((sh_type == 2 && coords_len < 4) || (sh_type == 3 && coords_len < 6)) return -1;

    double domain[2] = {0.0, 1.0};
    int dom_len = 0;
    bp_val *dom_val = bp_dict_get_resolved(doc, arena, resolved, "Domain");
    if (dom_val && bp_read_num_array(doc, arena, dom_val, domain, 2, &dom_len) && dom_len < 2) {
        domain[0] = 0.0; domain[1] = 1.0;
    }

    bool ext[2] = {false, false};
    bp_val *ext_val = bp_dict_get_resolved(doc, arena, resolved, "Extend");
    if (ext_val) bp_read_bool_pair(doc, arena, ext_val, ext);

    double bbox[4] = {0};
    bool has_bbox = false;
    bp_val *bbox_val = bp_dict_get_resolved(doc, arena, resolved, "BBox");
    if (bbox_val && bp_read_rect(doc, arena, bbox_val, bbox)) {
        if (bbox[0] > bbox[2]) { double tmp = bbox[0]; bbox[0] = bbox[2]; bbox[2] = tmp; }
        if (bbox[1] > bbox[3]) { double tmp = bbox[1]; bbox[1] = bbox[3]; bbox[3] = tmp; }
        has_bbox = true;
    }

    bp_cs_info cs;
    bp_val *cs_val = bp_dict_get_resolved(doc, arena, resolved, "ColorSpace");
    bp_cs_init(doc, arena, cs_val, &cs);
    if (cs.n_comps <= 0 || cs.n_comps > BP_MAX_CS_COMPS) {
        bp_cs_destroy(&cs);
        return -1;
    }

    bp_sh_func_set fn;
    bp_val *fn_val = bp_dict_get_resolved(doc, arena, resolved, "Function");
    if (!bp_sh_func_init(doc, arena, fn_val, &fn)) {
        bp_cs_destroy(&cs);
        return -1;
    }

    _Alignas(16) float rgb_lut[BP_SH23_LUT_N][4];
    for (int i = 0; i < BP_SH23_LUT_N; i++) {
        double sv = (double)i / (double)(BP_SH23_LUT_N - 1);
        double t = domain[0] + sv * (domain[1] - domain[0]);
        double comps[BP_MAX_CS_COMPS] = {0};
        bp_sh_func_eval(&fn, t, comps, cs.n_comps);
        bp_cs_to_rgb(&cs, comps, &rgb_lut[i][0], &rgb_lut[i][1], &rgb_lut[i][2]);
        rgb_lut[i][3] = 0.0f;
    }

    bp_sh23_job base_job;
    memset(&base_job, 0, sizeof(base_job));
    base_job.sh_type = sh_type;
    base_job.inv_ctm = inv_ctm;
    base_job.has_bbox = has_bbox;
    if (has_bbox) memcpy(base_job.bbox, bbox, sizeof(bbox));
    base_job.dom0 = domain[0];
    base_job.dom_span = domain[1] - domain[0];
    base_job.ext0 = ext[0];
    base_job.ext1 = ext[1];
    base_job.fn = &fn;
    base_job.cs = &cs;
    base_job.rgb_lut = rgb_lut;
    base_job.clip_mask = clip_mask;
    base_job.alpha = alpha;
    base_job.bm = bm;
    base_job.surf = surf;

    if (sh_type == 2) {
        base_job.x0 = coords[0];
        base_job.y0_c = coords[1];
        base_job.x1 = coords[2];
        base_job.y1_c = coords[3];
        base_job.dx = base_job.x1 - base_job.x0;
        base_job.dy = base_job.y1_c - base_job.y0_c;
        base_job.denom_axial = base_job.dx * base_job.dx + base_job.dy * base_job.dy;
        if (base_job.denom_axial < 1e-30) {
            bp_sh_func_destroy(&fn);
            bp_cs_destroy(&cs);
            return 0;
        }
    } else {
        base_job.x0 = coords[0];
        base_job.y0_c = coords[1];
        base_job.r0 = coords[2];
        base_job.x1 = coords[3];
        base_job.y1_c = coords[4];
        base_job.r1 = coords[5];
        base_job.dx = base_job.x1 - base_job.x0;
        base_job.dy = base_job.y1_c - base_job.y0_c;
        base_job.dr = base_job.r1 - base_job.r0;
        base_job.A_rad = base_job.dx * base_job.dx + base_job.dy * base_job.dy - base_job.dr * base_job.dr;
    }

    int nt = num_threads > 0 ? num_threads : 1;
    if ((size_t)surf->w * (size_t)surf->h < 65536u) nt = 1;
    if (nt > surf->h) nt = surf->h;
    if (nt > 64) nt = 64;

    if (nt <= 1) {
        base_job.y0 = 0;
        base_job.y1 = surf->h;
        bp_sh23_worker(&base_job);
    } else {
        bp_sh23_job jobs[64];
        for (int t = 0; t < nt; t++) {
            jobs[t] = base_job;
            jobs[t].y0 = (surf->h * t) / nt;
            jobs[t].y1 = (surf->h * (t + 1)) / nt;
        }
        bp_pool_run_range(nt, bp_sh23_worker, jobs, sizeof(jobs[0]));
    }

    bp_sh_func_destroy(&fn);
    bp_cs_destroy(&cs);
    return 0;
}

/* ==================== 2. Shading Type 5 (Lattice-Form Gouraud Mesh) ==================== */

typedef struct bp_mesh_vert {
    float dx, dy;
    float r, g, b;
} bp_mesh_vert;

#define BP_SH5_BLK_W 64

typedef struct bp_sh5_ctx {
    const uint8_t *stm_data;
    size_t stm_len;
    int bpc;
    int bpcomp;
    int vpr;
    int nrows;
    int n_stream_comps;
    size_t bytes_per_vert;
    bp_mat ctm;
    double xmin, xmax, ymin, ymax;
    double x_scale, y_scale;
    double m_ax, m_cx, m_ex;
    double m_by, m_dy, m_fy;
    double cmin[8], c_scale[8];
    bool fast_rgb8;
    bool lazy_rgb8;
    float lut0[256], lut1[256], lut2[256];
    float lut0_255[256], lut1_255[256], lut2_255[256];
    float *row_ymin;
    float *row_ymax;
    bp_mesh_vert *chunk_verts;
    float *chunk_dx;
    float *chunk_dy;
    float *blk_ymin;
    float *blk_ymax;
    float *blk_xmin;
    float *blk_xmax;
    int n_blks;
    bool direct_surf;
    uint8_t *out_rgba8;
    float *band_rgba[64];
    bool has_func;
    const bp_sh_func_set *fn;
    const bp_cs_info *cs;
    const uint8_t *clip_mask;
    float alpha;
    bp_blend_mode bm;
    bp_surface *surf;
} bp_sh5_ctx;

typedef struct bp_sh5_bounds_job {
    const bp_sh5_ctx *ctx;
    int r0, r1;
} bp_sh5_bounds_job;

typedef struct bp_sh5_job {
    const bp_sh5_ctx *ctx;
    int tid;
    int band_y0;
    int band_y1;
} bp_sh5_job;

static inline uint32_t bp_read_uint_be(const uint8_t *p, int nbytes) {
    uint32_t v = 0;
    for (int i = 0; i < nbytes; i++) {
        v = (v << 8) | (uint32_t)p[i];
    }
    return v;
}

static inline uint32_t bp_read_bits(const uint8_t *base, size_t *bit_pos, int nbits) {
    uint32_t v = 0;
    size_t pos = *bit_pos;
    for (int i = 0; i < nbits; i++) {
        uint8_t byte = base[pos >> 3];
        uint32_t bit = (byte >> (7 - (int)(pos & 7))) & 1u;
        v = (v << 1) | bit;
        pos++;
    }
    *bit_pos = pos;
    return v;
}

static void *bp_sh5_bounds_worker(void *arg) {
    const bp_sh5_bounds_job *job = (const bp_sh5_bounds_job *)arg;
    const bp_sh5_ctx *ctx = job->ctx;
    const int vpr = ctx->vpr;
    const int bpc = ctx->bpc;
    const int bpcomp = ctx->bpcomp;
    const size_t bpv = ctx->bytes_per_vert;
    const size_t row_bytes = (size_t)vpr * bpv;
    const double m_by = ctx->m_by, m_dy = ctx->m_dy, m_fy = ctx->m_fy;

    if (bpc == 16 && (bpcomp == 8 || bpcomp == 16)) {
        if (m_by == 0.0) {
            for (int r = job->r0; r < job->r1; r++) {
                const uint8_t *vp = ctx->stm_data + (size_t)r * row_bytes;
                float ymin = FLT_MAX, ymax = -FLT_MAX;
                for (int c = 0; c < vpr; c++, vp += bpv) {
                    uint32_t ry = ((uint32_t)vp[2] << 8) | (uint32_t)vp[3];
                    float dy = (float)(m_dy * (double)ry + m_fy);
                    if (dy < ymin) ymin = dy;
                    if (dy > ymax) ymax = dy;
                }
                ctx->row_ymin[r] = ymin;
                ctx->row_ymax[r] = ymax;
            }
        } else {
            for (int r = job->r0; r < job->r1; r++) {
                const uint8_t *vp = ctx->stm_data + (size_t)r * row_bytes;
                float ymin = FLT_MAX, ymax = -FLT_MAX;
                for (int c = 0; c < vpr; c++, vp += bpv) {
                    uint32_t rx = ((uint32_t)vp[0] << 8) | (uint32_t)vp[1];
                    uint32_t ry = ((uint32_t)vp[2] << 8) | (uint32_t)vp[3];
                    float dy = (float)(m_by * (double)rx + m_dy * (double)ry + m_fy);
                    if (dy < ymin) ymin = dy;
                    if (dy > ymax) ymax = dy;
                }
                ctx->row_ymin[r] = ymin;
                ctx->row_ymax[r] = ymax;
            }
        }
        return NULL;
    }

    const bool byte_aligned = (bpc == 8 || bpc == 16 || bpc == 24 || bpc == 32) &&
                              (bpcomp == 8 || bpcomp == 16);
    const int cb = bpc >> 3;
    for (int r = job->r0; r < job->r1; r++) {
        const uint8_t *p = ctx->stm_data + (size_t)r * row_bytes;
        float ymin = FLT_MAX, ymax = -FLT_MAX;
        for (int c = 0; c < vpr; c++) {
            const uint8_t *vp = p + (size_t)c * bpv;
            uint32_t rx, ry;
            if (byte_aligned) {
                rx = bp_read_uint_be(vp, cb);
                ry = bp_read_uint_be(vp + cb, cb);
            } else {
                size_t bit_pos = 0;
                rx = bp_read_bits(vp, &bit_pos, bpc);
                ry = bp_read_bits(vp, &bit_pos, bpc);
            }
            float dy = (float)(m_by * (double)rx + m_dy * (double)ry + m_fy);
            if (dy < ymin) ymin = dy;
            if (dy > ymax) ymax = dy;
        }
        ctx->row_ymin[r] = ymin;
        ctx->row_ymax[r] = ymax;
    }
    return NULL;
}

static void bp_unpack_mesh_row(const bp_sh5_ctx *ctx, int row_idx, bp_mesh_vert *out) {
    const size_t row_off = (size_t)row_idx * (size_t)ctx->vpr * ctx->bytes_per_vert;
    const uint8_t *p = ctx->stm_data + row_off;
    const int vpr = ctx->vpr;
    const double m_ax = ctx->m_ax, m_cx = ctx->m_cx, m_ex = ctx->m_ex;
    const double m_by = ctx->m_by, m_dy = ctx->m_dy, m_fy = ctx->m_fy;

    if (ctx->fast_rgb8) {
        const float *lut0 = ctx->lut0;
        const float *lut1 = ctx->lut1;
        const float *lut2 = ctx->lut2;
        const uint8_t *vp = p;
        for (int c = 0; c < vpr; c++, vp += 7) {
            uint32_t rx = ((uint32_t)vp[0] << 8) | (uint32_t)vp[1];
            uint32_t ry = ((uint32_t)vp[2] << 8) | (uint32_t)vp[3];
            out[c].dx = (float)(m_ax * (double)rx + m_cx * (double)ry + m_ex);
            out[c].dy = (float)(m_by * (double)rx + m_dy * (double)ry + m_fy);
            out[c].r = lut0[vp[4]];
            out[c].g = lut1[vp[5]];
            out[c].b = lut2[vp[6]];
        }
        return;
    }

    const int bpc = ctx->bpc;
    const int bpcomp = ctx->bpcomp;
    const int n_sc = ctx->n_stream_comps;
    const bool byte_aligned = (bpc == 8 || bpc == 16 || bpc == 24 || bpc == 32) &&
                              (bpcomp == 8 || bpcomp == 16);
    const int cb = bpc >> 3;
    const int compb = bpcomp >> 3;

    for (int c = 0; c < vpr; c++) {
        uint32_t rx, ry;
        double comps[BP_MAX_CS_COMPS] = {0};

        if (byte_aligned) {
            const uint8_t *vp = p + (size_t)c * ctx->bytes_per_vert;
            rx = bp_read_uint_be(vp, cb);
            vp += cb;
            ry = bp_read_uint_be(vp, cb);
            vp += cb;
            for (int k = 0; k < n_sc; k++) {
                uint32_t rc = bp_read_uint_be(vp, compb);
                vp += compb;
                comps[k] = ctx->cmin[k] + (double)rc * ctx->c_scale[k];
            }
        } else {
            const uint8_t *vp = p + (size_t)c * ctx->bytes_per_vert;
            size_t bit_pos = 0;
            rx = bp_read_bits(vp, &bit_pos, bpc);
            ry = bp_read_bits(vp, &bit_pos, bpc);
            for (int k = 0; k < n_sc; k++) {
                uint32_t rc = bp_read_bits(vp, &bit_pos, bpcomp);
                comps[k] = ctx->cmin[k] + (double)rc * ctx->c_scale[k];
            }
        }

        float dx = (float)(m_ax * (double)rx + m_cx * (double)ry + m_ex);
        float dy = (float)(m_by * (double)rx + m_dy * (double)ry + m_fy);

        float cr, cg, cb_col;
        if (ctx->has_func) {
            double cs_vals[BP_MAX_CS_COMPS] = {0};
            bp_sh_func_eval(ctx->fn, comps[0], cs_vals, ctx->cs->n_comps);
            bp_cs_to_rgb(ctx->cs, cs_vals, &cr, &cg, &cb_col);
        } else {
            bp_cs_to_rgb(ctx->cs, comps, &cr, &cg, &cb_col);
        }

        out[c].dx = dx;
        out[c].dy = dy;
        out[c].r = cr;
        out[c].g = cg;
        out[c].b = cb_col;
    }
}

static inline int bp_fast_floorf(float x) {
    int i = (int)x;
    return i - (x < (float)i);
}

static inline void bp_sh5_write_px(float *out_f, uint8_t *out_u8, size_t px_idx,
                                   float r, float g, float b) {
    if (out_f) {
        float *p = out_f + px_idx * 4u;
        p[0] = r; p[1] = g; p[2] = b; p[3] = 1.0f;
    } else {
        uint8_t *p = out_u8 + px_idx * 4u;
        p[0] = (uint8_t)(r * 255.0f + 0.5f);
        p[1] = (uint8_t)(g * 255.0f + 0.5f);
        p[2] = (uint8_t)(b * 255.0f + 0.5f);
        p[3] = 255u;
    }
}

static inline void bp_rasterize_tri_band(const bp_mesh_vert *pa,
                                         const bp_mesh_vert *pb,
                                         const bp_mesh_vert *pc,
                                         int w, int band_y0, int band_y1,
                                         int out_y_base, float *out_rgba, uint8_t *out_rgba8) {
    float area2 = (pb->dx - pa->dx) * (pc->dy - pa->dy) - (pb->dy - pa->dy) * (pc->dx - pa->dx);
    if (fabsf(area2) < 1e-8f) return;
    if (area2 < 0.0f) {
        const bp_mesh_vert *tmp = pb;
        pb = pc;
        pc = tmp;
        area2 = -area2;
    }

    const bp_mesh_vert a = *pa, b = *pb, c = *pc;
    float fxmin = bp_minf(a.dx, bp_minf(b.dx, c.dx));
    float fxmax = bp_maxf(a.dx, bp_maxf(b.dx, c.dx));
    float fymin = bp_minf(a.dy, bp_minf(b.dy, c.dy));
    float fymax = bp_maxf(a.dy, bp_maxf(b.dy, c.dy));

    if (fxmax < 0.499f || fxmin > (float)w - 0.499f) return;
    if (fymax < (float)band_y0 + 0.499f || fymin > (float)band_y1 - 0.499f) return;

    float cxmin = fxmin > -1.0f ? fxmin : -1.0f;
    float cxmax = fxmax < (float)w + 1.0f ? fxmax : (float)w + 1.0f;
    float cymin = fymin > (float)band_y0 - 1.0f ? fymin : (float)band_y0 - 1.0f;
    float cymax = fymax < (float)band_y1 + 1.0f ? fymax : (float)band_y1 + 1.0f;

    int ix0 = bp_fast_floorf(cxmin - 0.5005f) + 1;
    int ix1 = bp_fast_floorf(cxmax - 0.4995f);
    int iy0 = bp_fast_floorf(cymin - 0.5005f) + 1;
    int iy1 = bp_fast_floorf(cymax - 0.4995f);

    if (ix0 < 0) ix0 = 0;
    if (ix1 >= w) ix1 = w - 1;
    if (iy0 < band_y0) iy0 = band_y0;
    if (iy1 >= band_y1) iy1 = band_y1 - 1;
    if (ix0 > ix1 || iy0 > iy1) return;

    const float a0_dx = -(c.dy - b.dy), a0_dy = (c.dx - b.dx);
    const float a1_dx = -(a.dy - c.dy), a1_dy = (a.dx - c.dx);
    const float a2_dx = -(b.dy - a.dy), a2_dy = (b.dx - a.dx);

    /* Fast path for sub-pixel 1x1 bounding box (vast majority of dense meshes) */
    if (ix0 == ix1 && iy0 == iy1) {
        const float cx = (float)ix0 + 0.5f;
        const float cy = (float)iy0 + 0.5f;
        const float eps0 = -1e-4f * (fabsf(a0_dx) + fabsf(a0_dy));
        float e0 = a0_dy * (cy - b.dy) + a0_dx * (cx - b.dx);
        if (e0 < eps0) return;
        const float eps1 = -1e-4f * (fabsf(a1_dx) + fabsf(a1_dy));
        float e1 = a1_dy * (cy - c.dy) + a1_dx * (cx - c.dx);
        if (e1 < eps1) return;
        const float eps2 = -1e-4f * (fabsf(a2_dx) + fabsf(a2_dy));
        float e2 = a2_dy * (cy - a.dy) + a2_dx * (cx - a.dx);
        if (e2 < eps2) return;

        const float inv_area2 = 1.0f / area2;
        float w0 = e0 * inv_area2;
        float w1 = e1 * inv_area2;
        size_t px_idx = (size_t)(iy0 - out_y_base) * (size_t)w + (size_t)ix0;
        bp_sh5_write_px(out_rgba, out_rgba8, px_idx,
                        bp_clampf(c.r + w0 * (a.r - c.r) + w1 * (b.r - c.r), 0.0f, 1.0f),
                        bp_clampf(c.g + w0 * (a.g - c.g) + w1 * (b.g - c.g), 0.0f, 1.0f),
                        bp_clampf(c.b + w0 * (a.b - c.b) + w1 * (b.b - c.b), 0.0f, 1.0f));
        return;
    }

    const float eps0 = -1e-4f * (fabsf(a0_dx) + fabsf(a0_dy));
    const float eps1 = -1e-4f * (fabsf(a1_dx) + fabsf(a1_dy));
    const float eps2 = -1e-4f * (fabsf(a2_dx) + fabsf(a2_dy));
    const float inv_area2 = 1.0f / area2;
    const float dr0 = (a.r - c.r) * inv_area2, dr1 = (b.r - c.r) * inv_area2;
    const float dg0 = (a.g - c.g) * inv_area2, dg1 = (b.g - c.g) * inv_area2;
    const float db0 = (a.b - c.b) * inv_area2, db1 = (b.b - c.b) * inv_area2;
    const float start_x = (float)ix0 + 0.5f;

#ifdef __AVX2__
    if (ix1 - ix0 >= 7) {
        const __m256 v_step = _mm256_setr_ps(0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f);
        const __m256 va0_dx = _mm256_set1_ps(a0_dx);
        const __m256 va1_dx = _mm256_set1_ps(a1_dx);
        const __m256 va2_dx = _mm256_set1_ps(a2_dx);
        const __m256 va0_step8 = _mm256_set1_ps(a0_dx * 8.0f);
        const __m256 va1_step8 = _mm256_set1_ps(a1_dx * 8.0f);
        const __m256 va2_step8 = _mm256_set1_ps(a2_dx * 8.0f);
        const __m256 veps0 = _mm256_set1_ps(eps0);
        const __m256 veps1 = _mm256_set1_ps(eps1);
        const __m256 veps2 = _mm256_set1_ps(eps2);
        const __m256 vcr = _mm256_set1_ps(c.r), vcg = _mm256_set1_ps(c.g), vcb = _mm256_set1_ps(c.b);
        const __m256 vdr0 = _mm256_set1_ps(dr0), vdr1 = _mm256_set1_ps(dr1);
        const __m256 vdg0 = _mm256_set1_ps(dg0), vdg1 = _mm256_set1_ps(dg1);
        const __m256 vdb0 = _mm256_set1_ps(db0), vdb1 = _mm256_set1_ps(db1);
        const __m256 vzero = _mm256_setzero_ps();
        const __m256 vone  = _mm256_set1_ps(1.0f);
        for (int py = iy0; py <= iy1; py++) {
            const float cy = (float)py + 0.5f;
            float e0 = a0_dy * (cy - b.dy) + a0_dx * (start_x - b.dx);
            float e1 = a1_dy * (cy - c.dy) + a1_dx * (start_x - c.dx);
            float e2 = a2_dy * (cy - a.dy) + a2_dx * (start_x - a.dx);
            size_t px_idx = (size_t)(py - out_y_base) * (size_t)w + (size_t)ix0;
            int px = ix0;
            __m256 ve0 = _mm256_add_ps(_mm256_set1_ps(e0), _mm256_mul_ps(v_step, va0_dx));
            __m256 ve1 = _mm256_add_ps(_mm256_set1_ps(e1), _mm256_mul_ps(v_step, va1_dx));
            __m256 ve2 = _mm256_add_ps(_mm256_set1_ps(e2), _mm256_mul_ps(v_step, va2_dx));
            for (; px + 7 <= ix1; px += 8, px_idx += 8) {
                __m256 m0 = _mm256_cmp_ps(ve0, veps0, _CMP_GE_OQ);
                __m256 m1 = _mm256_cmp_ps(ve1, veps1, _CMP_GE_OQ);
                __m256 m2 = _mm256_cmp_ps(ve2, veps2, _CMP_GE_OQ);
                int mask = _mm256_movemask_ps(_mm256_and_ps(_mm256_and_ps(m0, m1), m2));
                if (mask) {
                    __m256 vr = _mm256_min_ps(vone, _mm256_max_ps(vzero,
                                _mm256_add_ps(vcr, _mm256_add_ps(_mm256_mul_ps(ve0, vdr0), _mm256_mul_ps(ve1, vdr1)))));
                    __m256 vg = _mm256_min_ps(vone, _mm256_max_ps(vzero,
                                _mm256_add_ps(vcg, _mm256_add_ps(_mm256_mul_ps(ve0, vdg0), _mm256_mul_ps(ve1, vdg1)))));
                    __m256 vb = _mm256_min_ps(vone, _mm256_max_ps(vzero,
                                _mm256_add_ps(vcb, _mm256_add_ps(_mm256_mul_ps(ve0, vdb0), _mm256_mul_ps(ve1, vdb1)))));
                    float rb[8], gb[8], bb[8];
                    _mm256_storeu_ps(rb, vr);
                    _mm256_storeu_ps(gb, vg);
                    _mm256_storeu_ps(bb, vb);
                    if (mask == 0xFF && out_rgba) {
                        float *dst = out_rgba + px_idx * 4u;
                        for (int k = 0; k < 8; k++, dst += 4) {
                            dst[0] = rb[k]; dst[1] = gb[k]; dst[2] = bb[k]; dst[3] = 1.0f;
                        }
                    } else {
                        unsigned um = (unsigned)mask;
                        while (um) {
                            int k = __builtin_ctz(um);
                            um &= um - 1u;
                            bp_sh5_write_px(out_rgba, out_rgba8, px_idx + (size_t)k, rb[k], gb[k], bb[k]);
                        }
                    }
                }
                ve0 = _mm256_add_ps(ve0, va0_step8);
                ve1 = _mm256_add_ps(ve1, va1_step8);
                ve2 = _mm256_add_ps(ve2, va2_step8);
            }
            int adv = px - ix0;
            e0 += a0_dx * (float)adv;
            e1 += a1_dx * (float)adv;
            e2 += a2_dx * (float)adv;
            for (; px <= ix1; px++, px_idx++) {
                if (e0 >= eps0 && e1 >= eps1 && e2 >= eps2) {
                    bp_sh5_write_px(out_rgba, out_rgba8, px_idx,
                                    bp_clampf(c.r + e0 * dr0 + e1 * dr1, 0.0f, 1.0f),
                                    bp_clampf(c.g + e0 * dg0 + e1 * dg1, 0.0f, 1.0f),
                                    bp_clampf(c.b + e0 * db0 + e1 * db1, 0.0f, 1.0f));
                }
                e0 += a0_dx;
                e1 += a1_dx;
                e2 += a2_dx;
            }
        }
        return;
    }
#elif defined(__ARM_NEON) || defined(__aarch64__)
    if (ix1 - ix0 >= 3) {
        static const float s_step4[4] = {0.0f, 1.0f, 2.0f, 3.0f};
        static const uint32_t s_bits4[4] = {1u, 2u, 4u, 8u};
        const float32x4_t v_step = vld1q_f32(s_step4);
        const uint32x4_t v_bits = vld1q_u32(s_bits4);
        const float32x4_t va0_dx = vdupq_n_f32(a0_dx);
        const float32x4_t va1_dx = vdupq_n_f32(a1_dx);
        const float32x4_t va2_dx = vdupq_n_f32(a2_dx);
        const float32x4_t va0_step4 = vdupq_n_f32(a0_dx * 4.0f);
        const float32x4_t va1_step4 = vdupq_n_f32(a1_dx * 4.0f);
        const float32x4_t va2_step4 = vdupq_n_f32(a2_dx * 4.0f);
        const float32x4_t veps0 = vdupq_n_f32(eps0);
        const float32x4_t veps1 = vdupq_n_f32(eps1);
        const float32x4_t veps2 = vdupq_n_f32(eps2);
        const float32x4_t vcr = vdupq_n_f32(c.r), vcg = vdupq_n_f32(c.g), vcb = vdupq_n_f32(c.b);
        const float32x4_t vdr0 = vdupq_n_f32(dr0), vdr1 = vdupq_n_f32(dr1);
        const float32x4_t vdg0 = vdupq_n_f32(dg0), vdg1 = vdupq_n_f32(dg1);
        const float32x4_t vdb0 = vdupq_n_f32(db0), vdb1 = vdupq_n_f32(db1);
        const float32x4_t vzero = vdupq_n_f32(0.0f);
        const float32x4_t vone  = vdupq_n_f32(1.0f);
        for (int py = iy0; py <= iy1; py++) {
            const float cy = (float)py + 0.5f;
            float e0 = a0_dy * (cy - b.dy) + a0_dx * (start_x - b.dx);
            float e1 = a1_dy * (cy - c.dy) + a1_dx * (start_x - c.dx);
            float e2 = a2_dy * (cy - a.dy) + a2_dx * (start_x - a.dx);
            size_t px_idx = (size_t)(py - out_y_base) * (size_t)w + (size_t)ix0;
            int px = ix0;
            float32x4_t ve0 = vfmaq_f32(vdupq_n_f32(e0), v_step, va0_dx);
            float32x4_t ve1 = vfmaq_f32(vdupq_n_f32(e1), v_step, va1_dx);
            float32x4_t ve2 = vfmaq_f32(vdupq_n_f32(e2), v_step, va2_dx);
            for (; px + 3 <= ix1; px += 4, px_idx += 4) {
                uint32x4_t m0 = vcgeq_f32(ve0, veps0);
                uint32x4_t m1 = vcgeq_f32(ve1, veps1);
                uint32x4_t m2 = vcgeq_f32(ve2, veps2);
                uint32x4_t mall = vandq_u32(vandq_u32(m0, m1), m2);
                if (vmaxvq_u32(mall) != 0u) {
                    float32x4_t vr = vminq_f32(vone, vmaxq_f32(vzero, vfmaq_f32(vfmaq_f32(vcr, ve0, vdr0), ve1, vdr1)));
                    float32x4_t vg = vminq_f32(vone, vmaxq_f32(vzero, vfmaq_f32(vfmaq_f32(vcg, ve0, vdg0), ve1, vdg1)));
                    float32x4_t vb = vminq_f32(vone, vmaxq_f32(vzero, vfmaq_f32(vfmaq_f32(vcb, ve0, vdb0), ve1, vdb1)));
                    if (vminvq_u32(mall) != 0u && out_rgba) {
                        float32x4x4_t rgba4;
                        rgba4.val[0] = vr;
                        rgba4.val[1] = vg;
                        rgba4.val[2] = vb;
                        rgba4.val[3] = vone;
                        vst4q_f32(out_rgba + px_idx * 4u, rgba4);
                    } else {
                        float rb[4], gb[4], bb[4];
                        vst1q_f32(rb, vr);
                        vst1q_f32(gb, vg);
                        vst1q_f32(bb, vb);
                        unsigned um = vaddvq_u32(vandq_u32(mall, v_bits));
                        while (um) {
                            int k = __builtin_ctz(um);
                            um &= um - 1u;
                            bp_sh5_write_px(out_rgba, out_rgba8, px_idx + (size_t)k, rb[k], gb[k], bb[k]);
                        }
                    }
                }
                ve0 = vaddq_f32(ve0, va0_step4);
                ve1 = vaddq_f32(ve1, va1_step4);
                ve2 = vaddq_f32(ve2, va2_step4);
            }
            int adv = px - ix0;
            e0 += a0_dx * (float)adv;
            e1 += a1_dx * (float)adv;
            e2 += a2_dx * (float)adv;
            for (; px <= ix1; px++, px_idx++) {
                if (e0 >= eps0 && e1 >= eps1 && e2 >= eps2) {
                    bp_sh5_write_px(out_rgba, out_rgba8, px_idx,
                                    bp_clampf(c.r + e0 * dr0 + e1 * dr1, 0.0f, 1.0f),
                                    bp_clampf(c.g + e0 * dg0 + e1 * dg1, 0.0f, 1.0f),
                                    bp_clampf(c.b + e0 * db0 + e1 * db1, 0.0f, 1.0f));
                }
                e0 += a0_dx;
                e1 += a1_dx;
                e2 += a2_dx;
            }
        }
        return;
    }
#endif

    for (int py = iy0; py <= iy1; py++) {
        const float cy = (float)py + 0.5f;
        float e0 = a0_dy * (cy - b.dy) + a0_dx * (start_x - b.dx);
        float e1 = a1_dy * (cy - c.dy) + a1_dx * (start_x - c.dx);
        float e2 = a2_dy * (cy - a.dy) + a2_dx * (start_x - a.dx);
        size_t px_idx = (size_t)(py - out_y_base) * (size_t)w + (size_t)ix0;
        for (int px = ix0; px <= ix1; px++, px_idx++) {
            if (e0 >= eps0 && e1 >= eps1 && e2 >= eps2) {
                bp_sh5_write_px(out_rgba, out_rgba8, px_idx,
                                bp_clampf(c.r + e0 * dr0 + e1 * dr1, 0.0f, 1.0f),
                                bp_clampf(c.g + e0 * dg0 + e1 * dg1, 0.0f, 1.0f),
                                bp_clampf(c.b + e0 * db0 + e1 * db1, 0.0f, 1.0f));
            }
            e0 += a0_dx;
            e1 += a1_dx;
            e2 += a2_dx;
        }
    }
}

static inline bool bp_tri_hit_1px(const bp_mesh_vert * restrict a,
                                  const bp_mesh_vert * restrict b,
                                  const bp_mesh_vert * restrict c,
                                  float cx, float cy,
                                  float * restrict out_f, uint8_t * restrict out_u8, size_t px_idx) {
    float area2 = (b->dx - a->dx) * (c->dy - a->dy) - (b->dy - a->dy) * (c->dx - a->dx);
    if (fabsf(area2) < 1e-8f) return false;
    float sign = (area2 > 0.0f) ? 1.0f : -1.0f;

    float a0_dx = b->dy - c->dy, a0_dy = c->dx - b->dx;
    float e0 = sign * (a0_dy * (cy - b->dy) + a0_dx * (cx - b->dx));
    if (e0 < -1e-4f * (fabsf(a0_dx) + fabsf(a0_dy))) return false;

    float a1_dx = c->dy - a->dy, a1_dy = a->dx - c->dx;
    float e1 = sign * (a1_dy * (cy - c->dy) + a1_dx * (cx - c->dx));
    if (e1 < -1e-4f * (fabsf(a1_dx) + fabsf(a1_dy))) return false;

    float a2_dx = a->dy - b->dy, a2_dy = b->dx - a->dx;
    float e2 = sign * (a2_dy * (cy - a->dy) + a2_dx * (cx - a->dx));
    if (e2 < -1e-4f * (fabsf(a2_dx) + fabsf(a2_dy))) return false;

    float inv_abs_area2 = 1.0f / fabsf(area2);
    float w0 = e0 * inv_abs_area2;
    float w1 = e1 * inv_abs_area2;
    float w2 = 1.0f - w0 - w1;
    bp_sh5_write_px(out_f, out_u8, px_idx,
                    bp_clampf(w0 * a->r + w1 * b->r + w2 * c->r, 0.0f, 1.0f),
                    bp_clampf(w0 * a->g + w1 * b->g + w2 * c->g, 0.0f, 1.0f),
                    bp_clampf(w0 * a->b + w1 * b->b + w2 * c->b, 0.0f, 1.0f));
    return true;
}

static inline void bp_quad_raster_band(const bp_mesh_vert * restrict v00,
                                       const bp_mesh_vert * restrict v10,
                                       const bp_mesh_vert * restrict v01,
                                       const bp_mesh_vert * restrict v11,
                                       int w, int band_y0, int band_y1,
                                       float f_by0, float f_by1, float fw,
                                       int out_y_base, float * restrict out_rgba, uint8_t * restrict out_rgba8) {
    float qymin = bp_minf(bp_minf(v00->dy, v10->dy), bp_minf(v01->dy, v11->dy));
    float qymax = bp_maxf(bp_maxf(v00->dy, v10->dy), bp_maxf(v01->dy, v11->dy));
    if (qymax < f_by0 + 0.499f || qymin > f_by1 - 0.499f) return;

    float qxmin = bp_minf(bp_minf(v00->dx, v10->dx), bp_minf(v01->dx, v11->dx));
    float qxmax = bp_maxf(bp_maxf(v00->dx, v10->dx), bp_maxf(v01->dx, v11->dx));
    if (qxmax < 0.499f || qxmin > fw - 0.499f) return;

    float cxmin = qxmin > -1.0f ? qxmin : -1.0f;
    float cxmax = qxmax < fw + 1.0f ? qxmax : fw + 1.0f;
    float cymin = qymin > f_by0 - 1.0f ? qymin : f_by0 - 1.0f;
    float cymax = qymax < f_by1 + 1.0f ? qymax : f_by1 + 1.0f;

    int px0 = bp_fast_floorf(cxmin - 0.5005f) + 1;
    int px1 = bp_fast_floorf(cxmax - 0.4995f);
    if (px0 < 0) px0 = 0;
    if (px1 >= w) px1 = w - 1;
    if (px0 > px1) return;

    int py0 = bp_fast_floorf(cymin - 0.5005f) + 1;
    int py1 = bp_fast_floorf(cymax - 0.4995f);
    if (py0 < band_y0) py0 = band_y0;
    if (py1 >= band_y1) py1 = band_y1 - 1;
    if (py0 > py1) return;

    if (px0 == px1 && py0 == py1) {
        float cx = (float)px0 + 0.5f;
        float cy = (float)py0 + 0.5f;
        size_t px_idx = (size_t)(py0 - out_y_base) * (size_t)w + (size_t)px0;
        /* Draw tri 2 first: in painter's order tri 2 overwrites tri 1, so skip tri 1 if tri 2 hits */
        if (!bp_tri_hit_1px(v10, v11, v01, cx, cy, out_rgba, out_rgba8, px_idx)) {
            bp_tri_hit_1px(v00, v10, v01, cx, cy, out_rgba, out_rgba8, px_idx);
        }
        return;
    }

    bp_rasterize_tri_band(v00, v10, v01, w, band_y0, band_y1, out_y_base, out_rgba, out_rgba8);
    bp_rasterize_tri_band(v10, v11, v01, w, band_y0, band_y1, out_y_base, out_rgba, out_rgba8);
}

static inline bool bp_tri_hit_1px_geom(float ax, float ay, float bx, float by, float cx_v, float cy_v,
                                       float px, float py, float *out_w0, float *out_w1) {
    float area2 = (bx - ax) * (cy_v - ay) - (by - ay) * (cx_v - ax);
    if (fabsf(area2) < 1e-8f) return false;
    float sign = (area2 > 0.0f) ? 1.0f : -1.0f;

    float a0_dx = by - cy_v, a0_dy = cx_v - bx;
    float e0 = sign * (a0_dy * (py - by) + a0_dx * (px - bx));
    if (e0 < -1e-4f * (fabsf(a0_dx) + fabsf(a0_dy))) return false;

    float a1_dx = cy_v - ay, a1_dy = ax - cx_v;
    float e1 = sign * (a1_dy * (py - cy_v) + a1_dx * (px - cx_v));
    if (e1 < -1e-4f * (fabsf(a1_dx) + fabsf(a1_dy))) return false;

    float a2_dx = ay - by, a2_dy = bx - ax;
    float e2 = sign * (a2_dy * (py - ay) + a2_dx * (px - ax));
    if (e2 < -1e-4f * (fabsf(a2_dx) + fabsf(a2_dy))) return false;

    float inv_abs_area2 = 1.0f / fabsf(area2);
    *out_w0 = e0 * inv_abs_area2;
    *out_w1 = e1 * inv_abs_area2;
    return true;
}

static inline void bp_rasterize_tri_band_lazy(const bp_sh5_ctx * restrict ctx,
                                              float ax, float ay, size_t ia,
                                              float bx, float by, size_t ib,
                                              float cx, float cy, size_t ic,
                                              int w, int band_y0, int band_y1,
                                              int out_y_base, float * restrict out_rgba, uint8_t * restrict out_rgba8) {
    float area2 = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (fabsf(area2) < 1e-8f) return;
    if (area2 < 0.0f) {
        float tx = bx, ty = by; size_t ti = ib;
        bx = cx; by = cy; ib = ic;
        cx = tx; cy = ty; ic = ti;
        area2 = -area2;
    }

    float fxmin = bp_minf(ax, bp_minf(bx, cx));
    float fxmax = bp_maxf(ax, bp_maxf(bx, cx));
    float fymin = bp_minf(ay, bp_minf(by, cy));
    float fymax = bp_maxf(ay, bp_maxf(by, cy));
    if (fxmax < 0.499f || fxmin > (float)w - 0.499f) return;
    if (fymax < (float)band_y0 + 0.499f || fymin > (float)band_y1 - 0.499f) return;

    float cxmin = fxmin > -1.0f ? fxmin : -1.0f;
    float cxmax = fxmax < (float)w + 1.0f ? fxmax : (float)w + 1.0f;
    float cymin = fymin > (float)band_y0 - 1.0f ? fymin : (float)band_y0 - 1.0f;
    float cymax = fymax < (float)band_y1 + 1.0f ? fymax : (float)band_y1 + 1.0f;

    int ix0 = bp_fast_floorf(cxmin - 0.5005f) + 1;
    int ix1 = bp_fast_floorf(cxmax - 0.4995f);
    int iy0 = bp_fast_floorf(cymin - 0.5005f) + 1;
    int iy1 = bp_fast_floorf(cymax - 0.4995f);
    if (ix0 < 0) ix0 = 0;
    if (ix1 >= w) ix1 = w - 1;
    if (iy0 < band_y0) iy0 = band_y0;
    if (iy1 >= band_y1) iy1 = band_y1 - 1;
    if (ix0 > ix1 || iy0 > iy1) return;

    const uint8_t *stm = ctx->stm_data;
    const float *lut0 = ctx->lut0, *lut1 = ctx->lut1, *lut2 = ctx->lut2;

    if (ix1 - ix0 >= 7) {
        const uint8_t *pa = stm + ia * 7u + 4u;
        const uint8_t *pb = stm + ib * 7u + 4u;
        const uint8_t *pc = stm + ic * 7u + 4u;
        bp_mesh_vert va = {ax, ay, lut0[pa[0]], lut1[pa[1]], lut2[pa[2]]};
        bp_mesh_vert vb = {bx, by, lut0[pb[0]], lut1[pb[1]], lut2[pb[2]]};
        bp_mesh_vert vc = {cx, cy, lut0[pc[0]], lut1[pc[1]], lut2[pc[2]]};
        bp_rasterize_tri_band(&va, &vb, &vc, w, band_y0, band_y1, out_y_base, out_rgba, out_rgba8);
        return;
    }

    const float a0_dx = by - cy, a0_dy = cx - bx;
    const float a1_dx = cy - ay, a1_dy = ax - cx;
    const float a2_dx = ay - by, a2_dy = bx - ax;
    const float eps0 = -1e-4f * (fabsf(a0_dx) + fabsf(a0_dy));
    const float eps1 = -1e-4f * (fabsf(a1_dx) + fabsf(a1_dy));
    const float eps2 = -1e-4f * (fabsf(a2_dx) + fabsf(a2_dy));
    const float start_x = (float)ix0 + 0.5f;

    bool loaded = false;
    float cr = 0.0f, cg = 0.0f, cb = 0.0f;
    float dr0 = 0.0f, dr1 = 0.0f, dg0 = 0.0f, dg1 = 0.0f, db0 = 0.0f, db1 = 0.0f;

    for (int py = iy0; py <= iy1; py++) {
        const float pyc = (float)py + 0.5f;
        float e0 = a0_dy * (pyc - by) + a0_dx * (start_x - bx);
        float e1 = a1_dy * (pyc - cy) + a1_dx * (start_x - cx);
        float e2 = a2_dy * (pyc - ay) + a2_dx * (start_x - ax);
        size_t px_idx = (size_t)(py - out_y_base) * (size_t)w + (size_t)ix0;
        for (int px = ix0; px <= ix1; px++, px_idx++) {
            if (e0 >= eps0 && e1 >= eps1 && e2 >= eps2) {
                if (!loaded) {
                    const float inv_area2 = 1.0f / area2;
                    const uint8_t *pa = stm + ia * 7u + 4u;
                    const uint8_t *pb = stm + ib * 7u + 4u;
                    const uint8_t *pc = stm + ic * 7u + 4u;
                    float ar = lut0[pa[0]], ag = lut1[pa[1]], ab = lut2[pa[2]];
                    float br = lut0[pb[0]], bg = lut1[pb[1]], bb = lut2[pb[2]];
                    cr = lut0[pc[0]]; cg = lut1[pc[1]]; cb = lut2[pc[2]];
                    dr0 = (ar - cr) * inv_area2; dr1 = (br - cr) * inv_area2;
                    dg0 = (ag - cg) * inv_area2; dg1 = (bg - cg) * inv_area2;
                    db0 = (ab - cb) * inv_area2; db1 = (bb - cb) * inv_area2;
                    loaded = true;
                }
                bp_sh5_write_px(out_rgba, out_rgba8, px_idx,
                                bp_clampf(cr + e0 * dr0 + e1 * dr1, 0.0f, 1.0f),
                                bp_clampf(cg + e0 * dg0 + e1 * dg1, 0.0f, 1.0f),
                                bp_clampf(cb + e0 * db0 + e1 * db1, 0.0f, 1.0f));
            }
            e0 += a0_dx;
            e1 += a1_dx;
            e2 += a2_dx;
        }
    }
}

static inline void bp_quad_raster_band_lazy(const bp_sh5_ctx * restrict ctx, int r, int qc,
                                            int w, int band_y0, int band_y1,
                                            float f_by0, float f_by1, float fw,
                                            int out_y_base, float * restrict out_rgba, uint8_t * restrict out_rgba8) {
    const int vpr = ctx->vpr;
    const size_t i00 = (size_t)r * (size_t)vpr + (size_t)qc;
    const size_t i01 = i00 + (size_t)vpr;
    const float x00 = ctx->chunk_dx[i00],     x10 = ctx->chunk_dx[i00 + 1];
    const float x01 = ctx->chunk_dx[i01],     x11 = ctx->chunk_dx[i01 + 1];
    const float y00 = ctx->chunk_dy[i00],     y10 = ctx->chunk_dy[i00 + 1];
    const float y01 = ctx->chunk_dy[i01],     y11 = ctx->chunk_dy[i01 + 1];

    float qymin = bp_minf(bp_minf(y00, y10), bp_minf(y01, y11));
    float qymax = bp_maxf(bp_maxf(y00, y10), bp_maxf(y01, y11));
    if (qymax < f_by0 + 0.499f || qymin > f_by1 - 0.499f) return;

    float qxmin = bp_minf(bp_minf(x00, x10), bp_minf(x01, x11));
    float qxmax = bp_maxf(bp_maxf(x00, x10), bp_maxf(x01, x11));
    if (qxmax < 0.499f || qxmin > fw - 0.499f) return;

    float cxmin = qxmin > -1.0f ? qxmin : -1.0f;
    float cxmax = qxmax < fw + 1.0f ? qxmax : fw + 1.0f;
    float cymin = qymin > f_by0 - 1.0f ? qymin : f_by0 - 1.0f;
    float cymax = qymax < f_by1 + 1.0f ? qymax : f_by1 + 1.0f;

    int px0 = bp_fast_floorf(cxmin - 0.5005f) + 1;
    int px1 = bp_fast_floorf(cxmax - 0.4995f);
    if (px0 < 0) px0 = 0;
    if (px1 >= w) px1 = w - 1;
    if (px0 > px1) return;

    int py0 = bp_fast_floorf(cymin - 0.5005f) + 1;
    int py1 = bp_fast_floorf(cymax - 0.4995f);
    if (py0 < band_y0) py0 = band_y0;
    if (py1 >= band_y1) py1 = band_y1 - 1;
    if (py0 > py1) return;

    if (px0 == px1 && py0 == py1) {
        const uint8_t *stm = ctx->stm_data;
        const float *lut0 = ctx->lut0, *lut1 = ctx->lut1, *lut2 = ctx->lut2;
        float cx = (float)px0 + 0.5f;
        float cy = (float)py0 + 0.5f;
        float w0, w1;
        if (bp_tri_hit_1px_geom(x10, y10, x11, y11, x01, y01, cx, cy, &w0, &w1)) {
            float w2 = 1.0f - w0 - w1;
            const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
            const uint8_t *p11 = stm + (i01 + 1u) * 7u + 4u;
            const uint8_t *p01 = stm + i01 * 7u + 4u;
            size_t px_idx = (size_t)(py0 - out_y_base) * (size_t)w + (size_t)px0;
            bp_sh5_write_px(out_rgba, out_rgba8, px_idx,
                            bp_clampf(w0 * lut0[p10[0]] + w1 * lut0[p11[0]] + w2 * lut0[p01[0]], 0.0f, 1.0f),
                            bp_clampf(w0 * lut1[p10[1]] + w1 * lut1[p11[1]] + w2 * lut1[p01[1]], 0.0f, 1.0f),
                            bp_clampf(w0 * lut2[p10[2]] + w1 * lut2[p11[2]] + w2 * lut2[p01[2]], 0.0f, 1.0f));
        } else if (bp_tri_hit_1px_geom(x00, y00, x10, y10, x01, y01, cx, cy, &w0, &w1)) {
            float w2 = 1.0f - w0 - w1;
            const uint8_t *p00 = stm + i00 * 7u + 4u;
            const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
            const uint8_t *p01 = stm + i01 * 7u + 4u;
            size_t px_idx = (size_t)(py0 - out_y_base) * (size_t)w + (size_t)px0;
            bp_sh5_write_px(out_rgba, out_rgba8, px_idx,
                            bp_clampf(w0 * lut0[p00[0]] + w1 * lut0[p10[0]] + w2 * lut0[p01[0]], 0.0f, 1.0f),
                            bp_clampf(w0 * lut1[p00[1]] + w1 * lut1[p10[1]] + w2 * lut1[p01[1]], 0.0f, 1.0f),
                            bp_clampf(w0 * lut2[p00[2]] + w1 * lut2[p10[2]] + w2 * lut2[p01[2]], 0.0f, 1.0f));
        }
        return;
    }

    bp_rasterize_tri_band_lazy(ctx, x00, y00, i00, x10, y10, i00 + 1u, x01, y01, i01,
                               w, band_y0, band_y1, out_y_base, out_rgba, out_rgba8);
    bp_rasterize_tri_band_lazy(ctx, x10, y10, i00 + 1u, x11, y11, i01 + 1u, x01, y01, i01,
                               w, band_y0, band_y1, out_y_base, out_rgba, out_rgba8);
}

static void bp_sh5_raster_band_chunk_verts(const bp_sh5_ctx *ctx, int band_y0, int band_y1,
                                           int out_y_base, float *out_rgba, uint8_t *out_rgba8) {
    const int w = ctx->surf->w;
    const int vpr = ctx->vpr;
    const int n_blks = ctx->n_blks;
    const float f_by0 = (float)band_y0;
    const float f_by1 = (float)band_y1;
    const float fw = (float)w;
    const float *row_ymin = ctx->row_ymin;
    const float *row_ymax = ctx->row_ymax;
#ifdef __AVX2__
    const __m256 v_y0_lo   = _mm256_set1_ps(f_by0 + 0.499f);
    const __m256 v_y1_hi   = _mm256_set1_ps(f_by1 - 0.499f);
    const __m256 v_x0_lo   = _mm256_set1_ps(0.499f);
    const __m256 v_x1_hi   = _mm256_set1_ps(fw - 0.499f);
    const __m256 v_half_hi = _mm256_set1_ps(0.5005f);
    const __m256 v_half_lo = _mm256_set1_ps(0.4995f);
    const __m256 v_one     = _mm256_set1_ps(1.0f);
#elif defined(__ARM_NEON) || defined(__aarch64__)
    static const uint32_t s_qbits4[4] = {1u, 2u, 4u, 8u};
    const uint32x4_t v_qbits = vld1q_u32(s_qbits4);
    const float32x4_t v_y0_lo   = vdupq_n_f32(f_by0 + 0.499f);
    const float32x4_t v_y1_hi   = vdupq_n_f32(f_by1 - 0.499f);
    const float32x4_t v_x0_lo   = vdupq_n_f32(0.499f);
    const float32x4_t v_x1_hi   = vdupq_n_f32(fw - 0.499f);
    const float32x4_t v_half_hi = vdupq_n_f32(0.5005f);
    const float32x4_t v_half_lo = vdupq_n_f32(0.4995f);
    const float32x4_t v_one     = vdupq_n_f32(1.0f);
#endif

    for (int r = 0; r < ctx->nrows - 1; r++) {
        float pair_ymin = row_ymin[r] < row_ymin[r + 1] ? row_ymin[r] : row_ymin[r + 1];
        float pair_ymax = row_ymax[r] > row_ymax[r + 1] ? row_ymax[r] : row_ymax[r + 1];
        if (pair_ymax < f_by0 + 0.499f || pair_ymin > f_by1 - 0.499f) continue;

        const bp_mesh_vert *vrow0 = ctx->chunk_verts ? (ctx->chunk_verts + (size_t)r * (size_t)vpr) : NULL;
        const bp_mesh_vert *vrow1 = vrow0 ? (vrow0 + (size_t)vpr) : NULL;
        const float *bymin0 = ctx->blk_ymin + (size_t)r * (size_t)n_blks;
        const float *bymax0 = ctx->blk_ymax + (size_t)r * (size_t)n_blks;
        const float *bymin1 = bymin0 + (size_t)n_blks;
        const float *bymax1 = bymax0 + (size_t)n_blks;
        const float *bxmin0 = ctx->blk_xmin + (size_t)r * (size_t)n_blks;
        const float *bxmax0 = ctx->blk_xmax + (size_t)r * (size_t)n_blks;
        const float *bxmin1 = bxmin0 + (size_t)n_blks;
        const float *bxmax1 = bxmax0 + (size_t)n_blks;
#if defined(__AVX2__) || defined(__ARM_NEON) || defined(__aarch64__)
        const float *dx0 = ctx->chunk_dx ? (ctx->chunk_dx + (size_t)r * (size_t)vpr) : NULL;
        const float *dx1 = dx0 ? (dx0 + (size_t)vpr) : NULL;
        const float *dy0 = ctx->chunk_dy ? (ctx->chunk_dy + (size_t)r * (size_t)vpr) : NULL;
        const float *dy1 = dy0 ? (dy0 + (size_t)vpr) : NULL;
#endif

        for (int b = 0; b < n_blks; b++) {
            float b_ymin = bymin0[b] < bymin1[b] ? bymin0[b] : bymin1[b];
            float b_ymax = bymax0[b] > bymax1[b] ? bymax0[b] : bymax1[b];
            if (b_ymax < f_by0 + 0.499f || b_ymin > f_by1 - 0.499f) continue;

            float b_xmin = bxmin0[b] < bxmin1[b] ? bxmin0[b] : bxmin1[b];
            float b_xmax = bxmax0[b] > bxmax1[b] ? bxmax0[b] : bxmax1[b];
            if (b_xmax < 0.499f || b_xmin > fw - 0.499f) continue;

            int c0 = b * BP_SH5_BLK_W;
            int c1 = c0 + BP_SH5_BLK_W;
            if (c1 > vpr - 1) c1 = vpr - 1;

            int c = c0;
#ifdef __AVX2__
            if (dy0 && dx0) {
                for (; c + 8 <= c1; c += 8) {
                    __m256 y00 = _mm256_loadu_ps(dy0 + c);
                    __m256 y10 = _mm256_loadu_ps(dy0 + c + 1);
                    __m256 y01 = _mm256_loadu_ps(dy1 + c);
                    __m256 y11 = _mm256_loadu_ps(dy1 + c + 1);
                    __m256 qymin = _mm256_min_ps(_mm256_min_ps(y00, y10), _mm256_min_ps(y01, y11));
                    __m256 qymax = _mm256_max_ps(_mm256_max_ps(y00, y10), _mm256_max_ps(y01, y11));
                    __m256 miss_y = _mm256_or_ps(_mm256_cmp_ps(qymax, v_y0_lo, _CMP_LT_OQ),
                                                 _mm256_cmp_ps(qymin, v_y1_hi, _CMP_GT_OQ));
                    __m256 py0 = _mm256_add_ps(_mm256_floor_ps(_mm256_sub_ps(qymin, v_half_hi)), v_one);
                    __m256 py1 = _mm256_floor_ps(_mm256_sub_ps(qymax, v_half_lo));
                    __m256 miss_py = _mm256_cmp_ps(py0, py1, _CMP_GT_OQ);
                    unsigned hit_mask = (~(unsigned)_mm256_movemask_ps(_mm256_or_ps(miss_y, miss_py))) & 0xFFu;
                    if (!hit_mask) continue;

                    __m256 x00 = _mm256_loadu_ps(dx0 + c);
                    __m256 x10 = _mm256_loadu_ps(dx0 + c + 1);
                    __m256 x01 = _mm256_loadu_ps(dx1 + c);
                    __m256 x11 = _mm256_loadu_ps(dx1 + c + 1);
                    __m256 qxmin = _mm256_min_ps(_mm256_min_ps(x00, x10), _mm256_min_ps(x01, x11));
                    __m256 qxmax = _mm256_max_ps(_mm256_max_ps(x00, x10), _mm256_max_ps(x01, x11));
                    __m256 miss_x = _mm256_or_ps(_mm256_cmp_ps(qxmax, v_x0_lo, _CMP_LT_OQ),
                                                 _mm256_cmp_ps(qxmin, v_x1_hi, _CMP_GT_OQ));
                    __m256 px0 = _mm256_add_ps(_mm256_floor_ps(_mm256_sub_ps(qxmin, v_half_hi)), v_one);
                    __m256 px1 = _mm256_floor_ps(_mm256_sub_ps(qxmax, v_half_lo));
                    __m256 miss_px = _mm256_cmp_ps(px0, px1, _CMP_GT_OQ);
                    hit_mask &= (~(unsigned)_mm256_movemask_ps(_mm256_or_ps(miss_x, miss_px))) & 0xFFu;
                    while (hit_mask) {
                        int lane = __builtin_ctz(hit_mask);
                        hit_mask &= hit_mask - 1u;
                        int qc = c + lane;
                        if (ctx->lazy_rgb8) {
                            bp_quad_raster_band_lazy(ctx, r, qc, w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
                        } else {
                            bp_quad_raster_band(&vrow0[qc], &vrow0[qc + 1], &vrow1[qc], &vrow1[qc + 1],
                                                w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
                        }
                    }
                }
            }
#elif defined(__ARM_NEON) || defined(__aarch64__)
            if (dy0 && dx0) {
                for (; c + 4 <= c1; c += 4) {
                    float32x4_t y00 = vld1q_f32(dy0 + c);
                    float32x4_t y10 = vld1q_f32(dy0 + c + 1);
                    float32x4_t y01 = vld1q_f32(dy1 + c);
                    float32x4_t y11 = vld1q_f32(dy1 + c + 1);
                    float32x4_t qymin = vminq_f32(vminq_f32(y00, y10), vminq_f32(y01, y11));
                    float32x4_t qymax = vmaxq_f32(vmaxq_f32(y00, y10), vmaxq_f32(y01, y11));
                    uint32x4_t miss_y = vorrq_u32(vcltq_f32(qymax, v_y0_lo), vcgtq_f32(qymin, v_y1_hi));
                    float32x4_t py0 = vaddq_f32(vrndmq_f32(vsubq_f32(qymin, v_half_hi)), v_one);
                    float32x4_t py1 = vrndmq_f32(vsubq_f32(qymax, v_half_lo));
                    uint32x4_t hit_y = vmvnq_u32(vorrq_u32(miss_y, vcgtq_f32(py0, py1)));
                    if (vmaxvq_u32(hit_y) == 0u) continue;

                    float32x4_t x00 = vld1q_f32(dx0 + c);
                    float32x4_t x10 = vld1q_f32(dx0 + c + 1);
                    float32x4_t x01 = vld1q_f32(dx1 + c);
                    float32x4_t x11 = vld1q_f32(dx1 + c + 1);
                    float32x4_t qxmin = vminq_f32(vminq_f32(x00, x10), vminq_f32(x01, x11));
                    float32x4_t qxmax = vmaxq_f32(vmaxq_f32(x00, x10), vmaxq_f32(x01, x11));
                    uint32x4_t miss_x = vorrq_u32(vcltq_f32(qxmax, v_x0_lo), vcgtq_f32(qxmin, v_x1_hi));
                    float32x4_t px0 = vaddq_f32(vrndmq_f32(vsubq_f32(qxmin, v_half_hi)), v_one);
                    float32x4_t px1 = vrndmq_f32(vsubq_f32(qxmax, v_half_lo));
                    uint32x4_t hit_xy = vbicq_u32(hit_y, vorrq_u32(miss_x, vcgtq_f32(px0, px1)));
                    unsigned hit_mask = vaddvq_u32(vandq_u32(hit_xy, v_qbits));
                    while (hit_mask) {
                        int lane = __builtin_ctz(hit_mask);
                        hit_mask &= hit_mask - 1u;
                        int qc = c + lane;
                        if (ctx->lazy_rgb8) {
                            bp_quad_raster_band_lazy(ctx, r, qc, w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
                        } else {
                            bp_quad_raster_band(&vrow0[qc], &vrow0[qc + 1], &vrow1[qc], &vrow1[qc + 1],
                                                w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
                        }
                    }
                }
            }
#endif
            for (; c < c1; c++) {
                if (ctx->lazy_rgb8) {
                    bp_quad_raster_band_lazy(ctx, r, c, w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
                } else {
                    bp_quad_raster_band(&vrow0[c], &vrow0[c + 1], &vrow1[c], &vrow1[c + 1],
                                        w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
                }
            }
        }
    }
}

static BP_NOINLINE void bp_sh5_unpack_rows_range(const bp_sh5_ctx *ctx, int r0, int r1) {
    const int vpr = ctx->vpr;
    const int n_blks = ctx->n_blks;
    if (ctx->lazy_rgb8 && ctx->chunk_dx && ctx->chunk_dy) {
        const double m_ax = ctx->m_ax, m_cx = ctx->m_cx, m_ex = ctx->m_ex;
        const double m_by = ctx->m_by, m_dy = ctx->m_dy, m_fy = ctx->m_fy;
        const bool use_f32 = (fabs(m_ex) < 1e5 && fabs(m_fy) < 1e5 &&
                              fabs(m_ax) * 65536.0 < 1e5 && fabs(m_dy) * 65536.0 < 1e5 &&
                              fabs(m_cx) * 65536.0 < 1e5 && fabs(m_by) * 65536.0 < 1e5);
        const bool axis_aligned = (m_cx == 0.0 && m_by == 0.0);
        const float fax = (float)m_ax, fcx = (float)m_cx, fex = (float)m_ex;
        const float fby = (float)m_by, fdy = (float)m_dy, ffy = (float)m_fy;

        for (int r = r0; r < r1; r++) {
            const uint8_t * restrict vp = ctx->stm_data + (size_t)r * (size_t)vpr * 7u;
            float * restrict dx_row = ctx->chunk_dx + (size_t)r * (size_t)vpr;
            float * restrict dy_row = ctx->chunk_dy + (size_t)r * (size_t)vpr;
            if (use_f32 && axis_aligned) {
                int c = 0;
#ifdef __AVX2__
                const __m128i shuf_xy = _mm_setr_epi8(
                    1, 0, -1, -1,   8, 7, -1, -1,
                    3, 2, -1, -1,  10, 9, -1, -1);
                const __m128 v_ax = _mm_set1_ps(fax);
                const __m128 v_ex = _mm_set1_ps(fex);
                const __m128 v_dy = _mm_set1_ps(fdy);
                const __m128 v_fy = _mm_set1_ps(ffy);
                /* Process 4 vertices (28 bytes) per iteration using pure VEX vpshufb;
                 * requires c + 4 < vpr so vp + 14 + 16 = vp + 30 stays within row (vpr * 7 bytes). */
                for (; c + 4 < vpr; c += 4, vp += 28) {
                    __m128i b0 = _mm_loadu_si128((const __m128i *)vp);
                    __m128i b1 = _mm_loadu_si128((const __m128i *)(vp + 14));
                    __m128i xy01 = _mm_shuffle_epi8(b0, shuf_xy); /* [x0, x1, y0, y1] */
                    __m128i xy23 = _mm_shuffle_epi8(b1, shuf_xy); /* [x2, x3, y2, y3] */
                    __m128i rx = _mm_unpacklo_epi64(xy01, xy23);  /* [x0, x1, x2, x3] */
                    __m128i ry = _mm_unpackhi_epi64(xy01, xy23);  /* [y0, y1, y2, y3] */
                    _mm_storeu_ps(dx_row + c, _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(rx), v_ax), v_ex));
                    _mm_storeu_ps(dy_row + c, _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(ry), v_dy), v_fy));
                }
#elif defined(__ARM_NEON) || defined(__aarch64__)
                static const uint8_t s_shuf_xy[16] = {
                    1, 0, 255, 255,   8, 7, 255, 255,
                    3, 2, 255, 255,  10, 9, 255, 255
                };
                const uint8x16_t shuf_xy = vld1q_u8(s_shuf_xy);
                const float32x4_t v_ax = vdupq_n_f32(fax);
                const float32x4_t v_ex = vdupq_n_f32(fex);
                const float32x4_t v_dy = vdupq_n_f32(fdy);
                const float32x4_t v_fy = vdupq_n_f32(ffy);
                for (; c + 4 < vpr; c += 4, vp += 28) {
                    uint8x16_t b0 = vld1q_u8(vp);
                    uint8x16_t b1 = vld1q_u8(vp + 14);
                    uint32x4_t xy01 = vreinterpretq_u32_u8(vqtbl1q_u8(b0, shuf_xy));
                    uint32x4_t xy23 = vreinterpretq_u32_u8(vqtbl1q_u8(b1, shuf_xy));
                    uint32x4_t rx = vcombine_u32(vget_low_u32(xy01), vget_low_u32(xy23));
                    uint32x4_t ry = vcombine_u32(vget_high_u32(xy01), vget_high_u32(xy23));
                    vst1q_f32(dx_row + c, vfmaq_f32(v_ex, vcvtq_f32_u32(rx), v_ax));
                    vst1q_f32(dy_row + c, vfmaq_f32(v_fy, vcvtq_f32_u32(ry), v_dy));
                }
#endif
                for (; c < vpr; c++, vp += 7) {
                    uint32_t rx = ((uint32_t)vp[0] << 8) | (uint32_t)vp[1];
                    uint32_t ry = ((uint32_t)vp[2] << 8) | (uint32_t)vp[3];
                    dx_row[c] = fax * (float)rx + fex;
                    dy_row[c] = fdy * (float)ry + ffy;
                }
            } else if (use_f32) {
                for (int c = 0; c < vpr; c++, vp += 7) {
                    float rx = (float)(((uint32_t)vp[0] << 8) | (uint32_t)vp[1]);
                    float ry = (float)(((uint32_t)vp[2] << 8) | (uint32_t)vp[3]);
                    dx_row[c] = fax * rx + fcx * ry + fex;
                    dy_row[c] = fby * rx + fdy * ry + ffy;
                }
            } else {
                for (int c = 0; c < vpr; c++, vp += 7) {
                    uint32_t rx = ((uint32_t)vp[0] << 8) | (uint32_t)vp[1];
                    uint32_t ry = ((uint32_t)vp[2] << 8) | (uint32_t)vp[3];
                    dx_row[c] = (float)(m_ax * (double)rx + m_cx * (double)ry + m_ex);
                    dy_row[c] = (float)(m_by * (double)rx + m_dy * (double)ry + m_fy);
                }
            }

            float rymin = FLT_MAX, rymax = -FLT_MAX;
            float *bymin = ctx->blk_ymin + (size_t)r * (size_t)n_blks;
            float *bymax = ctx->blk_ymax + (size_t)r * (size_t)n_blks;
            float *bxmin = ctx->blk_xmin + (size_t)r * (size_t)n_blks;
            float *bxmax = ctx->blk_xmax + (size_t)r * (size_t)n_blks;
            for (int b = 0; b < n_blks; b++) {
                int c0 = b * BP_SH5_BLK_W;
                int c1 = c0 + BP_SH5_BLK_W + 1;
                if (c1 > vpr) c1 = vpr;
                float ymin = FLT_MAX, ymax = -FLT_MAX;
                float xmin = FLT_MAX, xmax = -FLT_MAX;
                int c = c0;
#ifdef __AVX2__
                if (c + 8 <= c1) {
                    __m256 vymin = _mm256_set1_ps(FLT_MAX), vymax = _mm256_set1_ps(-FLT_MAX);
                    __m256 vxmin = _mm256_set1_ps(FLT_MAX), vxmax = _mm256_set1_ps(-FLT_MAX);
                    for (; c + 8 <= c1; c += 8) {
                        __m256 vx = _mm256_loadu_ps(dx_row + c);
                        __m256 vy = _mm256_loadu_ps(dy_row + c);
                        vxmin = _mm256_min_ps(vxmin, vx);
                        vxmax = _mm256_max_ps(vxmax, vx);
                        vymin = _mm256_min_ps(vymin, vy);
                        vymax = _mm256_max_ps(vymax, vy);
                    }
                    float ta[8], tb[8], tc[8], td[8];
                    _mm256_storeu_ps(ta, vxmin); _mm256_storeu_ps(tb, vxmax);
                    _mm256_storeu_ps(tc, vymin); _mm256_storeu_ps(td, vymax);
                    for (int k = 0; k < 8; k++) {
                        if (ta[k] < xmin) xmin = ta[k];
                        if (tb[k] > xmax) xmax = tb[k];
                        if (tc[k] < ymin) ymin = tc[k];
                        if (td[k] > ymax) ymax = td[k];
                    }
                }
#elif defined(__ARM_NEON) || defined(__aarch64__)
                if (c + 4 <= c1) {
                    float32x4_t vymin = vdupq_n_f32(FLT_MAX), vymax = vdupq_n_f32(-FLT_MAX);
                    float32x4_t vxmin = vdupq_n_f32(FLT_MAX), vxmax = vdupq_n_f32(-FLT_MAX);
                    for (; c + 4 <= c1; c += 4) {
                        float32x4_t vx = vld1q_f32(dx_row + c);
                        float32x4_t vy = vld1q_f32(dy_row + c);
                        vxmin = vminq_f32(vxmin, vx);
                        vxmax = vmaxq_f32(vxmax, vx);
                        vymin = vminq_f32(vymin, vy);
                        vymax = vmaxq_f32(vymax, vy);
                    }
                    xmin = vminvq_f32(vxmin);
                    xmax = vmaxvq_f32(vxmax);
                    ymin = vminvq_f32(vymin);
                    ymax = vmaxvq_f32(vymax);
                }
#endif
                for (; c < c1; c++) {
                    float dx = dx_row[c], dy = dy_row[c];
                    if (dy < ymin) ymin = dy;
                    if (dy > ymax) ymax = dy;
                    if (dx < xmin) xmin = dx;
                    if (dx > xmax) xmax = dx;
                }
                bymin[b] = ymin;
                bymax[b] = ymax;
                bxmin[b] = xmin;
                bxmax[b] = xmax;
                if (ymin < rymin) rymin = ymin;
                if (ymax > rymax) rymax = ymax;
            }
            ctx->row_ymin[r] = rymin;
            ctx->row_ymax[r] = rymax;
        }
        return;
    }

    for (int r = r0; r < r1; r++) {
        bp_mesh_vert *row = ctx->chunk_verts + (size_t)r * (size_t)vpr;
        bp_unpack_mesh_row(ctx, r, row);
        float *dx_row = ctx->chunk_dx ? (ctx->chunk_dx + (size_t)r * (size_t)vpr) : NULL;
        float *dy_row = ctx->chunk_dy ? (ctx->chunk_dy + (size_t)r * (size_t)vpr) : NULL;
        if (dx_row && dy_row) {
            for (int c = 0; c < vpr; c++) {
                dx_row[c] = row[c].dx;
                dy_row[c] = row[c].dy;
            }
        }
        float rymin = FLT_MAX, rymax = -FLT_MAX;
        float *bymin = ctx->blk_ymin + (size_t)r * (size_t)n_blks;
        float *bymax = ctx->blk_ymax + (size_t)r * (size_t)n_blks;
        float *bxmin = ctx->blk_xmin + (size_t)r * (size_t)n_blks;
        float *bxmax = ctx->blk_xmax + (size_t)r * (size_t)n_blks;
        for (int b = 0; b < n_blks; b++) {
            int c0 = b * BP_SH5_BLK_W;
            int c1 = c0 + BP_SH5_BLK_W + 1; /* inclusive of c0 + BP_SH5_BLK_W for right vertex */
            if (c1 > vpr) c1 = vpr;
            float ymin = FLT_MAX, ymax = -FLT_MAX;
            float xmin = FLT_MAX, xmax = -FLT_MAX;
            for (int c = c0; c < c1; c++) {
                float dx = row[c].dx;
                float dy = row[c].dy;
                if (dy < ymin) ymin = dy;
                if (dy > ymax) ymax = dy;
                if (dx < xmin) xmin = dx;
                if (dx > xmax) xmax = dx;
            }
            bymin[b] = ymin;
            bymax[b] = ymax;
            bxmin[b] = xmin;
            bxmax[b] = xmax;
            if (ymin < rymin) rymin = ymin;
            if (ymax > rymax) rymax = ymax;
        }
        ctx->row_ymin[r] = rymin;
        ctx->row_ymax[r] = rymax;
    }
}

static void bp_sh5_raster_band_chunk(const bp_sh5_ctx *ctx, int band_y0, int band_y1,
                                     int out_y_base, float *out_rgba, uint8_t *out_rgba8,
                                     bp_mesh_vert *row0, bp_mesh_vert *row1) {
    const int w = ctx->surf->w;
    const float f_by0 = (float)band_y0;
    const float f_by1 = (float)band_y1;
    const float fw = (float)w;
    const float *row_ymin = ctx->row_ymin;
    const float *row_ymax = ctx->row_ymax;
    int loaded_row0 = -1;

    for (int r = 0; r < ctx->nrows - 1; r++) {
        float pair_ymin = row_ymin[r] < row_ymin[r + 1] ? row_ymin[r] : row_ymin[r + 1];
        float pair_ymax = row_ymax[r] > row_ymax[r + 1] ? row_ymax[r] : row_ymax[r + 1];
        if (pair_ymax < f_by0 + 0.499f || pair_ymin > f_by1 - 0.499f) continue;

        if (loaded_row0 != r) {
            bp_unpack_mesh_row(ctx, r, row0);
        }
        bp_unpack_mesh_row(ctx, r + 1, row1);

        for (int c = 0; c < ctx->vpr - 1; c++) {
            bp_quad_raster_band(&row0[c], &row0[c + 1], &row1[c], &row1[c + 1],
                                w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
        }

        bp_mesh_vert *tmp = row0;
        row0 = row1;
        row1 = tmp;
        loaded_row0 = r + 1;
    }
}

static void bp_sh5_composite_band(const bp_sh5_ctx *ctx, int band_y0, int band_y1,
                                  const float *band_rgba) {
    bp_surface *surf = ctx->surf;
    const int w = surf->w;
    const bool fast_opaque = (ctx->bm == BP_BM_NORMAL && ctx->alpha >= 1.0f - 1e-6f && !surf->premul);
    for (int py = band_y0; py < band_y1; py++) {
        const float *bp = band_rgba + (size_t)(py - band_y0) * (size_t)w * 4u;
        int idx = py * w;
        if (fast_opaque && !ctx->clip_mask) {
            if (surf->rgba) {
                float *dst = &surf->rgba[(size_t)idx * 4u];
                for (int px = 0; px < w; px++, bp += 4, dst += 4) {
                    if (bp[3] <= 0.0f) continue;
                    dst[0] = bp[0];
                    dst[1] = bp[1];
                    dst[2] = bp[2];
                    dst[3] = 1.0f;
                }
            } else if (surf->rgba8_direct) {
                uint8_t *dst = &surf->rgba8_direct[(size_t)idx * 4u];
                for (int px = 0; px < w; px++, bp += 4, dst += 4) {
                    if (bp[3] <= 0.0f) continue;
                    dst[0] = bp_f32_to_u8(bp[0]);
                    dst[1] = bp_f32_to_u8(bp[1]);
                    dst[2] = bp_f32_to_u8(bp[2]);
                    dst[3] = 255u;
                }
            }
        } else {
            for (int px = 0; px < w; px++, idx++, bp += 4) {
                if (bp[3] <= 0.0f) continue;
                float ca = ctx->alpha;
                if (ctx->clip_mask) {
                    uint8_t cm = ctx->clip_mask[idx];
                    if (cm == 0) continue;
                    ca *= (float)cm * (1.0f / 255.0f);
                }
                if (fast_opaque && ca >= 1.0f - 1e-6f) {
                    if (surf->rgba) {
                        float *dst = &surf->rgba[(size_t)idx * 4u];
                        dst[0] = bp[0];
                        dst[1] = bp[1];
                        dst[2] = bp[2];
                        dst[3] = 1.0f;
                    } else if (surf->rgba8_direct) {
                        uint8_t *dst = &surf->rgba8_direct[(size_t)idx * 4u];
                        dst[0] = bp_f32_to_u8(bp[0]);
                        dst[1] = bp_f32_to_u8(bp[1]);
                        dst[2] = bp_f32_to_u8(bp[2]);
                        dst[3] = 255u;
                    }
                } else {
                    bp_composite_pixel(surf, idx, bp[0], bp[1], bp[2], ca, ctx->bm);
                }
            }
        }
    }
}

static void *bp_sh5_worker(void *arg) {
    const bp_sh5_job *job = (const bp_sh5_job *)arg;
    const bp_sh5_ctx *ctx = job->ctx;
    bp_surface *surf = ctx->surf;
    const int w = surf->w;
    const int band_y0 = job->band_y0;
    const int band_y1 = job->band_y1;
    const int band_h = band_y1 - band_y0;
    if (band_h <= 0) return NULL;

    bp_mesh_vert *row0 = (bp_mesh_vert *)malloc((size_t)ctx->vpr * sizeof(bp_mesh_vert));
    bp_mesh_vert *row1 = (bp_mesh_vert *)malloc((size_t)ctx->vpr * sizeof(bp_mesh_vert));
    float *band_rgba = ctx->direct_surf ? NULL
                                        : (float *)calloc((size_t)band_h * (size_t)w * 4u, sizeof(float));
    if (!row0 || !row1 || (!ctx->direct_surf && !band_rgba)) {
        free(row0);
        free(row1);
        free(band_rgba);
        return NULL;
    }

    int out_y_base = ctx->direct_surf ? 0 : band_y0;
    float *out_rgba = ctx->out_rgba8 ? NULL : (ctx->direct_surf ? surf->rgba : band_rgba);
    bp_sh5_raster_band_chunk(ctx, band_y0, band_y1, out_y_base, out_rgba, ctx->out_rgba8, row0, row1);

    if (!ctx->direct_surf) {
        bp_sh5_composite_band(ctx, band_y0, band_y1, band_rgba);
        free(band_rgba);
    }
    free(row0);
    free(row1);
    return NULL;
}

#define BP_SH5_RING_SLOTS 4

typedef struct bp_sh5_ring {
    pthread_mutex_t mu;
    pthread_cond_t cv_data;
    pthread_cond_t cv_space;
    bp_flate_stream *fs;
    uint8_t *slots[BP_SH5_RING_SLOTS];
    size_t got[BP_SH5_RING_SLOTS];
    size_t row_bytes;
    size_t chunk_bytes;
    int head;
    int tail;
    int count;
    bool prod_done;
    bool prod_error;
    bool stop;
} bp_sh5_ring;

static void *bp_sh5_ring_prod(void *arg) {
    bp_sh5_ring *rg = (bp_sh5_ring *)arg;
    for (;;) {
        pthread_mutex_lock(&rg->mu);
        while (!rg->stop && rg->count == BP_SH5_RING_SLOTS) {
            pthread_cond_wait(&rg->cv_space, &rg->mu);
        }
        if (rg->stop) {
            pthread_mutex_unlock(&rg->mu);
            break;
        }
        int slot = rg->tail;
        pthread_mutex_unlock(&rg->mu);

        bool eof = false;
        int64_t r = bp_flate_stream_read(rg->fs, rg->slots[slot] + rg->row_bytes, rg->chunk_bytes, &eof);

        pthread_mutex_lock(&rg->mu);
        if (r < 0) {
            rg->prod_error = true;
            rg->prod_done = true;
        } else {
            rg->got[slot] = (size_t)r;
            if (r > 0) {
                rg->tail = (slot + 1) % BP_SH5_RING_SLOTS;
                rg->count++;
            }
            if (eof || r == 0) {
                rg->prod_done = true;
            }
        }
        pthread_cond_signal(&rg->cv_data);
        bool done = rg->prod_done || rg->stop;
        pthread_mutex_unlock(&rg->mu);
        if (done) break;
    }
    return NULL;
}

#define BP_SH5_MAX_BINS 32

typedef struct bp_sh5_bin {
    uint64_t *items;
    uint32_t len;
    uint32_t cap;
} bp_sh5_bin;

static inline void bp_sh5_bin_push(bp_sh5_bin *bin, uint64_t val) {
    if (bin->len >= bin->cap) {
        uint32_t ncap = bin->cap ? (bin->cap * 2u) : 1024u;
        uint64_t *ni = (uint64_t *)realloc(bin->items, (size_t)ncap * sizeof(uint64_t));
        if (!ni) return;
        bin->items = ni;
        bin->cap = ncap;
    }
    bin->items[bin->len++] = val;
}

/* Packed screen-space quad item.  bit63=1 is a ready-shaded pixel, bit63=0/bit62=1 is a
 * quad whose exact visible pixel bbox was computed while binning.  Layout (bits 0..47):
 * qc:12, row:8, ix0:12, (dx-1):2, (y0 - job_y0):7, (dy-1):7.  Unpackable quads keep the
 * original (row<<20)|qc item, so large grids and wide bboxes use the legacy rasterizer. */
#define BP_SH5_QFLAG (1ULL << 62)

static inline void bp_sh5_bin_push_quad(bp_sh5_bin *bin, int jy0, int jy1, int w,
                                         uint32_t r_packed, int r, int qc,
                                         int px0, int px1, int py0, int py1) {
    if (px1 >= w) px1 = w - 1;
    if (py0 < jy0) py0 = jy0;
    if (py1 >= jy1) py1 = jy1 - 1;
    if (py0 > py1) return;
    if ((unsigned)r < 256u && (unsigned)qc < 4096u && (unsigned)px0 < 4096u &&
        (unsigned)(px1 - px0) < 4u && (unsigned)(py0 - jy0) < 128u &&
        (unsigned)(py1 - py0) < 128u) {
        bp_sh5_bin_push(bin, BP_SH5_QFLAG | ((uint64_t)(uint32_t)qc) |
                             ((uint64_t)(uint32_t)r << 12) | ((uint64_t)(uint32_t)px0 << 20) |
                             ((uint64_t)(uint32_t)(px1 - px0) << 32) |
                             ((uint64_t)(uint32_t)(py0 - jy0) << 34) |
                             ((uint64_t)(uint32_t)(py1 - py0) << 41));
        return;
    }
    bp_sh5_bin_push(bin, (uint64_t)(r_packed | (uint32_t)qc));
}

typedef struct bp_sh5_pool {
    pthread_mutex_t mu;
    pthread_cond_t cv_start;
    pthread_cond_t cv_done;
    int gen;
    int active;
    int phase; /* 0 = unpack + bounds, 1 = raster jobs, 2 = single-pass quad binning */
    bool stop;
    int n_workers;
    const bp_sh5_ctx *ctx;
    int band_y0[64];
    int band_y1[64];
    int n_jobs;
    int next_job;
    int job_y0[128];
    int job_y1[128];
    bool use_bins;
    int bin_cy0;
    int bin_cy1;
    int bin_band_h;
    uint64_t *global_occ;
    int occ_stride;
    int occ_y0;
    int occ_y1;
    bp_sh5_bin bins[64][BP_SH5_MAX_BINS];
    bp_mesh_vert *row0[64];
    bp_mesh_vert *row1[64];
    float *band_rgba[64];
    pthread_t threads[64];
    bool thread_ok[64];
} bp_sh5_pool;

typedef struct bp_sh5_pool_slot {
    bp_sh5_pool *pool;
    int tid;
} bp_sh5_pool_slot;

static BP_NOINLINE void bp_sh5_bin_rows_range(bp_sh5_pool *pool, const bp_sh5_ctx *ctx, int tid) {
    const int n_qrows = ctx->nrows - 1;
    const int r0 = (n_qrows * tid) / pool->n_workers;
    const int r1 = (n_qrows * (tid + 1)) / pool->n_workers;
    const int nj = pool->n_jobs;
    const int cy0 = pool->bin_cy0;
    const int cy1 = pool->bin_cy1;
    const int band_h = pool->bin_band_h;
    const int w = ctx->surf->w;
    const int vpr = ctx->vpr;
    const int n_blks = ctx->n_blks;
    const float f_cy0 = (float)cy0;
    const float f_cy1 = (float)cy1;
    const float fw = (float)w;
    const float *row_ymin = ctx->row_ymin;
    const float *row_ymax = ctx->row_ymax;
    bp_sh5_bin *my_bins = pool->bins[tid];
    /* Ready-shaded pixel items: bit63=1, colour bits0..23, px bits32..47, py bits48..62.
     * The widened bounds keep both coordinates inside the payload without a division. */
#if defined(__AVX2__) || defined(__ARM_NEON) || defined(__aarch64__)
    const bool simd_1px_shade = ctx->lazy_rgb8 && ctx->out_rgba8 != NULL &&
                                w <= 65536 && ctx->surf->h <= 32767;
    const uint8_t *stm = ctx->stm_data;
    const float *lut0_255 = ctx->lut0_255, *lut1_255 = ctx->lut1_255, *lut2_255 = ctx->lut2_255;
#endif

    for (int jb = 0; jb < nj; jb++) my_bins[jb].len = 0;

#ifdef __AVX2__
    const __m256 v_y0_lo   = _mm256_set1_ps(f_cy0 + 0.499f);
    const __m256 v_y1_hi   = _mm256_set1_ps(f_cy1 - 0.499f);
    const __m256 v_x0_lo   = _mm256_set1_ps(0.499f);
    const __m256 v_x1_hi   = _mm256_set1_ps(fw - 0.499f);
    const __m256 v_half_hi = _mm256_set1_ps(0.5005f);
    const __m256 v_half_lo = _mm256_set1_ps(0.4995f);
    const __m256 v_one     = _mm256_set1_ps(1.0f);
    const __m256 v_zero    = _mm256_setzero_ps();
    const __m256 v_half    = _mm256_set1_ps(0.5f);
    const __m256 v_fw      = _mm256_set1_ps(fw);
    const __m256 v_fcy0    = _mm256_set1_ps(f_cy0);
    const __m256 v_fcy1    = _mm256_set1_ps(f_cy1);
    const __m256 v_signbit = _mm256_set1_ps(-0.0f);
    const __m256 v_eps_a   = _mm256_set1_ps(1e-8f);
    const __m256 v_nege4   = _mm256_set1_ps(-1e-4f);
#elif defined(__ARM_NEON) || defined(__aarch64__)
    static const uint32_t s_qbits4[4] = {1u, 2u, 4u, 8u};
    const uint32x4_t v_qbits = vld1q_u32(s_qbits4);
    const float32x4_t v_y0_lo   = vdupq_n_f32(f_cy0 + 0.499f);
    const float32x4_t v_y1_hi   = vdupq_n_f32(f_cy1 - 0.499f);
    const float32x4_t v_x0_lo   = vdupq_n_f32(0.499f);
    const float32x4_t v_x1_hi   = vdupq_n_f32(fw - 0.499f);
    const float32x4_t v_half_hi = vdupq_n_f32(0.5005f);
    const float32x4_t v_half_lo = vdupq_n_f32(0.4995f);
    const float32x4_t v_one     = vdupq_n_f32(1.0f);
    const float32x4_t v_zero    = vdupq_n_f32(0.0f);
    const float32x4_t v_half    = vdupq_n_f32(0.5f);
    const float32x4_t v_fw      = vdupq_n_f32(fw);
    const float32x4_t v_fcy0    = vdupq_n_f32(f_cy0);
    const float32x4_t v_fcy1    = vdupq_n_f32(f_cy1);
    const uint32x4_t  v_signu   = vdupq_n_u32(0x80000000u);
    const float32x4_t v_eps_a   = vdupq_n_f32(1e-8f);
    const float32x4_t v_nege4   = vdupq_n_f32(-1e-4f);
#endif

    for (int r = r0; r < r1; r++) {
        float pair_ymin = row_ymin[r] < row_ymin[r + 1] ? row_ymin[r] : row_ymin[r + 1];
        float pair_ymax = row_ymax[r] > row_ymax[r + 1] ? row_ymax[r] : row_ymax[r + 1];
        if (pair_ymax < f_cy0 + 0.499f || pair_ymin > f_cy1 - 0.499f) continue;

        const float *bymin0 = ctx->blk_ymin + (size_t)r * (size_t)n_blks;
        const float *bymax0 = ctx->blk_ymax + (size_t)r * (size_t)n_blks;
        const float *bymin1 = bymin0 + (size_t)n_blks;
        const float *bymax1 = bymax0 + (size_t)n_blks;
        const float *bxmin0 = ctx->blk_xmin + (size_t)r * (size_t)n_blks;
        const float *bxmax0 = ctx->blk_xmax + (size_t)r * (size_t)n_blks;
        const float *bxmin1 = bxmin0 + (size_t)n_blks;
        const float *bxmax1 = bxmax0 + (size_t)n_blks;
        const float *dx0 = ctx->chunk_dx ? (ctx->chunk_dx + (size_t)r * (size_t)vpr) : NULL;
        const float *dx1 = dx0 ? (dx0 + (size_t)vpr) : NULL;
        const float *dy0 = ctx->chunk_dy ? (ctx->chunk_dy + (size_t)r * (size_t)vpr) : NULL;
        const float *dy1 = dy0 ? (dy0 + (size_t)vpr) : NULL;
        const bp_mesh_vert *vrow0 = ctx->chunk_verts ? (ctx->chunk_verts + (size_t)r * (size_t)vpr) : NULL;
        const bp_mesh_vert *vrow1 = vrow0 ? (vrow0 + (size_t)vpr) : NULL;
        const uint32_t r_packed = (uint32_t)r << 20;

        for (int b = 0; b < n_blks; b++) {
            float b_ymin = bymin0[b] < bymin1[b] ? bymin0[b] : bymin1[b];
            float b_ymax = bymax0[b] > bymax1[b] ? bymax0[b] : bymax1[b];
            if (b_ymax < f_cy0 + 0.499f || b_ymin > f_cy1 - 0.499f) continue;

            float b_xmin = bxmin0[b] < bxmin1[b] ? bxmin0[b] : bxmin1[b];
            float b_xmax = bxmax0[b] > bxmax1[b] ? bxmax0[b] : bxmax1[b];
            if (b_xmax < 0.499f || b_xmin > fw - 0.499f) continue;

            int c0 = b * BP_SH5_BLK_W;
            int c1 = c0 + BP_SH5_BLK_W;
            if (c1 > vpr - 1) c1 = vpr - 1;
            int c = c0;

#ifdef __AVX2__
            if (dy0 && dx0) {
                for (; c + 8 <= c1; c += 8) {
                    __m256 y00 = _mm256_loadu_ps(dy0 + c);
                    __m256 y10 = _mm256_loadu_ps(dy0 + c + 1);
                    __m256 y01 = _mm256_loadu_ps(dy1 + c);
                    __m256 y11 = _mm256_loadu_ps(dy1 + c + 1);
                    __m256 qymin = _mm256_min_ps(_mm256_min_ps(y00, y10), _mm256_min_ps(y01, y11));
                    __m256 qymax = _mm256_max_ps(_mm256_max_ps(y00, y10), _mm256_max_ps(y01, y11));
                    __m256 miss_y = _mm256_or_ps(_mm256_cmp_ps(qymax, v_y0_lo, _CMP_LT_OQ),
                                                 _mm256_cmp_ps(qymin, v_y1_hi, _CMP_GT_OQ));
                    __m256 py0_v = _mm256_add_ps(_mm256_floor_ps(_mm256_sub_ps(qymin, v_half_hi)), v_one);
                    __m256 py1_v = _mm256_floor_ps(_mm256_sub_ps(qymax, v_half_lo));
                    __m256 miss_py = _mm256_cmp_ps(py0_v, py1_v, _CMP_GT_OQ);
                    unsigned hit_mask = (~(unsigned)_mm256_movemask_ps(_mm256_or_ps(miss_y, miss_py))) & 0xFFu;
                    if (!hit_mask) continue;

                    __m256 x00 = _mm256_loadu_ps(dx0 + c);
                    __m256 x10 = _mm256_loadu_ps(dx0 + c + 1);
                    __m256 x01 = _mm256_loadu_ps(dx1 + c);
                    __m256 x11 = _mm256_loadu_ps(dx1 + c + 1);
                    __m256 qxmin = _mm256_min_ps(_mm256_min_ps(x00, x10), _mm256_min_ps(x01, x11));
                    __m256 qxmax = _mm256_max_ps(_mm256_max_ps(x00, x10), _mm256_max_ps(x01, x11));
                    __m256 miss_x = _mm256_or_ps(_mm256_cmp_ps(qxmax, v_x0_lo, _CMP_LT_OQ),
                                                 _mm256_cmp_ps(qxmin, v_x1_hi, _CMP_GT_OQ));
                    __m256 px0_v = _mm256_add_ps(_mm256_floor_ps(_mm256_sub_ps(qxmin, v_half_hi)), v_one);
                    __m256 px1_v = _mm256_floor_ps(_mm256_sub_ps(qxmax, v_half_lo));
                    __m256 miss_px = _mm256_cmp_ps(px0_v, px1_v, _CMP_GT_OQ);
                    hit_mask &= (~(unsigned)_mm256_movemask_ps(_mm256_or_ps(miss_x, miss_px))) & 0xFFu;
                    if (!hit_mask) continue;

                    if (simd_1px_shade) {
                        __m256 eq_px = _mm256_cmp_ps(px0_v, px1_v, _CMP_EQ_OQ);
                        __m256 eq_py = _mm256_cmp_ps(py0_v, py1_v, _CMP_EQ_OQ);
                        __m256 in_x  = _mm256_and_ps(_mm256_cmp_ps(px0_v, v_zero, _CMP_GE_OQ),
                                                     _mm256_cmp_ps(px0_v, v_fw, _CMP_LT_OQ));
                        __m256 in_y  = _mm256_and_ps(_mm256_cmp_ps(py0_v, v_fcy0, _CMP_GE_OQ),
                                                     _mm256_cmp_ps(py0_v, v_fcy1, _CMP_LT_OQ));
                        unsigned single_mask = hit_mask & (unsigned)_mm256_movemask_ps(
                            _mm256_and_ps(_mm256_and_ps(eq_px, eq_py), _mm256_and_ps(in_x, in_y)));
                        unsigned multi_mask = hit_mask & ~single_mask;
                        unsigned hit2 = 0u, hit1 = 0u;
                        float t2_e0_a[8], t2_e1_a[8], t2_a_a[8];
                        float t1_e0_a[8], t1_e1_a[8], t1_a_a[8];

                        if (single_mask) {
                            __m256 cx = _mm256_add_ps(px0_v, v_half);
                            __m256 cy = _mm256_add_ps(py0_v, v_half);
                            /* Shared diagonal v01 -> v10 */
                            __m256 d_dx = _mm256_sub_ps(y01, y10);
                            __m256 d_dy = _mm256_sub_ps(x10, x01);
                            __m256 d_raw = _mm256_add_ps(_mm256_mul_ps(d_dy, _mm256_sub_ps(cy, y01)),
                                                         _mm256_mul_ps(d_dx, _mm256_sub_ps(cx, x01)));
                            __m256 d_eps = _mm256_mul_ps(v_nege4,
                                _mm256_add_ps(_mm256_andnot_ps(v_signbit, d_dx),
                                              _mm256_andnot_ps(v_signbit, d_dy)));

                            /* Tri 2: (v10, v11, v01) */
                            __m256 a2 = _mm256_sub_ps(_mm256_mul_ps(_mm256_sub_ps(x11, x10), _mm256_sub_ps(y01, y10)),
                                                      _mm256_mul_ps(_mm256_sub_ps(y11, y10), _mm256_sub_ps(x01, x10)));
                            __m256 abs_a2 = _mm256_andnot_ps(v_signbit, a2);
                            __m256 s2 = _mm256_and_ps(v_signbit, a2);
                            __m256 e0_dx = _mm256_sub_ps(y11, y01), e0_dy = _mm256_sub_ps(x01, x11);
                            __m256 t2_e0 = _mm256_xor_ps(_mm256_add_ps(_mm256_mul_ps(e0_dy, _mm256_sub_ps(cy, y11)),
                                                                       _mm256_mul_ps(e0_dx, _mm256_sub_ps(cx, x11))), s2);
                            __m256 t2_eps0 = _mm256_mul_ps(v_nege4,
                                _mm256_add_ps(_mm256_andnot_ps(v_signbit, e0_dx), _mm256_andnot_ps(v_signbit, e0_dy)));
                            __m256 t2_e1 = _mm256_xor_ps(d_raw, s2);
                            __m256 e2_dx = _mm256_sub_ps(y10, y11), e2_dy = _mm256_sub_ps(x11, x10);
                            __m256 t2_e2 = _mm256_xor_ps(_mm256_add_ps(_mm256_mul_ps(e2_dy, _mm256_sub_ps(cy, y10)),
                                                                       _mm256_mul_ps(e2_dx, _mm256_sub_ps(cx, x10))), s2);
                            __m256 t2_eps2 = _mm256_mul_ps(v_nege4,
                                _mm256_add_ps(_mm256_andnot_ps(v_signbit, e2_dx), _mm256_andnot_ps(v_signbit, e2_dy)));
                            __m256 m_t2 = _mm256_and_ps(
                                _mm256_and_ps(_mm256_cmp_ps(abs_a2, v_eps_a, _CMP_GE_OQ),
                                              _mm256_cmp_ps(t2_e0, t2_eps0, _CMP_GE_OQ)),
                                _mm256_and_ps(_mm256_cmp_ps(t2_e1, d_eps, _CMP_GE_OQ),
                                              _mm256_cmp_ps(t2_e2, t2_eps2, _CMP_GE_OQ)));
                            hit2 = single_mask & (unsigned)_mm256_movemask_ps(m_t2);
                            if (hit2) {
                                _mm256_storeu_ps(t2_e0_a, t2_e0);
                                _mm256_storeu_ps(t2_e1_a, t2_e1);
                                _mm256_storeu_ps(t2_a_a, abs_a2);
                            }

                            /* Tri 1: (v00, v10, v01) only for single lanes not already hit by Tri 2 */
                            unsigned rem1 = single_mask & ~hit2;
                            if (rem1) {
                                __m256 a1 = _mm256_sub_ps(_mm256_mul_ps(_mm256_sub_ps(x10, x00), _mm256_sub_ps(y01, y00)),
                                                          _mm256_mul_ps(_mm256_sub_ps(y10, y00), _mm256_sub_ps(x01, x00)));
                                __m256 abs_a1 = _mm256_andnot_ps(v_signbit, a1);
                                __m256 s1 = _mm256_and_ps(v_signbit, a1);
                                __m256 t1_e0 = _mm256_xor_ps(_mm256_xor_ps(d_raw, v_signbit), s1);
                                __m256 f1_dx = _mm256_sub_ps(y01, y00), f1_dy = _mm256_sub_ps(x00, x01);
                                __m256 t1_e1 = _mm256_xor_ps(_mm256_add_ps(_mm256_mul_ps(f1_dy, _mm256_sub_ps(cy, y01)),
                                                                           _mm256_mul_ps(f1_dx, _mm256_sub_ps(cx, x01))), s1);
                                __m256 t1_eps1 = _mm256_mul_ps(v_nege4,
                                    _mm256_add_ps(_mm256_andnot_ps(v_signbit, f1_dx), _mm256_andnot_ps(v_signbit, f1_dy)));
                                __m256 f2_dx = _mm256_sub_ps(y00, y10), f2_dy = _mm256_sub_ps(x10, x00);
                                __m256 t1_e2 = _mm256_xor_ps(_mm256_add_ps(_mm256_mul_ps(f2_dy, _mm256_sub_ps(cy, y00)),
                                                                           _mm256_mul_ps(f2_dx, _mm256_sub_ps(cx, x00))), s1);
                                __m256 t1_eps2 = _mm256_mul_ps(v_nege4,
                                    _mm256_add_ps(_mm256_andnot_ps(v_signbit, f2_dx), _mm256_andnot_ps(v_signbit, f2_dy)));
                                __m256 m_t1 = _mm256_and_ps(
                                    _mm256_and_ps(_mm256_cmp_ps(abs_a1, v_eps_a, _CMP_GE_OQ),
                                                  _mm256_cmp_ps(t1_e0, d_eps, _CMP_GE_OQ)),
                                    _mm256_and_ps(_mm256_cmp_ps(t1_e1, t1_eps1, _CMP_GE_OQ),
                                                  _mm256_cmp_ps(t1_e2, t1_eps2, _CMP_GE_OQ)));
                                hit1 = rem1 & (unsigned)_mm256_movemask_ps(m_t1);
                                if (hit1) {
                                    _mm256_storeu_ps(t1_e0_a, t1_e0);
                                    _mm256_storeu_ps(t1_e1_a, t1_e1);
                                    _mm256_storeu_ps(t1_a_a, abs_a1);
                                }
                            }
                        }

                        unsigned emit_mask = hit2 | hit1 | multi_mask;
                        if (!emit_mask) continue;

                        float py0_a[8], px0_a[8], px1_a[8], py1_a[8];
                        _mm256_storeu_ps(py0_a, py0_v);
                        if (hit2 | hit1 | multi_mask) _mm256_storeu_ps(px0_a, px0_v);
                        if (multi_mask) { _mm256_storeu_ps(px1_a, px1_v); _mm256_storeu_ps(py1_a, py1_v); }

                        const size_t row_base0 = (size_t)r * (size_t)vpr;
                        const size_t row_base1 = row_base0 + (size_t)vpr;
                        while (emit_mask) {
                            int lane = __builtin_ctz(emit_mask);
                            unsigned bit = 1u << lane;
                            emit_mask &= emit_mask - 1u;
                            if (hit2 & bit) {
                                int px0 = (int)px0_a[lane];
                                int py0 = (int)py0_a[lane];
                                float inv = 1.0f / t2_a_a[lane];
                                float w0 = t2_e0_a[lane] * inv;
                                float w1 = t2_e1_a[lane] * inv;
                                float w2 = 1.0f - w0 - w1;
                                int qc = c + lane;
                                const uint8_t *p10 = stm + (row_base0 + (size_t)qc + 1u) * 7u + 4u;
                                const uint8_t *p11 = stm + (row_base1 + (size_t)qc + 1u) * 7u + 4u;
                                const uint8_t *p01 = stm + (row_base1 + (size_t)qc) * 7u + 4u;
                                float cr = w0 * lut0_255[p10[0]] + w1 * lut0_255[p11[0]] + w2 * lut0_255[p01[0]] + 0.5f;
                                float cg = w0 * lut1_255[p10[1]] + w1 * lut1_255[p11[1]] + w2 * lut1_255[p01[1]] + 0.5f;
                                float cb = w0 * lut2_255[p10[2]] + w1 * lut2_255[p11[2]] + w2 * lut2_255[p01[2]] + 0.5f;
                                uint32_t rgba = (uint32_t)(uint8_t)(cr < 0.0f ? 0.0f : (cr > 255.0f ? 255.0f : cr))
                                              | ((uint32_t)(uint8_t)(cg < 0.0f ? 0.0f : (cg > 255.0f ? 255.0f : cg)) << 8)
                                              | ((uint32_t)(uint8_t)(cb < 0.0f ? 0.0f : (cb > 255.0f ? 255.0f : cb)) << 16)
                                              | 0xFF000000u;
                                int jb = (py0 - cy0) / band_h;
                                if (jb >= nj) jb = nj - 1;
                                bp_sh5_bin_push(&my_bins[jb], (1ULL << 63) | ((uint64_t)(unsigned)px0 << 32) | ((uint64_t)(unsigned)py0 << 48) | (uint64_t)rgba);
                            } else if (hit1 & bit) {
                                int px0 = (int)px0_a[lane];
                                int py0 = (int)py0_a[lane];
                                float inv = 1.0f / t1_a_a[lane];
                                float w0 = t1_e0_a[lane] * inv;
                                float w1 = t1_e1_a[lane] * inv;
                                float w2 = 1.0f - w0 - w1;
                                int qc = c + lane;
                                const uint8_t *p00 = stm + (row_base0 + (size_t)qc) * 7u + 4u;
                                const uint8_t *p10 = stm + (row_base0 + (size_t)qc + 1u) * 7u + 4u;
                                const uint8_t *p01 = stm + (row_base1 + (size_t)qc) * 7u + 4u;
                                float cr = w0 * lut0_255[p00[0]] + w1 * lut0_255[p10[0]] + w2 * lut0_255[p01[0]] + 0.5f;
                                float cg = w0 * lut1_255[p00[1]] + w1 * lut1_255[p10[1]] + w2 * lut1_255[p01[1]] + 0.5f;
                                float cb = w0 * lut2_255[p00[2]] + w1 * lut2_255[p10[2]] + w2 * lut2_255[p01[2]] + 0.5f;
                                uint32_t rgba = (uint32_t)(uint8_t)(cr < 0.0f ? 0.0f : (cr > 255.0f ? 255.0f : cr))
                                              | ((uint32_t)(uint8_t)(cg < 0.0f ? 0.0f : (cg > 255.0f ? 255.0f : cg)) << 8)
                                              | ((uint32_t)(uint8_t)(cb < 0.0f ? 0.0f : (cb > 255.0f ? 255.0f : cb)) << 16)
                                              | 0xFF000000u;
                                int jb = (py0 - cy0) / band_h;
                                if (jb >= nj) jb = nj - 1;
                                bp_sh5_bin_push(&my_bins[jb], (1ULL << 63) | ((uint64_t)(unsigned)px0 << 32) | ((uint64_t)(unsigned)py0 << 48) | (uint64_t)rgba);
                            } else {
                                int py0 = (int)py0_a[lane];
                                int py1 = (int)py1_a[lane];
                                if (py0 < cy0) py0 = cy0;
                                if (py1 >= cy1) py1 = cy1 - 1;
                                if (py0 > py1) continue;
                                int jb0 = (py0 - cy0) / band_h;
                                int jb1 = (py1 - cy0) / band_h;
                                if (jb1 >= nj) jb1 = nj - 1;
                                for (int jb = jb0; jb <= jb1; jb++)
                                    bp_sh5_bin_push_quad(&my_bins[jb], pool->job_y0[jb], pool->job_y1[jb], w,
                                                         r_packed, r, c + lane, px0_a[lane], px1_a[lane],
                                                         py0, py1);
                            }
                        }
                        continue;
                    }

                    float py0_a[8], px0_a[8], px1_a[8], py1_a[8];
                    _mm256_storeu_ps(py0_a, py0_v);
                    _mm256_storeu_ps(px0_a, px0_v);
                    _mm256_storeu_ps(px1_a, px1_v);
                    _mm256_storeu_ps(py1_a, py1_v);
                    while (hit_mask) {
                        int lane = __builtin_ctz(hit_mask);
                        hit_mask &= hit_mask - 1u;
                        int py0 = (int)py0_a[lane];
                        int py1 = (int)py1_a[lane];
                        if (py0 < cy0) py0 = cy0;
                        if (py1 >= cy1) py1 = cy1 - 1;
                        if (py0 > py1) continue;
                        int jb0 = (py0 - cy0) / band_h;
                        int jb1 = (py1 - cy0) / band_h;
                        if (jb1 >= nj) jb1 = nj - 1;
                        for (int jb = jb0; jb <= jb1; jb++)
                            bp_sh5_bin_push_quad(&my_bins[jb], pool->job_y0[jb], pool->job_y1[jb], w,
                                                 r_packed, r, c + lane, px0_a[lane], px1_a[lane],
                                                 py0, py1);
                    }
                }
            }
#elif defined(__ARM_NEON) || defined(__aarch64__)
            if (dy0 && dx0) {
                for (; c + 4 <= c1; c += 4) {
                    float32x4_t y00 = vld1q_f32(dy0 + c);
                    float32x4_t y10 = vld1q_f32(dy0 + c + 1);
                    float32x4_t y01 = vld1q_f32(dy1 + c);
                    float32x4_t y11 = vld1q_f32(dy1 + c + 1);
                    float32x4_t qymin = vminq_f32(vminq_f32(y00, y10), vminq_f32(y01, y11));
                    float32x4_t qymax = vmaxq_f32(vmaxq_f32(y00, y10), vmaxq_f32(y01, y11));
                    uint32x4_t miss_y = vorrq_u32(vcltq_f32(qymax, v_y0_lo), vcgtq_f32(qymin, v_y1_hi));
                    float32x4_t py0_v = vaddq_f32(vrndmq_f32(vsubq_f32(qymin, v_half_hi)), v_one);
                    float32x4_t py1_v = vrndmq_f32(vsubq_f32(qymax, v_half_lo));
                    uint32x4_t hit_y = vmvnq_u32(vorrq_u32(miss_y, vcgtq_f32(py0_v, py1_v)));
                    if (vmaxvq_u32(hit_y) == 0u) continue;

                    float32x4_t x00 = vld1q_f32(dx0 + c);
                    float32x4_t x10 = vld1q_f32(dx0 + c + 1);
                    float32x4_t x01 = vld1q_f32(dx1 + c);
                    float32x4_t x11 = vld1q_f32(dx1 + c + 1);
                    float32x4_t qxmin = vminq_f32(vminq_f32(x00, x10), vminq_f32(x01, x11));
                    float32x4_t qxmax = vmaxq_f32(vmaxq_f32(x00, x10), vmaxq_f32(x01, x11));
                    uint32x4_t miss_x = vorrq_u32(vcltq_f32(qxmax, v_x0_lo), vcgtq_f32(qxmin, v_x1_hi));
                    float32x4_t px0_v = vaddq_f32(vrndmq_f32(vsubq_f32(qxmin, v_half_hi)), v_one);
                    float32x4_t px1_v = vrndmq_f32(vsubq_f32(qxmax, v_half_lo));
                    uint32x4_t hit_xy = vbicq_u32(hit_y, vorrq_u32(miss_x, vcgtq_f32(px0_v, px1_v)));
                    unsigned hit_mask = vaddvq_u32(vandq_u32(hit_xy, v_qbits));
                    if (!hit_mask) continue;

                    if (simd_1px_shade) {
                        uint32x4_t eq_px = vceqq_f32(px0_v, px1_v);
                        uint32x4_t eq_py = vceqq_f32(py0_v, py1_v);
                        uint32x4_t in_x  = vandq_u32(vcgeq_f32(px0_v, v_zero), vcltq_f32(px0_v, v_fw));
                        uint32x4_t in_y  = vandq_u32(vcgeq_f32(py0_v, v_fcy0), vcltq_f32(py0_v, v_fcy1));
                        uint32x4_t m_s   = vandq_u32(vandq_u32(eq_px, eq_py), vandq_u32(in_x, in_y));
                        unsigned single_mask = hit_mask & vaddvq_u32(vandq_u32(m_s, v_qbits));
                        unsigned multi_mask = hit_mask & ~single_mask;
                        unsigned hit2 = 0u, hit1 = 0u;
                        float t2_e0_a[4], t2_e1_a[4], t2_a_a[4];
                        float t1_e0_a[4], t1_e1_a[4], t1_a_a[4];

                        if (single_mask) {
                            float32x4_t cx = vaddq_f32(px0_v, v_half);
                            float32x4_t cy = vaddq_f32(py0_v, v_half);
                            float32x4_t d_dx = vsubq_f32(y01, y10);
                            float32x4_t d_dy = vsubq_f32(x10, x01);
                            float32x4_t d_raw = vfmaq_f32(vmulq_f32(d_dx, vsubq_f32(cx, x01)), d_dy, vsubq_f32(cy, y01));
                            float32x4_t d_eps = vmulq_f32(v_nege4, vaddq_f32(vabsq_f32(d_dx), vabsq_f32(d_dy)));

                            float32x4_t a2 = vfmsq_f32(vmulq_f32(vsubq_f32(x11, x10), vsubq_f32(y01, y10)),
                                                       vsubq_f32(y11, y10), vsubq_f32(x01, x10));
                            float32x4_t abs_a2 = vabsq_f32(a2);
                            uint32x4_t s2 = vandq_u32(vreinterpretq_u32_f32(a2), v_signu);
                            float32x4_t e0_dx = vsubq_f32(y11, y01), e0_dy = vsubq_f32(x01, x11);
                            float32x4_t t2_e0 = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(
                                vfmaq_f32(vmulq_f32(e0_dx, vsubq_f32(cx, x11)), e0_dy, vsubq_f32(cy, y11))), s2));
                            float32x4_t t2_eps0 = vmulq_f32(v_nege4, vaddq_f32(vabsq_f32(e0_dx), vabsq_f32(e0_dy)));
                            float32x4_t t2_e1 = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(d_raw), s2));
                            float32x4_t e2_dx = vsubq_f32(y10, y11), e2_dy = vsubq_f32(x11, x10);
                            float32x4_t t2_e2 = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(
                                vfmaq_f32(vmulq_f32(e2_dx, vsubq_f32(cx, x10)), e2_dy, vsubq_f32(cy, y10))), s2));
                            float32x4_t t2_eps2 = vmulq_f32(v_nege4, vaddq_f32(vabsq_f32(e2_dx), vabsq_f32(e2_dy)));
                            uint32x4_t m_t2 = vandq_u32(
                                vandq_u32(vcgeq_f32(abs_a2, v_eps_a), vcgeq_f32(t2_e0, t2_eps0)),
                                vandq_u32(vcgeq_f32(t2_e1, d_eps),    vcgeq_f32(t2_e2, t2_eps2)));
                            hit2 = single_mask & vaddvq_u32(vandq_u32(m_t2, v_qbits));
                            if (hit2) {
                                vst1q_f32(t2_e0_a, t2_e0);
                                vst1q_f32(t2_e1_a, t2_e1);
                                vst1q_f32(t2_a_a, abs_a2);
                            }

                            unsigned rem1 = single_mask & ~hit2;
                            if (rem1) {
                                float32x4_t a1 = vfmsq_f32(vmulq_f32(vsubq_f32(x10, x00), vsubq_f32(y01, y00)),
                                                           vsubq_f32(y10, y00), vsubq_f32(x01, x00));
                                float32x4_t abs_a1 = vabsq_f32(a1);
                                uint32x4_t s1 = vandq_u32(vreinterpretq_u32_f32(a1), v_signu);
                                float32x4_t t1_e0 = vreinterpretq_f32_u32(veorq_u32(veorq_u32(vreinterpretq_u32_f32(d_raw), v_signu), s1));
                                float32x4_t f1_dx = vsubq_f32(y01, y00), f1_dy = vsubq_f32(x00, x01);
                                float32x4_t t1_e1 = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(
                                    vfmaq_f32(vmulq_f32(f1_dx, vsubq_f32(cx, x01)), f1_dy, vsubq_f32(cy, y01))), s1));
                                float32x4_t t1_eps1 = vmulq_f32(v_nege4, vaddq_f32(vabsq_f32(f1_dx), vabsq_f32(f1_dy)));
                                float32x4_t f2_dx = vsubq_f32(y00, y10), f2_dy = vsubq_f32(x10, x00);
                                float32x4_t t1_e2 = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(
                                    vfmaq_f32(vmulq_f32(f2_dx, vsubq_f32(cx, x00)), f2_dy, vsubq_f32(cy, y00))), s1));
                                float32x4_t t1_eps2 = vmulq_f32(v_nege4, vaddq_f32(vabsq_f32(f2_dx), vabsq_f32(f2_dy)));
                                uint32x4_t m_t1 = vandq_u32(
                                    vandq_u32(vcgeq_f32(abs_a1, v_eps_a), vcgeq_f32(t1_e0, d_eps)),
                                    vandq_u32(vcgeq_f32(t1_e1, t1_eps1),  vcgeq_f32(t1_e2, t1_eps2)));
                                hit1 = rem1 & vaddvq_u32(vandq_u32(m_t1, v_qbits));
                                if (hit1) {
                                    vst1q_f32(t1_e0_a, t1_e0);
                                    vst1q_f32(t1_e1_a, t1_e1);
                                    vst1q_f32(t1_a_a, abs_a1);
                                }
                            }
                        }

                        unsigned emit_mask = hit2 | hit1 | multi_mask;
                        if (!emit_mask) continue;

                        float py0_a[4], px0_a[4], px1_a[4], py1_a[4];
                        vst1q_f32(py0_a, py0_v);
                        if (hit2 | hit1 | multi_mask) vst1q_f32(px0_a, px0_v);
                        if (multi_mask) { vst1q_f32(px1_a, px1_v); vst1q_f32(py1_a, py1_v); }

                        const size_t row_base0 = (size_t)r * (size_t)vpr;
                        const size_t row_base1 = row_base0 + (size_t)vpr;
                        while (emit_mask) {
                            int lane = __builtin_ctz(emit_mask);
                            unsigned bit = 1u << lane;
                            emit_mask &= emit_mask - 1u;
                            if (hit2 & bit) {
                                int px0 = (int)px0_a[lane];
                                int py0 = (int)py0_a[lane];
                                float inv = 1.0f / t2_a_a[lane];
                                float w0 = t2_e0_a[lane] * inv;
                                float w1 = t2_e1_a[lane] * inv;
                                float w2 = 1.0f - w0 - w1;
                                int qc = c + lane;
                                const uint8_t *p10 = stm + (row_base0 + (size_t)qc + 1u) * 7u + 4u;
                                const uint8_t *p11 = stm + (row_base1 + (size_t)qc + 1u) * 7u + 4u;
                                const uint8_t *p01 = stm + (row_base1 + (size_t)qc) * 7u + 4u;
                                float cr = w0 * lut0_255[p10[0]] + w1 * lut0_255[p11[0]] + w2 * lut0_255[p01[0]] + 0.5f;
                                float cg = w0 * lut1_255[p10[1]] + w1 * lut1_255[p11[1]] + w2 * lut1_255[p01[1]] + 0.5f;
                                float cb = w0 * lut2_255[p10[2]] + w1 * lut2_255[p11[2]] + w2 * lut2_255[p01[2]] + 0.5f;
                                uint32_t rgba = (uint32_t)(uint8_t)(cr < 0.0f ? 0.0f : (cr > 255.0f ? 255.0f : cr))
                                              | ((uint32_t)(uint8_t)(cg < 0.0f ? 0.0f : (cg > 255.0f ? 255.0f : cg)) << 8)
                                              | ((uint32_t)(uint8_t)(cb < 0.0f ? 0.0f : (cb > 255.0f ? 255.0f : cb)) << 16)
                                              | 0xFF000000u;
                                int jb = (py0 - cy0) / band_h;
                                if (jb >= nj) jb = nj - 1;
                                bp_sh5_bin_push(&my_bins[jb], (1ULL << 63) | ((uint64_t)(unsigned)px0 << 32) | ((uint64_t)(unsigned)py0 << 48) | (uint64_t)rgba);
                            } else if (hit1 & bit) {
                                int px0 = (int)px0_a[lane];
                                int py0 = (int)py0_a[lane];
                                float inv = 1.0f / t1_a_a[lane];
                                float w0 = t1_e0_a[lane] * inv;
                                float w1 = t1_e1_a[lane] * inv;
                                float w2 = 1.0f - w0 - w1;
                                int qc = c + lane;
                                const uint8_t *p00 = stm + (row_base0 + (size_t)qc) * 7u + 4u;
                                const uint8_t *p10 = stm + (row_base0 + (size_t)qc + 1u) * 7u + 4u;
                                const uint8_t *p01 = stm + (row_base1 + (size_t)qc) * 7u + 4u;
                                float cr = w0 * lut0_255[p00[0]] + w1 * lut0_255[p10[0]] + w2 * lut0_255[p01[0]] + 0.5f;
                                float cg = w0 * lut1_255[p00[1]] + w1 * lut1_255[p10[1]] + w2 * lut1_255[p01[1]] + 0.5f;
                                float cb = w0 * lut2_255[p00[2]] + w1 * lut2_255[p10[2]] + w2 * lut2_255[p01[2]] + 0.5f;
                                uint32_t rgba = (uint32_t)(uint8_t)(cr < 0.0f ? 0.0f : (cr > 255.0f ? 255.0f : cr))
                                              | ((uint32_t)(uint8_t)(cg < 0.0f ? 0.0f : (cg > 255.0f ? 255.0f : cg)) << 8)
                                              | ((uint32_t)(uint8_t)(cb < 0.0f ? 0.0f : (cb > 255.0f ? 255.0f : cb)) << 16)
                                              | 0xFF000000u;
                                int jb = (py0 - cy0) / band_h;
                                if (jb >= nj) jb = nj - 1;
                                bp_sh5_bin_push(&my_bins[jb], (1ULL << 63) | ((uint64_t)(unsigned)px0 << 32) | ((uint64_t)(unsigned)py0 << 48) | (uint64_t)rgba);
                            } else {
                                int py0 = (int)py0_a[lane];
                                int py1 = (int)py1_a[lane];
                                if (py0 < cy0) py0 = cy0;
                                if (py1 >= cy1) py1 = cy1 - 1;
                                if (py0 > py1) continue;
                                int jb0 = (py0 - cy0) / band_h;
                                int jb1 = (py1 - cy0) / band_h;
                                if (jb1 >= nj) jb1 = nj - 1;
                                for (int jb = jb0; jb <= jb1; jb++)
                                    bp_sh5_bin_push_quad(&my_bins[jb], pool->job_y0[jb], pool->job_y1[jb], w,
                                                         r_packed, r, c + lane, px0_a[lane], px1_a[lane],
                                                         py0, py1);
                            }
                        }
                        continue;
                    }

                    float py0_a[4], px0_a[4], px1_a[4], py1_a[4];
                    vst1q_f32(py0_a, py0_v);
                    vst1q_f32(px0_a, px0_v);
                    vst1q_f32(px1_a, px1_v);
                    vst1q_f32(py1_a, py1_v);
                    while (hit_mask) {
                        int lane = __builtin_ctz(hit_mask);
                        hit_mask &= hit_mask - 1u;
                        int py0 = (int)py0_a[lane];
                        int py1 = (int)py1_a[lane];
                        if (py0 < cy0) py0 = cy0;
                        if (py1 >= cy1) py1 = cy1 - 1;
                        if (py0 > py1) continue;
                        int jb0 = (py0 - cy0) / band_h;
                        int jb1 = (py1 - cy0) / band_h;
                        if (jb1 >= nj) jb1 = nj - 1;
                        for (int jb = jb0; jb <= jb1; jb++)
                            bp_sh5_bin_push_quad(&my_bins[jb], pool->job_y0[jb], pool->job_y1[jb], w,
                                                 r_packed, r, c + lane, px0_a[lane], px1_a[lane],
                                                 py0, py1);
                    }
                }
            }
#endif
            for (; c < c1; c++) {
                float x00, x10, x01, x11, y00, y10, y01, y11;
                if (dx0 && dy0) {
                    x00 = dx0[c]; x10 = dx0[c + 1]; x01 = dx1[c]; x11 = dx1[c + 1];
                    y00 = dy0[c]; y10 = dy0[c + 1]; y01 = dy1[c]; y11 = dy1[c + 1];
                } else {
                    const bp_mesh_vert *v00 = &vrow0[c], *v10 = &vrow0[c + 1], *v01 = &vrow1[c], *v11 = &vrow1[c + 1];
                    x00 = v00->dx; x10 = v10->dx; x01 = v01->dx; x11 = v11->dx;
                    y00 = v00->dy; y10 = v10->dy; y01 = v01->dy; y11 = v11->dy;
                }
                float qymin = bp_minf(bp_minf(y00, y10), bp_minf(y01, y11));
                float qymax = bp_maxf(bp_maxf(y00, y10), bp_maxf(y01, y11));
                if (qymax < f_cy0 + 0.499f || qymin > f_cy1 - 0.499f) continue;
                float qxmin = bp_minf(bp_minf(x00, x10), bp_minf(x01, x11));
                float qxmax = bp_maxf(bp_maxf(x00, x10), bp_maxf(x01, x11));
                if (qxmax < 0.499f || qxmin > fw - 0.499f) continue;
                int px0 = bp_fast_floorf((qxmin > -1.0f ? qxmin : -1.0f) - 0.5005f) + 1;
                int px1 = bp_fast_floorf((qxmax < fw + 1.0f ? qxmax : fw + 1.0f) - 0.4995f);
                if (px0 < 0) px0 = 0;
                if (px1 >= w) px1 = w - 1;
                if (px0 > px1) continue;
                int py0 = bp_fast_floorf((qymin > f_cy0 - 1.0f ? qymin : f_cy0 - 1.0f) - 0.5005f) + 1;
                int py1 = bp_fast_floorf((qymax < f_cy1 + 1.0f ? qymax : f_cy1 + 1.0f) - 0.4995f);
                if (py0 < cy0) py0 = cy0;
                if (py1 >= cy1) py1 = cy1 - 1;
                if (py0 > py1) continue;
                int jb0 = (py0 - cy0) / band_h;
                int jb1 = (py1 - cy0) / band_h;
                if (jb1 >= nj) jb1 = nj - 1;
                for (int jb = jb0; jb <= jb1; jb++)
                    bp_sh5_bin_push_quad(&my_bins[jb], pool->job_y0[jb], pool->job_y1[jb], w,
                                         r_packed, r, c, px0, px1, py0, py1);
            }
        }
    }
}

/* Unified shared-diagonal painter-order quad rasterizer for narrow lazy RGB8 quads.
 * Tests Tri 2 (v10, v11, v01) before Tri 1 (v00, v10, v01) in a single pixel pass,
 * sharing the diagonal edge (v01->v10) and avoiding redundant bbox/loop/color work. */
/* Occlusion-aware scalar fallback for wide lazy RGB8 triangles (qdx > 4) in reverse painter order. */
static BP_NOINLINE void bp_rasterize_tri_lazy_u8_occ(const bp_sh5_ctx * restrict ctx,
                                                     float ax, float ay, size_t ia,
                                                     float bx, float by, size_t ib,
                                                     float cx, float cy, size_t ic,
                                                     int w, int by0, int by1,
                                                     uint8_t * restrict out8,
                                                     uint64_t * restrict occ, int occ_stride) {
    float area2 = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (fabsf(area2) < 1e-8f) return;
    if (area2 < 0.0f) {
        float tx = bx, ty = by; size_t ti = ib;
        bx = cx; by = cy; ib = ic;
        cx = tx; cy = ty; ic = ti;
        area2 = -area2;
    }
    float fxmin = bp_minf(ax, bp_minf(bx, cx));
    float fxmax = bp_maxf(ax, bp_maxf(bx, cx));
    float fymin = bp_minf(ay, bp_minf(by, cy));
    float fymax = bp_maxf(ay, bp_maxf(by, cy));
    if (fxmax < 0.4995f || fxmin > (float)w - 0.4995f) return;
    if (fymax < (float)by0 + 0.4995f || fymin > (float)by1 - 0.4995f) return;
    int ix0 = (fxmin <= 0.0f) ? 0 : (int)(fxmin + 0.4995f);
    int ix1 = (fxmax >= (float)w) ? (w - 1) : (int)(fxmax - 0.4995f);
    int iy0 = (fymin <= (float)by0) ? by0 : (int)(fymin + 0.4995f);
    int iy1 = (fymax >= (float)by1) ? (by1 - 1) : (int)(fymax - 0.4995f);
    if (ix0 > ix1 || iy0 > iy1) return;

    const float a0_dx = by - cy, a0_dy = cx - bx;
    const float a1_dx = cy - ay, a1_dy = ax - cx;
    const float a2_dx = ay - by, a2_dy = bx - ax;
    const float eps0 = -1e-4f * (fabsf(a0_dx) + fabsf(a0_dy));
    const float eps1 = -1e-4f * (fabsf(a1_dx) + fabsf(a1_dy));
    const float eps2 = -1e-4f * (fabsf(a2_dx) + fabsf(a2_dy));
    const float start_x = (float)ix0 + 0.5f;

    bool loaded = false;
    float r_b = 0.0f, g_b = 0.0f, b_b = 0.0f;
    float r_c0 = 0.0f, r_c1 = 0.0f, g_c0 = 0.0f, g_c1 = 0.0f, b_c0 = 0.0f, b_c1 = 0.0f;
    uint32_t *out32 = (uint32_t *)out8;

    for (int py = iy0; py <= iy1; py++) {
        const float pyc = (float)py + 0.5f;
        float e0 = a0_dy * (pyc - by) + a0_dx * (start_x - bx);
        float e1 = a1_dy * (pyc - cy) + a1_dx * (start_x - cx);
        float e2 = a2_dy * (pyc - ay) + a2_dx * (start_x - ax);
        uint64_t *occ_row = occ + (size_t)(py - by0) * (size_t)occ_stride;
        uint32_t *dst_row = out32 + (size_t)py * (size_t)w;
        for (int px = ix0; px <= ix1; px++) {
            if (e0 >= eps0 && e1 >= eps1 && e2 >= eps2) {
                uint64_t bit = 1ULL << (px & 63);
                uint64_t *ow = &occ_row[px >> 6];
                if (!(*ow & bit)) {
                    *ow |= bit;
                    if (!loaded) {
                        const float inv_a = 1.0f / area2;
                        const uint8_t *stm = ctx->stm_data;
                        const float *l0 = ctx->lut0_255, *l1 = ctx->lut1_255, *l2 = ctx->lut2_255;
                        const uint8_t *pa = stm + ia * 7u + 4u;
                        const uint8_t *pb = stm + ib * 7u + 4u;
                        const uint8_t *pc = stm + ic * 7u + 4u;
                        float rc = l0[pc[0]], gc = l1[pc[1]], bc = l2[pc[2]];
                        r_b = rc + 0.5f; g_b = gc + 0.5f; b_b = bc + 0.5f;
                        r_c0 = (l0[pa[0]] - rc) * inv_a; r_c1 = (l0[pb[0]] - rc) * inv_a;
                        g_c0 = (l1[pa[1]] - gc) * inv_a; g_c1 = (l1[pb[1]] - gc) * inv_a;
                        b_c0 = (l2[pa[2]] - bc) * inv_a; b_c1 = (l2[pb[2]] - bc) * inv_a;
                        loaded = true;
                    }
                    float fr = r_b + e0 * r_c0 + e1 * r_c1;
                    float fg = g_b + e0 * g_c0 + e1 * g_c1;
                    float fb = b_b + e0 * b_c0 + e1 * b_c1;
                    uint32_t r8 = (uint32_t)(uint8_t)(fr < 0.0f ? 0.0f : (fr > 255.0f ? 255.0f : fr));
                    uint32_t g8 = (uint32_t)(uint8_t)(fg < 0.0f ? 0.0f : (fg > 255.0f ? 255.0f : fg));
                    uint32_t b8 = (uint32_t)(uint8_t)(fb < 0.0f ? 0.0f : (fb > 255.0f ? 255.0f : fb));
                    dst_row[px] = r8 | (g8 << 8) | (b8 << 16) | 0xFF000000u;
                }
            }
            e0 += a0_dx;
            e1 += a1_dx;
            e2 += a2_dx;
        }
    }
}

static BP_NOINLINE void bp_rasterize_quad_lazy_u8_wide_occ(const bp_sh5_ctx * restrict ctx,
                                                           size_t i00, size_t i01,
                                                           int w, int by0, int by1,
                                                           uint8_t * restrict out8,
                                                           uint64_t * restrict occ, int occ_stride,
                                                           float x00, float y00,
                                                           float x10, float y10,
                                                           float x01, float y01,
                                                           float x11, float y11) {
    /* Reverse painter order: Tri 2 first, then Tri 1 */
    bp_rasterize_tri_lazy_u8_occ(ctx, x10, y10, i00 + 1u, x11, y11, i01 + 1u, x01, y01, i01,
                                 w, by0, by1, out8, occ, occ_stride);
    bp_rasterize_tri_lazy_u8_occ(ctx, x00, y00, i00, x10, y10, i00 + 1u, x01, y01, i01,
                                 w, by0, by1, out8, occ, occ_stride);
}

static inline unsigned bp_occ_unocc4(const uint64_t * restrict occ_row, int w0, int sh,
                                     int qdx, unsigned row_mask) {
    uint64_t bits = occ_row[w0] >> sh;
    if (sh > 64 - qdx) bits |= occ_row[w0 + 1] << (64 - sh);
    return (~(unsigned)bits) & row_mask;
}

static inline void bp_occ_mark4(uint64_t * restrict occ_row, int w0, int sh,
                                int qdx, unsigned hit_mask) {
    occ_row[w0] |= (uint64_t)hit_mask << sh;
    if (sh > 64 - qdx) occ_row[w0 + 1] |= (uint64_t)hit_mask >> (64 - sh);
}

#if defined(__AVX2__)
static inline void bp_sh5_store_8px_avx2(uint32_t * restrict dst0, int w, bool safe4,
                                         unsigned mask, __m256i vpix) {
    static const int32_t s_mask4[16][4] = {
        { 0, 0, 0, 0}, {-1, 0, 0, 0}, { 0,-1, 0, 0}, {-1,-1, 0, 0},
        { 0, 0,-1, 0}, {-1, 0,-1, 0}, { 0,-1,-1, 0}, {-1,-1,-1, 0},
        { 0, 0, 0,-1}, {-1, 0, 0,-1}, { 0,-1, 0,-1}, {-1,-1, 0,-1},
        { 0, 0,-1,-1}, {-1, 0,-1,-1}, { 0,-1,-1,-1}, {-1,-1,-1,-1},
    };
    unsigned m_lo = mask & 0xFu;
    unsigned m_hi = mask >> 4;
    if (safe4) {
        if (m_lo) {
            __m128i vm = _mm_loadu_si128((const __m128i *)s_mask4[m_lo]);
            __m128i old0 = _mm_loadu_si128((const __m128i *)dst0);
            _mm_storeu_si128((__m128i *)dst0, _mm_blendv_epi8(old0, _mm256_castsi256_si128(vpix), vm));
        }
        if (m_hi) {
            __m128i vm = _mm_loadu_si128((const __m128i *)s_mask4[m_hi]);
            uint32_t *dst1 = dst0 + w;
            __m128i old1 = _mm_loadu_si128((const __m128i *)dst1);
            _mm_storeu_si128((__m128i *)dst1, _mm_blendv_epi8(old1, _mm256_extracti128_si256(vpix, 1), vm));
        }
    } else {
        uint32_t pix8[8];
        _mm256_storeu_si256((__m256i *)pix8, vpix);
        while (m_lo) { int l = __builtin_ctz(m_lo); m_lo &= m_lo - 1u; dst0[l] = pix8[l]; }
        if (m_hi) {
            uint32_t *dst1 = dst0 + w;
            while (m_hi) { int l = __builtin_ctz(m_hi); m_hi &= m_hi - 1u; dst1[l] = pix8[l + 4]; }
        }
    }
}
#endif

BP_ALWAYS_INLINE void bp_rasterize_quad_visible_u8_occ(const bp_sh5_ctx * restrict ctx,
                                                         size_t i00, size_t i01,
                                                         int w, int by0,
                                                         int ix0, int qdx, int iy0, int iy1,
                                                         unsigned first_valid,
                                                         uint8_t * restrict out8,
                                                         uint64_t * restrict occ_base, int occ_stride,
                                                         float x00, float y00,
                                                         float x10, float y10,
                                                         float x01, float y01,
                                                         float x11, float y11) {
    (void)by0;
    const unsigned row_mask = (1u << qdx) - 1u;
    const int w0 = ix0 >> 6;
    const int sh = ix0 & 63;

    /* Tri 2: (v10, v11, v01) and Tri 1: (v00, v10, v01) share diagonal v01 -> v10 */
    const float a2_raw = (x11 - x10) * (y01 - y10) - (y11 - y10) * (x01 - x10);
    const float a1_raw = (x10 - x00) * (y01 - y00) - (y10 - y00) * (x01 - x00);
    const float abs_a2 = fabsf(a2_raw);
    const float abs_a1 = fabsf(a1_raw);
    const bool ok2 = (abs_a2 >= 1e-8f);
    const bool ok1 = (abs_a1 >= 1e-8f);
    if (!ok2 && !ok1) return;

    const float s2 = (a2_raw >= 0.0f) ? 1.0f : -1.0f;
    const float s1 = (a1_raw >= 0.0f) ? 1.0f : -1.0f;

    const float start_x = (float)ix0 + 0.5f;
    const float start_y = (float)iy0 + 0.5f;

    const float s12 = -s1 * s2;
    const float d_dx = s2 * (y01 - y10), d_dy = s2 * (x10 - x01);
    const float d_eps = -1e-4f * (fabsf(d_dx) + fabsf(d_dy));
    float d_row = d_dy * (start_y - y01) + d_dx * (start_x - x01);

    const float t2_e0_dx = s2 * (y11 - y01), t2_e0_dy = s2 * (x01 - x11);
    const float t2_e2_dx = s2 * (y10 - y11), t2_e2_dy = s2 * (x11 - x10);
    const float t2_eps0 = -1e-4f * (fabsf(t2_e0_dx) + fabsf(t2_e0_dy));
    const float t2_eps2 = -1e-4f * (fabsf(t2_e2_dx) + fabsf(t2_e2_dy));
    float t2_e0_row = t2_e0_dy * (start_y - y11) + t2_e0_dx * (start_x - x11);
    float t2_e2_row = t2_e2_dy * (start_y - y10) + t2_e2_dx * (start_x - x10);

    const float t1_e1_dx = s1 * (y01 - y00), t1_e1_dy = s1 * (x00 - x01);
    const float t1_e2_dx = s1 * (y00 - y10), t1_e2_dy = s1 * (x10 - x00);
    const float t1_eps1 = -1e-4f * (fabsf(t1_e1_dx) + fabsf(t1_e1_dy));
    const float t1_eps2 = -1e-4f * (fabsf(t1_e2_dx) + fabsf(t1_e2_dy));
    float t1_e1_row = t1_e1_dy * (start_y - y01) + t1_e1_dx * (start_x - x01);
    float t1_e2_row = t1_e2_dy * (start_y - y00) + t1_e2_dx * (start_x - x00);

    const uint8_t *stm = ctx->stm_data;
    const float *l0 = ctx->lut0_255, *l1 = ctx->lut1_255, *l2 = ctx->lut2_255;
    bool load2 = false, load1 = false;
    float r10 = 0.0f, g10 = 0.0f, b10 = 0.0f;
    float r01 = 0.0f, g01 = 0.0f, b01 = 0.0f;
    float r2_c0 = 0.0f, r2_c1 = 0.0f, g2_c0 = 0.0f, g2_c1 = 0.0f, b2_c0 = 0.0f, b2_c1 = 0.0f;
    float r1_c0 = 0.0f, r1_c1 = 0.0f, g1_c0 = 0.0f, g1_c1 = 0.0f, b1_c0 = 0.0f, b1_c1 = 0.0f;
    float r_base = 0.0f, g_base = 0.0f, b_base = 0.0f;

#if defined(__AVX2__)
    {
        const __m256 v_ox = _mm256_setr_ps(0.0f, 1.0f, 2.0f, 3.0f, 0.0f, 1.0f, 2.0f, 3.0f);
        const __m256 v_oy = _mm256_setr_ps(0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
        const bool safe4 = (ix0 <= w - 4);
        uint32_t *out32 = (uint32_t *)out8;
        size_t row_idx = (size_t)iy0 * (size_t)w + (size_t)ix0;
        uint64_t *orow = occ_base;

        for (int py = iy0; py <= iy1; py += 2, row_idx += (size_t)w * 2u, orow += (size_t)occ_stride * 2u) {
            unsigned valid = (py == iy0) ? first_valid : bp_occ_unocc4(orow, w0, sh, qdx, row_mask);
            if (py < iy1) valid |= bp_occ_unocc4(orow + occ_stride, w0, sh, qdx, row_mask) << 4;
            if (!valid) {
                if (py + 2 > iy1) break;
                d_row += 2.0f * d_dy;
                t2_e0_row += 2.0f * t2_e0_dy; t2_e2_row += 2.0f * t2_e2_dy;
                t1_e1_row += 2.0f * t1_e1_dy; t1_e2_row += 2.0f * t1_e2_dy;
                continue;
            }
            const __m256 vd = _mm256_add_ps(_mm256_add_ps(_mm256_set1_ps(d_row),
                                                          _mm256_mul_ps(v_ox, _mm256_set1_ps(d_dx))),
                                            _mm256_mul_ps(v_oy, _mm256_set1_ps(d_dy)));
            unsigned m2 = 0u;
            __m256 vt2e0 = _mm256_setzero_ps();
            if (ok2) {
                vt2e0 = _mm256_add_ps(_mm256_add_ps(_mm256_set1_ps(t2_e0_row),
                                                    _mm256_mul_ps(v_ox, _mm256_set1_ps(t2_e0_dx))),
                                      _mm256_mul_ps(v_oy, _mm256_set1_ps(t2_e0_dy)));
                __m256 vt2e2 = _mm256_add_ps(_mm256_add_ps(_mm256_set1_ps(t2_e2_row),
                                                           _mm256_mul_ps(v_ox, _mm256_set1_ps(t2_e2_dx))),
                                             _mm256_mul_ps(v_oy, _mm256_set1_ps(t2_e2_dy)));
                __m256 h2 = _mm256_and_ps(_mm256_cmp_ps(vd, _mm256_set1_ps(d_eps), _CMP_GE_OQ),
                                          _mm256_and_ps(_mm256_cmp_ps(vt2e0, _mm256_set1_ps(t2_eps0), _CMP_GE_OQ),
                                                        _mm256_cmp_ps(vt2e2, _mm256_set1_ps(t2_eps2), _CMP_GE_OQ)));
                m2 = (unsigned)_mm256_movemask_ps(h2) & valid;
            }
            if (m2) {
                if (!load2) {
                    const float inv_a2 = 1.0f / abs_a2;
                    const uint8_t *p11 = stm + (i01 + 1u) * 7u + 4u;
                    float r11 = l0[p11[0]], g11 = l1[p11[1]], b11 = l2[p11[2]];
                    if (!load1) {
                        const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                        const uint8_t *p01 = stm + i01 * 7u + 4u;
                        r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                        r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                        r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                    }
                    r2_c0 = (r10 - r01) * inv_a2; r2_c1 = (r11 - r01) * inv_a2;
                    g2_c0 = (g10 - g01) * inv_a2; g2_c1 = (g11 - g01) * inv_a2;
                    b2_c0 = (b10 - b01) * inv_a2; b2_c1 = (b11 - b01) * inv_a2;
                    load2 = true;
                }
                const __m256 v_zero = _mm256_setzero_ps();
                const __m256 v_255  = _mm256_set1_ps(255.0f);
                __m256 fr = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vt2e0, _mm256_set1_ps(r2_c0)),
                                                        _mm256_mul_ps(vd, _mm256_set1_ps(r2_c1))),
                                          _mm256_set1_ps(r_base));
                __m256 fg = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vt2e0, _mm256_set1_ps(g2_c0)),
                                                        _mm256_mul_ps(vd, _mm256_set1_ps(g2_c1))),
                                          _mm256_set1_ps(g_base));
                __m256 fb = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vt2e0, _mm256_set1_ps(b2_c0)),
                                                        _mm256_mul_ps(vd, _mm256_set1_ps(b2_c1))),
                                          _mm256_set1_ps(b_base));
                __m256i ir = _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(fr, v_zero), v_255));
                __m256i ig = _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(fg, v_zero), v_255));
                __m256i ib = _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(fb, v_zero), v_255));
                __m256i vpix = _mm256_or_si256(_mm256_or_si256(ir, _mm256_slli_epi32(ig, 8)),
                                               _mm256_or_si256(_mm256_slli_epi32(ib, 16),
                                                               _mm256_set1_epi32((int)0xFF000000u)));
                bp_sh5_store_8px_avx2(out32 + row_idx, w, safe4, m2, vpix);
            }
            unsigned m1 = 0u;
            unsigned rem = valid & ~m2;
            if (ok1 && rem) {
                __m256 vt1e0 = _mm256_mul_ps(_mm256_set1_ps(s12), vd);
                __m256 vt1e1 = _mm256_add_ps(_mm256_add_ps(_mm256_set1_ps(t1_e1_row),
                                                           _mm256_mul_ps(v_ox, _mm256_set1_ps(t1_e1_dx))),
                                             _mm256_mul_ps(v_oy, _mm256_set1_ps(t1_e1_dy)));
                __m256 vt1e2 = _mm256_add_ps(_mm256_add_ps(_mm256_set1_ps(t1_e2_row),
                                                           _mm256_mul_ps(v_ox, _mm256_set1_ps(t1_e2_dx))),
                                             _mm256_mul_ps(v_oy, _mm256_set1_ps(t1_e2_dy)));
                __m256 h1 = _mm256_and_ps(_mm256_cmp_ps(vt1e0, _mm256_set1_ps(d_eps), _CMP_GE_OQ),
                                          _mm256_and_ps(_mm256_cmp_ps(vt1e1, _mm256_set1_ps(t1_eps1), _CMP_GE_OQ),
                                                        _mm256_cmp_ps(vt1e2, _mm256_set1_ps(t1_eps2), _CMP_GE_OQ)));
                m1 = (unsigned)_mm256_movemask_ps(h1) & rem;
                if (m1) {
                    if (!load1) {
                        const float inv_a1 = 1.0f / abs_a1;
                        const uint8_t *p00 = stm + i00 * 7u + 4u;
                        float r00 = l0[p00[0]], g00 = l1[p00[1]], b00 = l2[p00[2]];
                        if (!load2) {
                            const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                            const uint8_t *p01 = stm + i01 * 7u + 4u;
                            r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                            r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                            r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                        }
                        r1_c0 = (r00 - r01) * inv_a1; r1_c1 = (r10 - r01) * inv_a1;
                        g1_c0 = (g00 - g01) * inv_a1; g1_c1 = (g10 - g01) * inv_a1;
                        b1_c0 = (b00 - b01) * inv_a1; b1_c1 = (b10 - b01) * inv_a1;
                        load1 = true;
                    }
                    const __m256 v_zero = _mm256_setzero_ps();
                    const __m256 v_255  = _mm256_set1_ps(255.0f);
                    __m256 fr = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vt1e0, _mm256_set1_ps(r1_c0)),
                                                            _mm256_mul_ps(vt1e1, _mm256_set1_ps(r1_c1))),
                                              _mm256_set1_ps(r_base));
                    __m256 fg = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vt1e0, _mm256_set1_ps(g1_c0)),
                                                            _mm256_mul_ps(vt1e1, _mm256_set1_ps(g1_c1))),
                                              _mm256_set1_ps(g_base));
                    __m256 fb = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vt1e0, _mm256_set1_ps(b1_c0)),
                                                            _mm256_mul_ps(vt1e1, _mm256_set1_ps(b1_c1))),
                                              _mm256_set1_ps(b_base));
                    __m256i ir = _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(fr, v_zero), v_255));
                    __m256i ig = _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(fg, v_zero), v_255));
                    __m256i ib = _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(fb, v_zero), v_255));
                    __m256i vpix = _mm256_or_si256(_mm256_or_si256(ir, _mm256_slli_epi32(ig, 8)),
                                                   _mm256_or_si256(_mm256_slli_epi32(ib, 16),
                                                                   _mm256_set1_epi32((int)0xFF000000u)));
                    bp_sh5_store_8px_avx2(out32 + row_idx, w, safe4, m1, vpix);
                }
            }
            unsigned m_all = m2 | m1;
            if (m_all & 0xFu) bp_occ_mark4(orow, w0, sh, qdx, m_all & 0xFu);
            if (m_all >> 4)   bp_occ_mark4(orow + occ_stride, w0, sh, qdx, m_all >> 4);
            if (py + 2 > iy1) break;
            d_row += 2.0f * d_dy;
            t2_e0_row += 2.0f * t2_e0_dy; t2_e2_row += 2.0f * t2_e2_dy;
            t1_e1_row += 2.0f * t1_e1_dy; t1_e2_row += 2.0f * t1_e2_dy;
        }
        return;
    }
#elif defined(__ARM_NEON) || defined(__aarch64__)
    {
        static const float s_ox4[4] = {0.0f, 1.0f, 2.0f, 3.0f};
        static const uint32_t s_m4[16][4] = {
            { 0u, 0u, 0u, 0u}, {~0u, 0u, 0u, 0u}, { 0u,~0u, 0u, 0u}, {~0u,~0u, 0u, 0u},
            { 0u, 0u,~0u, 0u}, {~0u, 0u,~0u, 0u}, { 0u,~0u,~0u, 0u}, {~0u,~0u,~0u, 0u},
            { 0u, 0u, 0u,~0u}, {~0u, 0u, 0u,~0u}, { 0u,~0u, 0u,~0u}, {~0u,~0u, 0u,~0u},
            { 0u, 0u,~0u,~0u}, {~0u, 0u,~0u,~0u}, { 0u,~0u,~0u,~0u}, {~0u,~0u,~0u,~0u},
        };
        static const uint32_t s_qb4[4] = {1u, 2u, 4u, 8u};
        const float32x4_t v_ox = vld1q_f32(s_ox4);
        const uint32x4_t v_qb = vld1q_u32(s_qb4);
        const float32x4_t v_zero = vdupq_n_f32(0.0f);
        const float32x4_t v_255  = vdupq_n_f32(255.0f);
        const uint32x4_t v_alpha = vdupq_n_u32(0xFF000000u);
        const bool safe4 = (ix0 <= w - 4);
        uint32_t *out32 = (uint32_t *)out8;
        size_t row_idx = (size_t)iy0 * (size_t)w + (size_t)ix0;
        uint64_t *orow = occ_base;

        /* Single-row quads: tight scalar path, lane-for-lane bit-exact with the
         * 4-lane NEON block below (each lane l evaluates fmaf(l, dx, row)). */
        if (iy0 == iy1) {
            unsigned valid = first_valid;
            if (!valid) return;
            uint32_t *dst0 = out32 + row_idx;
            unsigned hm2 = 0u, hm1 = 0u;
            for (int l = 0; l < qdx; l++) {
                if (!(valid & (1u << l))) continue;
                const float fl = (float)l;
                const float d = fmaf(fl, d_dx, d_row);
                bool hit2 = false;
                if (ok2) {
                    const float t2e0 = fmaf(fl, t2_e0_dx, t2_e0_row);
                    const float t2e2 = fmaf(fl, t2_e2_dx, t2_e2_row);
                    if (d >= d_eps && t2e0 >= t2_eps0 && t2e2 >= t2_eps2) {
                        hit2 = true;
                        hm2 |= 1u << l;
                        if (!load2) {
                            const float inv_a2 = 1.0f / abs_a2;
                            const uint8_t *p11 = stm + (i01 + 1u) * 7u + 4u;
                            float r11 = l0[p11[0]], g11 = l1[p11[1]], b11 = l2[p11[2]];
                            if (!load1) {
                                const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                                const uint8_t *p01 = stm + i01 * 7u + 4u;
                                r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                                r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                                r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                            }
                            r2_c0 = (r10 - r01) * inv_a2; r2_c1 = (r11 - r01) * inv_a2;
                            g2_c0 = (g10 - g01) * inv_a2; g2_c1 = (g11 - g01) * inv_a2;
                            b2_c0 = (b10 - b01) * inv_a2; b2_c1 = (b11 - b01) * inv_a2;
                            load2 = true;
                        }
                        float fr = fmaf(d, r2_c1, fmaf(t2e0, r2_c0, r_base));
                        float fg = fmaf(d, g2_c1, fmaf(t2e0, g2_c0, g_base));
                        float fb = fmaf(d, b2_c1, fmaf(t2e0, b2_c0, b_base));
                        uint32_t r8 = (uint32_t)(uint8_t)(fr < 0.0f ? 0.0f : (fr > 255.0f ? 255.0f : fr));
                        uint32_t g8 = (uint32_t)(uint8_t)(fg < 0.0f ? 0.0f : (fg > 255.0f ? 255.0f : fg));
                        uint32_t b8 = (uint32_t)(uint8_t)(fb < 0.0f ? 0.0f : (fb > 255.0f ? 255.0f : fb));
                        dst0[l] = r8 | (g8 << 8) | (b8 << 16) | 0xFF000000u;
                    }
                }
                if (!hit2 && ok1) {
                    const float t1e0 = s12 * d;
                    const float t1e1 = fmaf(fl, t1_e1_dx, t1_e1_row);
                    const float t1e2 = fmaf(fl, t1_e2_dx, t1_e2_row);
                    if (t1e0 >= d_eps && t1e1 >= t1_eps1 && t1e2 >= t1_eps2) {
                        hm1 |= 1u << l;
                        if (!load1) {
                            const float inv_a1 = 1.0f / abs_a1;
                            const uint8_t *p00 = stm + i00 * 7u + 4u;
                            float r00 = l0[p00[0]], g00 = l1[p00[1]], b00 = l2[p00[2]];
                            if (!load2) {
                                const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                                const uint8_t *p01 = stm + i01 * 7u + 4u;
                                r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                                r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                                r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                            }
                            r1_c0 = (r00 - r01) * inv_a1; r1_c1 = (r10 - r01) * inv_a1;
                            g1_c0 = (g00 - g01) * inv_a1; g1_c1 = (g10 - g01) * inv_a1;
                            b1_c0 = (b00 - b01) * inv_a1; b1_c1 = (b10 - b01) * inv_a1;
                            load1 = true;
                        }
                        float fr = fmaf(t1e1, r1_c1, fmaf(t1e0, r1_c0, r_base));
                        float fg = fmaf(t1e1, g1_c1, fmaf(t1e0, g1_c0, g_base));
                        float fb = fmaf(t1e1, b1_c1, fmaf(t1e0, b1_c0, b_base));
                        uint32_t r8 = (uint32_t)(uint8_t)(fr < 0.0f ? 0.0f : (fr > 255.0f ? 255.0f : fr));
                        uint32_t g8 = (uint32_t)(uint8_t)(fg < 0.0f ? 0.0f : (fg > 255.0f ? 255.0f : fg));
                        uint32_t b8 = (uint32_t)(uint8_t)(fb < 0.0f ? 0.0f : (fb > 255.0f ? 255.0f : fb));
                        dst0[l] = r8 | (g8 << 8) | (b8 << 16) | 0xFF000000u;
                    }
                }
            }
            if (hm2 | hm1) bp_occ_mark4(orow, w0, sh, qdx, hm2 | hm1);
            return;
        }

        for (int py = iy0; py <= iy1; py++, row_idx += (size_t)w, orow += occ_stride) {
            unsigned valid = (py == iy0) ? first_valid : bp_occ_unocc4(orow, w0, sh, qdx, row_mask);
            if (!valid) {
                if (py == iy1) break;
                d_row += d_dy;
                t2_e0_row += t2_e0_dy; t2_e2_row += t2_e2_dy;
                t1_e1_row += t1_e1_dy; t1_e2_row += t1_e2_dy;
                continue;
            }
            /* Rows with a single unoccluded lane stay scalar: the single-row path
             * above proves this is lane-for-lane identical to the 4-lane block. */
            if ((valid & (valid - 1u)) == 0u) {
                const int l = __builtin_ctz(valid);
                const float fl = (float)l;
                uint32_t *dst0 = out32 + row_idx;
                const float d = fmaf(fl, d_dx, d_row);
                bool hit2 = false;
                unsigned hm2 = 0u, hm1 = 0u;
                if (ok2) {
                    const float t2e0 = fmaf(fl, t2_e0_dx, t2_e0_row);
                    const float t2e2 = fmaf(fl, t2_e2_dx, t2_e2_row);
                    if (d >= d_eps && t2e0 >= t2_eps0 && t2e2 >= t2_eps2) {
                        hit2 = true;
                        hm2 = 1u << l;
                        if (!load2) {
                            const float inv_a2 = 1.0f / abs_a2;
                            const uint8_t *p11 = stm + (i01 + 1u) * 7u + 4u;
                            float r11 = l0[p11[0]], g11 = l1[p11[1]], b11 = l2[p11[2]];
                            if (!load1) {
                                const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                                const uint8_t *p01 = stm + i01 * 7u + 4u;
                                r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                                r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                                r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                            }
                            r2_c0 = (r10 - r01) * inv_a2; r2_c1 = (r11 - r01) * inv_a2;
                            g2_c0 = (g10 - g01) * inv_a2; g2_c1 = (g11 - g01) * inv_a2;
                            b2_c0 = (b10 - b01) * inv_a2; b2_c1 = (b11 - b01) * inv_a2;
                            load2 = true;
                        }
                        float fr = fmaf(d, r2_c1, fmaf(t2e0, r2_c0, r_base));
                        float fg = fmaf(d, g2_c1, fmaf(t2e0, g2_c0, g_base));
                        float fb = fmaf(d, b2_c1, fmaf(t2e0, b2_c0, b_base));
                        uint32_t r8 = (uint32_t)(uint8_t)(fr < 0.0f ? 0.0f : (fr > 255.0f ? 255.0f : fr));
                        uint32_t g8 = (uint32_t)(uint8_t)(fg < 0.0f ? 0.0f : (fg > 255.0f ? 255.0f : fg));
                        uint32_t b8 = (uint32_t)(uint8_t)(fb < 0.0f ? 0.0f : (fb > 255.0f ? 255.0f : fb));
                        dst0[l] = r8 | (g8 << 8) | (b8 << 16) | 0xFF000000u;
                    }
                }
                if (!hit2 && ok1) {
                    const float t1e0 = s12 * d;
                    const float t1e1 = fmaf(fl, t1_e1_dx, t1_e1_row);
                    const float t1e2 = fmaf(fl, t1_e2_dx, t1_e2_row);
                    if (t1e0 >= d_eps && t1e1 >= t1_eps1 && t1e2 >= t1_eps2) {
                        hm1 = 1u << l;
                        if (!load1) {
                            const float inv_a1 = 1.0f / abs_a1;
                            const uint8_t *p00 = stm + i00 * 7u + 4u;
                            float r00 = l0[p00[0]], g00 = l1[p00[1]], b00 = l2[p00[2]];
                            if (!load2) {
                                const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                                const uint8_t *p01 = stm + i01 * 7u + 4u;
                                r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                                r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                                r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                            }
                            r1_c0 = (r00 - r01) * inv_a1; r1_c1 = (r10 - r01) * inv_a1;
                            g1_c0 = (g00 - g01) * inv_a1; g1_c1 = (g10 - g01) * inv_a1;
                            b1_c0 = (b00 - b01) * inv_a1; b1_c1 = (b10 - b01) * inv_a1;
                            load1 = true;
                        }
                        float fr = fmaf(t1e1, r1_c1, fmaf(t1e0, r1_c0, r_base));
                        float fg = fmaf(t1e1, g1_c1, fmaf(t1e0, g1_c0, g_base));
                        float fb = fmaf(t1e1, b1_c1, fmaf(t1e0, b1_c0, b_base));
                        uint32_t r8 = (uint32_t)(uint8_t)(fr < 0.0f ? 0.0f : (fr > 255.0f ? 255.0f : fr));
                        uint32_t g8 = (uint32_t)(uint8_t)(fg < 0.0f ? 0.0f : (fg > 255.0f ? 255.0f : fg));
                        uint32_t b8 = (uint32_t)(uint8_t)(fb < 0.0f ? 0.0f : (fb > 255.0f ? 255.0f : fb));
                        dst0[l] = r8 | (g8 << 8) | (b8 << 16) | 0xFF000000u;
                    }
                }
                if (hm2 | hm1) bp_occ_mark4(orow, w0, sh, qdx, hm2 | hm1);
                if (py == iy1) break;
                d_row += d_dy;
                t2_e0_row += t2_e0_dy; t2_e2_row += t2_e2_dy;
                t1_e1_row += t1_e1_dy; t1_e2_row += t1_e2_dy;
                continue;
            }
            const uint32x4_t v_valid = vld1q_u32(s_m4[valid]);
            const float32x4_t vd = vfmaq_f32(vdupq_n_f32(d_row), v_ox, vdupq_n_f32(d_dx));
            uint32x4_t h2 = vdupq_n_u32(0u);
            float32x4_t vt2e0 = v_zero;
            unsigned m2 = 0u;
            if (ok2) {
                vt2e0 = vfmaq_f32(vdupq_n_f32(t2_e0_row), v_ox, vdupq_n_f32(t2_e0_dx));
                float32x4_t vt2e2 = vfmaq_f32(vdupq_n_f32(t2_e2_row), v_ox, vdupq_n_f32(t2_e2_dx));
                h2 = vandq_u32(v_valid, vandq_u32(vcgeq_f32(vd, vdupq_n_f32(d_eps)),
                                                  vandq_u32(vcgeq_f32(vt2e0, vdupq_n_f32(t2_eps0)),
                                                            vcgeq_f32(vt2e2, vdupq_n_f32(t2_eps2)))));
                m2 = vaddvq_u32(vandq_u32(h2, v_qb));
            }
            if (m2) {
                if (!load2) {
                    const float inv_a2 = 1.0f / abs_a2;
                    const uint8_t *p11 = stm + (i01 + 1u) * 7u + 4u;
                    float r11 = l0[p11[0]], g11 = l1[p11[1]], b11 = l2[p11[2]];
                    if (!load1) {
                        const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                        const uint8_t *p01 = stm + i01 * 7u + 4u;
                        r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                        r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                        r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                    }
                    r2_c0 = (r10 - r01) * inv_a2; r2_c1 = (r11 - r01) * inv_a2;
                    g2_c0 = (g10 - g01) * inv_a2; g2_c1 = (g11 - g01) * inv_a2;
                    b2_c0 = (b10 - b01) * inv_a2; b2_c1 = (b11 - b01) * inv_a2;
                    load2 = true;
                }
                float32x4_t fr = vfmaq_f32(vfmaq_f32(vdupq_n_f32(r_base), vt2e0, vdupq_n_f32(r2_c0)), vd, vdupq_n_f32(r2_c1));
                float32x4_t fg = vfmaq_f32(vfmaq_f32(vdupq_n_f32(g_base), vt2e0, vdupq_n_f32(g2_c0)), vd, vdupq_n_f32(g2_c1));
                float32x4_t fb = vfmaq_f32(vfmaq_f32(vdupq_n_f32(b_base), vt2e0, vdupq_n_f32(b2_c0)), vd, vdupq_n_f32(b2_c1));
                uint32x4_t ir = vcvtq_u32_f32(vminq_f32(vmaxq_f32(fr, v_zero), v_255));
                uint32x4_t ig = vcvtq_u32_f32(vminq_f32(vmaxq_f32(fg, v_zero), v_255));
                uint32x4_t ib = vcvtq_u32_f32(vminq_f32(vmaxq_f32(fb, v_zero), v_255));
                uint32x4_t vpix = vorrq_u32(vorrq_u32(ir, vshlq_n_u32(ig, 8)),
                                            vorrq_u32(vshlq_n_u32(ib, 16), v_alpha));
                uint32_t *dst0 = out32 + row_idx;
                if (safe4) {
                    vst1q_u32(dst0, vbslq_u32(h2, vpix, vld1q_u32(dst0)));
                } else {
                    uint32_t pix4[4];
                    vst1q_u32(pix4, vpix);
                    unsigned mm = m2;
                    while (mm) { int l = __builtin_ctz(mm); mm &= mm - 1u; dst0[l] = pix4[l]; }
                }
            }
            unsigned m1 = 0u;
            unsigned rem = valid & ~m2;
            if (ok1 && rem) {
                uint32x4_t v_rem = vld1q_u32(s_m4[rem]);
                float32x4_t vt1e0 = vmulq_f32(vdupq_n_f32(s12), vd);
                float32x4_t vt1e1 = vfmaq_f32(vdupq_n_f32(t1_e1_row), v_ox, vdupq_n_f32(t1_e1_dx));
                float32x4_t vt1e2 = vfmaq_f32(vdupq_n_f32(t1_e2_row), v_ox, vdupq_n_f32(t1_e2_dx));
                uint32x4_t h1 = vandq_u32(v_rem, vandq_u32(vcgeq_f32(vt1e0, vdupq_n_f32(d_eps)),
                                                           vandq_u32(vcgeq_f32(vt1e1, vdupq_n_f32(t1_eps1)),
                                                                     vcgeq_f32(vt1e2, vdupq_n_f32(t1_eps2)))));
                m1 = vaddvq_u32(vandq_u32(h1, v_qb));
                if (m1) {
                    if (!load1) {
                        const float inv_a1 = 1.0f / abs_a1;
                        const uint8_t *p00 = stm + i00 * 7u + 4u;
                        float r00 = l0[p00[0]], g00 = l1[p00[1]], b00 = l2[p00[2]];
                        if (!load2) {
                            const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                            const uint8_t *p01 = stm + i01 * 7u + 4u;
                            r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                            r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                            r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                        }
                        r1_c0 = (r00 - r01) * inv_a1; r1_c1 = (r10 - r01) * inv_a1;
                        g1_c0 = (g00 - g01) * inv_a1; g1_c1 = (g10 - g01) * inv_a1;
                        b1_c0 = (b00 - b01) * inv_a1; b1_c1 = (b10 - b01) * inv_a1;
                        load1 = true;
                    }
                    float32x4_t fr = vfmaq_f32(vfmaq_f32(vdupq_n_f32(r_base), vt1e0, vdupq_n_f32(r1_c0)), vt1e1, vdupq_n_f32(r1_c1));
                    float32x4_t fg = vfmaq_f32(vfmaq_f32(vdupq_n_f32(g_base), vt1e0, vdupq_n_f32(g1_c0)), vt1e1, vdupq_n_f32(g1_c1));
                    float32x4_t fb = vfmaq_f32(vfmaq_f32(vdupq_n_f32(b_base), vt1e0, vdupq_n_f32(b1_c0)), vt1e1, vdupq_n_f32(b1_c1));
                    uint32x4_t ir = vcvtq_u32_f32(vminq_f32(vmaxq_f32(fr, v_zero), v_255));
                    uint32x4_t ig = vcvtq_u32_f32(vminq_f32(vmaxq_f32(fg, v_zero), v_255));
                    uint32x4_t ib = vcvtq_u32_f32(vminq_f32(vmaxq_f32(fb, v_zero), v_255));
                    uint32x4_t vpix = vorrq_u32(vorrq_u32(ir, vshlq_n_u32(ig, 8)),
                                                vorrq_u32(vshlq_n_u32(ib, 16), v_alpha));
                    uint32_t *dst0 = out32 + row_idx;
                    if (safe4) {
                        vst1q_u32(dst0, vbslq_u32(h1, vpix, vld1q_u32(dst0)));
                    } else {
                        uint32_t pix4[4];
                        vst1q_u32(pix4, vpix);
                        unsigned mm = m1;
                        while (mm) { int l = __builtin_ctz(mm); mm &= mm - 1u; dst0[l] = pix4[l]; }
                    }
                }
            }
            if (m2 | m1) bp_occ_mark4(orow, w0, sh, qdx, m2 | m1);
            if (py == iy1) break;
            d_row += d_dy;
            t2_e0_row += t2_e0_dy; t2_e2_row += t2_e2_dy;
            t1_e1_row += t1_e1_dy; t1_e2_row += t1_e2_dy;
        }
        return;
    }
#else
    uint32_t *out32 = (uint32_t *)out8;
    size_t row_idx = (size_t)iy0 * (size_t)w + (size_t)ix0;
    uint64_t *orow = occ_base;
    for (int py = iy0; py <= iy1; py++, row_idx += (size_t)w, orow += occ_stride) {
        unsigned valid = (py == iy0) ? first_valid : bp_occ_unocc4(orow, w0, sh, qdx, row_mask);
        if (!valid) {
            if (py == iy1) break;
            d_row += d_dy;
            t2_e0_row += t2_e0_dy; t2_e2_row += t2_e2_dy;
            t1_e1_row += t1_e1_dy; t1_e2_row += t1_e2_dy;
            continue;
        }
        float d = d_row;
        float t2_e0 = t2_e0_row, t2_e2 = t2_e2_row;
        float t1_e1 = t1_e1_row, t1_e2 = t1_e2_row;
        unsigned hit_row = 0u;
        for (int l = 0; l < qdx; l++) {
            if (valid & (1u << l)) {
                if (ok2 && d >= d_eps && t2_e0 >= t2_eps0 && t2_e2 >= t2_eps2) {
                    if (!load2) {
                        const float inv_a2 = 1.0f / abs_a2;
                        const uint8_t *p11 = stm + (i01 + 1u) * 7u + 4u;
                        float r11 = l0[p11[0]], g11 = l1[p11[1]], b11 = l2[p11[2]];
                        if (!load1) {
                            const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                            const uint8_t *p01 = stm + i01 * 7u + 4u;
                            r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                            r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                            r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                        }
                        r2_c0 = (r10 - r01) * inv_a2; r2_c1 = (r11 - r01) * inv_a2;
                        g2_c0 = (g10 - g01) * inv_a2; g2_c1 = (g11 - g01) * inv_a2;
                        b2_c0 = (b10 - b01) * inv_a2; b2_c1 = (b11 - b01) * inv_a2;
                        load2 = true;
                    }
                    float fr = t2_e0 * r2_c0 + d * r2_c1 + r_base;
                    float fg = t2_e0 * g2_c0 + d * g2_c1 + g_base;
                    float fb = t2_e0 * b2_c0 + d * b2_c1 + b_base;
                    uint32_t r8 = (uint32_t)(uint8_t)(fr < 0.0f ? 0.0f : (fr > 255.0f ? 255.0f : fr));
                    uint32_t g8 = (uint32_t)(uint8_t)(fg < 0.0f ? 0.0f : (fg > 255.0f ? 255.0f : fg));
                    uint32_t b8 = (uint32_t)(uint8_t)(fb < 0.0f ? 0.0f : (fb > 255.0f ? 255.0f : fb));
                    out32[row_idx + (size_t)l] = r8 | (g8 << 8) | (b8 << 16) | 0xFF000000u;
                    hit_row |= (1u << l);
                } else {
                    float t1_e0 = s12 * d;
                    if (ok1 && t1_e0 >= d_eps && t1_e1 >= t1_eps1 && t1_e2 >= t1_eps2) {
                        if (!load1) {
                            const float inv_a1 = 1.0f / abs_a1;
                            const uint8_t *p00 = stm + i00 * 7u + 4u;
                            float r00 = l0[p00[0]], g00 = l1[p00[1]], b00 = l2[p00[2]];
                            if (!load2) {
                                const uint8_t *p10 = stm + (i00 + 1u) * 7u + 4u;
                                const uint8_t *p01 = stm + i01 * 7u + 4u;
                                r10 = l0[p10[0]]; g10 = l1[p10[1]]; b10 = l2[p10[2]];
                                r01 = l0[p01[0]]; g01 = l1[p01[1]]; b01 = l2[p01[2]];
                                r_base = r01 + 0.5f; g_base = g01 + 0.5f; b_base = b01 + 0.5f;
                            }
                            r1_c0 = (r00 - r01) * inv_a1; r1_c1 = (r10 - r01) * inv_a1;
                            g1_c0 = (g00 - g01) * inv_a1; g1_c1 = (g10 - g01) * inv_a1;
                            b1_c0 = (b00 - b01) * inv_a1; b1_c1 = (b10 - b01) * inv_a1;
                            load1 = true;
                        }
                        float fr = t1_e0 * r1_c0 + t1_e1 * r1_c1 + r_base;
                        float fg = t1_e0 * g1_c0 + t1_e1 * g1_c1 + g_base;
                        float fb = t1_e0 * b1_c0 + t1_e1 * b1_c1 + b_base;
                        uint32_t r8 = (uint32_t)(uint8_t)(fr < 0.0f ? 0.0f : (fr > 255.0f ? 255.0f : fr));
                        uint32_t g8 = (uint32_t)(uint8_t)(fg < 0.0f ? 0.0f : (fg > 255.0f ? 255.0f : fg));
                        uint32_t b8 = (uint32_t)(uint8_t)(fb < 0.0f ? 0.0f : (fb > 255.0f ? 255.0f : fb));
                        out32[row_idx + (size_t)l] = r8 | (g8 << 8) | (b8 << 16) | 0xFF000000u;
                        hit_row |= (1u << l);
                    }
                }
            }
            d += d_dx;
            t2_e0 += t2_e0_dx; t2_e2 += t2_e2_dx;
            t1_e1 += t1_e1_dx; t1_e2 += t1_e2_dx;
        }
        if (hit_row) bp_occ_mark4(orow, w0, sh, qdx, hit_row);
        if (py == iy1) break;
        d_row += d_dy;
        t2_e0_row += t2_e0_dy; t2_e2_row += t2_e2_dy;
        t1_e1_row += t1_e1_dy; t1_e2_row += t1_e2_dy;
    }
#endif
}

static inline void bp_rasterize_quad_lazy_u8_occ(const bp_sh5_ctx * restrict ctx,
                                                 size_t i00, size_t i01,
                                                 int w, int by0, int by1,
                                                 uint8_t * restrict out8,
                                                 uint64_t * restrict occ, int occ_stride,
                                                 float x00, float y00,
                                                 float x10, float y10,
                                                 float x01, float y01,
                                                 float x11, float y11) {
    float qxmin = bp_minf(bp_minf(x00, x10), bp_minf(x01, x11));
    float qxmax = bp_maxf(bp_maxf(x00, x10), bp_maxf(x01, x11));
    float qymin = bp_minf(bp_minf(y00, y10), bp_minf(y01, y11));
    float qymax = bp_maxf(bp_maxf(y00, y10), bp_maxf(y01, y11));
    if (qxmax < 0.4995f || qxmin > (float)w - 0.4995f) return;
    if (qymax < (float)by0 + 0.4995f || qymin > (float)by1 - 0.4995f) return;

    int ix0 = (qxmin <= 0.0f) ? 0 : (int)(qxmin + 0.4995f);
    int ix1 = (qxmax >= (float)w) ? (w - 1) : (int)(qxmax - 0.4995f);
    int iy0 = (qymin <= (float)by0) ? by0 : (int)(qymin + 0.4995f);
    int iy1 = (qymax >= (float)by1) ? (by1 - 1) : (int)(qymax - 0.4995f);
    if (ix0 > ix1 || iy0 > iy1) return;

    const int qdx = ix1 - ix0 + 1;
    if (qdx > 4) {
        bp_rasterize_quad_lazy_u8_wide_occ(ctx, i00, i01, w, by0, by1, out8, occ, occ_stride,
                                           x00, y00, x10, y10, x01, y01, x11, y11);
        return;
    }

    /* Fast L1 occlusion check across the quad's bounding box BEFORE calling rasterizer */
    const unsigned row_mask = (1u << qdx) - 1u;
    const int w0 = ix0 >> 6;
    const int sh = ix0 & 63;
    uint64_t *occ_base = occ + (size_t)(iy0 - by0) * (size_t)occ_stride;
    unsigned any_unocc = 0u;
    unsigned first_unocc = 0u;
    uint64_t *orow = occ_base;
    for (int py = iy0; py <= iy1; py++, orow += occ_stride) {
        unsigned u = bp_occ_unocc4(orow, w0, sh, qdx, row_mask);
        if (py == iy0) first_unocc = u;
        any_unocc |= u;
    }
    if (!any_unocc) return;

    bp_rasterize_quad_visible_u8_occ(ctx, i00, i01, w, by0, ix0, qdx, iy0, iy1, first_unocc,
                                     out8, occ_base, occ_stride,
                                     x00, y00, x10, y10, x01, y01, x11, y11);
}

static inline void bp_rasterize_quad_stored_u8_occ(const bp_sh5_ctx * restrict ctx,
                                                   size_t i00, size_t i01,
                                                   int w, int by0,
                                                   uint8_t * restrict out8,
                                                   uint64_t * restrict occ, int occ_stride,
                                                   int ix0, int qdx, int iy0, int iy1) {
    const unsigned row_mask = (1u << qdx) - 1u;
    const int w0 = ix0 >> 6;
    const int sh = ix0 & 63;
    uint64_t *occ_base = occ + (size_t)(iy0 - by0) * (size_t)occ_stride;
    unsigned any_unocc = 0u;
    unsigned first_unocc = 0u;
    uint64_t *orow = occ_base;
    for (int py = iy0; py <= iy1; py++, orow += occ_stride) {
        unsigned u = bp_occ_unocc4(orow, w0, sh, qdx, row_mask);
        if (py == iy0) first_unocc = u;
        any_unocc |= u;
    }
    if (!any_unocc) return;
    const float * restrict cdx = ctx->chunk_dx;
    const float * restrict cdy = ctx->chunk_dy;
    bp_rasterize_quad_visible_u8_occ(ctx, i00, i01, w, by0, ix0, qdx, iy0, iy1, first_unocc,
                                     out8, occ_base, occ_stride,
                                     cdx[i00], cdy[i00], cdx[i00 + 1], cdy[i00 + 1],
                                     cdx[i01], cdy[i01], cdx[i01 + 1], cdy[i01 + 1]);
}

static inline bool bp_sh5_occ_band_full(const uint64_t * restrict occ, int bh,
                                        int occ_stride, int w) {
    const int nwords = (w + 63) >> 6;
    const uint64_t lastmask = (w & 63) ? ((1ULL << (w & 63)) - 1ULL) : ~0ULL;
    for (int r = 0; r < bh; r++) {
        const uint64_t * restrict row = occ + (size_t)r * (size_t)occ_stride;
        for (int k = 0; k < nwords - 1; k++) {
            if (row[k] != ~0ULL) return false;
        }
        if ((row[nwords - 1] & lastmask) != lastmask) return false;
    }
    return true;
}

static BP_NOINLINE void bp_sh5_raster_bin_lazy_u8(const bp_sh5_pool * restrict pool,
                                                  const bp_sh5_ctx * restrict ctx,
                                                  int j) {
    const int w = ctx->surf->w;
    const int vpr = ctx->vpr;
    const int by0 = pool->job_y0[j];
    const int by1 = pool->job_y1[j];
    const int bh = by1 - by0;
    if (bh <= 0) return;

    uint8_t * restrict out8 = ctx->out_rgba8;
    uint32_t * restrict out32 = (uint32_t *)out8;
    const float * restrict chunk_dx = ctx->chunk_dx;
    const float * restrict chunk_dy = ctx->chunk_dy;
    const int nw = pool->n_workers;

    /* Per-band L1-resident occlusion bitmask (+1 sentinel word per row for branchless cross-word reads).
     * When pool->global_occ is provided (back-to-front cross-chunk pass), reuse the persistent mask! */
    const int occ_stride = pool->global_occ ? pool->occ_stride : (((w + 63) >> 6) + 1);
    const size_t occ_words = (size_t)bh * (size_t)occ_stride;
    uint64_t occ_stack[1024];
    uint64_t *occ_heap = NULL;
    uint64_t *occ = NULL;
    if (pool->global_occ) {
        occ = pool->global_occ + (size_t)by0 * (size_t)occ_stride;
        if (bp_sh5_occ_band_full(occ, bh, occ_stride, w)) return;
    } else if (occ_words <= 1024u) {
        occ = occ_stack;
        memset(occ_stack, 0, occ_words * sizeof(uint64_t));
    } else {
        occ_heap = (uint64_t *)calloc(occ_words, sizeof(uint64_t));
        if (!occ_heap) return;
        occ = occ_heap;
    }

    /* Once every pixel of the band is occluded (covered by a higher painter-order
     * item already processed), no remaining item can change the output. Check
     * fullness periodically with negligible amortized cost. */
    unsigned full_mask = 255u;
    while (full_mask < occ_words && full_mask < 65535u) full_mask = full_mask * 2u + 1u;
    unsigned chk_ctr = 0u;

    /* Iterate in exact reverse painter order: last worker -> first worker, last item -> first item */
    for (int src_t = nw - 1; src_t >= 0; src_t--) {
        const bp_sh5_bin *bin = &pool->bins[src_t][j];
        const uint64_t * restrict items = bin->items;
        const uint32_t n = bin->len;
        for (uint32_t idx = n; idx > 0u; idx--) {
            if (((++chk_ctr) & full_mask) == 0u &&
                bp_sh5_occ_band_full(occ, bh, occ_stride, w)) {
                goto band_done;
            }
            uint64_t p = items[idx - 1u];
            if (p & (1ULL << 63)) {
                int px = (int)((p >> 32) & 0xFFFFu);
                int py = (int)((p >> 48) & 0x7FFFu);
                size_t px_idx = (size_t)py * (size_t)w + (size_t)px;
                uint64_t bit = 1ULL << (px & 63);
                uint64_t *ow = &occ[(size_t)(py - by0) * (size_t)occ_stride + (size_t)(px >> 6)];
                if (!(*ow & bit)) {
                    *ow |= bit;
                    out32[px_idx] = ((uint32_t)p & 0x00FFFFFFu) | 0xFF000000u;
                }
            } else {
                if (p & BP_SH5_QFLAG) {
                    int r = (int)((p >> 12) & 0xFFu);
                    int qc = (int)(p & 0xFFFu);
                    int ix0 = (int)((p >> 20) & 0xFFFu);
                    int qdx = (int)((p >> 32) & 3u) + 1;
                    int iy0 = (int)((p >> 34) & 0x7Fu) + by0;
                    int iy1 = iy0 + (int)((p >> 41) & 0x7Fu);
                    const size_t i00 = (size_t)r * (size_t)vpr + (size_t)qc;
                    const size_t i01 = i00 + (size_t)vpr;
                    bp_rasterize_quad_stored_u8_occ(ctx, i00, i01, w, by0, out8, occ, occ_stride,
                                                    ix0, qdx, iy0, iy1);
                } else {
                    int r = (int)((uint32_t)p >> 20);
                    int qc = (int)((uint32_t)p & 0xFFFFFu);
                    const size_t i00 = (size_t)r * (size_t)vpr + (size_t)qc;
                    const size_t i01 = i00 + (size_t)vpr;
                    bp_rasterize_quad_lazy_u8_occ(ctx, i00, i01, w, by0, by1, out8, occ, occ_stride,
                                                  chunk_dx[i00], chunk_dy[i00],
                                                  chunk_dx[i00 + 1], chunk_dy[i00 + 1],
                                                  chunk_dx[i01], chunk_dy[i01],
                                                  chunk_dx[i01 + 1], chunk_dy[i01 + 1]);
                }
            }
        }
    }
band_done:
    free(occ_heap);
}

static void bp_sh5_run_worker_phase(bp_sh5_pool *pool, const bp_sh5_ctx *ctx, int tid) {
    if (pool->phase == 0) {
        int r0 = (ctx->nrows * tid) / pool->n_workers;
        int r1 = (ctx->nrows * (tid + 1)) / pool->n_workers;
        bp_sh5_unpack_rows_range(ctx, r0, r1);
        return;
    }
    if (pool->phase == 2) {
        bp_sh5_bin_rows_range(pool, ctx, tid);
        return;
    }

    if ((ctx->chunk_verts || ctx->lazy_rgb8) && ctx->direct_surf) {
        float *out_rgba = ctx->out_rgba8 ? NULL : ctx->surf->rgba;
        const int w = ctx->surf->w;
        const float fw = (float)w;
        const int vpr = ctx->vpr;
        for (;;) {
            pthread_mutex_lock(&pool->mu);
            int j = pool->next_job++;
            pthread_mutex_unlock(&pool->mu);
            if (j >= pool->n_jobs) break;
            if (pool->use_bins) {
                if (ctx->lazy_rgb8 && ctx->out_rgba8) {
                    bp_sh5_raster_bin_lazy_u8(pool, ctx, j);
                    continue;
                }
                int by0 = pool->job_y0[j];
                int by1 = pool->job_y1[j];
                float f_by0 = (float)by0;
                float f_by1 = (float)by1;
                if (ctx->lazy_rgb8) {
                    for (int src_t = 0; src_t < pool->n_workers; src_t++) {
                        const bp_sh5_bin *bin = &pool->bins[src_t][j];
                        const uint64_t *items = bin->items;
                        uint32_t n = bin->len;
                        for (uint32_t i = 0; i < n; i++) {
                            uint64_t p = items[i];
                            int r = (int)((uint32_t)p >> 20);
                            int qc = (int)((uint32_t)p & 0xFFFFFu);
                            const size_t i00 = (size_t)r * (size_t)vpr + (size_t)qc;
                            const size_t i01 = i00 + (size_t)vpr;
                            const float x00 = ctx->chunk_dx[i00],     x10 = ctx->chunk_dx[i00 + 1];
                            const float x01 = ctx->chunk_dx[i01],     x11 = ctx->chunk_dx[i01 + 1];
                            const float y00 = ctx->chunk_dy[i00],     y10 = ctx->chunk_dy[i00 + 1];
                            const float y01 = ctx->chunk_dy[i01],     y11 = ctx->chunk_dy[i01 + 1];
                            bp_rasterize_tri_band_lazy(ctx, x00, y00, i00, x10, y10, i00 + 1u, x01, y01, i01,
                                                       w, by0, by1, 0, out_rgba, NULL);
                            bp_rasterize_tri_band_lazy(ctx, x10, y10, i00 + 1u, x11, y11, i01 + 1u, x01, y01, i01,
                                                       w, by0, by1, 0, out_rgba, NULL);
                        }
                    }
                } else {
                    for (int src_t = 0; src_t < pool->n_workers; src_t++) {
                        const bp_sh5_bin *bin = &pool->bins[src_t][j];
                        const uint64_t *items = bin->items;
                        uint32_t n = bin->len;
                        for (uint32_t i = 0; i < n; i++) {
                            uint32_t p = (uint32_t)items[i];
                            int r = (int)(p >> 20);
                            int qc = (int)(p & 0xFFFFFu);
                            const bp_mesh_vert *vrow0 = ctx->chunk_verts + (size_t)r * (size_t)vpr;
                            const bp_mesh_vert *vrow1 = vrow0 + (size_t)vpr;
                            bp_quad_raster_band(&vrow0[qc], &vrow0[qc + 1], &vrow1[qc], &vrow1[qc + 1],
                                                w, by0, by1, f_by0, f_by1, fw, 0, out_rgba, ctx->out_rgba8);
                        }
                    }
                }
            } else {
                bp_sh5_raster_band_chunk_verts(ctx, pool->job_y0[j], pool->job_y1[j], 0, out_rgba, ctx->out_rgba8);
            }
        }
    } else if (ctx->chunk_verts || ctx->lazy_rgb8) {
        int by0 = pool->band_y0[tid];
        int by1 = pool->band_y1[tid];
        bp_sh5_raster_band_chunk_verts(ctx, by0, by1, by0, pool->band_rgba[tid], NULL);
    } else {
        int by0 = pool->band_y0[tid];
        int by1 = pool->band_y1[tid];
        int out_base = ctx->direct_surf ? 0 : by0;
        float *out_rgba = ctx->out_rgba8 ? NULL : (ctx->direct_surf ? ctx->surf->rgba : pool->band_rgba[tid]);
        bp_sh5_raster_band_chunk(ctx, by0, by1, out_base, out_rgba, ctx->out_rgba8, pool->row0[tid], pool->row1[tid]);
    }
}

static void *bp_sh5_pool_worker(void *arg) {
    bp_sh5_pool_slot *slot = (bp_sh5_pool_slot *)arg;
    bp_sh5_pool *pool = slot->pool;
    const int tid = slot->tid;
    int my_gen = 0;

    for (;;) {
        pthread_mutex_lock(&pool->mu);
        while (!pool->stop && pool->gen == my_gen) {
            pthread_cond_wait(&pool->cv_start, &pool->mu);
        }
        if (pool->stop) {
            pthread_mutex_unlock(&pool->mu);
            break;
        }
        my_gen = pool->gen;
        const bp_sh5_ctx *ctx = pool->ctx;
        pthread_mutex_unlock(&pool->mu);

        bp_sh5_run_worker_phase(pool, ctx, tid);

        pthread_mutex_lock(&pool->mu);
        pool->active--;
        if (pool->active == 0) pthread_cond_signal(&pool->cv_done);
        pthread_mutex_unlock(&pool->mu);
    }
    return NULL;
}

static bool bp_stream_is_pure_flate(bp_doc *doc, bp_arena *arena, const bp_val *dict) {
    if (!dict) return false;
    bp_val *dp = bp_dict_get_resolved(doc, arena, dict, "DecodeParms");
    if (!dp) dp = bp_dict_get_resolved(doc, arena, dict, "DP");
    if (dp && dp->type != BP_VAL_NULL) return false;
    bp_val *fv = bp_dict_get_resolved(doc, arena, dict, "Filter");
    if (!fv) return false;
    if (fv->type == BP_VAL_NAME) {
        return strcmp(fv->u.str.s, "FlateDecode") == 0 || strcmp(fv->u.str.s, "Fl") == 0;
    }
    if (fv->type == BP_VAL_ARRAY && fv->u.arr.len == 1) {
        bp_val *f0 = bp_resolve(doc, arena, fv->u.arr.items[0]);
        return f0 && f0->type == BP_VAL_NAME &&
               (strcmp(f0->u.str.s, "FlateDecode") == 0 || strcmp(f0->u.str.s, "Fl") == 0);
    }
    return false;
}

static void bp_sh5_process_chunk(bp_sh5_pool *pool, bp_sh5_ctx *ctx,
                                 const uint8_t *cur_buf, int cur_rows, int n_bg, int nt) {
    if (cur_rows < 2) return;
    ctx->stm_data = cur_buf;
    ctx->nrows = cur_rows;

    /* Phase 0: parallel unpack + row/block bounds */
    pthread_mutex_lock(&pool->mu);
    pool->phase = 0;
    pool->active = n_bg;
    pool->gen++;
    pthread_cond_broadcast(&pool->cv_start);
    pthread_mutex_unlock(&pool->mu);

    bp_sh5_run_worker_phase(pool, ctx, 0);
    for (int t = 1; t < nt; t++) {
        if (!pool->thread_ok[t]) bp_sh5_run_worker_phase(pool, ctx, t);
    }
    pthread_mutex_lock(&pool->mu);
    while (pool->active > 0) {
        pthread_cond_wait(&pool->cv_done, &pool->mu);
    }
    pthread_mutex_unlock(&pool->mu);

    float cy_min = FLT_MAX, cy_max = -FLT_MAX;
    for (int r = 0; r < cur_rows; r++) {
        if (ctx->row_ymin[r] < cy_min) cy_min = ctx->row_ymin[r];
        if (ctx->row_ymax[r] > cy_max) cy_max = ctx->row_ymax[r];
    }
    int cy0 = bp_fast_floorf((cy_min > -1.0f ? cy_min : -1.0f) - 0.5005f) + 1;
    int cy1 = bp_fast_floorf((cy_max < (float)ctx->surf->h + 1.0f ? cy_max : (float)ctx->surf->h + 1.0f) - 0.4995f) + 1;
    if (cy0 < 0) cy0 = 0;
    if (cy1 > ctx->surf->h) cy1 = ctx->surf->h;
    if (pool->global_occ) {
        if (cy0 < pool->occ_y0) cy0 = pool->occ_y0;
        if (cy1 > pool->occ_y1) cy1 = pool->occ_y1;
    }

    if (cy0 < cy1) {
        pool->use_bins = false;
        if (ctx->direct_surf) {
            int ch = cy1 - cy0;
            int nj = nt * 2;
            if (nj > BP_SH5_MAX_BINS) nj = BP_SH5_MAX_BINS;
            if (nj > ch / 2) nj = ch / 2;
            if (nj < 1) nj = 1;
            int band_h = (ch + nj - 1) / nj;
            int actual_nj = (ch + band_h - 1) / band_h;
            if (actual_nj > BP_SH5_MAX_BINS) actual_nj = BP_SH5_MAX_BINS;
            pool->n_jobs = actual_nj;
            pool->next_job = 0;
            for (int j = 0; j < actual_nj; j++) {
                int y0 = cy0 + j * band_h;
                int y1 = y0 + band_h;
                if (y1 > cy1) y1 = cy1;
                pool->job_y0[j] = y0;
                pool->job_y1[j] = y1;
            }
            if ((ctx->chunk_verts || ctx->lazy_rgb8) && actual_nj > 1 && ctx->nrows <= 1024 && ctx->vpr <= (1 << 20)) {
                pool->use_bins = true;
                pool->bin_cy0 = cy0;
                pool->bin_cy1 = cy1;
                pool->bin_band_h = band_h;

                pthread_mutex_lock(&pool->mu);
                pool->phase = 2;
                pool->active = n_bg;
                pool->gen++;
                pthread_cond_broadcast(&pool->cv_start);
                pthread_mutex_unlock(&pool->mu);

                bp_sh5_run_worker_phase(pool, ctx, 0);
                for (int t = 1; t < nt; t++) {
                    if (!pool->thread_ok[t]) bp_sh5_run_worker_phase(pool, ctx, t);
                }
                pthread_mutex_lock(&pool->mu);
                while (pool->active > 0) {
                    pthread_cond_wait(&pool->cv_done, &pool->mu);
                }
                pthread_mutex_unlock(&pool->mu);
            }
        }

        pthread_mutex_lock(&pool->mu);
        pool->phase = 1;
        pool->active = n_bg;
        pool->gen++;
        pthread_cond_broadcast(&pool->cv_start);
        pthread_mutex_unlock(&pool->mu);

        bp_sh5_run_worker_phase(pool, ctx, 0);
        for (int t = 1; t < nt; t++) {
            if (!pool->thread_ok[t]) bp_sh5_run_worker_phase(pool, ctx, t);
        }

        pthread_mutex_lock(&pool->mu);
        while (pool->active > 0) {
            pthread_cond_wait(&pool->cv_done, &pool->mu);
        }
        pthread_mutex_unlock(&pool->mu);
    }
}

typedef struct bp_sh5_pf_slot {
    const uint8_t *data;
    size_t len;
    bool active;
} bp_sh5_pf_slot;

typedef struct bp_sh5_pf_ctx {
    bp_sh5_pool *pool;
    bp_sh5_ctx *ctx;
    int n_bg;
    int nt;
    int n_slots;
    size_t row_bytes;
    size_t chunk_bytes;
    uint8_t *stage_buf;
    size_t stage_got;
    uint8_t *prev_row;
    bool has_prev;
    bool reverse_occ;
    bool rev_direct;
    pthread_rwlock_t rev_rwlock;
    uint8_t *full_buf;
    size_t full_len;
    size_t full_cap;
    bp_sh5_pf_slot slots[64];
} bp_sh5_pf_ctx;

static int bp_sh5_pf_on_chunk_rev(int tid, uint64_t global_off,
                                  const uint8_t *data, size_t len, void *vctx) {
    (void)tid;
    if (len == 0) return 0;
    bp_sh5_pf_ctx *pc = (bp_sh5_pf_ctx *)vctx;
    uint64_t end64 = global_off + (uint64_t)len;
    if (end64 > 256u * 1024u * 1024u) return -1;
    size_t end = (size_t)end64;
    pthread_rwlock_rdlock(&pc->rev_rwlock);
    if (end <= pc->full_cap) {
        memcpy(pc->full_buf + global_off, data, len);
        pthread_rwlock_unlock(&pc->rev_rwlock);
        return 0;
    }
    pthread_rwlock_unlock(&pc->rev_rwlock);
    pthread_rwlock_wrlock(&pc->rev_rwlock);
    if (end > pc->full_cap) {
        size_t ncap = pc->full_cap ? (pc->full_cap + (pc->full_cap >> 1)) : (16u * 1024u * 1024u);
        while (ncap < end) ncap += (ncap >> 1);
        if (ncap > 256u * 1024u * 1024u) ncap = 256u * 1024u * 1024u;
        uint8_t *nb = (uint8_t *)realloc(pc->full_buf, ncap);
        if (!nb) {
            pthread_rwlock_unlock(&pc->rev_rwlock);
            return -1;
        }
        pc->full_buf = nb;
        pc->full_cap = ncap;
    }
    memcpy(pc->full_buf + global_off, data, len);
    pthread_rwlock_unlock(&pc->rev_rwlock);
    return 0;
}

static int bp_sh5_pf_on_chunk(int tid, uint64_t global_off,
                              const uint8_t *data, size_t len, void *vctx) {
    (void)global_off;
    bp_sh5_pf_ctx *pc = (bp_sh5_pf_ctx *)vctx;
    if (tid < 0 || tid >= 64) return -1;
    pc->slots[tid].data = data;
    pc->slots[tid].len = len;
    pc->slots[tid].active = true;
    return 0;
}

static void bp_sh5_pf_flush_stage(bp_sh5_pf_ctx *pc) {
    size_t row_bytes = pc->row_bytes;
    int new_rows = (int)(pc->stage_got / row_bytes);
    if (new_rows <= 0) return;
    size_t used = (size_t)new_rows * row_bytes;
    size_t rem = pc->stage_got - used;

    uint8_t *cur_buf = pc->stage_buf;
    int cur_rows = 0;
    if (pc->has_prev) {
        memcpy(cur_buf, pc->prev_row, row_bytes);
        cur_rows = 1 + new_rows;
    } else {
        cur_buf += row_bytes;
        cur_rows = new_rows;
    }
    memcpy(pc->prev_row, cur_buf + (size_t)(cur_rows - 1) * row_bytes, row_bytes);
    pc->has_prev = true;

    bp_sh5_process_chunk(pc->pool, pc->ctx, cur_buf, cur_rows, pc->n_bg, pc->nt);

    if (rem > 0) {
        memmove(pc->stage_buf + row_bytes, pc->stage_buf + row_bytes + used, rem);
    }
    pc->stage_got = rem;
}

static int bp_sh5_pf_on_wave(uint64_t total_out_so_far, void *vctx) {
    (void)total_out_so_far;
    bp_sh5_pf_ctx *pc = (bp_sh5_pf_ctx *)vctx;
    if (pc->reverse_occ) {
        size_t wave_len = 0;
        for (int t = 0; t < pc->n_slots; t++) {
            if (pc->slots[t].active) wave_len += pc->slots[t].len;
        }
        if (pc->full_len + wave_len <= 256u * 1024u * 1024u) {
            if (pc->full_len + wave_len > pc->full_cap) {
                size_t ncap = pc->full_cap ? (pc->full_cap + (pc->full_cap >> 1)) : (16u * 1024u * 1024u);
                while (ncap < pc->full_len + wave_len) ncap += (ncap >> 1);
                if (ncap > 256u * 1024u * 1024u) ncap = 256u * 1024u * 1024u;
                uint8_t *nb = (uint8_t *)realloc(pc->full_buf, ncap);
                if (nb) { pc->full_buf = nb; pc->full_cap = ncap; }
                else { pc->reverse_occ = false; }
            }
            if (pc->reverse_occ) {
                for (int t = 0; t < pc->n_slots; t++) {
                    if (!pc->slots[t].active) continue;
                    pc->slots[t].active = false;
                    if (pc->slots[t].len > 0) {
                        memcpy(pc->full_buf + pc->full_len, pc->slots[t].data, pc->slots[t].len);
                        pc->full_len += pc->slots[t].len;
                    }
                }
                return 0;
            }
        } else {
            pc->reverse_occ = false;
        }
        /* Fallback if buffer cap exceeded: flush accumulated full_buf forward */
        if (pc->full_len > 0) {
            const uint8_t *src = pc->full_buf;
            size_t rem = pc->full_len;
            while (rem > 0) {
                size_t space = pc->chunk_bytes - pc->stage_got;
                size_t take = rem < space ? rem : space;
                memcpy(pc->stage_buf + pc->row_bytes + pc->stage_got, src, take);
                pc->stage_got += take;
                src += take;
                rem -= take;
                if (pc->stage_got == pc->chunk_bytes) bp_sh5_pf_flush_stage(pc);
            }
            free(pc->full_buf);
            pc->full_buf = NULL;
            pc->full_len = 0;
            pc->full_cap = 0;
        }
    }
    for (int t = 0; t < pc->n_slots; t++) {
        if (!pc->slots[t].active) continue;
        pc->slots[t].active = false;
        const uint8_t *src = pc->slots[t].data;
        size_t rem = pc->slots[t].len;
        while (rem > 0) {
            size_t space = pc->chunk_bytes - pc->stage_got;
            size_t take = rem < space ? rem : space;
            memcpy(pc->stage_buf + pc->row_bytes + pc->stage_got, src, take);
            pc->stage_got += take;
            src += take;
            rem -= take;
            if (pc->stage_got == pc->chunk_bytes) {
                bp_sh5_pf_flush_stage(pc);
            }
        }
    }
    if (pc->stage_got >= pc->row_bytes) {
        bp_sh5_pf_flush_stage(pc);
    }
    return 0;
}

static int bp_render_shading_type5_impl(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                                        bp_mat ctm, const uint8_t *clip_mask,
                                        float alpha, bp_blend_mode bm, bp_surface *surf,
                                        uint8_t *out_rgba8, int num_threads) {
    if (!doc || !arena || !sh_stm || !surf || (!surf->rgba && !surf->rgba8_direct && !out_rgba8) || surf->w <= 0 || surf->h <= 0) {
        return -1;
    }
    if (!out_rgba8 && !surf->rgba && surf->rgba8_direct &&
        !clip_mask && bm == BP_BM_NORMAL && alpha >= 1.0f - 1e-6f && !surf->premul) {
        out_rgba8 = surf->rgba8_direct;
    }

    bp_val *resolved = bp_resolve(doc, arena, (bp_val *)sh_stm);
    if (!resolved || resolved->type != BP_VAL_STREAM) return -1;
    bp_val *dict = resolved->u.stream.dict;
    if (!dict || dict->type != BP_VAL_DICT) return -1;

    int bpc = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "BitsPerCoordinate"), 0);
    int bpcomp = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "BitsPerComponent"), 0);
    int vpr = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "VerticesPerRow"), 0);
    if (vpr < 2) return -1;
    if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 12 && bpc != 16 && bpc != 24 && bpc != 32) {
        return -1;
    }
    if (bpcomp != 1 && bpcomp != 2 && bpcomp != 4 && bpcomp != 8 && bpcomp != 12 && bpcomp != 16) {
        return -1;
    }

    bp_cs_info cs;
    bp_cs_init(doc, arena, bp_dict_get_resolved(doc, arena, dict, "ColorSpace"), &cs);
    if (cs.n_comps <= 0 || cs.n_comps > BP_MAX_CS_COMPS) {
        bp_cs_destroy(&cs);
        return -1;
    }

    bp_sh_func_set fn;
    bool has_func = false;
    bp_val *fn_val = bp_dict_get_resolved(doc, arena, dict, "Function");
    if (fn_val) {
        if (!bp_sh_func_init(doc, arena, fn_val, &fn)) {
            bp_cs_destroy(&cs);
            return -1;
        }
        has_func = true;
    }

    int n_stream_comps = has_func ? 1 : cs.n_comps;
    if (n_stream_comps <= 0 || n_stream_comps > 8) {
        if (has_func) bp_sh_func_destroy(&fn);
        bp_cs_destroy(&cs);
        return -1;
    }

    double decode[20];
    for (int i = 0; i < 10; i++) {
        decode[2 * i] = 0.0;
        decode[2 * i + 1] = 1.0;
    }
    int dec_len = 0;
    bp_val *dec_val = bp_dict_get_resolved(doc, arena, dict, "Decode");
    if (dec_val) {
        bp_read_num_array(doc, arena, dec_val, decode, 4 + 2 * n_stream_comps, &dec_len);
    }

    size_t bits_per_vert = (size_t)(2 * bpc + n_stream_comps * bpcomp);
    size_t bytes_per_vert = (bits_per_vert + 7u) / 8u;
    if (bytes_per_vert == 0) {
        if (has_func) bp_sh_func_destroy(&fn);
        bp_cs_destroy(&cs);
        return -1;
    }

    double max_coord = (bpc == 32) ? 4294967295.0 : (double)((1ULL << bpc) - 1ULL);
    double max_comp = (double)((1ULL << bpcomp) - 1ULL);

    bp_sh5_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.bpc = bpc;
    ctx.bpcomp = bpcomp;
    ctx.vpr = vpr;
    ctx.n_stream_comps = n_stream_comps;
    ctx.bytes_per_vert = bytes_per_vert;
    ctx.ctm = ctm;
    ctx.xmin = decode[0];
    ctx.xmax = decode[1];
    ctx.ymin = decode[2];
    ctx.ymax = decode[3];
    ctx.x_scale = (ctx.xmax - ctx.xmin) / max_coord;
    ctx.y_scale = (ctx.ymax - ctx.ymin) / max_coord;
    ctx.m_ax = ctm.a * ctx.x_scale;
    ctx.m_cx = ctm.c * ctx.y_scale;
    ctx.m_ex = ctm.a * ctx.xmin + ctm.c * ctx.ymin + ctm.e;
    ctx.m_by = ctm.b * ctx.x_scale;
    ctx.m_dy = ctm.d * ctx.y_scale;
    ctx.m_fy = ctm.b * ctx.xmin + ctm.d * ctx.ymin + ctm.f;
    for (int k = 0; k < n_stream_comps; k++) {
        ctx.cmin[k] = decode[4 + 2 * k];
        ctx.c_scale[k] = (decode[4 + 2 * k + 1] - ctx.cmin[k]) / max_comp;
    }
    ctx.fast_rgb8 = (bpc == 16 && bpcomp == 8 && n_stream_comps == 3 && !has_func && cs.kind == BP_CS_RGB);
    if (ctx.fast_rgb8) {
        for (int i = 0; i < 256; i++) {
            ctx.lut0[i] = bp_clampf((float)(ctx.cmin[0] + (double)i * ctx.c_scale[0]), 0.0f, 1.0f);
            ctx.lut1[i] = bp_clampf((float)(ctx.cmin[1] + (double)i * ctx.c_scale[1]), 0.0f, 1.0f);
            ctx.lut2[i] = bp_clampf((float)(ctx.cmin[2] + (double)i * ctx.c_scale[2]), 0.0f, 1.0f);
            ctx.lut0_255[i] = ctx.lut0[i] * 255.0f;
            ctx.lut1_255[i] = ctx.lut1[i] * 255.0f;
            ctx.lut2_255[i] = ctx.lut2[i] * 255.0f;
        }
    }
    ctx.out_rgba8 = out_rgba8;
    ctx.direct_surf = (out_rgba8 != NULL) ||
                      (bm == BP_BM_NORMAL && !clip_mask && alpha >= 1.0f - 1e-6f && !surf->premul);
    ctx.has_func = has_func;
    ctx.fn = has_func ? &fn : NULL;
    ctx.cs = &cs;
    ctx.clip_mask = clip_mask;
    ctx.alpha = alpha;
    ctx.bm = bm;
    ctx.surf = surf;

    const size_t row_bytes = (size_t)vpr * bytes_per_vert;
    const bool use_streaming = !doc->encrypted && (resolved->u.stream.data_len > 262144u) &&
                               bp_stream_is_pure_flate(doc, arena, dict);

    if (use_streaming) {
        bool tight_mem = (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 128u * 1024u * 1024u);
        ctx.lazy_rgb8 = ctx.fast_rgb8;
        size_t max_chunk_bytes = tight_mem ? (1u * 1024u * 1024u) : (4u * 1024u * 1024u);
        size_t max_verts_bytes = tight_mem ? (2u * 1024u * 1024u) : (12u * 1024u * 1024u);
        int chunk_rows = tight_mem ? 32 : 192;
        if (row_bytes > 0 && (size_t)chunk_rows * row_bytes > max_chunk_bytes) {
            chunk_rows = (int)(max_chunk_bytes / row_bytes);
            if (chunk_rows < 8) chunk_rows = 8;
        }
        size_t vert_stride = ctx.lazy_rgb8 ? (2u * sizeof(float)) : (sizeof(bp_mesh_vert) + 2u * sizeof(float));
        if ((size_t)chunk_rows * (size_t)vpr * vert_stride > max_verts_bytes) {
            int max_r = (int)(max_verts_bytes / ((size_t)vpr * vert_stride));
            if (max_r < chunk_rows) chunk_rows = max_r;
            if (chunk_rows < 8) chunk_rows = 8;
        }
        int n_blks = (vpr - 1 + BP_SH5_BLK_W - 1) / BP_SH5_BLK_W;
        if (n_blks < 1) n_blks = 1;
        size_t chunk_bytes = (size_t)chunk_rows * row_bytes;
        size_t buf_bytes = (size_t)(chunk_rows + 1) * row_bytes;
        int ring_slots = (num_threads <= 1 || tight_mem) ? 1 : BP_SH5_RING_SLOTS;

        uint8_t *stage_buf = (uint8_t *)malloc(buf_bytes);
        uint8_t *ring_mem = NULL;
        uint8_t *prev_row = (uint8_t *)malloc(row_bytes);
        float *row_ymin = (float *)malloc((size_t)(chunk_rows + 1) * sizeof(float));
        float *row_ymax = (float *)malloc((size_t)(chunk_rows + 1) * sizeof(float));
        bp_mesh_vert *chunk_verts = ctx.lazy_rgb8 ? NULL
            : (bp_mesh_vert *)malloc((size_t)(chunk_rows + 1) * (size_t)vpr * sizeof(bp_mesh_vert));
        float *chunk_dx = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)vpr * sizeof(float));
        float *chunk_dy = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)vpr * sizeof(float));
        float *blk_ymin = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)n_blks * sizeof(float));
        float *blk_ymax = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)n_blks * sizeof(float));
        float *blk_xmin = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)n_blks * sizeof(float));
        float *blk_xmax = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)n_blks * sizeof(float));
        bp_flate_stream *fs = NULL;

        if (stage_buf && prev_row && row_ymin && row_ymax && (ctx.lazy_rgb8 || chunk_verts) &&
            chunk_dx && chunk_dy && blk_ymin && blk_ymax && blk_xmin && blk_xmax) {
            ctx.row_ymin = row_ymin;
            ctx.row_ymax = row_ymax;
            ctx.chunk_verts = chunk_verts;
            ctx.chunk_dx = chunk_dx;
            ctx.chunk_dy = chunk_dy;
            ctx.blk_ymin = blk_ymin;
            ctx.blk_ymax = blk_ymax;
            ctx.blk_xmin = blk_xmin;
            ctx.blk_xmax = blk_xmax;
            ctx.n_blks = n_blks;

            int nt = num_threads > 0 ? num_threads : 1;
            if (nt > surf->h) nt = surf->h;
            if (nt > 64) nt = 64;

            bp_sh5_pool pool;
            memset(&pool, 0, sizeof(pool));
            pthread_mutex_init(&pool.mu, NULL);
            pthread_cond_init(&pool.cv_start, NULL);
            pthread_cond_init(&pool.cv_done, NULL);
            pool.n_workers = nt;
            pool.ctx = &ctx;

            bp_sh5_pool_slot slots[64];
            bool pool_ok = true;
            for (int t = 0; t < nt; t++) {
                pool.band_y0[t] = (surf->h * t) / nt;
                pool.band_y1[t] = (surf->h * (t + 1)) / nt;
                if (!ctx.direct_surf) {
                    size_t bh = (size_t)(pool.band_y1[t] - pool.band_y0[t]);
                    pool.band_rgba[t] = (float *)calloc(bh * (size_t)surf->w * 4u, sizeof(float));
                    if (!pool.band_rgba[t]) pool_ok = false;
                }
                slots[t].pool = &pool;
                slots[t].tid = t;
            }

            if (pool_ok) {
                for (int t = 1; t < nt; t++) {
                    if (bp_pthread_create_small(&pool.threads[t], bp_sh5_pool_worker, &slots[t]) == 0) {
                        pool.thread_ok[t] = true;
                    }
                }

                int n_bg_total = 0;
                for (int t = 1; t < nt; t++) {
                    if (pool.thread_ok[t]) n_bg_total++;
                }

                bool done_pf = false;
                if (!tight_mem && nt >= 4 && resolved->u.stream.data_len >= 4u * 1024u * 1024u) {
                    int pf_nt = nt > 16 ? 16 : nt;
                    bp_sh5_pf_ctx pc;
                    memset(&pc, 0, sizeof(pc));
                    pc.pool = &pool;
                    pc.ctx = &ctx;
                    pc.n_bg = n_bg_total;
                    pc.nt = nt;
                    pc.n_slots = 64;
                    pc.row_bytes = row_bytes;
                    pc.chunk_bytes = chunk_bytes;
                    pc.stage_buf = stage_buf; /* 1-slot stage buffer of size (chunk_rows + 1) * row_bytes */
                    pc.prev_row = prev_row;
                    pc.reverse_occ = (ctx.lazy_rgb8 && ctx.out_rgba8 != NULL && !clip_mask &&
                                      (doc->mem_budget_bytes == 0 || doc->mem_budget_bytes >= 512u * 1024u * 1024u) &&
                                      resolved->u.stream.data_len <= 192u * 1024u * 1024u);
                    if (pc.reverse_occ) {
                        size_t est = resolved->u.stream.data_len + (resolved->u.stream.data_len >> 2);
                        if (est < 16u * 1024u * 1024u) est = 16u * 1024u * 1024u;
                        if (est > 256u * 1024u * 1024u) est = 256u * 1024u * 1024u;
                        pc.full_buf = (uint8_t *)malloc(est);
                        if (pc.full_buf) pc.full_cap = est;
                        else pc.reverse_occ = false;
                    }

                    bp_par_flate_opts pfo;
                    memset(&pfo, 0, sizeof(pfo));
                    if (doc->owns_mmap && doc->fd >= 0) {
                        pfo.use_pread = true;
                        pfo.fd = doc->fd;
                        pfo.file_off = resolved->u.stream.data_off;
                    } else {
                        pfo.src = doc->data + resolved->u.stream.data_off;
                    }
                    pfo.src_len = resolved->u.stream.data_len;
                    pfo.num_threads = pf_nt;
                    pfo.work_steal = true;
                    if (pc.reverse_occ) {
                        pthread_rwlock_init(&pc.rev_rwlock, NULL);
                        pc.rev_direct = true;
                        pfo.pass_chunk_idx = false;
                        pfo.chunk_comp_bytes = 256u * 1024u;
                        pfo.on_chunk = bp_sh5_pf_on_chunk_rev;
                        pfo.on_wave = NULL;
                    } else {
                        pfo.pass_chunk_idx = true;
                        pfo.chunk_comp_bytes = 256u * 1024u;
                        pfo.on_chunk = bp_sh5_pf_on_chunk;
                        pfo.on_wave = bp_sh5_pf_on_wave;
                    }
                    pfo.ctx = &pc;

                    uint64_t pf_tot = 0;
                    int pf_rc = bp_par_flate_run(&pfo, &pf_tot);
                    if (pc.rev_direct) {
                        pthread_rwlock_destroy(&pc.rev_rwlock);
                        if (pf_rc == 0) pc.full_len = (size_t)pf_tot;
                    }
                    if (pf_rc == 0) {
                        if (pc.reverse_occ && pc.full_buf) {
                            size_t total_rows = pc.full_len / row_bytes;
                            if (total_rows >= 2) {
                                int occ_stride = ((surf->w + 63) >> 6) + 1;
                                uint64_t *gocc = (uint64_t *)calloc((size_t)surf->h * (size_t)occ_stride, sizeof(uint64_t));
                                if (gocc) {
                                    pool.global_occ = gocc;
                                    pool.occ_stride = occ_stride;
                                    pool.occ_y0 = 0;
                                    pool.occ_y1 = surf->h;
                                    size_t r_end = total_rows;
                                    while (r_end >= 2 && pool.occ_y0 < pool.occ_y1) {
                                        size_t span = (size_t)chunk_rows;
                                        if (span < 2) span = 2;
                                        size_t r_start = (r_end > span) ? (r_end - span) : 0;
                                        bp_sh5_process_chunk(&pool, &ctx,
                                                             pc.full_buf + r_start * row_bytes,
                                                             (int)(r_end - r_start),
                                                             n_bg_total, nt);
                                        /* Shrink active unoccluded row range [occ_y0, occ_y1) */
                                        while (pool.occ_y0 < pool.occ_y1 &&
                                               bp_sh5_occ_band_full(gocc + (size_t)pool.occ_y0 * (size_t)occ_stride,
                                                                    1, occ_stride, surf->w)) {
                                            pool.occ_y0++;
                                        }
                                        while (pool.occ_y1 > pool.occ_y0 &&
                                               bp_sh5_occ_band_full(gocc + (size_t)(pool.occ_y1 - 1) * (size_t)occ_stride,
                                                                    1, occ_stride, surf->w)) {
                                            pool.occ_y1--;
                                        }
                                        if (r_start == 0) break;
                                        r_end = r_start + 1; /* share boundary row with previous chunk */
                                    }
                                    pool.global_occ = NULL;
                                    free(gocc);
                                } else {
                                    /* Fallback forward if gocc alloc failed */
                                    for (size_t r0 = 0; r0 + 1 < total_rows; ) {
                                        size_t r1 = r0 + (size_t)chunk_rows;
                                        if (r1 > total_rows) r1 = total_rows;
                                        bp_sh5_process_chunk(&pool, &ctx,
                                                             pc.full_buf + r0 * row_bytes,
                                                             (int)(r1 - r0), n_bg_total, nt);
                                        if (r1 == total_rows) break;
                                        r0 = r1 - 1;
                                    }
                                }
                            }
                            free(pc.full_buf);
                            pc.full_buf = NULL;
                            done_pf = true;
                        } else {
                            if (pc.stage_got >= row_bytes) bp_sh5_pf_flush_stage(&pc);
                            done_pf = true;
                        }
                    } else {
                        free(pc.full_buf);
                        pc.full_buf = NULL;
                    }
                }

                if (!done_pf) {
                    fs = bp_flate_stream_open(doc, resolved->u.stream.data_off, resolved->u.stream.data_len);
                    ring_mem = (ring_slots > 1) ? (uint8_t *)malloc((size_t)ring_slots * buf_bytes) : NULL;
                    if (!fs) {
                        pool_ok = false;
                    }
                    bp_sh5_ring rg;
                    memset(&rg, 0, sizeof(rg));
                    pthread_mutex_init(&rg.mu, NULL);
                    pthread_cond_init(&rg.cv_data, NULL);
                    pthread_cond_init(&rg.cv_space, NULL);
                    rg.fs = fs;
                    rg.row_bytes = row_bytes;
                    rg.chunk_bytes = chunk_bytes;
                    if (ring_mem) {
                        for (int s = 0; s < ring_slots; s++) {
                            rg.slots[s] = ring_mem + (size_t)s * buf_bytes;
                        }
                    } else {
                        rg.slots[0] = stage_buf;
                        ring_slots = 1;
                    }

                    pthread_t prod_th;
                    bool prod_ok = false;
                    if (fs && ring_slots >= 2) {
                        prod_ok = (bp_pthread_create_small(&prod_th, bp_sh5_ring_prod, &rg) == 0);
                    }

                    bool has_prev = false;
                    bool sync_eof = !fs;
                    for (;;) {
                        int slot = 0;
                        size_t got = 0;
                        if (prod_ok) {
                            pthread_mutex_lock(&rg.mu);
                            while (rg.count == 0 && !rg.prod_done) {
                                pthread_cond_wait(&rg.cv_data, &rg.mu);
                            }
                            if (rg.count == 0 && rg.prod_done) {
                                pthread_mutex_unlock(&rg.mu);
                                break;
                            }
                            slot = rg.head;
                            got = rg.got[slot];
                            pthread_mutex_unlock(&rg.mu);
                        } else {
                            if (sync_eof) break;
                            uint8_t *dst = rg.slots[0] + row_bytes;
                            while (got < chunk_bytes && !sync_eof) {
                                bool eof = false;
                                int64_t r = bp_flate_stream_read(fs, dst + got, chunk_bytes - got, &eof);
                                if (r > 0) got += (size_t)r;
                                if (eof || r <= 0) { sync_eof = true; break; }
                            }
                            if (got < row_bytes) break;
                        }

                        int new_rows = (int)(got / row_bytes);
                        uint8_t *cur_buf = rg.slots[slot];
                        int cur_rows = 0;
                        if (has_prev) {
                            memcpy(cur_buf, prev_row, row_bytes);
                            cur_rows = 1 + new_rows;
                        } else {
                            cur_buf += row_bytes;
                            cur_rows = new_rows;
                        }

                        if (cur_rows >= 1) {
                            memcpy(prev_row, cur_buf + (size_t)(cur_rows - 1) * row_bytes, row_bytes);
                            has_prev = true;
                        }

                        bp_sh5_process_chunk(&pool, &ctx, cur_buf, cur_rows, n_bg_total, nt);

                        if (prod_ok) {
                            pthread_mutex_lock(&rg.mu);
                            rg.head = (slot + 1) % BP_SH5_RING_SLOTS;
                            rg.count--;
                            pthread_cond_signal(&rg.cv_space);
                            pthread_mutex_unlock(&rg.mu);
                        }
                    }

                    pthread_mutex_lock(&rg.mu);
                    rg.stop = true;
                    pthread_cond_signal(&rg.cv_space);
                    pthread_mutex_unlock(&rg.mu);
                    if (prod_ok) pthread_join(prod_th, NULL);
                    pthread_cond_destroy(&rg.cv_space);
                    pthread_cond_destroy(&rg.cv_data);
                    pthread_mutex_destroy(&rg.mu);
                }

                if (!ctx.direct_surf) {
                    for (int t = 0; t < nt; t++) {
                        bp_sh5_composite_band(&ctx, pool.band_y0[t], pool.band_y1[t], pool.band_rgba[t]);
                    }
                }
            }

            pthread_mutex_lock(&pool.mu);
            pool.stop = true;
            pthread_cond_broadcast(&pool.cv_start);
            pthread_mutex_unlock(&pool.mu);
            for (int t = 1; t < nt; t++) {
                if (pool.thread_ok[t]) pthread_join(pool.threads[t], NULL);
            }
            for (int t = 0; t < nt; t++) {
                free(pool.row0[t]);
                free(pool.row1[t]);
                free(pool.band_rgba[t]);
                for (int jb = 0; jb < BP_SH5_MAX_BINS; jb++) {
                    free(pool.bins[t][jb].items);
                }
            }
            pthread_cond_destroy(&pool.cv_done);
            pthread_cond_destroy(&pool.cv_start);
            pthread_mutex_destroy(&pool.mu);

            if (fs) bp_flate_stream_close(fs);
            free(blk_xmin);
            free(blk_xmax);
            free(blk_ymin);
            free(blk_ymax);
            free(chunk_dx);
            free(chunk_dy);
            free(chunk_verts);
            free(row_ymin);
            free(row_ymax);
            free(prev_row);
            free(ring_mem);
            free(stage_buf);
            if (has_func) bp_sh_func_destroy(&fn);
            bp_cs_destroy(&cs);
            return 0;
        }

        if (fs) bp_flate_stream_close(fs);
        free(blk_xmin);
        free(blk_xmax);
        free(blk_ymin);
        free(blk_ymax);
        free(chunk_dx);
        free(chunk_dy);
        free(chunk_verts);
        free(row_ymin);
        free(row_ymax);
        free(prev_row);
        free(ring_mem);
        free(stage_buf);
        ctx.row_ymin = NULL;
        ctx.row_ymax = NULL;
        ctx.chunk_verts = NULL;
        ctx.chunk_dx = NULL;
        ctx.chunk_dy = NULL;
        ctx.blk_ymin = NULL;
        ctx.blk_ymax = NULL;
        ctx.blk_xmin = NULL;
        ctx.blk_xmax = NULL;
    }

    size_t stm_len = 0;
    uint8_t *stm_data = bp_decode_stream(doc, arena, resolved, &stm_len);
    if (!stm_data) {
        if (has_func) bp_sh_func_destroy(&fn);
        bp_cs_destroy(&cs);
        return -1;
    }

    size_t total_verts = stm_len / bytes_per_vert;
    int nrows = (int)(total_verts / (size_t)vpr);
    if (nrows < 2) {
        free(stm_data);
        if (has_func) bp_sh_func_destroy(&fn);
        bp_cs_destroy(&cs);
        return 0;
    }

    float *row_ymin = (float *)malloc((size_t)nrows * sizeof(float));
    float *row_ymax = (float *)malloc((size_t)nrows * sizeof(float));
    if (!row_ymin || !row_ymax) {
        free(row_ymin);
        free(row_ymax);
        free(stm_data);
        if (has_func) bp_sh_func_destroy(&fn);
        bp_cs_destroy(&cs);
        return -1;
    }

    ctx.stm_data = stm_data;
    ctx.stm_len = stm_len;
    ctx.nrows = nrows;
    ctx.row_ymin = row_ymin;
    ctx.row_ymax = row_ymax;

    int nt = num_threads > 0 ? num_threads : 1;
    if ((size_t)surf->w * (size_t)surf->h < 16384u && total_verts < 1024u) nt = 1;
    if (nt > 64) nt = 64;

    /* Precompute row_ymin / row_ymax once across threads so raster bands skip non-overlapping rows */
    int bnt = nt;
    if (bnt > nrows) bnt = nrows;
    if (total_verts < 4096u) bnt = 1;
    if (bnt <= 1) {
        bp_sh5_bounds_job bj = {&ctx, 0, nrows};
        bp_sh5_bounds_worker(&bj);
    } else {
        bp_sh5_bounds_job bjobs[64];
        pthread_t bthreads[64];
        bool bthread_ok[64];
        memset(bthread_ok, 0, sizeof(bthread_ok));
        for (int t = 0; t < bnt; t++) {
            bjobs[t].ctx = &ctx;
            bjobs[t].r0 = (nrows * t) / bnt;
            bjobs[t].r1 = (nrows * (t + 1)) / bnt;
        }
        for (int t = 1; t < bnt; t++) {
            if (pthread_create(&bthreads[t], NULL, bp_sh5_bounds_worker, &bjobs[t]) == 0) {
                bthread_ok[t] = true;
            } else {
                bp_sh5_bounds_worker(&bjobs[t]);
            }
        }
        bp_sh5_bounds_worker(&bjobs[0]);
        for (int t = 1; t < bnt; t++) {
            if (bthread_ok[t]) pthread_join(bthreads[t], NULL);
        }
    }

    if (nt > surf->h) nt = surf->h;
    if (nt <= 1) {
        bp_sh5_job job = {&ctx, 0, 0, surf->h};
        bp_sh5_worker(&job);
    } else {
        bp_sh5_job jobs[64];
        pthread_t threads[64];
        bool thread_ok[64];
        memset(thread_ok, 0, sizeof(thread_ok));
        for (int t = 0; t < nt; t++) {
            jobs[t].ctx = &ctx;
            jobs[t].tid = t;
            jobs[t].band_y0 = (surf->h * t) / nt;
            jobs[t].band_y1 = (surf->h * (t + 1)) / nt;
        }
        for (int t = 1; t < nt; t++) {
            if (pthread_create(&threads[t], NULL, bp_sh5_worker, &jobs[t]) == 0) {
                thread_ok[t] = true;
            } else {
                bp_sh5_worker(&jobs[t]);
            }
        }
        bp_sh5_worker(&jobs[0]);
        for (int t = 1; t < nt; t++) {
            if (thread_ok[t]) pthread_join(threads[t], NULL);
        }
    }

    free(row_ymin);
    free(row_ymax);
    free(stm_data);
    if (has_func) bp_sh_func_destroy(&fn);
    bp_cs_destroy(&cs);
    return 0;
}

int bp_render_shading_type5(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                            bp_mat ctm, const uint8_t *clip_mask,
                            float alpha, bp_blend_mode bm, bp_surface *surf, int num_threads) {
    return bp_render_shading_type5_impl(doc, arena, sh_stm, ctm, clip_mask, alpha, bm, surf, NULL, num_threads);
}

int bp_render_shading_type5_rgba8(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                                  bp_mat ctm, int w, int h, uint8_t *out_rgba8, int num_threads) {
    bp_surface dummy = {w, h, NULL, false, NULL, NULL, 0, true, NULL, 1, 0u, 0, false, false};
    return bp_render_shading_type5_impl(doc, arena, sh_stm, ctm, NULL, 1.0f, BP_BM_NORMAL, &dummy, out_rgba8, num_threads);
}

/* ==================== 2b. Shading Types 4, 6, 7 (Mesh Shadings) ==================== */

#define BP_MESH_MAX_COMPS BP_MAX_CS_COMPS
#define BP_MESH_LUT_N 1024
#define BP_MESH_GRID_MAX 48

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    uint64_t buf;
    int nbits;
} bp_mbits;

static inline bool bp_mb_get(bp_mbits *br, int n, uint32_t *out) {
    if (n <= 0 || n > 32) return false;
    while (br->nbits < n) {
        if (br->p >= br->end) return false;
        br->buf = (br->buf << 8) | (uint64_t)(*br->p++);
        br->nbits += 8;
    }
    br->nbits -= n;
    uint64_t mask = (n == 32) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
    *out = (uint32_t)((br->buf >> br->nbits) & mask);
    if (br->nbits > 0) br->buf &= (1ULL << br->nbits) - 1ULL;
    else br->buf = 0;
    return true;
}

static inline bool bp_mb_has(const bp_mbits *br) {
    return br->nbits > 0 || br->p < br->end;
}

/* Type 4 vertex records occupy a whole number of bytes; padding is discarded. */
static inline void bp_mb_align(bp_mbits *br) {
    br->nbits &= ~7;
    if (br->nbits > 0) br->buf &= (1ULL << br->nbits) - 1ULL;
    else br->buf = 0;
}

typedef struct {
    double dx, dy;                    /* device-space position */
    double comp[BP_MESH_MAX_COMPS];   /* decoded colour, or parametric t */
} bp_mesh_vtx;

typedef struct {
    int bpc, bpcomp, bpflag, ncomp;
    bool align_vertex;
    double decode[20];
    double max_coord, max_comp;
    bp_mat ctm;
} bp_mesh_dec;

static inline double bp_mesh_scale_raw(uint32_t raw, double maxv, double lo, double hi) {
    return lo + ((double)raw / maxv) * (hi - lo);
}

static bool bp_mesh_read_vertex(bp_mbits *br, const bp_mesh_dec *d, bool read_flag,
                                int *flag_io, bp_mesh_vtx *v) {
    uint32_t raw;
    if (read_flag) {
        if (!bp_mb_get(br, d->bpflag, &raw)) return false;
        if (flag_io) *flag_io = (int)(raw & 3u);
    }
    if (!bp_mb_get(br, d->bpc, &raw)) return false;
    double x = bp_mesh_scale_raw(raw, d->max_coord, d->decode[0], d->decode[1]);
    if (!bp_mb_get(br, d->bpc, &raw)) return false;
    double y = bp_mesh_scale_raw(raw, d->max_coord, d->decode[2], d->decode[3]);
    for (int k = 0; k < d->ncomp; k++) {
        if (!bp_mb_get(br, d->bpcomp, &raw)) return false;
        v->comp[k] = bp_mesh_scale_raw(raw, d->max_comp, d->decode[4 + 2 * k], d->decode[5 + 2 * k]);
    }
    if (d->align_vertex) bp_mb_align(br);
    bp_mat_apply(d->ctm, x, y, &v->dx, &v->dy);
    return true;
}

typedef struct {
    bp_surface *surf;
    int w, h;
    uint8_t *out_rgba8;
    const uint8_t *clip_mask;
    float alpha;
    bp_blend_mode bm;
    bool direct_opaque;
    bool has_func;
    const bp_cs_info *cs;
    const float *fn_lut;              /* BP_MESH_LUT_N RGB triples over [tmin, tmax] */
    double tmin, tmax;
    int ncomp;
    bool has_bbox;
    double bbox[4];
    bp_mat inv_ctm;
} bp_mesh_ctx;

static inline void bp_mesh_map_color(const bp_mesh_ctx *ctx, const double *comp,
                                     float *r, float *g, float *b) {
    if (ctx->has_func) {
        double t = comp[0];
        if (t < ctx->tmin) t = ctx->tmin;
        else if (t > ctx->tmax) t = ctx->tmax;
        double pos = 0.0;
        if (ctx->tmax > ctx->tmin) {
            pos = (t - ctx->tmin) * ((double)(BP_MESH_LUT_N - 1) / (ctx->tmax - ctx->tmin));
        }
        int i = (int)pos;
        if (i < 0) i = 0;
        if (i >= BP_MESH_LUT_N - 1) {
            const float *e = ctx->fn_lut + 3 * (BP_MESH_LUT_N - 1);
            *r = e[0]; *g = e[1]; *b = e[2];
            return;
        }
        float f = (float)(pos - (double)i);
        const float *l0 = ctx->fn_lut + 3 * i;
        const float *l1 = l0 + 3;
        *r = l0[0] + (l1[0] - l0[0]) * f;
        *g = l0[1] + (l1[1] - l0[1]) * f;
        *b = l0[2] + (l1[2] - l0[2]) * f;
        return;
    }
    bp_cs_to_rgb(ctx->cs, comp, r, g, b);
}

static inline void bp_mesh_write_px(const bp_mesh_ctx *ctx, size_t idx, float r, float g, float b) {
    if (ctx->out_rgba8) {
        uint8_t *p = ctx->out_rgba8 + idx * 4u;
        p[0] = bp_f32_to_u8(r);
        p[1] = bp_f32_to_u8(g);
        p[2] = bp_f32_to_u8(b);
        p[3] = 255;
        return;
    }
    if (ctx->direct_opaque) {
        if (ctx->surf->rgba) {
            float *p = ctx->surf->rgba + idx * 4u;
            p[0] = bp_clampf(r, 0.0f, 1.0f);
            p[1] = bp_clampf(g, 0.0f, 1.0f);
            p[2] = bp_clampf(b, 0.0f, 1.0f);
            p[3] = 1.0f;
        } else {
            uint8_t *p = ctx->surf->rgba8_direct + idx * 4u;
            p[0] = bp_f32_to_u8(r);
            p[1] = bp_f32_to_u8(g);
            p[2] = bp_f32_to_u8(b);
            p[3] = 255;
        }
        return;
    }
    float ca = ctx->alpha;
    if (ctx->clip_mask) ca *= (float)ctx->clip_mask[idx] * (1.0f / 255.0f);
    if (ca > 1e-7f) bp_composite_pixel(ctx->surf, (int)idx, r, g, b, ca, ctx->bm);
}

/* Barycentric triangle fill with a top-left rule so shared mesh edges do not double-paint. */
static void bp_mesh_raster_tri(const bp_mesh_ctx *ctx,
                               const bp_mesh_vtx *va, const bp_mesh_vtx *vb, const bp_mesh_vtx *vc) {
    bp_mesh_vtx a = *va, b = *vb, c = *vc;
    double den = (b.dx - a.dx) * (c.dy - a.dy) - (c.dx - a.dx) * (b.dy - a.dy);
    if (!(fabs(den) > 1e-12)) return;
    if (den < 0.0) {
        bp_mesh_vtx t = b; b = c; c = t;
        den = -den;
    }
    double minx = fmin(a.dx, fmin(b.dx, c.dx));
    double maxx = fmax(a.dx, fmax(b.dx, c.dx));
    double miny = fmin(a.dy, fmin(b.dy, c.dy));
    double maxy = fmax(a.dy, fmax(b.dy, c.dy));

    int ix0 = (int)floor(minx), ix1 = (int)ceil(maxx) - 1;
    int iy0 = (int)floor(miny), iy1 = (int)ceil(maxy) - 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > ctx->w - 1) ix1 = ctx->w - 1;
    if (iy1 > ctx->h - 1) iy1 = ctx->h - 1;
    if (ix0 > ix1 || iy0 > iy1) return;

    double abx = b.dx - a.dx, aby = b.dy - a.dy;
    double bcx = c.dx - b.dx, bcy = c.dy - b.dy;
    double cax = a.dx - c.dx, cay = a.dy - c.dy;
    bool tl0 = (aby == 0.0 && abx > 0.0) || (aby < 0.0);
    bool tl1 = (bcy == 0.0 && bcx > 0.0) || (bcy < 0.0);
    bool tl2 = (cay == 0.0 && cax > 0.0) || (cay < 0.0);
    double inv_den = 1.0 / den;
    const double eps = 1e-9;
    double pxc0 = (double)ix0 + 0.5;
    bool has_bbox = ctx->has_bbox;
    const double bx0 = ctx->bbox[0], by0 = ctx->bbox[1], bx1 = ctx->bbox[2], by1 = ctx->bbox[3];
    bp_mat inv = ctx->inv_ctm;

    for (int py = iy0; py <= iy1; py++) {
        double pyc = (double)py + 0.5;
        double e0 = abx * (pyc - a.dy) - aby * (pxc0 - a.dx);
        double e1 = bcx * (pyc - b.dy) - bcy * (pxc0 - b.dx);
        double e2 = cax * (pyc - c.dy) - cay * (pxc0 - c.dx);
        double sx = 0.0, sy = 0.0;
        if (has_bbox) {
            sx = inv.a * pxc0 + inv.c * pyc + inv.e;
            sy = inv.b * pxc0 + inv.d * pyc + inv.f;
        }
        size_t idx = (size_t)py * (size_t)ctx->w + (size_t)ix0;
        for (int px = ix0; px <= ix1; px++, idx++) {
            bool in0 = (e0 > eps) || (e0 >= -eps && tl0);
            bool in1 = in0 && ((e1 > eps) || (e1 >= -eps && tl1));
            bool in2 = in1 && ((e2 > eps) || (e2 >= -eps && tl2));
            if (in2 && has_bbox) {
                if (sx < bx0 || sx > bx1 || sy < by0 || sy > by1) in2 = false;
            }
            if (in2) {
                float r, g, bcol;
                if (ctx->has_func) {
                    double t = (e1 * a.comp[0] + e2 * b.comp[0] + e0 * c.comp[0]) * inv_den;
                    bp_mesh_map_color(ctx, &t, &r, &g, &bcol);
                } else {
                    double comp[BP_MESH_MAX_COMPS];
                    for (int k = 0; k < ctx->ncomp; k++) {
                        comp[k] = (e1 * a.comp[k] + e2 * b.comp[k] + e0 * c.comp[k]) * inv_den;
                    }
                    bp_mesh_map_color(ctx, comp, &r, &g, &bcol);
                }
                bp_mesh_write_px(ctx, idx, r, g, bcol);
            }
            e0 -= aby; e1 -= bcy; e2 -= cay;
            if (has_bbox) { sx += inv.a; sy += inv.b; }
        }
    }
}

static void bp_mesh_decode_type4(const bp_mesh_ctx *ctx, bp_mbits *br, const bp_mesh_dec *d) {
    bp_mesh_vtx va, vb, vc, vd;
    int flag = 0;
    bool have_tri = false;
    while (bp_mb_has(br)) {
        if (!bp_mesh_read_vertex(br, d, true, &flag, &vd)) break;
        if (!have_tri) {
            if (flag != 0) break;
            if (!bp_mesh_read_vertex(br, d, true, NULL, &vb)) break;
            if (!bp_mesh_read_vertex(br, d, true, NULL, &vc)) break;
            va = vd;
            bp_mesh_raster_tri(ctx, &va, &vb, &vc);
            have_tri = true;
        } else if (flag == 0) {
            va = vd;
            if (!bp_mesh_read_vertex(br, d, true, NULL, &vb)) break;
            if (!bp_mesh_read_vertex(br, d, true, NULL, &vc)) break;
            bp_mesh_raster_tri(ctx, &va, &vb, &vc);
        } else if (flag == 1) {
            bp_mesh_raster_tri(ctx, &vb, &vc, &vd);
            va = vb; vb = vc; vc = vd;
        } else if (flag == 2) {
            bp_mesh_raster_tri(ctx, &va, &vc, &vd);
            vb = vc; vc = vd;
        } else {
            break;
        }
    }
}

typedef struct {
    double x, y;
} bp_mesh_pt;

static void bp_mesh_bernstein(double t, double out[4]) {
    double s = 1.0 - t;
    out[0] = s * s * s;
    out[1] = 3.0 * t * s * s;
    out[2] = 3.0 * t * t * s;
    out[3] = t * t * t;
}

static bp_mesh_pt bp_mesh_coons_pt(bp_mesh_pt a, bp_mesh_pt b, bp_mesh_pt c, bp_mesh_pt d,
                                   bp_mesh_pt e, bp_mesh_pt f, bp_mesh_pt g, bp_mesh_pt h) {
    bp_mesh_pt r;
    r.x = (-4.0 * a.x + 6.0 * (b.x + c.x) - 2.0 * (d.x + e.x) + 3.0 * (f.x + g.x) - h.x) / 9.0;
    r.y = (-4.0 * a.y + 6.0 * (b.y + c.y) - 2.0 * (d.y + e.y) + 3.0 * (f.y + g.y) - h.y) / 9.0;
    return r;
}

static void bp_mesh_eval_grid_vertex(const bp_mesh_pt pole[4][4],
                                     const double col[4][BP_MESH_MAX_COMPS], int ncomp,
                                     const double bu[4], const double bv[4],
                                     double u, double v, bp_mesh_vtx *out) {
    double x = 0.0, y = 0.0;
    for (int i = 0; i < 4; i++) {
        double sx = 0.0, sy = 0.0;
        for (int j = 0; j < 4; j++) {
            double w = bu[i] * bv[j];
            sx += w * pole[i][j].x;
            sy += w * pole[i][j].y;
        }
        x += sx; y += sy;
    }
    out->dx = x; out->dy = y;
    double w0 = (1.0 - u) * (1.0 - v);
    double w1 = (1.0 - u) * v;
    double w2 = u * v;
    double w3 = u * (1.0 - v);
    for (int k = 0; k < ncomp; k++) {
        out->comp[k] = w0 * col[0][k] + w1 * col[1][k] + w2 * col[2][k] + w3 * col[3][k];
    }
}

/* Tessellate one Coons/tensor patch into a grid of triangles and paint it in v, then u, order. */
static void bp_mesh_draw_patch(const bp_mesh_ctx *ctx, const bp_mesh_pt pole[4][4],
                               const double col[4][BP_MESH_MAX_COMPS], int ncomp) {
    double minx = pole[0][0].x, maxx = pole[0][0].x;
    double miny = pole[0][0].y, maxy = pole[0][0].y;
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            minx = fmin(minx, pole[i][j].x); maxx = fmax(maxx, pole[i][j].x);
            miny = fmin(miny, pole[i][j].y); maxy = fmax(maxy, pole[i][j].y);
        }
    }
    if (maxx < 0.0 || maxy < 0.0 || minx > (double)ctx->w || miny > (double)ctx->h) return;
    double extent = fmax(fmin(maxx, (double)ctx->w) - fmax(minx, 0.0),
                         fmin(maxy, (double)ctx->h) - fmax(miny, 0.0));
    int N = (int)ceil(extent / 8.0);
    if (N < 3) N = 3;
    if (N > BP_MESH_GRID_MAX) N = BP_MESH_GRID_MAX;

    double bu[BP_MESH_GRID_MAX + 1][4];
    bp_mesh_bernstein(0.0, bu[0]);
    bp_mesh_bernstein(1.0, bu[N]);
    for (int i = 1; i < N; i++) bp_mesh_bernstein((double)i / (double)N, bu[i]);
    bp_mesh_vtx row0[BP_MESH_GRID_MAX + 1], row1[BP_MESH_GRID_MAX + 1];
    for (int i = 0; i <= N; i++) {
        bp_mesh_eval_grid_vertex(pole, col, ncomp, bu[i], bu[0], (double)i / (double)N, 0.0, &row0[i]);
    }
    for (int j = 1; j <= N; j++) {
        double v = (double)j / (double)N;
        for (int i = 0; i <= N; i++) {
            double u = (double)i / (double)N;
            bp_mesh_eval_grid_vertex(pole, col, ncomp, bu[i], bu[j], u, v, &row1[i]);
        }
        for (int i = 0; i < N; i++) {
            bp_mesh_raster_tri(ctx, &row0[i], &row0[i + 1], &row1[i + 1]);
            bp_mesh_raster_tri(ctx, &row0[i], &row1[i + 1], &row1[i]);
        }
        memcpy(row0, row1, (size_t)(N + 1) * sizeof(bp_mesh_vtx));
    }
}

static void bp_mesh_decode_patches(const bp_mesh_ctx *ctx, bp_mbits *br, int sh_type,
                                   const bp_mesh_dec *d) {
    int npts = (sh_type == 6) ? 12 : 16;
    int ncomp = d->ncomp;
    bp_mesh_pt prevp[16], curp[16];
    double prevc[4][BP_MESH_MAX_COMPS], curc[4][BP_MESH_MAX_COMPS];
    bool have_prev = false;

    while (bp_mb_has(br)) {
        uint32_t raw;
        if (!bp_mb_get(br, d->bpflag, &raw)) break;
        int flag = (int)(raw & 3u);
        int start = (flag == 0) ? 0 : 4;
        bool bad = false;
        for (int i = start; i < npts; i++) {
            if (!bp_mb_get(br, d->bpc, &raw)) { bad = true; break; }
            double x = bp_mesh_scale_raw(raw, d->max_coord, d->decode[0], d->decode[1]);
            if (!bp_mb_get(br, d->bpc, &raw)) { bad = true; break; }
            double y = bp_mesh_scale_raw(raw, d->max_coord, d->decode[2], d->decode[3]);
            bp_mat_apply(d->ctm, x, y, &curp[i].x, &curp[i].y);
        }
        if (bad) break;
        int cstart = (flag == 0) ? 0 : 2;
        for (int k = cstart; k < 4 && !bad; k++) {
            for (int t = 0; t < ncomp; t++) {
                if (!bp_mb_get(br, d->bpcomp, &raw)) { bad = true; break; }
                curc[k][t] = bp_mesh_scale_raw(raw, d->max_comp, d->decode[4 + 2 * t], d->decode[5 + 2 * t]);
            }
        }
        if (bad) break;

        if (flag != 0) {
            if (!have_prev) continue;
            if (flag == 1) {
                for (int i = 0; i < 4; i++) curp[i] = prevp[3 + i];
                for (int t = 0; t < ncomp; t++) {
                    curc[0][t] = prevc[1][t];
                    curc[1][t] = prevc[2][t];
                }
            } else if (flag == 2) {
                for (int i = 0; i < 4; i++) curp[i] = prevp[6 + i];
                for (int t = 0; t < ncomp; t++) {
                    curc[0][t] = prevc[2][t];
                    curc[1][t] = prevc[3][t];
                }
            } else {
                curp[0] = prevp[9]; curp[1] = prevp[10];
                curp[2] = prevp[11]; curp[3] = prevp[0];
                for (int t = 0; t < ncomp; t++) {
                    curc[0][t] = prevc[3][t];
                    curc[1][t] = prevc[0][t];
                }
            }
        }

        for (int i = 0; i < npts; i++) prevp[i] = curp[i];
        for (int k = 0; k < 4; k++) {
            for (int t = 0; t < ncomp; t++) prevc[k][t] = curc[k][t];
        }
        have_prev = true;

        bp_mesh_pt pole[4][4];
        pole[0][0] = curp[0]; pole[0][1] = curp[1]; pole[0][2] = curp[2]; pole[0][3] = curp[3];
        pole[1][3] = curp[4]; pole[2][3] = curp[5]; pole[3][3] = curp[6];
        pole[3][2] = curp[7]; pole[3][1] = curp[8]; pole[3][0] = curp[9];
        pole[2][0] = curp[10]; pole[1][0] = curp[11];
        if (sh_type == 6) {
            /* Four interior control points implied by the twelve boundary points. */
            pole[1][1] = bp_mesh_coons_pt(pole[0][0], pole[0][1], pole[1][0], pole[0][3],
                                          pole[3][0], pole[3][1], pole[1][3], pole[3][3]);
            pole[1][2] = bp_mesh_coons_pt(pole[0][3], pole[0][2], pole[1][3], pole[0][0],
                                          pole[3][3], pole[3][2], pole[1][0], pole[3][0]);
            pole[2][1] = bp_mesh_coons_pt(pole[3][0], pole[3][1], pole[2][0], pole[3][3],
                                          pole[0][0], pole[0][1], pole[2][3], pole[0][3]);
            pole[2][2] = bp_mesh_coons_pt(pole[3][3], pole[3][2], pole[2][3], pole[3][0],
                                          pole[0][3], pole[0][2], pole[2][0], pole[0][0]);
        } else {
            pole[1][1] = curp[12]; pole[1][2] = curp[13];
            pole[2][2] = curp[14]; pole[2][1] = curp[15];
        }
        bp_mesh_draw_patch(ctx, pole, (const double (*)[BP_MESH_MAX_COMPS])curc, ncomp);
    }
}

static int bp_render_shading_mesh_impl(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                                       bp_mat ctm, const uint8_t *clip_mask,
                                       float alpha, bp_blend_mode bm, bp_surface *surf,
                                       int out_w, int out_h, uint8_t *out_rgba8, int num_threads) {
    (void)num_threads;
    int W = out_rgba8 ? out_w : (surf ? surf->w : 0);
    int H = out_rgba8 ? out_h : (surf ? surf->h : 0);
    if (!doc || !arena || !sh_stm || W <= 0 || H <= 0) return -1;
    if (!out_rgba8 && (!surf || (!surf->rgba && !surf->rgba8_direct))) return -1;

    bp_val *resolved = bp_resolve(doc, arena, (bp_val *)sh_stm);
    if (!resolved || resolved->type != BP_VAL_STREAM) return -1;
    bp_val *dict = resolved->u.stream.dict;
    if (!dict || dict->type != BP_VAL_DICT) return -1;

    int sh_type = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "ShadingType"), 0);
    if (sh_type != 4 && sh_type != 6 && sh_type != 7) return -1;
    int bpc = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "BitsPerCoordinate"), 0);
    int bpcomp = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "BitsPerComponent"), 0);
    int bpflag = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "BitsPerFlag"), 0);
    if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 12 && bpc != 16 && bpc != 24 && bpc != 32) return -1;
    if (bpcomp != 1 && bpcomp != 2 && bpcomp != 4 && bpcomp != 8 && bpcomp != 12 && bpcomp != 16) return -1;
    if (bpflag != 2 && bpflag != 4 && bpflag != 8) return -1;

    bp_cs_info cs;
    bp_cs_init(doc, arena, bp_dict_get_resolved(doc, arena, dict, "ColorSpace"), &cs);
    if (cs.n_comps <= 0 || cs.n_comps > BP_MAX_CS_COMPS) {
        bp_cs_destroy(&cs);
        return -1;
    }

    bp_sh_func_set fn;
    memset(&fn, 0, sizeof(fn));
    bool has_func = false;
    bp_val *fn_val = bp_dict_get_resolved(doc, arena, dict, "Function");
    if (fn_val) {
        if (!bp_sh_func_init(doc, arena, fn_val, &fn)) {
            bp_cs_destroy(&cs);
            return -1;
        }
        has_func = true;
    }
    int ncomp = has_func ? 1 : cs.n_comps;
    if (ncomp <= 0 || ncomp > BP_MESH_MAX_COMPS) {
        if (has_func) bp_sh_func_destroy(&fn);
        bp_cs_destroy(&cs);
        return -1;
    }

    double decode[20];
    for (int i = 0; i < 10; i++) {
        decode[2 * i] = 0.0;
        decode[2 * i + 1] = 1.0;
    }
    int dec_len = 0;
    bp_val *dec_val = bp_dict_get_resolved(doc, arena, dict, "Decode");
    if (dec_val) bp_read_num_array(doc, arena, dec_val, decode, 4 + 2 * ncomp, &dec_len);

    double max_coord = (bpc == 32) ? 4294967295.0 : (double)((1ULL << bpc) - 1ULL);
    double max_comp = (double)((1ULL << bpcomp) - 1ULL);

    float lut[BP_MESH_LUT_N][3];
    double tmin = decode[4], tmax = decode[5];
    if (tmin > tmax) { double tt = tmin; tmin = tmax; tmax = tt; }
    if (has_func) {
        for (int i = 0; i < BP_MESH_LUT_N; i++) {
            double sv = (double)i / (double)(BP_MESH_LUT_N - 1);
            double t = tmin + sv * (tmax - tmin);
            double comps[BP_MESH_MAX_COMPS] = {0};
            bp_sh_func_eval(&fn, t, comps, cs.n_comps);
            bp_cs_to_rgb(&cs, comps, &lut[i][0], &lut[i][1], &lut[i][2]);
        }
    }

    bp_mesh_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.surf = surf;
    ctx.w = W;
    ctx.h = H;
    ctx.out_rgba8 = out_rgba8;
    ctx.clip_mask = out_rgba8 ? NULL : clip_mask;
    ctx.alpha = alpha;
    ctx.bm = bm;
    ctx.direct_opaque = (!out_rgba8 && surf && bm == BP_BM_NORMAL && !clip_mask &&
                         alpha >= 1.0f - 1e-6f && !surf->premul);
    ctx.has_func = has_func;
    ctx.cs = &cs;
    ctx.fn_lut = has_func ? &lut[0][0] : NULL;
    ctx.tmin = tmin;
    ctx.tmax = tmax;
    ctx.ncomp = ncomp;

    bp_val *bbox_val = bp_dict_get_resolved(doc, arena, dict, "BBox");
    if (bbox_val) {
        double bb[4];
        int bb_len = 0;
        if (bp_read_num_array(doc, arena, bbox_val, bb, 4, &bb_len) && bb_len == 4) {
            double x0 = fmin(bb[0], bb[2]), x1 = fmax(bb[0], bb[2]);
            double y0 = fmin(bb[1], bb[3]), y1 = fmax(bb[1], bb[3]);
            if (bp_mat_invert(ctm, &ctx.inv_ctm)) {
                ctx.has_bbox = true;
                ctx.bbox[0] = x0; ctx.bbox[1] = y0; ctx.bbox[2] = x1; ctx.bbox[3] = y1;
            }
        }
    }

    size_t data_len = 0;
    uint8_t *data = bp_decode_stream(doc, arena, resolved, &data_len);
    if (!data) {
        if (has_func) bp_sh_func_destroy(&fn);
        bp_cs_destroy(&cs);
        return -1;
    }

    if (data_len > 0) {
        bp_mbits br;
        br.p = data;
        br.end = data + data_len;
        br.buf = 0;
        br.nbits = 0;

        bp_mesh_dec d;
        memset(&d, 0, sizeof(d));
        d.bpc = bpc;
        d.bpcomp = bpcomp;
        d.bpflag = bpflag;
        d.ncomp = ncomp;
        d.align_vertex = (sh_type == 4);
        d.max_coord = max_coord;
        d.max_comp = max_comp;
        d.ctm = ctm;
        for (int i = 0; i < 4 + 2 * ncomp; i++) d.decode[i] = decode[i];

        if (sh_type == 4) bp_mesh_decode_type4(&ctx, &br, &d);
        else bp_mesh_decode_patches(&ctx, &br, sh_type, &d);
    }

    free(data);
    if (has_func) bp_sh_func_destroy(&fn);
    bp_cs_destroy(&cs);
    return 0;
}

int bp_render_shading_mesh(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                           bp_mat ctm, const uint8_t *clip_mask,
                           float alpha, bp_blend_mode bm, bp_surface *surf, int num_threads) {
    return bp_render_shading_mesh_impl(doc, arena, sh_stm, ctm, clip_mask, alpha, bm, surf,
                                       0, 0, NULL, num_threads);
}

int bp_render_shading_mesh_rgba8(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                                 bp_mat ctm, int w, int h, uint8_t *out_rgba8, int num_threads) {
    return bp_render_shading_mesh_impl(doc, arena, sh_stm, ctm, NULL, 1.0f, BP_BM_NORMAL, NULL,
                                       w, h, out_rgba8, num_threads);
}

/* ==================== 3. Tiling Pattern Renderer (DAG + Mean + 4x4 SS) ==================== */

typedef enum bp_pat_op_kind {
    BP_PAT_OP_RECT_FILL = 0,
    BP_PAT_OP_RECT_PAT,
    BP_PAT_OP_RECT_STROKE,
    BP_PAT_OP_POLY_FILL,
    BP_PAT_OP_POLY_PAT,
    BP_PAT_OP_POLY_STROKE
} bp_pat_op_kind;

typedef struct bp_pat_subpath {
    int start;
    int count;
    bool closed;
} bp_pat_subpath;

typedef struct bp_pat_node bp_pat_node;

typedef struct bp_pat_op {
    bp_pat_op_kind kind;
    double x0, y0, x1, y1;     /* Outer bbox (for RECT_STROKE: [xmin-hw, ymin-hw, xmax+hw, ymax+hw]) */
    double ix0, iy0, ix1, iy1; /* Inner hole for RECT_STROKE: [xmin+hw, ymin+hw, xmax-hw, ymax-hw] */
    double hw;                 /* Half line width for strokes */
    float rgb[3];
    const bp_pat_node *child;
    bp_pt *pts;
    int n_pts;
    bp_pat_subpath *subs;
    int n_subs;
    bool even_odd;
} bp_pat_op;

typedef struct bp_pat_frect {
    double x0, y0, x1, y1;
    float r, g, b;
    const bp_pat_node *child;
} bp_pat_frect;

struct bp_pat_node {
    int obj_num;
    double bx0, by0, bx1, by1;
    double xstep, ystep;
    double inv_xstep, inv_ystep;
    double cell_x1, cell_y1;
    double cutoff_pstep;
    bp_mat matrix;
    bp_mat inv_matrix;
    double inv_scale;
    bool has_inv;
    bool is_similarity;
    bool sim_tree;
    bp_pat_op *ops;
    int n_ops;
    int cap_ops;
    bp_pat_frect *frects;
    int n_frects;
    bool all_rects;
    bool ops_within_cell;
    bool has_transparency;
    float mean_rgb[3];
    float mean_a;
    bool computing;
    /* Exact per-unit-square colour cache: 0 is empty, i+1 selects palette entry i
     * of the rectangle colour.  Used once all child patterns are below their
     * mean-colour cutoff; integer-aligned edges keep each open square constant. */
    uint8_t *cell_lut;
    double *lut_pal;
    int lut_w, lut_h;
    double lut_min_pstep;
};

typedef struct bp_pat_cache {
    bp_pat_node **nodes;
    int len;
    int cap;
    size_t lut_bytes;
} bp_pat_cache;

static bp_pat_node *bp_pat_cache_find(const bp_pat_cache *c, int obj_num) {
    if (obj_num <= 0) return NULL;
    for (int i = 0; i < c->len; i++) {
        if (c->nodes[i]->obj_num == obj_num) return c->nodes[i];
    }
    return NULL;
}

static void bp_pat_cache_add(bp_pat_cache *c, bp_arena *arena, bp_pat_node *n) {
    if (n->obj_num <= 0) return;
    if (c->len >= c->cap) {
        int new_cap = c->cap ? c->cap * 2 : 32;
        bp_pat_node **arr = (bp_pat_node **)bp_arena_alloc(arena, (size_t)new_cap * sizeof(bp_pat_node *));
        if (!arr) return;
        if (c->nodes && c->len > 0) memcpy(arr, c->nodes, (size_t)c->len * sizeof(bp_pat_node *));
        c->nodes = arr;
        c->cap = new_cap;
    }
    c->nodes[c->len++] = n;
}

static void bp_pat_node_push_op(bp_pat_node *node, bp_arena *arena, const bp_pat_op *op) {
    if (node->n_ops >= node->cap_ops) {
        int new_cap = node->cap_ops ? node->cap_ops * 2 : 16;
        bp_pat_op *arr = (bp_pat_op *)bp_arena_alloc(arena, (size_t)new_cap * sizeof(bp_pat_op));
        if (!arr) return;
        if (node->ops && node->n_ops > 0) memcpy(arr, node->ops, (size_t)node->n_ops * sizeof(bp_pat_op));
        node->ops = arr;
        node->cap_ops = new_cap;
    }
    node->ops[node->n_ops++] = *op;
}

/* Lightweight path accumulator for pattern content streams */
typedef struct bp_pat_path {
    bp_pt *pts;
    int pt_len, pt_cap;
    bp_pat_subpath *subs;
    int sub_len, sub_cap;
    double cur_x, cur_y;
    bool has_cur;
} bp_pat_path;

static void bp_pp_free(bp_pat_path *p) {
    free(p->pts);
    free(p->subs);
    memset(p, 0, sizeof(*p));
}

static void bp_pp_reset(bp_pat_path *p) {
    p->pt_len = 0;
    p->sub_len = 0;
    p->has_cur = false;
}

static void bp_pp_add_pt(bp_pat_path *p, double x, double y) {
    if (p->sub_len == 0) return;
    if (p->pt_len >= p->pt_cap) {
        int nc = p->pt_cap ? p->pt_cap * 2 : 64;
        bp_pt *np = (bp_pt *)realloc(p->pts, (size_t)nc * sizeof(bp_pt));
        if (!np) return;
        p->pts = np;
        p->pt_cap = nc;
    }
    p->pts[p->pt_len].x = x;
    p->pts[p->pt_len].y = y;
    p->pt_len++;
    p->subs[p->sub_len - 1].count++;
}

static void bp_pp_move(bp_pat_path *p, double x, double y) {
    if (p->sub_len >= p->sub_cap) {
        int nc = p->sub_cap ? p->sub_cap * 2 : 16;
        bp_pat_subpath *ns = (bp_pat_subpath *)realloc(p->subs, (size_t)nc * sizeof(bp_pat_subpath));
        if (!ns) return;
        p->subs = ns;
        p->sub_cap = nc;
    }
    bp_pat_subpath *s = &p->subs[p->sub_len++];
    s->start = p->pt_len;
    s->count = 0;
    s->closed = false;
    bp_pp_add_pt(p, x, y);
    p->cur_x = x;
    p->cur_y = y;
    p->has_cur = true;
}

static void bp_pp_line(bp_pat_path *p, double x, double y) {
    if (!p->has_cur) {
        bp_pp_move(p, x, y);
        return;
    }
    bp_pp_add_pt(p, x, y);
    p->cur_x = x;
    p->cur_y = y;
}

static void bp_pp_cubic_rec(bp_pat_path *p, double x0, double y0,
                            double x1, double y1, double x2, double y2,
                            double x3, double y3, double tol2, int depth) {
    double dx = x3 - x0, dy = y3 - y0;
    double d2 = fabs((x1 - x3) * dy - (y1 - y3) * dx);
    double d3 = fabs((x2 - x3) * dy - (y2 - y3) * dx);
    double len2 = dx * dx + dy * dy;
    if (depth >= 8 || ((d2 + d3) * (d2 + d3) <= tol2 * (len2 + 1e-12))) {
        bp_pp_line(p, x3, y3);
        return;
    }
    double x01 = 0.5 * (x0 + x1), y01 = 0.5 * (y0 + y1);
    double x12 = 0.5 * (x1 + x2), y12 = 0.5 * (y1 + y2);
    double x23 = 0.5 * (x2 + x3), y23 = 0.5 * (y2 + y3);
    double x012 = 0.5 * (x01 + x12), y012 = 0.5 * (y01 + y12);
    double x123 = 0.5 * (x12 + x23), y123 = 0.5 * (y12 + y23);
    double x0123 = 0.5 * (x012 + x123), y0123 = 0.5 * (y012 + y123);
    bp_pp_cubic_rec(p, x0, y0, x01, y01, x012, y012, x0123, y0123, tol2, depth + 1);
    bp_pp_cubic_rec(p, x0123, y0123, x123, y123, x23, y23, x3, y3, tol2, depth + 1);
}

static void bp_pp_close(bp_pat_path *p) {
    if (p->sub_len == 0) return;
    bp_pat_subpath *s = &p->subs[p->sub_len - 1];
    s->closed = true;
    if (s->count > 0) {
        p->cur_x = p->pts[s->start].x;
        p->cur_y = p->pts[s->start].y;
    }
}

static bool bp_detect_axis_rect(const bp_pt *pts, int count, bool closed,
                                double *rx0, double *ry0, double *rx1, double *ry1) {
    if (!closed || count < 4 || count > 5) return false;
    if (count == 5) {
        double dx = pts[4].x - pts[0].x;
        double dy = pts[4].y - pts[0].y;
        double span = fabs(pts[2].x - pts[0].x) + fabs(pts[2].y - pts[0].y) + 1.0;
        if (fabs(dx) > 1e-6 * span || fabs(dy) > 1e-6 * span) return false;
        count = 4;
    }

    double xmin = pts[0].x, xmax = pts[0].x;
    double ymin = pts[0].y, ymax = pts[0].y;
    for (int i = 1; i < 4; i++) {
        if (pts[i].x < xmin) xmin = pts[i].x;
        if (pts[i].x > xmax) xmax = pts[i].x;
        if (pts[i].y < ymin) ymin = pts[i].y;
        if (pts[i].y > ymax) ymax = pts[i].y;
    }
    double sx = xmax - xmin, sy = ymax - ymin;
    if (sx <= 0.0 || sy <= 0.0) return false;
    double tol = 1e-6 * (sx > sy ? sx : sy);

    int prev_orient = -1; /* 0=H, 1=V */
    for (int i = 0; i < 4; i++) {
        int j = (i + 1) & 3;
        double dx = fabs(pts[j].x - pts[i].x);
        double dy = fabs(pts[j].y - pts[i].y);
        int orient;
        if (dy <= tol && dx > tol) orient = 0;
        else if (dx <= tol && dy > tol) orient = 1;
        else return false;
        if (prev_orient == orient) return false;
        prev_orient = orient;
    }

    *rx0 = xmin;
    *ry0 = ymin;
    *rx1 = xmax;
    *ry1 = ymax;
    return true;
}

/* Content stream token types */
typedef enum bp_tok_kind {
    BP_TOK_EOF = 0,
    BP_TOK_NUM,
    BP_TOK_NAME,
    BP_TOK_OP,
    BP_TOK_ARRAY_START,
    BP_TOK_ARRAY_END,
    BP_TOK_OTHER
} bp_tok_kind;

typedef struct bp_tok {
    bp_tok_kind kind;
    double num;
    char text[64];
} bp_tok;

static inline bool bp_is_ws(uint8_t c) {
    return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32;
}

static inline bool bp_is_delim(uint8_t c) {
    return c == '(' || c == ')' || c == '<' || c == '>' ||
           c == '[' || c == ']' || c == '{' || c == '}' ||
           c == '/' || c == '%';
}

static bp_tok bp_next_tok(const uint8_t *buf, size_t len, size_t *pos) {
    bp_tok t;
    t.kind = BP_TOK_EOF;
    t.num = 0.0;
    t.text[0] = '\0';

    size_t p = *pos;
    for (;;) {
        while (p < len && bp_is_ws(buf[p])) p++;
        if (p < len && buf[p] == '%') {
            while (p < len && buf[p] != '\n' && buf[p] != '\r') p++;
            continue;
        }
        break;
    }
    if (p >= len) { *pos = p; return t; }

    uint8_t ch = buf[p];
    if (ch == '[') {
        *pos = p + 1;
        t.kind = BP_TOK_ARRAY_START;
        return t;
    }
    if (ch == ']') {
        *pos = p + 1;
        t.kind = BP_TOK_ARRAY_END;
        return t;
    }
    if (ch == '(') {
        p++;
        int depth = 1;
        while (p < len && depth > 0) {
            if (buf[p] == '\\' && p + 1 < len) { p += 2; continue; }
            if (buf[p] == '(') depth++;
            else if (buf[p] == ')') depth--;
            p++;
        }
        *pos = p;
        t.kind = BP_TOK_OTHER;
        return t;
    }
    if (ch == '<') {
        if (p + 1 < len && buf[p + 1] == '<') {
            p += 2;
            int depth = 1;
            while (p + 1 < len && depth > 0) {
                if (buf[p] == '<' && buf[p + 1] == '<') { depth++; p += 2; continue; }
                if (buf[p] == '>' && buf[p + 1] == '>') { depth--; p += 2; continue; }
                p++;
            }
            *pos = p;
            t.kind = BP_TOK_OTHER;
            return t;
        } else {
            p++;
            while (p < len && buf[p] != '>') p++;
            if (p < len) p++;
            *pos = p;
            t.kind = BP_TOK_OTHER;
            return t;
        }
    }
    if (ch == '/') {
        p++;
        size_t n = 0;
        while (p < len && !bp_is_ws(buf[p]) && !bp_is_delim(buf[p])) {
            if (n + 1 < sizeof(t.text)) t.text[n++] = (char)buf[p];
            p++;
        }
        t.text[n] = '\0';
        *pos = p;
        t.kind = BP_TOK_NAME;
        return t;
    }
    if (ch == '{' || ch == '}' || ch == '>') {
        *pos = p + 1;
        t.kind = BP_TOK_OTHER;
        return t;
    }

    size_t start = p;
    while (p < len && !bp_is_ws(buf[p]) && !bp_is_delim(buf[p])) p++;
    size_t tok_len = p - start;
    *pos = p;

    char tmp[128];
    size_t cp = tok_len < sizeof(tmp) - 1 ? tok_len : sizeof(tmp) - 1;
    memcpy(tmp, buf + start, cp);
    tmp[cp] = '\0';

    /* Check if numeric */
    if ((tmp[0] >= '0' && tmp[0] <= '9') || tmp[0] == '-' || tmp[0] == '+' || tmp[0] == '.') {
        const char *endp = NULL;
        double v = bp_fast_atod(tmp, &endp);
        if (endp && *endp == '\0' && endp != tmp) {
            t.kind = BP_TOK_NUM;
            t.num = v;
            return t;
        }
    }

    size_t ocp = tok_len < sizeof(t.text) - 1 ? tok_len : sizeof(t.text) - 1;
    memcpy(t.text, tmp, ocp);
    t.text[ocp] = '\0';
    t.kind = BP_TOK_OP;
    return t;
}

typedef struct bp_pat_gstate {
    bp_mat ctm;
    float fill_rgb[3];
    float stroke_rgb[3];
    const bp_pat_node *fill_pat;
    const bp_pat_node *stroke_pat;
    bool fill_is_pat;
    bool stroke_is_pat;
    double line_width;
    int fill_cs;   /* 0=gray, 1=rgb, 2=cmyk, 3=custom */
    int stroke_cs;
    bp_val *fill_cs_val;
    bp_val *stroke_cs_val;
} bp_pat_gstate;

typedef struct bp_pat_operand {
    bool is_name;
    double num;
    char name[64];
} bp_pat_operand;

static void bp_pat_build_cell_lut(bp_pat_node *node, bp_arena *arena, bp_pat_cache *cache);

static bp_pat_node *bp_parse_pattern_node(bp_doc *doc, bp_arena *arena, const bp_val *pat_stm,
                                          bp_pat_cache *cache, int depth);

static void bp_emit_pat_fill(bp_pat_node *node, bp_arena *arena, const bp_pat_path *path,
                             const bp_pat_gstate *gs, bool even_odd) {
    if (path->sub_len == 0 || path->pt_len == 0) return;

    if (path->sub_len == 1) {
        double rx0, ry0, rx1, ry1;
        if (bp_detect_axis_rect(path->pts + path->subs[0].start,
                                path->subs[0].count, true, &rx0, &ry0, &rx1, &ry1)) {
            bp_pat_op op;
            memset(&op, 0, sizeof(op));
            op.x0 = rx0; op.y0 = ry0; op.x1 = rx1; op.y1 = ry1;
            if (gs->fill_is_pat && gs->fill_pat) {
                op.kind = BP_PAT_OP_RECT_PAT;
                op.child = gs->fill_pat;
            } else {
                op.kind = BP_PAT_OP_RECT_FILL;
                memcpy(op.rgb, gs->fill_rgb, sizeof(op.rgb));
            }
            bp_pat_node_push_op(node, arena, &op);
            return;
        }
    } else if (path->sub_len <= 64) {
        double rbox[64][4];
        bool is_rect[64];
        bool all_disjoint = true;
        for (int s = 0; s < path->sub_len; s++) {
            const bp_pat_subpath *sub = &path->subs[s];
            const bp_pt *pts = path->pts + sub->start;
            if (bp_detect_axis_rect(pts, sub->count, true,
                                    &rbox[s][0], &rbox[s][1], &rbox[s][2], &rbox[s][3])) {
                is_rect[s] = true;
            } else if (sub->count >= 3) {
                is_rect[s] = false;
                double x0 = pts[0].x, y0 = pts[0].y, x1 = x0, y1 = y0;
                for (int k = 1; k < sub->count; k++) {
                    if (pts[k].x < x0) x0 = pts[k].x;
                    if (pts[k].x > x1) x1 = pts[k].x;
                    if (pts[k].y < y0) y0 = pts[k].y;
                    if (pts[k].y > y1) y1 = pts[k].y;
                }
                rbox[s][0] = x0; rbox[s][1] = y0; rbox[s][2] = x1; rbox[s][3] = y1;
            } else {
                all_disjoint = false;
                break;
            }
            for (int t = 0; t < s; t++) {
                if (!(rbox[s][2] <= rbox[t][0] || rbox[t][2] <= rbox[s][0] ||
                      rbox[s][3] <= rbox[t][1] || rbox[t][3] <= rbox[s][1])) {
                    all_disjoint = false;
                    break;
                }
            }
            if (!all_disjoint) break;
        }
        if (all_disjoint) {
            for (int s = 0; s < path->sub_len; s++) {
                bp_pat_op op;
                memset(&op, 0, sizeof(op));
                op.x0 = rbox[s][0]; op.y0 = rbox[s][1];
                op.x1 = rbox[s][2]; op.y1 = rbox[s][3];
                if (is_rect[s]) {
                    if (gs->fill_is_pat && gs->fill_pat) {
                        op.kind = BP_PAT_OP_RECT_PAT;
                        op.child = gs->fill_pat;
                    } else {
                        op.kind = BP_PAT_OP_RECT_FILL;
                        memcpy(op.rgb, gs->fill_rgb, sizeof(op.rgb));
                    }
                } else {
                    node->all_rects = false;
                    const bp_pat_subpath *sub = &path->subs[s];
                    bp_pt *pts_copy = (bp_pt *)bp_arena_alloc(arena, (size_t)sub->count * sizeof(bp_pt));
                    bp_pat_subpath *sub_copy = (bp_pat_subpath *)bp_arena_alloc(arena, sizeof(bp_pat_subpath));
                    if (!pts_copy || !sub_copy) continue;
                    memcpy(pts_copy, path->pts + sub->start, (size_t)sub->count * sizeof(bp_pt));
                    sub_copy[0].start = 0;
                    sub_copy[0].count = sub->count;
                    sub_copy[0].closed = sub->closed;
                    op.pts = pts_copy;
                    op.n_pts = sub->count;
                    op.subs = sub_copy;
                    op.n_subs = 1;
                    op.even_odd = even_odd;
                    if (gs->fill_is_pat && gs->fill_pat) {
                        op.kind = BP_PAT_OP_POLY_PAT;
                        op.child = gs->fill_pat;
                    } else {
                        op.kind = BP_PAT_OP_POLY_FILL;
                        memcpy(op.rgb, gs->fill_rgb, sizeof(op.rgb));
                    }
                }
                bp_pat_node_push_op(node, arena, &op);
            }
            return;
        }
    }

    node->all_rects = false;
    bp_pat_op op;
    memset(&op, 0, sizeof(op));
    op.even_odd = even_odd;
    op.n_pts = path->pt_len;
    op.n_subs = path->sub_len;
    op.pts = (bp_pt *)bp_arena_alloc(arena, (size_t)path->pt_len * sizeof(bp_pt));
    op.subs = (bp_pat_subpath *)bp_arena_alloc(arena, (size_t)path->sub_len * sizeof(bp_pat_subpath));
    if (!op.pts || !op.subs) return;
    memcpy(op.pts, path->pts, (size_t)path->pt_len * sizeof(bp_pt));
    memcpy(op.subs, path->subs, (size_t)path->sub_len * sizeof(bp_pat_subpath));

    double xmin = op.pts[0].x, xmax = op.pts[0].x;
    double ymin = op.pts[0].y, ymax = op.pts[0].y;
    for (int i = 1; i < op.n_pts; i++) {
        if (op.pts[i].x < xmin) xmin = op.pts[i].x;
        if (op.pts[i].x > xmax) xmax = op.pts[i].x;
        if (op.pts[i].y < ymin) ymin = op.pts[i].y;
        if (op.pts[i].y > ymax) ymax = op.pts[i].y;
    }
    op.x0 = xmin; op.y0 = ymin; op.x1 = xmax; op.y1 = ymax;

    if (gs->fill_is_pat && gs->fill_pat) {
        op.kind = BP_PAT_OP_POLY_PAT;
        op.child = gs->fill_pat;
    } else {
        op.kind = BP_PAT_OP_POLY_FILL;
        memcpy(op.rgb, gs->fill_rgb, sizeof(op.rgb));
    }
    bp_pat_node_push_op(node, arena, &op);
}

static void bp_emit_pat_stroke(bp_pat_node *node, bp_arena *arena, const bp_pat_path *path,
                               const bp_pat_gstate *gs) {
    if (path->sub_len == 0 || path->pt_len == 0) return;
    double hw = 0.5 * gs->line_width * bp_mat_scale(gs->ctm);
    if (hw <= 0.0) return;

    if (path->sub_len == 1 && !gs->stroke_is_pat) {
        double rx0, ry0, rx1, ry1;
        if (bp_detect_axis_rect(path->pts + path->subs[0].start,
                                path->subs[0].count, path->subs[0].closed,
                                &rx0, &ry0, &rx1, &ry1)) {
            double ox0 = rx0 - hw, oy0 = ry0 - hw;
            double ox1 = rx1 + hw, oy1 = ry1 + hw;
            double ix0 = rx0 + hw, iy0 = ry0 + hw;
            double ix1 = rx1 - hw, iy1 = ry1 - hw;
            if (ix0 >= ix1 || iy0 >= iy1) {
                bp_pat_op op;
                memset(&op, 0, sizeof(op));
                op.kind = BP_PAT_OP_RECT_FILL;
                op.x0 = ox0; op.y0 = oy0; op.x1 = ox1; op.y1 = oy1;
                memcpy(op.rgb, gs->stroke_rgb, sizeof(op.rgb));
                bp_pat_node_push_op(node, arena, &op);
            } else {
                /* Split stroked rect into 4 disjoint filled border strips */
                double strips[4][4] = {
                    {ox0, oy0, ox1, iy0},
                    {ox0, iy1, ox1, oy1},
                    {ox0, iy0, ix0, iy1},
                    {ix1, iy0, ox1, iy1}
                };
                for (int k = 0; k < 4; k++) {
                    bp_pat_op op;
                    memset(&op, 0, sizeof(op));
                    op.kind = BP_PAT_OP_RECT_FILL;
                    op.x0 = strips[k][0]; op.y0 = strips[k][1];
                    op.x1 = strips[k][2]; op.y1 = strips[k][3];
                    memcpy(op.rgb, gs->stroke_rgb, sizeof(op.rgb));
                    bp_pat_node_push_op(node, arena, &op);
                }
            }
            return;
        }
    }

    node->all_rects = false;
    bp_pat_op op;
    memset(&op, 0, sizeof(op));
    op.kind = BP_PAT_OP_POLY_STROKE;
    op.hw = hw;
    op.n_pts = path->pt_len;
    op.n_subs = path->sub_len;
    op.pts = (bp_pt *)bp_arena_alloc(arena, (size_t)path->pt_len * sizeof(bp_pt));
    op.subs = (bp_pat_subpath *)bp_arena_alloc(arena, (size_t)path->sub_len * sizeof(bp_pat_subpath));
    if (!op.pts || !op.subs) return;
    memcpy(op.pts, path->pts, (size_t)path->pt_len * sizeof(bp_pt));
    memcpy(op.subs, path->subs, (size_t)path->sub_len * sizeof(bp_pat_subpath));

    double xmin = op.pts[0].x, xmax = op.pts[0].x;
    double ymin = op.pts[0].y, ymax = op.pts[0].y;
    for (int i = 1; i < op.n_pts; i++) {
        if (op.pts[i].x < xmin) xmin = op.pts[i].x;
        if (op.pts[i].x > xmax) xmax = op.pts[i].x;
        if (op.pts[i].y < ymin) ymin = op.pts[i].y;
        if (op.pts[i].y > ymax) ymax = op.pts[i].y;
    }
    op.x0 = xmin - hw; op.y0 = ymin - hw;
    op.x1 = xmax + hw; op.y1 = ymax + hw;
    memcpy(op.rgb, gs->stroke_rgb, sizeof(op.rgb));
    bp_pat_node_push_op(node, arena, &op);
}

static inline bool bp_pat_point_in_poly(const bp_pat_op *op, double u, double v) {
    int winding = 0;
    for (int s = 0; s < op->n_subs; s++) {
        const bp_pat_subpath sub = op->subs[s];
        int cnt = sub.count;
        if (cnt < 3) continue;
        const bp_pt *pts = op->pts + sub.start;
        double x0 = pts[cnt - 1].x, y0 = pts[cnt - 1].y;
        for (int i = 0; i < cnt; i++) {
            double x1 = pts[i].x, y1 = pts[i].y;
            if (y0 <= v) {
                if (y1 > v) {
                    if ((x1 - x0) * (v - y0) - (u - x0) * (y1 - y0) > 0.0) winding++;
                }
            } else {
                if (y1 <= v) {
                    if ((x1 - x0) * (v - y0) - (u - x0) * (y1 - y0) < 0.0) winding--;
                }
            }
            x0 = x1; y0 = y1;
        }
    }
    return op->even_odd ? ((winding & 1) != 0) : (winding != 0);
}

static inline bool bp_pat_point_in_stroke_poly(const bp_pat_op *op, double u, double v) {
    double hw = op->hw;
    double hw2 = hw * hw;
    for (int s = 0; s < op->n_subs; s++) {
        const bp_pat_subpath sub = op->subs[s];
        int cnt = sub.count;
        if (cnt < 2) continue;
        const bp_pt *pts = op->pts + sub.start;
        int n_edges = sub.closed ? cnt : (cnt - 1);
        for (int i = 0; i < n_edges; i++) {
            int j = (i + 1 == cnt) ? 0 : (i + 1);
            double x0 = pts[i].x, y0 = pts[i].y;
            double x1 = pts[j].x, y1 = pts[j].y;
            double lo_x = x0 < x1 ? x0 : x1, hi_x = x0 < x1 ? x1 : x0;
            if (u < lo_x - hw || u > hi_x + hw) continue;
            double lo_y = y0 < y1 ? y0 : y1, hi_y = y0 < y1 ? y1 : y0;
            if (v < lo_y - hw || v > hi_y + hw) continue;
            double dx = x1 - x0, dy = y1 - y0;
            double len2 = dx * dx + dy * dy;
            double t = len2 > 1e-30 ? ((u - x0) * dx + (v - y0) * dy) / len2 : 0.0;
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            double px = x0 + t * dx - u;
            double py = y0 + t * dy - v;
            if (px * px + py * py <= hw2) return true;
        }
    }
    return false;
}

static inline bool bp_pat_op_hits(const bp_pat_op *op, double u, double v) {
    if (u < op->x0 || u > op->x1 || v < op->y0 || v > op->y1) return false;
    switch (op->kind) {
        case BP_PAT_OP_RECT_FILL:
        case BP_PAT_OP_RECT_PAT:
            return true;
        case BP_PAT_OP_RECT_STROKE:
            if (op->ix0 < op->ix1 && op->iy0 < op->iy1) {
                if (u > op->ix0 && u < op->ix1 && v > op->iy0 && v < op->iy1) return false;
            }
            return true;
        case BP_PAT_OP_POLY_FILL:
        case BP_PAT_OP_POLY_PAT:
            return bp_pat_point_in_poly(op, u, v);
        case BP_PAT_OP_POLY_STROKE:
            return bp_pat_point_in_stroke_poly(op, u, v);
    }
    return false;
}

static void bp_pat_eval_point_in_cell(const bp_pat_node *node, double u, double v,
                                      float *out_pm_rgb, float *out_a) {
    float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;
    for (int i = node->n_ops - 1; i >= 0; i--) {
        const bp_pat_op *op = &node->ops[i];
        if (!bp_pat_op_hits(op, u, v)) continue;
        float rem = 1.0f - acc_a;
        if (op->kind == BP_PAT_OP_RECT_PAT || op->kind == BP_PAT_OP_POLY_PAT) {
            const bp_pat_node *ch = op->child;
            float ca = ch->mean_a;
            acc_r += rem * ch->mean_rgb[0] * ca;
            acc_g += rem * ch->mean_rgb[1] * ca;
            acc_b += rem * ch->mean_rgb[2] * ca;
            acc_a += rem * ca;
            if (acc_a >= 0.99999f) { acc_a = 1.0f; break; }
        } else {
            acc_r += rem * op->rgb[0];
            acc_g += rem * op->rgb[1];
            acc_b += rem * op->rgb[2];
            acc_a = 1.0f;
            break;
        }
    }
    out_pm_rgb[0] = acc_r;
    out_pm_rgb[1] = acc_g;
    out_pm_rgb[2] = acc_b;
    *out_a = acc_a;
}

static int bp_cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static int bp_dedup_coords(double *arr, int n, double eps) {
    if (n <= 0) return 0;
    qsort(arr, (size_t)n, sizeof(double), bp_cmp_double);
    int out = 1;
    for (int i = 1; i < n; i++) {
        if (arr[i] - arr[out - 1] > eps) {
            arr[out++] = arr[i];
        }
    }
    return out;
}

static void bp_pat_compute_mean(bp_pat_node *node) {
    const double cx0 = node->bx0;
    const double cy0 = node->by0;
    const double cx1 = cx0 + node->xstep;
    const double cy1 = cy0 + node->ystep;
    const double cell_area = node->xstep * node->ystep;
    if (cell_area <= 1e-30 || node->n_ops == 0) {
        node->mean_rgb[0] = 0.0f;
        node->mean_rgb[1] = 0.0f;
        node->mean_rgb[2] = 0.0f;
        node->mean_a = 0.0f;
        node->has_transparency = true;
        return;
    }

    bool used_exact = false;
    if (node->all_rects && node->ops_within_cell && node->n_ops <= 200) {
        int max_c = 2 + node->n_ops * 4;
        double *xs = (double *)malloc((size_t)max_c * sizeof(double));
        double *ys = (double *)malloc((size_t)max_c * sizeof(double));
        if (xs && ys) {
            int nx = 0, ny = 0;
            xs[nx++] = cx0; xs[nx++] = cx1;
            ys[ny++] = cy0; ys[ny++] = cy1;
            for (int i = 0; i < node->n_ops; i++) {
                const bp_pat_op *op = &node->ops[i];
                double ax0 = bp_clampd(op->x0, cx0, cx1);
                double ax1 = bp_clampd(op->x1, cx0, cx1);
                double ay0 = bp_clampd(op->y0, cy0, cy1);
                double ay1 = bp_clampd(op->y1, cy0, cy1);
                xs[nx++] = ax0; xs[nx++] = ax1;
                ys[ny++] = ay0; ys[ny++] = ay1;
                if (op->kind == BP_PAT_OP_RECT_STROKE && op->ix0 < op->ix1 && op->iy0 < op->iy1) {
                    xs[nx++] = bp_clampd(op->ix0, cx0, cx1);
                    xs[nx++] = bp_clampd(op->ix1, cx0, cx1);
                    ys[ny++] = bp_clampd(op->iy0, cy0, cy1);
                    ys[ny++] = bp_clampd(op->iy1, cy0, cy1);
                }
            }
            nx = bp_dedup_coords(xs, nx, 1e-12 * node->xstep);
            ny = bp_dedup_coords(ys, ny, 1e-12 * node->ystep);

            if ((size_t)(nx - 1) * (size_t)(ny - 1) <= 250000u) {
                double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0;
                for (int j = 0; j < ny - 1; j++) {
                    double dy = ys[j + 1] - ys[j];
                    double my = 0.5 * (ys[j] + ys[j + 1]);
                    for (int i = 0; i < nx - 1; i++) {
                        double dx = xs[i + 1] - xs[i];
                        double mx = 0.5 * (xs[i] + xs[i + 1]);
                        double area = dx * dy;
                        float pm[3], a;
                        bp_pat_eval_point_in_cell(node, mx, my, pm, &a);
                        sum_r += area * (double)pm[0];
                        sum_g += area * (double)pm[1];
                        sum_b += area * (double)pm[2];
                        sum_a += area * (double)a;
                    }
                }
                double inv_area = 1.0 / cell_area;
                float ma = bp_clampf((float)(sum_a * inv_area), 0.0f, 1.0f);
                node->mean_a = ma;
                if (ma > 1e-6f) {
                    node->mean_rgb[0] = bp_clampf((float)(sum_r * inv_area) / ma, 0.0f, 1.0f);
                    node->mean_rgb[1] = bp_clampf((float)(sum_g * inv_area) / ma, 0.0f, 1.0f);
                    node->mean_rgb[2] = bp_clampf((float)(sum_b * inv_area) / ma, 0.0f, 1.0f);
                }
                node->has_transparency = (ma < 0.9999f);
                used_exact = true;
            }
        }
        free(xs);
        free(ys);
    }

    if (!used_exact) {
        const int N = 100;
        double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0;
        for (int j = 0; j < N; j++) {
            double my = cy0 + ((double)j + 0.5) * (node->ystep / (double)N);
            if (my > node->by1) continue;
            for (int i = 0; i < N; i++) {
                double mx = cx0 + ((double)i + 0.5) * (node->xstep / (double)N);
                if (mx > node->bx1) continue;
                float pm[3], a;
                bp_pat_eval_point_in_cell(node, mx, my, pm, &a);
                sum_r += (double)pm[0];
                sum_g += (double)pm[1];
                sum_b += (double)pm[2];
                sum_a += (double)a;
            }
        }
        double inv_n2 = 1.0 / (double)(N * N);
        float ma = bp_clampf((float)(sum_a * inv_n2), 0.0f, 1.0f);
        node->mean_a = ma;
        if (ma > 1e-6f) {
            node->mean_rgb[0] = bp_clampf((float)(sum_r * inv_n2) / ma, 0.0f, 1.0f);
            node->mean_rgb[1] = bp_clampf((float)(sum_g * inv_n2) / ma, 0.0f, 1.0f);
            node->mean_rgb[2] = bp_clampf((float)(sum_b * inv_n2) / ma, 0.0f, 1.0f);
        }
        node->has_transparency = (ma < 0.9999f);
    }
}

static bp_pat_node *bp_parse_pattern_node(bp_doc *doc, bp_arena *arena, const bp_val *pat_stm,
                                          bp_pat_cache *cache, int depth) {
    if (depth > 128) return NULL;
    bp_val *resolved = bp_resolve(doc, arena, (bp_val *)pat_stm);
    if (!resolved || resolved->type != BP_VAL_STREAM) return NULL;

    int obj_num = resolved->u.stream.obj_num;
    bp_pat_node *cached = bp_pat_cache_find(cache, obj_num);
    if (cached) {
        if (cached->computing) return NULL;
        return cached;
    }

    bp_val *dict = resolved->u.stream.dict;
    if (!dict || dict->type != BP_VAL_DICT) return NULL;

    int pat_type = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "PatternType"), 1);
    if (pat_type != 1) return NULL;

    double bbox[4] = {0.0, 0.0, 1.0, 1.0};
    bp_val *bbox_val = bp_dict_get_resolved(doc, arena, dict, "BBox");
    if (bbox_val) {
        bp_read_rect(doc, arena, bbox_val, bbox);
        if (bbox[0] > bbox[2]) { double t = bbox[0]; bbox[0] = bbox[2]; bbox[2] = t; }
        if (bbox[1] > bbox[3]) { double t = bbox[1]; bbox[1] = bbox[3]; bbox[3] = t; }
    }

    double xstep = fabs(bp_val_num(bp_dict_get_resolved(doc, arena, dict, "XStep"), bbox[2] - bbox[0]));
    double ystep = fabs(bp_val_num(bp_dict_get_resolved(doc, arena, dict, "YStep"), bbox[3] - bbox[1]));
    if (xstep <= 1e-30) xstep = fabs(bbox[2] - bbox[0]);
    if (ystep <= 1e-30) ystep = fabs(bbox[3] - bbox[1]);
    if (xstep <= 1e-30 || ystep <= 1e-30) return NULL;

    bp_mat mat = bp_mat_identity();
    bp_val *mat_val = bp_dict_get_resolved(doc, arena, dict, "Matrix");
    if (mat_val) bp_read_matrix(doc, arena, mat_val, &mat);

    /* Uncolored tiling patterns (PaintType 2) need the general content-stream renderer */
    int paint_type = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "PaintType"), 1);
    if (paint_type != 1) return NULL;

    bp_pat_node *node = (bp_pat_node *)bp_arena_alloc(arena, sizeof(bp_pat_node));
    if (!node) return NULL;
    memset(node, 0, sizeof(*node));
    node->obj_num = obj_num;
    node->bx0 = bbox[0]; node->by0 = bbox[1];
    node->bx1 = bbox[2]; node->by1 = bbox[3];
    node->xstep = xstep;
    node->ystep = ystep;
    node->inv_xstep = 1.0 / xstep;
    node->inv_ystep = 1.0 / ystep;
    node->cell_x1 = bbox[0] + xstep;
    node->cell_y1 = bbox[1] + ystep;
    /* Switch to the analytical cell mean only once a screen pixel spans six pattern
     * periods.  The 16x16 sub-pixel grid can resolve periods down to 2/16 pixel
     * (eight periods per pixel), so six keeps a margin below its Nyquist limit. */
    node->cutoff_pstep = 6.0 * (xstep < ystep ? xstep : ystep);
    node->matrix = mat;
    node->has_inv = bp_mat_invert(mat, &node->inv_matrix);
    node->all_rects = true;
    node->ops_within_cell = true;
    node->computing = true;

    bp_pat_cache_add(cache, arena, node);

    bp_val *res = bp_dict_get_resolved(doc, arena, dict, "Resources");
    bp_val *pat_res = res ? bp_dict_get_resolved(doc, arena, res, "Pattern") : NULL;
    bp_val *cs_res = res ? bp_dict_get_resolved(doc, arena, res, "ColorSpace") : NULL;

    size_t stm_len = 0;
    uint8_t *stm_data = bp_decode_stream(doc, arena, resolved, &stm_len);
    bool unsupported_op = false;
    if (stm_data) {
        bp_pat_gstate gs_stack[64];
        int gs_top = 0;
        memset(&gs_stack[0], 0, sizeof(gs_stack[0]));
        gs_stack[0].ctm = bp_mat_identity();
        gs_stack[0].line_width = 1.0;

        bp_pat_operand ops[64];
        int n_ops = 0;
        bool in_array = false;
        int arr_start = 0;

        bp_pat_path path;
        memset(&path, 0, sizeof(path));

        size_t pos = 0;
        for (;;) {
            bp_tok tok = bp_next_tok(stm_data, stm_len, &pos);
            if (tok.kind == BP_TOK_EOF) break;
            if (tok.kind == BP_TOK_NUM) {
                if (n_ops < 64) {
                    ops[n_ops].is_name = false;
                    ops[n_ops].num = tok.num;
                    n_ops++;
                }
                continue;
            }
            if (tok.kind == BP_TOK_NAME) {
                if (n_ops < 64) {
                    ops[n_ops].is_name = true;
                    memcpy(ops[n_ops].name, tok.text, sizeof(ops[n_ops].name));
                    n_ops++;
                }
                continue;
            }
            if (tok.kind == BP_TOK_ARRAY_START) {
                in_array = true;
                arr_start = n_ops;
                continue;
            }
            if (tok.kind == BP_TOK_ARRAY_END) {
                if (in_array && arr_start < n_ops) {
                    /* Keep only the base name if [/Pattern /DeviceRGB] */
                    ops[arr_start] = ops[arr_start];
                    n_ops = arr_start + 1;
                }
                in_array = false;
                continue;
            }
            if (tok.kind != BP_TOK_OP) continue;

            bp_pat_gstate *gs = &gs_stack[gs_top];
            const char *kw = tok.text;

            if (strcmp(kw, "q") == 0) {
                if (gs_top < 63) {
                    gs_stack[gs_top + 1] = gs_stack[gs_top];
                    gs_top++;
                }
            } else if (strcmp(kw, "Q") == 0) {
                if (gs_top > 0) gs_top--;
            } else if (strcmp(kw, "cm") == 0 && n_ops >= 6) {
                bp_mat m = {
                    ops[n_ops - 6].num, ops[n_ops - 5].num,
                    ops[n_ops - 4].num, ops[n_ops - 3].num,
                    ops[n_ops - 2].num, ops[n_ops - 1].num
                };
                gs->ctm = bp_mat_mul(m, gs->ctm);
            } else if (strcmp(kw, "w") == 0 && n_ops >= 1) {
                gs->line_width = ops[n_ops - 1].num;
            } else if (strcmp(kw, "rg") == 0 && n_ops >= 3) {
                gs->fill_rgb[0] = bp_clampf((float)ops[n_ops - 3].num, 0.0f, 1.0f);
                gs->fill_rgb[1] = bp_clampf((float)ops[n_ops - 2].num, 0.0f, 1.0f);
                gs->fill_rgb[2] = bp_clampf((float)ops[n_ops - 1].num, 0.0f, 1.0f);
                gs->fill_is_pat = false;
                gs->fill_cs = 1;
            } else if (strcmp(kw, "RG") == 0 && n_ops >= 3) {
                gs->stroke_rgb[0] = bp_clampf((float)ops[n_ops - 3].num, 0.0f, 1.0f);
                gs->stroke_rgb[1] = bp_clampf((float)ops[n_ops - 2].num, 0.0f, 1.0f);
                gs->stroke_rgb[2] = bp_clampf((float)ops[n_ops - 1].num, 0.0f, 1.0f);
                gs->stroke_is_pat = false;
                gs->stroke_cs = 1;
            } else if (strcmp(kw, "g") == 0 && n_ops >= 1) {
                float v = bp_clampf((float)ops[n_ops - 1].num, 0.0f, 1.0f);
                gs->fill_rgb[0] = v; gs->fill_rgb[1] = v; gs->fill_rgb[2] = v;
                gs->fill_is_pat = false;
                gs->fill_cs = 0;
            } else if (strcmp(kw, "G") == 0 && n_ops >= 1) {
                float v = bp_clampf((float)ops[n_ops - 1].num, 0.0f, 1.0f);
                gs->stroke_rgb[0] = v; gs->stroke_rgb[1] = v; gs->stroke_rgb[2] = v;
                gs->stroke_is_pat = false;
                gs->stroke_cs = 0;
            } else if (strcmp(kw, "k") == 0 && n_ops >= 4) {
                double c[4] = {ops[n_ops-4].num, ops[n_ops-3].num, ops[n_ops-2].num, ops[n_ops-1].num};
                bp_basic_to_rgb(BP_CS_CMYK, c, &gs->fill_rgb[0], &gs->fill_rgb[1], &gs->fill_rgb[2]);
                gs->fill_is_pat = false;
                gs->fill_cs = 2;
            } else if (strcmp(kw, "K") == 0 && n_ops >= 4) {
                double c[4] = {ops[n_ops-4].num, ops[n_ops-3].num, ops[n_ops-2].num, ops[n_ops-1].num};
                bp_basic_to_rgb(BP_CS_CMYK, c, &gs->stroke_rgb[0], &gs->stroke_rgb[1], &gs->stroke_rgb[2]);
                gs->stroke_is_pat = false;
                gs->stroke_cs = 2;
            } else if (strcmp(kw, "cs") == 0 && n_ops >= 1 && ops[n_ops - 1].is_name) {
                const char *nm = ops[n_ops - 1].name;
                gs->fill_cs_val = NULL;
                if (strcmp(nm, "DeviceGray") == 0) gs->fill_cs = 0;
                else if (strcmp(nm, "DeviceRGB") == 0) gs->fill_cs = 1;
                else if (strcmp(nm, "DeviceCMYK") == 0) gs->fill_cs = 2;
                else if (cs_res) {
                    bp_val *cv = bp_dict_get_resolved(doc, arena, cs_res, nm);
                    if (cv) { gs->fill_cs = 3; gs->fill_cs_val = cv; }
                }
            } else if (strcmp(kw, "CS") == 0 && n_ops >= 1 && ops[n_ops - 1].is_name) {
                const char *nm = ops[n_ops - 1].name;
                gs->stroke_cs_val = NULL;
                if (strcmp(nm, "DeviceGray") == 0) gs->stroke_cs = 0;
                else if (strcmp(nm, "DeviceRGB") == 0) gs->stroke_cs = 1;
                else if (strcmp(nm, "DeviceCMYK") == 0) gs->stroke_cs = 2;
                else if (cs_res) {
                    bp_val *cv = bp_dict_get_resolved(doc, arena, cs_res, nm);
                    if (cv) { gs->stroke_cs = 3; gs->stroke_cs_val = cv; }
                }
            } else if ((strcmp(kw, "scn") == 0 || strcmp(kw, "sc") == 0) && n_ops >= 1) {
                if (ops[n_ops - 1].is_name && pat_res) {
                    bp_val *child_stm = bp_dict_get_resolved(doc, arena, pat_res, ops[n_ops - 1].name);
                    gs->fill_pat = child_stm ? bp_parse_pattern_node(doc, arena, child_stm, cache, depth + 1) : NULL;
                    gs->fill_is_pat = (gs->fill_pat != NULL);
                } else {
                    if (gs->fill_cs == 3 && gs->fill_cs_val) {
                        bp_cs_info csi;
                        if (bp_cs_init(doc, arena, gs->fill_cs_val, &csi) && csi.n_comps > 0 && csi.n_comps <= BP_MAX_CS_COMPS) {
                            double c[BP_MAX_CS_COMPS] = {0};
                            int nc = csi.n_comps <= n_ops ? csi.n_comps : n_ops;
                            for (int k = 0; k < nc; k++) c[k] = ops[n_ops - nc + k].num;
                            bp_cs_to_rgb(&csi, c, &gs->fill_rgb[0], &gs->fill_rgb[1], &gs->fill_rgb[2]);
                        }
                        bp_cs_destroy(&csi);
                    } else if (n_ops >= 4 && gs->fill_cs == 2) {
                        double c[4] = {ops[n_ops-4].num, ops[n_ops-3].num, ops[n_ops-2].num, ops[n_ops-1].num};
                        bp_basic_to_rgb(BP_CS_CMYK, c, &gs->fill_rgb[0], &gs->fill_rgb[1], &gs->fill_rgb[2]);
                    } else if (n_ops >= 3 && gs->fill_cs == 1) {
                        gs->fill_rgb[0] = bp_clampf((float)ops[n_ops - 3].num, 0.0f, 1.0f);
                        gs->fill_rgb[1] = bp_clampf((float)ops[n_ops - 2].num, 0.0f, 1.0f);
                        gs->fill_rgb[2] = bp_clampf((float)ops[n_ops - 1].num, 0.0f, 1.0f);
                    } else {
                        float v = bp_clampf((float)ops[n_ops - 1].num, 0.0f, 1.0f);
                        gs->fill_rgb[0] = v; gs->fill_rgb[1] = v; gs->fill_rgb[2] = v;
                    }
                    gs->fill_is_pat = false;
                }
            } else if ((strcmp(kw, "SCN") == 0 || strcmp(kw, "SC") == 0) && n_ops >= 1) {
                if (ops[n_ops - 1].is_name && pat_res) {
                    bp_val *child_stm = bp_dict_get_resolved(doc, arena, pat_res, ops[n_ops - 1].name);
                    gs->stroke_pat = child_stm ? bp_parse_pattern_node(doc, arena, child_stm, cache, depth + 1) : NULL;
                    gs->stroke_is_pat = (gs->stroke_pat != NULL);
                } else {
                    if (gs->stroke_cs == 3 && gs->stroke_cs_val) {
                        bp_cs_info csi;
                        if (bp_cs_init(doc, arena, gs->stroke_cs_val, &csi) && csi.n_comps > 0 && csi.n_comps <= BP_MAX_CS_COMPS) {
                            double c[BP_MAX_CS_COMPS] = {0};
                            int nc = csi.n_comps <= n_ops ? csi.n_comps : n_ops;
                            for (int k = 0; k < nc; k++) c[k] = ops[n_ops - nc + k].num;
                            bp_cs_to_rgb(&csi, c, &gs->stroke_rgb[0], &gs->stroke_rgb[1], &gs->stroke_rgb[2]);
                        }
                        bp_cs_destroy(&csi);
                    } else if (n_ops >= 4 && gs->stroke_cs == 2) {
                        double c[4] = {ops[n_ops-4].num, ops[n_ops-3].num, ops[n_ops-2].num, ops[n_ops-1].num};
                        bp_basic_to_rgb(BP_CS_CMYK, c, &gs->stroke_rgb[0], &gs->stroke_rgb[1], &gs->stroke_rgb[2]);
                    } else if (n_ops >= 3 && gs->stroke_cs == 1) {
                        gs->stroke_rgb[0] = bp_clampf((float)ops[n_ops - 3].num, 0.0f, 1.0f);
                        gs->stroke_rgb[1] = bp_clampf((float)ops[n_ops - 2].num, 0.0f, 1.0f);
                        gs->stroke_rgb[2] = bp_clampf((float)ops[n_ops - 1].num, 0.0f, 1.0f);
                    } else {
                        float v = bp_clampf((float)ops[n_ops - 1].num, 0.0f, 1.0f);
                        gs->stroke_rgb[0] = v; gs->stroke_rgb[1] = v; gs->stroke_rgb[2] = v;
                    }
                    gs->stroke_is_pat = false;
                }
            } else if (strcmp(kw, "m") == 0 && n_ops >= 2) {
                double x, y;
                bp_mat_apply(gs->ctm, ops[n_ops - 2].num, ops[n_ops - 1].num, &x, &y);
                bp_pp_move(&path, x, y);
            } else if (strcmp(kw, "l") == 0 && n_ops >= 2) {
                double x, y;
                bp_mat_apply(gs->ctm, ops[n_ops - 2].num, ops[n_ops - 1].num, &x, &y);
                bp_pp_line(&path, x, y);
            } else if (strcmp(kw, "c") == 0 && n_ops >= 6 && path.has_cur) {
                double x1, y1, x2, y2, x3, y3;
                bp_mat_apply(gs->ctm, ops[n_ops - 6].num, ops[n_ops - 5].num, &x1, &y1);
                bp_mat_apply(gs->ctm, ops[n_ops - 4].num, ops[n_ops - 3].num, &x2, &y2);
                bp_mat_apply(gs->ctm, ops[n_ops - 2].num, ops[n_ops - 1].num, &x3, &y3);
                double tol = 1e-3 * fmax(xstep, ystep);
                bp_pp_cubic_rec(&path, path.cur_x, path.cur_y, x1, y1, x2, y2, x3, y3, tol * tol, 0);
            } else if (strcmp(kw, "v") == 0 && n_ops >= 4 && path.has_cur) {
                double x2, y2, x3, y3;
                bp_mat_apply(gs->ctm, ops[n_ops - 4].num, ops[n_ops - 3].num, &x2, &y2);
                bp_mat_apply(gs->ctm, ops[n_ops - 2].num, ops[n_ops - 1].num, &x3, &y3);
                double tol = 1e-3 * fmax(xstep, ystep);
                bp_pp_cubic_rec(&path, path.cur_x, path.cur_y, path.cur_x, path.cur_y, x2, y2, x3, y3, tol * tol, 0);
            } else if (strcmp(kw, "y") == 0 && n_ops >= 4 && path.has_cur) {
                double x1, y1, x3, y3;
                bp_mat_apply(gs->ctm, ops[n_ops - 4].num, ops[n_ops - 3].num, &x1, &y1);
                bp_mat_apply(gs->ctm, ops[n_ops - 2].num, ops[n_ops - 1].num, &x3, &y3);
                double tol = 1e-3 * fmax(xstep, ystep);
                bp_pp_cubic_rec(&path, path.cur_x, path.cur_y, x1, y1, x3, y3, x3, y3, tol * tol, 0);
            } else if (strcmp(kw, "h") == 0) {
                bp_pp_close(&path);
            } else if (strcmp(kw, "re") == 0 && n_ops >= 4) {
                double x = ops[n_ops - 4].num, y = ops[n_ops - 3].num;
                double rw = ops[n_ops - 2].num, rh = ops[n_ops - 1].num;
                double px, py;
                bp_mat_apply(gs->ctm, x, y, &px, &py); bp_pp_move(&path, px, py);
                bp_mat_apply(gs->ctm, x + rw, y, &px, &py); bp_pp_line(&path, px, py);
                bp_mat_apply(gs->ctm, x + rw, y + rh, &px, &py); bp_pp_line(&path, px, py);
                bp_mat_apply(gs->ctm, x, y + rh, &px, &py); bp_pp_line(&path, px, py);
                bp_pp_close(&path);
            } else if (strcmp(kw, "f") == 0 || strcmp(kw, "F") == 0 || strcmp(kw, "f*") == 0) {
                bp_emit_pat_fill(node, arena, &path, gs, kw[1] == '*');
                bp_pp_reset(&path);
            } else if (strcmp(kw, "S") == 0) {
                bp_emit_pat_stroke(node, arena, &path, gs);
                bp_pp_reset(&path);
            } else if (strcmp(kw, "s") == 0) {
                bp_pp_close(&path);
                bp_emit_pat_stroke(node, arena, &path, gs);
                bp_pp_reset(&path);
            } else if (strcmp(kw, "B") == 0 || strcmp(kw, "B*") == 0) {
                bp_emit_pat_fill(node, arena, &path, gs, kw[1] == '*');
                bp_emit_pat_stroke(node, arena, &path, gs);
                bp_pp_reset(&path);
            } else if (strcmp(kw, "b") == 0 || strcmp(kw, "b*") == 0) {
                bp_pp_close(&path);
                bp_emit_pat_fill(node, arena, &path, gs, kw[1] == '*');
                bp_emit_pat_stroke(node, arena, &path, gs);
                bp_pp_reset(&path);
            } else if (strcmp(kw, "n") == 0) {
                bp_pp_reset(&path);
            } else if (strcmp(kw, "Do") == 0 || strcmp(kw, "sh") == 0 ||
                       strcmp(kw, "BI") == 0 || strcmp(kw, "BT") == 0 ||
                       strcmp(kw, "W") == 0 || strcmp(kw, "W*") == 0 ||
                       strcmp(kw, "gs") == 0) {
                unsupported_op = true;
                break;
            }

            n_ops = 0;
        }

        bp_pp_free(&path);
        free(stm_data);
    }

    if (unsupported_op) return NULL;

    if (node->bx1 > node->bx0 + node->xstep + 1e-6 ||
        node->by1 > node->by0 + node->ystep + 1e-6) {
        node->ops_within_cell = false;
    } else {
        for (int i = 0; i < node->n_ops; i++) {
            const bp_pat_op *op = &node->ops[i];
            if (op->x0 < node->bx0 - 1e-6 || op->x1 > node->bx0 + node->xstep + 1e-6 ||
                op->y0 < node->by0 - 1e-6 || op->y1 > node->by0 + node->ystep + 1e-6) {
                node->ops_within_cell = false;
                break;
            }
        }
    }

    /* Overlapping cells (BBox > XStep/YStep) need ordered cell compositing */
    if (!node->ops_within_cell) return NULL;

    bp_pat_compute_mean(node);

    if (node->has_inv) {
        bp_mat im = node->inv_matrix;
        double s1 = im.a * im.a + im.b * im.b;
        double s2 = im.c * im.c + im.d * im.d;
        double dot = im.a * im.c + im.b * im.d;
        if (s1 > 0.0 && fabs(s1 - s2) <= 1e-8 * (s1 + s2) && fabs(dot) <= 1e-8 * (s1 + s2)) {
            node->is_similarity = true;
            node->inv_scale = sqrt(s1);
        }
    }

    if (node->all_rects && node->ops_within_cell && node->n_ops > 0) {
        bp_pat_frect *fr = (bp_pat_frect *)bp_arena_alloc(arena, (size_t)node->n_ops * sizeof(bp_pat_frect));
        if (fr) {
            bool st = !node->has_transparency;
            for (int i = 0; i < node->n_ops; i++) {
                const bp_pat_op *op = &node->ops[i];
                fr[i].x0 = op->x0; fr[i].y0 = op->y0;
                fr[i].x1 = op->x1; fr[i].y1 = op->y1;
                if (op->kind == BP_PAT_OP_RECT_PAT) {
                    fr[i].child = op->child;
                    fr[i].r = 0.0f; fr[i].g = 0.0f; fr[i].b = 0.0f;
                    if (!op->child || !op->child->has_inv || !op->child->is_similarity || !op->child->sim_tree) {
                        st = false;
                    }
                } else {
                    fr[i].child = NULL;
                    fr[i].r = op->rgb[0];
                    fr[i].g = op->rgb[1];
                    fr[i].b = op->rgb[2];
                }
            }
            node->frects = fr;
            node->n_frects = node->n_ops;
            node->sim_tree = st;
        }
    }

    bp_pat_build_cell_lut(node, arena, cache);
    node->computing = false;
    return node;
}

/* Build an exact per-unit-square colour cache for a tree whose rectangles all
 * sit on integer coordinates and whose BBox fills the whole pattern cell.
 * Children are only baked in at their mean colour, so the caller uses the
 * cache only once pstep reaches lut_min_pstep. */
static void bp_pat_build_cell_lut(bp_pat_node *node, bp_arena *arena, bp_pat_cache *cache) {
    if (!node->sim_tree || !node->frects || node->n_frects <= 0 || node->n_frects > 254 || node->has_transparency) return;
    double x0 = node->bx0, y0 = node->by0;
    double wf = node->xstep, hf = node->ystep;
    if (fabs(wf - (double)llround(wf)) > 1e-9 || fabs(hf - (double)llround(hf)) > 1e-9) return;
    if (fabs(node->bx1 - (x0 + wf)) > 1e-9 || fabs(node->by1 - (y0 + hf)) > 1e-9) return;
    if (fabs(x0 - (double)llround(x0)) > 1e-9 || fabs(y0 - (double)llround(y0)) > 1e-9) return;
    long long wll = llround(wf), hll = llround(hf);
    if (wll <= 0 || hll <= 0 || wll > 4096 || hll > 4096 || wll * hll > 262144) return;
    int w = (int)wll, h = (int)hll;
    double min_pstep = 0.0;
    for (int i = 0; i < node->n_frects; i++) {
        const bp_pat_frect *r = &node->frects[i];
        if (fabs(r->x0 - (double)llround(r->x0)) > 1e-9 ||
            fabs(r->x1 - (double)llround(r->x1)) > 1e-9 ||
            fabs(r->y0 - (double)llround(r->y0)) > 1e-9 ||
            fabs(r->y1 - (double)llround(r->y1)) > 1e-9) return;
        if (r->x0 < x0 - 1e-9 || r->x1 > x0 + wf + 1e-9 ||
            r->y0 < y0 - 1e-9 || r->y1 > y0 + hf + 1e-9) return;
        if (r->child) {
            if (!(r->child->inv_scale > 0.0)) return;
            double need = r->child->cutoff_pstep / r->child->inv_scale;
            if (need > min_pstep) min_pstep = need;
        }
    }
    size_t lut_bytes = (size_t)w * (size_t)h;
    size_t pal_bytes = (size_t)(node->n_frects + 1) * 4u * sizeof(double);
    if (cache->lut_bytes + lut_bytes + pal_bytes > (size_t)64 * 1024 * 1024) return;
    uint8_t *lut = (uint8_t *)bp_arena_alloc(arena, lut_bytes);
    double *pal = (double *)bp_arena_alloc(arena, pal_bytes);
    if (!lut || !pal) return;
    cache->lut_bytes += lut_bytes + pal_bytes;
    pal[0] = pal[1] = pal[2] = pal[3] = 0.0;
    for (int i = 0; i < node->n_frects; i++) {
        const bp_pat_frect *r = &node->frects[i];
        double *pc = &pal[(size_t)(i + 1) * 4u];
        if (r->child) {
            pc[0] = (double)r->child->mean_rgb[0];
            pc[1] = (double)r->child->mean_rgb[1];
            pc[2] = (double)r->child->mean_rgb[2];
        } else {
            pc[0] = (double)r->r; pc[1] = (double)r->g; pc[2] = (double)r->b;
        }
        pc[3] = 1.0;
    }
    memset(lut, 0, lut_bytes);
    for (int i = 0; i < node->n_frects; i++) {
        const bp_pat_frect *r = &node->frects[i];
        int rx0 = (int)llround(r->x0 - x0);
        int rx1 = (int)llround(r->x1 - x0);
        int ry0 = (int)llround(r->y0 - y0);
        int ry1 = (int)llround(r->y1 - y0);
        if (rx0 < 0) rx0 = 0;
        if (ry0 < 0) ry0 = 0;
        if (rx1 > w) rx1 = w;
        if (ry1 > h) ry1 = h;
        if (rx0 >= rx1 || ry0 >= ry1) continue;
        uint8_t id = (uint8_t)(i + 1);
        size_t span = (size_t)(rx1 - rx0);
        for (int iy = ry0; iy < ry1; iy++) {
            memset(lut + (size_t)iy * (size_t)w + (size_t)rx0, id, span);
        }
    }
    node->cell_lut = lut;
    node->lut_pal = pal;
    node->lut_w = w;
    node->lut_h = h;
    node->lut_min_pstep = min_pstep;
}

static inline double bp_wrap_cell(double u, double bx0, double cell_max,
                                  double period, double inv_period) {
    /* Fast path preserves full precision near 0 (critical for extreme 10^20 zoom!) */
    if (u >= bx0 && u < cell_max) return u;
    double k = floor((u - bx0) * inv_period);
    double r = u - k * period;
    if (r < bx0) r += period;
    if (r >= cell_max) r -= period;
    return r;
}

static inline bool bp_box_inside_rect(double bx0, double by0, double bx1, double by1,
                                      double rx0, double ry0, double rx1, double ry1) {
    return bx0 >= rx0 && bx1 <= rx1 && by0 >= ry0 && by1 <= ry1;
}

static inline bool bp_box_inside_op(const bp_pat_op *op, double bx0, double by0, double bx1, double by1) {
    switch (op->kind) {
        case BP_PAT_OP_RECT_FILL:
        case BP_PAT_OP_RECT_PAT:
            return bp_box_inside_rect(bx0, by0, bx1, by1, op->x0, op->y0, op->x1, op->y1);
        case BP_PAT_OP_RECT_STROKE:
            if (!bp_box_inside_rect(bx0, by0, bx1, by1, op->x0, op->y0, op->x1, op->y1)) return false;
            if (op->ix0 >= op->ix1 || op->iy0 >= op->iy1) return true;
            /* Strictly inside one of the 4 border strips */
            return (bx1 <= op->ix0) || (bx0 >= op->ix1) || (by1 <= op->iy0) || (by0 >= op->iy1);
        default:
            return false;
    }
}

static inline bool bp_pat_eval_sim_uniform(const bp_pat_node *p,
                                           double u, double v,
                                           double ux, double uy,
                                           double vx, double vy,
                                           double pstep,
                                           double hx, double hy, double rad,
                                           const bp_pat_node **deep_pat_out,
                                           double *deep_u, double *deep_v,
                                           double *deep_ux, double *deep_uy,
                                           double *deep_vx, double *deep_vy,
                                           double *deep_pstep,
                                           float *out_pm_rgb, float *out_a) {
    for (int depth = 0; depth < 128; depth++) {
        if (pstep >= p->cutoff_pstep) {
            out_pm_rgb[0] = p->mean_rgb[0];
            out_pm_rgb[1] = p->mean_rgb[1];
            out_pm_rgb[2] = p->mean_rgb[2];
            *out_a = 1.0f;
            return true;
        }

        double wu = bp_wrap_cell(u, p->bx0, p->cell_x1, p->xstep, p->inv_xstep);
        double wv = bp_wrap_cell(v, p->by0, p->cell_y1, p->ystep, p->inv_ystep);

        double bx = hx < rad ? hx : rad;
        double by = hy < rad ? hy : rad;
        double vx0 = wu - bx, vx1 = wu + bx;
        double vy0 = wv - by, vy1 = wv + by;
        if (vx0 <= p->bx0 || vx1 >= p->cell_x1 ||
            vy0 <= p->by0 || vy1 >= p->cell_y1 ||
            vx1 > p->bx1 || vy1 > p->by1) {
            *deep_pat_out = p;
            *deep_u = u; *deep_v = v;
            *deep_ux = ux; *deep_uy = uy;
            *deep_vx = vx; *deep_vy = vy;
            *deep_pstep = pstep;
            return false;
        }

        bool descended = false;
        const bp_pat_frect *rects = p->frects;
        for (int i = p->n_frects - 1; i >= 0; i--) {
            const bp_pat_frect *r = &rects[i];
            if (vx1 < r->x0 || vx0 > r->x1 || vy1 < r->y0 || vy0 > r->y1) continue;
            if (vx0 >= r->x0 && vx1 <= r->x1 && vy0 >= r->y0 && vy1 <= r->y1) {
                if (!r->child) {
                    out_pm_rgb[0] = r->r;
                    out_pm_rgb[1] = r->g;
                    out_pm_rgb[2] = r->b;
                    *out_a = 1.0f;
                    return true;
                }
                const bp_pat_node *ch = r->child;
                double next_pstep = pstep * ch->inv_scale;
                if (next_pstep >= ch->cutoff_pstep) {
                    out_pm_rgb[0] = ch->mean_rgb[0];
                    out_pm_rgb[1] = ch->mean_rgb[1];
                    out_pm_rgb[2] = ch->mean_rgb[2];
                    *out_a = 1.0f;
                    return true;
                }
                bp_mat im = ch->inv_matrix;
                u = im.a * wu + im.c * wv + im.e;
                v = im.b * wu + im.d * wv + im.f;
                double nux = im.a * ux + im.c * uy;
                double nuy = im.b * ux + im.d * uy;
                double nvx = im.a * vx + im.c * vy;
                double nvy = im.b * vx + im.d * vy;
                ux = nux; uy = nuy; vx = nvx; vy = nvy;
                double nhx = fabs(im.a) * bx + fabs(im.c) * by;
                double nhy = fabs(im.b) * bx + fabs(im.d) * by;
                hx = nhx; hy = nhy;
                pstep = next_pstep;
                rad *= ch->inv_scale;
                p = ch;
                descended = true;
                break;
            }
            *deep_pat_out = p;
            *deep_u = wu; *deep_v = wv;
            *deep_ux = ux; *deep_uy = uy;
            *deep_vx = vx; *deep_vy = vy;
            *deep_pstep = pstep;
            return false;
        }

        if (!descended) {
            out_pm_rgb[0] = 0.0f;
            out_pm_rgb[1] = 0.0f;
            out_pm_rgb[2] = 0.0f;
            *out_a = 0.0f;
            return true;
        }
    }
    *deep_pat_out = p;
    *deep_u = u; *deep_v = v;
    *deep_ux = ux; *deep_uy = uy;
    *deep_vx = vx; *deep_vy = vy;
    *deep_pstep = pstep;
    return false;
}

static inline void bp_pat_eval_sim_rects(const bp_pat_node *p,
                                         double u, double v, double pstep,
                                         float *out_pm_rgb, float *out_a) {
    for (int depth = 0; depth < 128; depth++) {
        if (pstep >= p->cutoff_pstep) {
            out_pm_rgb[0] = p->mean_rgb[0];
            out_pm_rgb[1] = p->mean_rgb[1];
            out_pm_rgb[2] = p->mean_rgb[2];
            *out_a = 1.0f;
            return;
        }

        double wu = bp_wrap_cell(u, p->bx0, p->cell_x1, p->xstep, p->inv_xstep);
        double wv = bp_wrap_cell(v, p->by0, p->cell_y1, p->ystep, p->inv_ystep);
        if (wu > p->bx1 || wv > p->by1) {
            out_pm_rgb[0] = 0.0f; out_pm_rgb[1] = 0.0f; out_pm_rgb[2] = 0.0f;
            *out_a = 0.0f;
            return;
        }

        bool descended = false;
        const bp_pat_frect *rects = p->frects;
        for (int i = p->n_frects - 1; i >= 0; i--) {
            const bp_pat_frect *r = &rects[i];
            if (wu < r->x0 || wu > r->x1 || wv < r->y0 || wv > r->y1) continue;
            if (!r->child) {
                out_pm_rgb[0] = r->r;
                out_pm_rgb[1] = r->g;
                out_pm_rgb[2] = r->b;
                *out_a = 1.0f;
                return;
            }
            const bp_pat_node *ch = r->child;
            double next_pstep = pstep * ch->inv_scale;
            if (next_pstep >= ch->cutoff_pstep) {
                out_pm_rgb[0] = ch->mean_rgb[0];
                out_pm_rgb[1] = ch->mean_rgb[1];
                out_pm_rgb[2] = ch->mean_rgb[2];
                *out_a = 1.0f;
                return;
            }
            bp_mat im = ch->inv_matrix;
            u = im.a * wu + im.c * wv + im.e;
            v = im.b * wu + im.d * wv + im.f;
            pstep = next_pstep;
            p = ch;
            descended = true;
            break;
        }

        if (!descended) {
            out_pm_rgb[0] = 0.0f; out_pm_rgb[1] = 0.0f; out_pm_rgb[2] = 0.0f;
            *out_a = 0.0f;
            return;
        }
    }
    out_pm_rgb[0] = 0.0f; out_pm_rgb[1] = 0.0f; out_pm_rgb[2] = 0.0f;
    *out_a = 0.0f;
}

static inline void bp_pat_eval_sim_rects_nowrap_act(const bp_pat_node *p,
                                                    double wu, double wv, double pstep,
                                                    const bp_pat_frect *const *act, int n_act,
                                                    float *out_pm_rgb, float *out_a) {
    for (int i = 0; i < n_act; i++) {
        const bp_pat_frect *r = act[i];
        if (wu < r->x0 || wu > r->x1 || wv < r->y0 || wv > r->y1) continue;
        if (!r->child) {
            out_pm_rgb[0] = r->r;
            out_pm_rgb[1] = r->g;
            out_pm_rgb[2] = r->b;
            *out_a = 1.0f;
            return;
        }
        const bp_pat_node *ch = r->child;
        double next_pstep = pstep * ch->inv_scale;
        if (next_pstep >= ch->cutoff_pstep) {
            out_pm_rgb[0] = ch->mean_rgb[0];
            out_pm_rgb[1] = ch->mean_rgb[1];
            out_pm_rgb[2] = ch->mean_rgb[2];
            *out_a = 1.0f;
            return;
        }
        bp_mat im = ch->inv_matrix;
        bp_pat_eval_sim_rects(ch, im.a * wu + im.c * wv + im.e,
                              im.b * wu + im.d * wv + im.f,
                              next_pstep, out_pm_rgb, out_a);
        return;
    }
    (void)p;
    out_pm_rgb[0] = 0.0f; out_pm_rgb[1] = 0.0f; out_pm_rgb[2] = 0.0f;
    *out_a = 0.0f;
}

static inline bool bp_pat_eval_uniform_box(const bp_pat_node *p,
                                           double u, double v,
                                           double lux, double luy,
                                           double lvx, double lvy,
                                           double pstep,
                                           double hx, double hy,
                                           float *out_pm_rgb, float *out_a,
                                           const bp_pat_node **out_dp,
                                           double *out_du, double *out_dv,
                                           double *out_dux, double *out_duy,
                                           double *out_dvx, double *out_dvy,
                                           double *out_dpstep) {
    for (int depth = 0; depth < 128; depth++) {
        if (pstep >= p->cutoff_pstep) {
            float ca = p->mean_a;
            out_pm_rgb[0] = p->mean_rgb[0] * ca;
            out_pm_rgb[1] = p->mean_rgb[1] * ca;
            out_pm_rgb[2] = p->mean_rgb[2] * ca;
            *out_a = ca;
            return true;
        }
        if (!p->ops_within_cell) break;

        double wu = bp_wrap_cell(u, p->bx0, p->cell_x1, p->xstep, p->inv_xstep);
        double wv = bp_wrap_cell(v, p->by0, p->cell_y1, p->ystep, p->inv_ystep);

        double vx0 = wu - hx, vx1 = wu + hx;
        double vy0 = wv - hy, vy1 = wv + hy;
        if (vx0 <= p->bx0 || vx1 >= p->cell_x1 ||
            vy0 <= p->by0 || vy1 >= p->cell_y1 ||
            vx1 > p->bx1 || vy1 > p->by1) {
            break;
        }

        bool descended = false;
        for (int i = p->n_ops - 1; i >= 0; i--) {
            const bp_pat_op *op = &p->ops[i];
            if (vx1 < op->x0 || vx0 > op->x1 || vy1 < op->y0 || vy0 > op->y1) continue;

            if (op->kind == BP_PAT_OP_RECT_FILL) {
                if (vx0 >= op->x0 && vx1 <= op->x1 && vy0 >= op->y0 && vy1 <= op->y1) {
                    out_pm_rgb[0] = op->rgb[0];
                    out_pm_rgb[1] = op->rgb[1];
                    out_pm_rgb[2] = op->rgb[2];
                    *out_a = 1.0f;
                    return true;
                }
                goto fail;
            }
            if (op->kind == BP_PAT_OP_RECT_PAT) {
                if (vx0 >= op->x0 && vx1 <= op->x1 && vy0 >= op->y0 && vy1 <= op->y1) {
                    const bp_pat_node *ch = op->child;
                    if (ch->has_inv && !ch->has_transparency) {
                        bp_mat im = ch->inv_matrix;
                        u = im.a * wu + im.c * wv + im.e;
                        v = im.b * wu + im.d * wv + im.f;
                        double nux = im.a * lux + im.c * luy;
                        double nuy = im.b * lux + im.d * luy;
                        double nvx = im.a * lvx + im.c * lvy;
                        double nvy = im.b * lvx + im.d * lvy;
                        lux = nux; luy = nuy; lvx = nvx; lvy = nvy;
                        pstep = 0.5 * (sqrt(lux * lux + luy * luy) + sqrt(lvx * lvx + lvy * lvy));
                        double nhx = fabs(im.a) * hx + fabs(im.c) * hy;
                        double nhy = fabs(im.b) * hx + fabs(im.d) * hy;
                        hx = nhx; hy = nhy;
                        p = ch;
                        descended = true;
                        break;
                    }
                }
                goto fail;
            }
            goto fail;
        }

        if (!descended) {
            out_pm_rgb[0] = 0.0f;
            out_pm_rgb[1] = 0.0f;
            out_pm_rgb[2] = 0.0f;
            *out_a = 0.0f;
            return true;
        }
    }
fail:
    if (out_dp) {
        *out_dp = p;
        *out_du = u; *out_dv = v;
        *out_dux = lux; *out_duy = luy;
        *out_dvx = lvx; *out_dvy = lvy;
        *out_dpstep = pstep;
    }
    return false;
}

static void bp_pat_eval_sample(const bp_pat_node *root,
                               double ox, double oy,
                               double ux, double uy,
                               double vx, double vy,
                               double root_pstep,
                               float *out_pm_rgb, float *out_a) {
    typedef struct bp_eval_frame {
        const bp_pat_node *pat;
        double u, v;
        double ux, uy, vx, vy;
        double pstep;
        int op_idx;
    } bp_eval_frame;

    bp_eval_frame stack[128];
    int sp = 0;

    const bp_pat_node *p = root;
    double u = ox, v = oy;
    double lux = ux, luy = uy, lvx = vx, lvy = vy;
    double pstep = root_pstep;
    int op_idx = p->n_ops - 1;

    float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;

    for (;;) {
        if (op_idx == p->n_ops - 1 && pstep >= p->cutoff_pstep) {
            float rem = 1.0f - acc_a;
            float ca = p->mean_a;
            acc_r += rem * p->mean_rgb[0] * ca;
            acc_g += rem * p->mean_rgb[1] * ca;
            acc_b += rem * p->mean_rgb[2] * ca;
            acc_a += rem * ca;
            if (acc_a >= 0.99999f || sp == 0) break;
            sp--;
            p = stack[sp].pat;
            u = stack[sp].u; v = stack[sp].v;
            lux = stack[sp].ux; luy = stack[sp].uy;
            lvx = stack[sp].vx; lvy = stack[sp].vy;
            pstep = stack[sp].pstep;
            op_idx = stack[sp].op_idx;
            continue;
        }

        double wu = bp_wrap_cell(u, p->bx0, p->cell_x1, p->xstep, p->inv_xstep);
        double wv = bp_wrap_cell(v, p->by0, p->cell_y1, p->ystep, p->inv_ystep);

        bool descended = false;
        bool finished_opaque = false;

        if (p->ops_within_cell) {
            if (wu <= p->bx1 && wv <= p->by1) {
                for (; op_idx >= 0; op_idx--) {
                    const bp_pat_op *op = &p->ops[op_idx];
                    if (wu < op->x0 || wu > op->x1 || wv < op->y0 || wv > op->y1) continue;
                    if (op->kind == BP_PAT_OP_RECT_FILL) {
                        float rem = 1.0f - acc_a;
                        acc_r += rem * op->rgb[0];
                        acc_g += rem * op->rgb[1];
                        acc_b += rem * op->rgb[2];
                        acc_a = 1.0f;
                        finished_opaque = true;
                        break;
                    }
                    if (op->kind == BP_PAT_OP_RECT_PAT) {
                        const bp_pat_node *ch = op->child;
                        if (ch->has_inv && sp < 127) {
                            if (op_idx > 0 && ch->has_transparency) {
                                stack[sp].pat = p;
                                stack[sp].u = u; stack[sp].v = v;
                                stack[sp].ux = lux; stack[sp].uy = luy;
                                stack[sp].vx = lvx; stack[sp].vy = lvy;
                                stack[sp].pstep = pstep;
                                stack[sp].op_idx = op_idx - 1;
                                sp++;
                            }
                            bp_mat im = ch->inv_matrix;
                            double nu = im.a * wu + im.c * wv + im.e;
                            double nv = im.b * wu + im.d * wv + im.f;
                            double nux = im.a * lux + im.c * luy;
                            double nuy = im.b * lux + im.d * luy;
                            double nvx = im.a * lvx + im.c * lvy;
                            double nvy = im.b * lvx + im.d * lvy;
                            p = ch;
                            u = nu; v = nv;
                            lux = nux; luy = nuy; lvx = nvx; lvy = nvy;
                            pstep = 0.5 * (sqrt(lux * lux + luy * luy) + sqrt(lvx * lvx + lvy * lvy));
                            op_idx = p->n_ops - 1;
                            descended = true;
                            break;
                        }
                        continue;
                    }
                    if (!bp_pat_op_hits(op, wu, wv)) continue;
                    if (op->kind == BP_PAT_OP_POLY_PAT) {
                        const bp_pat_node *ch = op->child;
                        if (ch->has_inv && sp < 127) {
                            if (op_idx > 0 && ch->has_transparency) {
                                stack[sp].pat = p;
                                stack[sp].u = u; stack[sp].v = v;
                                stack[sp].ux = lux; stack[sp].uy = luy;
                                stack[sp].vx = lvx; stack[sp].vy = lvy;
                                stack[sp].pstep = pstep;
                                stack[sp].op_idx = op_idx - 1;
                                sp++;
                            }
                            bp_mat im = ch->inv_matrix;
                            double nu = im.a * wu + im.c * wv + im.e;
                            double nv = im.b * wu + im.d * wv + im.f;
                            double nux = im.a * lux + im.c * luy;
                            double nuy = im.b * lux + im.d * luy;
                            double nvx = im.a * lvx + im.c * lvy;
                            double nvy = im.b * lvx + im.d * lvy;
                            p = ch;
                            u = nu; v = nv;
                            lux = nux; luy = nuy; lvx = nvx; lvy = nvy;
                            pstep = 0.5 * (sqrt(lux * lux + luy * luy) + sqrt(lvx * lvx + lvy * lvy));
                            op_idx = p->n_ops - 1;
                            descended = true;
                            break;
                        }
                    } else {
                        float rem = 1.0f - acc_a;
                        acc_r += rem * op->rgb[0];
                        acc_g += rem * op->rgb[1];
                        acc_b += rem * op->rgb[2];
                        acc_a = 1.0f;
                        finished_opaque = true;
                        break;
                    }
                }
            }
        } else {
            /* General BBox/border overlap path: check shifted tiles inside BBox */
            int kx_min = (int)floor((wu - p->bx1) * p->inv_xstep);
            int kx_max = (int)ceil((wu - p->bx0) * p->inv_xstep);
            int ky_min = (int)floor((wv - p->by1) * p->inv_ystep);
            int ky_max = (int)ceil((wv - p->by0) * p->inv_ystep);
            if (kx_min < -2) kx_min = -2;
            if (kx_max > 2) kx_max = 2;
            if (ky_min < -2) ky_min = -2;
            if (ky_max > 2) ky_max = 2;

            for (; op_idx >= 0; op_idx--) {
                const bp_pat_op *op = &p->ops[op_idx];
                bool hit = false;
                double hit_u = wu, hit_v = wv;
                for (int ky = ky_min; ky <= ky_max && !hit; ky++) {
                    double tv = wv - (double)ky * p->ystep;
                    if (tv < p->by0 - 1e-9 || tv > p->by1 + 1e-9) continue;
                    for (int kx = kx_min; kx <= kx_max; kx++) {
                        double tu = wu - (double)kx * p->xstep;
                        if (tu < p->bx0 - 1e-9 || tu > p->bx1 + 1e-9) continue;
                        if (bp_pat_op_hits(op, tu, tv)) {
                            hit = true;
                            hit_u = tu;
                            hit_v = tv;
                            break;
                        }
                    }
                }
                if (!hit) continue;

                if (op->kind == BP_PAT_OP_RECT_PAT || op->kind == BP_PAT_OP_POLY_PAT) {
                    const bp_pat_node *ch = op->child;
                    if (ch->has_inv && sp < 127) {
                        if (op_idx > 0 && ch->has_transparency) {
                            stack[sp].pat = p;
                            stack[sp].u = u; stack[sp].v = v;
                            stack[sp].ux = lux; stack[sp].uy = luy;
                            stack[sp].vx = lvx; stack[sp].vy = lvy;
                            stack[sp].pstep = pstep;
                            stack[sp].op_idx = op_idx - 1;
                            sp++;
                        }
                        bp_mat im = ch->inv_matrix;
                        double nu = im.a * hit_u + im.c * hit_v + im.e;
                        double nv = im.b * hit_u + im.d * hit_v + im.f;
                        double nux = im.a * lux + im.c * luy;
                        double nuy = im.b * lux + im.d * luy;
                        double nvx = im.a * lvx + im.c * lvy;
                        double nvy = im.b * lvx + im.d * lvy;
                        p = ch;
                        u = nu; v = nv;
                        lux = nux; luy = nuy; lvx = nvx; lvy = nvy;
                        pstep = 0.5 * (sqrt(lux * lux + luy * luy) + sqrt(lvx * lvx + lvy * lvy));
                        op_idx = p->n_ops - 1;
                        descended = true;
                        break;
                    }
                } else {
                    float rem = 1.0f - acc_a;
                    acc_r += rem * op->rgb[0];
                    acc_g += rem * op->rgb[1];
                    acc_b += rem * op->rgb[2];
                    acc_a = 1.0f;
                    finished_opaque = true;
                    break;
                }
            }
        }

        if (finished_opaque) break;
        if (descended) continue;
        if (sp == 0) break;

        sp--;
        p = stack[sp].pat;
        u = stack[sp].u; v = stack[sp].v;
        lux = stack[sp].ux; luy = stack[sp].uy;
        lvx = stack[sp].vx; lvy = stack[sp].vy;
        pstep = stack[sp].pstep;
        op_idx = stack[sp].op_idx;
    }

    out_pm_rgb[0] = acc_r;
    out_pm_rgb[1] = acc_g;
    out_pm_rgb[2] = acc_b;
    *out_a = acc_a;
}

typedef struct bp_pat_job {
    int y0, y1;
    int ix0, ix1;
    double rx0, ry0, rx1, ry1;
    bool exact_int_rect;
    bool solid_fill;
    float solid_rgb[3];
    const bp_pat_node *cur_pat;
    double scx, scy;
    double wx, wy;
    double ux, uy, vx, vy;
    const uint8_t *clip_mask;
    float alpha;
    bp_blend_mode bm;
    bp_surface *surf;
    /* Optional raw output for the periodic fast path: per-pixel colour and
     * coverage of one period tile, before clip mask and alpha. */
    float *raw_tile;
    int raw_tile_w;
    /* Optional pattern-space periodic cell tile (premultiplied RGBA float) for
     * fast O(1) bilinear lookup on non-sim_tree leaf tiling patterns. */
    const float *cell_tile;
    int cell_tw;
    int cell_th;
    /* Optional in-worker periodic tile replication (when > 0). */
    int rep_span_w;
    int rep_iy1;
    int rep_tile_h;
} bp_pat_job;

static inline void bp_pat_write_px(bp_surface *surf, int idx,
                                   float sr, float sg, float sb, float sa,
                                   bp_blend_mode bm, bool fast_norm) {
    if (fast_norm && sa >= 1.0f - 1e-6f) {
        if (surf->rgba) {
            float *dst = &surf->rgba[(size_t)idx * 4u];
            dst[0] = sr;
            dst[1] = sg;
            dst[2] = sb;
            dst[3] = 1.0f;
        } else if (surf->rgba8_direct) {
            uint8_t *dst = &surf->rgba8_direct[(size_t)idx * 4u];
            dst[0] = bp_f32_to_u8(sr);
            dst[1] = bp_f32_to_u8(sg);
            dst[2] = bp_f32_to_u8(sb);
            dst[3] = 255u;
        }
    } else {
        bp_composite_pixel(surf, idx, sr, sg, sb, sa, bm);
    }
}

/* Landing point for pattern pixels in the worker: direct blend, or the raw
 * tile buffer when the periodic fast path collects one period first. */
#define BP_PAT_OUT(r_, g_, b_, cov_) do { \
    if (j->raw_tile) { \
        float *tp_ = j->raw_tile + (((size_t)py * (size_t)j->raw_tile_w + (size_t)px) * 4u); \
        tp_[0] = (r_); \
        tp_[1] = (g_); \
        tp_[2] = (b_); \
        tp_[3] = (cov_); \
    } else { \
        bp_pat_write_px(surf, idx, (r_), (g_), (b_), ca * (cov_), j->bm, fast_norm); \
    } \
} while (0)

/* Exact row sampling of similarity pattern trees.
 *
 * The 16x16 sub-pixel grid is walked row by row.  A row is a run of 16 equally
 * spaced samples, and after wrapping it is still a straight, equally spaced
 * run inside the cell.  An axis-aligned rectangle claims a single stretch of a
 * straight run, so a row that crosses a few edges resolves into a handful of
 * stretches instead of 16 separate descents.  A stretch taken by a child
 * pattern is handed to the child as one shorter run.
 *
 * Every decision keeps a BP_RUN_EPS margin from cell, BBox and rectangle
 * edges.  As soon as a run comes closer than that to an edge it is not
 * trusted: the evaluator returns false and the caller evaluates the pixel
 * sample by sample with the plain loops instead.
 *
 * Values are added in sample order, one addition per covered sample, so the
 * sums are bit-identical to the per-sample loops. */
#define BP_RUN_EPS 1e-6
#define BP_RUN_TOL 1e-7
#define BP_RUN_MAXCAND 32

typedef struct bp_run_acc {
    double r, g, b, a;
} bp_run_acc;

static inline void bp_run_add_const(float r, float g, float b, int n, bp_run_acc *acc) {
    const double dr = (double)r, dg = (double)g, db = (double)b;
    for (int k = 0; k < n; k++) {
        acc->r += dr;
        acc->g += dg;
        acc->b += db;
        acc->a += 1.0;
    }
}

/* 1 clearly inside [lo, hi], 0 clearly outside, -1 too close to an edge. */
static inline int bp_run_pt_axis(double v, double lo, double hi) {
    if (v >= lo + BP_RUN_EPS && v <= hi - BP_RUN_EPS) return 1;
    if (v <= lo - BP_RUN_EPS || v >= hi + BP_RUN_EPS) return 0;
    return -1;
}

/* Samples k in [0, n-1] with a + k*da clearly inside [lo, hi].
 * inv_da is 1/da (unused when da == 0).
 * 1 with [*klo, *khi] non-empty, 0 for empty, -1 when a sample sits too close to an edge. */
static inline int bp_run_axis_range(double a, double da, double inv_da, int n, double lo, double hi,
                                    int *klo, int *khi) {
    if (da == 0.0) {
        int c = bp_run_pt_axis(a, lo, hi);
        if (c < 0) return -1;
        if (c == 0) return 0;
        *klo = 0;
        *khi = n - 1;
        return 1;
    }
    double t0 = (lo + BP_RUN_EPS - a) * inv_da;
    double t1 = (hi - BP_RUN_EPS - a) * inv_da;
    if (da < 0.0) { double t = t0; t0 = t1; t1 = t; }
    double f0 = floor(t0), f1 = floor(t1);
    /* The samples bracketing both crossings must be unambiguous. */
    if (f0 >= 0.0 && f0 <= (double)(n - 1)) {
        double v = a + f0 * da;
        if (!(v <= lo - BP_RUN_EPS || (v >= lo + BP_RUN_EPS && v <= hi - BP_RUN_EPS) || v >= hi + BP_RUN_EPS)) return -1;
    }
    if (f0 + 1.0 >= 0.0 && f0 + 1.0 <= (double)(n - 1)) {
        double v = a + (f0 + 1.0) * da;
        if (!(v <= lo - BP_RUN_EPS || (v >= lo + BP_RUN_EPS && v <= hi - BP_RUN_EPS) || v >= hi + BP_RUN_EPS)) return -1;
    }
    if (f1 >= 0.0 && f1 <= (double)(n - 1)) {
        double v = a + f1 * da;
        if (!(v <= lo - BP_RUN_EPS || (v >= lo + BP_RUN_EPS && v <= hi - BP_RUN_EPS) || v >= hi + BP_RUN_EPS)) return -1;
    }
    if (f1 + 1.0 >= 0.0 && f1 + 1.0 <= (double)(n - 1)) {
        double v = a + (f1 + 1.0) * da;
        if (!(v <= lo - BP_RUN_EPS || (v >= lo + BP_RUN_EPS && v <= hi - BP_RUN_EPS) || v >= hi + BP_RUN_EPS)) return -1;
    }
    double c0 = f0 + ((t0 > f0) ? 1.0 : 0.0);
    double c1 = f1;
    if (c0 > c1 || c1 < 0.0 || c0 > (double)(n - 1)) return 0;
    int i0 = c0 <= 0.0 ? 0 : (int)c0;
    int i1 = c1 >= (double)(n - 1) ? n - 1 : (int)c1;
    if (i0 > i1) return 0;
    *klo = i0;
    *khi = i1;
    return 1;
}

static bool bp_pat_eval_run(const bp_pat_node *p, double u0, double v0, double du, double dv,
                            int n, double pstep, bp_run_acc *acc);
static bool bp_pat_eval_run_lut(const bp_pat_node *p, double a, double b, double da, double db,
                                int n, double pstep, bp_run_acc *acc);

/* Add the value of rectangle index hit (or nothing when hit < 0) for samples
 * k .. k+cnt-1 of the wrapped run (a, b) + j*(da, db). */
static bool bp_run_emit(const bp_pat_node *p, int hit, double a, double b, double da, double db,
                        int k, int cnt, double pstep, bp_run_acc *acc) {
    if (hit < 0) return true; /* samples outside every rectangle add nothing */
    const bp_pat_frect *r = &p->frects[hit];
    if (!r->child) {
        bp_run_add_const(r->r, r->g, r->b, cnt, acc);
        return true;
    }
    const bp_pat_node *ch = r->child;
    double next_pstep = pstep * ch->inv_scale;
    if (next_pstep >= ch->cutoff_pstep) {
        bp_run_add_const(ch->mean_rgb[0], ch->mean_rgb[1], ch->mean_rgb[2], cnt, acc);
        return true;
    }
    bp_mat im = ch->inv_matrix;
    double su = a + (double)k * da;
    double sv = b + (double)k * db;
    double cu0 = im.a * su + im.c * sv + im.e;
    double cv0 = im.b * su + im.d * sv + im.f;
    double cdu = im.a * da + im.c * db;
    double cdv = im.b * da + im.d * db;
    if (ch->cell_lut) {
        if (bp_pat_eval_run_lut(ch, cu0, cv0, cdu, cdv, cnt, next_pstep, acc)) return true;
    }
    return bp_pat_eval_run(ch, cu0, cv0, cdu, cdv, cnt, next_pstep, acc);
}

/* Sum a run (possibly wrapping across cell borders) straight from the unit-square cache.
 * When pstep >= p->lut_min_pstep, children are already at their mean colour in lut_pal;
 * when pstep < p->lut_min_pstep, consecutive samples with the same child id are emitted
 * as a single child run. Values are added in sample order, so the result is bit-identical. */
static bool bp_pat_eval_run_lut(const bp_pat_node *p, double a, double b, double da, double db,
                                int n, double pstep, bp_run_acc *acc) {
    const uint8_t *lut = p->cell_lut;
    const double *pal = p->lut_pal;
    const int w = p->lut_w, h = p->lut_h;
    const double wf = (double)w, hf = (double)h;
    const double x0 = p->bx0, y0 = p->by0;
    const bool use_pal = (pstep >= p->lut_min_pstep);
    double gu = a - x0, gv = b - y0;
    double gu_end = gu + (double)(n - 1) * da;
    double gv_end = gv + (double)(n - 1) * db;
    const bp_run_acc saved = *acc;
    bool in_cell = (gu >= 0.0 && gu < wf && gu_end >= 0.0 && gu_end < wf &&
                    gv >= 0.0 && gv < hf && gv_end >= 0.0 && gv_end < hf);
    if (use_pal) {
        double ar = acc->r, ag = acc->g, ab = acc->b, aa = acc->a;
        const double half_tol = 0.5 - BP_RUN_EPS;
        if (in_cell) {
            for (int k = 0; k < n; k++, gu += da, gv += db) {
                int ix = (int)gu, iy = (int)gv;
                if (fabs((gu - (double)ix) - 0.5) >= half_tol ||
                    fabs((gv - (double)iy) - 0.5) >= half_tol) {
                    return false;
                }
                uint8_t id = lut[(size_t)iy * (size_t)w + (size_t)ix];
                const double *pc = &pal[(size_t)id * 4u];
                ar += pc[0]; ag += pc[1]; ab += pc[2]; aa += pc[3];
            }
            acc->r = ar; acc->g = ag; acc->b = ab; acc->a = aa;
            return true;
        }
        /* Wrapped path: reduce start and step modulo (w, h) once, then step with a single subtract. */
        gu -= floor(gu * p->inv_xstep) * wf;
        if (gu < 0.0) gu += wf;
        if (gu >= wf) gu -= wf;
        gv -= floor(gv * p->inv_ystep) * hf;
        if (gv < 0.0) gv += hf;
        if (gv >= hf) gv -= hf;
        double sdu = da - floor(da * p->inv_xstep) * wf;
        if (sdu < 0.0) sdu += wf;
        if (sdu >= wf) sdu -= wf;
        double sdv = db - floor(db * p->inv_ystep) * hf;
        if (sdv < 0.0) sdv += hf;
        if (sdv >= hf) sdv -= hf;
        for (int k = 0; k < n; k++) {
            int ix = (int)gu, iy = (int)gv;
            if (fabs((gu - (double)ix) - 0.5) >= half_tol ||
                fabs((gv - (double)iy) - 0.5) >= half_tol ||
                (unsigned)ix >= (unsigned)w || (unsigned)iy >= (unsigned)h) {
                return false;
            }
            uint8_t id = lut[(size_t)iy * (size_t)w + (size_t)ix];
            const double *pc = &pal[(size_t)id * 4u];
            ar += pc[0]; ag += pc[1]; ab += pc[2]; aa += pc[3];
            gu += sdu;
            if (gu >= wf) gu -= wf;
            gv += sdv;
            if (gv >= hf) gv -= hf;
        }
        acc->r = ar; acc->g = ag; acc->b = ab; acc->a = aa;
        return true;
    }

    /* General pstep < lut_min_pstep path: look up topmost rect id in O(1),
     * batch consecutive identical ids, and descend into child patterns. */
    const bp_pat_frect *fr = p->frects;
    double sdu = da, sdv = db;
    if (!in_cell) {
        gu -= floor(gu * p->inv_xstep) * wf;
        if (gu < 0.0) gu += wf;
        if (gu >= wf) gu -= wf;
        gv -= floor(gv * p->inv_ystep) * hf;
        if (gv < 0.0) gv += hf;
        if (gv >= hf) gv -= hf;
        sdu = da - floor(da * p->inv_xstep) * wf;
        if (sdu < 0.0) sdu += wf;
        if (sdu >= wf) sdu -= wf;
        sdv = db - floor(db * p->inv_ystep) * hf;
        if (sdv < 0.0) sdv += hf;
        if (sdv >= hf) sdv -= hf;
    }
    int k = 0;
    while (k < n) {
        int ix = (int)gu, iy = (int)gv;
        double ru = gu - (double)ix, rv = gv - (double)iy;
        if (ru <= BP_RUN_EPS || ru >= 1.0 - BP_RUN_EPS ||
            rv <= BP_RUN_EPS || rv >= 1.0 - BP_RUN_EPS ||
            (unsigned)ix >= (unsigned)w || (unsigned)iy >= (unsigned)h) {
            *acc = saved;
            return false;
        }
        uint8_t id = lut[(size_t)iy * (size_t)w + (size_t)ix];
        double run_u0 = x0 + gu, run_v0 = y0 + gv;
        int cnt = 1;
        bool is_child = (id > 0 && fr[id - 1].child != NULL);
        while (k + cnt < n) {
            double ngu, ngv;
            if (is_child) {
                /* Keep child runs contiguous in unwrapped cell coordinates. */
                ngu = gu + da;
                ngv = gv + db;
                if (ngu < 0.0 || ngu >= wf || ngv < 0.0 || ngv >= hf) break;
            } else {
                ngu = gu + sdu;
                ngv = gv + sdv;
                if (!in_cell) {
                    if (ngu >= wf) ngu -= wf;
                    if (ngv >= hf) ngv -= hf;
                }
            }
            int nix = (int)ngu, niy = (int)ngv;
            double nru = ngu - (double)nix, nrv = ngv - (double)niy;
            if (nru <= BP_RUN_EPS || nru >= 1.0 - BP_RUN_EPS ||
                nrv <= BP_RUN_EPS || nrv >= 1.0 - BP_RUN_EPS ||
                (unsigned)nix >= (unsigned)w || (unsigned)niy >= (unsigned)h) {
                *acc = saved;
                return false;
            }
            if (lut[(size_t)niy * (size_t)w + (size_t)nix] != id) break;
            gu = ngu; gv = ngv;
            cnt++;
        }
        if (id > 0) {
            if (!is_child) {
                const double *pc = &pal[(size_t)id * 4u];
                for (int j = 0; j < cnt; j++) {
                    acc->r += pc[0];
                    acc->g += pc[1];
                    acc->b += pc[2];
                    acc->a += 1.0;
                }
            } else {
                if (!bp_run_emit(p, (int)id - 1, run_u0, run_v0, da, db, 0, cnt, pstep, acc)) {
                    *acc = saved;
                    return false;
                }
            }
        }
        k += cnt;
        if (k < n) {
            gu += sdu;
            if (!in_cell && gu >= wf) gu -= wf;
            gv += sdv;
            if (!in_cell && gv >= hf) gv -= hf;
        }
    }
    return true;
}

/* Evaluate a run that already lies clear of the cell borders: (a, b) + k*(da, db). */
static bool bp_pat_eval_run_cell(const bp_pat_node *p, double a, double b, double da, double db,
                                 int n, double pstep, bp_run_acc *acc) {
    double last_u = a + (double)(n - 1) * da;
    double last_v = b + (double)(n - 1) * db;
    if (bp_run_pt_axis(a, p->bx0, p->bx1) != 1 || bp_run_pt_axis(last_u, p->bx0, p->bx1) != 1 ||
        bp_run_pt_axis(b, p->by0, p->by1) != 1 || bp_run_pt_axis(last_v, p->by0, p->by1) != 1) {
        return false; /* outside the BBox or too close to it: leave to the per-sample path */
    }
    double umin = a < last_u ? a : last_u, umax = a < last_u ? last_u : a;
    double vmin = b < last_v ? b : last_v, vmax = b < last_v ? last_v : b;
    const int nf = p->n_frects;
    const bp_pat_frect *fr = p->frects;

    /* Fast cases: the topmost rectangle touching the run covers all of it, or nothing touches it. */
    int whole = -1, first_touch = -1;
    for (int i = nf - 1; i >= 0; i--) {
        const bp_pat_frect *r = &fr[i];
        if (r->x1 < umin - BP_RUN_TOL || r->x0 > umax + BP_RUN_TOL ||
            r->y1 < vmin - BP_RUN_TOL || r->y0 > vmax + BP_RUN_TOL) continue;
        first_touch = i;
        if (r->x0 <= umin - BP_RUN_EPS && r->x1 >= umax + BP_RUN_EPS &&
            r->y0 <= vmin - BP_RUN_EPS && r->y1 >= vmax + BP_RUN_EPS) {
            whole = i;
        }
        break;
    }
    if (first_touch < 0) return true; /* nothing touches the run: all samples are empty */
    if (whole >= 0) return bp_run_emit(p, whole, a, b, da, db, 0, n, pstep, acc);

    if (p->cell_lut && pstep >= p->lut_min_pstep) {
        if (bp_pat_eval_run_lut(p, a, b, da, db, n, pstep, acc)) return true;
    }

    /* Rectangles that touch the run, highest priority first, with their sample stretches. */
    int ci[BP_RUN_MAXCAND], clo[BP_RUN_MAXCAND], chi[BP_RUN_MAXCAND];
    int nc = 0;
    const double inv_da = da != 0.0 ? 1.0 / da : 0.0;
    const double inv_db = db != 0.0 ? 1.0 / db : 0.0;
    for (int i = first_touch; i >= 0; i--) {
        const bp_pat_frect *r = &fr[i];
        if (r->x1 < umin - BP_RUN_TOL || r->x0 > umax + BP_RUN_TOL ||
            r->y1 < vmin - BP_RUN_TOL || r->y0 > vmax + BP_RUN_TOL) continue;
        int lo_u, hi_u, lo_v, hi_v;
        int ru = bp_run_axis_range(a, da, inv_da, n, r->x0, r->x1, &lo_u, &hi_u);
        if (ru < 0) return false;
        if (ru == 0) continue;
        int rv = bp_run_axis_range(b, db, inv_db, n, r->y0, r->y1, &lo_v, &hi_v);
        if (rv < 0) return false;
        if (rv == 0) continue;
        int lo = lo_u > lo_v ? lo_u : lo_v;
        int hi = hi_u < hi_v ? hi_u : hi_v;
        if (lo > hi) continue;
        if (nc >= BP_RUN_MAXCAND) return false;
        ci[nc] = i; clo[nc] = lo; chi[nc] = hi;
        nc++;
    }
    int k = 0;
    while (k < n) {
        int best = -1, end = n - 1;
        for (int c = 0; c < nc; c++) {
            if (clo[c] <= k && k <= chi[c]) {
                best = c;
                end = chi[c];
                break;
            }
        }
        /* Higher-priority rectangles that start after k limit the stretch. */
        for (int c = 0; c < nc; c++) {
            if (c == best) break;
            if (clo[c] > k && clo[c] - 1 < end) end = clo[c] - 1;
        }
        if (best >= 0 && !bp_run_emit(p, ci[best], a, b, da, db, k, end - k + 1, pstep, acc)) return false;
        k = end + 1;
    }
    return true;
}

static bool bp_pat_eval_run(const bp_pat_node *p, double u0, double v0, double du, double dv,
                            int n, double pstep, bp_run_acc *acc) {
    if (n <= 0) return true;
    if (pstep >= p->cutoff_pstep) {
        bp_run_add_const(p->mean_rgb[0], p->mean_rgb[1], p->mean_rgb[2], n, acc);
        return true;
    }
    double last_u = u0 + (double)(n - 1) * du;
    double last_v = v0 + (double)(n - 1) * dv;
    double umin = u0 < last_u ? u0 : last_u, umax = u0 < last_u ? last_u : u0;
    double vmin = v0 < last_v ? v0 : last_v, vmax = v0 < last_v ? last_v : v0;
    if (umin >= p->bx0 + BP_RUN_EPS && umax <= p->cell_x1 - BP_RUN_EPS &&
        vmin >= p->by0 + BP_RUN_EPS && vmax <= p->cell_y1 - BP_RUN_EPS) {
        return bp_pat_eval_run_cell(p, u0, v0, du, dv, n, pstep, acc);
    }
    if (fabs(du) * (double)(n - 1) >= p->xstep - BP_RUN_EPS ||
        fabs(dv) * (double)(n - 1) >= p->ystep - BP_RUN_EPS) {
        /* The run spans a whole period: halve until the pieces are shorter than a period. */
        int half = n / 2;
        if (half < 1) return false;
        if (!bp_pat_eval_run(p, u0, v0, du, dv, half, pstep, acc)) return false;
        return bp_pat_eval_run(p, u0 + (double)half * du, v0 + (double)half * dv, du, dv, n - half, pstep, acc);
    }
    double w0u = bp_wrap_cell(u0, p->bx0, p->cell_x1, p->xstep, p->inv_xstep);
    double w0v = bp_wrap_cell(v0, p->by0, p->cell_y1, p->ystep, p->inv_ystep);
    if (w0u <= p->bx0 + BP_RUN_EPS || w0u >= p->cell_x1 - BP_RUN_EPS ||
        w0v <= p->by0 + BP_RUN_EPS || w0v >= p->cell_y1 - BP_RUN_EPS) return false;
    /* First sample where the wrapped run leaves the cell and jumps a period. */
    int kink = n;
    if (du > 0.0) {
        double t = ceil((p->cell_x1 - w0u) / du);
        if (t < (double)kink) kink = t < 1.0 ? 1 : (int)t;
    } else if (du < 0.0) {
        double t = ceil((p->bx0 - w0u) / du);
        if (t < (double)kink) kink = t < 1.0 ? 1 : (int)t;
    }
    if (dv > 0.0) {
        double t = ceil((p->cell_y1 - w0v) / dv);
        if (t < (double)kink) kink = t < 1.0 ? 1 : (int)t;
    } else if (dv < 0.0) {
        double t = ceil((p->by0 - w0v) / dv);
        if (t < (double)kink) kink = t < 1.0 ? 1 : (int)t;
    }
    /* Piece [0, kink-1] follows the wrapped line from sample 0.  Should the kink
     * be one sample late, the piece pokes out of the cell and run_cell rejects it. */
    if (!bp_pat_eval_run_cell(p, w0u, w0v, du, dv, kink, pstep, acc)) return false;
    if (kink >= n) return true;
    return bp_pat_eval_run(p, u0 + (double)kink * du, v0 + (double)kink * dv, du, dv, n - kink, pstep, acc);
}

/* Replicate a single rendered tile row horizontally across rep_span_w and
 * vertically across all periodic copies py + k * rep_tile_h < rep_iy1. */
static inline void bp_pat_replicate_row(const bp_pat_job *j, int py) {
    uint8_t *dst8 = j->surf->rgba8_direct;
    size_t row_stride = (size_t)j->surf->w * 4u;
    int tile_w = j->ix1 - j->ix0;
    int span_w = j->rep_span_w;
    size_t span_bytes = (size_t)span_w * 4u;
    uint8_t *row = dst8 + (size_t)py * row_stride + (size_t)j->ix0 * 4u;
    int filled = tile_w;
    while (filled < span_w) {
        int chunk = filled < (span_w - filled) ? filled : (span_w - filled);
        memcpy(row + (size_t)filled * 4u, row, (size_t)chunk * 4u);
        filled += chunk;
    }
    int step_y = j->rep_tile_h;
    for (int y = py + step_y; y < j->rep_iy1; y += step_y) {
        memcpy(dst8 + (size_t)y * row_stride + (size_t)j->ix0 * 4u, row, span_bytes);
    }
}

typedef struct {
    const bp_pat_node *pat;
    float *tile;
    int tw, th, y0, y1;
    double du_t, dv_t;
    double ux, uy, vx, vy, root_pstep;
} bp_pat_bake_task;

static void *bp_pat_bake_worker(void *arg) {
    const bp_pat_bake_task *b = (const bp_pat_bake_task *)arg;
    const bp_pat_node *pat = b->pat;
    float *tile = b->tile;
    const int tw = b->tw;
    const double du_t = b->du_t, dv_t = b->dv_t;
    const double ux = b->ux, uy = b->uy, vx = b->vx, vy = b->vy, root_pstep = b->root_pstep;
    static const double s2[2] = { 0.25, 0.75 };
    for (int ty = b->y0; ty < b->y1; ty++) {
        double vy0 = pat->by0 + (double)ty * dv_t;
        for (int tx = 0; tx < tw; tx++) {
            double ux0 = pat->bx0 + (double)tx * du_t;
            float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;
            for (int sj = 0; sj < 2; sj++) {
                double sv = vy0 + s2[sj] * dv_t;
                for (int si = 0; si < 2; si++) {
                    double su = ux0 + s2[si] * du_t;
                    float pm[3], a1;
                    bp_pat_eval_sample(pat, su, sv, ux, uy, vx, vy, root_pstep, pm, &a1);
                    sr += pm[0]; sg += pm[1]; sb += pm[2]; sa += a1;
                }
            }
            float *dst = tile + ((size_t)ty * (size_t)tw + (size_t)tx) * 4u;
            dst[0] = sr * 0.25f;
            dst[1] = sg * 0.25f;
            dst[2] = sb * 0.25f;
            dst[3] = sa * 0.25f;
        }
    }
    return NULL;
}

static void *bp_pat_worker(void *arg) {
    const bp_pat_job *j = (const bp_pat_job *)arg;
    bp_surface *surf = j->surf;
    const int w = surf->w;
    const bool fast_norm = (j->bm == BP_BM_NORMAL && !surf->premul);

    if (j->solid_fill) {
        const float sr = j->solid_rgb[0], sg = j->solid_rgb[1], sb = j->solid_rgb[2];
        for (int py = j->y0; py < j->y1; py++) {
            float ycov = 1.0f;
            if (!j->exact_int_rect) {
                double oy0 = fmax((double)py, j->ry0);
                double oy1 = fmin((double)(py + 1), j->ry1);
                if (oy1 <= oy0) continue;
                ycov = (float)(oy1 - oy0);
            }
            int idx = py * w + j->ix0;
            for (int px = j->ix0; px < j->ix1; px++, idx++) {
                float ca = j->alpha * ycov;
                if (!j->exact_int_rect) {
                    double ox0 = fmax((double)px, j->rx0);
                    double ox1 = fmin((double)(px + 1), j->rx1);
                    if (ox1 <= ox0) continue;
                    ca *= (float)(ox1 - ox0);
                }
                if (j->clip_mask) {
                    uint8_t cm = j->clip_mask[idx];
                    if (cm == 0) continue;
                    ca *= (float)cm * (1.0f / 255.0f);
                }
                bp_pat_write_px(surf, idx, sr, sg, sb, ca, j->bm, fast_norm);
            }
        }
        return NULL;
    }

    static const double sub_off[16] = {
        0.03125, 0.09375, 0.15625, 0.21875, 0.28125, 0.34375, 0.40625, 0.46875,
        0.53125, 0.59375, 0.65625, 0.71875, 0.78125, 0.84375, 0.90625, 0.96875
    };
    const double scx = j->scx, scy = j->scy;
    const double wx = j->wx, wy = j->wy;
    const double ux = j->ux, uy = j->uy, vx = j->vx, vy = j->vy;
    const bp_pat_node *cur_pat = j->cur_pat;
    const double root_pstep = 0.5 * (sqrt(ux * ux + uy * uy) + sqrt(vx * vx + vy * vy));

    if (cur_pat->sim_tree) {
        const double px_hx0 = 0.468850 * (fabs(ux) + fabs(vx));
        const double px_hy0 = 0.468850 * (fabs(uy) + fabs(vy));
        const double px_rad = 0.663054 * root_pstep;
        for (int py = j->y0; py < j->y1; py++) {
            const double cy_d = (double)py + 0.5 - scy;
            const double row_u = wx + cy_d * vx;
            const double row_v = wy + cy_d * vy;
            const bool y_inside = j->exact_int_rect || ((double)py >= j->ry0 && (double)(py + 1) <= j->ry1);
            int idx = py * w + j->ix0;

            for (int px = j->ix0; px < j->ix1; px++, idx++) {
                float ca = j->alpha;
                if (j->clip_mask) {
                    uint8_t cm = j->clip_mask[idx];
                    if (cm == 0) continue;
                    ca *= (float)cm * (1.0f / 255.0f);
                }

                const bool px_inside = y_inside && (j->exact_int_rect || ((double)px >= j->rx0 && (double)(px + 1) <= j->rx1));
                if (px_inside) {
                    static const double s_rel[16] = {
                        -0.46875, -0.40625, -0.34375, -0.28125, -0.21875, -0.15625, -0.09375, -0.03125,
                         0.03125,  0.09375,  0.15625,  0.21875,  0.28125,  0.34375,  0.40625,  0.46875
                    };
                    double cx_d = (double)px + 0.5 - scx;
                    float pm[3], sa;
                    const bp_pat_node *dp = cur_pat;
                    double du, dv, dux, duy, dvx, dvy, dpstep;
                    if (bp_pat_eval_sim_uniform(cur_pat, row_u + cx_d * ux, row_v + cx_d * uy,
                                                ux, uy, vx, vy, root_pstep,
                                                px_hx0, px_hy0, px_rad,
                                                &dp, &du, &dv, &dux, &duy, &dvx, &dvy, &dpstep,
                                                pm, &sa)) {
                        if (sa > 1e-6f) {
                            BP_PAT_OUT(pm[0], pm[1], pm[2], sa);
                        }
                        continue;
                    }

                    /* Whole-row runs first; the per-sample loops below take over for
                     * any pixel whose samples sit too close to a pattern edge. */
                    bp_run_acc racc = {0.0, 0.0, 0.0, 0.0};
                    bool run_ok = true;
                    for (int sj = 0; sj < 16 && run_ok; sj++) {
                        double rdy = s_rel[sj];
                        double rbase_u = du + rdy * dvx;
                        double rbase_v = dv + rdy * dvy;
                        double ru0 = rbase_u + s_rel[0] * dux, rv0 = rbase_v + s_rel[0] * duy;
                        double rdu = (s_rel[1] - s_rel[0]) * dux, rdv = (s_rel[1] - s_rel[0]) * duy;
                        bool done = false;
                        if (dp->cell_lut) {
                            done = bp_pat_eval_run_lut(dp, ru0, rv0, rdu, rdv, 16, dpstep, &racc);
                        }
                        if (!done) run_ok = bp_pat_eval_run(dp, ru0, rv0, rdu, rdv, 16, dpstep, &racc);
                    }
                    if (run_ok) {
                        if (racc.a > 1e-6) {
                            float cov_a = (float)(racc.a * (1.0 / 256.0));
                            double inv_sa = 1.0 / racc.a;
                            BP_PAT_OUT(bp_clampf((float)(racc.r * inv_sa), 0.0f, 1.0f),
                                       bp_clampf((float)(racc.g * inv_sa), 0.0f, 1.0f),
                                       bp_clampf((float)(racc.b * inv_sa), 0.0f, 1.0f), cov_a);
                        }
                        continue;
                    }

                    double pu_ext = 0.468850 * (fabs(dux) + fabs(dvx));
                    double pv_ext = 0.468850 * (fabs(duy) + fabs(dvy));
                    double u0 = du - pu_ext, u1 = du + pu_ext;
                    double v0 = dv - pv_ext, v1 = dv + pv_ext;
                    bool dp_nowrap = (u0 >= dp->bx0 && u1 < dp->cell_x1 &&
                                      v0 >= dp->by0 && v1 < dp->cell_y1 &&
                                      u1 <= dp->bx1 && v1 <= dp->by1);
                    const bp_pat_frect *act[16];
                    int n_act = 0;
                    bool use_act = false;
                    if (dp_nowrap) {
                        use_act = true;
                        for (int i = dp->n_frects - 1; i >= 0; i--) {
                            const bp_pat_frect *r = &dp->frects[i];
                            if (u1 < r->x0 || u0 > r->x1 || v1 < r->y0 || v0 > r->y1) continue;
                            if (n_act < 16) {
                                act[n_act++] = r;
                            } else {
                                use_act = false;
                                break;
                            }
                            if (u0 >= r->x0 && u1 <= r->x1 && v0 >= r->y0 && v1 <= r->y1) {
                                /* Completely covered by r (either solid or opaque child) */
                                break;
                            }
                        }
                    }

                    double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0;
                    if (use_act) {
                        for (int sj = 0; sj < 16; sj++) {
                            double dy = s_rel[sj];
                            double base_u = du + dy * dvx;
                            double base_v = dv + dy * dvy;
                            for (int si = 0; si < 16; si++) {
                                double dx = s_rel[si];
                                float spm[3], ssa;
                                bp_pat_eval_sim_rects_nowrap_act(dp, base_u + dx * dux, base_v + dx * duy,
                                                                 dpstep, act, n_act, spm, &ssa);
                                sum_r += (double)spm[0];
                                sum_g += (double)spm[1];
                                sum_b += (double)spm[2];
                                sum_a += (double)ssa;
                            }
                        }
                    } else {
                        for (int sj = 0; sj < 16; sj++) {
                            double dy = s_rel[sj];
                            double base_u = du + dy * dvx;
                            double base_v = dv + dy * dvy;
                            for (int si = 0; si < 16; si++) {
                                double dx = s_rel[si];
                                float spm[3], ssa;
                                bp_pat_eval_sim_rects(dp, base_u + dx * dux, base_v + dx * duy,
                                                      dpstep, spm, &ssa);
                                sum_r += (double)spm[0];
                                sum_g += (double)spm[1];
                                sum_b += (double)spm[2];
                                sum_a += (double)ssa;
                            }
                        }
                    }
                    if (sum_a <= 1e-6) continue;
                    float cov_a = (float)(sum_a * (1.0 / 256.0));
                    double inv_sa = 1.0 / sum_a;
                    BP_PAT_OUT(bp_clampf((float)(sum_r * inv_sa), 0.0f, 1.0f),
                               bp_clampf((float)(sum_g * inv_sa), 0.0f, 1.0f),
                               bp_clampf((float)(sum_b * inv_sa), 0.0f, 1.0f), cov_a);
                } else {
                    float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f, sum_a = 0.0f;
                    int hits = 0;
                    for (int sj = 0; sj < 16; sj++) {
                        double sy = (double)py + sub_off[sj];
                        if (sy < j->ry0 || sy > j->ry1) continue;
                        double dy = sy - scy;
                        double base_u = wx + dy * vx;
                        double base_v = wy + dy * vy;
                        for (int si = 0; si < 16; si++) {
                            double sx = (double)px + sub_off[si];
                            if (sx < j->rx0 || sx > j->rx1) continue;
                            hits++;
                            double dx = sx - scx;
                            float pm[3], sa;
                            bp_pat_eval_sim_rects(cur_pat, base_u + dx * ux, base_v + dx * uy,
                                                  root_pstep, pm, &sa);
                            sum_r += pm[0];
                            sum_g += pm[1];
                            sum_b += pm[2];
                            sum_a += sa;
                        }
                    }
                    if (hits == 0 || sum_a <= 1e-6f) continue;
                    float cov_a = sum_a * (1.0f / 256.0f);
                    float inv_sa = 1.0f / sum_a;
                    BP_PAT_OUT(bp_clampf(sum_r * inv_sa, 0.0f, 1.0f),
                               bp_clampf(sum_g * inv_sa, 0.0f, 1.0f),
                               bp_clampf(sum_b * inv_sa, 0.0f, 1.0f), cov_a);
                }
            }
            if (j->rep_tile_h > 0) bp_pat_replicate_row(j, py);
        }
        return NULL;
    }

    const double px_hx = 0.468850 * (fabs(ux) + fabs(vx));
    const double px_hy = 0.468850 * (fabs(uy) + fabs(vy));
    const bool try_uniform = cur_pat->ops_within_cell;

    if (j->cell_tile) {
        const float *tile = j->cell_tile;
        const int tw = j->cell_tw, th = j->cell_th;
        const double scale_u = (double)tw * cur_pat->inv_xstep;
        const double scale_v = (double)th * cur_pat->inv_ystep;
        const double du_px = ux * scale_u;
        const double dv_px = uy * scale_v;
        for (int py = j->y0; py < j->y1; py++) {
            float ycov = 1.0f;
            if (!j->exact_int_rect) {
                double oy0 = fmax((double)py, j->ry0);
                double oy1 = fmin((double)(py + 1), j->ry1);
                if (oy1 <= oy0) continue;
                ycov = (float)(oy1 - oy0);
            }
            const double cy_d = (double)py + 0.5 - scy;
            const double cx0_d = (double)j->ix0 + 0.5 - scx;
            double tu = (wx + cy_d * vx + cx0_d * ux - cur_pat->bx0) * scale_u - 0.5;
            double tv = (wy + cy_d * vy + cx0_d * uy - cur_pat->by0) * scale_v - 0.5;
            int idx = py * w + j->ix0;
            for (int px = j->ix0; px < j->ix1; px++, idx++, tu += du_px, tv += dv_px) {
                float ca = j->alpha * ycov;
                if (!j->exact_int_rect) {
                    double ox0 = fmax((double)px, j->rx0);
                    double ox1 = fmin((double)(px + 1), j->rx1);
                    if (ox1 <= ox0) continue;
                    ca *= (float)(ox1 - ox0);
                }
                if (j->clip_mask) {
                    uint8_t cm = j->clip_mask[idx];
                    if (cm == 0) continue;
                    ca *= (float)cm * (1.0f / 255.0f);
                }
                double fu = floor(tu), fv = floor(tv);
                float fx = (float)(tu - fu), fy = (float)(tv - fv);
                int ix0_t = ((int)(long long)fu) % tw;
                if (ix0_t < 0) ix0_t += tw;
                int iy0_t = ((int)(long long)fv) % th;
                if (iy0_t < 0) iy0_t += th;
                int ix1_t = (ix0_t + 1 == tw) ? 0 : (ix0_t + 1);
                int iy1_t = (iy0_t + 1 == th) ? 0 : (iy0_t + 1);
                const float *c00 = tile + ((size_t)iy0_t * (size_t)tw + (size_t)ix0_t) * 4u;
                const float *c10 = tile + ((size_t)iy0_t * (size_t)tw + (size_t)ix1_t) * 4u;
                const float *c01 = tile + ((size_t)iy1_t * (size_t)tw + (size_t)ix0_t) * 4u;
                const float *c11 = tile + ((size_t)iy1_t * (size_t)tw + (size_t)ix1_t) * 4u;
                float wx0 = 1.0f - fx, wy0 = 1.0f - fy;
                float w00 = wx0 * wy0, w10 = fx * wy0, w01 = wx0 * fy, w11 = fx * fy;
                float pa = c00[3] * w00 + c10[3] * w10 + c01[3] * w01 + c11[3] * w11;
                if (pa <= 1e-6f) continue;
                float pr = c00[0] * w00 + c10[0] * w10 + c01[0] * w01 + c11[0] * w11;
                float pg = c00[1] * w00 + c10[1] * w10 + c01[1] * w01 + c11[1] * w11;
                float pb = c00[2] * w00 + c10[2] * w10 + c01[2] * w01 + c11[2] * w11;
                float inv_pa = 1.0f / pa;
                BP_PAT_OUT(bp_clampf(pr * inv_pa, 0.0f, 1.0f),
                           bp_clampf(pg * inv_pa, 0.0f, 1.0f),
                           bp_clampf(pb * inv_pa, 0.0f, 1.0f), pa);
            }
        }
        return NULL;
    }

    /* Detect non-nested (leaf) patterns whose cell is large relative to a pixel:
     * 4x4 stratified supersampling (16 samples/px) matches 16-level AA while
     * running 16x faster than 16x16 (256 samples/px), and per-pixel op culling
     * skips empty regions of hatch/line/dot patterns in O(n_ops) with 0 samples. */
    bool is_leaf = true;
    for (int i = 0; i < cur_pat->n_ops; i++) {
        bp_pat_op_kind k = cur_pat->ops[i].kind;
        if (k == BP_PAT_OP_RECT_PAT || k == BP_PAT_OP_POLY_PAT) {
            is_leaf = false;
            break;
        }
    }
    double min_step = cur_pat->xstep < cur_pat->ystep ? cur_pat->xstep : cur_pat->ystep;
    const bool fast_leaf_4x4 = is_leaf && (root_pstep <= 0.25 * min_step);

    if (fast_leaf_4x4) {
        static const double sub4[4] = { 0.125, 0.375, 0.625, 0.875 };
        static const double rel4[4] = { -0.375, -0.125, 0.125, 0.375 };
        const double px_hx4 = 0.3755 * (fabs(ux) + fabs(vx));
        const double px_hy4 = 0.3755 * (fabs(uy) + fabs(vy));

        for (int py = j->y0; py < j->y1; py++) {
            const double cy_d = (double)py + 0.5 - scy;
            const double row_u = wx + cy_d * vx;
            const double row_v = wy + cy_d * vy;
            const bool y_inside = j->exact_int_rect || ((double)py >= j->ry0 && (double)(py + 1) <= j->ry1);
            int idx = py * w + j->ix0;

            for (int px = j->ix0; px < j->ix1; px++, idx++) {
                float ca = j->alpha;
                if (j->clip_mask) {
                    uint8_t cm = j->clip_mask[idx];
                    if (cm == 0) continue;
                    ca *= (float)cm * (1.0f / 255.0f);
                }

                const bool px_inside = y_inside && (j->exact_int_rect || ((double)px >= j->rx0 && (double)(px + 1) <= j->rx1));
                if (try_uniform && px_inside) {
                    double cx_d = (double)px + 0.5 - scx;
                    double pu = row_u + cx_d * ux;
                    double pv = row_v + cx_d * uy;
                    double wu = bp_wrap_cell(pu, cur_pat->bx0, cur_pat->cell_x1, cur_pat->xstep, cur_pat->inv_xstep);
                    double wv = bp_wrap_cell(pv, cur_pat->by0, cur_pat->cell_y1, cur_pat->ystep, cur_pat->inv_ystep);
                    double vx0 = wu - px_hx4, vx1 = wu + px_hx4;
                    double vy0 = wv - px_hy4, vy1 = wv + px_hy4;
                    if (vx0 > cur_pat->bx0 && vx1 < cur_pat->cell_x1 &&
                        vy0 > cur_pat->by0 && vy1 < cur_pat->cell_y1 &&
                        vx1 <= cur_pat->bx1 && vy1 <= cur_pat->by1) {
                        const bp_pat_op *act[32];
                        int n_act = 0;
                        bool overflow = false;
                        bool uniform_hit = false;
                        float ur = 0.0f, ug = 0.0f, ub = 0.0f;
                        for (int i = cur_pat->n_ops - 1; i >= 0; i--) {
                            const bp_pat_op *op = &cur_pat->ops[i];
                            if (vx1 < op->x0 || vx0 > op->x1 || vy1 < op->y0 || vy0 > op->y1) continue;
                            if (op->kind == BP_PAT_OP_RECT_FILL &&
                                vx0 >= op->x0 && vx1 <= op->x1 && vy0 >= op->y0 && vy1 <= op->y1) {
                                if (n_act == 0) {
                                    ur = op->rgb[0]; ug = op->rgb[1]; ub = op->rgb[2];
                                    uniform_hit = true;
                                } else if (n_act < 32) {
                                    act[n_act++] = op;
                                } else {
                                    overflow = true;
                                }
                                break;
                            }
                            if (n_act < 32) act[n_act++] = op;
                            else { overflow = true; break; }
                        }
                        if (uniform_hit) {
                            BP_PAT_OUT(ur, ug, ub, 1.0f);
                            continue;
                        }
                        if (!overflow) {
                            if (n_act == 0) continue;
                            float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f;
                            int sum_a = 0;
                            for (int sj = 0; sj < 4; sj++) {
                                double dy = rel4[sj];
                                double bu = wu + dy * vx;
                                double bv = wv + dy * vy;
                                for (int si = 0; si < 4; si++) {
                                    double dx = rel4[si];
                                    double su = bu + dx * ux;
                                    double sv = bv + dx * uy;
                                    for (int k = 0; k < n_act; k++) {
                                        const bp_pat_op *op = act[k];
                                        if (su < op->x0 || su > op->x1 || sv < op->y0 || sv > op->y1) continue;
                                        if (op->kind == BP_PAT_OP_RECT_FILL || bp_pat_op_hits(op, su, sv)) {
                                            sum_r += op->rgb[0];
                                            sum_g += op->rgb[1];
                                            sum_b += op->rgb[2];
                                            sum_a++;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (sum_a > 0) {
                                float inv_sa = 1.0f / (float)sum_a;
                                BP_PAT_OUT(bp_clampf(sum_r * inv_sa, 0.0f, 1.0f),
                                           bp_clampf(sum_g * inv_sa, 0.0f, 1.0f),
                                           bp_clampf(sum_b * inv_sa, 0.0f, 1.0f),
                                           (float)sum_a * (1.0f / 16.0f));
                            }
                            continue;
                        }
                    }
                }

                double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0;
                int hits = 0;
                for (int sj = 0; sj < 4; sj++) {
                    double sy = (double)py + sub4[sj];
                    if (!j->exact_int_rect && (sy < j->ry0 || sy > j->ry1)) continue;
                    double dy = sy - scy;
                    double base_u = wx + dy * vx;
                    double base_v = wy + dy * vy;
                    for (int si = 0; si < 4; si++) {
                        double sx = (double)px + sub4[si];
                        if (!j->exact_int_rect && (sx < j->rx0 || sx > j->rx1)) continue;
                        hits++;
                        double dx = sx - scx;
                        float pm[3], sa;
                        bp_pat_eval_sample(cur_pat, base_u + dx * ux, base_v + dx * uy,
                                           ux, uy, vx, vy, root_pstep, pm, &sa);
                        sum_r += (double)pm[0];
                        sum_g += (double)pm[1];
                        sum_b += (double)pm[2];
                        sum_a += (double)sa;
                    }
                }
                if (hits == 0 || sum_a <= 1e-6) continue;
                float cov_a = (float)(sum_a * (1.0 / 16.0));
                double inv_sa = 1.0 / sum_a;
                BP_PAT_OUT(bp_clampf((float)(sum_r * inv_sa), 0.0f, 1.0f),
                           bp_clampf((float)(sum_g * inv_sa), 0.0f, 1.0f),
                           bp_clampf((float)(sum_b * inv_sa), 0.0f, 1.0f), cov_a);
            }
        }
        return NULL;
    }

    for (int py = j->y0; py < j->y1; py++) {
        const double cy_d = (double)py + 0.5 - scy;
        const double row_u = wx + cy_d * vx;
        const double row_v = wy + cy_d * vy;
        const bool y_inside = j->exact_int_rect || ((double)py >= j->ry0 && (double)(py + 1) <= j->ry1);
        int idx = py * w + j->ix0;

        for (int px = j->ix0; px < j->ix1; px++, idx++) {
            float ca = j->alpha;
            if (j->clip_mask) {
                uint8_t cm = j->clip_mask[idx];
                if (cm == 0) continue;
                ca *= (float)cm * (1.0f / 255.0f);
            }

            const bool px_inside = y_inside && (j->exact_int_rect || ((double)px >= j->rx0 && (double)(px + 1) <= j->rx1));
            const bp_pat_node *dp = cur_pat;
            double du = 0.0, dv = 0.0, dux = ux, duy = uy, dvx = vx, dvy = vy, dpstep = root_pstep;
            bool have_dp = false;
            if (try_uniform && px_inside) {
                double cx_d = (double)px + 0.5 - scx;
                float pm[3], sa;
                if (bp_pat_eval_uniform_box(cur_pat, row_u + cx_d * ux, row_v + cx_d * uy,
                                            ux, uy, vx, vy, root_pstep, px_hx, px_hy, pm, &sa,
                                            &dp, &du, &dv, &dux, &duy, &dvx, &dvy, &dpstep)) {
                    if (sa > 1e-6f) {
                        float inv_sa = 1.0f / sa;
                        float sr = bp_clampf(pm[0] * inv_sa, 0.0f, 1.0f);
                        float sg = bp_clampf(pm[1] * inv_sa, 0.0f, 1.0f);
                        float sb = bp_clampf(pm[2] * inv_sa, 0.0f, 1.0f);
                        BP_PAT_OUT(sr, sg, sb, sa);
                    }
                    continue;
                }
                have_dp = true;
            }

            if (have_dp) {
                double dmin = dp->xstep < dp->ystep ? dp->xstep : dp->ystep;
                if (dpstep <= 0.25 * dmin) {
                    static const double rel4[4] = { -0.375, -0.125, 0.125, 0.375 };
                    double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0;
                    for (int sj = 0; sj < 4; sj++) {
                        double rdy = rel4[sj];
                        double bu = du + rdy * dvx;
                        double bv = dv + rdy * dvy;
                        for (int si = 0; si < 4; si++) {
                            double rdx = rel4[si];
                            float pm[3], sa;
                            bp_pat_eval_sample(dp, bu + rdx * dux, bv + rdx * duy,
                                               dux, duy, dvx, dvy, dpstep, pm, &sa);
                            sum_r += (double)pm[0];
                            sum_g += (double)pm[1];
                            sum_b += (double)pm[2];
                            sum_a += (double)sa;
                        }
                    }
                    if (sum_a <= 1e-6) continue;
                    float cov_a = (float)(sum_a * (1.0 / 16.0));
                    double inv_sa = 1.0 / sum_a;
                    BP_PAT_OUT(bp_clampf((float)(sum_r * inv_sa), 0.0f, 1.0f),
                               bp_clampf((float)(sum_g * inv_sa), 0.0f, 1.0f),
                               bp_clampf((float)(sum_b * inv_sa), 0.0f, 1.0f), cov_a);
                    continue;
                }
                if (dpstep <= 1.0 * dmin) {
                    static const double rel8[8] = {
                        -0.4375, -0.3125, -0.1875, -0.0625,
                         0.0625,  0.1875,  0.3125,  0.4375
                    };
                    double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0;
                    for (int sj = 0; sj < 8; sj++) {
                        double rdy = rel8[sj];
                        double bu = du + rdy * dvx;
                        double bv = dv + rdy * dvy;
                        for (int si = 0; si < 8; si++) {
                            double rdx = rel8[si];
                            float pm[3], sa;
                            bp_pat_eval_sample(dp, bu + rdx * dux, bv + rdx * duy,
                                               dux, duy, dvx, dvy, dpstep, pm, &sa);
                            sum_r += (double)pm[0];
                            sum_g += (double)pm[1];
                            sum_b += (double)pm[2];
                            sum_a += (double)sa;
                        }
                    }
                    if (sum_a <= 1e-6) continue;
                    float cov_a = (float)(sum_a * (1.0 / 64.0));
                    double inv_sa = 1.0 / sum_a;
                    BP_PAT_OUT(bp_clampf((float)(sum_r * inv_sa), 0.0f, 1.0f),
                               bp_clampf((float)(sum_g * inv_sa), 0.0f, 1.0f),
                               bp_clampf((float)(sum_b * inv_sa), 0.0f, 1.0f), cov_a);
                    continue;
                }
                static const double rel16[16] = {
                    -0.46875, -0.40625, -0.34375, -0.28125,
                    -0.21875, -0.15625, -0.09375, -0.03125,
                     0.03125,  0.09375,  0.15625,  0.21875,
                     0.28125,  0.34375,  0.40625,  0.46875
                };
                double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0;
                for (int sj = 0; sj < 16; sj++) {
                    double rdy = rel16[sj];
                    double bu = du + rdy * dvx;
                    double bv = dv + rdy * dvy;
                    for (int si = 0; si < 16; si++) {
                        double rdx = rel16[si];
                        float pm[3], sa;
                        bp_pat_eval_sample(dp, bu + rdx * dux, bv + rdx * duy,
                                           dux, duy, dvx, dvy, dpstep, pm, &sa);
                        sum_r += (double)pm[0];
                        sum_g += (double)pm[1];
                        sum_b += (double)pm[2];
                        sum_a += (double)sa;
                    }
                }
                if (sum_a <= 1e-6) continue;
                float cov_a = (float)(sum_a * (1.0 / 256.0));
                double inv_sa = 1.0 / sum_a;
                BP_PAT_OUT(bp_clampf((float)(sum_r * inv_sa), 0.0f, 1.0f),
                           bp_clampf((float)(sum_g * inv_sa), 0.0f, 1.0f),
                           bp_clampf((float)(sum_b * inv_sa), 0.0f, 1.0f), cov_a);
                continue;
            }

            double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0;
            int hits = 0;
            for (int sj = 0; sj < 16; sj++) {
                double sy = (double)py + sub_off[sj];
                if (!j->exact_int_rect && (sy < j->ry0 || sy > j->ry1)) continue;
                double dy = sy - scy;
                double base_u = wx + dy * vx;
                double base_v = wy + dy * vy;

                for (int si = 0; si < 16; si++) {
                    double sx = (double)px + sub_off[si];
                    if (!j->exact_int_rect && (sx < j->rx0 || sx > j->rx1)) continue;
                    hits++;
                    double dx = sx - scx;
                    float pm[3], sa;
                    bp_pat_eval_sample(cur_pat, base_u + dx * ux, base_v + dx * uy,
                                       ux, uy, vx, vy, root_pstep, pm, &sa);
                    sum_r += (double)pm[0];
                    sum_g += (double)pm[1];
                    sum_b += (double)pm[2];
                    sum_a += (double)sa;
                }
            }

            if (hits == 0 || sum_a <= 1e-6) continue;
            float cov_a = (float)(sum_a * (1.0 / 256.0));
            double inv_sa = 1.0 / sum_a;
            float sr = bp_clampf((float)(sum_r * inv_sa), 0.0f, 1.0f);
            float sg = bp_clampf((float)(sum_g * inv_sa), 0.0f, 1.0f);
            float sb = bp_clampf((float)(sum_b * inv_sa), 0.0f, 1.0f);
            BP_PAT_OUT(sr, sg, sb, cov_a);
        }
    }
    return NULL;
}

int bp_render_tiling_pattern_fill(bp_doc *doc, bp_arena *arena, const bp_val *pat_stm,
                                  bp_mat page_ctm, bp_mat fill_ctm,
                                  double rx0, double ry0, double rx1, double ry1,
                                  const uint8_t *clip_mask, float alpha, bp_blend_mode bm,
                                  bp_surface *surf, int num_threads) {
    (void)fill_ctm;
    if (!doc || !arena || !pat_stm || !surf || (!surf->rgba && !surf->rgba8_direct) || surf->w <= 0 || surf->h <= 0) {
        return -1;
    }

    if (rx0 > rx1) { double t = rx0; rx0 = rx1; rx1 = t; }
    if (ry0 > ry1) { double t = ry0; ry0 = ry1; ry1 = t; }

    int ix0 = (int)floor(rx0);
    int iy0 = (int)floor(ry0);
    int ix1 = (int)ceil(rx1);
    int iy1 = (int)ceil(ry1);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > surf->w) ix1 = surf->w;
    if (iy1 > surf->h) iy1 = surf->h;
    if (ix0 >= ix1 || iy0 >= iy1) return 0;

    bp_pat_cache cache;
    memset(&cache, 0, sizeof(cache));
    bp_pat_node *root = bp_parse_pattern_node(doc, arena, pat_stm, &cache, 0);
    if (!root || !root->has_inv) return -1;

    bp_mat inv_page;
    if (!bp_mat_invert(page_ctm, &inv_page)) return 0;

    double scx = 0.5 * ((double)ix0 + (double)ix1);
    double scy = 0.5 * ((double)iy0 + (double)iy1);
    /* Map device -> page -> root pattern space in 2 steps to avoid translation cancellation */
    double page_x, page_y;
    bp_mat_apply(inv_page, scx, scy, &page_x, &page_y);
    double ox, oy;
    bp_mat_apply(root->inv_matrix, page_x, page_y, &ox, &oy);

    bp_mat dev_to_pat = bp_mat_mul(inv_page, root->inv_matrix);
    double ux = dev_to_pat.a, uy = dev_to_pat.b;
    double vx = dev_to_pat.c, vy = dev_to_pat.d;
    double rw = 0.5 * ((double)ix1 - (double)ix0);
    double rh = 0.5 * ((double)iy1 - (double)iy0);

    const bp_pat_node *cur_pat = root;
    double wx = bp_wrap_cell(ox, cur_pat->bx0, cur_pat->cell_x1, cur_pat->xstep, cur_pat->inv_xstep);
    double wy = bp_wrap_cell(oy, cur_pat->by0, cur_pat->cell_y1, cur_pat->ystep, cur_pat->inv_ystep);

    bool solid_fill = false;
    float solid_rgb[3] = {0.0f, 0.0f, 0.0f};

    /* Viewport Fast-Descent for extreme zoom (e.g. 10^20x) */
    for (int depth = 0; depth < 256; depth++) {
        if (!cur_pat->ops_within_cell) break;

        double hx = fabs(ux) * rw + fabs(vx) * rh;
        double hy = fabs(uy) * rw + fabs(vy) * rh;
        if (hx >= 0.25 * cur_pat->xstep || hy >= 0.25 * cur_pat->ystep) break;

        double mx = hx + 4e-15 * (fabs(wx) + cur_pat->xstep);
        double my = hy + 4e-15 * (fabs(wy) + cur_pat->ystep);

        double vx0 = wx - mx, vx1 = wx + mx;
        double vy0 = wy - my, vy1 = wy + my;

        if (vx0 <= cur_pat->bx0 || vx1 >= cur_pat->cell_x1 ||
            vy0 <= cur_pat->by0 || vy1 >= cur_pat->cell_y1) {
            break;
        }
        if (vx1 > cur_pat->bx1 || vy1 > cur_pat->by1) break;

        bool matched_descent = false;
        bool blocked = false;
        for (int i = cur_pat->n_ops - 1; i >= 0; i--) {
            const bp_pat_op *op = &cur_pat->ops[i];
            if (vx1 < op->x0 || vx0 > op->x1 || vy1 < op->y0 || vy0 > op->y1) continue;

            if (bp_box_inside_op(op, vx0, vy0, vx1, vy1)) {
                if (op->kind == BP_PAT_OP_RECT_PAT) {
                    const bp_pat_node *ch = op->child;
                    if (ch && ch->has_inv) {
                        bool can_descend = !ch->has_transparency;
                        if (!can_descend) {
                            can_descend = true;
                            for (int j = i - 1; j >= 0; j--) {
                                const bp_pat_op *below = &cur_pat->ops[j];
                                if (!(vx1 < below->x0 || vx0 > below->x1 ||
                                      vy1 < below->y0 || vy0 > below->y1)) {
                                    can_descend = false;
                                    break;
                                }
                            }
                        }
                        if (can_descend) {
                            bp_mat im = ch->inv_matrix;
                            double nox = im.a * wx + im.c * wy + im.e;
                            double noy = im.b * wx + im.d * wy + im.f;
                            double nux = im.a * ux + im.c * uy;
                            double nuy = im.b * ux + im.d * uy;
                            double nvx = im.a * vx + im.c * vy;
                            double nvy = im.b * vx + im.d * vy;
                            cur_pat = ch;
                            ux = nux; uy = nuy; vx = nvx; vy = nvy;
                            wx = bp_wrap_cell(nox, cur_pat->bx0, cur_pat->cell_x1, cur_pat->xstep, cur_pat->inv_xstep);
                            wy = bp_wrap_cell(noy, cur_pat->by0, cur_pat->cell_y1, cur_pat->ystep, cur_pat->inv_ystep);
                            matched_descent = true;
                            break;
                        }
                    }
                } else if (op->kind == BP_PAT_OP_RECT_FILL || op->kind == BP_PAT_OP_RECT_STROKE) {
                    solid_fill = true;
                    solid_rgb[0] = op->rgb[0];
                    solid_rgb[1] = op->rgb[1];
                    solid_rgb[2] = op->rgb[2];
                    break;
                }
            }
            blocked = true;
            break;
        }

        if (solid_fill || blocked || !matched_descent) break;
    }

    bool exact_int_rect = (fabs(rx0 - (double)ix0) < 1e-6 && fabs(rx1 - (double)ix1) < 1e-6 &&
                           fabs(ry0 - (double)iy0) < 1e-6 && fabs(ry1 - (double)iy1) < 1e-6);

    bp_pat_job base_job;
    memset(&base_job, 0, sizeof(base_job));
    base_job.ix0 = ix0; base_job.ix1 = ix1;
    base_job.rx0 = rx0; base_job.ry0 = ry0;
    base_job.rx1 = rx1; base_job.ry1 = ry1;
    base_job.exact_int_rect = exact_int_rect;
    base_job.solid_fill = solid_fill;
    memcpy(base_job.solid_rgb, solid_rgb, sizeof(solid_rgb));
    base_job.cur_pat = cur_pat;
    base_job.scx = scx; base_job.scy = scy;
    base_job.wx = wx; base_job.wy = wy;
    base_job.ux = ux; base_job.uy = uy;
    base_job.vx = vx; base_job.vy = vy;
    base_job.clip_mask = clip_mask;
    base_job.alpha = alpha;
    base_job.bm = bm;
    base_job.surf = surf;

    int span_h = iy1 - iy0;
    int span_w = ix1 - ix0;

    /* General screen-space periodic tiling fast path:
     * When an axis-aligned opaque tiling pattern repeats with an exact integer screen period
     * (Px, Py) smaller than the filled rectangle, render one fundamental period tile and blit it.
     * Under a clip mask the tile is collected as raw colour and coverage instead, and blended
     * per pixel through the same path a direct render uses. */
    if (!solid_fill && exact_int_rect && !cur_pat->has_transparency &&
        alpha >= 1.0f - 1e-6f && bm == BP_BM_NORMAL && !surf->premul && surf->rgba8_direct &&
        fabs(uy) < 1e-12 && fabs(vx) < 1e-12 && fabs(ux) > 1e-18 && fabs(vy) > 1e-18) {
        double raw_px = cur_pat->xstep / fabs(ux);
        double raw_py = cur_pat->ystep / fabs(vy);
        int per_x = 0, per_y = 0;
        for (int mult = 1; mult <= 4; mult++) {
            double cx = raw_px * (double)mult;
            long long rx = llround(cx);
            if (rx >= 1 && rx <= 2048 && fabs(cx - (double)rx) < 1e-5 * (double)mult) {
                per_x = (int)rx;
                break;
            }
        }
        for (int mult = 1; mult <= 4; mult++) {
            double cy = raw_py * (double)mult;
            long long ry = llround(cy);
            if (ry >= 1 && ry <= 2048 && fabs(cy - (double)ry) < 1e-5 * (double)mult) {
                per_y = (int)ry;
                break;
            }
        }
        if (per_x > 0 && per_y > 0 &&
            (per_x < span_w || per_y < span_h) &&
            (size_t)per_x * (size_t)per_y * 2u <= (size_t)span_w * (size_t)span_h) {
            int tile_w = per_x < span_w ? per_x : span_w;
            int tile_h = per_y < span_h ? per_y : span_h;
            float *raw_tile = clip_mask ? (float *)calloc((size_t)tile_w * (size_t)tile_h * 4u, sizeof(float)) : NULL;
            if (!clip_mask || raw_tile) {
                bp_pat_job tile_job = base_job;
                int ty_off = iy0;
                if (raw_tile) {
                    /* Tile-local coordinates: tile pixel (px, py) is screen pixel (ix0 + px, iy0 + py). */
                    tile_job.raw_tile = raw_tile;
                    tile_job.raw_tile_w = tile_w;
                    tile_job.clip_mask = NULL;
                    tile_job.ix0 = 0;
                    tile_job.ix1 = tile_w;
                    tile_job.scx = scx - (double)ix0;
                    tile_job.scy = scy - (double)iy0;
                    ty_off = 0;
                } else {
                    tile_job.ix0 = ix0;
                    tile_job.ix1 = ix0 + tile_w;
                    if (cur_pat->sim_tree) {
                        tile_job.rep_span_w = span_w;
                        tile_job.rep_iy1 = iy1;
                        tile_job.rep_tile_h = tile_h;
                    }
                }
                tile_job.y0 = ty_off;
                tile_job.y1 = ty_off + tile_h;
                int tnt = num_threads > 0 ? num_threads : 1;
                if ((size_t)tile_w * (size_t)tile_h < 8192u) tnt = 1;
                if (tnt > tile_h) tnt = tile_h;
                if (tnt > 16) tnt = 16;
                if (tnt <= 1) {
                    bp_pat_worker(&tile_job);
                } else {
                    bp_pat_job tjobs[16];
                    pthread_t tths[16];
                    bool tok[16] = {0};
                    for (int t = 0; t < tnt; t++) {
                        tjobs[t] = tile_job;
                        tjobs[t].y0 = ty_off + (tile_h * t) / tnt;
                        tjobs[t].y1 = ty_off + (tile_h * (t + 1)) / tnt;
                    }
                    for (int t = 1; t < tnt; t++) {
                        if (bp_pthread_create_small(&tths[t], bp_pat_worker, &tjobs[t]) == 0) tok[t] = true;
                        else bp_pat_worker(&tjobs[t]);
                    }
                    bp_pat_worker(&tjobs[0]);
                    for (int t = 1; t < tnt; t++) {
                        if (tok[t]) pthread_join(tths[t], NULL);
                    }
                }
                if (raw_tile) {
                    /* One period of raw colour + coverage, blended through the clip mask. */
                    for (int y = iy0; y < iy1; y++) {
                        const float *trow = raw_tile + (size_t)((y - iy0) % tile_h) * (size_t)tile_w * 4u;
                        int idx = y * surf->w + ix0;
                        int tx = 0;
                        for (int x = ix0; x < ix1; x++, idx++) {
                            const float *t = trow + (size_t)tx * 4u;
                            if (++tx == tile_w) tx = 0;
                            if (!(t[3] > 0.0f)) continue;
                            uint8_t cm = clip_mask[idx];
                            if (cm == 0) continue;
                            float ca = alpha * ((float)cm * (1.0f / 255.0f));
                            bp_pat_write_px(surf, idx, t[0], t[1], t[2], ca * t[3], bm, true);
                        }
                    }
                    free(raw_tile);
                    return 0;
                }
                if (tile_job.rep_tile_h > 0) {
                    return 0;
                }
                /* Replicate tile horizontally across the first tile_h rows */
                uint8_t *dst8 = surf->rgba8_direct;
                size_t row_stride = (size_t)surf->w * 4u;
                size_t span_bytes = (size_t)span_w * 4u;
                for (int ty = 0; ty < tile_h; ty++) {
                    uint8_t *row = dst8 + (size_t)(iy0 + ty) * row_stride + (size_t)ix0 * 4u;
                    int filled = tile_w;
                    while (filled < span_w) {
                        int chunk = filled < (span_w - filled) ? filled : (span_w - filled);
                        memcpy(row + (size_t)filled * 4u, row, (size_t)chunk * 4u);
                        filled += chunk;
                    }
                }
                /* Replicate full rows vertically */
                for (int y = iy0 + tile_h; y < iy1; y++) {
                    int src_y = iy0 + ((y - iy0) % tile_h);
                    memcpy(dst8 + (size_t)y * row_stride + (size_t)ix0 * 4u,
                           dst8 + (size_t)src_y * row_stride + (size_t)ix0 * 4u,
                           span_bytes);
                }
                return 0;
            }
            free(raw_tile);
        }
    }

    /* Pattern-space periodic cell tile for tiling patterns (both leaf and nested):
     * handles non-integer periods, transparency, rotations, and arbitrary clip masks
     * in O(1) per screen pixel instead of evaluating geometry per pixel. */
    float *cell_tile = NULL;
    if (!solid_fill && !cur_pat->sim_tree && (size_t)span_w * (size_t)span_h >= 4096u) {
        double step_u = hypot(ux, vx);
        double step_v = hypot(uy, vy);
        double root_pstep = 0.5 * (hypot(ux, uy) + hypot(vx, vy));
        double min_step = cur_pat->xstep < cur_pat->ystep ? cur_pat->xstep : cur_pat->ystep;
        if (step_u > 1e-12 && step_v > 1e-12 && root_pstep <= 0.25 * min_step) {
            double raw_tw = cur_pat->xstep / step_u;
            double raw_th = cur_pat->ystep / step_v;
            int tw = (int)ceil(raw_tw * 2.0);
            int th = (int)ceil(raw_th * 2.0);
            if (tw < 16) tw = 16;
            if (th < 16) th = 16;
            if (tw <= 512 && th <= 512 && (size_t)tw * (size_t)th * 4u < (size_t)span_w * (size_t)span_h) {
                cell_tile = (float *)malloc((size_t)tw * (size_t)th * 4u * sizeof(float));
                if (cell_tile) {
                    double du_t = cur_pat->xstep / (double)tw;
                    double dv_t = cur_pat->ystep / (double)th;
                    int bnt = num_threads > 0 ? num_threads : 1;
                    if ((size_t)tw * (size_t)th < 2048u) bnt = 1;
                    if (bnt > th) bnt = th;
                    if (bnt > 16) bnt = 16;
                    bp_pat_bake_task bjobs[16];
                    for (int t = 0; t < bnt; t++) {
                        bjobs[t].pat = cur_pat;
                        bjobs[t].tile = cell_tile;
                        bjobs[t].tw = tw;
                        bjobs[t].th = th;
                        bjobs[t].y0 = (th * t) / bnt;
                        bjobs[t].y1 = (th * (t + 1)) / bnt;
                        bjobs[t].du_t = du_t;
                        bjobs[t].dv_t = dv_t;
                        bjobs[t].ux = ux; bjobs[t].uy = uy;
                        bjobs[t].vx = vx; bjobs[t].vy = vy;
                        bjobs[t].root_pstep = root_pstep;
                    }
                    if (bnt <= 1) {
                        bp_pat_bake_worker(&bjobs[0]);
                    } else {
                        bp_pool_run_range(bnt, bp_pat_bake_worker, bjobs, sizeof(bjobs[0]));
                    }
                    base_job.cell_tile = cell_tile;
                    base_job.cell_tw = tw;
                    base_job.cell_th = th;
                }
            }
        }
    }

    int nt = num_threads > 0 ? num_threads : 1;
    if ((size_t)span_w * (size_t)span_h < 4096u || solid_fill) nt = 1;
    if (nt > span_h) nt = span_h;
    if (nt > 64) nt = 64;

    if (nt <= 1) {
        base_job.y0 = iy0;
        base_job.y1 = iy1;
        bp_pat_worker(&base_job);
    } else {
        bp_pat_job jobs[64];
        pthread_t threads[64];
        bool thread_ok[64];
        memset(thread_ok, 0, sizeof(thread_ok));
        for (int t = 0; t < nt; t++) {
            jobs[t] = base_job;
            jobs[t].y0 = iy0 + (span_h * t) / nt;
            jobs[t].y1 = iy0 + (span_h * (t + 1)) / nt;
        }
        for (int t = 1; t < nt; t++) {
            if (pthread_create(&threads[t], NULL, bp_pat_worker, &jobs[t]) == 0) {
                thread_ok[t] = true;
            } else {
                bp_pat_worker(&jobs[t]);
            }
        }
        bp_pat_worker(&jobs[0]);
        for (int t = 1; t < nt; t++) {
            if (thread_ok[t]) pthread_join(threads[t], NULL);
        }
    }

    free(cell_tile);
    return 0;
}
