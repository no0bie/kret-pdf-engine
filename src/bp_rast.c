/* SPDX-License-Identifier: AGPL-3.0-only */
#ifdef __linux__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "bp_internal.h"
#include <ctype.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wunused-parameter"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif

#define STB_TRUETYPE_IMPLEMENTATION
#include "../third_party/stb_truetype.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* ============================================================================
 * 1. Path Builder
 * ============================================================================ */

bool bp_path_grow_pts(bp_path *p, int extra) {
    if (p->pt_len + extra <= p->pt_cap) return true;
    int ncap = p->pt_cap ? (p->pt_cap >= 262144 ? p->pt_cap + (p->pt_cap >> 2) : p->pt_cap * 2) : 64;
    while (ncap < p->pt_len + extra) {
        ncap = (ncap >= 262144) ? (ncap + (ncap >> 2)) : (ncap * 2);
    }
    size_t new_bytes = (size_t)ncap * sizeof(bp_pt);
#ifdef __linux__
    /* Above 256 KiB, use mmap + mremap so growing million-point paths never
     * temporarily doubles peak RSS via glibc realloc copy. */
    if (new_bytes >= (256u * 1024u)) {
        size_t page_sz = 4096u;
        size_t map_bytes = (new_bytes + page_sz - 1u) & ~(page_sz - 1u);
        if (p->pts_mmap_bytes > 0) {
            void *np = mremap(p->pts, p->pts_mmap_bytes, map_bytes, MREMAP_MAYMOVE);
            if (np == MAP_FAILED) return false;
            p->pts = (bp_pt *)np;
            p->pts_mmap_bytes = map_bytes;
            p->pt_cap = (int)(map_bytes / sizeof(bp_pt));
            return true;
        } else {
            void *np = mmap(NULL, map_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (np == MAP_FAILED) return false;
            if (p->pts && p->pt_len > 0) {
                memcpy(np, p->pts, (size_t)p->pt_len * sizeof(bp_pt));
            }
            free(p->pts);
            p->pts = (bp_pt *)np;
            p->pts_mmap_bytes = map_bytes;
            p->pt_cap = (int)(map_bytes / sizeof(bp_pt));
            return true;
        }
    }
#endif
    bp_pt *np = (bp_pt *)realloc(p->pts, new_bytes);
    if (!np) return false;
    p->pts = np;
    p->pt_cap = ncap;
    return true;
}

bool bp_path_grow_subs(bp_path *p, int extra) {
    if (p->sub_len + extra <= p->sub_cap) return true;
    int ncap = p->sub_cap ? p->sub_cap * 2 : 16;
    while (ncap < p->sub_len + extra) ncap *= 2;
    bp_subpath *ns = (bp_subpath *)realloc(p->subs, (size_t)ncap * sizeof(bp_subpath));
    if (!ns) return false;
    p->subs = ns;
    p->sub_cap = ncap;
    return true;
}

void bp_path_init(bp_path *p) {
    memset(p, 0, sizeof(*p));
}

void bp_path_reset(bp_path *p) {
    p->pt_len = 0;
    p->sub_len = 0;
    p->cur_x = 0.0;
    p->cur_y = 0.0;
    p->has_cur = false;
}

void bp_path_free(bp_path *p) {
#ifdef __linux__
    if (p->pts_mmap_bytes > 0 && p->pts) {
        munmap(p->pts, p->pts_mmap_bytes);
    } else {
        free(p->pts);
    }
#else
    free(p->pts);
#endif
    free(p->subs);
    memset(p, 0, sizeof(*p));
}

typedef struct bp_cubic_frame {
    double x0, y0, x1, y1, x2, y2, x3, y3;
    int depth;
} bp_cubic_frame;

static double pt_to_seg_dist(double px, double py,
                             double ax, double ay, double bx, double by,
                             double ux, double uy, double len) {
    double vx = px - ax;
    double vy = py - ay;
    double proj = vx * ux + vy * uy;
    if (proj < 0.0) return hypot(vx, vy);
    if (proj > len) return hypot(px - bx, py - by);
    return fabs(vx * uy - vy * ux);
}

void bp_path_cubic(bp_path *p, double x1, double y1, double x2, double y2,
                   double x3, double y3, double flatness) {
    if (!p->has_cur || p->sub_len == 0) {
        bp_path_move(p, x3, y3);
        return;
    }
    if (BP_SUB_CLOSED(&p->subs[p->sub_len - 1])) {
        bp_path_move(p, p->cur_x, p->cur_y);
    }
    if (flatness <= 0.0) flatness = 0.25;

    bp_cubic_frame stack[64];
    int sp = 0;
    stack[sp++] = (bp_cubic_frame){p->cur_x, p->cur_y, x1, y1, x2, y2, x3, y3, 0};

    while (sp > 0) {
        bp_cubic_frame f = stack[--sp];
        bool flat = (f.depth >= 10);
        if (!flat) {
            double dx = f.x3 - f.x0;
            double dy = f.y3 - f.y0;
            double d2 = dx * dx + dy * dy;
            double dist1, dist2;
            if (d2 < 1e-18) {
                dist1 = hypot(f.x1 - f.x0, f.y1 - f.y0);
                dist2 = hypot(f.x2 - f.x0, f.y2 - f.y0);
            } else {
                double len = sqrt(d2);
                double inv_len = 1.0 / len;
                double ux = dx * inv_len;
                double uy = dy * inv_len;
                dist1 = pt_to_seg_dist(f.x1, f.y1, f.x0, f.y0, f.x3, f.y3, ux, uy, len);
                dist2 = pt_to_seg_dist(f.x2, f.y2, f.x0, f.y0, f.x3, f.y3, ux, uy, len);
            }
            if (dist1 <= flatness && dist2 <= flatness) {
                flat = true;
            }
        }

        if (flat || sp + 2 > 64) {
            bp_path_line(p, f.x3, f.y3);
        } else {
            double x01 = 0.5 * (f.x0 + f.x1);
            double y01 = 0.5 * (f.y0 + f.y1);
            double x12 = 0.5 * (f.x1 + f.x2);
            double y12 = 0.5 * (f.y1 + f.y2);
            double x23 = 0.5 * (f.x2 + f.x3);
            double y23 = 0.5 * (f.y2 + f.y3);
            double x012 = 0.5 * (x01 + x12);
            double y012 = 0.5 * (y01 + y12);
            double x123 = 0.5 * (x12 + x23);
            double y123 = 0.5 * (y12 + y23);
            double xm = 0.5 * (x012 + x123);
            double ym = 0.5 * (y012 + y123);

            /* Push right half first so left half is popped and emitted first */
            stack[sp++] = (bp_cubic_frame){xm, ym, x123, y123, x23, y23, f.x3, f.y3, f.depth + 1};
            stack[sp++] = (bp_cubic_frame){f.x0, f.y0, x01, y01, x012, y012, xm, ym, f.depth + 1};
        }
    }
}

/* ============================================================================
 * 2. ISO 32000-2 Blend Modes & Compositing
 * ============================================================================ */

static bp_blend_mode parse_single_blend_name(const char *s) {
    if (!s) return BP_BM_NORMAL;
    if (s[0] == '/') s++;
    if (strcmp(s, "Normal") == 0 || strcmp(s, "Compatible") == 0) return BP_BM_NORMAL;
    if (strcmp(s, "Multiply") == 0) return BP_BM_MULTIPLY;
    if (strcmp(s, "Screen") == 0) return BP_BM_SCREEN;
    if (strcmp(s, "Overlay") == 0) return BP_BM_OVERLAY;
    if (strcmp(s, "Darken") == 0) return BP_BM_DARKEN;
    if (strcmp(s, "Lighten") == 0) return BP_BM_LIGHTEN;
    if (strcmp(s, "ColorDodge") == 0) return BP_BM_COLOR_DODGE;
    if (strcmp(s, "ColorBurn") == 0) return BP_BM_COLOR_BURN;
    if (strcmp(s, "HardLight") == 0) return BP_BM_HARD_LIGHT;
    if (strcmp(s, "SoftLight") == 0) return BP_BM_SOFT_LIGHT;
    if (strcmp(s, "Difference") == 0) return BP_BM_DIFFERENCE;
    if (strcmp(s, "Exclusion") == 0) return BP_BM_EXCLUSION;
    if (strcmp(s, "Hue") == 0) return BP_BM_HUE;
    if (strcmp(s, "Saturation") == 0) return BP_BM_SATURATION;
    if (strcmp(s, "Color") == 0) return BP_BM_COLOR;
    if (strcmp(s, "Luminosity") == 0) return BP_BM_LUMINOSITY;
    return (bp_blend_mode)-1;
}

bp_blend_mode bp_parse_blend_mode(const bp_val *v) {
    if (!v) return BP_BM_NORMAL;
    if (v->type == BP_VAL_NAME) {
        bp_blend_mode bm = parse_single_blend_name(v->u.str.s);
        return (int)bm >= 0 ? bm : BP_BM_NORMAL;
    }
    if (v->type == BP_VAL_ARRAY) {
        for (int i = 0; i < v->u.arr.len; i++) {
            const bp_val *it = v->u.arr.items[i];
            if (it && it->type == BP_VAL_NAME) {
                bp_blend_mode bm = parse_single_blend_name(it->u.str.s);
                if ((int)bm >= 0) return bm;
            }
        }
    }
    return BP_BM_NORMAL;
}

static inline float blend_lum(const float c[3]) {
    return 0.30f * c[0] + 0.59f * c[1] + 0.11f * c[2];
}

static inline void blend_clip_color(float c[3]) {
    float l = blend_lum(c);
    float n = fminf(c[0], fminf(c[1], c[2]));
    float x = fmaxf(c[0], fmaxf(c[1], c[2]));
    if (n < 0.0f) {
        float d = l - n;
        if (d > 1e-7f) {
            c[0] = l + (((c[0] - l) * l) / d);
            c[1] = l + (((c[1] - l) * l) / d);
            c[2] = l + (((c[2] - l) * l) / d);
        } else {
            c[0] = c[1] = c[2] = l;
        }
    }
    if (x > 1.0f) {
        float d = x - l;
        if (d > 1e-7f) {
            c[0] = l + (((c[0] - l) * (1.0f - l)) / d);
            c[1] = l + (((c[1] - l) * (1.0f - l)) / d);
            c[2] = l + (((c[2] - l) * (1.0f - l)) / d);
        } else {
            c[0] = c[1] = c[2] = l;
        }
    }
}

static inline void blend_set_lum(float c[3], float l) {
    float d = l - blend_lum(c);
    c[0] += d;
    c[1] += d;
    c[2] += d;
    blend_clip_color(c);
}

static inline float blend_sat(const float c[3]) {
    return fmaxf(c[0], fmaxf(c[1], c[2])) - fminf(c[0], fminf(c[1], c[2]));
}

static inline void blend_set_sat(float c[3], float s) {
    int idx[3] = {0, 1, 2};
    if (c[idx[0]] > c[idx[1]]) { int t = idx[0]; idx[0] = idx[1]; idx[1] = t; }
    if (c[idx[1]] > c[idx[2]]) { int t = idx[1]; idx[1] = idx[2]; idx[2] = t; }
    if (c[idx[0]] > c[idx[1]]) { int t = idx[0]; idx[0] = idx[1]; idx[1] = t; }
    int imin = idx[0], imid = idx[1], imax = idx[2];
    if (c[imax] > c[imin]) {
        c[imid] = (((c[imid] - c[imin]) * s) / (c[imax] - c[imin]));
        c[imax] = s;
    } else {
        c[imid] = 0.0f;
        c[imax] = 0.0f;
    }
    c[imin] = 0.0f;
}

static inline float blend_sep_chan(bp_blend_mode bm, float cb, float cs) {
    switch (bm) {
    case BP_BM_MULTIPLY:
        return cb * cs;
    case BP_BM_SCREEN:
        return cb + cs - cb * cs;
    case BP_BM_OVERLAY:
        return (cb <= 0.5f) ? (2.0f * cb * cs) : (1.0f - 2.0f * (1.0f - cb) * (1.0f - cs));
    case BP_BM_DARKEN:
        return fminf(cb, cs);
    case BP_BM_LIGHTEN:
        return fmaxf(cb, cs);
    case BP_BM_COLOR_DODGE:
        if (cb <= 0.0f) return 0.0f;
        if (cs >= 1.0f) return 1.0f;
        return fminf(1.0f, cb / (1.0f - cs));
    case BP_BM_COLOR_BURN:
        if (cb >= 1.0f) return 1.0f;
        if (cs <= 0.0f) return 0.0f;
        return 1.0f - fminf(1.0f, (1.0f - cb) / cs);
    case BP_BM_HARD_LIGHT:
        return (cs <= 0.5f) ? (2.0f * cb * cs) : (1.0f - 2.0f * (1.0f - cb) * (1.0f - cs));
    case BP_BM_SOFT_LIGHT:
        if (cs <= 0.5f) {
            return cb - (1.0f - 2.0f * cs) * cb * (1.0f - cb);
        } else {
            float d = (cb <= 0.25f) ? (((16.0f * cb - 12.0f) * cb + 4.0f) * cb) : sqrtf(cb);
            return cb + (2.0f * cs - 1.0f) * (d - cb);
        }
    case BP_BM_DIFFERENCE:
        return fabsf(cb - cs);
    case BP_BM_EXCLUSION:
        return cb + cs - 2.0f * cb * cs;
    default:
        return cs;
    }
}

static inline void blend_rgb_inline(bp_blend_mode bm, float br, float bg, float bb,
                                    float sr, float sg, float sb,
                                    float *or_, float *og, float *ob) {
    if (bm == BP_BM_NORMAL) {
        *or_ = sr; *og = sg; *ob = sb;
        return;
    }
    br = bp_clampf(br, 0.0f, 1.0f);
    bg = bp_clampf(bg, 0.0f, 1.0f);
    bb = bp_clampf(bb, 0.0f, 1.0f);
    sr = bp_clampf(sr, 0.0f, 1.0f);
    sg = bp_clampf(sg, 0.0f, 1.0f);
    sb = bp_clampf(sb, 0.0f, 1.0f);

    if (bm <= BP_BM_EXCLUSION) {
        *or_ = blend_sep_chan(bm, br, sr);
        *og = blend_sep_chan(bm, bg, sg);
        *ob = blend_sep_chan(bm, bb, sb);
        return;
    }

    float cb[3] = {br, bg, bb};
    float cs[3] = {sr, sg, sb};
    float out[3];

    switch (bm) {
    case BP_BM_HUE:
        out[0] = cs[0]; out[1] = cs[1]; out[2] = cs[2];
        blend_set_sat(out, blend_sat(cb));
        blend_set_lum(out, blend_lum(cb));
        break;
    case BP_BM_SATURATION:
        out[0] = cb[0]; out[1] = cb[1]; out[2] = cb[2];
        blend_set_sat(out, blend_sat(cs));
        blend_set_lum(out, blend_lum(cb));
        break;
    case BP_BM_COLOR:
        out[0] = cs[0]; out[1] = cs[1]; out[2] = cs[2];
        blend_set_lum(out, blend_lum(cb));
        break;
    case BP_BM_LUMINOSITY:
        out[0] = cb[0]; out[1] = cb[1]; out[2] = cb[2];
        blend_set_lum(out, blend_lum(cs));
        break;
    default:
        out[0] = sr; out[1] = sg; out[2] = sb;
        break;
    }

    *or_ = bp_clampf(out[0], 0.0f, 1.0f);
    *og = bp_clampf(out[1], 0.0f, 1.0f);
    *ob = bp_clampf(out[2], 0.0f, 1.0f);
}

void bp_blend_rgb(bp_blend_mode bm, float br, float bg, float bb,
                  float sr, float sg, float sb, float *or_, float *og, float *ob) {
    blend_rgb_inline(bm, br, bg, bb, sr, sg, sb, or_, og, ob);
}

static inline void composite_straight_px(float *dst, float sr, float sg, float sb,
                                         float sa, bp_blend_mode bm) {
    if (sa <= 1e-7f) return;
    if (sa > 1.0f) sa = 1.0f;

    if (bm == BP_BM_NORMAL) {
        if (sa >= 0.9999f) {
            dst[0] = sr;
            dst[1] = sg;
            dst[2] = sb;
            dst[3] = 1.0f;
            return;
        }
        float ba = dst[3];
        if (ba <= 1e-7f) {
            dst[0] = sr;
            dst[1] = sg;
            dst[2] = sb;
            dst[3] = sa;
            return;
        }
        if (ba >= 0.9999f) {
            float inv_sa = 1.0f - sa;
            dst[0] = dst[0] * inv_sa + sr * sa;
            dst[1] = dst[1] * inv_sa + sg * sa;
            dst[2] = dst[2] * inv_sa + sb * sa;
            dst[3] = 1.0f;
            return;
        }
        float ar = sa + ba * (1.0f - sa);
        if (ar > 1e-7f) {
            float inv_ar = 1.0f / ar;
            float bw = ba * (1.0f - sa);
            dst[0] = (dst[0] * bw + sr * sa) * inv_ar;
            dst[1] = (dst[1] * bw + sg * sa) * inv_ar;
            dst[2] = (dst[2] * bw + sb * sa) * inv_ar;
            dst[3] = ar;
        }
        return;
    }

    float ba = dst[3];
    if (ba <= 1e-7f) {
        dst[0] = sr;
        dst[1] = sg;
        dst[2] = sb;
        dst[3] = sa;
        return;
    }
    float ar = sa + ba * (1.0f - sa);
    if (ar > 1e-7f) {
        float bl_r, bl_g, bl_b;
        blend_rgb_inline(bm, dst[0], dst[1], dst[2], sr, sg, sb, &bl_r, &bl_g, &bl_b);
        float wb = (1.0f - sa) * ba;
        float ws = (1.0f - ba) * sa;
        float wbl = sa * ba;
        float inv_ar = 1.0f / ar;
        dst[0] = (wb * dst[0] + ws * sr + wbl * bl_r) * inv_ar;
        dst[1] = (wb * dst[1] + ws * sg + wbl * bl_g) * inv_ar;
        dst[2] = (wb * dst[2] + ws * sb + wbl * bl_b) * inv_ar;
        dst[3] = ar;
    }
}

void bp_composite_pixel(bp_surface *surf, int idx, float sr, float sg, float sb,
                        float sa, bp_blend_mode bm) {
    if (!surf || !surf->rgba || idx < 0 || idx >= surf->w * surf->h) return;
    float *dst = &surf->rgba[(size_t)idx * 4];
    if (!surf->premul) {
        composite_straight_px(dst, sr, sg, sb, sa, bm);
        return;
    }
    /* Premultiplied destination fallback */
    if (sa <= 1e-7f) return;
    if (sa > 1.0f) sa = 1.0f;
    float ba = dst[3];
    float br = (ba > 1e-7f) ? dst[0] / ba : 0.0f;
    float bg = (ba > 1e-7f) ? dst[1] / ba : 0.0f;
    float bb = (ba > 1e-7f) ? dst[2] / ba : 0.0f;
    float tmp[4] = {br, bg, bb, ba};
    composite_straight_px(tmp, sr, sg, sb, sa, bm);
    dst[0] = tmp[0] * tmp[3];
    dst[1] = tmp[1] * tmp[3];
    dst[2] = tmp[2] * tmp[3];
    dst[3] = tmp[3];
}

typedef struct comp_surf_task {
    bp_surface *dst;
    const bp_surface *src;
    const float *smask_lum;
    float group_alpha;
    bp_blend_mode bm;
    int dx0, dy0;
    int w, y0, y1;
} comp_surf_task;

static void *comp_surf_worker(void *arg) {
    comp_surf_task *t = (comp_surf_task *)arg;
    int w = t->w;
    int dx0 = t->dx0;
    int dy0 = t->dy0;
    bool src_premul = t->src->premul;
    bool dst_premul = t->dst->premul;
    bool src_u8 = (!t->src->rgba && t->src->rgba8_direct != NULL);
    const float inv255 = 1.0f / 255.0f;
    for (int y = t->y0; y < t->y1; y++) {
        size_t row_off = (size_t)(dy0 + y) * (size_t)t->dst->w + (size_t)dx0;
        size_t src_row_off = (size_t)y * (size_t)t->src->w;
        for (int x = 0; x < w; x++) {
            size_t di = row_off + (size_t)x;
            size_t si = src_row_off + (size_t)x;
            float sp0, sp1, sp2, sa;
            if (src_u8) {
                const uint8_t *up = &t->src->rgba8_direct[si * 4];
                if (up[3] == 0) continue;
                sp0 = (float)up[0] * inv255;
                sp1 = (float)up[1] * inv255;
                sp2 = (float)up[2] * inv255;
                sa  = (float)up[3] * inv255;
            } else {
                const float *sp = &t->src->rgba[si * 4];
                sa = sp[3];
                if (sa <= 1e-7f) continue;
                sp0 = sp[0]; sp1 = sp[1]; sp2 = sp[2];
            }
            float sr, sg, sb;
            if (src_premul) {
                float inv = 1.0f / sa;
                sr = bp_clampf(sp0 * inv, 0.0f, 1.0f);
                sg = bp_clampf(sp1 * inv, 0.0f, 1.0f);
                sb = bp_clampf(sp2 * inv, 0.0f, 1.0f);
            } else {
                sr = sp0;
                sg = sp1;
                sb = sp2;
            }
            sa *= t->group_alpha;
            if (t->smask_lum) {
                sa *= bp_clampf(t->smask_lum[di], 0.0f, 1.0f);
            }
            if (sa <= 1e-7f) continue;
            if (!dst_premul) {
                composite_straight_px(&t->dst->rgba[di * 4], sr, sg, sb, sa, t->bm);
            } else {
                bp_composite_pixel(t->dst, (int)di, sr, sg, sb, sa, t->bm);
            }
        }
    }
    return NULL;
}

void bp_composite_surface_offset(bp_surface *dst, const bp_surface *src, int dx0, int dy0,
                                 const float *smask_lum, float group_alpha,
                                 bp_blend_mode bm, int num_threads) {
    if (!dst || !src || !dst->rgba || (!src->rgba && !src->rgba8_direct) || group_alpha <= 1e-7f) return;
    if (dx0 < 0 || dy0 < 0 || dx0 >= dst->w || dy0 >= dst->h) return;
    int max_w = dst->w - dx0;
    int max_h = dst->h - dy0;
    int w = max_w < src->w ? max_w : src->w;
    int h = max_h < src->h ? max_h : src->h;
    if (w <= 0 || h <= 0) return;

    int nt = num_threads > 1 ? num_threads : 1;
    if (nt > h) nt = h;
    if (h < 64 || (size_t)w * h < 16384) nt = 1;

    if (nt == 1) {
        comp_surf_task t = {dst, src, smask_lum, group_alpha, bm, dx0, dy0, w, 0, h};
        comp_surf_worker(&t);
        return;
    }

    if (nt > 64) nt = 64;
    pthread_t threads[64];
    bool thread_ok[64] = {0};
    comp_surf_task tasks[64];
    for (int i = 0; i < nt; i++) {
        int y0 = (int)((int64_t)h * i / nt);
        int y1 = (int)((int64_t)h * (i + 1) / nt);
        tasks[i] = (comp_surf_task){dst, src, smask_lum, group_alpha, bm, dx0, dy0, w, y0, y1};
    }
    for (int i = 1; i < nt; i++) {
        if (bp_pthread_create_small(&threads[i], comp_surf_worker, &tasks[i]) == 0) {
            thread_ok[i] = true;
        } else {
            comp_surf_worker(&tasks[i]);
        }
    }
    comp_surf_worker(&tasks[0]);
    for (int i = 1; i < nt; i++) {
        if (thread_ok[i]) pthread_join(threads[i], NULL);
    }
}

void bp_composite_surface(bp_surface *dst, const bp_surface *src, const float *smask_lum,
                          float group_alpha, bp_blend_mode bm, int num_threads) {
    bp_composite_surface_offset(dst, src, 0, 0, smask_lum, group_alpha, bm, num_threads);
}

typedef struct comp_affine_task {
    bp_surface *dst;
    const bp_surface *src;
    bp_mat dst_to_src;
    const float *smask_lum;
    float alpha;
    bp_blend_mode bm;
    int x0, x1, y0, y1;
} comp_affine_task;

static inline void fetch_premul_tap(const bp_surface *src, int x, int y, float out[4]) {
    if (!src->rgba && src->rgba8_direct) {
        const uint8_t *p = &src->rgba8_direct[((size_t)y * (size_t)src->w + (size_t)x) * 4];
        const float inv255 = 1.0f / 255.0f;
        if (src->premul) {
            out[0] = (float)p[0] * inv255;
            out[1] = (float)p[1] * inv255;
            out[2] = (float)p[2] * inv255;
            out[3] = (float)p[3] * inv255;
        } else {
            float a = (float)p[3] * inv255;
            out[0] = (float)p[0] * inv255 * a;
            out[1] = (float)p[1] * inv255 * a;
            out[2] = (float)p[2] * inv255 * a;
            out[3] = a;
        }
        return;
    }
    const float *p = &src->rgba[((size_t)y * (size_t)src->w + (size_t)x) * 4];
    if (src->premul) {
        out[0] = p[0];
        out[1] = p[1];
        out[2] = p[2];
        out[3] = p[3];
    } else {
        float a = p[3];
        out[0] = p[0] * a;
        out[1] = p[1] * a;
        out[2] = p[2] * a;
        out[3] = a;
    }
}

static inline void comp_affine_row_spec(bp_surface *dst, const bp_surface *src,
                                        bp_mat m, const float *smask_lum,
                                        float alpha, bp_blend_mode bm,
                                        int py, int x0, int x1,
                                        bool src_premul, bool dst_premul, bool has_smask) {
    int sw = src->w, sh = src->h, dw = dst->w;
    const float *src_rgba = src->rgba;
    const uint8_t *src_u8 = (!src_rgba) ? src->rgba8_direct : NULL;
    float *dst_rgba = dst->rgba;
    const float inv255 = 1.0f / 255.0f;

    double cy = (double)py + 0.5;
    double sx_row = m.c * cy + m.e;
    double sy_row = m.d * cy + m.f;

    int rx0 = x0, rx1 = x1;
    if (fabs(m.a) > 1e-12) {
        double xa = (-sx_row) / m.a - 0.5;
        double xb = ((double)sw - sx_row) / m.a - 0.5;
        int r0 = (m.a > 0.0) ? ((int)floor(xa) - 1) : ((int)floor(xb) - 1);
        int r1 = (m.a > 0.0) ? ((int)ceil(xb) + 1) : ((int)ceil(xa) + 1);
        if (r0 > rx0) rx0 = r0;
        if (r1 < rx1) rx1 = r1;
    }
    if (fabs(m.b) > 1e-12) {
        double ya = (-sy_row) / m.b - 0.5;
        double yb = ((double)sh - sy_row) / m.b - 0.5;
        int r0 = (m.b > 0.0) ? ((int)floor(ya) - 1) : ((int)floor(yb) - 1);
        int r1 = (m.b > 0.0) ? ((int)ceil(yb) + 1) : ((int)ceil(ya) + 1);
        if (r0 > rx0) rx0 = r0;
        if (r1 < rx1) rx1 = r1;
    }
    if (rx0 >= rx1) return;

    size_t row_di = (size_t)py * (size_t)dw;
    for (int px = rx0; px < rx1; px++) {
        double cx = (double)px + 0.5;
        double sx = m.a * cx + sx_row;
        double sy = m.b * cx + sy_row;
        if (sx < 0.0 || sx >= (double)sw || sy < 0.0 || sy >= (double)sh) continue;

        double fx = sx - 0.5;
        double fy = sy - 0.5;
        int ix0 = (int)(fx + 1.0) - 1;
        int iy0 = (int)(fy + 1.0) - 1;
        float tx = (float)(fx - (double)ix0);
        float ty = (float)(fy - (double)iy0);

        float w00 = (1.0f - tx) * (1.0f - ty);
        float w10 = tx * (1.0f - ty);
        float w01 = (1.0f - tx) * ty;
        float w11 = tx * ty;

        float pr, pg, pb, pa;
        if (ix0 >= 0 && ix0 + 1 < sw && iy0 >= 0 && iy0 + 1 < sh) {
            if (src_u8) {
                const uint8_t *u00 = src_u8 + ((size_t)iy0 * (size_t)sw + (size_t)ix0) * 4;
                const uint8_t *u10 = u00 + 4;
                const uint8_t *u01 = u00 + (size_t)sw * 4;
                const uint8_t *u11 = u01 + 4;
                if ((u00[3] | u10[3] | u01[3] | u11[3]) == 0) continue;
                pr = ((float)u00[0] * w00 + (float)u10[0] * w10 + (float)u01[0] * w01 + (float)u11[0] * w11) * inv255;
                pg = ((float)u00[1] * w00 + (float)u10[1] * w10 + (float)u01[1] * w01 + (float)u11[1] * w11) * inv255;
                pb = ((float)u00[2] * w00 + (float)u10[2] * w10 + (float)u01[2] * w01 + (float)u11[2] * w11) * inv255;
                pa = ((float)u00[3] * w00 + (float)u10[3] * w10 + (float)u01[3] * w01 + (float)u11[3] * w11) * inv255;
            } else {
            const float *p00 = src_rgba + ((size_t)iy0 * (size_t)sw + (size_t)ix0) * 4;
            const float *p10 = p00 + 4;
            const float *p01 = p00 + (size_t)sw * 4;
            const float *p11 = p01 + 4;
            if (src_premul) {
                pr = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
                pg = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
                pb = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;
                pa = p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11;
            } else {
                float a00 = p00[3], a10 = p10[3], a01 = p01[3], a11 = p11[3];
                if (a00 >= 0.999999f && a10 >= 0.999999f && a01 >= 0.999999f && a11 >= 0.999999f) {
                    float sr = bp_clampf(p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11, 0.0f, 1.0f);
                    float sg = bp_clampf(p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11, 0.0f, 1.0f);
                    float sb = bp_clampf(p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11, 0.0f, 1.0f);
                    size_t di = row_di + (size_t)px;
                    float sa = alpha;
                    if (has_smask) {
                        sa *= bp_clampf(smask_lum[di], 0.0f, 1.0f);
                        if (sa <= 1e-7f) continue;
                    }
                    if (!dst_premul) {
                        composite_straight_px(&dst_rgba[di * 4], sr, sg, sb, sa, bm);
                    } else {
                        bp_composite_pixel(dst, (int)di, sr, sg, sb, sa, bm);
                    }
                    continue;
                }
                pr = p00[0] * (a00 * w00) + p10[0] * (a10 * w10) + p01[0] * (a01 * w01) + p11[0] * (a11 * w11);
                pg = p00[1] * (a00 * w00) + p10[1] * (a10 * w10) + p01[1] * (a01 * w01) + p11[1] * (a11 * w11);
                pb = p00[2] * (a00 * w00) + p10[2] * (a10 * w10) + p01[2] * (a01 * w01) + p11[2] * (a11 * w11);
                pa = a00 * w00 + a10 * w10 + a01 * w01 + a11 * w11;
            }
            }
        } else {
            int cx0 = ix0 < 0 ? 0 : (ix0 >= sw ? sw - 1 : ix0);
            int cx1 = (ix0 + 1) < 0 ? 0 : ((ix0 + 1) >= sw ? sw - 1 : (ix0 + 1));
            int cy0 = iy0 < 0 ? 0 : (iy0 >= sh ? sh - 1 : iy0);
            int cy1 = (iy0 + 1) < 0 ? 0 : ((iy0 + 1) >= sh ? sh - 1 : (iy0 + 1));
            float p00[4], p10[4], p01[4], p11[4];
            fetch_premul_tap(src, cx0, cy0, p00);
            fetch_premul_tap(src, cx1, cy0, p10);
            fetch_premul_tap(src, cx0, cy1, p01);
            fetch_premul_tap(src, cx1, cy1, p11);
            pr = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
            pg = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
            pb = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;
            pa = p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11;
        }
        if (pa <= 1e-7f) continue;

        float inv_a = 1.0f / pa;
        float sr = bp_clampf(pr * inv_a, 0.0f, 1.0f);
        float sg = bp_clampf(pg * inv_a, 0.0f, 1.0f);
        float sb = bp_clampf(pb * inv_a, 0.0f, 1.0f);

        size_t di = row_di + (size_t)px;
        float sa = bp_clampf(pa, 0.0f, 1.0f) * alpha;
        if (has_smask) {
            sa *= bp_clampf(smask_lum[di], 0.0f, 1.0f);
        }
        if (sa <= 1e-7f) continue;

        if (!dst_premul) {
            composite_straight_px(&dst_rgba[di * 4], sr, sg, sb, sa, bm);
        } else {
            bp_composite_pixel(dst, (int)di, sr, sg, sb, sa, bm);
        }
    }
}

static void comp_affine_loop(bp_surface *dst, const bp_surface *src,
                             bp_mat m, const float *smask_lum,
                             float alpha, bp_blend_mode bm,
                             int x0, int x1, int y0, int y1,
                             bool src_premul, bool dst_premul, bool has_smask) {
    for (int py = y0; py < y1; py++) {
        comp_affine_row_spec(dst, src, m, smask_lum, alpha, bm, py, x0, x1,
                             src_premul, dst_premul, has_smask);
    }
}

static void *comp_affine_worker(void *arg) {
    comp_affine_task *t = (comp_affine_task *)arg;
    const bp_surface *src = t->src;
    bp_surface *dst = t->dst;
    bp_mat m = t->dst_to_src;
    const float *smask = t->smask_lum;
    float alpha = t->alpha;
    bp_blend_mode bm = t->bm;
    bool src_premul = src->premul;
    bool dst_premul = dst->premul;
    bool has_smask = (smask != NULL);

    if (!has_smask && !dst_premul) {
        if (src_premul) {
            switch (bm) {
            case BP_BM_NORMAL:     comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_NORMAL, t->x0, t->x1, t->y0, t->y1, true, false, false); return NULL;
            case BP_BM_MULTIPLY:   comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_MULTIPLY, t->x0, t->x1, t->y0, t->y1, true, false, false); return NULL;
            case BP_BM_SCREEN:     comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_SCREEN, t->x0, t->x1, t->y0, t->y1, true, false, false); return NULL;
            case BP_BM_DIFFERENCE: comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_DIFFERENCE, t->x0, t->x1, t->y0, t->y1, true, false, false); return NULL;
            case BP_BM_LUMINOSITY: comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_LUMINOSITY, t->x0, t->x1, t->y0, t->y1, true, false, false); return NULL;
            default:               comp_affine_loop(dst, src, m, NULL, alpha, bm, t->x0, t->x1, t->y0, t->y1, true, false, false); return NULL;
            }
        } else {
            switch (bm) {
            case BP_BM_NORMAL:     comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_NORMAL, t->x0, t->x1, t->y0, t->y1, false, false, false); return NULL;
            case BP_BM_MULTIPLY:   comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_MULTIPLY, t->x0, t->x1, t->y0, t->y1, false, false, false); return NULL;
            case BP_BM_SCREEN:     comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_SCREEN, t->x0, t->x1, t->y0, t->y1, false, false, false); return NULL;
            case BP_BM_DIFFERENCE: comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_DIFFERENCE, t->x0, t->x1, t->y0, t->y1, false, false, false); return NULL;
            case BP_BM_LUMINOSITY: comp_affine_loop(dst, src, m, NULL, alpha, BP_BM_LUMINOSITY, t->x0, t->x1, t->y0, t->y1, false, false, false); return NULL;
            default:               comp_affine_loop(dst, src, m, NULL, alpha, bm, t->x0, t->x1, t->y0, t->y1, false, false, false); return NULL;
            }
        }
    }

    comp_affine_loop(dst, src, m, smask, alpha, bm, t->x0, t->x1, t->y0, t->y1,
                     src_premul, dst_premul, has_smask);
    return NULL;
}

void bp_composite_surface_affine(bp_surface *dst, const bp_surface *src,
                                 bp_mat src_to_dst, const float *smask_lum,
                                 float alpha, bp_blend_mode bm, int num_threads) {
    if (!dst || !src || !dst->rgba || (!src->rgba && !src->rgba8_direct) ||
        src->w <= 0 || src->h <= 0 || dst->w <= 0 || dst->h <= 0 || alpha <= 1e-7f) {
        return;
    }
    bp_mat dst_to_src;
    if (!bp_mat_invert(src_to_dst, &dst_to_src)) return;

    double corners[4][2] = {
        {0.0, 0.0},
        {(double)src->w, 0.0},
        {0.0, (double)src->h},
        {(double)src->w, (double)src->h}
    };
    double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
    for (int i = 0; i < 4; i++) {
        double dx, dy;
        bp_mat_apply(src_to_dst, corners[i][0], corners[i][1], &dx, &dy);
        if (dx < minx) minx = dx;
        if (dx > maxx) maxx = dx;
        if (dy < miny) miny = dy;
        if (dy > maxy) maxy = dy;
    }

    int x0 = (int)floor(minx) - 1;
    int y0 = (int)floor(miny) - 1;
    int x1 = (int)ceil(maxx) + 1;
    int y1 = (int)ceil(maxy) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > dst->w) x1 = dst->w;
    if (y1 > dst->h) y1 = dst->h;
    if (x0 >= x1 || y0 >= y1) return;

    int bh = y1 - y0;
    int bw = x1 - x0;
    int nt = num_threads > 1 ? num_threads : 1;
    if (nt > bh) nt = bh;
    if (bh < 64 || (size_t)bw * bh < 65536) nt = 1;

    if (nt == 1) {
        comp_affine_task t = {dst, src, dst_to_src, smask_lum, alpha, bm, x0, x1, y0, y1};
        comp_affine_worker(&t);
        return;
    }

    if (nt > 64) nt = 64;
    pthread_t threads[64];
    bool thread_ok[64] = {0};
    comp_affine_task tasks[64];
    for (int i = 0; i < nt; i++) {
        int ty0 = y0 + (int)((int64_t)bh * i / nt);
        int ty1 = y0 + (int)((int64_t)bh * (i + 1) / nt);
        tasks[i] = (comp_affine_task){dst, src, dst_to_src, smask_lum, alpha, bm, x0, x1, ty0, ty1};
    }
    for (int i = 1; i < nt; i++) {
        if (bp_pthread_create_small(&threads[i], comp_affine_worker, &tasks[i]) == 0) {
            thread_ok[i] = true;
        } else {
            comp_affine_worker(&tasks[i]);
        }
    }
    comp_affine_worker(&tasks[0]);
    for (int i = 1; i < nt; i++) {
        if (thread_ok[i]) pthread_join(threads[i], NULL);
    }
}

/* ============================================================================
 * 3. Analytical AA Fill Rasterizer & Clip
 * ============================================================================ */

/* Fast Path 2: Dense thin multi-subpath polygon fill (e.g. needle meshes) */
typedef struct thin_tri {
    float mx, my;
    float ax, ay;
    float inv_ax, inv_ay;
    float s0, s1;
    float twice_area;
} thin_tri;

typedef struct thin_extract_task {
    const bp_path *path;
    bp_mat ctm;
    thin_tri *tris;
    int w, h;
    int s0, s1;
} thin_extract_task;

typedef struct thin_fill_shared {
    const thin_tri *tris;
    int num_tris;
    float *area_buf;
    bp_surface *surf;
    const uint8_t *clip_mask;
    float r, g, b, a;
    bp_blend_mode bm;
    int num_bands;
    pthread_mutex_t mu;
    int next_band;
} thin_fill_shared;

static inline void build_thin_tri(bp_pt p0, bp_pt p1, bp_pt p2, int w, int h, thin_tri *out) {
    double d01 = (p1.x - p0.x) * (p1.x - p0.x) + (p1.y - p0.y) * (p1.y - p0.y);
    double d12 = (p2.x - p1.x) * (p2.x - p1.x) + (p2.y - p1.y) * (p2.y - p1.y);
    double d20 = (p0.x - p2.x) * (p0.x - p2.x) + (p0.y - p2.y) * (p0.y - p2.y);

    bp_pt b0, b1, tip;
    if (d01 <= d12 && d01 <= d20) {
        b0 = p0; b1 = p1; tip = p2;
    } else if (d12 <= d20) {
        b0 = p1; b1 = p2; tip = p0;
    } else {
        b0 = p2; b1 = p0; tip = p1;
    }

    double twice_area = fabs((b1.x - b0.x) * (tip.y - b0.y) - (b1.y - b0.y) * (tip.x - b0.x));
    if (twice_area <= 1e-12) {
        out->twice_area = 0.0f;
        return;
    }

    float mx = (float)(0.5 * (b0.x + b1.x));
    float my = (float)(0.5 * (b0.y + b1.y));
    float ax = (float)(tip.x - 0.5 * (b0.x + b1.x));
    float ay = (float)(tip.y - 0.5 * (b0.y + b1.y));
    float inv_ax = (fabsf(ax) > 1e-6f) ? (1.0f / ax) : 0.0f;
    float inv_ay = (fabsf(ay) > 1e-6f) ? (1.0f / ay) : 0.0f;

    float s0 = 0.0f, s1 = 1.0f;
    float fw = (float)w, fh = (float)h;
    if (inv_ay != 0.0f) {
        float ya = (0.0f - my) * inv_ay;
        float yb = (fh - my) * inv_ay;
        if (ay < 0.0f) { float tmp = ya; ya = yb; yb = tmp; }
        if (ya > s0) s0 = ya;
        if (yb < s1) s1 = yb;
        if (s0 >= s1) { out->twice_area = 0.0f; return; }
    } else if (my < 0.0f || my >= fh) {
        out->twice_area = 0.0f;
        return;
    }

    if (inv_ax != 0.0f) {
        float xa = (0.0f - mx) * inv_ax;
        float xb = (fw - mx) * inv_ax;
        if (ax < 0.0f) { float tmp = xa; xa = xb; xb = tmp; }
        if (xa > s0) s0 = xa;
        if (xb < s1) s1 = xb;
        if (s0 >= s1) { out->twice_area = 0.0f; return; }
    } else if (mx < 0.0f || mx >= fw) {
        out->twice_area = 0.0f;
        return;
    }

    out->mx = mx;
    out->my = my;
    out->ax = ax;
    out->ay = ay;
    out->inv_ax = inv_ax;
    out->inv_ay = inv_ay;
    out->s0 = s0;
    out->s1 = s1;
    out->twice_area = (float)twice_area;
}

static void *thin_extract_worker(void *arg) {
    thin_extract_task *t = (thin_extract_task *)arg;
    const bp_path *path = t->path;
    bp_mat m = t->ctm;
    thin_tri *tris = t->tris;
    int w = t->w, h = t->h;
    for (int si = t->s0; si < t->s1; si++) {
        const bp_subpath *sub = &path->subs[si];
        bp_pt sp0 = path->pts[sub->start + 0];
        bp_pt sp1 = path->pts[sub->start + 1];
        bp_pt sp2 = path->pts[sub->start + 2];
        bp_pt p0 = {m.a * sp0.x + m.c * sp0.y + m.e, m.b * sp0.x + m.d * sp0.y + m.f};
        bp_pt p1 = {m.a * sp1.x + m.c * sp1.y + m.e, m.b * sp1.x + m.d * sp1.y + m.f};
        bp_pt p2 = {m.a * sp2.x + m.c * sp2.y + m.e, m.b * sp2.x + m.d * sp2.y + m.f};
        build_thin_tri(p0, p1, p2, w, h, &tris[si]);
    }
    return NULL;
}

static inline void thin_raster_tri(const thin_tri * restrict tri, float * restrict abuf,
                                   int w, int y0, int y1) {
    float ta = tri->twice_area;
    if (ta <= 0.0f) return;

    float my = tri->my;
    float ay = tri->ay;
    float inv_ay = tri->inv_ay;
    float s0 = tri->s0;
    float s1 = tri->s1;
    const float fy0 = (float)y0, fy1 = (float)y1;
    const int band_h = y1 - y0;

    if (inv_ay != 0.0f) {
        float ya = (fy0 - my) * inv_ay;
        float yb = (fy1 - my) * inv_ay;
        if (ay < 0.0f) { float tmp = ya; ya = yb; yb = tmp; }
        if (ya > s0) s0 = ya;
        if (yb < s1) s1 = yb;
        if (s0 >= s1) return;
    } else if (my < fy0 || my >= fy1) {
        return;
    }

    float mx = tri->mx;
    float ax = tri->ax;
    float inv_ax = tri->inv_ax;

    if (fabsf(ay) >= fabsf(ax)) {
        int step_y = (ay >= 0.0f) ? 1 : -1;
        int iy_a = (int)floorf(my + s0 * ay);
        int iy_b = (int)floorf(my + s1 * ay);
        if (iy_a < y0) iy_a = y0; else if (iy_a >= y1) iy_a = y1 - 1;
        if (iy_b < y0) iy_b = y0; else if (iy_b >= y1) iy_b = y1 - 1;
        int nrows = (ay >= 0.0f) ? (iy_b - iy_a + 1) : (iy_a - iy_b + 1);
        float ds_step = fabsf(inv_ay);
        float s_cur = (ay >= 0.0f) ? (((float)iy_a - my) * inv_ay)
                                   : (((float)(iy_a + 1) - my) * inv_ay);
        float dx_step = ax * ds_step;
        float x_cur = mx + s_cur * ax;
        float w_full = ta * ds_step * (1.0f - s_cur - 0.5f * ds_step);
        float dw_full = ta * ds_step * ds_step;
        ptrdiff_t row_step = (ptrdiff_t)step_y * (ptrdiff_t)w;
        float * restrict aptr = abuf + (size_t)iy_a * (size_t)w;

        /* Peel first row r = 0 */
        {
            float s_nxt = s_cur + ds_step;
            float x_nxt = x_cur + dx_step;
            float sa = (s_cur > s0) ? s_cur : s0;
            float sb = (s_nxt < s1) ? s_nxt : s1;
            if (sb > sa) {
                float xa = (sa == s_cur) ? x_cur : (mx + sa * ax);
                float xb = (sb == s_nxt) ? x_nxt : (mx + sb * ax);
                int ixa = (int)floorf(xa), ixb = (int)floorf(xb);
                if (ixa == ixb) {
                    if ((unsigned)ixa < (unsigned)w)
                        aptr[ixa] += ta * (sb - sa) * (1.0f - 0.5f * (sa + sb));
                } else {
                    float sm = ((float)(ixa > ixb ? ixa : ixb) - mx) * inv_ax;
                    float wt = ta * (sb - sa) * (1.0f - 0.5f * (sa + sb));
                    float w1 = ta * (sm - sa) * (1.0f - 0.5f * (sa + sm));
                    if ((unsigned)ixa < (unsigned)w) aptr[ixa] += w1;
                    if ((unsigned)ixb < (unsigned)w) aptr[ixb] += (wt - w1);
                }
            }
            if (nrows == 1) return;
            s_cur = s_nxt;
            x_cur = x_nxt;
            w_full -= dw_full;
            aptr += row_step;
        }

        /* Interior rows r = 1 .. nrows - 2 */
        if (nrows > 2) {
            float x_end = x_cur + (float)(nrows - 2) * dx_step;
            bool in_x = (x_cur >= 0.0f && x_cur < (float)w && x_end >= 0.0f && x_end < (float)w);
            int64_t x_fp = (int64_t)(x_cur * 65536.0f);
            int64_t dx_fp = (int64_t)(dx_step * 65536.0f);
            int ixa = (int)(x_fp >> 16);
            if (in_x) {
                for (int r = 1; r < nrows - 1; r++) {
                    int64_t x_nxt_fp = x_fp + dx_fp;
                    int ixb = (int)(x_nxt_fp >> 16);
                    if (ixa == ixb) {
                        aptr[ixa] += w_full;
                    } else {
                        float xc = (float)x_fp * (1.0f / 65536.0f);
                        float ds1 = ((float)(ixa > ixb ? ixa : ixb) - xc) * inv_ax;
                        float w1 = ta * ds1 * (1.0f - s_cur - 0.5f * ds1);
                        aptr[ixa] += w1;
                        aptr[ixb] += (w_full - w1);
                        ixa = ixb;
                    }
                    s_cur += ds_step;
                    x_fp = x_nxt_fp;
                    w_full -= dw_full;
                    aptr += row_step;
                }
            } else {
                for (int r = 1; r < nrows - 1; r++) {
                    int64_t x_nxt_fp = x_fp + dx_fp;
                    int ixb = (int)(x_nxt_fp >> 16);
                    if (ixa == ixb) {
                        if ((unsigned)ixa < (unsigned)w) aptr[ixa] += w_full;
                    } else {
                        float xc = (float)x_fp * (1.0f / 65536.0f);
                        float ds1 = ((float)(ixa > ixb ? ixa : ixb) - xc) * inv_ax;
                        float w1 = ta * ds1 * (1.0f - s_cur - 0.5f * ds1);
                        if ((unsigned)ixa < (unsigned)w) aptr[ixa] += w1;
                        if ((unsigned)ixb < (unsigned)w) aptr[ixb] += (w_full - w1);
                        ixa = ixb;
                    }
                    s_cur += ds_step;
                    x_fp = x_nxt_fp;
                    w_full -= dw_full;
                    aptr += row_step;
                }
            }
            x_cur = (float)x_fp * (1.0f / 65536.0f);
        }

        /* Peel last row r = nrows - 1 */
        {
            float s_nxt = s_cur + ds_step;
            float x_nxt = x_cur + dx_step;
            float sa = (s_cur > s0) ? s_cur : s0;
            float sb = (s_nxt < s1) ? s_nxt : s1;
            if (sb > sa) {
                float xa = (sa == s_cur) ? x_cur : (mx + sa * ax);
                float xb = (sb == s_nxt) ? x_nxt : (mx + sb * ax);
                int ix0 = (int)floorf(xa), ix1 = (int)floorf(xb);
                if (ix0 == ix1) {
                    if ((unsigned)ix0 < (unsigned)w)
                        aptr[ix0] += ta * (sb - sa) * (1.0f - 0.5f * (sa + sb));
                } else {
                    float sm = ((float)(ix0 > ix1 ? ix0 : ix1) - mx) * inv_ax;
                    float wt = ta * (sb - sa) * (1.0f - 0.5f * (sa + sb));
                    float w1 = ta * (sm - sa) * (1.0f - 0.5f * (sa + sm));
                    if ((unsigned)ix0 < (unsigned)w) aptr[ix0] += w1;
                    if ((unsigned)ix1 < (unsigned)w) aptr[ix1] += (wt - w1);
                }
            }
        }
    } else {
        int step_x = (ax >= 0.0f) ? 1 : -1;
        int ix_a = (int)floorf(mx + s0 * ax);
        int ix_b = (int)floorf(mx + s1 * ax);
        if (ix_a < 0) ix_a = 0; else if (ix_a >= w) ix_a = w - 1;
        if (ix_b < 0) ix_b = 0; else if (ix_b >= w) ix_b = w - 1;
        int ncols = (ax >= 0.0f) ? (ix_b - ix_a + 1) : (ix_a - ix_b + 1);
        float ds_step = fabsf(inv_ax);
        float s_cur = (ax >= 0.0f) ? (((float)ix_a - mx) * inv_ax)
                                   : (((float)(ix_a + 1) - mx) * inv_ax);
        float dy_step = ay * ds_step;
        float y_cur = my + s_cur * ay;
        float w_full = ta * ds_step * (1.0f - s_cur - 0.5f * ds_step);
        float dw_full = ta * ds_step * ds_step;
        int ix = ix_a;

        /* Peel first col c = 0 */
        {
            float s_nxt = s_cur + ds_step;
            float y_nxt = y_cur + dy_step;
            float sa = (s_cur > s0) ? s_cur : s0;
            float sb = (s_nxt < s1) ? s_nxt : s1;
            if (sb > sa) {
                float ya = (sa == s_cur) ? y_cur : (my + sa * ay);
                float yb = (sb == s_nxt) ? y_nxt : (my + sb * ay);
                int iya = (int)floorf(ya), iyb = (int)floorf(yb);
                if (iya == iyb) {
                    if ((unsigned)(iya - y0) < (unsigned)band_h)
                        abuf[(size_t)iya * (size_t)w + (size_t)ix] +=
                            ta * (sb - sa) * (1.0f - 0.5f * (sa + sb));
                } else {
                    float sm = ((float)(iya > iyb ? iya : iyb) - my) * inv_ay;
                    float wt = ta * (sb - sa) * (1.0f - 0.5f * (sa + sb));
                    float w1 = ta * (sm - sa) * (1.0f - 0.5f * (sa + sm));
                    if ((unsigned)(iya - y0) < (unsigned)band_h)
                        abuf[(size_t)iya * (size_t)w + (size_t)ix] += w1;
                    if ((unsigned)(iyb - y0) < (unsigned)band_h)
                        abuf[(size_t)iyb * (size_t)w + (size_t)ix] += (wt - w1);
                }
            }
            if (ncols == 1) return;
            s_cur = s_nxt;
            y_cur = y_nxt;
            w_full -= dw_full;
            ix += step_x;
        }

        /* Interior cols c = 1 .. ncols - 2 */
        if (ncols > 2) {
            float y_end = y_cur + (float)(ncols - 2) * dy_step;
            bool in_y = (y_cur >= fy0 && y_cur < fy1 && y_end >= fy0 && y_end < fy1);
            int64_t y_fp = (int64_t)(y_cur * 65536.0f);
            int64_t dy_fp = (int64_t)(dy_step * 65536.0f);
            int iya = (int)(y_fp >> 16);
            size_t row_off = (size_t)iya * (size_t)w;
            if (in_y) {
                for (int c = 1; c < ncols - 1; c++) {
                    int64_t y_nxt_fp = y_fp + dy_fp;
                    int iyb = (int)(y_nxt_fp >> 16);
                    if (iya == iyb) {
                        abuf[row_off + (size_t)ix] += w_full;
                    } else {
                        float yc = (float)y_fp * (1.0f / 65536.0f);
                        float ds1 = ((float)(iya > iyb ? iya : iyb) - yc) * inv_ay;
                        float w1 = ta * ds1 * (1.0f - s_cur - 0.5f * ds1);
                        abuf[row_off + (size_t)ix] += w1;
                        size_t row_off_b = (size_t)iyb * (size_t)w;
                        abuf[row_off_b + (size_t)ix] += (w_full - w1);
                        iya = iyb;
                        row_off = row_off_b;
                    }
                    s_cur += ds_step;
                    y_fp = y_nxt_fp;
                    w_full -= dw_full;
                    ix += step_x;
                }
            } else {
                for (int c = 1; c < ncols - 1; c++) {
                    int64_t y_nxt_fp = y_fp + dy_fp;
                    int iyb = (int)(y_nxt_fp >> 16);
                    if (iya == iyb) {
                        if ((unsigned)(iya - y0) < (unsigned)band_h)
                            abuf[row_off + (size_t)ix] += w_full;
                    } else {
                        float yc = (float)y_fp * (1.0f / 65536.0f);
                        float ds1 = ((float)(iya > iyb ? iya : iyb) - yc) * inv_ay;
                        float w1 = ta * ds1 * (1.0f - s_cur - 0.5f * ds1);
                        if ((unsigned)(iya - y0) < (unsigned)band_h)
                            abuf[row_off + (size_t)ix] += w1;
                        size_t row_off_b = (size_t)iyb * (size_t)w;
                        if ((unsigned)(iyb - y0) < (unsigned)band_h)
                            abuf[row_off_b + (size_t)ix] += (w_full - w1);
                        iya = iyb;
                        row_off = row_off_b;
                    }
                    s_cur += ds_step;
                    y_fp = y_nxt_fp;
                    w_full -= dw_full;
                    ix += step_x;
                }
            }
            y_cur = (float)y_fp * (1.0f / 65536.0f);
        }

        /* Peel last col c = ncols - 1 */
        {
            float s_nxt = s_cur + ds_step;
            float y_nxt = y_cur + dy_step;
            float sa = (s_cur > s0) ? s_cur : s0;
            float sb = (s_nxt < s1) ? s_nxt : s1;
            if (sb > sa) {
                float ya = (sa == s_cur) ? y_cur : (my + sa * ay);
                float yb = (sb == s_nxt) ? y_nxt : (my + sb * ay);
                int iy0 = (int)floorf(ya), iy1 = (int)floorf(yb);
                if (iy0 == iy1) {
                    if ((unsigned)(iy0 - y0) < (unsigned)band_h)
                        abuf[(size_t)iy0 * (size_t)w + (size_t)ix] +=
                            ta * (sb - sa) * (1.0f - 0.5f * (sa + sb));
                } else {
                    float sm = ((float)(iy0 > iy1 ? iy0 : iy1) - my) * inv_ay;
                    float wt = ta * (sb - sa) * (1.0f - 0.5f * (sa + sb));
                    float w1 = ta * (sm - sa) * (1.0f - 0.5f * (sa + sm));
                    if ((unsigned)(iy0 - y0) < (unsigned)band_h)
                        abuf[(size_t)iy0 * (size_t)w + (size_t)ix] += w1;
                    if ((unsigned)(iy1 - y0) < (unsigned)band_h)
                        abuf[(size_t)iy1 * (size_t)w + (size_t)ix] += (wt - w1);
                }
            }
        }
    }
}

static void thin_composite_band(const float * restrict abuf, bp_surface *surf,
                                const uint8_t *clip_mask, float r, float g, float b, float a,
                                bp_blend_mode bm, int y0, int y1) {
    const int w = surf->w;
    if (!clip_mask && !surf->premul && bm == BP_BM_NORMAL) {
        float *rgba = surf->rgba;
        for (int y = y0; y < y1; y++) {
            size_t row = (size_t)y * (size_t)w;
            for (int x = 0; x < w; x++) {
                size_t idx = row + (size_t)x;
                float area = abuf[idx];
                if (area <= 1e-6f) continue;
                float cov = 1.0f - expf(-area);
                if (cov > 1e-6f) {
                    composite_straight_px(&rgba[idx * 4], r, g, b, a * cov, BP_BM_NORMAL);
                }
            }
        }
    } else {
        for (int y = y0; y < y1; y++) {
            size_t row = (size_t)y * (size_t)w;
            for (int x = 0; x < w; x++) {
                size_t idx = row + (size_t)x;
                float area = abuf[idx];
                if (area <= 1e-6f) continue;
                if (clip_mask && !clip_mask[idx]) continue;
                float cov = 1.0f - expf(-area);
                if (cov > 1e-6f) {
                    if (!surf->premul) {
                        composite_straight_px(&surf->rgba[idx * 4], r, g, b, a * cov, bm);
                    } else {
                        bp_composite_pixel(surf, (int)idx, r, g, b, a * cov, bm);
                    }
                }
            }
        }
    }
}

static void thin_fill_band(const thin_fill_shared *sh, int y0, int y1) {
    const thin_tri * restrict tris = sh->tris;
    const int n_tris = sh->num_tris;
    float * restrict abuf = sh->area_buf;
    const int w = sh->surf->w;

    for (int ti = 0; ti < n_tris; ti++) {
        thin_raster_tri(&tris[ti], abuf, w, y0, y1);
    }
    thin_composite_band(abuf, sh->surf, sh->clip_mask, sh->r, sh->g, sh->b, sh->a, sh->bm, y0, y1);
}

static void *thin_fill_worker(void *arg) {
    thin_fill_shared *sh = (thin_fill_shared *)arg;
    int h = sh->surf->h;
    int nb = sh->num_bands;
    for (;;) {
        pthread_mutex_lock(&sh->mu);
        int idx = sh->next_band++;
        pthread_mutex_unlock(&sh->mu);
        if (idx >= nb) break;
        int mid = nb / 2;
        int b = (idx & 1) ? (mid - 1 - (idx >> 1)) : (mid + (idx >> 1));
        int y0 = (int)((int64_t)h * b / nb);
        int y1 = (int)((int64_t)h * (b + 1) / nb);
        if (y1 > y0) thin_fill_band(sh, y0, y1);
    }
    return NULL;
}

static bool try_fast_thin_fill(const bp_path *path, bp_mat ctm,
                               float r, float g, float b, float a, bp_blend_mode bm,
                               const uint8_t *clip_mask, bp_surface *surf, int num_threads) {
    if (path->sub_len < 1000) return false;

    int sample_n = path->sub_len < 64 ? path->sub_len : 64;
    double sum_area = 0.0, sum_perim = 0.0;
    bp_pt stack_pts[64];

    for (int si = 0; si < sample_n; si++) {
        const bp_subpath *sub = &path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt < 3 || cnt > 64) continue;
        for (int i = 0; i < cnt; i++) {
            bp_pt sp = path->pts[sub->start + i];
            bp_mat_apply(ctm, sp.x, sp.y, &stack_pts[i].x, &stack_pts[i].y);
        }
        double a2 = 0.0, perim = 0.0;
        for (int i = 0; i < cnt; i++) {
            int j = (i + 1 == cnt) ? 0 : i + 1;
            a2 += stack_pts[i].x * stack_pts[j].y - stack_pts[j].x * stack_pts[i].y;
            perim += hypot(stack_pts[j].x - stack_pts[i].x, stack_pts[j].y - stack_pts[i].y);
        }
        sum_area += 0.5 * fabs(a2);
        sum_perim += perim;
    }

    if (sum_perim <= 1e-9) return false;
    double avg_thick = 2.0 * sum_area / sum_perim;
    if (avg_thick >= 0.5) return false;

    int total_tris = 0;
    bool all_simple_tris = true;
    for (int si = 0; si < path->sub_len; si++) {
        int cnt = BP_SUB_COUNT(&path->subs[si]);
        if (cnt < 3) continue;
        if (cnt == 3) {
            total_tris++;
        } else if (cnt == 4) {
            const bp_pt *pts = &path->pts[path->subs[si].start];
            if (fabs(pts[3].x - pts[0].x) < 1e-9 && fabs(pts[3].y - pts[0].y) < 1e-9) {
                total_tris++;
            } else {
                all_simple_tris = false;
                total_tris += 2;
            }
        } else {
            all_simple_tris = false;
            total_tris += (cnt - 2);
        }
    }
    if (total_tris == 0) return true;
    if (total_tris != path->sub_len) all_simple_tris = false;

    int nt = num_threads > 1 ? num_threads : 1;
    if (nt > 64) nt = 64;

    int w = surf->w, h = surf->h;
    float *area_buf = (float *)calloc((size_t)w * (size_t)h, sizeof(float));
    if (!area_buf) return false;

    /* Single-threaded / low-RAM streaming path: rasterize each thin triangle
     * directly into area_buf without allocating a multi-megabyte thin_tri array. */
    if (nt == 1) {
        bp_pt *heap_pts = NULL;
        int heap_cap = 0;
        for (int si = 0; si < path->sub_len; si++) {
            const bp_subpath *sub = &path->subs[si];
            int cnt = BP_SUB_COUNT(sub);
            if (cnt < 3) continue;
            if (all_simple_tris || cnt == 3) {
                bp_pt sp0 = path->pts[sub->start + 0];
                bp_pt sp1 = path->pts[sub->start + 1];
                bp_pt sp2 = path->pts[sub->start + 2];
                bp_pt p0 = {ctm.a * sp0.x + ctm.c * sp0.y + ctm.e, ctm.b * sp0.x + ctm.d * sp0.y + ctm.f};
                bp_pt p1 = {ctm.a * sp1.x + ctm.c * sp1.y + ctm.e, ctm.b * sp1.x + ctm.d * sp1.y + ctm.f};
                bp_pt p2 = {ctm.a * sp2.x + ctm.c * sp2.y + ctm.e, ctm.b * sp2.x + ctm.d * sp2.y + ctm.f};
                thin_tri tr;
                build_thin_tri(p0, p1, p2, w, h, &tr);
                thin_raster_tri(&tr, area_buf, w, 0, h);
            } else {
                bp_pt *dpts = stack_pts;
                if (cnt > 64) {
                    if (cnt > heap_cap) {
                        free(heap_pts);
                        heap_pts = (bp_pt *)malloc((size_t)cnt * sizeof(bp_pt));
                        if (!heap_pts) continue;
                        heap_cap = cnt;
                    }
                    dpts = heap_pts;
                }
                for (int i = 0; i < cnt; i++) {
                    bp_pt sp = path->pts[sub->start + i];
                    bp_mat_apply(ctm, sp.x, sp.y, &dpts[i].x, &dpts[i].y);
                }
                if (cnt == 4 &&
                    fabs(dpts[3].x - dpts[0].x) < 1e-9 &&
                    fabs(dpts[3].y - dpts[0].y) < 1e-9) {
                    cnt = 3;
                }
                for (int i = 1; i + 1 < cnt; i++) {
                    thin_tri tr;
                    build_thin_tri(dpts[0], dpts[i], dpts[i + 1], w, h, &tr);
                    thin_raster_tri(&tr, area_buf, w, 0, h);
                }
            }
        }
        free(heap_pts);
        thin_composite_band(area_buf, surf, clip_mask, r, g, b, a, bm, 0, h);
        free(area_buf);
        return true;
    }

    thin_tri *tris = (thin_tri *)malloc((size_t)total_tris * sizeof(thin_tri));
    if (!tris) {
        free(area_buf);
        return false;
    }

    if (all_simple_tris) {
        if (nt == 1 || path->sub_len < 4096) {
            thin_extract_task et = {path, ctm, tris, w, h, 0, path->sub_len};
            thin_extract_worker(&et);
        } else {
            pthread_t ethreads[64];
            bool ethread_ok[64] = {0};
            thin_extract_task etasks[64];
            for (int i = 0; i < nt; i++) {
                int s0 = (int)((int64_t)path->sub_len * i / nt);
                int s1 = (int)((int64_t)path->sub_len * (i + 1) / nt);
                etasks[i] = (thin_extract_task){path, ctm, tris, w, h, s0, s1};
            }
            for (int i = 1; i < nt; i++) {
                if (bp_pthread_create_small(&ethreads[i], thin_extract_worker, &etasks[i]) == 0) {
                    ethread_ok[i] = true;
                } else {
                    thin_extract_worker(&etasks[i]);
                }
            }
            thin_extract_worker(&etasks[0]);
            for (int i = 1; i < nt; i++) {
                if (ethread_ok[i]) pthread_join(ethreads[i], NULL);
            }
        }
    } else {
        int out_idx = 0;
        bp_pt *heap_pts = NULL;
        int heap_cap = 0;
        for (int si = 0; si < path->sub_len; si++) {
            const bp_subpath *sub = &path->subs[si];
            int cnt = BP_SUB_COUNT(sub);
            if (cnt < 3) continue;
            bp_pt *dpts = stack_pts;
            if (cnt > 64) {
                if (cnt > heap_cap) {
                    free(heap_pts);
                    heap_pts = (bp_pt *)malloc((size_t)cnt * sizeof(bp_pt));
                    if (!heap_pts) continue;
                    heap_cap = cnt;
                }
                dpts = heap_pts;
            }
            for (int i = 0; i < cnt; i++) {
                bp_pt sp = path->pts[sub->start + i];
                bp_mat_apply(ctm, sp.x, sp.y, &dpts[i].x, &dpts[i].y);
            }
            if (cnt == 4 &&
                fabs(dpts[3].x - dpts[0].x) < 1e-9 &&
                fabs(dpts[3].y - dpts[0].y) < 1e-9) {
                cnt = 3;
            }
            if (cnt == 3) {
                build_thin_tri(dpts[0], dpts[1], dpts[2], w, h, &tris[out_idx++]);
            } else {
                for (int k = 1; k + 1 < cnt; k++) {
                    build_thin_tri(dpts[0], dpts[k], dpts[k + 1], w, h, &tris[out_idx++]);
                }
            }
        }
        free(heap_pts);
        total_tris = out_idx;
    }

    if (nt > h) nt = h;
    int nb = (nt == 1) ? 1 : (nt * 2);
    if (nb > h / 16) nb = h / 16;
    if (nb < 1) nb = 1;
    thin_fill_shared sh = {tris, total_tris, area_buf, surf, clip_mask, r, g, b, a, bm, nb, PTHREAD_MUTEX_INITIALIZER, 0};
    if (nt == 1) {
        thin_fill_band(&sh, 0, h);
    } else {
        pthread_t threads[64];
        bool thread_ok[64] = {0};
        for (int i = 1; i < nt; i++) {
            if (bp_pthread_create_small(&threads[i], thin_fill_worker, &sh) == 0) {
                thread_ok[i] = true;
            }
        }
        thin_fill_worker(&sh);
        for (int i = 1; i < nt; i++) {
            if (thread_ok[i]) pthread_join(threads[i], NULL);
        }
    }
    pthread_mutex_destroy(&sh.mu);
    free(area_buf);
    free(tris);
    return true;
}

/* Standard Scanline Edge Structure (compact 16B pixel-space float; dir packed in sign of ymax_s) */
typedef struct bp_edge {
    float ymin;
    float ymax_s; /* > 0 => dir=+1, < 0 => dir=-1; |ymax_s| == ymax > 0 */
    float x0;
    float dx_dy;
} bp_edge;

static inline float bp_edge_ymax(const bp_edge *e) {
    return fabsf(e->ymax_s);
}

static inline int8_t bp_edge_dir(const bp_edge *e) {
    return (e->ymax_s >= 0.0f) ? 1 : -1;
}

typedef struct bp_act_x {
    float x;
    int8_t dir;
} bp_act_x;

static int cmp_edge_ymin(const void *a, const void *b) {
    const bp_edge *ea = (const bp_edge *)a;
    const bp_edge *eb = (const bp_edge *)b;
    if (ea->ymin < eb->ymin) return -1;
    if (ea->ymin > eb->ymin) return 1;
    return 0;
}

static inline void sort_act_x(bp_act_x *arr, int n) {
    for (int i = 1; i < n; i++) {
        bp_act_x key = arr[i];
        int j = i - 1;
        while (j >= 0 && arr[j].x > key.x) {
            arr[j + 1] = arr[j];
            j--;
        }
        arr[j + 1] = key;
    }
}

static int cmp_act_x_qsort(const void *a, const void *b) {
    const bp_act_x *pa = (const bp_act_x *)a;
    const bp_act_x *pb = (const bp_act_x *)b;
    if (pa->x < pb->x) return -1;
    if (pa->x > pb->x) return 1;
    return 0;
}

static bp_edge *build_clipped_edges_band(const bp_path *path, bp_mat ctm,
                                         int surf_w, int clip_y0, int clip_y1,
                                         int *out_len, int *out_y0, int *out_y1,
                                         int **out_left_w) {
    if (out_left_w) *out_left_w = NULL;
    int max_edges = path->pt_len + path->sub_len;
    if (max_edges <= 0 || clip_y0 >= clip_y1 || surf_w <= 0) {
        *out_len = 0;
        *out_y0 = 0;
        *out_y1 = 0;
        return NULL;
    }
    int edge_cap = max_edges;
    if (clip_y0 > 0 || (clip_y1 - clip_y0) < 512) {
        int est = max_edges / 4 + 4096;
        if (est < edge_cap) edge_cap = est;
    }
    bp_edge *edges = (bp_edge *)malloc((size_t)edge_cap * sizeof(bp_edge));
    if (!edges) {
        *out_len = 0;
        return NULL;
    }

    int n_sub = (clip_y1 - clip_y0) * 4;
    int *left_diff = NULL;
    bool has_left_edge = false;

    int ne = 0;
    double cy0 = (double)clip_y0;
    double cy1 = (double)clip_y1;
    double dw = (double)surf_w;
    double global_ymin = cy1, global_ymax = cy0;

    for (int si = 0; si < path->sub_len; si++) {
        const bp_subpath *sub = &path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt < 2) continue;

        bp_pt sp0 = path->pts[sub->start];
        double first_x = ctm.a * sp0.x + ctm.c * sp0.y + ctm.e;
        double first_y = ctm.b * sp0.x + ctm.d * sp0.y + ctm.f;
        double p0x = first_x, p0y = first_y;

        for (int i = 0; i < cnt; i++) {
            double p1x, p1y;
            if (i + 1 == cnt) {
                p1x = first_x;
                p1y = first_y;
            } else {
                bp_pt sp1 = path->pts[sub->start + i + 1];
                p1x = ctm.a * sp1.x + ctm.c * sp1.y + ctm.e;
                p1y = ctm.b * sp1.x + ctm.d * sp1.y + ctm.f;
            }
            if (fabs(p0y - p1y) >= 1e-12) {
                double ymin, ymax, x0, x1;
                int8_t dir;
                if (p0y < p1y) {
                    ymin = p0y; ymax = p1y; x0 = p0x; x1 = p1x; dir = 1;
                } else {
                    ymin = p1y; ymax = p0y; x0 = p1x; x1 = p0x; dir = -1;
                }

                if (ymax > cy0 && ymin < cy1) {
                    double dx_dy = (x1 - x0) / (ymax - ymin);
                    if (ymin < cy0) {
                        x0 += (cy0 - ymin) * dx_dy;
                        ymin = cy0;
                    }
                    double x_end = x1;
                    if (ymax > cy1) {
                        x_end = x0 + (cy1 - ymin) * dx_dy;
                        ymax = cy1;
                    }
                    if (ymin < ymax) {
                        /* Horizontal culling:
                         * 1. Strictly right of [0, w]: zero contribution to winding in [0, w) -> drop!
                         * 2. Strictly left of 0: folds into O(1) sub-scanline prefix-sum array! */
                        if (x0 >= dw && x_end >= dw) {
                            /* drop */
                        } else if (x0 <= 0.0 && x_end <= 0.0) {
                            int s0 = (int)ceil(4.0 * (ymin - cy0) - 0.5);
                            int s1 = (int)ceil(4.0 * (ymax - cy0) - 0.5);
                            if (s0 < 0) s0 = 0;
                            if (s1 > n_sub) s1 = n_sub;
                            if (s0 < s1) {
                                if (!left_diff) {
                                    left_diff = (int *)calloc((size_t)(n_sub + 1), sizeof(int));
                                }
                                if (left_diff) {
                                    left_diff[s0] += (int)dir;
                                    left_diff[s1] -= (int)dir;
                                    has_left_edge = true;
                                }
                            }
                        } else {
                            if (ne == edge_cap) {
                                int ncap = edge_cap + (edge_cap >> 1) + 4096;
                                if (ncap > max_edges) ncap = max_edges;
                                bp_edge *nb = (bp_edge *)realloc(edges, (size_t)ncap * sizeof(bp_edge));
                                if (!nb) {
                                    free(edges);
                                    free(left_diff);
                                    *out_len = 0;
                                    return NULL;
                                }
                                edges = nb;
                                edge_cap = ncap;
                            }
                            float ym_s = (dir > 0) ? (float)ymax : -(float)ymax;
                            edges[ne++] = (bp_edge){(float)ymin, ym_s, (float)x0, (float)dx_dy};
                            if (ymin < global_ymin) global_ymin = ymin;
                            if (ymax > global_ymax) global_ymax = ymax;
                        }
                    }
                }
            }
            p0x = p1x;
            p0y = p1y;
        }
    }

    bool any_left_nonzero = false;
    if (has_left_edge && left_diff) {
        int acc = 0;
        int first_nz = n_sub, last_nz = -1;
        for (int s = 0; s < n_sub; s++) {
            acc += left_diff[s];
            left_diff[s] = acc;
            if (acc != 0) {
                if (s < first_nz) first_nz = s;
                last_nz = s;
            }
        }
        if (last_nz >= first_nz) {
            any_left_nonzero = true;
            double ly0 = cy0 + (double)(first_nz >> 2);
            double ly1 = cy0 + (double)((last_nz >> 2) + 1);
            if (ly0 < global_ymin) global_ymin = ly0;
            if (ly1 > global_ymax) global_ymax = ly1;
        } else {
            free(left_diff);
            left_diff = NULL;
        }
    } else {
        free(left_diff);
        left_diff = NULL;
    }

    if (ne == 0 && !any_left_nonzero) {
        free(edges);
        free(left_diff);
        *out_len = 0;
        *out_y0 = 0;
        *out_y1 = 0;
        return NULL;
    }

    if (ne > 1) {
        qsort(edges, (size_t)ne, sizeof(bp_edge), cmp_edge_ymin);
    } else if (ne == 0) {
        free(edges);
        edges = NULL;
    }
    int y0 = (int)floor(global_ymin);
    int y1 = (int)ceil(global_ymax);
    if (y0 < clip_y0) y0 = clip_y0;
    if (y1 > clip_y1) y1 = clip_y1;
    *out_len = ne;
    *out_y0 = y0;
    *out_y1 = y1;
    if (out_left_w) *out_left_w = left_diff;
    else free(left_diff);
    return edges;
}

static bp_edge *build_clipped_edges(const bp_path *path, bp_mat ctm, int w, int h,
                                    int *out_len, int *out_y0, int *out_y1,
                                    int **out_left_w) {
    return build_clipped_edges_band(path, ctm, w, 0, h, out_len, out_y0, out_y1, out_left_w);
}

typedef struct scanline_fill_task {
    const bp_edge *edges;
    int num_edges;
    const int *left_w;
    int left_y0;
    bool even_odd;
    int band_y0, band_y1;
    int w;
    /* Either surf != NULL (fill mode) or clip_mask_out != NULL (clip mode) */
    bp_surface *surf;
    const uint8_t *clip_mask;
    uint8_t *clip_mask_out;
    float r, g, b, a;
    bp_blend_mode bm;
} scanline_fill_task;

static void *scanline_fill_worker(void *arg) {
    scanline_fill_task *t = (scanline_fill_task *)arg;
    int w = t->w;
    const bp_edge *edges = t->edges;
    int ne = t->num_edges;
    const int *left_w = t->left_w;
    int left_y0 = t->left_y0;

    float *row_cov = (float *)calloc((size_t)w, sizeof(float));
    if (!row_cov) return NULL;

    int act_cap = 256;
    int *act = (int *)malloc((size_t)act_cap * sizeof(int));
    bp_act_x *xs = (bp_act_x *)malloc((size_t)act_cap * sizeof(bp_act_x));
    if (!act || !xs) {
        free(row_cov);
        free(act);
        free(xs);
        return NULL;
    }

    /* Seed active edges that cross band_y0 */
    int act_len = 0;
    int next_e = 0;
    while (next_e < ne && edges[next_e].ymin < (double)t->band_y0) {
        if (bp_edge_ymax(&edges[next_e]) > (double)t->band_y0) {
            if (act_len == act_cap) {
                act_cap *= 2;
                act = (int *)realloc(act, (size_t)act_cap * sizeof(int));
                xs = (bp_act_x *)realloc(xs, (size_t)act_cap * sizeof(bp_act_x));
            }
            act[act_len++] = next_e;
        }
        next_e++;
    }

    static const double sub_off[4] = {0.125, 0.375, 0.625, 0.875};

    for (int y = t->band_y0; y < t->band_y1; y++) {
        /* Add edges starting in [y, y+1) */
        while (next_e < ne && edges[next_e].ymin < (double)(y + 1)) {
            if (act_len == act_cap) {
                act_cap *= 2;
                act = (int *)realloc(act, (size_t)act_cap * sizeof(int));
                xs = (bp_act_x *)realloc(xs, (size_t)act_cap * sizeof(bp_act_x));
            }
            act[act_len++] = next_e;
            next_e++;
        }

        const int *lw_row = left_w ? &left_w[(y - left_y0) * 4] : NULL;
        bool row_has_left = lw_row && (lw_row[0] | lw_row[1] | lw_row[2] | lw_row[3]);

        if (act_len == 0 && !row_has_left) {
            if (t->clip_mask_out) {
                memset(&t->clip_mask_out[(size_t)y * (size_t)w], 0, (size_t)w);
            }
            continue;
        }

        int min_tx = w, max_tx = -1;

        for (int sub = 0; sub < 4; sub++) {
            double ys = (double)y + sub_off[sub];
            int winding = lw_row ? lw_row[sub] : 0;
            int n_xs = 0;
            for (int i = 0; i < act_len; i++) {
                const bp_edge *e = &edges[act[i]];
                if (e->ymin <= ys && ys < bp_edge_ymax(e)) {
                    double ex = e->x0 + (ys - e->ymin) * e->dx_dy;
                    int d = bp_edge_dir(e);
                    if (ex <= 0.0) {
                        winding += d;
                    } else if (ex < (double)w) {
                        xs[n_xs].x = ex;
                        xs[n_xs].dir = d;
                        n_xs++;
                    }
                }
            }

            bool inside = t->even_odd ? ((winding & 1) != 0) : (winding != 0);
            if (n_xs == 0) {
                if (inside) {
                    min_tx = 0;
                    max_tx = w - 1;
                    for (int px = 0; px < w; px++) row_cov[px] += 1.0f;
                }
                continue;
            }

            if (n_xs <= 32) {
                sort_act_x(xs, n_xs);
            } else {
                qsort(xs, (size_t)n_xs, sizeof(bp_act_x), cmp_act_x_qsort);
            }

            double span_x0 = 0.0;

            for (int i = 0; i <= n_xs; i++) {
                if (i == n_xs) {
                    if (!inside) break;
                    double sx0 = span_x0 < 0.0 ? 0.0 : span_x0;
                    double sx1 = (double)w;
                    if (sx1 > sx0) {
                        int ix0 = (int)floor(sx0);
                        if (ix0 < min_tx) min_tx = ix0;
                        max_tx = w - 1;
                        if (ix0 >= 0 && ix0 < w) {
                            row_cov[ix0] += (float)((double)(ix0 + 1) - sx0);
                        }
                        for (int px = ix0 + 1; px < w; px++) {
                            row_cov[px] += 1.0f;
                        }
                    }
                    break;
                }
                winding += xs[i].dir;
                bool now_inside = t->even_odd ? ((winding & 1) != 0) : (winding != 0);
                if (!inside && now_inside) {
                    span_x0 = xs[i].x;
                    inside = true;
                } else if (inside && !now_inside) {
                    double sx0 = span_x0 < 0.0 ? 0.0 : span_x0;
                    double sx1 = xs[i].x > (double)w ? (double)w : xs[i].x;
                    if (sx1 > sx0) {
                        int ix0 = (int)floor(sx0);
                        int ix1 = (int)floor(sx1);
                        if (ix0 < min_tx) min_tx = ix0;
                        int clamp_x1 = ix1 < w ? ix1 : (w - 1);
                        if (clamp_x1 > max_tx) max_tx = clamp_x1;

                        if (ix0 == ix1) {
                            if (ix0 >= 0 && ix0 < w) {
                                row_cov[ix0] += (float)(sx1 - sx0);
                            }
                        } else {
                            if (ix0 >= 0 && ix0 < w) {
                                row_cov[ix0] += (float)((double)(ix0 + 1) - sx0);
                            }
                            int end_full = ix1 < w ? ix1 : w;
                            for (int px = ix0 + 1; px < end_full; px++) {
                                row_cov[px] += 1.0f;
                            }
                            if (ix1 >= 0 && ix1 < w) {
                                row_cov[ix1] += (float)(sx1 - (double)ix1);
                            }
                        }
                    }
                    inside = false;
                }
            }
        }

        /* Retire edges ending at or before y + 1 */
        int keep = 0;
        for (int i = 0; i < act_len; i++) {
            if (bp_edge_ymax(&edges[act[i]]) > (double)(y + 1)) {
                act[keep++] = act[i];
            }
        }
        act_len = keep;

        size_t row_off = (size_t)y * (size_t)w;
        if (t->clip_mask_out) {
            uint8_t *cm = &t->clip_mask_out[row_off];
            if (max_tx < min_tx) {
                memset(cm, 0, (size_t)w);
            } else {
                if (min_tx > 0) memset(cm, 0, (size_t)min_tx);
                for (int px = min_tx; px <= max_tx; px++) {
                    float cov = row_cov[px] * 0.25f;
                    row_cov[px] = 0.0f;
                    if (cov < 0.5f) cm[px] = 0;
                }
                if (max_tx + 1 < w) {
                    memset(&cm[max_tx + 1], 0, (size_t)(w - (max_tx + 1)));
                }
            }
        } else if (max_tx >= min_tx) {
            for (int px = min_tx; px <= max_tx; px++) {
                float cov = row_cov[px] * 0.25f;
                row_cov[px] = 0.0f;
                if (cov <= 1e-6f) continue;
                if (cov > 1.0f) cov = 1.0f;
                size_t idx = row_off + (size_t)px;
                if (t->clip_mask && !t->clip_mask[idx]) continue;
                if (!t->surf->premul) {
                    composite_straight_px(&t->surf->rgba[idx * 4],
                                          t->r, t->g, t->b, t->a * cov, t->bm);
                } else {
                    bp_composite_pixel(t->surf, (int)idx,
                                       t->r, t->g, t->b, t->a * cov, t->bm);
                }
            }
        }
    }

    free(row_cov);
    free(act);
    free(xs);
    return NULL;
}

void bp_rast_fill_path(const bp_path *path, bp_mat ctm, bool even_odd,
                       float r, float g, float b, float a, bp_blend_mode bm,
                       const uint8_t *clip_mask, bp_surface *surf, int num_threads) {
    if (!path || path->sub_len == 0 || !surf || !surf->rgba ||
        surf->w <= 0 || surf->h <= 0 || a <= 1e-7f) {
        return;
    }

    /* Fast Path 1: single small/sub-pixel polygon */
    if (path->sub_len == 1 && BP_SUB_COUNT(&path->subs[0]) >= 3 && BP_SUB_COUNT(&path->subs[0]) <= 16) {
        int n = BP_SUB_COUNT(&path->subs[0]);
        bp_pt dpts[16];
        double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
        for (int i = 0; i < n; i++) {
            bp_pt sp = path->pts[path->subs[0].start + i];
            bp_mat_apply(ctm, sp.x, sp.y, &dpts[i].x, &dpts[i].y);
            if (dpts[i].x < minx) minx = dpts[i].x;
            if (dpts[i].x > maxx) maxx = dpts[i].x;
            if (dpts[i].y < miny) miny = dpts[i].y;
            if (dpts[i].y > maxy) maxy = dpts[i].y;
        }
        if (maxx <= 0.0 || minx >= (double)surf->w || maxy <= 0.0 || miny >= (double)surf->h) {
            return;
        }
        if (maxx - minx <= 1.2 && maxy - miny <= 1.2) {
            double area2 = 0.0;
            for (int i = 0; i < n; i++) {
                int j = (i + 1 == n) ? 0 : (i + 1);
                area2 += dpts[i].x * dpts[j].y - dpts[j].x * dpts[i].y;
            }
            double area = 0.5 * fabs(area2);
            double cx = 0.5 * (minx + maxx);
            double cy = 0.5 * (miny + maxy);
            int px = (int)floor(cx);
            int py = (int)floor(cy);
            if (px >= 0 && px < surf->w && py >= 0 && py < surf->h) {
                int idx = py * surf->w + px;
                if (!clip_mask || clip_mask[idx]) {
                    float cov = (float)(area > 1.0 ? 1.0 : area);
                    if (cov > 1e-6f) {
                        bp_composite_pixel(surf, idx, r, g, b, a * cov, bm);
                    }
                }
            }
            return;
        }
    }

    /* Fast Path 2: dense thin multi-subpath polygon fill */
    if (try_fast_thin_fill(path, ctm, r, g, b, a, bm, clip_mask, surf, num_threads)) {
        return;
    }

    /* Standard Path: analytical 4x scanline AA winding rasterizer.
     * For massive paths on low-core/low-RAM systems, extract & scanline-fill in
     * horizontal bands so peak edge memory stays O(N / n_bands) instead of O(N). */
    int n_edge_bands = 1;
    if (path->pt_len >= 200000 && surf->h >= 256 && num_threads <= 2) {
        n_edge_bands = (path->pt_len >= 400000) ? 8 : 4;
    }

    for (int eb = 0; eb < n_edge_bands; eb++) {
        int clip_y0 = (surf->h * eb) / n_edge_bands;
        int clip_y1 = (surf->h * (eb + 1)) / n_edge_bands;
        int ne = 0, y0 = 0, y1 = 0;
        int *left_w = NULL;
        bp_edge *edges = build_clipped_edges_band(path, ctm, surf->w, clip_y0, clip_y1,
                                                  &ne, &y0, &y1, &left_w);
        if ((!edges && !left_w) || y0 >= y1) {
            free(edges);
            free(left_w);
            continue;
        }

        int bh = y1 - y0;
        int nt = num_threads > 1 ? num_threads : 1;
        if (ne <= 256 || bh < 32) nt = 1;
        if (nt > bh) nt = bh;
        if (nt > 64) nt = 64;

        if (nt == 1) {
            scanline_fill_task t = {
                edges, ne, left_w, clip_y0, even_odd, y0, y1, surf->w,
                surf, clip_mask, NULL, r, g, b, a, bm
            };
            scanline_fill_worker(&t);
        } else {
            pthread_t threads[64];
            bool thread_ok[64] = {0};
            scanline_fill_task tasks[64];
            for (int i = 0; i < nt; i++) {
                int ty0 = y0 + (int)((int64_t)bh * i / nt);
                int ty1 = y0 + (int)((int64_t)bh * (i + 1) / nt);
                tasks[i] = (scanline_fill_task){
                    edges, ne, left_w, clip_y0, even_odd, ty0, ty1, surf->w,
                    surf, clip_mask, NULL, r, g, b, a, bm
                };
            }
            for (int i = 1; i < nt; i++) {
                if (bp_pthread_create_small(&threads[i], scanline_fill_worker, &tasks[i]) == 0) {
                    thread_ok[i] = true;
                } else {
                    scanline_fill_worker(&tasks[i]);
                }
            }
            scanline_fill_worker(&tasks[0]);
            for (int i = 1; i < nt; i++) {
                if (thread_ok[i]) pthread_join(threads[i], NULL);
            }
        }

        free(edges);
        free(left_w);
    }
}

void bp_rast_clip_path(const bp_path *path, bp_mat ctm, bool even_odd,
                       uint8_t *clip_mask, int w, int h) {
    if (!clip_mask || w <= 0 || h <= 0) return;
    if (!path || path->sub_len == 0) {
        memset(clip_mask, 0, (size_t)w * (size_t)h);
        return;
    }

    int ne = 0, y0 = 0, y1 = 0;
    int *left_w = NULL;
    bp_edge *edges = build_clipped_edges(path, ctm, w, h, &ne, &y0, &y1, &left_w);
    if ((!edges && !left_w) || y0 >= y1) {
        free(edges);
        free(left_w);
        memset(clip_mask, 0, (size_t)w * (size_t)h);
        return;
    }

    if (y0 > 0) memset(clip_mask, 0, (size_t)y0 * (size_t)w);
    if (y1 < h) memset(&clip_mask[(size_t)y1 * (size_t)w], 0, (size_t)(h - y1) * (size_t)w);

    scanline_fill_task t = {
        edges, ne, left_w, 0, even_odd, y0, y1, w,
        NULL, NULL, clip_mask, 0, 0, 0, 0, BP_BM_NORMAL
    };
    scanline_fill_worker(&t);
    free(edges);
    free(left_w);
}

/* ============================================================================
 * 4. Analytical AA Stroke Rasterizer
 * ============================================================================ */

typedef struct bp_seg {
    bp_pt p0, p1;
} bp_seg;

static inline void stroke_put_px(bp_surface *surf, const uint8_t *clip_mask,
                                 float *cov_buf, int cov_x0, int cov_y0, int cov_w,
                                 int px, int py, float cov,
                                 float r, float g, float b, float eff_a, bp_blend_mode bm) {
    if (cov <= 1e-6f) return;
    if (cov > 1.0f) cov = 1.0f;
    size_t idx = (size_t)py * (size_t)surf->w + (size_t)px;
    if (clip_mask && !clip_mask[idx]) return;

    if (cov_buf) {
        size_t ci = (size_t)(py - cov_y0) * (size_t)cov_w + (size_t)(px - cov_x0);
        if (cov > cov_buf[ci]) cov_buf[ci] = cov;
        return;
    }

    if (!surf->premul) {
        composite_straight_px(&surf->rgba[idx * 4], r, g, b, eff_a * cov, bm);
    } else {
        bp_composite_pixel(surf, (int)idx, r, g, b, eff_a * cov, bm);
    }
}

static void raster_aa_disk(bp_surface *surf, const uint8_t *clip_mask,
                           float *cov_buf, int cov_x0, int cov_y0, int cov_w,
                           double cx, double cy, double rad,
                           int band_y0, int band_y1,
                           float r, float g, float b, float eff_a, bp_blend_mode bm) {
    int bx0 = (int)floor(cx - rad - 1.0);
    int bx1 = (int)ceil(cx + rad + 1.0);
    int by0 = (int)floor(cy - rad - 1.0);
    int by1 = (int)ceil(cy + rad + 1.0);
    if (bx0 < 0) bx0 = 0;
    if (bx1 > surf->w) bx1 = surf->w;
    if (by0 < band_y0) by0 = band_y0;
    if (by1 > band_y1) by1 = band_y1;
    for (int py = by0; py < by1; py++) {
        double dy = ((double)py + 0.5) - cy;
        for (int px = bx0; px < bx1; px++) {
            double dx = ((double)px + 0.5) - cx;
            double sd = hypot(dx, dy) - rad;
            float cov = (float)bp_clampd(0.5 - sd, 0.0, 1.0);
            if (cov > 1e-6f) {
                stroke_put_px(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                              px, py, cov, r, g, b, eff_a, bm);
            }
        }
    }
}

static void raster_aa_box(bp_surface *surf, const uint8_t *clip_mask,
                          float *cov_buf, int cov_x0, int cov_y0, int cov_w,
                          double xmin, double ymin, double xmax, double ymax,
                          int band_y0, int band_y1,
                          float r, float g, float b, float eff_a, bp_blend_mode bm) {
    if (xmax <= 0.0 || xmin >= (double)surf->w ||
        ymax <= (double)band_y0 || ymin >= (double)band_y1) {
        return;
    }
    int bx0 = (int)floor(xmin);
    int bx1 = (int)ceil(xmax);
    int by0 = (int)floor(ymin);
    int by1 = (int)ceil(ymax);
    if (bx0 < 0) bx0 = 0;
    if (bx1 > surf->w) bx1 = surf->w;
    if (by0 < band_y0) by0 = band_y0;
    if (by1 > band_y1) by1 = band_y1;

    for (int py = by0; py < by1; py++) {
        double cy = fmax(0.0, fmin((double)(py + 1), ymax) - fmax((double)py, ymin));
        if (cy <= 1e-7) continue;
        for (int px = bx0; px < bx1; px++) {
            double cx = fmax(0.0, fmin((double)(px + 1), xmax) - fmax((double)px, xmin));
            float cov = (float)(cx * cy);
            if (cov > 1e-6f) {
                stroke_put_px(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                              px, py, cov, r, g, b, eff_a, bm);
            }
        }
    }
}

static inline void stroke_span_solid(bp_surface *surf, const uint8_t *clip_mask,
                                     float *cov_buf, int cov_x0, int cov_y0, int cov_w,
                                     int py, int rx0, int rx1,
                                     float r, float g, float b, float eff_a, bp_blend_mode bm) {
    if (!cov_buf && !clip_mask && !surf->premul && bm == BP_BM_NORMAL) {
        float * restrict dst = &surf->rgba[((size_t)py * (size_t)surf->w + (size_t)rx0) * 4];
        int n = rx1 - rx0;
        if (eff_a >= 0.9999f) {
            for (int i = 0; i < n; i++) {
                dst[0] = r;
                dst[1] = g;
                dst[2] = b;
                dst[3] = 1.0f;
                dst += 4;
            }
        } else {
            float sr_a = r * eff_a;
            float sg_a = g * eff_a;
            float sb_a = b * eff_a;
            float inv_sa = 1.0f - eff_a;
            int i = 0;
            if (n >= 16) {
                for (; i + 4 <= n; i += 4) {
                    if (dst[3] >= 0.9999f && dst[7] >= 0.9999f &&
                        dst[11] >= 0.9999f && dst[15] >= 0.9999f) {
                        for (int k = 0; k < 4; k++) {
                            dst[k * 4 + 0] = dst[k * 4 + 0] * inv_sa + sr_a;
                            dst[k * 4 + 1] = dst[k * 4 + 1] * inv_sa + sg_a;
                            dst[k * 4 + 2] = dst[k * 4 + 2] * inv_sa + sb_a;
                        }
                        dst += 16;
                        continue;
                    }
                    for (int k = 0; k < 4; k++) {
                        float ba = dst[3];
                        if (ba >= 0.9999f) {
                            dst[0] = dst[0] * inv_sa + sr_a;
                            dst[1] = dst[1] * inv_sa + sg_a;
                            dst[2] = dst[2] * inv_sa + sb_a;
                        } else if (ba <= 1e-7f) {
                            dst[0] = r;
                            dst[1] = g;
                            dst[2] = b;
                            dst[3] = eff_a;
                        } else {
                            float bw = ba * inv_sa;
                            float ar = eff_a + bw;
                            float inv_ar = 1.0f / ar;
                            dst[0] = (dst[0] * bw + sr_a) * inv_ar;
                            dst[1] = (dst[1] * bw + sg_a) * inv_ar;
                            dst[2] = (dst[2] * bw + sb_a) * inv_ar;
                            dst[3] = ar;
                        }
                        dst += 4;
                    }
                }
            }
            for (; i < n; i++) {
                float ba = dst[3];
                if (ba >= 0.9999f) {
                    dst[0] = dst[0] * inv_sa + sr_a;
                    dst[1] = dst[1] * inv_sa + sg_a;
                    dst[2] = dst[2] * inv_sa + sb_a;
                } else if (ba <= 1e-7f) {
                    dst[0] = r;
                    dst[1] = g;
                    dst[2] = b;
                    dst[3] = eff_a;
                } else {
                    float bw = ba * inv_sa;
                    float ar = eff_a + bw;
                    float inv_ar = 1.0f / ar;
                    dst[0] = (dst[0] * bw + sr_a) * inv_ar;
                    dst[1] = (dst[1] * bw + sg_a) * inv_ar;
                    dst[2] = (dst[2] * bw + sb_a) * inv_ar;
                    dst[3] = ar;
                }
                dst += 4;
            }
        }
        return;
    }

    for (int px = rx0; px < rx1; px++) {
        stroke_put_px(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                      px, py, 1.0f, r, g, b, eff_a, bm);
    }
}

static void raster_solid_rect(bp_surface *surf, const uint8_t *clip_mask,
                              float *cov_buf, int cov_x0, int cov_y0, int cov_w,
                              double xmin, double ymin, double xmax, double ymax,
                              int band_y0, int band_y1,
                              float r, float g, float b, float eff_a, bp_blend_mode bm) {
    if (xmax <= 0.0 || xmin >= (double)surf->w ||
        ymax <= (double)band_y0 || ymin >= (double)band_y1) {
        return;
    }
    int bx0 = (int)ceil(xmin - 0.5);
    int bx1 = (int)floor(xmax - 0.5) + 1;
    int by0 = (int)ceil(ymin - 0.5);
    int by1 = (int)floor(ymax - 0.5) + 1;
    if (bx0 < 0) bx0 = 0;
    if (bx1 > surf->w) bx1 = surf->w;
    if (by0 < band_y0) by0 = band_y0;
    if (by1 > band_y1) by1 = band_y1;
    if (bx0 >= bx1 || by0 >= by1) return;

    for (int py = by0; py < by1; py++) {
        stroke_span_solid(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                          py, bx0, bx1, r, g, b, eff_a, bm);
    }
}

static void raster_aa_segment(bp_surface *surf, const uint8_t *clip_mask,
                              float *cov_buf, int cov_x0, int cov_y0, int cov_w,
                              bp_pt p0, bp_pt p1, double half_w, int line_cap,
                              int band_y0, int band_y1,
                              float r, float g, float b, float eff_a, bp_blend_mode bm) {
    double dx = p1.x - p0.x;
    double dy = p1.y - p0.y;
    double len2 = dx * dx + dy * dy;

    if (len2 < 1e-18) {
        if (line_cap == 1) {
            raster_aa_disk(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                           p0.x, p0.y, half_w, band_y0, band_y1, r, g, b, eff_a, bm);
        } else if (line_cap == 2) {
            raster_aa_box(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                          p0.x - half_w, p0.y - half_w, p0.x + half_w, p0.y + half_w,
                          band_y0, band_y1, r, g, b, eff_a, bm);
        }
        return;
    }

    bool hard_butt = (line_cap == 0 && half_w >= 1.0);

    /* Fast path for axis-aligned horizontal or vertical segments */
    if (fabs(dy) < 1e-6) {
        double xmin = fmin(p0.x, p1.x);
        double xmax = fmax(p0.x, p1.x);
        double yc = 0.5 * (p0.y + p1.y);
        if (hard_butt) {
            raster_solid_rect(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                              xmin, yc - half_w, xmax, yc + half_w,
                              band_y0, band_y1, r, g, b, eff_a, bm);
            return;
        }
        if (line_cap == 2 || (line_cap == 1 && half_w <= 1.0)) {
            xmin -= half_w;
            xmax += half_w;
        }
        raster_aa_box(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                      xmin, yc - half_w, xmax, yc + half_w,
                      band_y0, band_y1, r, g, b, eff_a, bm);
        if (line_cap == 1 && half_w > 1.0) {
            raster_aa_disk(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                           p0.x, yc, half_w, band_y0, band_y1, r, g, b, eff_a, bm);
            raster_aa_disk(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                           p1.x, yc, half_w, band_y0, band_y1, r, g, b, eff_a, bm);
        }
        return;
    }
    if (fabs(dx) < 1e-6) {
        double ymin = fmin(p0.y, p1.y);
        double ymax = fmax(p0.y, p1.y);
        double xc = 0.5 * (p0.x + p1.x);
        if (hard_butt) {
            raster_solid_rect(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                              xc - half_w, ymin, xc + half_w, ymax,
                              band_y0, band_y1, r, g, b, eff_a, bm);
            return;
        }
        if (line_cap == 2 || (line_cap == 1 && half_w <= 1.0)) {
            ymin -= half_w;
            ymax += half_w;
        }
        raster_aa_box(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                      xc - half_w, ymin, xc + half_w, ymax,
                      band_y0, band_y1, r, g, b, eff_a, bm);
        if (line_cap == 1 && half_w > 1.0) {
            raster_aa_disk(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                           xc, p0.y, half_w, band_y0, band_y1, r, g, b, eff_a, bm);
            raster_aa_disk(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                           xc, p1.y, half_w, band_y0, band_y1, r, g, b, eff_a, bm);
        }
        return;
    }

    /* General oblique thick segment */
    double pad = (line_cap == 2 ? half_w * 1.41421356237 : half_w) + 1.0;
    double bminx = fmin(p0.x, p1.x) - pad;
    double bmaxx = fmax(p0.x, p1.x) + pad;
    double bminy = fmin(p0.y, p1.y) - pad;
    double bmaxy = fmax(p0.y, p1.y) + pad;

    if (bmaxx <= 0.0 || bminx >= (double)surf->w ||
        bmaxy <= (double)band_y0 || bminy >= (double)band_y1) {
        return;
    }

    int bx0 = (int)floor(bminx);
    int bx1 = (int)ceil(bmaxx);
    int by0 = (int)floor(bminy);
    int by1 = (int)ceil(bmaxy);
    if (bx0 < 0) bx0 = 0;
    if (bx1 > surf->w) bx1 = surf->w;
    if (by0 < band_y0) by0 = band_y0;
    if (by1 > band_y1) by1 = band_y1;
    if (bx0 >= bx1 || by0 >= by1) return;

    double len = sqrt(len2);
    double inv_len = 1.0 / len;
    double ux = dx * inv_len;
    double uy = dy * inv_len;
    double nx = -uy;
    double ny = ux;

    if (hard_butt) {
        double min_cx = (double)bx0 + 0.5;
        double max_cx = (double)(bx1 - 1) + 0.5;
        double inv_ux = (fabs(ux) > 1e-12) ? (1.0 / ux) : 0.0;
        double inv_nx = (fabs(nx) > 1e-12) ? (1.0 / nx) : 0.0;
        double yoff0 = ((double)by0 + 0.5) - p0.y;

        if (inv_ux != 0.0 && inv_nx != 0.0) {
            double xt = (ux > 0.0 ? (-yoff0 * uy) : (len - yoff0 * uy)) * inv_ux + p0.x;
            double dxt = -uy * inv_ux;
            double xt_w = fabs(len * inv_ux);

            double xn = (nx > 0.0 ? (-half_w - yoff0 * ny) : (half_w - yoff0 * ny)) * inv_nx + p0.x;
            double dxn = -ny * inv_nx;
            double xn_w = fabs(2.0 * half_w * inv_nx);

            for (int py = by0; py < by1; py++) {
                double x_lo = xt > xn ? xt : xn;
                if (min_cx > x_lo) x_lo = min_cx;
                double xt_hi = xt + xt_w;
                double xn_hi = xn + xn_w;
                double x_hi = xt_hi < xn_hi ? xt_hi : xn_hi;
                if (max_cx < x_hi) x_hi = max_cx;
                xt += dxt;
                xn += dxn;
                if (x_lo > x_hi) continue;
                double v0 = x_lo - 0.5;
                int rx0 = (int)v0;
                if ((double)rx0 < v0) rx0++;
                int rx1 = (int)(x_hi + 0.5);
                if (rx0 < bx0) rx0 = bx0;
                if (rx1 > bx1) rx1 = bx1;
                if (rx0 < rx1) {
                    stroke_span_solid(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                                      py, rx0, rx1, r, g, b, eff_a, bm);
                }
            }
        } else {
            for (int py = by0; py < by1; py++) {
                double yoff = ((double)py + 0.5) - p0.y;
                double x_lo = min_cx;
                double x_hi = max_cx;
                if (inv_ux != 0.0) {
                    double a = (-yoff * uy) * inv_ux + p0.x;
                    double b_val = (len - yoff * uy) * inv_ux + p0.x;
                    double tlo = ux > 0.0 ? a : b_val;
                    double thi = ux > 0.0 ? b_val : a;
                    if (tlo > x_lo) x_lo = tlo;
                    if (thi < x_hi) x_hi = thi;
                } else {
                    double t = yoff * uy;
                    if (t < 0.0 || t > len) continue;
                }
                if (inv_nx != 0.0) {
                    double a = (-half_w - yoff * ny) * inv_nx + p0.x;
                    double b_val = (half_w - yoff * ny) * inv_nx + p0.x;
                    double nlo = nx > 0.0 ? a : b_val;
                    double nhi = nx > 0.0 ? b_val : a;
                    if (nlo > x_lo) x_lo = nlo;
                    if (nhi < x_hi) x_hi = nhi;
                } else {
                    if (fabs(yoff * ny) > half_w) continue;
                }
                if (x_lo > x_hi) continue;
                double v0 = x_lo - 0.5;
                int rx0 = (int)v0;
                if ((double)rx0 < v0) rx0++;
                int rx1 = (int)(x_hi + 0.5);
                if (rx0 < bx0) rx0 = bx0;
                if (rx1 > bx1) rx1 = bx1;
                if (rx0 < rx1) {
                    stroke_span_solid(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                                      py, rx0, rx1, r, g, b, eff_a, bm);
                }
            }
        }
        return;
    }

    double t_pad = (line_cap != 0 ? half_w : 0.0) + 0.5001;
    double w_pad = half_w + 0.5001;
    double inv_ux = (fabs(ux) > 1e-12) ? (1.0 / ux) : 0.0;
    double inv_nx = (fabs(nx) > 1e-12) ? (1.0 / nx) : 0.0;

    for (int py = by0; py < by1; py++) {
        double yoff = ((double)py + 0.5) - p0.y;
        double x_lo = (double)bx0 + 0.5;
        double x_hi = (double)(bx1 - 1) + 0.5;
        if (inv_ux != 0.0) {
            double a = (-t_pad - yoff * uy) * inv_ux + p0.x;
            double b_val = (len + t_pad - yoff * uy) * inv_ux + p0.x;
            double tlo = ux > 0.0 ? a : b_val;
            double thi = ux > 0.0 ? b_val : a;
            if (tlo > x_lo) x_lo = tlo;
            if (thi < x_hi) x_hi = thi;
        }
        if (inv_nx != 0.0) {
            double a = (-w_pad - yoff * ny) * inv_nx + p0.x;
            double b_val = (w_pad - yoff * ny) * inv_nx + p0.x;
            double nlo = nx > 0.0 ? a : b_val;
            double nhi = nx > 0.0 ? b_val : a;
            if (nlo > x_lo) x_lo = nlo;
            if (nhi < x_hi) x_hi = nhi;
        }
        if (x_lo > x_hi) continue;
        int rx0 = (int)floor(x_lo - 0.5);
        int rx1 = (int)ceil(x_hi - 0.5) + 1;
        if (rx0 < bx0) rx0 = bx0;
        if (rx1 > bx1) rx1 = bx1;

        for (int px = rx0; px < rx1; px++) {
            double xoff = ((double)px + 0.5) - p0.x;
            double t = xoff * ux + yoff * uy;
            double sd;
            if (line_cap == 1) {
                double tc = t < 0.0 ? 0.0 : (t > len ? len : t);
                double cx = xoff - tc * ux;
                double cy = yoff - tc * uy;
                sd = hypot(cx, cy) - half_w;
            } else {
                double d_perp = fabs(xoff * nx + yoff * ny);
                double d_along = fmax(-t, t - len);
                if (line_cap == 2) d_along -= half_w;
                double d_across = d_perp - half_w;
                if (d_along > 0.0 && d_across > 0.0) {
                    sd = hypot(d_along, d_across);
                } else {
                    sd = fmax(d_along, d_across);
                }
            }
            float cov = (float)bp_clampd(0.5 - sd, 0.0, 1.0);
            if (cov > 1e-6f) {
                stroke_put_px(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                              px, py, cov, r, g, b, eff_a, bm);
            }
        }
    }
}

static inline double edge_signed_dist(double px, double py, bp_pt a, bp_pt b) {
    double dx = b.x - a.x;
    double dy = b.y - a.y;
    double len = hypot(dx, dy);
    if (len < 1e-12) return 1e9;
    return ((px - a.x) * dy - (py - a.y) * dx) / len;
}

static void raster_aa_convex_tri(bp_surface *surf, const uint8_t *clip_mask,
                                 float *cov_buf, int cov_x0, int cov_y0, int cov_w,
                                 bp_pt a, bp_pt b, bp_pt c,
                                 int band_y0, int band_y1,
                                 float r, float g, float bl, float eff_a, bp_blend_mode bm) {
    /* Orient CCW in current coords so inside has consistent sign */
    double area2 = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (fabs(area2) < 1e-9) return;
    if (area2 < 0.0) { bp_pt tmp = b; b = c; c = tmp; }

    double minx = fmin(a.x, fmin(b.x, c.x)) - 1.0;
    double maxx = fmax(a.x, fmax(b.x, c.x)) + 1.0;
    double miny = fmin(a.y, fmin(b.y, c.y)) - 1.0;
    double maxy = fmax(a.y, fmax(b.y, c.y)) + 1.0;
    int bx0 = (int)floor(minx); if (bx0 < 0) bx0 = 0;
    int bx1 = (int)ceil(maxx); if (bx1 > surf->w) bx1 = surf->w;
    int by0 = (int)floor(miny); if (by0 < band_y0) by0 = band_y0;
    int by1 = (int)ceil(maxy); if (by1 > band_y1) by1 = band_y1;

    for (int py = by0; py < by1; py++) {
        double cy = (double)py + 0.5;
        for (int px = bx0; px < bx1; px++) {
            double cx = (double)px + 0.5;
            /* With CCW (a, b, c) in screen coords, inside has (p-a) x (b-a) <= 0 */
            double d0 = edge_signed_dist(cx, cy, a, b);
            double d1 = edge_signed_dist(cx, cy, b, c);
            double d2 = edge_signed_dist(cx, cy, c, a);
            double sd = fmax(d0, fmax(d1, d2));
            float cov = (float)bp_clampd(0.5 - sd, 0.0, 1.0);
            if (cov > 1e-6f) {
                stroke_put_px(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                              px, py, cov, r, g, bl, eff_a, bm);
            }
        }
    }
}

static void raster_line_join(bp_surface *surf, const uint8_t *clip_mask,
                             float *cov_buf, int cov_x0, int cov_y0, int cov_w,
                             bp_pt p0, bp_pt p1, bp_pt p2,
                             double half_w, int line_join, double miter_limit,
                             int band_y0, int band_y1,
                             float r, float g, float b, float eff_a, bp_blend_mode bm) {
    double dx0 = p1.x - p0.x, dy0 = p1.y - p0.y;
    double dx1 = p2.x - p1.x, dy1 = p2.y - p1.y;
    double l0 = hypot(dx0, dy0), l1 = hypot(dx1, dy1);
    if (l0 < 1e-9 || l1 < 1e-9) return;
    double u0x = dx0 / l0, u0y = dy0 / l0;
    double u1x = dx1 / l1, u1y = dy1 / l1;

    if (line_join == 1) {
        raster_aa_disk(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                       p1.x, p1.y, half_w, band_y0, band_y1, r, g, b, eff_a, bm);
        return;
    }

    double cross = u0x * u1y - u0y * u1x;
    if (fabs(cross) < 1e-7) return;
    double dot = u0x * u1x + u0y * u1y;
    double sgn = (cross > 0.0) ? 1.0 : -1.0;

    double n0x = sgn * u0y, n0y = -sgn * u0x;
    double n1x = sgn * u1y, n1y = -sgn * u1x;

    bp_pt j0 = {p1.x + half_w * n0x, p1.y + half_w * n0y};
    bp_pt j1 = {p1.x + half_w * n1x, p1.y + half_w * n1y};

    raster_aa_convex_tri(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                         p1, j0, j1, band_y0, band_y1, r, g, b, eff_a, bm);

    if (line_join == 0) {
        double sin_half = sqrt(fmax(0.0, 0.5 * (1.0 + dot)));
        if (sin_half > 1e-7 && (1.0 / sin_half) <= miter_limit) {
            double denom = 1.0 + dot;
            if (denom > 1e-9) {
                bp_pt m = {
                    p1.x + half_w * (n0x + n1x) / denom,
                    p1.y + half_w * (n0y + n1y) / denom
                };
                raster_aa_convex_tri(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                                     j0, m, j1, band_y0, band_y1, r, g, b, eff_a, bm);
            }
        }
    }
}

typedef struct stroke_path_task {
    const bp_path *path;
    const bp_seg *segs;
    int num_segs;
    bp_mat ctm;
    double half_w;
    int line_cap;
    int line_join;
    double miter_limit;
    bp_surface *surf;
    const uint8_t *clip_mask;
    float r, g, b, eff_a;
    bp_blend_mode bm;
    int band_y0, band_y1;
} stroke_path_task;

static void *stroke_path_worker(void *arg) {
    stroke_path_task *t = (stroke_path_task *)arg;
    if (t->segs) {
        for (int i = 0; i < t->num_segs; i++) {
            raster_aa_segment(t->surf, t->clip_mask, NULL, 0, 0, 0,
                              t->segs[i].p0, t->segs[i].p1, t->half_w, t->line_cap,
                              t->band_y0, t->band_y1,
                              t->r, t->g, t->b, t->eff_a, t->bm);
        }
        return NULL;
    }

    const bp_path *path = t->path;
    bp_mat m = t->ctm;
    bp_pt stack_pts[128];
    bp_pt *heap_pts = NULL;
    int heap_cap = 0;

    for (int si = 0; si < path->sub_len; si++) {
        const bp_subpath *sub = &path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        bool closed = BP_SUB_CLOSED(sub);
        if (cnt <= 0) continue;

        bp_pt *dpts = stack_pts;
        if (cnt > 128) {
            if (cnt > heap_cap) {
                free(heap_pts);
                heap_pts = (bp_pt *)malloc((size_t)cnt * sizeof(bp_pt));
                if (!heap_pts) continue;
                heap_cap = cnt;
            }
            dpts = heap_pts;
        }

        double miny = 1e300, maxy = -1e300;
        for (int i = 0; i < cnt; i++) {
            bp_pt sp = path->pts[sub->start + i];
            double dx = m.a * sp.x + m.c * sp.y + m.e;
            double dy = m.b * sp.x + m.d * sp.y + m.f;
            dpts[i].x = dx;
            dpts[i].y = dy;
            if (dy < miny) miny = dy;
            if (dy > maxy) maxy = dy;
        }
        double pad = t->half_w * 1.42 + 2.0;
        if (maxy + pad < (double)t->band_y0 || miny - pad >= (double)t->band_y1) {
            continue;
        }

        if (cnt == 1) {
            if (closed && t->line_cap != 0) {
                raster_aa_segment(t->surf, t->clip_mask, NULL, 0, 0, 0,
                                  dpts[0], dpts[0], t->half_w, t->line_cap,
                                  t->band_y0, t->band_y1,
                                  t->r, t->g, t->b, t->eff_a, t->bm);
            }
            continue;
        }

        int n_segs = closed ? cnt : (cnt - 1);
        /* For closed paths, suppress end caps at vertices; for open paths, apply caps at endpoints */
        int mid_cap = (t->half_w > 1.5 && t->line_join == 1) ? 1 : 0;
        for (int i = 0; i < n_segs; i++) {
            bp_pt p0 = dpts[i];
            bp_pt p1 = dpts[(i + 1 == cnt) ? 0 : (i + 1)];
            int seg_cap = mid_cap;
            if (!closed && n_segs == 1) {
                seg_cap = t->line_cap;
            } else if (!closed && (i == 0 || i == n_segs - 1)) {
                /* Open multi-segment path: draw end caps at endpoints via zero-len cap if needed */
                if (i == 0 && t->line_cap != 0) {
                    double dx = p1.x - p0.x, dy = p1.y - p0.y;
                    double l = hypot(dx, dy);
                    if (l > 1e-9) {
                        if (t->line_cap == 1) {
                            raster_aa_disk(t->surf, t->clip_mask, NULL, 0, 0, 0,
                                           p0.x, p0.y, t->half_w, t->band_y0, t->band_y1,
                                           t->r, t->g, t->b, t->eff_a, t->bm);
                        } else if (t->line_cap == 2) {
                            bp_pt ext = {p0.x - (dx / l) * t->half_w, p0.y - (dy / l) * t->half_w};
                            raster_aa_segment(t->surf, t->clip_mask, NULL, 0, 0, 0,
                                              ext, p0, t->half_w, 0,
                                              t->band_y0, t->band_y1,
                                              t->r, t->g, t->b, t->eff_a, t->bm);
                        }
                    }
                }
                if (i == n_segs - 1 && t->line_cap != 0) {
                    double dx = p1.x - p0.x, dy = p1.y - p0.y;
                    double l = hypot(dx, dy);
                    if (l > 1e-9) {
                        if (t->line_cap == 1) {
                            raster_aa_disk(t->surf, t->clip_mask, NULL, 0, 0, 0,
                                           p1.x, p1.y, t->half_w, t->band_y0, t->band_y1,
                                           t->r, t->g, t->b, t->eff_a, t->bm);
                        } else if (t->line_cap == 2) {
                            bp_pt ext = {p1.x + (dx / l) * t->half_w, p1.y + (dy / l) * t->half_w};
                            raster_aa_segment(t->surf, t->clip_mask, NULL, 0, 0, 0,
                                              p1, ext, t->half_w, 0,
                                              t->band_y0, t->band_y1,
                                              t->r, t->g, t->b, t->eff_a, t->bm);
                        }
                    }
                }
            }
            raster_aa_segment(t->surf, t->clip_mask, NULL, 0, 0, 0,
                              p0, p1, t->half_w, seg_cap,
                              t->band_y0, t->band_y1,
                              t->r, t->g, t->b, t->eff_a, t->bm);
        }

        if (t->half_w > 1.0 && cnt >= 3) {
            int n_joins = closed ? cnt : (cnt - 2);
            for (int i = 0; i < n_joins; i++) {
                int i0 = i;
                int i1 = (i + 1) % cnt;
                int i2 = (i + 2) % cnt;
                raster_line_join(t->surf, t->clip_mask, NULL, 0, 0, 0,
                                 dpts[i0], dpts[i1], dpts[i2],
                                 t->half_w, t->line_join, t->miter_limit,
                                 t->band_y0, t->band_y1,
                                 t->r, t->g, t->b, t->eff_a, t->bm);
            }
        }
    }

    free(heap_pts);
    return NULL;
}

static bp_seg *expand_dashed_segments(const bp_path *path, bp_mat ctm,
                                      const double *dash_arr, int dash_len,
                                      double dash_phase, int *out_len) {
    int pat_len = (dash_len % 2 == 1) ? (dash_len * 2) : dash_len;
    double *pat = (double *)malloc((size_t)pat_len * sizeof(double));
    if (!pat) { *out_len = 0; return NULL; }

    double period = 0.0;
    for (int i = 0; i < pat_len; i++) {
        double v = dash_arr[i % dash_len];
        pat[i] = v > 0.0 ? v : 0.0;
        period += pat[i];
    }
    if (period <= 1e-12) {
        free(pat);
        *out_len = 0;
        return NULL;
    }

    double phase = fmod(dash_phase, period);
    if (phase < 0.0) phase += period;

    int cap = path->pt_len * 2 + 64;
    int len = 0;
    bp_seg *segs = (bp_seg *)malloc((size_t)cap * sizeof(bp_seg));
    if (!segs) {
        free(pat);
        *out_len = 0;
        return NULL;
    }

    for (int si = 0; si < path->sub_len; si++) {
        const bp_subpath *sub = &path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        bool closed = BP_SUB_CLOSED(sub);
        if (cnt < 2) continue;

        int d_idx = 0;
        double rem = phase;
        int guard = 0;
        while (rem >= pat[d_idx] && guard++ < pat_len * 2) {
            rem -= pat[d_idx];
            d_idx = (d_idx + 1) % pat_len;
        }
        double d_left = pat[d_idx] - rem;
        bool d_on = ((d_idx & 1) == 0);

        int n_edges = closed ? cnt : (cnt - 1);
        for (int ei = 0; ei < n_edges; ei++) {
            bp_pt u0 = path->pts[sub->start + ei];
            bp_pt u1 = path->pts[sub->start + ((ei + 1 == cnt) ? 0 : (ei + 1))];
            double dx = u1.x - u0.x;
            double dy = u1.y - u0.y;
            double seg_len = hypot(dx, dy);
            if (seg_len < 1e-12) continue;

            double pos = 0.0;
            while (pos < seg_len - 1e-12) {
                double step = d_left < (seg_len - pos) ? d_left : (seg_len - pos);
                if (d_on && step > 1e-12) {
                    double t0 = pos / seg_len;
                    double t1 = (pos + step) / seg_len;
                    bp_pt s0 = {u0.x + dx * t0, u0.y + dy * t0};
                    bp_pt s1 = {u0.x + dx * t1, u0.y + dy * t1};
                    if (len == cap) {
                        cap *= 2;
                        bp_seg *ns = (bp_seg *)realloc(segs, (size_t)cap * sizeof(bp_seg));
                        if (!ns) { free(segs); free(pat); *out_len = 0; return NULL; }
                        segs = ns;
                    }
                    bp_mat_apply(ctm, s0.x, s0.y, &segs[len].p0.x, &segs[len].p0.y);
                    bp_mat_apply(ctm, s1.x, s1.y, &segs[len].p1.x, &segs[len].p1.y);
                    len++;
                }
                pos += step;
                d_left -= step;
                if (d_left <= 1e-12) {
                    int zguard = 0;
                    do {
                        d_idx = (d_idx + 1) % pat_len;
                        d_left = pat[d_idx];
                        d_on = ((d_idx & 1) == 0);
                    } while (d_left <= 1e-12 && ++zguard < pat_len);
                }
            }
        }
    }

    free(pat);
    *out_len = len;
    return segs;
}

void bp_rast_stroke_path(const bp_path *path, bp_mat ctm,
                         double line_width, int line_cap, int line_join, double miter_limit,
                         const double *dash_arr, int dash_len, double dash_phase,
                         float r, float g, float b, float a, bp_blend_mode bm,
                         const uint8_t *clip_mask, bp_surface *surf, int num_threads) {
    if (!path || path->sub_len == 0 || !surf || !surf->rgba ||
        surf->w <= 0 || surf->h <= 0 || a <= 1e-7f) {
        return;
    }

    double scale = bp_mat_scale(ctm);
    if (scale < 1e-12) scale = 1e-12;
    if (miter_limit <= 0.0) miter_limit = 10.0;

    double lw_px = (line_width <= 0.0) ? 1.0 : (line_width * scale);
    double eff_w = (lw_px < 1.0) ? 1.0 : lw_px;
    float eff_a = (lw_px < 1.0) ? (a * (float)bp_clampd(lw_px, 0.0, 1.0)) : a;
    if (eff_a <= 1e-6f) return;

    double half_w = 0.5 * eff_w;

    /* Sub-pixel dash collapse rule */
    int eff_dash_len = dash_len;
    if (dash_arr && dash_len > 0) {
        double P = 0.0;
        for (int i = 0; i < dash_len; i++) {
            if (dash_arr[i] > 0.0) P += dash_arr[i];
        }
        if (P <= 1e-12) {
            eff_dash_len = 0;
        } else {
            double P_px = P * scale;
            if (P_px < 0.25) {
                double duty;
                if (dash_len % 2 == 1) {
                    duty = 0.5;
                } else {
                    double on_sum = 0.0;
                    for (int i = 0; i < dash_len; i += 2) {
                        if (dash_arr[i] > 0.0) on_sum += dash_arr[i];
                    }
                    duty = on_sum / P;
                }
                eff_a *= (float)bp_clampd(duty, 0.0, 1.0);
                if (eff_a <= 1e-6f) return;
                eff_dash_len = 0;
            }
        }
    } else {
        eff_dash_len = 0;
    }

    bp_seg *dash_segs = NULL;
    int num_dash_segs = 0;
    if (eff_dash_len > 0) {
        dash_segs = expand_dashed_segments(path, ctm, dash_arr, eff_dash_len, dash_phase, &num_dash_segs);
        if (!dash_segs || num_dash_segs == 0) {
            free(dash_segs);
            return;
        }
    }

    /* Fast path for single open straight segment (cannot self-overlap: zero allocation!) */
    if (!dash_segs && path->sub_len == 1 && !BP_SUB_CLOSED(&path->subs[0]) && BP_SUB_COUNT(&path->subs[0]) == 2) {
        bp_pt sp0 = path->pts[path->subs[0].start];
        bp_pt sp1 = path->pts[path->subs[0].start + 1];
        bp_pt p0, p1;
        bp_mat_apply(ctm, sp0.x, sp0.y, &p0.x, &p0.y);
        bp_mat_apply(ctm, sp1.x, sp1.y, &p1.x, &p1.y);
        raster_aa_segment(surf, clip_mask, NULL, 0, 0, 0,
                          p0, p1, half_w, line_cap, 0, surf->h,
                          r, g, b, eff_a, bm);
        return;
    }

    bool single_pt = (path->sub_len == 1 && BP_SUB_COUNT(&path->subs[0]) <= 1);

    /* Coverage-union buffer when translucent multi-segment stroke has joins/caps that would double-blend */
    if (!dash_segs && !single_pt && eff_a < 0.999f && path->sub_len < 64 && path->pt_len < 512 && half_w > 0.75) {
        double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
        for (int i = 0; i < path->pt_len; i++) {
            double dx, dy;
            bp_mat_apply(ctm, path->pts[i].x, path->pts[i].y, &dx, &dy);
            if (dx < minx) minx = dx;
            if (dx > maxx) maxx = dx;
            if (dy < miny) miny = dy;
            if (dy > maxy) maxy = dy;
        }
        double pad = half_w * 2.0 + 2.0;
        int bx0 = (int)floor(minx - pad); if (bx0 < 0) bx0 = 0;
        int by0 = (int)floor(miny - pad); if (by0 < 0) by0 = 0;
        int bx1 = (int)ceil(maxx + pad); if (bx1 > surf->w) bx1 = surf->w;
        int by1 = (int)ceil(maxy + pad); if (by1 > surf->h) by1 = surf->h;
        int bw = bx1 - bx0, bh = by1 - by0;
        if (bw > 0 && bh > 0 && (size_t)bw * (size_t)bh <= 4 * 1024 * 1024) {
            float *cov_buf = (float *)calloc((size_t)bw * (size_t)bh, sizeof(float));
            if (cov_buf) {
                for (int si = 0; si < path->sub_len; si++) {
                    const bp_subpath *sub = &path->subs[si];
                    int cnt = BP_SUB_COUNT(sub);
                    bool closed = BP_SUB_CLOSED(sub);
                    if (cnt <= 0) continue;
                    bp_pt dpts[512];
                    for (int i = 0; i < cnt; i++) {
                        bp_mat_apply(ctm, path->pts[sub->start + i].x,
                                     path->pts[sub->start + i].y, &dpts[i].x, &dpts[i].y);
                    }
                    if (cnt == 1) {
                        if (closed && line_cap != 0) {
                            raster_aa_segment(surf, clip_mask, cov_buf, bx0, by0, bw,
                                              dpts[0], dpts[0], half_w, line_cap, by0, by1,
                                              r, g, b, eff_a, bm);
                        }
                        continue;
                    }
                    int n_segs = closed ? cnt : (cnt - 1);
                    for (int i = 0; i < n_segs; i++) {
                        bp_pt p0 = dpts[i];
                        bp_pt p1 = dpts[(i + 1 == cnt) ? 0 : (i + 1)];
                        int sc = (!closed && n_segs == 1) ? line_cap : (line_join == 1 ? 1 : 0);
                        if (!closed && n_segs > 1 && i == 0 && line_cap != 0) {
                            double dx = p1.x - p0.x, dy = p1.y - p0.y, l = hypot(dx, dy);
                            if (l > 1e-9) {
                                if (line_cap == 1) {
                                    raster_aa_disk(surf, clip_mask, cov_buf, bx0, by0, bw,
                                                   p0.x, p0.y, half_w, by0, by1, r, g, b, eff_a, bm);
                                } else {
                                    bp_pt ext = {p0.x - (dx / l) * half_w, p0.y - (dy / l) * half_w};
                                    raster_aa_segment(surf, clip_mask, cov_buf, bx0, by0, bw,
                                                      ext, p0, half_w, 0, by0, by1, r, g, b, eff_a, bm);
                                }
                            }
                        }
                        if (!closed && n_segs > 1 && i == n_segs - 1 && line_cap != 0) {
                            double dx = p1.x - p0.x, dy = p1.y - p0.y, l = hypot(dx, dy);
                            if (l > 1e-9) {
                                if (line_cap == 1) {
                                    raster_aa_disk(surf, clip_mask, cov_buf, bx0, by0, bw,
                                                   p1.x, p1.y, half_w, by0, by1, r, g, b, eff_a, bm);
                                } else {
                                    bp_pt ext = {p1.x + (dx / l) * half_w, p1.y + (dy / l) * half_w};
                                    raster_aa_segment(surf, clip_mask, cov_buf, bx0, by0, bw,
                                                      p1, ext, half_w, 0, by0, by1, r, g, b, eff_a, bm);
                                }
                            }
                        }
                        raster_aa_segment(surf, clip_mask, cov_buf, bx0, by0, bw,
                                          p0, p1, half_w, sc, by0, by1, r, g, b, eff_a, bm);
                    }
                    if (half_w > 1.0 && cnt >= 3) {
                        int n_joins = closed ? cnt : (cnt - 2);
                        for (int i = 0; i < n_joins; i++) {
                            raster_line_join(surf, clip_mask, cov_buf, bx0, by0, bw,
                                             dpts[i], dpts[(i + 1) % cnt], dpts[(i + 2) % cnt],
                                             half_w, line_join, miter_limit, by0, by1,
                                             r, g, b, eff_a, bm);
                        }
                    }
                }

                if (!surf->premul) {
                    for (int py = by0; py < by1; py++) {
                        size_t row_off = (size_t)(py - by0) * (size_t)bw;
                        size_t dst_row = (size_t)py * (size_t)surf->w;
                        for (int px = bx0; px < bx1; px++) {
                            float cov = cov_buf[row_off + (size_t)(px - bx0)];
                            if (cov > 1e-6f) {
                                composite_straight_px(&surf->rgba[(dst_row + (size_t)px) * 4],
                                                      r, g, b, eff_a * cov, bm);
                            }
                        }
                    }
                } else {
                    for (int py = by0; py < by1; py++) {
                        for (int px = bx0; px < bx1; px++) {
                            float cov = cov_buf[(size_t)(py - by0) * (size_t)bw + (size_t)(px - bx0)];
                            if (cov > 1e-6f) {
                                bp_composite_pixel(surf, py * surf->w + px, r, g, b, eff_a * cov, bm);
                            }
                        }
                    }
                }
                free(cov_buf);
                return;
            }
        }
    }

    int h = surf->h;
    int nt = num_threads > 1 ? num_threads : 1;
    bool many = dash_segs ? (num_dash_segs >= 512)
                          : (path->sub_len >= 512 || path->pt_len >= 2048);
    if (!many || h < 32) nt = 1;
    if (nt > h) nt = h;
    if (nt > 64) nt = 64;

    if (nt == 1) {
        stroke_path_task t = {
            path, dash_segs, num_dash_segs, ctm,
            half_w, line_cap, line_join, miter_limit,
            surf, clip_mask, r, g, b, eff_a, bm, 0, h
        };
        stroke_path_worker(&t);
    } else {
        pthread_t threads[64];
        bool thread_ok[64] = {0};
        stroke_path_task tasks[64];
        for (int i = 0; i < nt; i++) {
            int y0 = (int)((int64_t)h * i / nt);
            int y1 = (int)((int64_t)h * (i + 1) / nt);
            tasks[i] = (stroke_path_task){
                path, dash_segs, num_dash_segs, ctm,
                half_w, line_cap, line_join, miter_limit,
                surf, clip_mask, r, g, b, eff_a, bm, y0, y1
            };
        }
        for (int i = 1; i < nt; i++) {
            if (bp_pthread_create_small(&threads[i], stroke_path_worker, &tasks[i]) == 0) {
                thread_ok[i] = true;
            } else {
                stroke_path_worker(&tasks[i]);
            }
        }
        stroke_path_worker(&tasks[0]);
        for (int i = 1; i < nt; i++) {
            if (thread_ok[i]) pthread_join(threads[i], NULL);
        }
    }

    free(dash_segs);
}

/* ============================================================================
 * 5. Font & Text Rasterizer
 * ============================================================================ */

#define BP_FONT_SANS        0
#define BP_FONT_SANS_BOLD   1
#define BP_FONT_SERIF       2
#define BP_FONT_MONO        3
#define BP_FONT_SERIF_BOLD  4
#define BP_FONT_MONO_BOLD   5
#define BP_FONT_SANS_ITALIC 6
#define BP_FONT_COUNT       7

#define BP_GLYPH_CACHE_SIZE      1024
#define BP_GLYPH_CACHE_MAX_BYTES (512u * 1024u)

typedef struct bp_font_face {
    uint8_t *ttf_data;
    size_t ttf_len;
    bool ttf_mmap;
    bool tried;
    stbtt_fontinfo info;
    float scale_1em;
    double ascii_adv[256]; /* Advance in 1-em units */
    bool loaded;
} bp_font_face;

typedef struct bp_glyph_entry {
    uint32_t codepoint;
    int32_t q_sx;
    int32_t q_sy;
    uint8_t font_id;
    bool occupied;
    int w, h, xoff, yoff;
    uint8_t *bitmap;
} bp_glyph_entry;

struct bp_font_cache {
    char font_dir[512];
    bp_font_face faces[BP_FONT_COUNT];
    bp_glyph_entry cache[BP_GLYPH_CACHE_SIZE];
    size_t glyph_bytes;
    pthread_mutex_t mu;
};

#ifdef _WIN32
static const char *k_font_filenames[BP_FONT_COUNT] = {
    "arial.ttf",
    "arialbd.ttf",
    "times.ttf",
    "cour.ttf",
    "timesbd.ttf",
    "courbd.ttf",
    "ariali.ttf"
};
#elif defined(__APPLE__)
static const char *k_font_filenames[BP_FONT_COUNT] = {
    "Arial.ttf",
    "Arial Bold.ttf",
    "Times New Roman.ttf",
    "Courier New.ttf",
    "Times New Roman Bold.ttf",
    "Courier New Bold.ttf",
    "Arial Italic.ttf"
};
#else
static const char *k_font_filenames[BP_FONT_COUNT] = {
    "LiberationSans-Regular.ttf",
    "LiberationSans-Bold.ttf",
    "LiberationSerif-Regular.ttf",
    "LiberationMono-Regular.ttf",
    "LiberationSerif-Bold.ttf",
    "LiberationMono-Bold.ttf",
    "LiberationSans-Italic.ttf"
};
#endif

static uint8_t *read_entire_file(const char *path, size_t *out_len, bool *out_mmap) {
    *out_mmap = false;
#ifdef __linux__
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size <= 64 * 1024 * 1024) {
            void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
            close(fd);
            if (m != MAP_FAILED) {
                *out_len = (size_t)st.st_size;
                *out_mmap = true;
                return (uint8_t *)m;
            }
        } else {
            close(fd);
        }
    }
#endif
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 64 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    size_t nr = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (nr != (size_t)sz) { free(buf); return NULL; }
    *out_len = nr;
    return buf;
}

static bool load_font_face(bp_font_face *face, const char *dir, const char *filename) {
    if (face->tried) return face->loaded;
    face->tried = true;
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, filename);
    size_t len = 0;
    bool is_mmap = false;
    uint8_t *data = read_entire_file(path, &len, &is_mmap);
    if (!data) return false;
    int off = stbtt_GetFontOffsetForIndex(data, 0);
    if (off < 0 || !stbtt_InitFont(&face->info, data, off)) {
#ifdef __linux__
        if (is_mmap) munmap(data, len);
        else free(data);
#else
        free(data);
#endif
        return false;
    }
    face->ttf_data = data;
    face->ttf_len = len;
    face->ttf_mmap = is_mmap;
    face->scale_1em = stbtt_ScaleForMappingEmToPixels(&face->info, 1.0f);
    for (int c = 0; c < 256; c++) {
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&face->info, c, &adv, &lsb);
        face->ascii_adv[c] = (double)adv * (double)face->scale_1em;
    }
    face->loaded = true;
    return true;
}

static bool ensure_font_face_loaded(bp_font_cache *fc, int id) {
    if (id < 0 || id >= BP_FONT_COUNT) return false;
    if (fc->faces[id].tried) return fc->faces[id].loaded;
    pthread_mutex_lock(&fc->mu);
    bool ok = load_font_face(&fc->faces[id], fc->font_dir, k_font_filenames[id]);
    pthread_mutex_unlock(&fc->mu);
    return ok;
}

bp_font_cache *bp_font_cache_create(const char *font_dir) {
    bp_font_cache *fc = (bp_font_cache *)calloc(1, sizeof(bp_font_cache));
    if (!fc) return NULL;
    pthread_mutex_init(&fc->mu, NULL);
#ifdef _WIN32
    const char *dir = (font_dir && font_dir[0]) ? font_dir : "C:/Windows/Fonts";
#elif defined(__APPLE__)
    const char *dir = (font_dir && font_dir[0]) ? font_dir : "/System/Library/Fonts/Supplemental";
#else
    const char *dir = (font_dir && font_dir[0]) ? font_dir : "/usr/share/fonts/liberation";
#endif
    snprintf(fc->font_dir, sizeof(fc->font_dir), "%s", dir);
    return fc;
}

void bp_font_cache_trim(bp_font_cache *fc) {
    if (!fc) return;
    pthread_mutex_lock(&fc->mu);
    for (int i = 0; i < BP_GLYPH_CACHE_SIZE; i++) {
        if (fc->cache[i].bitmap) {
            free(fc->cache[i].bitmap);
            fc->cache[i].bitmap = NULL;
        }
        fc->cache[i].occupied = false;
    }
    fc->glyph_bytes = 0;
    pthread_mutex_unlock(&fc->mu);
}

void bp_font_cache_destroy(bp_font_cache *fc) {
    if (!fc) return;
    for (int i = 0; i < BP_GLYPH_CACHE_SIZE; i++) {
        free(fc->cache[i].bitmap);
    }
    for (int i = 0; i < BP_FONT_COUNT; i++) {
#ifdef __linux__
        if (fc->faces[i].ttf_mmap && fc->faces[i].ttf_data) {
            munmap(fc->faces[i].ttf_data, fc->faces[i].ttf_len);
        } else {
            free(fc->faces[i].ttf_data);
        }
#else
        free(fc->faces[i].ttf_data);
#endif
    }
    pthread_mutex_destroy(&fc->mu);
    free(fc);
}

static bool bp_strcasestr_has(const char *haystack, const char *needle) {
    if (!haystack || !needle) return false;
    size_t nlen = strlen(needle);
    if (nlen == 0) return true;
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static int select_font_id(bp_font_cache *fc, const char *base_font) {
    bool is_bold = bp_strcasestr_has(base_font, "Bold") || bp_strcasestr_has(base_font, "Black") ||
                   bp_strcasestr_has(base_font, "Heavy");
    bool is_italic = bp_strcasestr_has(base_font, "Italic") || bp_strcasestr_has(base_font, "Oblique");
    bool is_serif = bp_strcasestr_has(base_font, "Times") || bp_strcasestr_has(base_font, "Serif") ||
                    bp_strcasestr_has(base_font, "Georgia") || bp_strcasestr_has(base_font, "Palatino") ||
                    bp_strcasestr_has(base_font, "Garamond") || bp_strcasestr_has(base_font, "Roman");
    bool is_mono = bp_strcasestr_has(base_font, "Courier") || bp_strcasestr_has(base_font, "Mono") ||
                   bp_strcasestr_has(base_font, "Consolas") || bp_strcasestr_has(base_font, "Fixed");

    int pick = BP_FONT_SANS;
    if (is_mono) {
        pick = (is_bold && ensure_font_face_loaded(fc, BP_FONT_MONO_BOLD)) ? BP_FONT_MONO_BOLD : BP_FONT_MONO;
    } else if (is_serif) {
        pick = (is_bold && ensure_font_face_loaded(fc, BP_FONT_SERIF_BOLD)) ? BP_FONT_SERIF_BOLD : BP_FONT_SERIF;
    } else {
        if (is_bold && ensure_font_face_loaded(fc, BP_FONT_SANS_BOLD)) pick = BP_FONT_SANS_BOLD;
        else if (is_italic && ensure_font_face_loaded(fc, BP_FONT_SANS_ITALIC)) pick = BP_FONT_SANS_ITALIC;
        else pick = BP_FONT_SANS;
    }

    if (ensure_font_face_loaded(fc, pick)) return pick;
    for (int i = 0; i < BP_FONT_COUNT; i++) {
        if (ensure_font_face_loaded(fc, i)) return i;
    }
    return -1;
}

static uint32_t winansi_map_high(uint8_t b) {
    static const uint16_t tbl[32] = {
        0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
        0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178
    };
    if (b >= 0x80 && b <= 0x9F) return tbl[b - 0x80];
    return (uint32_t)b;
}

static uint32_t decode_next_cp(const uint8_t *bytes, size_t len, size_t *pos, bool utf16be) {
    if (utf16be) {
        if (*pos + 1 >= len) { *pos = len; return 0; }
        uint32_t w1 = ((uint32_t)bytes[*pos] << 8) | bytes[*pos + 1];
        *pos += 2;
        if (w1 >= 0xD800 && w1 <= 0xDBFF && *pos + 1 < len) {
            uint32_t w2 = ((uint32_t)bytes[*pos] << 8) | bytes[*pos + 1];
            if (w2 >= 0xDC00 && w2 <= 0xDFFF) {
                *pos += 2;
                return 0x10000u + (((w1 - 0xD800u) << 10) | (w2 - 0xDC00u));
            }
        }
        return w1;
    }

    uint8_t b0 = bytes[*pos];
    if (b0 < 0x80) {
        (*pos)++;
        return (uint32_t)b0;
    }
    if ((b0 & 0xE0) == 0xC0 && *pos + 1 < len) {
        uint8_t b1 = bytes[*pos + 1];
        if ((b1 & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(b0 & 0x1F) << 6) | (b1 & 0x3F);
            if (cp >= 0x80) { *pos += 2; return cp; }
        }
    } else if ((b0 & 0xF0) == 0xE0 && *pos + 2 < len) {
        uint8_t b1 = bytes[*pos + 1], b2 = bytes[*pos + 2];
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(b1 & 0x3F) << 6) | (b2 & 0x3F);
            if (cp >= 0x800) { *pos += 3; return cp; }
        }
    } else if ((b0 & 0xF8) == 0xF0 && *pos + 3 < len) {
        uint8_t b1 = bytes[*pos + 1], b2 = bytes[*pos + 2], b3 = bytes[*pos + 3];
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(b1 & 0x3F) << 12) |
                          ((uint32_t)(b2 & 0x3F) << 6) | (b3 & 0x3F);
            if (cp >= 0x10000 && cp <= 0x10FFFF) { *pos += 4; return cp; }
        }
    }
    (*pos)++;
    return winansi_map_high(b0);
}

static uint32_t glyph_hash(uint8_t font_id, uint32_t cp, int32_t q_sx, int32_t q_sy) {
    uint64_t h = 1469598103934665603ULL;
    h = (h ^ font_id) * 1099511628211ULL;
    h = (h ^ cp) * 1099511628211ULL;
    h = (h ^ (uint32_t)q_sx) * 1099511628211ULL;
    h = (h ^ (uint32_t)q_sy) * 1099511628211ULL;
    return (uint32_t)(h ^ (h >> 32));
}

static void get_glyph_bitmap(bp_font_cache *fc, int font_id, uint32_t cp,
                             double px_w, double px_h,
                             int *out_w, int *out_h, int *out_xoff, int *out_yoff,
                             const uint8_t **out_bmp, uint8_t **out_owned) {
    bp_font_face *face = &fc->faces[font_id];
    float sx = (float)(px_w * (double)face->scale_1em);
    float sy = (float)(px_h * (double)face->scale_1em);

    *out_owned = NULL;
    if (px_h > 96.0 || px_w > 96.0) {
        uint8_t *bmp = stbtt_GetCodepointBitmap(&face->info, sx, sy, (int)cp,
                                                out_w, out_h, out_xoff, out_yoff);
        *out_bmp = bmp;
        *out_owned = bmp;
        return;
    }

    int32_t q_sx = (int32_t)llround(px_w * 4.0);
    int32_t q_sy = (int32_t)llround(px_h * 4.0);
    if (q_sx < 1) q_sx = 1;
    if (q_sy < 1) q_sy = 1;

    uint32_t slot = glyph_hash((uint8_t)font_id, cp, q_sx, q_sy) & (BP_GLYPH_CACHE_SIZE - 1);

    pthread_mutex_lock(&fc->mu);
    bp_glyph_entry *e = &fc->cache[slot];
    if (e->occupied && e->font_id == (uint8_t)font_id &&
        e->codepoint == cp && e->q_sx == q_sx && e->q_sy == q_sy) {
        *out_w = e->w;
        *out_h = e->h;
        *out_xoff = e->xoff;
        *out_yoff = e->yoff;
        *out_bmp = e->bitmap;
        pthread_mutex_unlock(&fc->mu);
        return;
    }

    /* Cache miss: rasterize at quantized scale */
    float qsx = ((float)q_sx * 0.25f) * face->scale_1em;
    float qsy = ((float)q_sy * 0.25f) * face->scale_1em;
    int gw = 0, gh = 0, gxoff = 0, gyoff = 0;
    uint8_t *bmp = stbtt_GetCodepointBitmap(&face->info, qsx, qsy, (int)cp,
                                            &gw, &gh, &gxoff, &gyoff);

    size_t old_sz = (e->bitmap && e->w > 0 && e->h > 0) ? (size_t)e->w * (size_t)e->h : 0u;
    size_t new_sz = (bmp && gw > 0 && gh > 0) ? (size_t)gw * (size_t)gh : 0u;
    if (fc->glyph_bytes - old_sz + new_sz > BP_GLYPH_CACHE_MAX_BYTES) {
        /* Evict glyph cache if byte cap exceeded rather than growing unbounded */
        for (int i = 0; i < BP_GLYPH_CACHE_SIZE; i++) {
            free(fc->cache[i].bitmap);
            fc->cache[i].bitmap = NULL;
            fc->cache[i].occupied = false;
        }
        fc->glyph_bytes = 0;
        old_sz = 0;
    } else {
        free(e->bitmap);
        fc->glyph_bytes -= old_sz;
    }
    e->occupied = true;
    e->font_id = (uint8_t)font_id;
    e->codepoint = cp;
    e->q_sx = q_sx;
    e->q_sy = q_sy;
    e->w = gw;
    e->h = gh;
    e->xoff = gxoff;
    e->yoff = gyoff;
    e->bitmap = bmp;
    fc->glyph_bytes += new_sz;

    *out_w = gw;
    *out_h = gh;
    *out_xoff = gxoff;
    *out_yoff = gyoff;
    *out_bmp = bmp;
    pthread_mutex_unlock(&fc->mu);
}

void bp_rast_draw_text(bp_font_cache *fc, const char *base_font,
                       const uint8_t *bytes, size_t len,
                       bp_mat text_to_dev, double font_size,
                       float r, float g, float b, float a, bp_blend_mode bm,
                       const uint8_t *clip_mask, bp_surface *surf,
                       double *advance_out) {
    if (advance_out) *advance_out = 0.0;
    if (!fc || !bytes || len == 0 || font_size <= 0.0) return;

    int font_id = select_font_id(fc, base_font);
    if (font_id < 0) return;
    bp_font_face *face = &fc->faces[font_id];

    bool utf16be = (len >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF);
    size_t start_pos = utf16be ? 2 : 0;

    double px_w = font_size * hypot(text_to_dev.a, text_to_dev.b);
    double px_h = font_size * hypot(text_to_dev.c, text_to_dev.d);

    /* Sub-pixel culling */
    if (px_h < 0.5 || !surf || !surf->rgba || surf->w <= 0 || surf->h <= 0 || a <= 1e-7f) {
        if (advance_out) {
            double total_adv = 0.0;
            size_t pos = start_pos;
            while (pos < len) {
                uint32_t cp = decode_next_cp(bytes, len, &pos, utf16be);
                if (cp < 256) {
                    total_adv += face->ascii_adv[cp] * font_size;
                } else {
                    int adv = 0, lsb = 0;
                    stbtt_GetCodepointHMetrics(&face->info, (int)cp, &adv, &lsb);
                    total_adv += (double)adv * (double)face->scale_1em * font_size;
                }
            }
            *advance_out = total_adv;
        }
        return;
    }

    bool upright_axis_aligned = (fabs(text_to_dev.b) < 1e-4 && fabs(text_to_dev.c) < 1e-4 &&
                                 text_to_dev.a > 0.0 && text_to_dev.d < 0.0);

    double cur_tx = 0.0;
    size_t pos = start_pos;

    while (pos < len) {
        uint32_t cp = decode_next_cp(bytes, len, &pos, utf16be);

        double adv_em;
        if (cp < 256) {
            adv_em = face->ascii_adv[cp];
        } else {
            int adv = 0, lsb = 0;
            stbtt_GetCodepointHMetrics(&face->info, (int)cp, &adv, &lsb);
            adv_em = (double)adv * (double)face->scale_1em;
        }

        double gx_dev, gy_dev;
        bp_mat_apply(text_to_dev, cur_tx, 0.0, &gx_dev, &gy_dev);

        /* Fast per-glyph viewport culling before touching font cache or stbtt */
        double g_margin = 2.2 * (px_w > px_h ? px_w : px_h) + 4.0;
        if (gx_dev + g_margin < 0.0 || gx_dev - g_margin > (double)surf->w ||
            gy_dev + g_margin < 0.0 || gy_dev - g_margin > (double)surf->h) {
            cur_tx += adv_em * font_size;
            continue;
        }

        if (cp != ' ' && cp != '\t' && cp != '\n' && cp != '\r' &&
            (px_h > 256.0 || px_w > 256.0)) {
            /* Giant zoomed glyph: exact O(1) bbox cull, then analytical vector outline fill
             * (infinite sharpness, 0 giant bitmap allocations at 1000x-1000000x zoom). */
            int x0u = 0, y0u = 0, x1u = 0, y1u = 0;
            if (stbtt_GetCodepointBox(&face->info, (int)cp, &x0u, &y0u, &x1u, &y1u)) {
                double sc = (double)face->scale_1em * font_size;
                bp_mat gctm = bp_mat_mul((bp_mat){sc, 0.0, 0.0, sc, cur_tx, 0.0}, text_to_dev);
                double bx[4], by[4];
                bp_mat_apply(gctm, (double)x0u, (double)y0u, &bx[0], &by[0]);
                bp_mat_apply(gctm, (double)x1u, (double)y0u, &bx[1], &by[1]);
                bp_mat_apply(gctm, (double)x0u, (double)y1u, &bx[2], &by[2]);
                bp_mat_apply(gctm, (double)x1u, (double)y1u, &bx[3], &by[3]);
                double bminx = fmin(fmin(bx[0], bx[1]), fmin(bx[2], bx[3]));
                double bmaxx = fmax(fmax(bx[0], bx[1]), fmax(bx[2], bx[3]));
                double bminy = fmin(fmin(by[0], by[1]), fmin(by[2], by[3]));
                double bmaxy = fmax(fmax(by[0], by[1]), fmax(by[2], by[3]));
                if (!(bmaxx < -1.0 || bminx > (double)surf->w + 1.0 ||
                      bmaxy < -1.0 || bminy > (double)surf->h + 1.0)) {
                    stbtt_vertex *verts = NULL;
                    int nv = stbtt_GetCodepointShape(&face->info, (int)cp, &verts);
                    if (nv > 0 && verts) {
                        bp_path gpath;
                        bp_path_init(&gpath);
                        double gscale = bp_mat_scale(gctm);
                        double flat = (gscale > 1e-9) ? (0.25 / gscale) : 0.25;
                        if (flat < 1e-3) flat = 1e-3;
                        double px0 = 0.0, py0 = 0.0;
                        for (int vi = 0; vi < nv; vi++) {
                            double vx = (double)verts[vi].x;
                            double vy = (double)verts[vi].y;
                            if (verts[vi].type == STBTT_vmove) {
                                bp_path_move(&gpath, vx, vy);
                                px0 = vx; py0 = vy;
                            } else if (verts[vi].type == STBTT_vline) {
                                bp_path_line(&gpath, vx, vy);
                                px0 = vx; py0 = vy;
                            } else if (verts[vi].type == STBTT_vcurve) {
                                double cx = (double)verts[vi].cx;
                                double cy = (double)verts[vi].cy;
                                double c1x = px0 + (2.0 / 3.0) * (cx - px0);
                                double c1y = py0 + (2.0 / 3.0) * (cy - py0);
                                double c2x = vx + (2.0 / 3.0) * (cx - vx);
                                double c2y = vy + (2.0 / 3.0) * (cy - vy);
                                bp_path_cubic(&gpath, c1x, c1y, c2x, c2y, vx, vy, flat);
                                px0 = vx; py0 = vy;
                            } else if (verts[vi].type == STBTT_vcubic) {
                                bp_path_cubic(&gpath,
                                              (double)verts[vi].cx, (double)verts[vi].cy,
                                              (double)verts[vi].cx1, (double)verts[vi].cy1,
                                              vx, vy, flat);
                                px0 = vx; py0 = vy;
                            }
                        }
                        bp_rast_fill_path(&gpath, gctm, false, r, g, b, a, bm, clip_mask, surf, 1);
                        bp_path_free(&gpath);
                        stbtt_FreeShape(&face->info, verts);
                    }
                }
            }
            cur_tx += adv_em * font_size;
            continue;
        }

        int gw = 0, gh = 0, xoff = 0, yoff = 0;
        const uint8_t *bmp = NULL;
        uint8_t *owned = NULL;

        if (cp != ' ' && cp != '\t' && cp != '\n' && cp != '\r') {
            get_glyph_bitmap(fc, font_id, cp, px_w, px_h,
                             &gw, &gh, &xoff, &yoff, &bmp, &owned);
        }

        if (bmp && gw > 0 && gh > 0) {
            if (upright_axis_aligned) {
                int dst_x0 = (int)llround(gx_dev) + xoff;
                int dst_y0 = (int)llround(gy_dev) + yoff;
                int cx0 = dst_x0 < 0 ? 0 : dst_x0;
                int cy0 = dst_y0 < 0 ? 0 : dst_y0;
                int cx1 = (dst_x0 + gw) > surf->w ? surf->w : (dst_x0 + gw);
                int cy1 = (dst_y0 + gh) > surf->h ? surf->h : (dst_y0 + gh);

                for (int py = cy0; py < cy1; py++) {
                    int by = py - dst_y0;
                    const uint8_t *brow = &bmp[(size_t)by * (size_t)gw];
                    size_t srow = (size_t)py * (size_t)surf->w;
                    for (int px = cx0; px < cx1; px++) {
                        uint8_t cov_u8 = brow[px - dst_x0];
                        if (cov_u8 == 0) continue;
                        size_t idx = srow + (size_t)px;
                        if (clip_mask && !clip_mask[idx]) continue;
                        float sa = a * ((float)cov_u8 / 255.0f);
                        if (!surf->premul) {
                            composite_straight_px(&surf->rgba[idx * 4], r, g, b, sa, bm);
                        } else {
                            bp_composite_pixel(surf, (int)idx, r, g, b, sa, bm);
                        }
                    }
                }
            } else {
                /* General affine glyph mapping (rotated / skewed / mirrored text) */
                /* Bitmap (bx, by) -> text offset (bx * font_size / px_w, -by * font_size / px_h) */
                bp_mat bmp_to_dev;
                double sx_inv = font_size / px_w;
                double sy_inv = -font_size / px_h;
                bmp_to_dev.a = text_to_dev.a * sx_inv;
                bmp_to_dev.b = text_to_dev.b * sx_inv;
                bmp_to_dev.c = text_to_dev.c * sy_inv;
                bmp_to_dev.d = text_to_dev.d * sy_inv;
                bmp_to_dev.e = gx_dev + bmp_to_dev.a * xoff + bmp_to_dev.c * yoff;
                bmp_to_dev.f = gy_dev + bmp_to_dev.b * xoff + bmp_to_dev.d * yoff;

                bp_mat dev_to_bmp;
                if (bp_mat_invert(bmp_to_dev, &dev_to_bmp)) {
                    double corners[4][2] = {
                        {0.0, 0.0}, {(double)gw, 0.0},
                        {0.0, (double)gh}, {(double)gw, (double)gh}
                    };
                    double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
                    for (int k = 0; k < 4; k++) {
                        double dx, dy;
                        bp_mat_apply(bmp_to_dev, corners[k][0], corners[k][1], &dx, &dy);
                        if (dx < minx) minx = dx;
                        if (dx > maxx) maxx = dx;
                        if (dy < miny) miny = dy;
                        if (dy > maxy) maxy = dy;
                    }
                    int cx0 = (int)floor(minx) - 1; if (cx0 < 0) cx0 = 0;
                    int cy0 = (int)floor(miny) - 1; if (cy0 < 0) cy0 = 0;
                    int cx1 = (int)ceil(maxx) + 1; if (cx1 > surf->w) cx1 = surf->w;
                    int cy1 = (int)ceil(maxy) + 1; if (cy1 > surf->h) cy1 = surf->h;

                    for (int py = cy0; py < cy1; py++) {
                        for (int px = cx0; px < cx1; px++) {
                            double bx, by;
                            bp_mat_apply(dev_to_bmp, (double)px + 0.5, (double)py + 0.5, &bx, &by);
                            if (bx < 0.0 || bx >= (double)gw || by < 0.0 || by >= (double)gh) continue;
                            double fx = bx - 0.5, fy = by - 0.5;
                            int ix0 = (int)floor(fx), iy0 = (int)floor(fy);
                            float tx = (float)(fx - ix0), ty = (float)(fy - iy0);

                            float c00 = (ix0 >= 0 && iy0 >= 0 && ix0 < gw && iy0 < gh) ? bmp[iy0 * gw + ix0] / 255.0f : 0.0f;
                            float c10 = (ix0 + 1 >= 0 && iy0 >= 0 && ix0 + 1 < gw && iy0 < gh) ? bmp[iy0 * gw + ix0 + 1] / 255.0f : 0.0f;
                            float c01 = (ix0 >= 0 && iy0 + 1 >= 0 && ix0 < gw && iy0 + 1 < gh) ? bmp[(iy0 + 1) * gw + ix0] / 255.0f : 0.0f;
                            float c11 = (ix0 + 1 >= 0 && iy0 + 1 >= 0 && ix0 + 1 < gw && iy0 + 1 < gh) ? bmp[(iy0 + 1) * gw + ix0 + 1] / 255.0f : 0.0f;
                            float cov = (c00 * (1.0f - tx) + c10 * tx) * (1.0f - ty) +
                                        (c01 * (1.0f - tx) + c11 * tx) * ty;
                            if (cov <= 1e-6f) continue;

                            size_t idx = (size_t)py * (size_t)surf->w + (size_t)px;
                            if (clip_mask && !clip_mask[idx]) continue;
                            if (!surf->premul) {
                                composite_straight_px(&surf->rgba[idx * 4], r, g, b, a * cov, bm);
                            } else {
                                bp_composite_pixel(surf, (int)idx, r, g, b, a * cov, bm);
                            }
                        }
                    }
                }
            }
        }

        if (owned) {
            stbtt_FreeBitmap(owned, NULL);
        }

        cur_tx += adv_em * font_size;
    }

    if (advance_out) *advance_out = cur_tx;
}
