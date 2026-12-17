/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_internal.h"
#include "bp_par_flate.h"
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
    BP_CS_INDEXED = 4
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

static bool bp_cs_init(bp_doc *doc, bp_arena *arena, bp_val *cs_val, bp_cs_info *out) {
    memset(out, 0, sizeof(*out));
    cs_val = bp_resolve(doc, arena, cs_val);
    if (!cs_val) {
        out->kind = BP_CS_RGB;
        out->n_comps = 3;
        return false;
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
                    if (names && names->type == BP_VAL_ARRAY && names->u.arr.len > 0) {
                        n_in = names->u.arr.len;
                    }
                }
                bp_val *alt = cs_val->u.arr.items[2];
                bp_val *tint = cs_val->u.arr.items[3];
                if (!bp_cs_parse_basic(doc, arena, alt, &out->alt_kind, &out->alt_comps, 0)) {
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
            *r = bp_clampf(1.0f - (C + K), 0.0f, 1.0f);
            *g = bp_clampf(1.0f - (M + K), 0.0f, 1.0f);
            *b = bp_clampf(1.0f - (Y + K), 0.0f, 1.0f);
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
    if (cs->kind == BP_CS_TINT && cs->tint_fn) {
        double alt[8] = {0};
        bp_func_eval(cs->tint_fn, c, cs->n_comps, alt, cs->alt_comps);
        bp_basic_to_rgb(cs->alt_kind, alt, r, g, b);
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
            if (!out->arr[i]) { bp_sh_func_destroy(out); return false; }
        }
        return true;
    }
    out->single = bp_func_compile(doc, arena, fn_val);
    return out->single != NULL;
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
    const float (*rgb_lut)[3];
    const uint8_t *clip_mask;
    float alpha;
    bp_blend_mode bm;
    bp_surface *surf;
} bp_sh23_job;

static inline void bp_sh23_lut_sample(const float (*lut)[3], double sv,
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
    const float (*lut)[3] = j->rgb_lut;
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
                    double comps[8] = {0};
                    bp_sh_func_eval(j->fn, t, comps, n_comps);
                    bp_cs_to_rgb(j->cs, comps, &cr, &cg, &cb);
                }
                if (opaque_normal) {
                    float *dp = &surf->rgba[(size_t)idx * 4u];
                    dp[0] = cr; dp[1] = cg; dp[2] = cb; dp[3] = 1.0f;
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
                        float *dp = &surf->rgba[(size_t)idx * 4u];
                        dp[0] = cr; dp[1] = cg; dp[2] = cb; dp[3] = 1.0f;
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
                    double comps[8] = {0};
                    bp_sh_func_eval(j->fn, t, comps, n_comps);
                    bp_cs_to_rgb(j->cs, comps, &cr, &cg, &cb);
                }
                if (opaque_normal) {
                    float *dp = &surf->rgba[(size_t)idx * 4u];
                    dp[0] = cr; dp[1] = cg; dp[2] = cb; dp[3] = 1.0f;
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
    if (!doc || !arena || !sh_dict || !surf || !surf->rgba || surf->w <= 0 || surf->h <= 0) {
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

    bp_sh_func_set fn;
    bp_val *fn_val = bp_dict_get_resolved(doc, arena, resolved, "Function");
    if (!bp_sh_func_init(doc, arena, fn_val, &fn)) {
        bp_cs_destroy(&cs);
        return -1;
    }

    float rgb_lut[BP_SH23_LUT_N][3];
    for (int i = 0; i < BP_SH23_LUT_N; i++) {
        double sv = (double)i / (double)(BP_SH23_LUT_N - 1);
        double t = domain[0] + sv * (domain[1] - domain[0]);
        double comps[8] = {0};
        bp_sh_func_eval(&fn, t, comps, cs.n_comps);
        bp_cs_to_rgb(&cs, comps, &rgb_lut[i][0], &rgb_lut[i][1], &rgb_lut[i][2]);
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
        pthread_t threads[64];
        bool thread_ok[64];
        memset(thread_ok, 0, sizeof(thread_ok));
        for (int t = 0; t < nt; t++) {
            jobs[t] = base_job;
            jobs[t].y0 = (surf->h * t) / nt;
            jobs[t].y1 = (surf->h * (t + 1)) / nt;
        }
        for (int t = 1; t < nt; t++) {
            if (pthread_create(&threads[t], NULL, bp_sh23_worker, &jobs[t]) == 0) {
                thread_ok[t] = true;
            } else {
                bp_sh23_worker(&jobs[t]);
            }
        }
        bp_sh23_worker(&jobs[0]);
        for (int t = 1; t < nt; t++) {
            if (thread_ok[t]) pthread_join(threads[t], NULL);
        }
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
    float lut0[256], lut1[256], lut2[256];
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
        double comps[8] = {0};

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
            double cs_vals[8] = {0};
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
    float fxmin = fminf(a.dx, fminf(b.dx, c.dx));
    float fxmax = fmaxf(a.dx, fmaxf(b.dx, c.dx));
    float fymin = fminf(a.dy, fminf(b.dy, c.dy));
    float fymax = fmaxf(a.dy, fmaxf(b.dy, c.dy));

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
    const bool use_avx2 = (ix1 - ix0 >= 7);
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
#elif defined(__ARM_NEON) || defined(__aarch64__)
    const bool use_neon = (ix1 - ix0 >= 3);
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
#endif

    for (int py = iy0; py <= iy1; py++) {
        const float cy = (float)py + 0.5f;
        float e0 = a0_dy * (cy - b.dy) + a0_dx * (start_x - b.dx);
        float e1 = a1_dy * (cy - c.dy) + a1_dx * (start_x - c.dx);
        float e2 = a2_dy * (cy - a.dy) + a2_dx * (start_x - a.dx);
        size_t px_idx = (size_t)(py - out_y_base) * (size_t)w + (size_t)ix0;
        int px = ix0;

#ifdef __AVX2__
        if (use_avx2) {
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
        }
#elif defined(__ARM_NEON) || defined(__aarch64__)
        if (use_neon) {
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
        }
#endif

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
    float qymin = fminf(fminf(v00->dy, v10->dy), fminf(v01->dy, v11->dy));
    float qymax = fmaxf(fmaxf(v00->dy, v10->dy), fmaxf(v01->dy, v11->dy));
    if (qymax < f_by0 + 0.499f || qymin > f_by1 - 0.499f) return;

    float qxmin = fminf(fminf(v00->dx, v10->dx), fminf(v01->dx, v11->dx));
    float qxmax = fmaxf(fmaxf(v00->dx, v10->dx), fmaxf(v01->dx, v11->dx));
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

        const bp_mesh_vert *vrow0 = ctx->chunk_verts + (size_t)r * (size_t)vpr;
        const bp_mesh_vert *vrow1 = vrow0 + (size_t)vpr;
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
                        bp_quad_raster_band(&vrow0[qc], &vrow0[qc + 1], &vrow1[qc], &vrow1[qc + 1],
                                            w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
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
                        bp_quad_raster_band(&vrow0[qc], &vrow0[qc + 1], &vrow1[qc], &vrow1[qc + 1],
                                            w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
                    }
                }
            }
#endif
            for (; c < c1; c++) {
                bp_quad_raster_band(&vrow0[c], &vrow0[c + 1], &vrow1[c], &vrow1[c + 1],
                                    w, band_y0, band_y1, f_by0, f_by1, fw, out_y_base, out_rgba, out_rgba8);
            }
        }
    }
}

static void bp_sh5_unpack_rows_range(const bp_sh5_ctx *ctx, int r0, int r1) {
    const int vpr = ctx->vpr;
    const int n_blks = ctx->n_blks;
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
            float *dst = &surf->rgba[(size_t)idx * 4u];
            for (int px = 0; px < w; px++, bp += 4, dst += 4) {
                if (bp[3] <= 0.0f) continue;
                dst[0] = bp[0];
                dst[1] = bp[1];
                dst[2] = bp[2];
                dst[3] = 1.0f;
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
                    float *dst = &surf->rgba[(size_t)idx * 4u];
                    dst[0] = bp[0];
                    dst[1] = bp[1];
                    dst[2] = bp[2];
                    dst[3] = 1.0f;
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
    uint32_t *items;
    uint32_t len;
    uint32_t cap;
} bp_sh5_bin;

static inline void bp_sh5_bin_push(bp_sh5_bin *bin, uint32_t val) {
    if (bin->len >= bin->cap) {
        uint32_t ncap = bin->cap ? (bin->cap * 2u) : 1024u;
        uint32_t *ni = (uint32_t *)realloc(bin->items, (size_t)ncap * sizeof(uint32_t));
        if (!ni) return;
        bin->items = ni;
        bin->cap = ncap;
    }
    bin->items[bin->len++] = val;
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

static void bp_sh5_bin_rows_range(bp_sh5_pool *pool, const bp_sh5_ctx *ctx, int tid) {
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

    for (int jb = 0; jb < nj; jb++) my_bins[jb].len = 0;

#ifdef __AVX2__
    const __m256 v_y0_lo   = _mm256_set1_ps(f_cy0 + 0.499f);
    const __m256 v_y1_hi   = _mm256_set1_ps(f_cy1 - 0.499f);
    const __m256 v_x0_lo   = _mm256_set1_ps(0.499f);
    const __m256 v_x1_hi   = _mm256_set1_ps(fw - 0.499f);
    const __m256 v_half_hi = _mm256_set1_ps(0.5005f);
    const __m256 v_half_lo = _mm256_set1_ps(0.4995f);
    const __m256 v_one     = _mm256_set1_ps(1.0f);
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
        const bp_mesh_vert *vrow0 = ctx->chunk_verts + (size_t)r * (size_t)vpr;
        const bp_mesh_vert *vrow1 = vrow0 + (size_t)vpr;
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

                    float py0_a[8], py1_a[8];
                    _mm256_storeu_ps(py0_a, py0_v);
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
                        uint32_t packed = r_packed | (uint32_t)(c + lane);
                        for (int jb = jb0; jb <= jb1; jb++) bp_sh5_bin_push(&my_bins[jb], packed);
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

                    float py0_a[4], py1_a[4];
                    vst1q_f32(py0_a, py0_v);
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
                        uint32_t packed = r_packed | (uint32_t)(c + lane);
                        for (int jb = jb0; jb <= jb1; jb++) bp_sh5_bin_push(&my_bins[jb], packed);
                    }
                }
            }
#endif
            for (; c < c1; c++) {
                const bp_mesh_vert *v00 = &vrow0[c], *v10 = &vrow0[c + 1], *v01 = &vrow1[c], *v11 = &vrow1[c + 1];
                float qymin = fminf(fminf(v00->dy, v10->dy), fminf(v01->dy, v11->dy));
                float qymax = fmaxf(fmaxf(v00->dy, v10->dy), fmaxf(v01->dy, v11->dy));
                if (qymax < f_cy0 + 0.499f || qymin > f_cy1 - 0.499f) continue;
                float qxmin = fminf(fminf(v00->dx, v10->dx), fminf(v01->dx, v11->dx));
                float qxmax = fmaxf(fmaxf(v00->dx, v10->dx), fmaxf(v01->dx, v11->dx));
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
                uint32_t packed = r_packed | (uint32_t)c;
                for (int jb = jb0; jb <= jb1; jb++) bp_sh5_bin_push(&my_bins[jb], packed);
            }
        }
    }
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

    if (ctx->chunk_verts && ctx->direct_surf) {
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
                int by0 = pool->job_y0[j];
                int by1 = pool->job_y1[j];
                float f_by0 = (float)by0;
                float f_by1 = (float)by1;
                for (int src_t = 0; src_t < pool->n_workers; src_t++) {
                    const bp_sh5_bin *bin = &pool->bins[src_t][j];
                    const uint32_t *items = bin->items;
                    uint32_t n = bin->len;
                    for (uint32_t i = 0; i < n; i++) {
                        uint32_t p = items[i];
                        int r = (int)(p >> 20);
                        int qc = (int)(p & 0xFFFFFu);
                        const bp_mesh_vert *vrow0 = ctx->chunk_verts + (size_t)r * (size_t)vpr;
                        const bp_mesh_vert *vrow1 = vrow0 + (size_t)vpr;
                        bp_quad_raster_band(&vrow0[qc], &vrow0[qc + 1], &vrow1[qc], &vrow1[qc + 1],
                                            w, by0, by1, f_by0, f_by1, fw, 0, out_rgba, ctx->out_rgba8);
                    }
                }
            } else {
                bp_sh5_raster_band_chunk_verts(ctx, pool->job_y0[j], pool->job_y1[j], 0, out_rgba, ctx->out_rgba8);
            }
        }
    } else if (ctx->chunk_verts) {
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
            if (ctx->chunk_verts && actual_nj > 1 && ctx->nrows <= 1024 && ctx->vpr <= (1 << 20)) {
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
    bp_sh5_pf_slot slots[32];
} bp_sh5_pf_ctx;

static int bp_sh5_pf_on_chunk(int tid, uint64_t global_off,
                              const uint8_t *data, size_t len, void *vctx) {
    (void)global_off;
    bp_sh5_pf_ctx *pc = (bp_sh5_pf_ctx *)vctx;
    if (tid < 0 || tid >= 32) return -1;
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
    if (!doc || !arena || !sh_stm || !surf || (!surf->rgba && !out_rgba8) || surf->w <= 0 || surf->h <= 0) {
        return -1;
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
    const bool use_streaming = (resolved->u.stream.data_len > 262144u) &&
                               bp_stream_is_pure_flate(doc, arena, dict);

    if (use_streaming) {
        bool tight_mem = (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 128u * 1024u * 1024u);
        size_t max_chunk_bytes = tight_mem ? (1u * 1024u * 1024u) : (6u * 1024u * 1024u);
        size_t max_verts_bytes = tight_mem ? (2u * 1024u * 1024u) : (20u * 1024u * 1024u);
        int chunk_rows = tight_mem ? 32 : 224;
        if (row_bytes > 0 && (size_t)chunk_rows * row_bytes > max_chunk_bytes) {
            chunk_rows = (int)(max_chunk_bytes / row_bytes);
            if (chunk_rows < 8) chunk_rows = 8;
        }
        size_t vert_stride = sizeof(bp_mesh_vert) + 2u * sizeof(float);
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

        uint8_t *ring_mem = (uint8_t *)malloc((size_t)ring_slots * buf_bytes);
        uint8_t *prev_row = (uint8_t *)malloc(row_bytes);
        float *row_ymin = (float *)malloc((size_t)(chunk_rows + 1) * sizeof(float));
        float *row_ymax = (float *)malloc((size_t)(chunk_rows + 1) * sizeof(float));
        bp_mesh_vert *chunk_verts = (bp_mesh_vert *)malloc((size_t)(chunk_rows + 1) * (size_t)vpr * sizeof(bp_mesh_vert));
        float *chunk_dx = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)vpr * sizeof(float));
        float *chunk_dy = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)vpr * sizeof(float));
        float *blk_ymin = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)n_blks * sizeof(float));
        float *blk_ymax = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)n_blks * sizeof(float));
        float *blk_xmin = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)n_blks * sizeof(float));
        float *blk_xmax = (float *)malloc((size_t)(chunk_rows + 1) * (size_t)n_blks * sizeof(float));
        bp_flate_stream *fs = bp_flate_stream_open(doc, resolved->u.stream.data_off, resolved->u.stream.data_len);

        if (ring_mem && prev_row && row_ymin && row_ymax && chunk_verts && chunk_dx && chunk_dy &&
            blk_ymin && blk_ymax && blk_xmin && blk_xmax && fs) {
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
                    pc.n_slots = pf_nt;
                    pc.row_bytes = row_bytes;
                    pc.chunk_bytes = chunk_bytes;
                    pc.stage_buf = ring_mem; /* reuse first slot buffer of size (chunk_rows + 1) * row_bytes */
                    pc.prev_row = prev_row;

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
                    pfo.chunk_comp_bytes = (doc->mem_budget_bytes >= 512u * 1024u * 1024u) ? (512u * 1024u) : (256u * 1024u);
                    pfo.on_chunk = bp_sh5_pf_on_chunk;
                    pfo.on_wave = bp_sh5_pf_on_wave;
                    pfo.ctx = &pc;

                    uint64_t pf_tot = 0;
                    if (bp_par_flate_run(&pfo, &pf_tot) == 0) {
                        if (pc.stage_got >= row_bytes) bp_sh5_pf_flush_stage(&pc);
                        done_pf = true;
                    }
                }

                if (!done_pf) {
                    bp_sh5_ring rg;
                    memset(&rg, 0, sizeof(rg));
                    pthread_mutex_init(&rg.mu, NULL);
                    pthread_cond_init(&rg.cv_data, NULL);
                    pthread_cond_init(&rg.cv_space, NULL);
                    rg.fs = fs;
                    rg.row_bytes = row_bytes;
                    rg.chunk_bytes = chunk_bytes;
                    for (int s = 0; s < ring_slots; s++) {
                        rg.slots[s] = ring_mem + (size_t)s * buf_bytes;
                    }

                    pthread_t prod_th;
                    bool prod_ok = false;
                    if (ring_slots >= 2) {
                        prod_ok = (bp_pthread_create_small(&prod_th, bp_sh5_ring_prod, &rg) == 0);
                    }

                    bool has_prev = false;
                    bool sync_eof = false;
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

            bp_flate_stream_close(fs);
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
    bp_surface dummy = {w, h, NULL, false, NULL};
    return bp_render_shading_type5_impl(doc, arena, sh_stm, ctm, NULL, 1.0f, BP_BM_NORMAL, &dummy, out_rgba8, num_threads);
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
};

typedef struct bp_pat_cache {
    bp_pat_node **nodes;
    int len;
    int cap;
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
    int fill_cs;   /* 0=gray, 1=rgb, 2=cmyk */
    int stroke_cs;
} bp_pat_gstate;

typedef struct bp_pat_operand {
    bool is_name;
    double num;
    char name[64];
} bp_pat_operand;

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
        bool all_disjoint_rects = true;
        for (int s = 0; s < path->sub_len; s++) {
            if (!bp_detect_axis_rect(path->pts + path->subs[s].start,
                                     path->subs[s].count, true,
                                     &rbox[s][0], &rbox[s][1], &rbox[s][2], &rbox[s][3])) {
                all_disjoint_rects = false;
                break;
            }
            for (int t = 0; t < s; t++) {
                if (!(rbox[s][2] <= rbox[t][0] || rbox[t][2] <= rbox[s][0] ||
                      rbox[s][3] <= rbox[t][1] || rbox[t][3] <= rbox[s][1])) {
                    all_disjoint_rects = false;
                    break;
                }
            }
            if (!all_disjoint_rects) break;
        }
        if (all_disjoint_rects) {
            for (int s = 0; s < path->sub_len; s++) {
                bp_pat_op op;
                memset(&op, 0, sizeof(op));
                op.x0 = rbox[s][0]; op.y0 = rbox[s][1];
                op.x1 = rbox[s][2]; op.y1 = rbox[s][3];
                if (gs->fill_is_pat && gs->fill_pat) {
                    op.kind = BP_PAT_OP_RECT_PAT;
                    op.child = gs->fill_pat;
                } else {
                    op.kind = BP_PAT_OP_RECT_FILL;
                    memcpy(op.rgb, gs->fill_rgb, sizeof(op.rgb));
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
        if (sub.count < 3) continue;
        for (int i = 0; i < sub.count; i++) {
            int j = (i + 1) % sub.count;
            double x0 = op->pts[sub.start + i].x, y0 = op->pts[sub.start + i].y;
            double x1 = op->pts[sub.start + j].x, y1 = op->pts[sub.start + j].y;
            if (y0 <= v) {
                if (y1 > v) {
                    if ((x1 - x0) * (v - y0) - (u - x0) * (y1 - y0) > 0.0) winding++;
                }
            } else {
                if (y1 <= v) {
                    if ((x1 - x0) * (v - y0) - (u - x0) * (y1 - y0) < 0.0) winding--;
                }
            }
        }
    }
    return op->even_odd ? ((winding & 1) != 0) : (winding != 0);
}

static inline bool bp_pat_point_in_stroke_poly(const bp_pat_op *op, double u, double v) {
    double hw2 = op->hw * op->hw;
    for (int s = 0; s < op->n_subs; s++) {
        const bp_pat_subpath sub = op->subs[s];
        if (sub.count < 2) continue;
        int n_edges = sub.closed ? sub.count : (sub.count - 1);
        for (int i = 0; i < n_edges; i++) {
            int j = (i + 1) % sub.count;
            double x0 = op->pts[sub.start + i].x, y0 = op->pts[sub.start + i].y;
            double x1 = op->pts[sub.start + j].x, y1 = op->pts[sub.start + j].y;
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
    node->cutoff_pstep = 0.6 * (xstep < ystep ? xstep : ystep);
    node->matrix = mat;
    node->has_inv = bp_mat_invert(mat, &node->inv_matrix);
    node->all_rects = true;
    node->ops_within_cell = true;
    node->computing = true;

    bp_pat_cache_add(cache, arena, node);

    bp_val *res = bp_dict_get_resolved(doc, arena, dict, "Resources");
    bp_val *pat_res = res ? bp_dict_get_resolved(doc, arena, res, "Pattern") : NULL;

    size_t stm_len = 0;
    uint8_t *stm_data = bp_decode_stream(doc, arena, resolved, &stm_len);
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
                if (strcmp(nm, "DeviceGray") == 0) gs->fill_cs = 0;
                else if (strcmp(nm, "DeviceRGB") == 0) gs->fill_cs = 1;
                else if (strcmp(nm, "DeviceCMYK") == 0) gs->fill_cs = 2;
            } else if (strcmp(kw, "CS") == 0 && n_ops >= 1 && ops[n_ops - 1].is_name) {
                const char *nm = ops[n_ops - 1].name;
                if (strcmp(nm, "DeviceGray") == 0) gs->stroke_cs = 0;
                else if (strcmp(nm, "DeviceRGB") == 0) gs->stroke_cs = 1;
                else if (strcmp(nm, "DeviceCMYK") == 0) gs->stroke_cs = 2;
            } else if ((strcmp(kw, "scn") == 0 || strcmp(kw, "sc") == 0) && n_ops >= 1) {
                if (ops[n_ops - 1].is_name && pat_res) {
                    bp_val *child_stm = bp_dict_get_resolved(doc, arena, pat_res, ops[n_ops - 1].name);
                    gs->fill_pat = child_stm ? bp_parse_pattern_node(doc, arena, child_stm, cache, depth + 1) : NULL;
                    gs->fill_is_pat = (gs->fill_pat != NULL);
                } else {
                    if (n_ops >= 4 && gs->fill_cs == 2) {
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
                    if (n_ops >= 4 && gs->stroke_cs == 2) {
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
            }

            n_ops = 0;
        }

        bp_pp_free(&path);
        free(stm_data);
    }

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

    node->computing = false;
    return node;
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
                                           float *out_pm_rgb, float *out_a) {
    for (int depth = 0; depth < 128; depth++) {
        if (pstep >= p->cutoff_pstep) {
            float ca = p->mean_a;
            out_pm_rgb[0] = p->mean_rgb[0] * ca;
            out_pm_rgb[1] = p->mean_rgb[1] * ca;
            out_pm_rgb[2] = p->mean_rgb[2] * ca;
            *out_a = ca;
            return true;
        }
        if (!p->ops_within_cell) return false;

        double wu = bp_wrap_cell(u, p->bx0, p->cell_x1, p->xstep, p->inv_xstep);
        double wv = bp_wrap_cell(v, p->by0, p->cell_y1, p->ystep, p->inv_ystep);

        double vx0 = wu - hx, vx1 = wu + hx;
        double vy0 = wv - hy, vy1 = wv + hy;
        if (vx0 <= p->bx0 || vx1 >= p->cell_x1 ||
            vy0 <= p->by0 || vy1 >= p->cell_y1 ||
            vx1 > p->bx1 || vy1 > p->by1) {
            return false;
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
                return false;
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
                return false;
            }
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
} bp_pat_job;

static inline void bp_pat_write_px(bp_surface *surf, int idx,
                                   float sr, float sg, float sb, float sa,
                                   bp_blend_mode bm, bool fast_norm) {
    if (fast_norm && sa >= 1.0f - 1e-6f) {
        float *dst = &surf->rgba[(size_t)idx * 4u];
        dst[0] = sr;
        dst[1] = sg;
        dst[2] = sb;
        dst[3] = 1.0f;
    } else {
        bp_composite_pixel(surf, idx, sr, sg, sb, sa, bm);
    }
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

    static const double sub_off[4] = {0.125, 0.375, 0.625, 0.875};
    const double scx = j->scx, scy = j->scy;
    const double wx = j->wx, wy = j->wy;
    const double ux = j->ux, uy = j->uy, vx = j->vx, vy = j->vy;
    const bp_pat_node *cur_pat = j->cur_pat;
    const double root_pstep = 0.5 * (sqrt(ux * ux + uy * uy) + sqrt(vx * vx + vy * vy));

    if (cur_pat->sim_tree) {
        const double px_hx0 = 0.3751 * (fabs(ux) + fabs(vx));
        const double px_hy0 = 0.3751 * (fabs(uy) + fabs(vy));
        const double px_rad = 0.5304 * root_pstep;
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
                            bp_pat_write_px(surf, idx, pm[0], pm[1], pm[2], ca * sa, j->bm, fast_norm);
                        }
                        continue;
                    }

                    /* All 16 subsamples (4x4) lie inside dp's cell; prefilter active rects if inside dp cell */
                    static const double c_rel[2] = {-0.375, 0.375};
                    static const double s_rel[4] = {-0.375, -0.125, 0.125, 0.375};
                    double pu_ext = 0.3751 * (fabs(dux) + fabs(dvx));
                    double pv_ext = 0.3751 * (fabs(duy) + fabs(dvy));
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

                    float c_pm[4][3];
                    float c_a[4];
                    int ci = 0;
                    if (use_act) {
                        for (int sj = 0; sj < 2; sj++) {
                            double dy = c_rel[sj];
                            double base_u = du + dy * dvx;
                            double base_v = dv + dy * dvy;
                            for (int si = 0; si < 2; si++, ci++) {
                                double dx = c_rel[si];
                                bp_pat_eval_sim_rects_nowrap_act(dp, base_u + dx * dux, base_v + dx * duy,
                                                                 dpstep, act, n_act, c_pm[ci], &c_a[ci]);
                            }
                        }
                    } else {
                        for (int sj = 0; sj < 2; sj++) {
                            double dy = c_rel[sj];
                            double base_u = du + dy * dvx;
                            double base_v = dv + dy * dvy;
                            for (int si = 0; si < 2; si++, ci++) {
                                double dx = c_rel[si];
                                bp_pat_eval_sim_rects(dp, base_u + dx * dux, base_v + dx * duy,
                                                      dpstep, c_pm[ci], &c_a[ci]);
                            }
                        }
                    }

                    bool same = (fabsf(c_a[0] - c_a[1]) < 1e-4f && fabsf(c_a[0] - c_a[2]) < 1e-4f && fabsf(c_a[0] - c_a[3]) < 1e-4f);
                    if (same) {
                        for (int k = 0; k < 3; k++) {
                            if (fabsf(c_pm[0][k] - c_pm[1][k]) > 1e-4f ||
                                fabsf(c_pm[0][k] - c_pm[2][k]) > 1e-4f ||
                                fabsf(c_pm[0][k] - c_pm[3][k]) > 1e-4f) {
                                same = false;
                                break;
                            }
                        }
                    }
                    if (same) {
                        if (c_a[0] > 1e-6f) {
                            bp_pat_write_px(surf, idx, c_pm[0][0], c_pm[0][1], c_pm[0][2],
                                            ca * c_a[0], j->bm, fast_norm);
                        }
                        continue;
                    }

                    float sum_r = c_pm[0][0] + c_pm[1][0] + c_pm[2][0] + c_pm[3][0];
                    float sum_g = c_pm[0][1] + c_pm[1][1] + c_pm[2][1] + c_pm[3][1];
                    float sum_b = c_pm[0][2] + c_pm[1][2] + c_pm[2][2] + c_pm[3][2];
                    float sum_a = c_a[0] + c_a[1] + c_a[2] + c_a[3];
                    for (int sj = 0; sj < 4; sj++) {
                        double dy = s_rel[sj];
                        double base_u = du + dy * dvx;
                        double base_v = dv + dy * dvy;
                        for (int si = 0; si < 4; si++) {
                            if ((sj == 0 || sj == 3) && (si == 0 || si == 3)) continue;
                            double dx = s_rel[si];
                            float spm[3], ssa;
                            if (use_act) {
                                bp_pat_eval_sim_rects_nowrap_act(dp, base_u + dx * dux, base_v + dx * duy,
                                                                 dpstep, act, n_act, spm, &ssa);
                            } else {
                                bp_pat_eval_sim_rects(dp, base_u + dx * dux, base_v + dx * duy,
                                                      dpstep, spm, &ssa);
                            }
                            sum_r += spm[0];
                            sum_g += spm[1];
                            sum_b += spm[2];
                            sum_a += ssa;
                        }
                    }
                    if (sum_a <= 1e-6f) continue;
                    float cov_a = sum_a * (1.0f / 16.0f);
                    float inv_sa = 1.0f / sum_a;
                    bp_pat_write_px(surf, idx,
                                    bp_clampf(sum_r * inv_sa, 0.0f, 1.0f),
                                    bp_clampf(sum_g * inv_sa, 0.0f, 1.0f),
                                    bp_clampf(sum_b * inv_sa, 0.0f, 1.0f),
                                    ca * cov_a, j->bm, fast_norm);
                } else {
                    float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f, sum_a = 0.0f;
                    int hits = 0;
                    for (int sj = 0; sj < 4; sj++) {
                        double sy = (double)py + sub_off[sj];
                        if (sy < j->ry0 || sy > j->ry1) continue;
                        double dy = sy - scy;
                        double base_u = wx + dy * vx;
                        double base_v = wy + dy * vy;
                        for (int si = 0; si < 4; si++) {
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
                    float cov_a = sum_a * (1.0f / 16.0f);
                    float inv_sa = 1.0f / sum_a;
                    bp_pat_write_px(surf, idx,
                                    bp_clampf(sum_r * inv_sa, 0.0f, 1.0f),
                                    bp_clampf(sum_g * inv_sa, 0.0f, 1.0f),
                                    bp_clampf(sum_b * inv_sa, 0.0f, 1.0f),
                                    ca * cov_a, j->bm, fast_norm);
                }
            }
        }
        return NULL;
    }

    const double px_hx = 0.3751 * (fabs(ux) + fabs(vx));
    const double px_hy = 0.3751 * (fabs(uy) + fabs(vy));
    const bool try_uniform = cur_pat->ops_within_cell;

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

            if (try_uniform && (y_inside && (j->exact_int_rect || ((double)px >= j->rx0 && (double)(px + 1) <= j->rx1)))) {
                double cx_d = (double)px + 0.5 - scx;
                float pm[3], sa;
                if (bp_pat_eval_uniform_box(cur_pat, row_u + cx_d * ux, row_v + cx_d * uy,
                                            ux, uy, vx, vy, root_pstep, px_hx, px_hy, pm, &sa)) {
                    if (sa > 1e-6f) {
                        float inv_sa = 1.0f / sa;
                        float sr = bp_clampf(pm[0] * inv_sa, 0.0f, 1.0f);
                        float sg = bp_clampf(pm[1] * inv_sa, 0.0f, 1.0f);
                        float sb = bp_clampf(pm[2] * inv_sa, 0.0f, 1.0f);
                        bp_pat_write_px(surf, idx, sr, sg, sb, ca * sa, j->bm, fast_norm);
                    }
                    continue;
                }
            }

            float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f, sum_a = 0.0f;
            int hits = 0;

            if (y_inside && (j->exact_int_rect || ((double)px >= j->rx0 && (double)(px + 1) <= j->rx1))) {
                static const double c_off[2] = {0.125, 0.875};
                float c_pm[4][3];
                float c_a[4];
                int ci = 0;
                for (int sj = 0; sj < 2; sj++) {
                    double dy = (double)py + c_off[sj] - scy;
                    double base_u = wx + dy * vx;
                    double base_v = wy + dy * vy;
                    for (int si = 0; si < 2; si++, ci++) {
                        double dx = (double)px + c_off[si] - scx;
                        bp_pat_eval_sample(cur_pat, base_u + dx * ux, base_v + dx * uy,
                                           ux, uy, vx, vy, root_pstep, c_pm[ci], &c_a[ci]);
                    }
                }
                bool same = (fabsf(c_a[0] - c_a[1]) < 1e-4f && fabsf(c_a[0] - c_a[2]) < 1e-4f && fabsf(c_a[0] - c_a[3]) < 1e-4f);
                if (same) {
                    for (int k = 0; k < 3; k++) {
                        if (fabsf(c_pm[0][k] - c_pm[1][k]) > 1e-4f ||
                            fabsf(c_pm[0][k] - c_pm[2][k]) > 1e-4f ||
                            fabsf(c_pm[0][k] - c_pm[3][k]) > 1e-4f) {
                            same = false;
                            break;
                        }
                    }
                }
                if (same) {
                    if (c_a[0] > 1e-6f) {
                        float inv_sa = 1.0f / c_a[0];
                        bp_pat_write_px(surf, idx,
                                        bp_clampf(c_pm[0][0] * inv_sa, 0.0f, 1.0f),
                                        bp_clampf(c_pm[0][1] * inv_sa, 0.0f, 1.0f),
                                        bp_clampf(c_pm[0][2] * inv_sa, 0.0f, 1.0f),
                                        ca * c_a[0], j->bm, fast_norm);
                    }
                    continue;
                }
                /* Reuse the 4 corners and evaluate only the remaining 12 subsamples */
                sum_r = c_pm[0][0] + c_pm[1][0] + c_pm[2][0] + c_pm[3][0];
                sum_g = c_pm[0][1] + c_pm[1][1] + c_pm[2][1] + c_pm[3][1];
                sum_b = c_pm[0][2] + c_pm[1][2] + c_pm[2][2] + c_pm[3][2];
                sum_a = c_a[0] + c_a[1] + c_a[2] + c_a[3];
                hits = 4;
                for (int sj = 0; sj < 4; sj++) {
                    double dy = (double)py + sub_off[sj] - scy;
                    double base_u = wx + dy * vx;
                    double base_v = wy + dy * vy;
                    for (int si = 0; si < 4; si++) {
                        if ((sj == 0 || sj == 3) && (si == 0 || si == 3)) continue;
                        hits++;
                        double dx = (double)px + sub_off[si] - scx;
                        float pm[3], sa;
                        bp_pat_eval_sample(cur_pat, base_u + dx * ux, base_v + dx * uy,
                                           ux, uy, vx, vy, root_pstep, pm, &sa);
                        sum_r += pm[0];
                        sum_g += pm[1];
                        sum_b += pm[2];
                        sum_a += sa;
                    }
                }
            } else {
                for (int sj = 0; sj < 4; sj++) {
                    double sy = (double)py + sub_off[sj];
                    if (!j->exact_int_rect && (sy < j->ry0 || sy > j->ry1)) continue;
                    double dy = sy - scy;
                    double base_u = wx + dy * vx;
                    double base_v = wy + dy * vy;

                    for (int si = 0; si < 4; si++) {
                        double sx = (double)px + sub_off[si];
                        if (!j->exact_int_rect && (sx < j->rx0 || sx > j->rx1)) continue;
                        hits++;
                        double dx = sx - scx;
                        float pm[3], sa;
                        bp_pat_eval_sample(cur_pat, base_u + dx * ux, base_v + dx * uy,
                                           ux, uy, vx, vy, root_pstep, pm, &sa);
                        sum_r += pm[0];
                        sum_g += pm[1];
                        sum_b += pm[2];
                        sum_a += sa;
                    }
                }
            }

            if (hits == 0 || sum_a <= 1e-6f) continue;
            float inv_16 = 1.0f / 16.0f;
            float cov_a = sum_a * inv_16;
            float inv_sa = 1.0f / sum_a;
            float sr = bp_clampf(sum_r * inv_sa, 0.0f, 1.0f);
            float sg = bp_clampf(sum_g * inv_sa, 0.0f, 1.0f);
            float sb = bp_clampf(sum_b * inv_sa, 0.0f, 1.0f);
            bp_pat_write_px(surf, idx, sr, sg, sb, ca * cov_a, j->bm, fast_norm);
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
    if (!doc || !arena || !pat_stm || !surf || !surf->rgba || surf->w <= 0 || surf->h <= 0) {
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

    return 0;
}
