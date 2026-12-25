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
#include "bp_pool.h"
#include <ctype.h>
#if defined(__AVX2__) || defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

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

/* ==================== Background Fill Helpers ==================== */

/* Fill npx RGBA8888 pixels with the 32-bit colour c.  Wide stores handle the
 * common page-sized clear at memory bandwidth instead of 4 bytes per pixel. */
static void bp_fill_pixels(uint8_t *dst, size_t npx, uint32_t c) {
    size_t i = 0;
#if defined(__AVX2__)
    const __m256i v = _mm256_set1_epi32((int)c);
    for (; i + 8u <= npx; i += 8u) {
        _mm256_storeu_si256((__m256i *)(void *)(dst + i * 4u), v);
    }
#elif defined(__aarch64__)
    const uint32x4_t v = vdupq_n_u32(c);
    for (; i + 16u <= npx; i += 16u) {
        uint32_t *p = (uint32_t *)(void *)(dst + i * 4u);
        vst1q_u32(p, v);
        vst1q_u32(p + 4, v);
        vst1q_u32(p + 8, v);
        vst1q_u32(p + 12, v);
    }
    for (; i + 4u <= npx; i += 4u) {
        vst1q_u32((uint32_t *)(void *)(dst + i * 4u), v);
    }
#else
    uint64_t pair = ((uint64_t)c << 32) | (uint64_t)c;
    for (; i + 2u <= npx; i += 2u) memcpy(dst + i * 4u, &pair, 8u);
#endif
    for (; i < npx; i++) memcpy(dst + i * 4u, &c, 4u);
}

typedef struct {
    uint8_t *dst;
    size_t npx;
    uint32_t color;
} bp_fill_task;

static void *bp_fill_worker(void *arg) {
    const bp_fill_task *t = (const bp_fill_task *)arg;
    bp_fill_pixels(t->dst, t->npx, t->color);
    return NULL;
}

/* Materialize a page's initial canvas on the first paint that needs it.
 * Ordinary pages fill it with pending_bg_px (the render background); pages
 * that carry a transparency group fill it transparent and let
 * bp_surface_flatten_bg put the background underneath at the end.  A painting
 * op which overwrites the whole surface (the usual full-page opaque rectangle)
 * cancels the pending fill instead, since every pixel it would have produced
 * is replaced. */
void bp_surface_ensure_bg(bp_surface *surf) {
    if (!surf || !surf->pending_bg) return;
    surf->pending_bg = false;
    if (surf->rgba8_direct && !surf->rgba && !surf->premul) {
        int nt = surf->pending_bg_threads;
        if ((size_t)surf->w * (size_t)surf->h >= (8u << 20) && nt > 2) nt = 2;
        bp_fill_pixels_parallel(surf->rgba8_direct, (size_t)surf->w * (size_t)surf->h,
                                surf->pending_bg_px, nt);
    }
}

/* Composite the render background underneath the straight RGBA pixels of a
 * page transparency group (out = src over bg).  It runs only when rendering
 * is done, so blends and nested groups see the transparent page backdrop
 * instead of an opaque sheet of paper.  Ordinary pages already carry the
 * background, and an untouched canvas just becomes the background itself. */
void bp_surface_flatten_bg(bp_surface *surf, uint32_t bg_px) {
    if (!surf || !surf->rgba8_direct || surf->rgba || surf->premul) return;
    if (surf->pending_bg) {
        /* Nothing painted the canvas (or a full-page opaque rect replaced it):
         * materialize the pending backdrop color directly. */
        surf->pending_bg = false;
        bp_fill_pixels_parallel(surf->rgba8_direct, (size_t)surf->w * (size_t)surf->h,
                                surf->all_opaque ? surf->pending_bg_px : bg_px,
                                surf->pending_bg_threads);
        return;
    }
    if (surf->all_opaque) return;
    uint8_t bg8[4];
    memcpy(bg8, &bg_px, 4);
    uint8_t *d = surf->rgba8_direct;
    size_t n = (size_t)surf->w * (size_t)surf->h;
    unsigned ba = bg8[3];
    for (size_t i = 0; i < n; i++) {
        unsigned sa = d[i * 4u + 3u];
        if (sa == 255u) continue;
        if (sa == 0u) { memcpy(d + i * 4u, bg8, 4); continue; }
        unsigned ia = 255u - sa;
        for (int c = 0; c < 3; c++) {
            unsigned num = (unsigned)d[i * 4u + c] * sa + (unsigned)bg8[c] * ia;
            d[i * 4u + c] = (uint8_t)((num + 127u) / 255u);
        }
        if (ba == 255u) d[i * 4u + 3u] = 255u;
        else {
            unsigned oa = sa + (ba * ia + 127u) / 255u;
            d[i * 4u + 3u] = (uint8_t)(oa > 255u ? 255u : oa);
        }
    }
}

/* Fill npx pixels, splitting buffers of 16 MiB and more across the worker
 * pool so a 4000 px zoom clears in parallel.  Smaller pages stay on the
 * calling thread: waking workers costs more than filling 2-4 MiB, and on
 * large buffers a handful of writers already saturates memory bandwidth
 * (16 writers measure slower than 8).  Chunk edges are multiples of 8 px. */
void bp_fill_pixels_parallel(uint8_t *dst, size_t npx, uint32_t c, int num_threads) {
    int nt = num_threads > 1 ? num_threads : 1;
    if (nt > 8) nt = 8;
    if (nt <= 1 || npx < (size_t)4u * 1024u * 1024u) {
        bp_fill_pixels(dst, npx, c);
        return;
    }
    bp_fill_task tasks[8];
    size_t done = 0;
    for (int i = 0; i < nt; i++) {
        size_t end = (i == nt - 1) ? npx : (npx * (size_t)(i + 1) / (size_t)nt) & ~(size_t)7u;
        if (end < done) end = done;
        tasks[i].dst = dst + done * 4u;
        tasks[i].npx = end - done;
        tasks[i].color = c;
        done = end;
    }
    bp_pool_run_range(nt, bp_fill_worker, tasks, sizeof(tasks[0]));
}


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

    /* Straight-sided "curves": when both control points sit on the end points
     * of the chord (any of the four combinations: the "c" form with controls
     * at the ends, or the "v"/"y" shorthands whose implicit control is an end
     * point), both control distances are 0, so the subdivide loop below would
     * accept the first frame as flat and emit one line.  Decide that here,
     * before the square root, projections and stack traffic.  The tolerance
     * only absorbs last-bit rounding of coordinates written in two forms
     * ("4123.74" vs "4123.7400") and never exceeds half the flatness, so the
     * frame is still flat by the loop's own test and yields the same single
     * line to the end point. */
    {
        double cx = p->cur_x, cy = p->cur_y;
        double m = fabs(cx);
        if (fabs(cy) > m) m = fabs(cy);
        if (fabs(x3) > m) m = fabs(x3);
        if (fabs(y3) > m) m = fabs(y3);
        double eps = 4e-15 * m;
        if (eps < 1e-9) eps = 1e-9;
        double lim = flatness * 0.5;
        if (eps > lim) eps = lim;
        bool c1s = fabs(x1 - cx) <= eps && fabs(y1 - cy) <= eps;
        bool c1e = fabs(x1 - x3) <= eps && fabs(y1 - y3) <= eps;
        bool c2s = fabs(x2 - cx) <= eps && fabs(y2 - cy) <= eps;
        bool c2e = fabs(x2 - x3) <= eps && fabs(y2 - y3) <= eps;
        if ((c1s || c1e) && (c2s || c2e)) {
            bp_path_line(p, x3, y3);
            return;
        }
    }

    bp_cubic_frame stack[64];
    int sp = 0;
    stack[sp++] = (bp_cubic_frame){p->cur_x, p->cur_y, x1, y1, x2, y2, x3, y3, 0};
    const double flat2 = flatness * flatness;
    const double lim_lo_k = flat2 * (1.0 - 1e-5);
    const double lim_hi_k = flat2 * (1.0 + 1e-5);
    int sub_idx = p->sub_len - 1;
    int added = 0;

    while (sp > 0) {
        bp_cubic_frame f = stack[--sp];
        bool flat = (f.depth >= 10);
        if (!flat) {
            double dx = f.x3 - f.x0;
            double dy = f.y3 - f.y0;
            double d2 = dx * dx + dy * dy;
            bool decided = false;
            if (d2 >= 1e-18) {
                /* Fast test: when both control points project inside the chord,
                 * their distance to the chord is |cross|/len, so the flatness
                 * test is cross^2 <= flatness^2 * d2 without any sqrt/div.
                 * Only decide when clearly away from the threshold; otherwise
                 * (or when a projection falls outside the chord) fall through
                 * to the exact distance computation. */
                double v1x = f.x1 - f.x0, v1y = f.y1 - f.y0;
                double v2x = f.x2 - f.x0, v2y = f.y2 - f.y0;
                double dot1 = v1x * dx + v1y * dy;
                double dot2 = v2x * dx + v2y * dy;
                if (dot1 >= 0.0 && dot1 <= d2 && dot2 >= 0.0 && dot2 <= d2) {
                    double c1 = v1x * dy - v1y * dx;
                    double c2 = v2x * dy - v2y * dx;
                    double s1 = c1 * c1, s2 = c2 * c2;
                    if (s1 <= lim_lo_k * d2 && s2 <= lim_lo_k * d2) {
                        flat = true; decided = true;
                    } else if (s1 >= lim_hi_k * d2 || s2 >= lim_hi_k * d2) {
                        decided = true; /* not flat */
                    }
                }
            }
            if (!decided) {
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
        }

        if (flat || sp + 2 > 64) {
            if (p->pt_len < p->pt_cap || bp_path_grow_pts(p, 32)) {
                p->pts[p->pt_len++] = (bp_pt){f.x3, f.y3};
                added++;
            }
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
    if (added > 0) {
        p->subs[sub_idx].count_closed += (uint32_t)added;
        p->cur_x = x3;
        p->cur_y = y3;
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
    float n = bp_minf(c[0], bp_minf(c[1], c[2]));
    float x = bp_maxf(c[0], bp_maxf(c[1], c[2]));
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
    return bp_maxf(c[0], bp_maxf(c[1], c[2])) - bp_minf(c[0], bp_minf(c[1], c[2]));
}

static inline void blend_set_sat(float c[3], float s) {
    float r = c[0], g = c[1], b = c[2];
    float mn = bp_minf(r, bp_minf(g, b));
    float mx = bp_maxf(r, bp_maxf(g, b));
    float span = mx - mn;
    if (span <= 0.0f) {
        c[0] = 0.0f; c[1] = 0.0f; c[2] = 0.0f;
        return;
    }
    float k = s / span;
    c[0] = (r - mn) * k;
    c[1] = (g - mn) * k;
    c[2] = (b - mn) * k;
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
        return bp_minf(cb, cs);
    case BP_BM_LIGHTEN:
        return bp_maxf(cb, cs);
    case BP_BM_COLOR_DODGE:
        if (cb <= 0.0f) return 0.0f;
        if (cs >= 1.0f) return 1.0f;
        return bp_minf(1.0f, cb / (1.0f - cs));
    case BP_BM_COLOR_BURN:
        if (cb >= 1.0f) return 1.0f;
        if (cs <= 0.0f) return 0.0f;
        return 1.0f - bp_minf(1.0f, (1.0f - cb) / cs);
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

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

static inline void composite_straight_px_u16(uint16_t *dst, float sr, float sg, float sb,
                                             float sa, bp_blend_mode bm) {
    if (sa <= 1e-7f) return;
    if (sa > 1.0f) sa = 1.0f;
    if (bm == BP_BM_NORMAL) {
        if (sa >= 0.9999f) {
            dst[0] = (uint16_t)(bp_clampf(sr, 0.0f, 1.0f) * 32640.0f + 0.5f);
            dst[1] = (uint16_t)(bp_clampf(sg, 0.0f, 1.0f) * 32640.0f + 0.5f);
            dst[2] = (uint16_t)(bp_clampf(sb, 0.0f, 1.0f) * 32640.0f + 0.5f);
            dst[3] = 32640u;
            return;
        }
        if (dst[3] == 32640u) {
            float inv = 1.0f - sa;
            float sa32640 = sa * 32640.0f;
            float cr = sr * sa32640 + (float)dst[0] * inv + 0.5f;
            float cg = sg * sa32640 + (float)dst[1] * inv + 0.5f;
            float cb = sb * sa32640 + (float)dst[2] * inv + 0.5f;
            dst[0] = cr <= 0.0f ? 0u : (cr >= 32640.0f ? 32640u : (uint16_t)cr);
            dst[1] = cg <= 0.0f ? 0u : (cg >= 32640.0f ? 32640u : (uint16_t)cg);
            dst[2] = cb <= 0.0f ? 0u : (cb >= 32640.0f ? 32640u : (uint16_t)cb);
            return;
        }
    }
    const float inv32640 = 1.0f / 32640.0f;
    float tmp[4] = {
        (float)dst[0] * inv32640,
        (float)dst[1] * inv32640,
        (float)dst[2] * inv32640,
        (float)dst[3] * inv32640
    };
    composite_straight_px(tmp, sr, sg, sb, sa, bm);
    dst[0] = (uint16_t)(bp_clampf(tmp[0], 0.0f, 1.0f) * 32640.0f + 0.5f);
    dst[1] = (uint16_t)(bp_clampf(tmp[1], 0.0f, 1.0f) * 32640.0f + 0.5f);
    dst[2] = (uint16_t)(bp_clampf(tmp[2], 0.0f, 1.0f) * 32640.0f + 0.5f);
    dst[3] = (uint16_t)(bp_clampf(tmp[3], 0.0f, 1.0f) * 32640.0f + 0.5f);
}

BP_ALWAYS_INLINE void composite_straight_px_u8(uint8_t *dst, float sr, float sg, float sb,
                                            float sa, bp_blend_mode bm) {
    if (sa <= 1e-7f) return;
    if (sa > 1.0f) sa = 1.0f;

    if (bm == BP_BM_NORMAL) {
        if (sa >= 0.9999f) {
            dst[0] = bp_f32_to_u8(sr);
            dst[1] = bp_f32_to_u8(sg);
            dst[2] = bp_f32_to_u8(sb);
            dst[3] = 255u;
            return;
        }
        uint8_t ba8 = dst[3];
        if (ba8 == 255u) {
            float inv = 1.0f - sa;
            float sa255 = sa * 255.0f;
            float r = sr * sa255 + (float)dst[0] * inv + 0.5f;
            float g = sg * sa255 + (float)dst[1] * inv + 0.5f;
            float b = sb * sa255 + (float)dst[2] * inv + 0.5f;
            dst[0] = r <= 0.0f ? 0u : (r >= 255.0f ? 255u : (uint8_t)r);
            dst[1] = g <= 0.0f ? 0u : (g >= 255.0f ? 255u : (uint8_t)g);
            dst[2] = b <= 0.0f ? 0u : (b >= 255.0f ? 255u : (uint8_t)b);
            return;
        }
        if (ba8 == 0u) {
            dst[0] = bp_f32_to_u8(sr);
            dst[1] = bp_f32_to_u8(sg);
            dst[2] = bp_f32_to_u8(sb);
            dst[3] = bp_f32_to_u8(sa);
            return;
        }
    }
    const float inv255 = 1.0f / 255.0f;
    float tmp[4] = {
        (float)dst[0] * inv255,
        (float)dst[1] * inv255,
        (float)dst[2] * inv255,
        (float)dst[3] * inv255
    };
    composite_straight_px(tmp, sr, sg, sb, sa, bm);
    dst[0] = bp_f32_to_u8(tmp[0]);
    dst[1] = bp_f32_to_u8(tmp[1]);
    dst[2] = bp_f32_to_u8(tmp[2]);
    dst[3] = bp_f32_to_u8(tmp[3]);
}

void bp_composite_pixel(bp_surface *surf, int idx, float sr, float sg, float sb,
                        float sa, bp_blend_mode bm) {
    if (!surf || idx < 0 || idx >= surf->w * surf->h) return;
    if (surf->sbatch) bp_surface_flush_sbatch(surf, surf->sbatch_threads);
    if (!surf->rgba) {
        if (surf->rgba16 && !surf->premul) {
            composite_straight_px_u16(&surf->rgba16[(size_t)idx * 4u], sr, sg, sb, sa, bm);
            return;
        }
        if (!surf->rgba8_direct) return;
        uint8_t *dst = &surf->rgba8_direct[(size_t)idx * 4u];
        if (!surf->premul) {
            composite_straight_px_u8(dst, sr, sg, sb, sa, bm);
            return;
        }
        if (sa <= 1e-7f) return;
        if (sa > 1.0f) sa = 1.0f;
        const float inv255 = 1.0f / 255.0f;
        float ba = (float)dst[3] * inv255;
        float br = (ba > 1e-7f) ? ((float)dst[0] * inv255) / ba : 0.0f;
        float bg = (ba > 1e-7f) ? ((float)dst[1] * inv255) / ba : 0.0f;
        float bb = (ba > 1e-7f) ? ((float)dst[2] * inv255) / ba : 0.0f;
        float tmp[4] = {br, bg, bb, ba};
        composite_straight_px(tmp, sr, sg, sb, sa, bm);
        dst[0] = bp_f32_to_u8(tmp[0] * tmp[3]);
        dst[1] = bp_f32_to_u8(tmp[1] * tmp[3]);
        dst[2] = bp_f32_to_u8(tmp[2] * tmp[3]);
        dst[3] = bp_f32_to_u8(tmp[3]);
        return;
    }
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
    const uint8_t *clip8; /* 8-bit mask; mutually exclusive with smask_lum */
    float group_alpha;
    bp_blend_mode bm;
    int dx0, dy0;
    int w, y0, y1;
} comp_surf_task;

static inline void comp_surf_u8_smask_spec(uint8_t * restrict dst_u8, int dst_w,
                                           const uint8_t * restrict src_u8, int src_w,
                                           const float * restrict smask_lum, const uint8_t * restrict clip8,
                                           float group_alpha,
                                           bp_blend_mode bm, int dx0, int dy0, int w, int y0, int y1) {
    const float inv255 = 1.0f / 255.0f;
#if defined(__ARM_NEON) || defined(__aarch64__)
    const bool neon_bm = (bm == BP_BM_NORMAL || bm == BP_BM_MULTIPLY ||
                          bm == BP_BM_SCREEN || bm == BP_BM_DIFFERENCE);
    const float32x4_t v_inv255 = vdupq_n_f32(inv255);
    const float32x4_t v_255    = vdupq_n_f32(255.0f);
    const float32x4_t v_half   = vdupq_n_f32(0.5f);
    const float32x4_t v_zero   = vdupq_n_f32(0.0f);
    const float32x4_t v_one    = vdupq_n_f32(1.0f);
    const float32x4_t v_ga     = vdupq_n_f32(group_alpha);
#endif
    for (int y = y0; y < y1; y++) {
        size_t row_off = (size_t)(dy0 + y) * (size_t)dst_w + (size_t)dx0;
        const uint8_t * restrict sp = src_u8 + (size_t)y * (size_t)src_w * 4u;
        uint8_t * restrict dp = dst_u8 + row_off * 4u;
        const float * restrict sm = (!clip8 && smask_lum) ? (smask_lum + row_off) : NULL;
        const uint8_t * restrict cm = clip8 ? (clip8 + row_off) : NULL;
        int x = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        if (neon_bm) {
            for (; x + 4 <= w; x += 4, sp += 16, dp += 16) {
                /* Skip 4 fully-transparent source pixels in one check */
                if ((sp[3] | sp[7] | sp[11] | sp[15]) == 0u) continue;
                /* Fast 4-pixel SoA NEON path when all 4 destination pixels are opaque (alpha==255) */
                if ((dp[3] & dp[7] & dp[11] & dp[15]) == 255u) {
                    float32x4_t vm;
                    if (cm) {
                        uint32_t c4;
                        memcpy(&c4, cm + x, 4u);
                        vm = vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(c4)))))), v_inv255);
                    } else if (sm) {
                        vm = vminq_f32(vmaxq_f32(vld1q_f32(sm + x), v_zero), v_one);
                    } else {
                        vm = v_one;
                    }
                    uint8x8x4_t s4 = vld4_u8(sp);
                    uint8x8x4_t d4 = vld4_u8(dp);
                    float32x4_t sa = vmulq_f32(vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(s4.val[3])))), v_inv255), vmulq_f32(v_ga, vm));
                    float32x4_t sr = vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(s4.val[0])))), v_inv255);
                    float32x4_t sg = vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(s4.val[1])))), v_inv255);
                    float32x4_t sb = vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(s4.val[2])))), v_inv255);
                    float32x4_t br = vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(d4.val[0])))), v_inv255);
                    float32x4_t bg = vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(d4.val[1])))), v_inv255);
                    float32x4_t bb = vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(d4.val[2])))), v_inv255);
                    float32x4_t blr, blg, blb;
                    if (bm == BP_BM_NORMAL) {
                        blr = sr; blg = sg; blb = sb;
                    } else if (bm == BP_BM_MULTIPLY) {
                        blr = vmulq_f32(br, sr); blg = vmulq_f32(bg, sg); blb = vmulq_f32(bb, sb);
                    } else if (bm == BP_BM_SCREEN) {
                        blr = vsubq_f32(vaddq_f32(br, sr), vmulq_f32(br, sr));
                        blg = vsubq_f32(vaddq_f32(bg, sg), vmulq_f32(bg, sg));
                        blb = vsubq_f32(vaddq_f32(bb, sb), vmulq_f32(bb, sb));
                    } else {
                        blr = vabdq_f32(br, sr); blg = vabdq_f32(bg, sg); blb = vabdq_f32(bb, sb);
                    }
                    float32x4_t inv = vsubq_f32(v_one, sa);
                    float32x4_t or_ = vminq_f32(vmaxq_f32(vfmaq_f32(vmulq_f32(br, inv), blr, sa), v_zero), v_one);
                    float32x4_t og_ = vminq_f32(vmaxq_f32(vfmaq_f32(vmulq_f32(bg, inv), blg, sa), v_zero), v_one);
                    float32x4_t ob_ = vminq_f32(vmaxq_f32(vfmaq_f32(vmulq_f32(bb, inv), blb, sa), v_zero), v_one);
                    uint8x8_t r8 = vqmovn_u16(vcombine_u16(vqmovn_u32(vcvtq_u32_f32(vfmaq_f32(v_half, or_, v_255))), vdup_n_u16(0)));
                    uint8x8_t g8 = vqmovn_u16(vcombine_u16(vqmovn_u32(vcvtq_u32_f32(vfmaq_f32(v_half, og_, v_255))), vdup_n_u16(0)));
                    uint8x8_t b8 = vqmovn_u16(vcombine_u16(vqmovn_u32(vcvtq_u32_f32(vfmaq_f32(v_half, ob_, v_255))), vdup_n_u16(0)));
                    uint8x8_t a8 = vdup_n_u8(255u);
                    uint8x8x4_t out4 = {{ r8, g8, b8, a8 }};
                    uint8_t tmp[32];
                    vst4_u8(tmp, out4);
                    memcpy(dp, tmp, 16u);
                    continue;
                }
                for (int k = 0; k < 4; k++) {
                    const uint8_t *spk = sp + k * 4;
                    uint8_t *dpk = dp + k * 4;
                    uint8_t sa8 = spk[3];
                    if (sa8 == 0u) continue;
                    float m = cm ? ((float)cm[x + k] * inv255) : (sm ? sm[x + k] : 1.0f);
                    if (m <= 1e-7f) continue;
                    if (m > 1.0f) m = 1.0f;
                    float sa = (sa8 == 255u ? group_alpha : ((float)sa8 * inv255 * group_alpha)) * m;
                    if (sa <= 1e-7f) continue;
                    float sr = (float)spk[0] * inv255, sg = (float)spk[1] * inv255, sb = (float)spk[2] * inv255;
                    composite_straight_px_u8(dpk, sr, sg, sb, sa, bm);
                }
            }
        }
#endif
        for (; x < w; x++, sp += 4, dp += 4) {
            uint8_t sa8 = sp[3];
            if (sa8 == 0u) continue;
            float m = cm ? ((float)cm[x] * inv255) : (sm ? sm[x] : 1.0f);
            if (m <= 1e-7f) continue;
            if (m > 1.0f) m = 1.0f;
            float sa = (sa8 == 255u ? group_alpha : ((float)sa8 * inv255 * group_alpha)) * m;
            if (sa <= 1e-7f) continue;
            float sr = (float)sp[0] * inv255;
            float sg = (float)sp[1] * inv255;
            float sb = (float)sp[2] * inv255;
            if (dp[3] == 255u) {
                float br = (float)dp[0] * inv255;
                float bg = (float)dp[1] * inv255;
                float bb = (float)dp[2] * inv255;
                float bl_r, bl_g, bl_b;
                blend_rgb_inline(bm, br, bg, bb, sr, sg, sb, &bl_r, &bl_g, &bl_b);
                float inv = 1.0f - sa;
                dp[0] = bp_f32_to_u8(br * inv + bl_r * sa);
                dp[1] = bp_f32_to_u8(bg * inv + bl_g * sa);
                dp[2] = bp_f32_to_u8(bb * inv + bl_b * sa);
            } else {
                composite_straight_px_u8(dp, sr, sg, sb, sa, bm);
            }
        }
    }
}

static void *comp_surf_worker(void *arg) {
    comp_surf_task *t = (comp_surf_task *)arg;
    int w = t->w;
    int dx0 = t->dx0;
    int dy0 = t->dy0;
    bool src_premul = t->src->premul;
    bool dst_premul = t->dst->premul;
    bool src_u8 = (!t->src->rgba && t->src->rgba8_direct != NULL);
    bool dst_u8 = (!t->dst->rgba && t->dst->rgba8_direct != NULL);
    const float inv255 = 1.0f / 255.0f;

    /* Fast path 1: straight/premul u8 -> straight u8, Normal, alpha=1, no smask */
    if (src_u8 && dst_u8 && !dst_premul && !t->smask_lum && !t->clip8 &&
        t->bm == BP_BM_NORMAL && t->group_alpha >= 0.9999f) {
        const uint8_t * restrict sbase = t->src->rgba8_direct;
        uint8_t * restrict dbase = t->dst->rgba8_direct;
        int sw = t->src->w, dw = t->dst->w;
        if (!src_premul) {
            for (int y = t->y0; y < t->y1; y++) {
                const uint8_t * restrict sp = sbase + (size_t)y * (size_t)sw * 4u;
                uint8_t * restrict dp = dbase + ((size_t)(dy0 + y) * (size_t)dw + (size_t)dx0) * 4u;
                int x = 0;
#if defined(__AVX2__)
                const __m256i v_amask = _mm256_set1_epi32((int)0xFF000000u);
                for (; x + 8 <= w; x += 8, sp += 32, dp += 32) {
                    __m256i vs = _mm256_loadu_si256((const __m256i *)sp);
                    __m256i va = _mm256_and_si256(vs, v_amask);
                    if (_mm256_testc_si256(va, v_amask)) {
                        _mm256_storeu_si256((__m256i *)dp, vs);
                        continue;
                    }
                    if (_mm256_testz_si256(va, v_amask)) continue;
                    for (int k = 0; k < 8; k++) {
                        const uint8_t *up = sp + k * 4;
                        uint8_t *q = dp + k * 4;
                        uint8_t a = up[3];
                        if (a == 0u) continue;
                        if (a == 255u) { memcpy(q, up, 4u); continue; }
                        if (q[3] == 255u) {
                            uint32_t inv = 255u - a;
                            q[0] = (uint8_t)((up[0] * (uint32_t)a + q[0] * inv + 127u) / 255u);
                            q[1] = (uint8_t)((up[1] * (uint32_t)a + q[1] * inv + 127u) / 255u);
                            q[2] = (uint8_t)((up[2] * (uint32_t)a + q[2] * inv + 127u) / 255u);
                        } else {
                            composite_straight_px_u8(q, (float)up[0] * inv255, (float)up[1] * inv255,
                                                     (float)up[2] * inv255, (float)a * inv255, BP_BM_NORMAL);
                        }
                    }
                }
#elif defined(__SSE2__)
                const __m128i v_amask = _mm_set1_epi32((int)0xFF000000u);
                const __m128i v_zero = _mm_setzero_si128();
                for (; x + 4 <= w; x += 4, sp += 16, dp += 16) {
                    __m128i vs = _mm_loadu_si128((const __m128i *)sp);
                    __m128i va = _mm_and_si128(vs, v_amask);
                    if (_mm_movemask_epi8(_mm_cmpeq_epi32(va, v_amask)) == 0xFFFF) {
                        _mm_storeu_si128((__m128i *)dp, vs);
                        continue;
                    }
                    if (_mm_movemask_epi8(_mm_cmpeq_epi32(va, v_zero)) == 0xFFFF) continue;
                    for (int k = 0; k < 4; k++) {
                        const uint8_t *up = sp + k * 4;
                        uint8_t *q = dp + k * 4;
                        uint8_t a = up[3];
                        if (a == 0u) continue;
                        if (a == 255u) { memcpy(q, up, 4u); continue; }
                        if (q[3] == 255u) {
                            uint32_t inv = 255u - a;
                            q[0] = (uint8_t)((up[0] * (uint32_t)a + q[0] * inv + 127u) / 255u);
                            q[1] = (uint8_t)((up[1] * (uint32_t)a + q[1] * inv + 127u) / 255u);
                            q[2] = (uint8_t)((up[2] * (uint32_t)a + q[2] * inv + 127u) / 255u);
                        } else {
                            composite_straight_px_u8(q, (float)up[0] * inv255, (float)up[1] * inv255,
                                                     (float)up[2] * inv255, (float)a * inv255, BP_BM_NORMAL);
                        }
                    }
                }
#elif defined(__aarch64__)
                const uint32x4_t v_amask = vdupq_n_u32(0xFF000000u);
                for (; x + 4 <= w; x += 4, sp += 16, dp += 16) {
                    uint32x4_t vs = vld1q_u32((const uint32_t *)(const void *)sp);
                    uint32x4_t va = vandq_u32(vs, v_amask);
                    if (vminvq_u32(va) == 0xFF000000u) {
                        vst1q_u32((uint32_t *)(void *)dp, vs);
                        continue;
                    }
                    if (vmaxvq_u32(va) == 0u) continue;
                    for (int k = 0; k < 4; k++) {
                        const uint8_t *up = sp + k * 4;
                        uint8_t *q = dp + k * 4;
                        uint8_t a = up[3];
                        if (a == 0u) continue;
                        if (a == 255u) { memcpy(q, up, 4u); continue; }
                        if (q[3] == 255u) {
                            uint32_t inv = 255u - a;
                            q[0] = (uint8_t)((up[0] * (uint32_t)a + q[0] * inv + 127u) / 255u);
                            q[1] = (uint8_t)((up[1] * (uint32_t)a + q[1] * inv + 127u) / 255u);
                            q[2] = (uint8_t)((up[2] * (uint32_t)a + q[2] * inv + 127u) / 255u);
                        } else {
                            composite_straight_px_u8(q, (float)up[0] * inv255, (float)up[1] * inv255,
                                                     (float)up[2] * inv255, (float)a * inv255, BP_BM_NORMAL);
                        }
                    }
                }
#endif
                for (; x < w; x++, sp += 4, dp += 4) {
                    uint8_t a = sp[3];
                    if (a == 0u) continue;
                    if (a == 255u) { memcpy(dp, sp, 4u); continue; }
                    if (dp[3] == 255u) {
                        uint32_t inv = 255u - a;
                        dp[0] = (uint8_t)((sp[0] * (uint32_t)a + dp[0] * inv + 127u) / 255u);
                        dp[1] = (uint8_t)((sp[1] * (uint32_t)a + dp[1] * inv + 127u) / 255u);
                        dp[2] = (uint8_t)((sp[2] * (uint32_t)a + dp[2] * inv + 127u) / 255u);
                    } else {
                        composite_straight_px_u8(dp, (float)sp[0] * inv255, (float)sp[1] * inv255,
                                                 (float)sp[2] * inv255, (float)a * inv255, BP_BM_NORMAL);
                    }
                }
            }
            return NULL;
        } else {
            for (int y = t->y0; y < t->y1; y++) {
                const uint8_t * restrict sp = sbase + (size_t)y * (size_t)sw * 4u;
                uint8_t * restrict dp = dbase + ((size_t)(dy0 + y) * (size_t)dw + (size_t)dx0) * 4u;
                int x = 0;
#if defined(__aarch64__)
                const uint32x4_t v_amask = vdupq_n_u32(0xFF000000u);
                for (; x + 4 <= w; x += 4, sp += 16, dp += 16) {
                    uint32x4_t vs = vld1q_u32((const uint32_t *)(const void *)sp);
                    uint32x4_t va = vandq_u32(vs, v_amask);
                    if (vmaxvq_u32(va) == 0u) continue;
                    if (vminvq_u32(va) == 0xFF000000u) {
                        vst1q_u32((uint32_t *)(void *)dp, vs);
                        continue;
                    }
                    for (int k = 0; k < 4; k++) {
                        const uint8_t *up = sp + k * 4;
                        uint8_t *q = dp + k * 4;
                        uint8_t a = up[3];
                        if (a == 0u) continue;
                        if (a == 255u) { memcpy(q, up, 4u); continue; }
                        if (q[3] == 255u) {
                            uint32_t inv = 255u - a;
                            uint32_t r = (uint32_t)up[0] + ((uint32_t)q[0] * inv + 127u) / 255u;
                            uint32_t g = (uint32_t)up[1] + ((uint32_t)q[1] * inv + 127u) / 255u;
                            uint32_t b = (uint32_t)up[2] + ((uint32_t)q[2] * inv + 127u) / 255u;
                            q[0] = r > 255u ? 255u : (uint8_t)r;
                            q[1] = g > 255u ? 255u : (uint8_t)g;
                            q[2] = b > 255u ? 255u : (uint8_t)b;
                        } else {
                            float sa = (float)a * inv255;
                            float inv_sa = 1.0f / sa;
                            composite_straight_px_u8(q,
                                (float)up[0] * inv255 * inv_sa,
                                (float)up[1] * inv255 * inv_sa,
                                (float)up[2] * inv255 * inv_sa,
                                sa, BP_BM_NORMAL);
                        }
                    }
                }
#endif
                for (; x < w; x++, sp += 4, dp += 4) {
                    uint8_t a = sp[3];
                    if (a == 0u) continue;
                    if (a == 255u) { memcpy(dp, sp, 4u); continue; }
                    if (dp[3] == 255u) {
                        uint32_t inv = 255u - a;
                        uint32_t r = (uint32_t)sp[0] + ((uint32_t)dp[0] * inv + 127u) / 255u;
                        uint32_t g = (uint32_t)sp[1] + ((uint32_t)dp[1] * inv + 127u) / 255u;
                        uint32_t b = (uint32_t)sp[2] + ((uint32_t)dp[2] * inv + 127u) / 255u;
                        dp[0] = r > 255u ? 255u : (uint8_t)r;
                        dp[1] = g > 255u ? 255u : (uint8_t)g;
                        dp[2] = b > 255u ? 255u : (uint8_t)b;
                    } else {
                        float sa = (float)a * inv255;
                        float inv_sa = 1.0f / sa;
                        composite_straight_px_u8(dp,
                                                 bp_clampf((float)sp[0] * inv255 * inv_sa, 0.0f, 1.0f),
                                                 bp_clampf((float)sp[1] * inv255 * inv_sa, 0.0f, 1.0f),
                                                 bp_clampf((float)sp[2] * inv255 * inv_sa, 0.0f, 1.0f),
                                                 sa, BP_BM_NORMAL);
                    }
                }
            }
            return NULL;
        }
    }

    /* Fast path 2: straight u8 -> straight u8 with smask, 8-bit clip, group_alpha < 1, or blend mode */
    if (src_u8 && dst_u8 && !src_premul && !dst_premul) {
        switch (t->bm) {
        case BP_BM_NORMAL:     comp_surf_u8_smask_spec(t->dst->rgba8_direct, t->dst->w, t->src->rgba8_direct, t->src->w, t->smask_lum, t->clip8, t->group_alpha, BP_BM_NORMAL, dx0, dy0, w, t->y0, t->y1); return NULL;
        case BP_BM_MULTIPLY:   comp_surf_u8_smask_spec(t->dst->rgba8_direct, t->dst->w, t->src->rgba8_direct, t->src->w, t->smask_lum, t->clip8, t->group_alpha, BP_BM_MULTIPLY, dx0, dy0, w, t->y0, t->y1); return NULL;
        case BP_BM_SCREEN:     comp_surf_u8_smask_spec(t->dst->rgba8_direct, t->dst->w, t->src->rgba8_direct, t->src->w, t->smask_lum, t->clip8, t->group_alpha, BP_BM_SCREEN, dx0, dy0, w, t->y0, t->y1); return NULL;
        case BP_BM_DIFFERENCE: comp_surf_u8_smask_spec(t->dst->rgba8_direct, t->dst->w, t->src->rgba8_direct, t->src->w, t->smask_lum, t->clip8, t->group_alpha, BP_BM_DIFFERENCE, dx0, dy0, w, t->y0, t->y1); return NULL;
        case BP_BM_HUE:        comp_surf_u8_smask_spec(t->dst->rgba8_direct, t->dst->w, t->src->rgba8_direct, t->src->w, t->smask_lum, t->clip8, t->group_alpha, BP_BM_HUE, dx0, dy0, w, t->y0, t->y1); return NULL;
        case BP_BM_LUMINOSITY: comp_surf_u8_smask_spec(t->dst->rgba8_direct, t->dst->w, t->src->rgba8_direct, t->src->w, t->smask_lum, t->clip8, t->group_alpha, BP_BM_LUMINOSITY, dx0, dy0, w, t->y0, t->y1); return NULL;
        default:               comp_surf_u8_smask_spec(t->dst->rgba8_direct, t->dst->w, t->src->rgba8_direct, t->src->w, t->smask_lum, t->clip8, t->group_alpha, t->bm, dx0, dy0, w, t->y0, t->y1); return NULL;
        }
    }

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
            } else if (t->clip8) {
                sa *= bp_clampf((float)t->clip8[di] * inv255, 0.0f, 1.0f);
            }
            if (sa <= 1e-7f) continue;
            if (!dst_premul) {
                if (t->dst->rgba) {
                    composite_straight_px(&t->dst->rgba[di * 4], sr, sg, sb, sa, t->bm);
                } else {
                    composite_straight_px_u8(&t->dst->rgba8_direct[di * 4], sr, sg, sb, sa, t->bm);
                }
            } else {
                bp_composite_pixel(t->dst, (int)di, sr, sg, sb, sa, t->bm);
            }
        }
    }
    return NULL;
}

typedef struct {
    uint8_t * restrict dbase;
    const uint8_t * restrict sbase;
    int w;
    int y0, y1;
    uint32_t bg_px;
} comp_surf_bg_task;

static void *comp_surf_premul_over_bg_worker(void *arg) {
    const comp_surf_bg_task *t = (const comp_surf_bg_task *)arg;
    const int w = t->w;
    const uint32_t bg_px = t->bg_px;
    const uint32_t bgr = bg_px & 0xFFu;
    const uint32_t bgg = (bg_px >> 8) & 0xFFu;
    const uint32_t bgb = (bg_px >> 16) & 0xFFu;
    for (int y = t->y0; y < t->y1; y++) {
        const uint8_t * restrict sp = t->sbase + (size_t)y * (size_t)w * 4u;
        uint8_t * restrict dp = t->dbase + (size_t)y * (size_t)w * 4u;
        int x = 0;
#if defined(__aarch64__)
        const uint32x4_t v_amask = vdupq_n_u32(0xFF000000u);
        const uint32x4_t v_bg = vdupq_n_u32(bg_px);
        for (; x + 4 <= w; x += 4, sp += 16, dp += 16) {
            uint32x4_t vs = vld1q_u32((const uint32_t *)(const void *)sp);
            uint32x4_t va = vandq_u32(vs, v_amask);
            if (vmaxvq_u32(va) == 0u) {
                vst1q_u32((uint32_t *)(void *)dp, v_bg);
                continue;
            }
            if (vminvq_u32(va) == 0xFF000000u) {
                vst1q_u32((uint32_t *)(void *)dp, vs);
                continue;
            }
            for (int k = 0; k < 4; k++) {
                const uint8_t *up = sp + k * 4;
                uint8_t *q = dp + k * 4;
                uint8_t a = up[3];
                if (a == 0u) { memcpy(q, &bg_px, 4u); continue; }
                if (a == 255u) { memcpy(q, up, 4u); continue; }
                uint32_t inv = 255u - a;
                uint32_t r = (uint32_t)up[0] + (bgr * inv + 127u) / 255u;
                uint32_t g = (uint32_t)up[1] + (bgg * inv + 127u) / 255u;
                uint32_t b = (uint32_t)up[2] + (bgb * inv + 127u) / 255u;
                q[0] = r > 255u ? 255u : (uint8_t)r;
                q[1] = g > 255u ? 255u : (uint8_t)g;
                q[2] = b > 255u ? 255u : (uint8_t)b;
                q[3] = 255u;
            }
        }
#endif
        for (; x < w; x++, sp += 4, dp += 4) {
            uint8_t a = sp[3];
            if (a == 0u) { memcpy(dp, &bg_px, 4u); continue; }
            if (a == 255u) { memcpy(dp, sp, 4u); continue; }
            uint32_t inv = 255u - a;
            uint32_t r = (uint32_t)sp[0] + (bgr * inv + 127u) / 255u;
            uint32_t g = (uint32_t)sp[1] + (bgg * inv + 127u) / 255u;
            uint32_t b = (uint32_t)sp[2] + (bgb * inv + 127u) / 255u;
            dp[0] = r > 255u ? 255u : (uint8_t)r;
            dp[1] = g > 255u ? 255u : (uint8_t)g;
            dp[2] = b > 255u ? 255u : (uint8_t)b;
            dp[3] = 255u;
        }
    }
    return NULL;
}

static void bp_composite_surface_offset_mask(bp_surface *dst, const bp_surface *src, int dx0, int dy0,
                                             const float *smask_lum, const uint8_t *clip8, float group_alpha,
                                             bp_blend_mode bm, int num_threads) {
    if (!dst || !src || (!dst->rgba && !dst->rgba8_direct) || (!src->rgba && !src->rgba8_direct) || group_alpha <= 1e-7f) return;
    if (dst->sbatch) bp_surface_flush_sbatch(dst, num_threads);
    if (src->sbatch) bp_surface_flush_sbatch((bp_surface *)(uintptr_t)src, num_threads);
    if (dst->pending_bg && dst->rgba8_direct && !dst->rgba && !dst->rgba16 && !dst->premul &&
        src->rgba8_direct && !src->rgba && src->premul && !smask_lum && !clip8 &&
        bm == BP_BM_NORMAL && group_alpha >= 1.0f - 1e-6f &&
        dx0 == 0 && dy0 == 0 && src->w == dst->w && src->h == dst->h &&
        (dst->pending_bg_px >> 24) == 255u) {
        uint32_t bg_px = dst->pending_bg_px;
        dst->pending_bg = false;
        int w = dst->w, h = dst->h;
        int nt = num_threads > 1 ? num_threads : 1;
        if (nt > h) nt = h;
        if (h < 64 || (size_t)w * (size_t)h < 16384u) nt = 1;
        if (nt == 1) {
            comp_surf_bg_task t = {dst->rgba8_direct, src->rgba8_direct, w, 0, h, bg_px};
            comp_surf_premul_over_bg_worker(&t);
            return;
        }
        if (nt > 64) nt = 64;
        comp_surf_bg_task tasks[64];
        for (int i = 0; i < nt; i++) {
            int y0 = (int)((int64_t)h * i / nt);
            int y1 = (int)((int64_t)h * (i + 1) / nt);
            tasks[i] = (comp_surf_bg_task){dst->rgba8_direct, src->rgba8_direct, w, y0, y1, bg_px};
        }
        bp_pool_run_range(nt, comp_surf_premul_over_bg_worker, tasks, sizeof(tasks[0]));
        return;
    }
    bp_surface_ensure_bg(dst);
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
        comp_surf_task t = {dst, src, smask_lum, clip8, group_alpha, bm, dx0, dy0, w, 0, h};
        comp_surf_worker(&t);
        return;
    }

    if (nt > 64) nt = 64;
    comp_surf_task tasks[64];
    for (int i = 0; i < nt; i++) {
        int y0 = (int)((int64_t)h * i / nt);
        int y1 = (int)((int64_t)h * (i + 1) / nt);
        tasks[i] = (comp_surf_task){dst, src, smask_lum, clip8, group_alpha, bm, dx0, dy0, w, y0, y1};
    }
    bp_pool_run_range(nt, comp_surf_worker, tasks, sizeof(tasks[0]));
}

void bp_composite_surface_offset(bp_surface *dst, const bp_surface *src, int dx0, int dy0,
                                 const float *smask_lum, float group_alpha,
                                 bp_blend_mode bm, int num_threads) {
    bp_composite_surface_offset_mask(dst, src, dx0, dy0, smask_lum, NULL, group_alpha, bm, num_threads);
}

void bp_composite_surface_clip8(bp_surface *dst, const bp_surface *src, const uint8_t *clip_mask,
                                float group_alpha, bp_blend_mode bm, int num_threads) {
    if (!clip_mask) return;
    bp_composite_surface_offset_mask(dst, src, 0, 0, NULL, clip_mask, group_alpha, bm, num_threads);
}

void bp_composite_surface_offset_clip8(bp_surface *dst, const bp_surface *src, int dx0, int dy0,
                                       const uint8_t *clip_mask, float group_alpha,
                                       bp_blend_mode bm, int num_threads) {
    if (!clip_mask) return;
    bp_composite_surface_offset_mask(dst, src, dx0, dy0, NULL, clip_mask, group_alpha, bm, num_threads);
}

void bp_composite_surface(bp_surface *dst, const bp_surface *src, const float *smask_lum,
                          float group_alpha, bp_blend_mode bm, int num_threads) {
    bp_composite_surface_offset_mask(dst, src, 0, 0, smask_lum, NULL, group_alpha, bm, num_threads);
}

void bp_surface_read_straight(bp_surface *s, float *out) {
    if (!s || !out) return;
    bp_surface_ensure_bg(s); /* a lazy backdrop must be materialized before it is read */
    size_t npx = (size_t)s->w * (size_t)s->h;
    if (npx == 0) return;
    if (s->rgba) {
        if (!s->premul) {
            memcpy(out, s->rgba, npx * 4u * sizeof(float));
        } else {
            for (size_t i = 0; i < npx; i++) {
                float a = s->rgba[i * 4u + 3u];
                float inv = a > 1e-7f ? 1.0f / a : 0.0f;
                out[i * 4u + 0u] = s->rgba[i * 4u + 0u] * inv;
                out[i * 4u + 1u] = s->rgba[i * 4u + 1u] * inv;
                out[i * 4u + 2u] = s->rgba[i * 4u + 2u] * inv;
                out[i * 4u + 3u] = a;
            }
        }
    } else if (s->rgba16) {
        const float inv = 1.0f / 32640.0f;
        for (size_t k = 0; k < npx * 4u; k++) out[k] = (float)s->rgba16[k] * inv;
    } else if (s->rgba8_direct) {
        const float inv255 = 1.0f / 255.0f;
        if (!s->premul) {
            for (size_t k = 0; k < npx * 4u; k++) out[k] = (float)s->rgba8_direct[k] * inv255;
        } else {
            for (size_t i = 0; i < npx; i++) {
                float a = (float)s->rgba8_direct[i * 4u + 3u] * inv255;
                float inv = a > 1e-7f ? 1.0f / a : 0.0f;
                out[i * 4u + 0u] = (float)s->rgba8_direct[i * 4u + 0u] * inv255 * inv;
                out[i * 4u + 1u] = (float)s->rgba8_direct[i * 4u + 1u] * inv255 * inv;
                out[i * 4u + 2u] = (float)s->rgba8_direct[i * 4u + 2u] * inv255 * inv;
                out[i * 4u + 3u] = a;
            }
        }
    } else {
        memset(out, 0, npx * 4u * sizeof(float));
    }
}

void bp_knockout_composite(bp_surface *group, const bp_surface *elem, const bp_surface *backdrop,
                           float ca, bp_blend_mode bm, const float *clip, int num_threads) {
    (void)num_threads;
    if (!group || !group->rgba || !elem || !elem->rgba) return;
    if (ca <= 1e-7f) return;
    size_t npx = (size_t)group->w * (size_t)group->h;
    if ((size_t)elem->w * (size_t)elem->h < npx) return;
    float *g = group->rgba;
    const float *e = elem->rgba;
    const float *b = (backdrop && backdrop->rgba) ? backdrop->rgba : NULL;
    for (size_t i = 0; i < npx; i++) {
        float sa = e[i * 4u + 3u];
        if (sa <= 1e-7f) continue;
        float cov = sa / ca;
        if (cov > 1.0f) cov = 1.0f;
        if (clip) {
            float m = clip[i];
            if (m <= 1e-7f) continue;
            if (m > 1.0f) m = 1.0f;
            cov *= m;
        }
        if (cov <= 1e-7f) continue;
        float es0 = e[i * 4u + 0u], es1 = e[i * 4u + 1u], es2 = e[i * 4u + 2u];
        /* Full-coverage element composited over the group's initial backdrop. */
        float p[4];
        if (b) {
            float ba = b[i * 4u + 3u];
            if (ba > 1e-7f) {
                p[0] = b[i * 4u + 0u]; p[1] = b[i * 4u + 1u]; p[2] = b[i * 4u + 2u]; p[3] = ba;
                composite_straight_px(p, es0, es1, es2, ca, bm);
            } else {
                p[0] = es0; p[1] = es1; p[2] = es2; p[3] = ca;
            }
        } else {
            p[0] = es0; p[1] = es1; p[2] = es2; p[3] = ca;
        }
        float ga = g[i * 4u + 3u];
        float inv = 1.0f - cov;
        float nra = inv * ga + cov * p[3];
        if (nra <= 1e-7f) {
            g[i * 4u + 0u] = 0.0f; g[i * 4u + 1u] = 0.0f; g[i * 4u + 2u] = 0.0f; g[i * 4u + 3u] = 0.0f;
            continue;
        }
        float inv_nra = 1.0f / nra;
        for (int c = 0; c < 3; c++) {
            float gp = g[i * 4u + (size_t)c] * ga;
            float pp = p[c] * p[3];
            float nr = inv * gp + cov * pp;
            float cs = nr * inv_nra;
            if (cs < 0.0f) cs = 0.0f; else if (cs > 1.0f) cs = 1.0f;
            g[i * 4u + (size_t)c] = cs;
        }
        g[i * 4u + 3u] = nra > 1.0f ? 1.0f : nra;
    }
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
    uint8_t *dst_u8 = (!dst_rgba) ? dst->rgba8_direct : NULL;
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
                        if (dst_rgba) {
                            composite_straight_px(&dst_rgba[di * 4], sr, sg, sb, sa, bm);
                        } else {
                            composite_straight_px_u8(&dst_u8[di * 4], sr, sg, sb, sa, bm);
                        }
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
            if (dst_rgba) {
                composite_straight_px(&dst_rgba[di * 4], sr, sg, sb, sa, bm);
            } else {
                composite_straight_px_u8(&dst_u8[di * 4], sr, sg, sb, sa, bm);
            }
        } else {
            bp_composite_pixel(dst, (int)di, sr, sg, sb, sa, bm);
        }
    }
}

/* Supersampled form compositing: each destination pixel averages 16 premultiplied
 * bilinear taps at the 4x4 coverage positions.  This is what turns a form rendered
 * at the coverage-scaled texture size into the same area average as a vector paint. */
static inline void fetch_premul_bilinear(const bp_surface *src, double sx, double sy,
                                         float out[4]) {
    int sw = src->w, sh = src->h;
    if (sx < 0.0 || sx >= (double)sw || sy < 0.0 || sy >= (double)sh) {
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        return;
    }
    double fx = sx - 0.5, fy = sy - 0.5;
    int ix0 = (int)floor(fx), iy0 = (int)floor(fy);
    float tx = (float)(fx - (double)ix0), ty = (float)(fy - (double)iy0);
    float w00 = (1.0f - tx) * (1.0f - ty), w10 = tx * (1.0f - ty);
    float w01 = (1.0f - tx) * ty, w11 = tx * ty;
    if (src->rgba8_direct && !src->rgba) {
        const uint8_t *u = src->rgba8_direct;
        const float inv255 = 1.0f / 255.0f;
        float p00[4], p10[4], p01[4], p11[4];
        int xs[2] = {ix0, ix0 + 1}, ys[2] = {iy0, iy0 + 1};
        float (*pp[4])[4] = {&p00, &p10, &p01, &p11};
        int ks[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
        for (int k = 0; k < 4; k++) {
            int xx = xs[ks[k][0]], yy = ys[ks[k][1]];
            if (xx < 0 || xx >= sw || yy < 0 || yy >= sh) {
                (*pp[k])[0] = (*pp[k])[1] = (*pp[k])[2] = (*pp[k])[3] = 0.0f;
                continue;
            }
            const uint8_t *q = u + ((size_t)yy * (size_t)sw + (size_t)xx) * 4u;
            if (src->premul) {
                (*pp[k])[0] = (float)q[0] * inv255; (*pp[k])[1] = (float)q[1] * inv255;
                (*pp[k])[2] = (float)q[2] * inv255; (*pp[k])[3] = (float)q[3] * inv255;
            } else {
                float a = (float)q[3] * inv255;
                (*pp[k])[0] = (float)q[0] * inv255 * a; (*pp[k])[1] = (float)q[1] * inv255 * a;
                (*pp[k])[2] = (float)q[2] * inv255 * a; (*pp[k])[3] = a;
            }
        }
        for (int c = 0; c < 4; c++)
            out[c] = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
        return;
    }
    float p00[4], p10[4], p01[4], p11[4];
    int xs[2] = {ix0, ix0 + 1}, ys[2] = {iy0, iy0 + 1};
    float (*pp[4])[4] = {&p00, &p10, &p01, &p11};
    int ks[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    for (int k = 0; k < 4; k++) {
        int xx = xs[ks[k][0]], yy = ys[ks[k][1]];
        if (xx < 0 || xx >= sw || yy < 0 || yy >= sh) {
            (*pp[k])[0] = (*pp[k])[1] = (*pp[k])[2] = (*pp[k])[3] = 0.0f;
        } else {
            fetch_premul_tap(src, xx, yy, *pp[k]);
        }
    }
    for (int c = 0; c < 4; c++)
        out[c] = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
}

/* ==================== Supersampled form texture compositing ==================== */

/* inf32 averaged a 4x4 grid of coverage samples per destination pixel, each a
 * bilinear tap on the supersampled form texture, while blending inline.
 * inf33 keeps the same 4x4 grid but splits the work into two parallel passes:
 * first presample the destination window into a page-resolution straight RGBA
 * buffer (alpha = coverage), then blend that buffer into the destination.
 * Sampling and blending are therefore independent row-parallel jobs, each
 * pixel is blended only once, and the presampled buffer can be cached by the
 * caller for repeated draws.  bp_composite_surface_affine_aa() is the fused
 * fallback used when no scratch buffer fits the memory budget. */

#define AA_MODE_PRESAMPLE 0
#define AA_MODE_BLEND     1
#define AA_MODE_FUSED     2

typedef struct aa_band_task {
    const bp_surface *src;
    bp_surface *dst;
    bp_mat m;                 /* destination pixel -> source texel */
    const float *smask_lum;
    float alpha;
    bp_blend_mode bm;
    float *pre;               /* straight RGBA + coverage alpha [y0,y1) x [x0,x1) */
    int x0, x1, y0, y1, bw;
    int wy0;                  /* top row of the presampled window (buffer origin) */
    bool axis;                /* m.b and m.c are zero: rows can hoist sy */
    int mode;
} aa_band_task;

static inline void aa_acc_to_straight(const float acc[4], float out[4]) {
    float pa = acc[3] * (1.0f / 16.0f);
    if (pa <= 1e-7f) {
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        return;
    }
    float inv = (1.0f / 16.0f) / pa;
    out[0] = bp_clampf(acc[0] * inv, 0.0f, 1.0f);
    out[1] = bp_clampf(acc[1] * inv, 0.0f, 1.0f);
    out[2] = bp_clampf(acc[2] * inv, 0.0f, 1.0f);
    out[3] = bp_clampf(pa, 0.0f, 1.0f);
}

#if defined(__ARM_NEON) || defined(__aarch64__)
static inline __attribute__((always_inline)) float32x4_t fpb_cvt4(uint32_t d_i) {
    return vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(d_i))))));
}

/* Returns premultiplied RGBA scaled by 255 (caller multiplies sum by inv255 once). */
static inline __attribute__((always_inline)) float32x4_t
fetch_premul_bilinear_u8_255(const uint8_t * restrict u, int sw, int sh, size_t srow_bytes,
                             bool premul, double sx, double sy) {
    if (sx < 0.0 || sx >= (double)sw || sy < 0.0 || sy >= (double)sh) {
        return vdupq_n_f32(0.0f);
    }
    double fx = sx - 0.5, fy = sy - 0.5;
    int ix0 = (int)(fx + 1.0) - 1;
    int iy0 = (int)(fy + 1.0) - 1;
    float tx = (float)(fx - (double)ix0), ty = (float)(fy - (double)iy0);
    float otx = 1.0f - tx, oty = 1.0f - ty;
    float w00 = otx * oty, w10 = tx * oty, w01 = otx * ty, w11 = tx * ty;
    if ((unsigned)ix0 < (unsigned)(sw - 1) && (unsigned)iy0 < (unsigned)(sh - 1)) {
        const uint8_t *u00 = u + (size_t)iy0 * srow_bytes + (size_t)ix0 * 4u;
        const uint8_t *u10 = u00 + 4u;
        const uint8_t *u01 = u00 + srow_bytes;
        const uint8_t *u11 = u01 + 4u;
        if ((u00[3] | u10[3] | u01[3] | u11[3]) == 0u) return vdupq_n_f32(0.0f);
        uint32_t p00_i, p10_i, p01_i, p11_i;
        memcpy(&p00_i, u00, 4u); memcpy(&p10_i, u10, 4u);
        memcpy(&p01_i, u01, 4u); memcpy(&p11_i, u11, 4u);
        float32x4_t v00 = fpb_cvt4(p00_i);
        float32x4_t v10 = fpb_cvt4(p10_i);
        float32x4_t v01 = fpb_cvt4(p01_i);
        float32x4_t v11 = fpb_cvt4(p11_i);
        if (!premul) {
            const float inv255 = 1.0f / 255.0f;
            float a00 = vgetq_lane_f32(v00, 3) * inv255;
            float a10 = vgetq_lane_f32(v10, 3) * inv255;
            float a01 = vgetq_lane_f32(v01, 3) * inv255;
            float a11 = vgetq_lane_f32(v11, 3) * inv255;
            v00 = vsetq_lane_f32(vgetq_lane_f32(v00, 3), vmulq_n_f32(v00, a00), 3);
            v10 = vsetq_lane_f32(vgetq_lane_f32(v10, 3), vmulq_n_f32(v10, a10), 3);
            v01 = vsetq_lane_f32(vgetq_lane_f32(v01, 3), vmulq_n_f32(v01, a01), 3);
            v11 = vsetq_lane_f32(vgetq_lane_f32(v11, 3), vmulq_n_f32(v11, a11), 3);
        }
        return vfmaq_n_f32(vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(v00, w00), v10, w10), v01, w01), v11, w11);
    }
    /* Border fallback: out-of-bounds taps are zero (transparent). */
    float32x4_t sum = vdupq_n_f32(0.0f);
    const float ws[4] = {w00, w10, w01, w11};
    const int xs[4] = {ix0, ix0 + 1, ix0, ix0 + 1};
    const int ys[4] = {iy0, iy0, iy0 + 1, iy0 + 1};
    const float inv255 = 1.0f / 255.0f;
    for (int k = 0; k < 4; k++) {
        int xx = xs[k], yy = ys[k];
        if ((unsigned)xx >= (unsigned)sw || (unsigned)yy >= (unsigned)sh) continue;
        const uint8_t *q = u + (size_t)yy * srow_bytes + (size_t)xx * 4u;
        if (q[3] == 0u) continue;
        uint32_t pi;
        memcpy(&pi, q, 4u);
        float32x4_t vp = fpb_cvt4(pi);
        if (!premul) {
            float a = vgetq_lane_f32(vp, 3) * inv255;
            vp = vsetq_lane_f32(vgetq_lane_f32(vp, 3), vmulq_n_f32(vp, a), 3);
        }
        sum = vfmaq_n_f32(sum, vp, ws[k]);
    }
    return sum;
}
#endif

/* Reference 4x4 sampler kept for the fused fallback when a row buffer cannot
 * be allocated.  Works for arbitrary affine maps. */
static void comp_affine_aa_row_ref(const bp_surface *src, bp_mat m, int py, int x0, int x1,
                                   float *out) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    if (src->rgba8_direct && !src->rgba) {
        const uint8_t * restrict u = src->rgba8_direct;
        const int sw = src->w, sh = src->h;
        const size_t srow_bytes = (size_t)sw * 4u;
        const bool premul = src->premul;
        const float32x4_t v_inv255 = vdupq_n_f32(1.0f / 255.0f);
        /* Compute active x span [rx0, rx1) where any of the 16 subsamples can hit [0,sw)x[0,sh). */
        int rx0 = x0, rx1 = x1;
        double cy_lo = (double)py + 0.125, cy_hi = (double)py + 0.875;
        double sx_min_c = fmin(m.c * cy_lo, m.c * cy_hi) + m.e;
        double sx_max_c = fmax(m.c * cy_lo, m.c * cy_hi) + m.e;
        double sy_min_d = fmin(m.d * cy_lo, m.d * cy_hi) + m.f;
        double sy_max_d = fmax(m.d * cy_lo, m.d * cy_hi) + m.f;
        if (fabs(m.a) > 1e-12) {
            double xa = (m.a > 0.0) ? ((-sx_max_c) / m.a - 1.0) : (((double)sw - sx_min_c) / m.a - 1.0);
            double xb = (m.a > 0.0) ? (((double)sw - sx_min_c) / m.a + 1.0) : ((-sx_max_c) / m.a + 1.0);
            int r0 = (int)floor(xa), r1 = (int)ceil(xb);
            if (r0 > rx0) rx0 = r0;
            if (r1 < rx1) rx1 = r1;
        }
        if (fabs(m.b) > 1e-12) {
            double ya = (m.b > 0.0) ? ((-sy_max_d) / m.b - 1.0) : (((double)sh - sy_min_d) / m.b - 1.0);
            double yb = (m.b > 0.0) ? (((double)sh - sy_min_d) / m.b + 1.0) : ((-sy_max_d) / m.b + 1.0);
            int r0 = (int)floor(ya), r1 = (int)ceil(yb);
            if (r0 > rx0) rx0 = r0;
            if (r1 < rx1) rx1 = r1;
        }
        if (rx0 >= rx1) {
            memset(out, 0, (size_t)(x1 - x0) * 4u * sizeof(float));
            return;
        }
        if (rx0 > x0) memset(out, 0, (size_t)(rx0 - x0) * 4u * sizeof(float));
        if (rx1 < x1) memset(out + (size_t)(rx1 - x0) * 4u, 0, (size_t)(x1 - rx1) * 4u * sizeof(float));
        double sx_rows[4], sy_rows[4];
        for (int syi = 0; syi < 4; syi++) {
            double cy = (double)py + (syi + 0.5) * 0.25;
            sx_rows[syi] = m.c * cy + m.e;
            sy_rows[syi] = m.d * cy + m.f;
        }
        const double ma0 = m.a * 0.125, ma1 = m.a * 0.375, ma2 = m.a * 0.625, ma3 = m.a * 0.875;
        const double mb0 = m.b * 0.125, mb1 = m.b * 0.375, mb2 = m.b * 0.625, mb3 = m.b * 0.875;
        for (int px = rx0; px < rx1; px++) {
            double x_a = m.a * (double)px;
            double x_b = m.b * (double)px;
            float32x4_t vacc = vdupq_n_f32(0.0f);
            for (int syi = 0; syi < 4; syi++) {
                double bx = x_a + sx_rows[syi];
                double by = x_b + sy_rows[syi];
                vacc = vaddq_f32(vacc, fetch_premul_bilinear_u8_255(u, sw, sh, srow_bytes, premul, bx + ma0, by + mb0));
                vacc = vaddq_f32(vacc, fetch_premul_bilinear_u8_255(u, sw, sh, srow_bytes, premul, bx + ma1, by + mb1));
                vacc = vaddq_f32(vacc, fetch_premul_bilinear_u8_255(u, sw, sh, srow_bytes, premul, bx + ma2, by + mb2));
                vacc = vaddq_f32(vacc, fetch_premul_bilinear_u8_255(u, sw, sh, srow_bytes, premul, bx + ma3, by + mb3));
            }
            float acc[4];
            vst1q_f32(acc, vmulq_f32(vacc, v_inv255));
            aa_acc_to_straight(acc, out + (size_t)(px - x0) * 4u);
        }
        return;
    }
#endif
    for (int px = x0; px < x1; px++) {
        float acc[4] = {0, 0, 0, 0};
        for (int syi = 0; syi < 4; syi++) {
            double cy = (double)py + (syi + 0.5) * 0.25;
            double sx_row = m.c * cy + m.e;
            double sy_row = m.d * cy + m.f;
            for (int sxi = 0; sxi < 4; sxi++) {
                double cx = (double)px + (sxi + 0.5) * 0.25;
                float s[4];
                fetch_premul_bilinear(src, m.a * cx + sx_row, m.b * cx + sy_row, s);
                acc[0] += s[0]; acc[1] += s[1]; acc[2] += s[2]; acc[3] += s[3];
            }
        }
        aa_acc_to_straight(acc, out + (size_t)(px - x0) * 4u);
    }
}

/* Axis-aligned sampler: the four sub-row source y coordinates are computed
 * once per row instead of once per pixel and sub-sample. */
static void aa_sample_row_axis(const bp_surface *src, bp_mat m, int py, int x0, int x1,
                               float *out) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    if (src->rgba8_direct && !src->rgba) {
        const uint8_t * restrict u = src->rgba8_direct;
        const int sw = src->w, sh = src->h;
        const size_t srow_bytes = (size_t)sw * 4u;
        const bool premul = src->premul;
        const float32x4_t v_inv255 = vdupq_n_f32(1.0f / 255.0f);
        double sy_arr[4];
        bool any_y = false;
        for (int syi = 0; syi < 4; syi++) {
            sy_arr[syi] = m.d * ((double)py + (syi + 0.5) * 0.25) + m.f;
            if (sy_arr[syi] >= 0.0 && sy_arr[syi] < (double)sh) any_y = true;
        }
        if (!any_y) {
            memset(out, 0, (size_t)(x1 - x0) * 4u * sizeof(float));
            return;
        }
        double bx[4];
        for (int sxi = 0; sxi < 4; sxi++) bx[sxi] = m.e + m.a * (sxi + 0.5) * 0.25;
        for (int px = x0; px < x1; px++) {
            double xbase = m.a * (double)px;
            float32x4_t vacc = vdupq_n_f32(0.0f);
            for (int syi = 0; syi < 4; syi++) {
                double sy = sy_arr[syi];
                if (sy < 0.0 || sy >= (double)sh) continue;
                vacc = vaddq_f32(vacc, fetch_premul_bilinear_u8_255(u, sw, sh, srow_bytes, premul, xbase + bx[0], sy));
                vacc = vaddq_f32(vacc, fetch_premul_bilinear_u8_255(u, sw, sh, srow_bytes, premul, xbase + bx[1], sy));
                vacc = vaddq_f32(vacc, fetch_premul_bilinear_u8_255(u, sw, sh, srow_bytes, premul, xbase + bx[2], sy));
                vacc = vaddq_f32(vacc, fetch_premul_bilinear_u8_255(u, sw, sh, srow_bytes, premul, xbase + bx[3], sy));
            }
            float acc[4];
            vst1q_f32(acc, vmulq_f32(vacc, v_inv255));
            aa_acc_to_straight(acc, out + (size_t)(px - x0) * 4u);
        }
        return;
    }
#endif
    size_t n = (size_t)(x1 - x0);
    memset(out, 0, n * 4u * sizeof(float));
    double bx[4];
    for (int sxi = 0; sxi < 4; sxi++) bx[sxi] = m.e + m.a * (sxi + 0.5) * 0.25;
    for (int syi = 0; syi < 4; syi++) {
        double cy = (double)py + (syi + 0.5) * 0.25;
        double sy = m.d * cy + m.f;
        for (int px = x0; px < x1; px++) {
            float *a = out + (size_t)(px - x0) * 4u;
            double xbase = m.a * (double)px;
            for (int sxi = 0; sxi < 4; sxi++) {
                float s[4];
                fetch_premul_bilinear(src, xbase + bx[sxi], sy, s);
                a[0] += s[0]; a[1] += s[1]; a[2] += s[2]; a[3] += s[3];
            }
        }
    }
    for (size_t i = 0; i < n; i++) {
        float acc[4];
        memcpy(acc, out + i * 4u, sizeof(acc));
        aa_acc_to_straight(acc, out + i * 4u);
    }
}

static void aa_sample_row(const bp_surface *src, bp_mat m, int py, int x0, int x1,
                          float *out, bool axis) {
    if (axis) aa_sample_row_axis(src, m, py, x0, x1, out);
    else comp_affine_aa_row_ref(src, m, py, x0, x1, out);
}

static inline void aa_blend_row(bp_surface *dst, const float *row, const float *smask_lum,
                                float alpha, bp_blend_mode bm, int py, int x0, int x1) {
    int dw = dst->w;
    float *dst_rgba = dst->rgba;
    uint8_t *dst_u8 = (!dst_rgba) ? dst->rgba8_direct : NULL;
    size_t row_di = (size_t)py * (size_t)dw;
    for (int px = x0; px < x1; px++) {
        const float *s = row + (size_t)(px - x0) * 4u;
        float pa = s[3];
        if (pa <= 1e-7f) continue;
        size_t di = row_di + (size_t)px;
        float sa = bp_clampf(pa, 0.0f, 1.0f) * alpha;
        if (smask_lum) sa *= bp_clampf(smask_lum[di], 0.0f, 1.0f);
        if (sa <= 1e-7f) continue;
        if (!dst->premul) {
            if (dst_rgba) composite_straight_px(&dst_rgba[di * 4], s[0], s[1], s[2], sa, bm);
            else composite_straight_px_u8(&dst_u8[di * 4], s[0], s[1], s[2], sa, bm);
        } else {
            bp_composite_pixel(dst, (int)di, s[0], s[1], s[2], sa, bm);
        }
    }
}

static void *aa_band_worker(void *arg) {
    aa_band_task *t = (aa_band_task *)arg;
    size_t stride = (size_t)t->bw * 4u;
    if (t->mode == AA_MODE_PRESAMPLE) {
        for (int py = t->y0; py < t->y1; py++)
            aa_sample_row(t->src, t->m, py, t->x0, t->x1,
                          t->pre + (size_t)(py - t->wy0) * stride, t->axis);
        return NULL;
    }
    if (t->mode == AA_MODE_BLEND) {
        for (int py = t->y0; py < t->y1; py++)
            aa_blend_row(t->dst, t->pre + (size_t)(py - t->wy0) * stride,
                         t->smask_lum, t->alpha, t->bm, py, t->x0, t->x1);
        return NULL;
    }
    /* Fused fallback: one row scratch per worker. */
    float *row = (float *)malloc(stride * sizeof(float));
    if (!row) {
        float chunk[64 * 4];
        for (int py = t->y0; py < t->y1; py++) {
            for (int cx = t->x0; cx < t->x1; cx += 64) {
                int ce = cx + 64 < t->x1 ? cx + 64 : t->x1;
                aa_sample_row(t->src, t->m, py, cx, ce, chunk, t->axis);
                aa_blend_row(t->dst, chunk, t->smask_lum, t->alpha, t->bm, py, cx, ce);
            }
        }
        return NULL;
    }
    for (int py = t->y0; py < t->y1; py++) {
        aa_sample_row(t->src, t->m, py, t->x0, t->x1, row, t->axis);
        aa_blend_row(t->dst, row, t->smask_lum, t->alpha, t->bm, py, t->x0, t->x1);
    }
    free(row);
    return NULL;
}

static void aa_run_bands(aa_band_task *proto, int bw, int bh, int num_threads) {
    int nt = num_threads > 1 ? num_threads : 1;
    if (nt > bh) nt = bh;
    if (bh < 64 || (size_t)bw * (size_t)bh < 65536) nt = 1;
    if (nt > 64) nt = 64;
    if (nt <= 1) {
        (void)aa_band_worker(proto);
        return;
    }
    aa_band_task tasks[64];
    int y0 = proto->y0, y1 = proto->y1;
    for (int i = 0; i < nt; i++) {
        tasks[i] = *proto;
        tasks[i].y0 = y0 + (int)((int64_t)(y1 - y0) * i / nt);
        tasks[i].y1 = y0 + (int)((int64_t)(y1 - y0) * (i + 1) / nt);
    }
    bp_pool_run_range(nt, aa_band_worker, tasks, sizeof(tasks[0]));
}

static inline bool aa_is_axis_aligned(bp_mat m) {
    return fabs(m.b) < 1e-12 && fabs(m.c) < 1e-12;
}

bool bp_aa_window(const bp_surface *dst, int src_w, int src_h, bp_mat src_to_dst,
                  bp_mat *dst_to_src_out, int win[4]) {
    if (!dst || !win || src_w <= 0 || src_h <= 0 || dst->w <= 0 || dst->h <= 0) return false;
    bp_mat d2s;
    if (!bp_mat_invert(src_to_dst, &d2s)) return false;
    double corners[4][2] = {{0.0, 0.0}, {(double)src_w, 0.0}, {0.0, (double)src_h},
                            {(double)src_w, (double)src_h}};
    double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
    for (int i = 0; i < 4; i++) {
        double dx, dy;
        bp_mat_apply(src_to_dst, corners[i][0], corners[i][1], &dx, &dy);
        if (dx < minx) minx = dx;
        if (dx > maxx) maxx = dx;
        if (dy < miny) miny = dy;
        if (dy > maxy) maxy = dy;
    }
    int x0 = (int)floor(minx) - 1, y0 = (int)floor(miny) - 1;
    int x1 = (int)ceil(maxx) + 1, y1 = (int)ceil(maxy) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > dst->w) x1 = dst->w;
    if (y1 > dst->h) y1 = dst->h;
    if (x0 >= x1 || y0 >= y1) return false;
    win[0] = x0; win[1] = y0; win[2] = x1; win[3] = y1;
    if (dst_to_src_out) *dst_to_src_out = d2s;
    return true;
}

/* Presample the destination window into a page-resolution buffer of straight
 * RGBA with coverage in alpha.  Returns NULL when the window is empty, the
 * buffer would exceed scratch_limit bytes, or allocation fails. */
float *bp_aa_presample_window(bp_surface *dst, const bp_surface *src, bp_mat src_to_dst,
                              const int win[4], size_t scratch_limit, int num_threads) {
    if (!dst || !src || (!dst->rgba && !dst->rgba8_direct) ||
        (!src->rgba && !src->rgba8_direct) || src->w <= 0 || src->h <= 0) return NULL;
    int x0 = win[0], y0 = win[1], x1 = win[2], y1 = win[3];
    if (x0 < 0 || y0 < 0 || x1 > dst->w || y1 > dst->h || x0 >= x1 || y0 >= y1) return NULL;
    bp_mat d2s;
    if (!bp_mat_invert(src_to_dst, &d2s)) return NULL;
    int bw = x1 - x0, bh = y1 - y0;
    size_t bytes = (size_t)bw * (size_t)bh * 4u * sizeof(float);
    if (scratch_limit && bytes > scratch_limit) return NULL;
    if (src->sbatch) bp_surface_flush_sbatch((bp_surface *)(uintptr_t)src, num_threads);
    float *pre = (float *)malloc(bytes);
    if (!pre) return NULL;
    aa_band_task t;
    memset(&t, 0, sizeof(t));
    t.src = src; t.m = d2s; t.pre = pre;
    t.x0 = x0; t.x1 = x1; t.y0 = y0; t.y1 = y1; t.wy0 = y0; t.bw = bw;
    t.axis = aa_is_axis_aligned(d2s);
    t.mode = AA_MODE_PRESAMPLE;
    aa_run_bands(&t, bw, bh, num_threads);
    return pre;
}

void bp_aa_blend_window(bp_surface *dst, const float *pre, const int win[4],
                        const float *smask_lum, float alpha, bp_blend_mode bm, int num_threads) {
    if (!dst || !pre || alpha <= 1e-7f) return;
    int x0 = win[0], y0 = win[1], x1 = win[2], y1 = win[3];
    if (x0 < 0 || y0 < 0 || x1 > dst->w || y1 > dst->h || x0 >= x1 || y0 >= y1) return;
    bp_surface_ensure_bg(dst);
    if (dst->sbatch) bp_surface_flush_sbatch(dst, num_threads);
    int bw = x1 - x0, bh = y1 - y0;
    aa_band_task t;
    memset(&t, 0, sizeof(t));
    t.dst = dst; t.pre = (float *)(uintptr_t)pre; t.smask_lum = smask_lum;
    t.alpha = alpha; t.bm = bm;
    t.x0 = x0; t.x1 = x1; t.y0 = y0; t.y1 = y1; t.wy0 = y0; t.bw = bw;
    t.mode = AA_MODE_BLEND;
    aa_run_bands(&t, bw, bh, num_threads);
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

static inline void comp_affine_u8pm_to_u8_row(uint8_t * restrict dst_u8, int dw,
                                              const uint8_t * restrict src_u8, int sw, int sh,
                                              bp_mat m, const float * restrict smask_lum,
                                              float alpha, bp_blend_mode bm,
                                              int py, int x0, int x1, bool has_smask) {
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

    const size_t row_di = (size_t)py * (size_t)dw;
    const size_t srow_bytes = (size_t)sw * 4u;
    const double dsw = (double)sw, dsh = (double)sh;
    double sx = m.a * ((double)rx0 + 0.5) + sx_row;
    double sy = m.b * ((double)rx0 + 0.5) + sy_row;
    uint8_t * restrict dp = dst_u8 + (row_di + (size_t)rx0) * 4u;
    const float * restrict sm = has_smask ? (smask_lum + row_di + (size_t)rx0) : NULL;

#if defined(__AVX2__)
    const __m128 v_inv255 = _mm_set1_ps(inv255);
    const __m128 v_255    = _mm_set1_ps(255.0f);
    const __m128 v_half   = _mm_set1_ps(0.5f);
    const __m128 v_zero   = _mm_setzero_ps();
    const __m128 v_one    = _mm_set1_ps(1.0f);
    const __m128 v_abs    = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
#elif defined(__ARM_NEON) || defined(__aarch64__)
    const float32x4_t v_inv255 = vdupq_n_f32(inv255);
    const float32x4_t v_255    = vdupq_n_f32(255.0f);
    const float32x4_t v_half   = vdupq_n_f32(0.5f);
    const float32x4_t v_zero   = vdupq_n_f32(0.0f);
    const float32x4_t v_one    = vdupq_n_f32(1.0f);
#endif

    for (int px = rx0; px < rx1; px++, sx += m.a, sy += m.b, dp += 4) {
        if (sx < 0.0 || sx >= dsw || sy < 0.0 || sy >= dsh) continue;
        float sm_v = 1.0f;
        if (has_smask) {
            sm_v = sm[px - rx0];
            if (sm_v <= 1e-7f) continue;
            if (sm_v > 1.0f) sm_v = 1.0f;
        }
        double fx = sx - 0.5;
        double fy = sy - 0.5;
        int ix0 = (int)(fx + 1.0) - 1;
        int iy0 = (int)(fy + 1.0) - 1;
        float tx = (float)(fx - (double)ix0);
        float ty = (float)(fy - (double)iy0);
        float otx = 1.0f - tx, oty = 1.0f - ty;
        float w00 = otx * oty, w10 = tx * oty, w01 = otx * ty, w11 = tx * ty;

        const uint8_t *u00, *u10, *u01, *u11;
        if ((unsigned)ix0 < (unsigned)(sw - 1) && (unsigned)iy0 < (unsigned)(sh - 1)) {
            u00 = src_u8 + (size_t)iy0 * srow_bytes + (size_t)ix0 * 4u;
            u10 = u00 + 4u;
            u01 = u00 + srow_bytes;
            u11 = u01 + 4u;
        } else {
            int cx0 = ix0 < 0 ? 0 : (ix0 >= sw ? sw - 1 : ix0);
            int cx1 = (ix0 + 1) < 0 ? 0 : ((ix0 + 1) >= sw ? sw - 1 : (ix0 + 1));
            int cy0 = iy0 < 0 ? 0 : (iy0 >= sh ? sh - 1 : iy0);
            int cy1 = (iy0 + 1) < 0 ? 0 : ((iy0 + 1) >= sh ? sh - 1 : (iy0 + 1));
            u00 = src_u8 + (size_t)cy0 * srow_bytes + (size_t)cx0 * 4u;
            u10 = src_u8 + (size_t)cy0 * srow_bytes + (size_t)cx1 * 4u;
            u01 = src_u8 + (size_t)cy1 * srow_bytes + (size_t)cx0 * 4u;
            u11 = src_u8 + (size_t)cy1 * srow_bytes + (size_t)cx1 * 4u;
        }

        uint8_t a_or = (uint8_t)(u00[3] | u10[3] | u01[3] | u11[3]);
        if (a_or == 0u) continue;
        uint8_t a_and = (uint8_t)(u00[3] & u10[3] & u01[3] & u11[3]);

#if defined(__AVX2__)
        uint32_t p00_i, p10_i, p01_i, p11_i;
        memcpy(&p00_i, u00, 4u); memcpy(&p10_i, u10, 4u);
        memcpy(&p01_i, u01, 4u); memcpy(&p11_i, u11, 4u);
        __m128 v00 = _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)p00_i)));
        __m128 v10 = _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)p10_i)));
        __m128 v01 = _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)p01_i)));
        __m128 v11 = _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)p11_i)));
        __m128 vp = _mm_add_ps(_mm_add_ps(_mm_mul_ps(v00, _mm_set1_ps(w00)), _mm_mul_ps(v10, _mm_set1_ps(w10))),
                               _mm_add_ps(_mm_mul_ps(v01, _mm_set1_ps(w01)), _mm_mul_ps(v11, _mm_set1_ps(w11))));
        float sa;
        __m128 vs;
        if (a_and == 255u) {
            vs = _mm_mul_ps(vp, v_inv255);
            sa = alpha * sm_v;
        } else {
            float pa255 = _mm_cvtss_f32(_mm_shuffle_ps(vp, vp, 0xFF));
            if (pa255 <= 2.55e-5f) continue;
            vs = _mm_min_ps(_mm_max_ps(_mm_mul_ps(vp, _mm_set1_ps(1.0f / pa255)), v_zero), v_one);
            float pa = pa255 * inv255;
            if (pa > 1.0f) pa = 1.0f;
            sa = pa * alpha * sm_v;
        }
        if (sa <= 1e-7f) continue;
        if (sa > 1.0f) sa = 1.0f;

        if (dp[3] == 255u && (bm == BP_BM_NORMAL || bm == BP_BM_MULTIPLY ||
                              bm == BP_BM_SCREEN || bm == BP_BM_DIFFERENCE)) {
            uint32_t d_i;
            memcpy(&d_i, dp, 4u);
            __m128 vd = _mm_mul_ps(_mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)d_i))), v_inv255);
            __m128 vbl;
            if (bm == BP_BM_NORMAL) {
                vbl = vs;
            } else if (bm == BP_BM_MULTIPLY) {
                vbl = _mm_mul_ps(vd, vs);
            } else if (bm == BP_BM_SCREEN) {
                vbl = _mm_sub_ps(_mm_add_ps(vd, vs), _mm_mul_ps(vd, vs));
            } else {
                vbl = _mm_and_ps(_mm_sub_ps(vd, vs), v_abs);
            }
            __m128 vout = _mm_add_ps(_mm_mul_ps(vd, _mm_set1_ps(1.0f - sa)), _mm_mul_ps(vbl, _mm_set1_ps(sa)));
            __m128 v255 = _mm_add_ps(_mm_mul_ps(_mm_min_ps(_mm_max_ps(vout, v_zero), v_one), v_255), v_half);
            __m128i vi = _mm_cvttps_epi32(v255);
            vi = _mm_packus_epi32(vi, vi);
            vi = _mm_packus_epi16(vi, vi);
            uint32_t out_i = ((uint32_t)_mm_cvtsi128_si32(vi) & 0x00FFFFFFu) | 0xFF000000u;
            memcpy(dp, &out_i, 4u);
            continue;
        }
        float sc[4];
        _mm_storeu_ps(sc, vs);
        if (dp[3] == 255u) {
            float br = (float)dp[0] * inv255, bg = (float)dp[1] * inv255, bb = (float)dp[2] * inv255;
            float bl_r, bl_g, bl_b;
            blend_rgb_inline(bm, br, bg, bb, sc[0], sc[1], sc[2], &bl_r, &bl_g, &bl_b);
            float inv = 1.0f - sa;
            dp[0] = bp_f32_to_u8(br * inv + bl_r * sa);
            dp[1] = bp_f32_to_u8(bg * inv + bl_g * sa);
            dp[2] = bp_f32_to_u8(bb * inv + bl_b * sa);
        } else {
            composite_straight_px_u8(dp, sc[0], sc[1], sc[2], sa, bm);
        }
#elif defined(__ARM_NEON) || defined(__aarch64__)
        uint32_t p00_i, p10_i, p01_i, p11_i;
        memcpy(&p00_i, u00, 4u); memcpy(&p10_i, u10, 4u);
        memcpy(&p01_i, u01, 4u); memcpy(&p11_i, u11, 4u);
        float32x4_t v00 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(p00_i))))));
        float32x4_t v10 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(p10_i))))));
        float32x4_t v01 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(p01_i))))));
        float32x4_t v11 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(p11_i))))));
        float32x4_t vp = vfmaq_n_f32(vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(v00, w00), v10, w10), v01, w01), v11, w11);
        float sa;
        float32x4_t vs;
        if (a_and == 255u) {
            vs = vmulq_f32(vp, v_inv255);
            sa = alpha * sm_v;
        } else {
            float pa255 = vgetq_lane_f32(vp, 3);
            if (pa255 <= 2.55e-5f) continue;
            vs = vminq_f32(vmaxq_f32(vmulq_n_f32(vp, 1.0f / pa255), v_zero), v_one);
            float pa = pa255 * inv255;
            if (pa > 1.0f) pa = 1.0f;
            sa = pa * alpha * sm_v;
        }
        if (sa <= 1e-7f) continue;
        if (sa > 1.0f) sa = 1.0f;

        if (dp[3] == 255u && (bm == BP_BM_NORMAL || bm == BP_BM_MULTIPLY ||
                              bm == BP_BM_SCREEN || bm == BP_BM_DIFFERENCE)) {
            uint32_t d_i;
            memcpy(&d_i, dp, 4u);
            float32x4_t vd = vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(d_i)))))), v_inv255);
            float32x4_t vbl;
            if (bm == BP_BM_NORMAL) {
                vbl = vs;
            } else if (bm == BP_BM_MULTIPLY) {
                vbl = vmulq_f32(vd, vs);
            } else if (bm == BP_BM_SCREEN) {
                vbl = vsubq_f32(vaddq_f32(vd, vs), vmulq_f32(vd, vs));
            } else {
                vbl = vabdq_f32(vd, vs);
            }
            float32x4_t vout = vfmaq_n_f32(vmulq_n_f32(vd, 1.0f - sa), vbl, sa);
            uint32x4_t vi = vcvtq_u32_f32(vfmaq_f32(v_half, vminq_f32(vmaxq_f32(vout, v_zero), v_one), v_255));
            uint16x4_t v16 = vqmovn_u32(vi);
            uint8x8_t v8 = vqmovn_u16(vcombine_u16(v16, v16));
            uint32_t out_i = (vget_lane_u32(vreinterpret_u32_u8(v8), 0) & 0x00FFFFFFu) | 0xFF000000u;
            memcpy(dp, &out_i, 4u);
            continue;
        }
        float sc[4];
        vst1q_f32(sc, vs);
        if (dp[3] == 255u) {
            float br = (float)dp[0] * inv255, bg = (float)dp[1] * inv255, bb = (float)dp[2] * inv255;
            float bl_r, bl_g, bl_b;
            blend_rgb_inline(bm, br, bg, bb, sc[0], sc[1], sc[2], &bl_r, &bl_g, &bl_b);
            float inv = 1.0f - sa;
            dp[0] = bp_f32_to_u8(br * inv + bl_r * sa);
            dp[1] = bp_f32_to_u8(bg * inv + bl_g * sa);
            dp[2] = bp_f32_to_u8(bb * inv + bl_b * sa);
        } else {
            composite_straight_px_u8(dp, sc[0], sc[1], sc[2], sa, bm);
        }
#else
        float pr255 = (float)u00[0] * w00 + (float)u10[0] * w10 + (float)u01[0] * w01 + (float)u11[0] * w11;
        float pg255 = (float)u00[1] * w00 + (float)u10[1] * w10 + (float)u01[1] * w01 + (float)u11[1] * w11;
        float pb255 = (float)u00[2] * w00 + (float)u10[2] * w10 + (float)u01[2] * w01 + (float)u11[2] * w11;
        float sr, sg, sb, sa;
        if (a_and == 255u) {
            sr = pr255 * inv255; sg = pg255 * inv255; sb = pb255 * inv255;
            sa = alpha * sm_v;
        } else {
            float pa255 = (float)u00[3] * w00 + (float)u10[3] * w10 + (float)u01[3] * w01 + (float)u11[3] * w11;
            if (pa255 <= 2.55e-5f) continue;
            float inv_a = 1.0f / pa255;
            sr = bp_clampf(pr255 * inv_a, 0.0f, 1.0f);
            sg = bp_clampf(pg255 * inv_a, 0.0f, 1.0f);
            sb = bp_clampf(pb255 * inv_a, 0.0f, 1.0f);
            float pa = pa255 * inv255;
            if (pa > 1.0f) pa = 1.0f;
            sa = pa * alpha * sm_v;
        }
        if (sa <= 1e-7f) continue;
        if (sa > 1.0f) sa = 1.0f;
        if (dp[3] == 255u) {
            float br = (float)dp[0] * inv255, bg = (float)dp[1] * inv255, bb = (float)dp[2] * inv255;
            float bl_r, bl_g, bl_b;
            blend_rgb_inline(bm, br, bg, bb, sr, sg, sb, &bl_r, &bl_g, &bl_b);
            float inv = 1.0f - sa;
            dp[0] = bp_f32_to_u8(br * inv + bl_r * sa);
            dp[1] = bp_f32_to_u8(bg * inv + bl_g * sa);
            dp[2] = bp_f32_to_u8(bb * inv + bl_b * sa);
        } else {
            composite_straight_px_u8(dp, sr, sg, sb, sa, bm);
        }
#endif
    }
}

static void comp_affine_u8pm_to_u8_loop(uint8_t *dst_u8, int dw,
                                        const uint8_t *src_u8, int sw, int sh,
                                        bp_mat m, const float *smask_lum,
                                        float alpha, bp_blend_mode bm,
                                        int x0, int x1, int y0, int y1, bool has_smask) {
    for (int py = y0; py < y1; py++) {
        comp_affine_u8pm_to_u8_row(dst_u8, dw, src_u8, sw, sh, m, smask_lum,
                                    alpha, bm, py, x0, x1, has_smask);
    }
}

/* ==================== Optimized exact affine u8pm->u8 kernels ==================== */
#if defined(__ARM_NEON) || defined(__aarch64__)

static inline __attribute__((always_inline)) float32x4_t ni_cvt4(uint32_t d_i) {
    return vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(d_i))))));
}

/* 4 float lanes -> 4 u8, identical to 4x bp_f32_to_u8 */
static inline __attribute__((always_inline)) void ni_row(uint8_t * restrict dst_u8, int dw,
                                              const uint8_t * restrict src_u8, int sw, int sh,
                                              bp_mat m, const float * restrict smask_lum,
                                              float alpha, bp_blend_mode bm, bool sepfast, bool has_smask,
                                              int py, int x0, int x1) {
    (void)sepfast;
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

    const size_t row_di = (size_t)py * (size_t)dw;
    const size_t srow_bytes = (size_t)sw * 4u;
    const double dsw = (double)sw, dsh = (double)sh;
    double sx = m.a * ((double)rx0 + 0.5) + sx_row;
    double sy = m.b * ((double)rx0 + 0.5) + sy_row;
    uint8_t * restrict dp = dst_u8 + (row_di + (size_t)rx0) * 4u;
    const float * restrict sm = has_smask ? (smask_lum + row_di + (size_t)rx0) : NULL;

    const float32x4_t v_inv255 = vdupq_n_f32(inv255);
    const float32x4_t v_255    = vdupq_n_f32(255.0f);
    const float32x4_t v_half   = vdupq_n_f32(0.5f);
    const float32x4_t v_zero   = vdupq_n_f32(0.0f);
    const float32x4_t v_one    = vdupq_n_f32(1.0f);

    for (int px = rx0; px < rx1; px++, sx += m.a, sy += m.b, dp += 4) {
        if (sx < 0.0 || sx >= dsw || sy < 0.0 || sy >= dsh) continue;
        float sm_v = 1.0f;
        if (has_smask) {
            sm_v = sm[px - rx0];
            if (sm_v <= 1e-7f) continue;
            if (sm_v > 1.0f) sm_v = 1.0f;
        }
        double fx = sx - 0.5;
        double fy = sy - 0.5;
        int ix0 = (int)(fx + 1.0) - 1;
        int iy0 = (int)(fy + 1.0) - 1;

        uint32_t p00_i, p10_i, p01_i, p11_i;
        bool all_opaque;
        if ((unsigned)ix0 < (unsigned)(sw - 1) && (unsigned)iy0 < (unsigned)(sh - 1)) {
            const uint8_t *u00 = src_u8 + (size_t)iy0 * srow_bytes + (size_t)ix0 * 4u;
            uint64_t r0, r1;
            memcpy(&r0, u00, 8u);
            memcpy(&r1, u00 + srow_bytes, 8u);
            if (((r0 | r1) & 0xFF000000FF000000ULL) == 0ULL) continue;
            all_opaque = (((r0 & r1) & 0xFF000000FF000000ULL) == 0xFF000000FF000000ULL);
            p00_i = (uint32_t)r0;
            p10_i = (uint32_t)(r0 >> 32);
            p01_i = (uint32_t)r1;
            p11_i = (uint32_t)(r1 >> 32);
        } else {
            int cx0 = ix0 < 0 ? 0 : (ix0 >= sw ? sw - 1 : ix0);
            int cx1 = (ix0 + 1) < 0 ? 0 : ((ix0 + 1) >= sw ? sw - 1 : (ix0 + 1));
            int cy0 = iy0 < 0 ? 0 : (iy0 >= sh ? sh - 1 : iy0);
            int cy1 = (iy0 + 1) < 0 ? 0 : ((iy0 + 1) >= sh ? sh - 1 : (iy0 + 1));
            const uint8_t *u00 = src_u8 + (size_t)cy0 * srow_bytes + (size_t)cx0 * 4u;
            const uint8_t *u10 = src_u8 + (size_t)cy0 * srow_bytes + (size_t)cx1 * 4u;
            const uint8_t *u01 = src_u8 + (size_t)cy1 * srow_bytes + (size_t)cx0 * 4u;
            const uint8_t *u11 = src_u8 + (size_t)cy1 * srow_bytes + (size_t)cx1 * 4u;
            if ((uint8_t)(u00[3] | u10[3] | u01[3] | u11[3]) == 0u) continue;
            all_opaque = ((uint8_t)(u00[3] & u10[3] & u01[3] & u11[3]) == 255u);
            memcpy(&p00_i, u00, 4u); memcpy(&p10_i, u10, 4u);
            memcpy(&p01_i, u01, 4u); memcpy(&p11_i, u11, 4u);
        }

        float tx = (float)(fx - (double)ix0);
        float ty = (float)(fy - (double)iy0);
        float otx = 1.0f - tx, oty = 1.0f - ty;
        float w00 = otx * oty, w10 = tx * oty, w01 = otx * ty, w11 = tx * ty;

        float32x4_t v00 = ni_cvt4(p00_i);
        float32x4_t v10 = ni_cvt4(p10_i);
        float32x4_t v01 = ni_cvt4(p01_i);
        float32x4_t v11 = ni_cvt4(p11_i);
        float32x4_t vp = vfmaq_n_f32(vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(v00, w00), v10, w10), v01, w01), v11, w11);
        float sa;
        float32x4_t vs;
        if (all_opaque) {
            vs = vmulq_f32(vp, v_inv255);
            sa = alpha * sm_v;
        } else {
            float pa255 = vgetq_lane_f32(vp, 3);
            if (pa255 <= 2.55e-5f) continue;
            vs = vminq_f32(vmaxq_f32(vmulq_n_f32(vp, 1.0f / pa255), v_zero), v_one);
            float pa = pa255 * inv255;
            if (pa > 1.0f) pa = 1.0f;
            sa = pa * alpha * sm_v;
        }
        if (sa <= 1e-7f) continue;
        if (sa > 1.0f) sa = 1.0f;

        if (dp[3] == 255u) {
            /* identical instruction sequence to the reference NEON fast path */
            uint32_t d_i;
            memcpy(&d_i, dp, 4u);
            float32x4_t vd = vmulq_f32(ni_cvt4(d_i), v_inv255);
            float32x4_t vbl;
            if (bm == BP_BM_NORMAL) {
                vbl = vs;
            } else if (bm == BP_BM_MULTIPLY) {
                vbl = vmulq_f32(vd, vs);
            } else if (bm == BP_BM_SCREEN) {
                vbl = vsubq_f32(vaddq_f32(vd, vs), vmulq_f32(vd, vs));
            } else if (bm == BP_BM_DIFFERENCE) {
                vbl = vabdq_f32(vd, vs);
            } else {
                /* BP_BM_LUMINOSITY: set_lum(dst, lum(src)) */
                float dc[4], sc2[4];
                vst1q_f32(dc, vd);
                vst1q_f32(sc2, vs);
                float ls = 0.3f * sc2[0] + 0.59f * sc2[1] + 0.11f * sc2[2];
                float ld = 0.3f * dc[0] + 0.59f * dc[1] + 0.11f * dc[2];
                float dl = ls - ld;
                float r = dc[0] + dl, g = dc[1] + dl, b = dc[2] + dl;
                float mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
                float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
                if (mn < 0.0f) {
                    float d = ls - mn;
                    if (d > 1e-7f) {
                        float k = ls / d;
                        r = ls + (r - ls) * k;
                        g = ls + (g - ls) * k;
                        b = ls + (b - ls) * k;
                    } else { r = g = b = ls; }
                }
                if (mx > 1.0f) {
                    float d = mx - ls;
                    if (d > 1e-7f) {
                        float k = (1.0f - ls) / d;
                        r = ls + (r - ls) * k;
                        g = ls + (g - ls) * k;
                        b = ls + (b - ls) * k;
                    } else { r = g = b = ls; }
                }
                float bl4[4] = {r, g, b, 1.0f};
                vbl = vld1q_f32(bl4);
            }
            float32x4_t vout = vfmaq_n_f32(vmulq_n_f32(vd, 1.0f - sa), vbl, sa);
            uint32x4_t vi = vcvtq_u32_f32(vfmaq_f32(v_half, vminq_f32(vmaxq_f32(vout, v_zero), v_one), v_255));
            uint16x4_t v16 = vqmovn_u32(vi);
            uint8x8_t v8 = vqmovn_u16(vcombine_u16(v16, v16));
            uint32_t out_i = (vget_lane_u32(vreinterpret_u32_u8(v8), 0) & 0x00FFFFFFu) | 0xFF000000u;
            memcpy(dp, &out_i, 4u);
            continue;
        }
        float sc[4];
        vst1q_f32(sc, vs);
        composite_straight_px_u8(dp, sc[0], sc[1], sc[2], sa, bm);
    }
}

#define NI_DEF_LOOP(NAME, BMVAL, SEPVAL, SMVAL) \
static void ni_loop_##NAME(uint8_t * restrict dst_u8, int dw, const uint8_t * restrict src_u8, int sw, int sh, \
                           bp_mat m, const float * restrict smask_lum, float alpha, bp_blend_mode bm, \
                           int x0, int x1, int y0, int y1, bool has_smask) { \
    (void)bm; (void)has_smask; \
    for (int py = y0; py < y1; py++) \
        ni_row(dst_u8, dw, src_u8, sw, sh, m, smask_lum, alpha, (SEPVAL ? BMVAL : bm), SEPVAL, SMVAL, py, x0, x1); \
}
NI_DEF_LOOP(norm0, BP_BM_NORMAL, true, false)
NI_DEF_LOOP(norm1, BP_BM_NORMAL, true, true)
NI_DEF_LOOP(mul0, BP_BM_MULTIPLY, true, false)
NI_DEF_LOOP(mul1, BP_BM_MULTIPLY, true, true)
NI_DEF_LOOP(scr0, BP_BM_SCREEN, true, false)
NI_DEF_LOOP(scr1, BP_BM_SCREEN, true, true)
NI_DEF_LOOP(dif0, BP_BM_DIFFERENCE, true, false)
NI_DEF_LOOP(dif1, BP_BM_DIFFERENCE, true, true)
NI_DEF_LOOP(lum0, BP_BM_LUMINOSITY, true, false)
NI_DEF_LOOP(lum1, BP_BM_LUMINOSITY, true, true)

#else
#define NI_DEF_LOOP(NAME, BMVAL, SEPVAL, SMVAL) \
static void ni_loop_##NAME(uint8_t * restrict dst_u8, int dw, const uint8_t * restrict src_u8, int sw, int sh, \
                           bp_mat m, const float * restrict smask_lum, float alpha, bp_blend_mode bm, \
                           int x0, int x1, int y0, int y1, bool has_smask) { \
    (void)has_smask; \
    comp_affine_u8pm_to_u8_loop(dst_u8, dw, src_u8, sw, sh, m, smask_lum, alpha, (SEPVAL ? BMVAL : bm), x0, x1, y0, y1, SMVAL); \
}
NI_DEF_LOOP(norm0, BP_BM_NORMAL, true, false)
NI_DEF_LOOP(norm1, BP_BM_NORMAL, true, true)
NI_DEF_LOOP(mul0, BP_BM_MULTIPLY, true, false)
NI_DEF_LOOP(mul1, BP_BM_MULTIPLY, true, true)
NI_DEF_LOOP(scr0, BP_BM_SCREEN, true, false)
NI_DEF_LOOP(scr1, BP_BM_SCREEN, true, true)
NI_DEF_LOOP(dif0, BP_BM_DIFFERENCE, true, false)
NI_DEF_LOOP(dif1, BP_BM_DIFFERENCE, true, true)
NI_DEF_LOOP(lum0, BP_BM_LUMINOSITY, true, false)
NI_DEF_LOOP(lum1, BP_BM_LUMINOSITY, true, true)
#endif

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

    /* Dedicated fast SIMD path for premul u8 -> straight u8 (both with and without smask) */
    if (!src->rgba && src->rgba8_direct && src_premul &&
        !dst->rgba && dst->rgba8_direct && !dst_premul &&
        src->w <= 8192 && src->h <= 8192 && (t->x1 - t->x0) <= 4096) {
        if (!has_smask) {
            switch (bm) {
            case BP_BM_NORMAL:     ni_loop_norm0(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, NULL, alpha, BP_BM_NORMAL, t->x0, t->x1, t->y0, t->y1, false); return NULL;
            case BP_BM_MULTIPLY:   ni_loop_mul0(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, NULL, alpha, BP_BM_MULTIPLY, t->x0, t->x1, t->y0, t->y1, false); return NULL;
            case BP_BM_SCREEN:     ni_loop_scr0(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, NULL, alpha, BP_BM_SCREEN, t->x0, t->x1, t->y0, t->y1, false); return NULL;
            case BP_BM_DIFFERENCE: ni_loop_dif0(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, NULL, alpha, BP_BM_DIFFERENCE, t->x0, t->x1, t->y0, t->y1, false); return NULL;
            case BP_BM_LUMINOSITY: ni_loop_lum0(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, NULL, alpha, BP_BM_LUMINOSITY, t->x0, t->x1, t->y0, t->y1, false); return NULL;
            default:               comp_affine_u8pm_to_u8_loop(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, NULL, alpha, bm, t->x0, t->x1, t->y0, t->y1, false); return NULL;
            }
        } else {
            switch (bm) {
            case BP_BM_NORMAL:     ni_loop_norm1(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, smask, alpha, BP_BM_NORMAL, t->x0, t->x1, t->y0, t->y1, true); return NULL;
            case BP_BM_MULTIPLY:   ni_loop_mul1(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, smask, alpha, BP_BM_MULTIPLY, t->x0, t->x1, t->y0, t->y1, true); return NULL;
            case BP_BM_SCREEN:     ni_loop_scr1(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, smask, alpha, BP_BM_SCREEN, t->x0, t->x1, t->y0, t->y1, true); return NULL;
            case BP_BM_DIFFERENCE: ni_loop_dif1(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, smask, alpha, BP_BM_DIFFERENCE, t->x0, t->x1, t->y0, t->y1, true); return NULL;
            case BP_BM_LUMINOSITY: ni_loop_lum1(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, smask, alpha, BP_BM_LUMINOSITY, t->x0, t->x1, t->y0, t->y1, true); return NULL;
            default:               comp_affine_u8pm_to_u8_loop(dst->rgba8_direct, dst->w, src->rgba8_direct, src->w, src->h, m, smask, alpha, bm, t->x0, t->x1, t->y0, t->y1, true); return NULL;
            }
        }
    }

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

/* Fused 4x4 supersampling + blend with no page-sized scratch buffer. */
void bp_composite_surface_affine_aa(bp_surface *dst, const bp_surface *src,
                                    bp_mat src_to_dst, const float *smask_lum,
                                    float alpha, bp_blend_mode bm, int num_threads) {
    if (!dst || !src || (!dst->rgba && !dst->rgba8_direct) || (!src->rgba && !src->rgba8_direct) ||
        src->w <= 0 || src->h <= 0 || dst->w <= 0 || dst->h <= 0 || alpha <= 1e-7f) {
        return;
    }
    bp_surface_ensure_bg(dst);
    if (dst->sbatch) bp_surface_flush_sbatch(dst, num_threads);
    if (src->sbatch) bp_surface_flush_sbatch((bp_surface *)(uintptr_t)src, num_threads);
    bp_mat d2s;
    int win[4];
    if (!bp_aa_window(dst, src->w, src->h, src_to_dst, &d2s, win)) return;
    int bw = win[2] - win[0], bh = win[3] - win[1];
    aa_band_task t;
    memset(&t, 0, sizeof(t));
    t.src = src; t.dst = dst; t.m = d2s; t.smask_lum = smask_lum;
    t.alpha = alpha; t.bm = bm;
    t.x0 = win[0]; t.x1 = win[2]; t.y0 = win[1]; t.y1 = win[3]; t.wy0 = win[1]; t.bw = bw;
    t.axis = aa_is_axis_aligned(d2s);
    t.mode = AA_MODE_FUSED;
    aa_run_bands(&t, bw, bh, num_threads);
}

void bp_composite_surface_affine(bp_surface *dst, const bp_surface *src,
                                 bp_mat src_to_dst, const float *smask_lum,
                                 float alpha, bp_blend_mode bm, int num_threads) {
    if (!dst || !src || (!dst->rgba && !dst->rgba8_direct) || (!src->rgba && !src->rgba8_direct) ||
        src->w <= 0 || src->h <= 0 || dst->w <= 0 || dst->h <= 0 || alpha <= 1e-7f) {
        return;
    }
    bp_surface_ensure_bg(dst);
    if (dst->sbatch) bp_surface_flush_sbatch(dst, num_threads);
    if (src->sbatch) bp_surface_flush_sbatch((bp_surface *)(uintptr_t)src, num_threads);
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
    comp_affine_task tasks[64];
    for (int i = 0; i < nt; i++) {
        int ty0 = y0 + (int)((int64_t)bh * i / nt);
        int ty1 = y0 + (int)((int64_t)bh * (i + 1) / nt);
        tasks[i] = (comp_affine_task){dst, src, dst_to_src, smask_lum, alpha, bm, x0, x1, ty0, ty1};
    }
    bp_pool_run_range(nt, comp_affine_worker, tasks, sizeof(tasks[0]));
}

/* ============================================================================
 * 3. Analytical AA Fill Rasterizer & Clip
 * ============================================================================ */

/* Fast Path 2: Dense thin multi-subpath polygon fill (e.g. needle meshes) */
typedef struct thin_tri {
    union {
        struct { float mx, my, ax, ay, inv_ax, inv_ay, s0, s1; } c; /* centreline */
        struct { float u0, u1, u2, v0, v1, ma, mb, mc; } q; /* cross-section */
    } g;
    float twice_area;
    float sign; /* centreline: +-1; cross-section: +-1 (scan y) or +-2 (scan x) */
    float inradius; /* 2*area/perimeter, px */
} thin_tri;

/* The path gate accepts an average thickness (2*area/perimeter) below 0.75 px.
 * A single triangle from a mixed path must meet the same bound: otherwise its
 * slice cannot be placed in one column/row and the standard rasterizer is
 * needed for the whole path. */
#define THIN_MAX_INRADIUS 0.75f
/* Below this half-width a centerline slice misplaces less than one 8-bit
 * level even when it straddles a pixel edge; wider needles use the full
 * cross-section scan below. */
#define THIN_SPREAD_MIN 0.004f

typedef struct thin_extract_task {
    const bp_path *path;
    bp_mat ctm;
    thin_tri *tris;
    uint32_t *ypack;
    int w, h;
    int s0, s1;
} thin_extract_task;

typedef struct thin_fill_shared {
    const thin_tri *tris;
    const uint32_t *ypack;
    int num_tris;
    float *area_buf;   /* centreline hairlines: probabilistic coverage */
    float *exact_buf;  /* resolved cross-section slices: exact area, or NULL */
    bp_surface *surf;
    const uint8_t *clip_mask;
    float r, g, b, a;
    bp_blend_mode bm;
    int num_bands;
    int next_band;
    int do_composite;
} thin_fill_shared;

static inline uint32_t thin_pack_ybounds(const thin_tri *t, int h) {
    if (t->twice_area <= 0.0f) return 0x0000FFFFu;
    if (h > 65534) return ((uint32_t)65534u << 16);
    float ylo, yhi;
    if (t->inradius > THIN_SPREAD_MIN) {
        if (fabsf(t->sign) < 1.5f) {
            ylo = t->g.q.u0;
            yhi = t->g.q.u2;
        } else {
            float v2 = t->g.q.v0 + t->g.q.ma * (t->g.q.u2 - t->g.q.u0);
            ylo = fminf(t->g.q.v0, fminf(t->g.q.v1, v2));
            yhi = fmaxf(t->g.q.v0, fmaxf(t->g.q.v1, v2));
        }
    } else {
        float ya = t->g.c.my + t->g.c.s0 * t->g.c.ay;
        float yb = t->g.c.my + t->g.c.s1 * t->g.c.ay;
        ylo = ya < yb ? ya : yb;
        yhi = ya > yb ? ya : yb;
    }
    int ilo = (int)floorf(ylo);
    int ihi = (int)floorf(yhi);
    if (ilo < 0) ilo = 0;
    if (ihi >= h) ihi = h - 1;
    if (ilo > ihi) return 0x0000FFFFu;
    return (uint32_t)(uint16_t)ilo | ((uint32_t)(uint16_t)ihi << 16);
}

/* orient: 0 for independent thin shapes (use area magnitude), or the
 * subpath winding sign for a fan triangle whose area must add signed. */
static inline void build_thin_tri(bp_pt p0, bp_pt p1, bp_pt p2, int w, int h,
                                  float orient, thin_tri *out) {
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

    double cross = (b1.x - b0.x) * (tip.y - b0.y) - (b1.y - b0.y) * (tip.x - b0.x);
    double twice_area = fabs(cross);
    out->sign = 1.0f;
    out->inradius = 0.0f;
    if (twice_area <= 1e-12) {
        out->twice_area = 0.0f;
        return;
    }
    out->inradius = (float)(twice_area / (sqrt(d01) + sqrt(d12) + sqrt(d20)));
    if (orient != 0.0f) out->sign = (cross < 0.0) ? -orient : orient;

    if (out->inradius > THIN_SPREAD_MIN) {
        double xmin = fmin(p0.x, fmin(p1.x, p2.x));
        double xmax = fmax(p0.x, fmax(p1.x, p2.x));
        double ymin = fmin(p0.y, fmin(p1.y, p2.y));
        double ymax = fmax(p0.y, fmax(p1.y, p2.y));
        if (xmax <= 0.0 || xmin >= (double)w || ymax <= 0.0 || ymin >= (double)h) {
            out->twice_area = 0.0f;
            return;
        }
        int xmaj = (xmax - xmin) > (ymax - ymin);
        double U[3], V[3];
        bp_pt pp[3] = {p0, p1, p2};
        for (int i = 0; i < 3; i++) {
            U[i] = xmaj ? pp[i].x : pp[i].y;
            V[i] = xmaj ? pp[i].y : pp[i].x;
        }
        if (U[0] > U[1]) { double t = U[0]; U[0] = U[1]; U[1] = t; t = V[0]; V[0] = V[1]; V[1] = t; }
        if (U[1] > U[2]) { double t = U[1]; U[1] = U[2]; U[2] = t; t = V[1]; V[1] = V[2]; V[2] = t; }
        if (U[0] > U[1]) { double t = U[0]; U[0] = U[1]; U[1] = t; t = V[0]; V[0] = V[1]; V[1] = t; }
        double du = U[2] - U[0];
        if (du <= 1e-12) { out->twice_area = 0.0f; return; }
        out->g.q.u0 = (float)U[0];
        out->g.q.u1 = (float)U[1];
        out->g.q.u2 = (float)U[2];
        out->g.q.v0 = (float)V[0];
        out->g.q.v1 = (float)V[1];
        out->g.q.ma = (float)((V[2] - V[0]) / du);
        out->g.q.mb = (U[1] > U[0]) ? (float)((V[1] - V[0]) / (U[1] - U[0])) : out->g.q.ma;
        out->g.q.mc = (U[2] > U[1]) ? (float)((V[2] - V[1]) / (U[2] - U[1])) : out->g.q.ma;
        out->sign *= xmaj ? 2.0f : 1.0f;
        out->twice_area = (float)twice_area;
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

    out->g.c.mx = mx;
    out->g.c.my = my;
    out->g.c.ax = ax;
    out->g.c.ay = ay;
    out->g.c.inv_ax = inv_ax;
    out->g.c.inv_ay = inv_ay;
    out->g.c.s0 = s0;
    out->g.c.s1 = s1;
    out->twice_area = (float)twice_area;
}

static void *thin_extract_worker(void *arg) {
    thin_extract_task *t = (thin_extract_task *)arg;
    const bp_path *path = t->path;
    bp_mat m = t->ctm;
    thin_tri *tris = t->tris;
    uint32_t *ypack = t->ypack;
    int w = t->w, h = t->h;
    for (int si = t->s0; si < t->s1; si++) {
        const bp_subpath *sub = &path->subs[si];
        bp_pt sp0 = path->pts[sub->start + 0];
        bp_pt sp1 = path->pts[sub->start + 1];
        bp_pt sp2 = path->pts[sub->start + 2];
        bp_pt p0 = {m.a * sp0.x + m.c * sp0.y + m.e, m.b * sp0.x + m.d * sp0.y + m.f};
        bp_pt p1 = {m.a * sp1.x + m.c * sp1.y + m.e, m.b * sp1.x + m.d * sp1.y + m.f};
        bp_pt p2 = {m.a * sp2.x + m.c * sp2.y + m.e, m.b * sp2.x + m.d * sp2.y + m.f};
        int oi = si - t->s0;
        build_thin_tri(p0, p1, p2, w, h, 0.0f, &tris[oi]);
        ypack[oi] = thin_pack_ybounds(&tris[oi], h);
    }
    return NULL;
}

/* Integral over u in [0,du] of max(f0 + (f1-f0)*u/du, 0). */
static inline float thin_posint(float f0, float f1, float du) {
    if (f0 <= 0.0f) {
        if (f1 <= 0.0f) return 0.0f;
        return 0.5f * f1 * f1 * du / (f1 - f0);
    }
    if (f1 <= 0.0f) return 0.5f * f0 * f0 * du / (f0 - f1);
    return 0.5f * (f0 + f1) * du;
}

/* Cumulative area of the row/column trapezoid with left and right edges
 * l(u), r(u) that lies at perpendicular coordinate <= X.  For linear edges
 * the overlap is (X-l)+ - (X-r)+, and thin_posint integrates each term. */
static inline float thin_cum_area(float X, float l0, float l1,
                                  float r0, float r1, float du) {
    return thin_posint(X - l0, X - l1, du) - thin_posint(X - r0, X - r1, du);
}

/* Add a horizontal (or vertical, when scanning x) slab of a thin triangle.
 * The slab covers scan interval [pu0,pu1]; its two boundaries have
 * perpendicular coordinates vA0..vB1.  Its exact trapezoid area is
 * integrated across pixel columns, so a sub-pixel width straddling a pixel
 * edge is split in the right proportion instead of all going to the column
 * holding the centreline. */
static inline void thin_add_slab(float * restrict dst, int sv,
                                 int vlo_pix, int vhi_pix, float du,
                                 float vA0, float vA1, float vB0, float vB1, float sgn) {
    float lo0 = fminf(vA0, vB0), hi0 = fmaxf(vA0, vB0);
    float lo1 = fminf(vA1, vB1), hi1 = fmaxf(vA1, vB1);
    float area = 0.5f * ((hi0 - lo0) + (hi1 - lo1)) * du;
    if (area <= 1e-12f) return;
    float smin = fminf(lo0, lo1), smax = fmaxf(hi0, hi1);
    if (smax <= smin) return;
    if (smin >= (float)vlo_pix && smax <= (float)vhi_pix) {
        int iv0 = (int)smin;
        int iv1 = (int)smax;
        if ((float)iv1 == smax) iv1--;
        if (iv0 == iv1) {
            dst[(ptrdiff_t)iv0 * sv] += area * sgn;
            return;
        }
    }
    float a = smin > (float)vlo_pix ? smin : (float)vlo_pix;
    float b = smax < (float)vhi_pix ? smax : (float)vhi_pix;
    if (b <= a) return;
    int iv0 = (int)a;
    int iv1 = (int)b;
    if ((float)iv1 == b) iv1--;
    if (iv0 < vlo_pix) iv0 = vlo_pix;
    if (iv1 >= vhi_pix) iv1 = vhi_pix - 1;
    float prev = thin_cum_area(a, lo0, lo1, hi0, hi1, du);
    for (int iv = iv0; iv <= iv1; iv++) {
        float x = (float)(iv + 1);
        if (x > b) x = b;
        float f = thin_cum_area(x, lo0, lo1, hi0, hi1, du);
        dst[(ptrdiff_t)iv * sv] += (f - prev) * sgn;
        prev = f;
    }
}

/* Walk the rows/columns of one linear boundary segment [a,b] with boundary
 * slopes ma (the full-length edge) and ms (the active short edge). */
static inline void thin_scan_segment(float * restrict abuf, int su, int sv,
                                     int vlo_pix, int vhi_pix, float a, float b,
                                     float vA_a, float vB_a, float ma, float ms,
                                     float sgn) {
    if (b <= a) return;
    int iu0 = (int)a;
    int iu1 = (int)b;
    if ((float)iu1 == b) iu1--;
    if (iu1 < iu0) return;
    float curU = a, curA = vA_a;
    /* Advance the small edge separation rather than two large absolute
     * coordinates: the latter loses sub-pixel width by accumulated rounding
     * over long needles. */
    float curW = vB_a - vA_a, dw = ms - ma;
    for (int iu = iu0; iu <= iu1; iu++) {
        float next = (float)(iu + 1);
        float ub = next < b ? next : b;
        float du = ub - curU;
        float vA1 = curA + ma * du;
        float w1 = curW + dw * du;
        float vB1 = vA1 + w1;
        float *dst = abuf + (ptrdiff_t)iu * su;
        thin_add_slab(dst, sv, vlo_pix, vhi_pix, du, curA, vA1, curA + curW, vB1, sgn);
        curU = ub;
        curA = vA1;
        curW = w1;
    }
}

static inline void thin_raster_tri_accurate(const thin_tri * restrict tri, float * restrict abuf,
                                   int w, int y0, int y1) {
    if (tri->twice_area <= 0.0f) return;
    bool xmaj = fabsf(tri->sign) >= 1.5f;
    float sgn = (tri->sign > 0.0f) ? 1.0f : -1.0f;
    float U0 = tri->g.q.u0, U1 = tri->g.q.u1, U2 = tri->g.q.u2;
    float V0 = tri->g.q.v0, V1 = tri->g.q.v1;
    float ma = tri->g.q.ma, mb = tri->g.q.mb, mc = tri->g.q.mc;
    float u_lo, u_hi;
    int vlo_pix, vhi_pix, su, sv;
    if (!xmaj) {
        u_lo = fmaxf(U0, (float)y0);
        u_hi = fminf(U2, (float)y1);
        vlo_pix = 0; vhi_pix = w;
        su = w; sv = 1;
    } else {
        u_lo = fmaxf(U0, 0.0f);
        u_hi = fminf(U2, (float)w);
        /* Clip the x scan range to the part of this thin triangle that can
         * meet the current row band.  Otherwise every horizontal-ish needle
         * would rescan its whole length once per band. */
        float v2 = V0 + ma * (U2 - U0);
        float uu[3] = {U0, U1, U2};
        float vv[3] = {V0, V1, v2};
        float blo = 1e30f, bhi = -1e30f;
        for (int i = 0; i < 3; i++)
            if (vv[i] >= (float)y0 && vv[i] <= (float)y1) {
                if (uu[i] < blo) blo = uu[i];
                if (uu[i] > bhi) bhi = uu[i];
            }
        for (int i = 0; i < 3; i++) {
            int j = (i == 1) ? 2 : (i == 2 ? 0 : 1);
            float va = vv[i], vb = vv[j];
            for (int q = 0; q < 2; q++) {
                float lev = (q == 0) ? (float)y0 : (float)y1;
                if ((va < lev && vb > lev) || (vb < lev && va > lev)) {
                    float uu_c = uu[i] + (uu[j] - uu[i]) * (lev - va) / (vb - va);
                    if (uu_c < blo) blo = uu_c;
                    if (uu_c > bhi) bhi = uu_c;
                }
            }
        }
        if (bhi > blo) {
            if (blo > u_lo) u_lo = blo;
            if (bhi < u_hi) u_hi = bhi;
        } else {
            return;
        }
        vlo_pix = y0; vhi_pix = y1;
        su = 1; sv = w;
    }
    if (u_lo >= u_hi) return;
    if (u_lo < U1 && u_hi > U1) {
        float vA_a = V0 + ma * (u_lo - U0);
        float vA_m = V0 + ma * (U1 - U0);
        float vB_a = V0 + mb * (u_lo - U0);
        thin_scan_segment(abuf, su, sv, vlo_pix, vhi_pix, u_lo, U1,
                          vA_a, vB_a, ma, mb, sgn);
        float vB_m = V1 + mc * (U1 - U1);
        thin_scan_segment(abuf, su, sv, vlo_pix, vhi_pix, U1, u_hi,
                          vA_m, vB_m, ma, mc, sgn);
    } else if (u_hi <= U1) {
        float vA_a = V0 + ma * (u_lo - U0);
        float vB_a = V0 + mb * (u_lo - U0);
        thin_scan_segment(abuf, su, sv, vlo_pix, vhi_pix, u_lo, u_hi,
                          vA_a, vB_a, ma, mb, sgn);
    } else {
        float vA_a = V0 + ma * (u_lo - U0);
        float vB_a = V1 + mc * (u_lo - U1);
        thin_scan_segment(abuf, su, sv, vlo_pix, vhi_pix, u_lo, u_hi,
                          vA_a, vB_a, ma, mc, sgn);
    }
}

static inline void thin_raster_tri_center(const thin_tri * restrict tri, float * restrict abuf,
                                          int w, int y0, int y1) {
    if (tri->twice_area <= 0.0f) return;
    float ta = tri->twice_area * tri->sign;

    float my = tri->g.c.my;
    float ay = tri->g.c.ay;
    float inv_ay = tri->g.c.inv_ay;
    float s0 = tri->g.c.s0;
    float s1 = tri->g.c.s1;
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

    float mx = tri->g.c.mx;
    float ax = tri->g.c.ax;
    float inv_ax = tri->g.c.inv_ax;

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
            ptrdiff_t row_step = (ay >= 0.0f) ? (ptrdiff_t)w : -(ptrdiff_t)w;
            if (in_y) {
                float * restrict aptr = abuf + (size_t)iya * (size_t)w + (size_t)ix;
                for (int c = 1; c < ncols - 1; c++) {
                    int64_t y_nxt_fp = y_fp + dy_fp;
                    int iyb = (int)(y_nxt_fp >> 16);
                    if (iya == iyb) {
                        *aptr += w_full;
                    } else {
                        float yc = (float)y_fp * (1.0f / 65536.0f);
                        float ds1 = ((float)(iya > iyb ? iya : iyb) - yc) * inv_ay;
                        float w1 = ta * ds1 * (1.0f - s_cur - 0.5f * ds1);
                        *aptr += w1;
                        aptr += row_step;
                        *aptr += (w_full - w1);
                        iya = iyb;
                    }
                    s_cur += ds_step;
                    y_fp = y_nxt_fp;
                    w_full -= dw_full;
                    aptr += step_x;
                }
                ix += (ncols - 2) * step_x;
            } else {
                size_t row_off = (size_t)iya * (size_t)w;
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

static inline void thin_raster_tri(const thin_tri * restrict tri, float * restrict abuf,
                                   int w, int y0, int y1) {
    if (tri->inradius > THIN_SPREAD_MIN)
        thin_raster_tri_accurate(tri, abuf, w, y0, y1);
    else
        thin_raster_tri_center(tri, abuf, w, y0, y1);
}

/* A slice wider than THIN_SPREAD_MIN is placed by its exact cross-section,
 * so the area it accumulates in a pixel is real geometric coverage that must
 * add and saturate at 1 (a solid strip of pixels is solid, whatever its
 * shape).  The centreline model is only a sub-pixel estimate; many crossing
 * hairlines must keep the probabilistic 1 - exp(-area) coverage. */
static inline bool thin_tri_resolved(const thin_tri *tr) {
    return tr->twice_area > 0.0f && tr->inradius > THIN_SPREAD_MIN;
}

static void thin_composite_band(const float * restrict abuf, const float * restrict exact_buf,
                                bp_surface *surf,
                                const uint8_t *clip_mask, float r, float g, float b, float a,
                                bp_blend_mode bm, int y0, int y1) {
    const int w = surf->w;
    if (!clip_mask && !surf->premul && bm == BP_BM_NORMAL) {
        if (surf->rgba) {
            float *rgba = surf->rgba;
            for (int y = y0; y < y1; y++) {
                size_t row = (size_t)y * (size_t)w;
                for (int x = 0; x < w; x++) {
                    size_t idx = row + (size_t)x;
                    float area = abuf[idx];
                    float exact = exact_buf ? exact_buf[idx] : 0.0f;
                    if (exact < 0.0f) exact = 0.0f;
                    if (exact > 1.0f) exact = 1.0f;
                    float cov = area > 1e-6f ? 1.0f - expf(-area) : 0.0f;
                    cov = exact + (1.0f - exact) * cov;
                    if (cov > 1e-6f) {
                        composite_straight_px(&rgba[idx * 4], r, g, b, a * cov, BP_BM_NORMAL);
                    }
                }
            }
        } else if (surf->rgba8_direct) {
            uint8_t *rgba8 = surf->rgba8_direct;
            for (int y = y0; y < y1; y++) {
                size_t row = (size_t)y * (size_t)w;
                for (int x = 0; x < w; x++) {
                    size_t idx = row + (size_t)x;
                    float area = abuf[idx];
                    float exact = exact_buf ? exact_buf[idx] : 0.0f;
                    if (exact < 0.0f) exact = 0.0f;
                    if (exact > 1.0f) exact = 1.0f;
                    float cov = area > 1e-6f ? 1.0f - expf(-area) : 0.0f;
                    cov = exact + (1.0f - exact) * cov;
                    if (cov > 1e-6f) {
                        composite_straight_px_u8(&rgba8[idx * 4], r, g, b, a * cov, BP_BM_NORMAL);
                    }
                }
            }
        }
    } else {
        for (int y = y0; y < y1; y++) {
            size_t row = (size_t)y * (size_t)w;
            for (int x = 0; x < w; x++) {
                size_t idx = row + (size_t)x;
                float area = abuf[idx];
                float exact = exact_buf ? exact_buf[idx] : 0.0f;
                if (exact < 0.0f) exact = 0.0f;
                if (exact > 1.0f) exact = 1.0f;
                float cov = area > 1e-6f ? 1.0f - expf(-area) : 0.0f;
                cov = exact + (1.0f - exact) * cov;
                if (cov <= 1e-6f) continue;
                if (clip_mask && !clip_mask[idx]) continue;
                if (!surf->premul && surf->rgba) {
                    composite_straight_px(&surf->rgba[idx * 4], r, g, b, a * cov, bm);
                } else if (!surf->premul && surf->rgba8_direct) {
                    composite_straight_px_u8(&surf->rgba8_direct[idx * 4], r, g, b, a * cov, bm);
                } else {
                    bp_composite_pixel(surf, (int)idx, r, g, b, a * cov, bm);
                }
            }
        }
    }
}

static void thin_fill_band(const thin_fill_shared *sh, int y0, int y1) {
    const thin_tri * restrict tris = sh->tris;
    const uint32_t * restrict ypack = sh->ypack;
    const int n_tris = sh->num_tris;
    float * restrict abuf = sh->area_buf;
    float * restrict exact_buf = sh->exact_buf;
    const int w = sh->surf->w;
    const int y1_m1 = y1 - 1;

    for (int ti = 0; ti < n_tris; ti++) {
        uint32_t yp = ypack[ti];
        int lo = (int)(yp & 0xFFFFu);
        int hi = (int)(yp >> 16);
        if (hi < y0 || lo > y1_m1) continue;
        thin_raster_tri(&tris[ti], (exact_buf && thin_tri_resolved(&tris[ti])) ? exact_buf : abuf,
                        w, y0, y1);
    }
    if (sh->do_composite) {
        thin_composite_band(abuf, exact_buf, sh->surf, sh->clip_mask, sh->r, sh->g, sh->b, sh->a, sh->bm,
                            y0, y1);
    }
}

static void *thin_fill_worker(void *arg) {
    thin_fill_shared *sh = (thin_fill_shared *)arg;
    int h = sh->surf->h;
    int nb = sh->num_bands;
    for (;;) {
        int idx = __atomic_fetch_add(&sh->next_band, 1, __ATOMIC_RELAXED);
        if (idx >= nb) break;
        int mid = nb / 2;
        int b = (idx & 1) ? (mid - 1 - (idx >> 1)) : (mid + (idx >> 1));
        int y0 = (int)((int64_t)h * b / nb);
        int y1 = (int)((int64_t)h * (b + 1) / nb);
        if (y1 > y0) thin_fill_band(sh, y0, y1);
    }
    return NULL;
}

/* A closed subpath may revisit vertices (e.g. thin triangles joined by
 * forward/backward bridges). A single fan from vertex 0 then contains large
 * cancellation triangles that the thin rasterizer cannot distribute per
 * pixel. Split such a subpath at repeated vertices into simple loops, which
 * are then rasterized individually; backtracking bridges become zero-area
 * two-vertex loops and disappear. */
typedef struct thin_key {
    double x, y;
    int idx;
} thin_key;

static int thin_key_cmp(const void *a, const void *b) {
    const thin_key *ka = (const thin_key *)a;
    const thin_key *kb = (const thin_key *)b;
    if (ka->x < kb->x) return -1;
    if (ka->x > kb->x) return 1;
    if (ka->y < kb->y) return -1;
    if (ka->y > kb->y) return 1;
    return ka->idx - kb->idx;
}

/* False when the triangle is a wide one the thin slices cannot distribute;
 * the caller then drops area_buf/tris and lets the standard path render. */
static inline bool thin_tri_accepted(const thin_tri *tr) {
    return tr->twice_area <= 0.0f || tr->inradius <= THIN_MAX_INRADIUS;
}

typedef bool (*thin_emit_fn)(void *dst, const thin_tri *tr, int w, int h);

typedef struct thin_stream_dst {
    float *area;
    float *exact;
} thin_stream_dst;

static bool thin_emit_stream(void *dst, const thin_tri *tr, int w, int h) {
    thin_stream_dst *d = (thin_stream_dst *)dst;
    if (!thin_tri_accepted(tr)) return false;
    float *buf = d->area;
    if (thin_tri_resolved(tr)) {
        if (!d->exact) {
            d->exact = (float *)calloc((size_t)w * (size_t)h, sizeof(float));
            if (!d->exact) return false;
        }
        buf = d->exact;
    }
    thin_raster_tri(tr, buf, w, 0, h);
    return true;
}

typedef struct thin_arr_dst {
    thin_tri *tris;
    uint32_t *ypack;
    int idx;
    bp_path *wide_path;
    int wide_limit;
} thin_arr_dst;

static bool thin_emit_arr(void *dst, const thin_tri *tr, int w, int h) {
    thin_arr_dst *d = (thin_arr_dst *)dst;
    (void)w;
    if (!thin_tri_accepted(tr)) return false;
    d->tris[d->idx] = *tr;
    d->ypack[d->idx] = thin_pack_ybounds(tr, h);
    d->idx++;
    return true;
}

static bool thin_append_wide_loop(bp_path *wp, int wide_limit, const bp_pt *pts,
                                  const int *stack, int p, int top) {
    int L = top - p;
    if (!wp || L < 3 || wp->sub_len >= wide_limit || wp->pt_len + L > 16384) return false;
    bp_path_move(wp, pts[stack[p]].x, pts[stack[p]].y);
    for (int k = 1; k < L; k++) {
        bp_path_line(wp, pts[stack[p + k]].x, pts[stack[p + k]].y);
    }
    bp_path_close(wp);
    return true;
}

static bool thin_emit_loop(const bp_pt *pts, const int *stack, int p, int top,
                           int w, int h, thin_emit_fn emit, void *dst) {
    int L = top - p;
    if (L < 3) return true;
    thin_arr_dst *adst = (emit == thin_emit_arr) ? (thin_arr_dst *)dst : NULL;
    if (L == 3) {
        thin_tri tr;
        build_thin_tri(pts[stack[p]], pts[stack[p + 1]], pts[stack[p + 2]],
                       w, h, 0.0f, &tr);
        if (emit(dst, &tr, w, h)) return true;
        if (adst && adst->wide_path) {
            return thin_append_wide_loop(adst->wide_path, adst->wide_limit, pts, stack, p, top);
        }
        return false;
    }
    double a2 = 0.0;
    for (int k = 0; k < L; k++) {
        int i = stack[p + k], j = stack[p + ((k + 1 == L) ? 0 : k + 1)];
        a2 += pts[i].x * pts[j].y - pts[j].x * pts[i].y;
    }
    if (fabs(a2) <= 1e-12) return true;
    float orient = (a2 < 0.0) ? -1.0f : 1.0f;
    int saved_idx = adst ? adst->idx : 0;
    for (int k = 1; k + 1 < L; k++) {
        thin_tri tr;
        build_thin_tri(pts[stack[p]], pts[stack[p + k]], pts[stack[p + k + 1]],
                       w, h, orient, &tr);
        if (!emit(dst, &tr, w, h)) {
            if (adst && adst->wide_path) {
                adst->idx = saved_idx;
                return thin_append_wide_loop(adst->wide_path, adst->wide_limit, pts, stack, p, top);
            }
            return false;
        }
    }
    return true;
}

static bool thin_emit_subpath(const bp_pt *pts, int cnt, int w, int h,
                              thin_emit_fn emit, void *dst) {
    thin_key *keys = (thin_key *)malloc((size_t)cnt * sizeof(thin_key));
    int *cls = (int *)malloc((size_t)cnt * sizeof(int));
    int *stack = (int *)malloc((size_t)cnt * sizeof(int));
    if (!keys || !cls || !stack) { free(keys); free(cls); free(stack); return false; }
    for (int i = 0; i < cnt; i++) {
        keys[i].x = pts[i].x; keys[i].y = pts[i].y; keys[i].idx = i;
    }
    qsort(keys, (size_t)cnt, sizeof(keys[0]), thin_key_cmp);
    int ncls = 0;
    for (int k = 0; k < cnt; k++) {
        if (k == 0 || keys[k].x != keys[k - 1].x || keys[k].y != keys[k - 1].y) ncls++;
        cls[keys[k].idx] = ncls - 1;
    }
    free(keys);
    int *cpos = (int *)malloc((size_t)ncls * sizeof(int));
    if (!cpos) { free(cls); free(stack); return false; }
    for (int i = 0; i < ncls; i++) cpos[i] = -1;

    stack[0] = 0;
    cpos[cls[0]] = 0;
    int top = 1;
    bool accepted = true;
    for (int i = 1; i < cnt && accepted; i++) {
        int c = cls[i];
        int p = cpos[c];
        if (p >= 0) {
            accepted = thin_emit_loop(pts, stack, p, top, w, h, emit, dst);
            for (int k = top - 1; k > p; k--) cpos[cls[stack[k]]] = -1;
            top = p + 1;
        } else {
            stack[top] = i;
            cpos[c] = top;
            top++;
        }
    }
    if (accepted && top >= 3) accepted = thin_emit_loop(pts, stack, 0, top, w, h, emit, dst);
    free(cpos);
    free(cls);
    free(stack);
    return accepted;
}

typedef struct thin_sub_task {
    const bp_path *path;
    bp_mat ctm;
    thin_tri *tris;
    uint32_t *ypack;
    int *actual;
    const int *offsets;
    int w, h, s0, s1, s_base;
    int failed;
    int allow_wide;
    bp_path wide_path;
} thin_sub_task;

static void *thin_sub_worker(void *arg) {
    thin_sub_task *t = (thin_sub_task *)arg;
    bp_pt stack_pts[64];
    bp_pt *heap_pts = NULL;
    int heap_cap = 0;
    for (int si = t->s0; si < t->s1; si++) {
        int li = si - t->s_base;
        const bp_subpath *sub = &t->path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt < 3) { t->actual[li] = 0; continue; }
        bp_pt *dpts = stack_pts;
        if (cnt > 64) {
            if (cnt > heap_cap) {
                free(heap_pts);
                heap_pts = (bp_pt *)malloc((size_t)cnt * sizeof(bp_pt));
                if (!heap_pts) { t->failed = 1; break; }
                heap_cap = cnt;
            }
            dpts = heap_pts;
        }
        for (int i = 0; i < cnt; i++) {
            bp_pt sp = t->path->pts[sub->start + i];
            bp_mat_apply(t->ctm, sp.x, sp.y, &dpts[i].x, &dpts[i].y);
        }
        if (cnt == 4 && fabs(dpts[3].x - dpts[0].x) < 1e-9 &&
            fabs(dpts[3].y - dpts[0].y) < 1e-9) cnt = 3;
        int base = t->offsets[li];
        if (cnt == 3) {
            build_thin_tri(dpts[0], dpts[1], dpts[2], t->w, t->h, 0.0f, &t->tris[base]);
            if (!thin_tri_accepted(&t->tris[base])) {
                if (t->allow_wide && t->wide_path.sub_len < 256 && t->wide_path.pt_len + 3 <= 16384) {
                    bp_path_move(&t->wide_path, dpts[0].x, dpts[0].y);
                    bp_path_line(&t->wide_path, dpts[1].x, dpts[1].y);
                    bp_path_line(&t->wide_path, dpts[2].x, dpts[2].y);
                    bp_path_close(&t->wide_path);
                    t->actual[li] = 0;
                    continue;
                }
                t->failed = 1;
                break;
            }
            t->ypack[base] = thin_pack_ybounds(&t->tris[base], t->h);
            t->actual[li] = 1;
        } else {
            thin_arr_dst adst = {t->tris + base, t->ypack + base, 0,
                                 t->allow_wide ? &t->wide_path : NULL, 256};
            if (!thin_emit_subpath(dpts, cnt, t->w, t->h, thin_emit_arr, &adst)) {
                t->failed = 1;
                break;
            }
            t->actual[li] = adst.idx;
        }
    }
    free(heap_pts);
    return NULL;
}

static inline uint64_t thin_tri_dedup_hash(const thin_tri *tr) {
    int32_t q0 = (int32_t)lrintf(tr->g.c.mx * 256.0f);
    int32_t q1 = (int32_t)lrintf(tr->g.c.my * 256.0f);
    int32_t q2 = (int32_t)lrintf(tr->g.c.ax * 256.0f);
    int32_t q3 = (int32_t)lrintf(tr->g.c.ay * 256.0f);
    int32_t q4 = (int32_t)lrintf(tr->twice_area * 16384.0f);
    uint64_t h = ((uint64_t)(uint32_t)q0 << 32) | (uint32_t)q1;
    h ^= (((uint64_t)(uint32_t)q2 << 32) | (uint32_t)q3) * 0x9e3779b97f4a7c15ULL;
    h ^= ((uint64_t)(uint32_t)q4 ^ (tr->sign < 0.0f ? 0x5555555555555555ULL : 0ULL)) * 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31;
    return h ? h : 1ULL;
}

static bool try_fast_thin_fill(const bp_path *path, bp_mat ctm, bool even_odd,
                               float r, float g, float b, float a, bp_blend_mode bm,
                               const uint8_t *clip_mask, bp_surface *surf, int num_threads) {
    if (even_odd || path->sub_len < 128) return false;

    int sample_n = path->sub_len < 64 ? path->sub_len : 64;
    double sum_area = 0.0, sum_perim = 0.0;
    int thin_samples = 0, valid_samples = 0;
    bp_pt stack_pts[64];
    int64_t sample_budget = 1 << 20; /* bound sampling work on hostile subpaths */

    /* Stream evenly spaced subpaths so a handful of wide shapes mixed into
     * bridged thin paths do not mask hundreds of thousands of thin needles. */
    for (int k = 0; k < sample_n; k++) {
        int si = (int)(((int64_t)k * path->sub_len) / sample_n);
        const bp_subpath *sub = &path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt < 3 || cnt > sample_budget) continue;
        sample_budget -= cnt;
        bp_pt first, prev, cur;
        double a2 = 0.0, perim = 0.0;
        for (int i = 0; i < cnt; i++) {
            bp_pt sp = path->pts[sub->start + i];
            bp_mat_apply(ctm, sp.x, sp.y, &cur.x, &cur.y);
            if (i == 0) first = cur;
            else {
                a2 += prev.x * cur.y - cur.x * prev.y;
                perim += hypot(cur.x - prev.x, cur.y - prev.y);
            }
            prev = cur;
        }
        a2 += prev.x * first.y - first.x * prev.y;
        perim += hypot(first.x - prev.x, first.y - prev.y);
        double area = 0.5 * fabs(a2);
        valid_samples++;
        if (perim > 1e-9 && (2.0 * area / perim) < 0.75) {
            thin_samples++;
            sum_area += area;
            sum_perim += perim;
        }
    }

    if (valid_samples == 0 || sum_perim <= 1e-9) return false;
    if (thin_samples * 10 < valid_samples * 8) return false;
    double avg_thick = 2.0 * sum_area / sum_perim;
    if (avg_thick >= 0.75) return false;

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
        thin_stream_dst stream = {area_buf, NULL};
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
                build_thin_tri(p0, p1, p2, w, h, 0.0f, &tr);
                if (!thin_emit_stream(&stream, &tr, w, h)) {
                    free(stream.exact);
                    free(heap_pts);
                    free(area_buf);
                    return false;
                }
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
                if (cnt == 3) {
                    thin_tri tr;
                    build_thin_tri(dpts[0], dpts[1], dpts[2], w, h, 0.0f, &tr);
                    if (!thin_emit_stream(&stream, &tr, w, h)) {
                        free(stream.exact);
                        free(heap_pts);
                        free(area_buf);
                        return false;
                    }
                } else if (!thin_emit_subpath(dpts, cnt, w, h, thin_emit_stream, &stream)) {
                    free(stream.exact);
                    free(heap_pts);
                    free(area_buf);
                    return false;
                }
            }
        }
        free(heap_pts);
        thin_composite_band(area_buf, stream.exact, surf, clip_mask, r, g, b, a, bm, 0, h);
        free(stream.exact);
        free(area_buf);
        return true;
    }

    /* Chunk triangle extraction and rasterization into ~64K-triangle batches
     * (~3.5 MiB working set) so multi-million-triangle paths (e.g. ovillo) stay
     * cache-hot and never allocate tens of megabytes of thin_tri/ypack arrays. */
    const int chunk_limit = 65536;
    int nt_band = nt > h ? h : nt;
    int nb = (nt_band == 1) ? 1 : (nt_band * 2);
    if (nb > h / 16) nb = h / 16;
    if (nb < 1) nb = 1;

    float *exact_buf = NULL;
    if (all_simple_tris) {
        int buf_cap = total_tris < chunk_limit ? total_tris : chunk_limit;
        thin_tri *tris = (thin_tri *)malloc((size_t)buf_cap * sizeof(thin_tri));
        uint32_t *ypack = (uint32_t *)malloc((size_t)buf_cap * sizeof(uint32_t));
        if (!tris || !ypack) {
            free(tris);
            free(ypack);
            free(area_buf);
            return false;
        }
        for (int cs = 0; cs < path->sub_len; cs += buf_cap) {
            int ce = cs + buf_cap;
            if (ce > path->sub_len) ce = path->sub_len;
            int cn = ce - cs;
            if (nt == 1 || cn < 4096) {
                thin_extract_task et = {path, ctm, tris, ypack, w, h, cs, ce};
                thin_extract_worker(&et);
            } else {
                thin_extract_task etasks[64];
                for (int i = 0; i < nt; i++) {
                    int s0 = cs + (int)((int64_t)cn * i / nt);
                    int s1 = cs + (int)((int64_t)cn * (i + 1) / nt);
                    etasks[i] = (thin_extract_task){path, ctm, tris + (s0 - cs), ypack + (s0 - cs), w, h, s0, s1};
                }
                bp_pool_run_range(nt, thin_extract_worker, etasks, sizeof(etasks[0]));
            }
            for (int ti = 0; ti < cn; ti++) {
                if (!thin_tri_accepted(&tris[ti])) {
                    free(exact_buf);
                    free(tris);
                    free(ypack);
                    free(area_buf);
                    return false;
                }
            }
            if (!exact_buf) {
                for (int ti = 0; ti < cn; ti++) {
                    if (thin_tri_resolved(&tris[ti])) {
                        exact_buf = (float *)calloc((size_t)w * (size_t)h, sizeof(float));
                        if (!exact_buf) {
                            free(tris);
                            free(ypack);
                            free(area_buf);
                            return false;
                        }
                        break;
                    }
                }
            }
            int is_last = (ce >= path->sub_len);
            thin_fill_shared sh = {tris, ypack, cn, area_buf, exact_buf, surf, clip_mask, r, g, b, a, bm, nb, 0, is_last};
            if (nt_band == 1) {
                thin_fill_band(&sh, 0, h);
            } else {
                bp_pool_run_same(nt_band, thin_fill_worker, &sh);
            }
        }
        free(exact_buf);
        free(area_buf);
        free(ypack);
        free(tris);
        return true;
    }

    int max_sub_cap = 0;
    for (int si = 0; si < path->sub_len; si++) {
        int cnt = BP_SUB_COUNT(&path->subs[si]);
        int cap = 0;
        if (cnt == 3) cap = 1;
        else if (cnt == 4) {
            const bp_pt *pts = &path->pts[path->subs[si].start];
            cap = (fabs(pts[3].x - pts[0].x) < 1e-9 && fabs(pts[3].y - pts[0].y) < 1e-9) ? 1 : 2;
        } else if (cnt > 4) cap = cnt - 2;
        if (cap > max_sub_cap) max_sub_cap = cap;
    }
    int buf_cap = total_tris < chunk_limit ? total_tris : chunk_limit;
    if (buf_cap < max_sub_cap) buf_cap = max_sub_cap;

    thin_tri *tris = (thin_tri *)malloc((size_t)buf_cap * sizeof(thin_tri));
    uint32_t *ypack = (uint32_t *)malloc((size_t)buf_cap * sizeof(uint32_t));
    int *offsets = NULL;
    int *actual = NULL;
    int sub_arr_cap = 0;
    thin_sub_task *tasks = (thin_sub_task *)malloc((size_t)nt * sizeof(thin_sub_task));
    int *bounds = (int *)malloc((size_t)(nt + 1) * sizeof(int));
    if (!tris || !ypack || !tasks || !bounds) {
        free(tasks); free(bounds); free(tris); free(ypack); free(area_buf);
        return false;
    }

    int allow_wide = (a >= 0.9999f && bm == BP_BM_NORMAL && path->pt_len >= 16384);
    bp_path wide_all = {0};
    uint32_t dedup_mask = 0;
    uint64_t *dedup_tab = NULL;
    if (total_tris >= 8192) {
        uint32_t dsz = 1u << 14;
        while (dsz < (uint32_t)total_tris * 2u && dsz < (1u << 21)) dsz <<= 1;
        dedup_tab = (uint64_t *)calloc(dsz, sizeof(uint64_t));
        if (dedup_tab) dedup_mask = dsz - 1u;
    }

    int ok = 1;
    int cs = 0;
    while (cs < path->sub_len && ok) {
        int ce = cs;
        int cap_total = 0;
        while (ce < path->sub_len) {
            int cnt = BP_SUB_COUNT(&path->subs[ce]);
            int cap = 0;
            if (cnt == 3) cap = 1;
            else if (cnt == 4) {
                const bp_pt *pts = &path->pts[path->subs[ce].start];
                cap = (fabs(pts[3].x - pts[0].x) < 1e-9 && fabs(pts[3].y - pts[0].y) < 1e-9) ? 1 : 2;
            } else if (cnt > 4) cap = cnt - 2;
            if (ce > cs && cap_total + cap > buf_cap) break;
            cap_total += cap;
            ce++;
        }
        int nsub = ce - cs;
        if (nsub > sub_arr_cap) {
            int *no = (int *)realloc(offsets, (size_t)(nsub + 1) * sizeof(int));
            int *na = (int *)realloc(actual, (size_t)nsub * sizeof(int));
            if (!no || !na) {
                if (no) offsets = no;
                if (na) actual = na;
                ok = 0;
                break;
            }
            offsets = no;
            actual = na;
            sub_arr_cap = nsub;
        }
        offsets[0] = 0;
        int acc_cap = 0;
        for (int li = 0; li < nsub; li++) {
            int si = cs + li;
            int cnt = BP_SUB_COUNT(&path->subs[si]);
            int cap = 0;
            if (cnt == 3) cap = 1;
            else if (cnt == 4) {
                const bp_pt *pts = &path->pts[path->subs[si].start];
                cap = (fabs(pts[3].x - pts[0].x) < 1e-9 && fabs(pts[3].y - pts[0].y) < 1e-9) ? 1 : 2;
            } else if (cnt > 4) cap = cnt - 2;
            acc_cap += cap;
            offsets[li + 1] = acc_cap;
            actual[li] = 0;
        }
        int ntask = nt < nsub ? nt : nsub;
        if (ntask < 1) ntask = 1;
        bounds[0] = cs;
        bounds[ntask] = ce;
        int bi = 0;
        for (int i = 1; i < ntask; i++) {
            int target = (int)((int64_t)acc_cap * i / ntask);
            while (bi < nsub && offsets[bi] < target) bi++;
            bounds[i] = cs + bi;
        }
        for (int i = 0; i < ntask; i++) {
            tasks[i] = (thin_sub_task){path, ctm, tris, ypack, actual, offsets,
                                       w, h, bounds[i], bounds[i + 1], cs, 0, allow_wide, {0}};
        }
        if (ntask == 1) thin_sub_worker(&tasks[0]);
        else bp_pool_run_range(ntask, thin_sub_worker, tasks, sizeof(tasks[0]));
        for (int i = 0; i < ntask; i++) {
            if (tasks[i].failed) ok = 0;
            if (ok && tasks[i].wide_path.sub_len > 0) {
                for (int wsi = 0; wsi < tasks[i].wide_path.sub_len; wsi++) {
                    const bp_subpath *ws = &tasks[i].wide_path.subs[wsi];
                    int wcnt = BP_SUB_COUNT(ws);
                    if (wcnt < 3) continue;
                    bp_path_move(&wide_all, tasks[i].wide_path.pts[ws->start].x,
                                            tasks[i].wide_path.pts[ws->start].y);
                    for (int k = 1; k < wcnt; k++) {
                        bp_path_line(&wide_all, tasks[i].wide_path.pts[ws->start + k].x,
                                                tasks[i].wide_path.pts[ws->start + k].y);
                    }
                    bp_path_close(&wide_all);
                }
            }
            bp_path_free(&tasks[i].wide_path);
        }
        if (!ok) break;

        int out_idx = 0;
        for (int li = 0; li < nsub; li++) {
            int c = actual[li];
            if (c <= 0) continue;
            int base = offsets[li];
            if (dedup_tab) {
                for (int k = 0; k < c; k++) {
                    const thin_tri *tr = &tris[base + k];
                    if (tr->twice_area > 0.0f && !thin_tri_resolved(tr)) {
                        uint64_t h64 = thin_tri_dedup_hash(tr);
                        uint32_t slot = (uint32_t)h64 & dedup_mask;
                        bool dup = false;
                        for (;;) {
                            uint64_t cur = dedup_tab[slot];
                            if (cur == 0ULL) { dedup_tab[slot] = h64; break; }
                            if (cur == h64) { dup = true; break; }
                            slot = (slot + 1u) & dedup_mask;
                        }
                        if (dup) continue;
                    }
                    if (out_idx != base + k) {
                        tris[out_idx] = *tr;
                        ypack[out_idx] = ypack[base + k];
                    }
                    out_idx++;
                }
            } else {
                if (out_idx != base) {
                    memmove(&tris[out_idx], &tris[base], (size_t)c * sizeof(thin_tri));
                    memmove(&ypack[out_idx], &ypack[base], (size_t)c * sizeof(uint32_t));
                }
                out_idx += c;
            }
        }
        if (!exact_buf) {
            for (int ti = 0; ti < out_idx; ti++) {
                if (thin_tri_resolved(&tris[ti])) {
                    exact_buf = (float *)calloc((size_t)w * (size_t)h, sizeof(float));
                    if (!exact_buf) { ok = 0; break; }
                    break;
                }
            }
            if (!ok) break;
        }
        int is_last = (ce >= path->sub_len);
        if (out_idx > 0 || is_last) {
            thin_fill_shared sh = {tris, ypack, out_idx, area_buf, exact_buf, surf, clip_mask, r, g, b, a, bm, nb, 0, is_last};
            if (nt_band == 1) {
                thin_fill_band(&sh, 0, h);
            } else {
                bp_pool_run_same(nt_band, thin_fill_worker, &sh);
            }
        }
        cs = ce;
    }

    free(dedup_tab);
    free(tasks); free(bounds); free(offsets); free(actual);
    free(exact_buf);
    free(area_buf);
    free(ypack);
    free(tris);
    if (ok && wide_all.sub_len > 0) {
        bp_rast_fill_path_clipped(&wide_all, bp_mat_identity(), false, r, g, b, a, bm,
                                  clip_mask, 0, surf->h, surf, num_threads);
    }
    bp_path_free(&wide_all);
    return ok != 0;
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

static inline void sort_edges_ymin(bp_edge *arr, int n) {
    int sp = 0;
    int stack_lo[64], stack_hi[64];
    int lo = 0, hi = n - 1;
    for (;;) {
        while (hi - lo > 24) {
            int mid = lo + ((hi - lo) >> 1);
            if (arr[mid].ymin < arr[lo].ymin) { bp_edge t = arr[lo]; arr[lo] = arr[mid]; arr[mid] = t; }
            if (arr[hi].ymin < arr[lo].ymin)  { bp_edge t = arr[lo]; arr[lo] = arr[hi];  arr[hi] = t; }
            if (arr[hi].ymin < arr[mid].ymin) { bp_edge t = arr[mid]; arr[mid] = arr[hi]; arr[hi] = t; }
            float piv = arr[mid].ymin;
            int i = lo, j = hi;
            for (;;) {
                while (arr[i].ymin < piv) i++;
                while (arr[j].ymin > piv) j--;
                if (i >= j) break;
                bp_edge t = arr[i]; arr[i] = arr[j]; arr[j] = t;
                i++; j--;
            }
            if (j - lo < hi - j) {
                if (j + 1 < hi && sp < 64) { stack_lo[sp] = j + 1; stack_hi[sp] = hi; sp++; }
                hi = j;
            } else {
                if (lo < j && sp < 64) { stack_lo[sp] = lo; stack_hi[sp] = j; sp++; }
                lo = j + 1;
            }
        }
        for (int i = lo + 1; i <= hi; i++) {
            bp_edge key = arr[i];
            int j = i - 1;
            while (j >= lo && arr[j].ymin > key.ymin) {
                arr[j + 1] = arr[j];
                j--;
            }
            arr[j + 1] = key;
        }
        if (sp == 0) break;
        sp--;
        lo = stack_lo[sp];
        hi = stack_hi[sp];
    }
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

/* A y-monotone outline produces two sorted chains in cyclic path order.
 * Verify before committing: holes and non-monotone paths may need qsort. */
static bool merge_edge_chains(bp_edge *edges, int n) {
    bp_edge tmp[512];
    if (n > 512) return false;
    int lo = 0;
    for (int i = 1; i < n; i++) if (edges[i].ymin < edges[lo].ymin) lo = i;
    int hi = lo ? lo - 1 : n - 1;
    for (int i = 0; i < n; i++) {
        if (edges[lo].ymin <= edges[hi].ymin) {
            tmp[i] = edges[lo];
            if (++lo == n) lo = 0;
        } else {
            tmp[i] = edges[hi];
            if (--hi < 0) hi = n - 1;
        }
        if (i && tmp[i].ymin < tmp[i-1].ymin) return false;
    }
    memcpy(edges, tmp, (size_t)n * sizeof(*edges));
    return true;
}

static bp_edge *build_clipped_edges_band(const bp_path *path, bp_mat ctm,
                                         int surf_w, int clip_y0, int clip_y1,
                                         int *out_len, int *out_y0, int *out_y1,
                                         int **out_left_w,
                                         bp_edge *scratch, int scratch_cap,
                                         bool *out_heap) {
    if (out_left_w) *out_left_w = NULL;
    if (out_heap) *out_heap = true;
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
    bool owned = true;
    bp_edge *edges;
    if (scratch && scratch_cap >= max_edges) {
        edges = scratch;
        edge_cap = max_edges;
        owned = false;
    } else {
        edges = (bp_edge *)malloc((size_t)edge_cap * sizeof(bp_edge));
    }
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
                                if (!owned) {
                                    if (left_diff) free(left_diff);
                                    *out_len = 0;
                                    return NULL;
                                }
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
        if (owned) free(edges);
        free(left_diff);
        *out_len = 0;
        *out_y0 = 0;
        *out_y1 = 0;
        return NULL;
    }

    if (ne > 1) {
        if (ne < 16 || !merge_edge_chains(edges, ne))
            sort_edges_ymin(edges, ne);
    } else if (ne == 0) {
        if (owned) free(edges);
        edges = NULL;
    }
    if (out_heap) *out_heap = owned;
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

static inline void scanline_blend_row_u8(uint8_t * restrict dst_row, float * restrict row_cov,
                                         const uint8_t * restrict cm_row, int min_tx, int max_tx,
                                         float sr, float sg, float sb, float ta, bp_blend_mode bm) {
    const float inv255 = 1.0f / 255.0f;
    for (int px = min_tx; px <= max_tx; px++) {
        float cov = row_cov[px] * 0.25f;
        row_cov[px] = 0.0f;
        if (cov <= 1e-6f) continue;
        if (cm_row && !cm_row[px]) continue;
        if (cov > 1.0f) cov = 1.0f;
        float sa = ta * cov;
        if (sa <= 1e-7f) continue;
        uint8_t *dst = dst_row + (size_t)px * 4u;
        if (dst[3] == 255u) {
            float br = (float)dst[0] * inv255;
            float bg = (float)dst[1] * inv255;
            float bb = (float)dst[2] * inv255;
            float bl_r, bl_g, bl_b;
            blend_rgb_inline(bm, br, bg, bb, sr, sg, sb, &bl_r, &bl_g, &bl_b);
            float inv = 1.0f - sa;
            dst[0] = bp_f32_to_u8(br * inv + bl_r * sa);
            dst[1] = bp_f32_to_u8(bg * inv + bl_g * sa);
            dst[2] = bp_f32_to_u8(bb * inv + bl_b * sa);
        } else {
            composite_straight_px_u8(dst, sr, sg, sb, sa, bm);
        }
    }
}

static void *scanline_fill_worker(void *arg) {
    scanline_fill_task *t = (scanline_fill_task *)arg;
    int w = t->w;
    const bp_edge *edges = t->edges;
    int ne = t->num_edges;
    const int *left_w = t->left_w;
    int left_y0 = t->left_y0;
    /* Fully covered pixels in an opaque, normal fill overwrite the four
     * destination bytes directly: no alpha math, clamp or pixel call. */
    const bool plain_u8 = t->clip_mask_out == NULL && t->surf->rgba8_direct != NULL &&
                          !t->surf->premul && t->bm == BP_BM_NORMAL;
    const uint8_t full_r = bp_f32_to_u8(t->r);
    const uint8_t full_g = bp_f32_to_u8(t->g);
    const uint8_t full_b = bp_f32_to_u8(t->b);

    float row_cov_stk[2048];
    float *row_cov_heap = NULL;
    float *row_cov = row_cov_stk;
    if (w <= 2048) {
        memset(row_cov_stk, 0, (size_t)w * sizeof(float));
    } else {
        row_cov_heap = (float *)calloc((size_t)w, sizeof(float));
        if (!row_cov_heap) return NULL;
        row_cov = row_cov_heap;
    }

    int act_stk[256];
    bp_act_x xs_stk[256];
    int act_cap = 256;
    int *act = act_stk;
    bp_act_x *xs = xs_stk;
    bool act_on_heap = false;

    /* Seed active edges that cross band_y0 */
    int act_len = 0;
    int next_e = 0;
    while (next_e < ne && edges[next_e].ymin < (double)t->band_y0) {
        if (bp_edge_ymax(&edges[next_e]) > (double)t->band_y0) {
            if (act_len == act_cap) {
                int new_cap = act_cap * 2;
                int *na = act_on_heap ? (int *)realloc(act, (size_t)new_cap * sizeof(int))
                                      : (int *)malloc((size_t)new_cap * sizeof(int));
                bp_act_x *nx = act_on_heap ? (bp_act_x *)realloc(xs, (size_t)new_cap * sizeof(bp_act_x))
                                           : (bp_act_x *)malloc((size_t)new_cap * sizeof(bp_act_x));
                if (!na || !nx) {
                    free(row_cov_heap);
                    if (act_on_heap) { free(na ? na : act); free(nx ? nx : xs); }
                    else { free(na); free(nx); }
                    return NULL;
                }
                if (!act_on_heap) {
                    memcpy(na, act_stk, (size_t)act_len * sizeof(int));
                    memcpy(nx, xs_stk, (size_t)act_len * sizeof(bp_act_x));
                    act_on_heap = true;
                }
                act = na; xs = nx; act_cap = new_cap;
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
                int new_cap = act_cap * 2;
                int *na = act_on_heap ? (int *)realloc(act, (size_t)new_cap * sizeof(int))
                                      : (int *)malloc((size_t)new_cap * sizeof(int));
                bp_act_x *nx = act_on_heap ? (bp_act_x *)realloc(xs, (size_t)new_cap * sizeof(bp_act_x))
                                           : (bp_act_x *)malloc((size_t)new_cap * sizeof(bp_act_x));
                if (!na || !nx) {
                    free(row_cov_heap);
                    if (act_on_heap) { free(na ? na : act); free(nx ? nx : xs); }
                    else { free(na); free(nx); }
                    return NULL;
                }
                if (!act_on_heap) {
                    memcpy(na, act_stk, (size_t)act_len * sizeof(int));
                    memcpy(nx, xs_stk, (size_t)act_len * sizeof(bp_act_x));
                    act_on_heap = true;
                }
                act = na; xs = nx; act_cap = new_cap;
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
            if (plain_u8 && !t->clip_mask && t->a == 1.0f) {
                /* Opaque normal fill into straight RGBA8: full-coverage pixels
                 * are four constant bytes.  Convert and clear the row coverage
                 * eight pixels at a time and store a vector of those bytes when
                 * the whole group is full; boundary and partial pixels keep the
                 * exact scalar composite path. */
                uint8_t *dst_row = t->surf->rgba8_direct + row_off * 4u;
                int px = min_tx;
#if defined(__AVX2__)
                uint32_t full_px = (uint32_t)full_r | ((uint32_t)full_g << 8) |
                                   ((uint32_t)full_b << 16) | 0xFF000000u;
                const __m256 quarter = _mm256_set1_ps(0.25f);
                const __m256 one = _mm256_set1_ps(1.0f);
                const __m256 full_thresh = _mm256_set1_ps(0.9999f);
                const __m256i fill_px = _mm256_set1_epi32((int)full_px);
                const int end = max_tx + 1;
                for (; px + 8 <= end; px += 8) {
                    __m256 raw = _mm256_loadu_ps(&row_cov[px]);
                    _mm256_storeu_ps(&row_cov[px], _mm256_setzero_ps());
                    __m256 cov = _mm256_mul_ps(raw, quarter);
                    if (_mm256_movemask_ps(_mm256_cmp_ps(_mm256_min_ps(cov, one),
                                                         full_thresh, _CMP_GE_OQ)) == 0xFF) {
                        _mm256_storeu_si256((__m256i *)(void *)(dst_row + (size_t)px * 4u), fill_px);
                        continue;
                    }
                    float cv[8];
                    _mm256_storeu_ps(cv, cov);
                    for (int k = 0; k < 8; k++) {
                        if (cv[k] <= 1e-6f) continue;
                        float c = cv[k] > 1.0f ? 1.0f : cv[k];
                        uint8_t *dst = dst_row + ((size_t)px + (size_t)k) * 4u;
                        if (c >= 0.9999f) {
                            dst[0] = full_r;
                            dst[1] = full_g;
                            dst[2] = full_b;
                            dst[3] = 255u;
                        } else {
                            composite_straight_px_u8(dst, t->r, t->g, t->b, c, BP_BM_NORMAL);
                        }
                    }
                }
#elif defined(__SSE2__)
                uint32_t full_px = (uint32_t)full_r | ((uint32_t)full_g << 8) |
                                   ((uint32_t)full_b << 16) | 0xFF000000u;
                const __m128 quarter = _mm_set1_ps(0.25f);
                const __m128 one = _mm_set1_ps(1.0f);
                const __m128 full_thresh = _mm_set1_ps(0.9999f);
                const __m128i fill_px = _mm_set1_epi32((int)full_px);
                const int end = max_tx + 1;
                for (; px + 4 <= end; px += 4) {
                    __m128 raw = _mm_loadu_ps(&row_cov[px]);
                    _mm_storeu_ps(&row_cov[px], _mm_setzero_ps());
                    __m128 cov = _mm_mul_ps(raw, quarter);
                    if (_mm_movemask_ps(_mm_cmpge_ps(_mm_min_ps(cov, one), full_thresh)) == 0xF) {
                        _mm_storeu_si128((__m128i *)(void *)(dst_row + (size_t)px * 4u), fill_px);
                        continue;
                    }
                    float cv[4];
                    _mm_storeu_ps(cv, cov);
                    for (int k = 0; k < 4; k++) {
                        if (cv[k] <= 1e-6f) continue;
                        float c = cv[k] > 1.0f ? 1.0f : cv[k];
                        uint8_t *dst = dst_row + ((size_t)px + (size_t)k) * 4u;
                        if (c >= 0.9999f) {
                            dst[0] = full_r; dst[1] = full_g; dst[2] = full_b; dst[3] = 255u;
                        } else {
                            composite_straight_px_u8(dst, t->r, t->g, t->b, c, BP_BM_NORMAL);
                        }
                    }
                }
#elif defined(__aarch64__)
                uint32_t full_px = (uint32_t)full_r | ((uint32_t)full_g << 8) |
                                   ((uint32_t)full_b << 16) | 0xFF000000u;
                const float32x4_t v_zero = vdupq_n_f32(0.0f);
                const float32x4_t v_quarter = vdupq_n_f32(0.25f);
                const float32x4_t v_one = vdupq_n_f32(1.0f);
                const float32x4_t v_full_thresh = vdupq_n_f32(0.9999f);
                const uint32x4_t v_fill = vdupq_n_u32(full_px);
                const int end = max_tx + 1;
                for (; px + 4 <= end; px += 4) {
                    float32x4_t raw = vld1q_f32(&row_cov[px]);
                    vst1q_f32(&row_cov[px], v_zero);
                    float32x4_t cov = vmulq_f32(raw, v_quarter);
                    if (vmaxvq_f32(cov) <= 1e-6f) continue;
                    uint32x4_t is_full = vcgeq_f32(vminq_f32(cov, v_one), v_full_thresh);
                    if (vminvq_u32(is_full) != 0u) {
                        vst1q_u32((uint32_t *)(void *)(dst_row + (size_t)px * 4u), v_fill);
                        continue;
                    }
                    float cv[4];
                    vst1q_f32(cv, cov);
                    for (int k = 0; k < 4; k++) {
                        if (cv[k] <= 1e-6f) continue;
                        float c = cv[k] > 1.0f ? 1.0f : cv[k];
                        uint8_t *dst = dst_row + ((size_t)px + (size_t)k) * 4u;
                        if (c >= 0.9999f) {
                            dst[0] = full_r; dst[1] = full_g; dst[2] = full_b; dst[3] = 255u;
                        } else {
                            composite_straight_px_u8(dst, t->r, t->g, t->b, c, BP_BM_NORMAL);
                        }
                    }
                }
#endif
                for (; px <= max_tx; px++) {
                    float cov = row_cov[px] * 0.25f;
                    row_cov[px] = 0.0f;
                    if (cov <= 1e-6f) continue;
                    if (cov > 1.0f) cov = 1.0f;
                    uint8_t *dst = dst_row + (size_t)px * 4u;
                    if (cov >= 0.9999f) {
                        dst[0] = full_r;
                        dst[1] = full_g;
                        dst[2] = full_b;
                        dst[3] = 255u;
                    } else {
                        composite_straight_px_u8(dst, t->r, t->g, t->b, cov, BP_BM_NORMAL);
                    }
                }
            } else if (plain_u8) {
                uint8_t *dst_row = &t->surf->rgba8_direct[row_off * 4u];
                const uint8_t *cm_row = t->clip_mask ? &t->clip_mask[row_off] : NULL;
                const float ta = t->a;
                const float inv_ta = 1.0f - ta;
                const float sr_ta255 = t->r * ta * 255.0f + 0.5f;
                const float sg_ta255 = t->g * ta * 255.0f + 0.5f;
                const float sb_ta255 = t->b * ta * 255.0f + 0.5f;
                int px = min_tx;
#if defined(__SSE2__)
                {
                    const uint32_t full_px_u = (uint32_t)full_r | ((uint32_t)full_g << 8) |
                                               ((uint32_t)full_b << 16) | 0xFF000000u;
                    const uint16_t a16 = (uint16_t)(ta * 255.0f + 0.5f);
                    const uint16_t inv16 = (uint16_t)(255u - a16);
                    const __m128 quarter = _mm_set1_ps(0.25f);
                    const __m128 one = _mm_set1_ps(1.0f);
                    const __m128 full_thresh = _mm_set1_ps(0.9999f);
                    const __m128i zero = _mm_setzero_si128();
                    const __m128i v_amask = _mm_set1_epi32((int)0xFF000000u);
                    const __m128i v_fill = _mm_set1_epi32((int)full_px_u);
                    const __m128i v_inv = _mm_set1_epi16((short)inv16);
                    const __m128i v_src_a = _mm_setr_epi16(
                        (short)((uint16_t)full_r * a16 + 128u),
                        (short)((uint16_t)full_g * a16 + 128u),
                        (short)((uint16_t)full_b * a16 + 128u),
                        (short)(255u * a16 + 128u),
                        (short)((uint16_t)full_r * a16 + 128u),
                        (short)((uint16_t)full_g * a16 + 128u),
                        (short)((uint16_t)full_b * a16 + 128u),
                        (short)(255u * a16 + 128u));
                    const bool is_opaque = (ta >= 0.9999f);
                    const int end = max_tx + 1;
                    for (; px + 4 <= end; px += 4) {
                        uint32_t cm4 = 0xFFFFFFFFu;
                        if (cm_row) {
                            memcpy(&cm4, cm_row + px, 4u);
                            if (cm4 == 0u) {
                                _mm_storeu_ps(&row_cov[px], _mm_setzero_ps());
                                continue;
                            }
                        }
                        if (cm4 == 0xFFFFFFFFu) {
                            __m128 raw = _mm_loadu_ps(&row_cov[px]);
                            __m128 cov = _mm_mul_ps(raw, quarter);
                            if (_mm_movemask_ps(_mm_cmpge_ps(_mm_min_ps(cov, one), full_thresh)) == 0xF) {
                                if (is_opaque) {
                                    _mm_storeu_ps(&row_cov[px], _mm_setzero_ps());
                                    _mm_storeu_si128((__m128i *)(void *)(dst_row + (size_t)px * 4u), v_fill);
                                    continue;
                                }
                                __m128i vd = _mm_loadu_si128((const __m128i *)(const void *)(dst_row + (size_t)px * 4u));
                                __m128i va = _mm_and_si128(vd, v_amask);
                                if (_mm_movemask_epi8(_mm_cmpeq_epi32(va, v_amask)) == 0xFFFF) {
                                    _mm_storeu_ps(&row_cov[px], _mm_setzero_ps());
                                    __m128i lo = _mm_unpacklo_epi8(vd, zero);
                                    __m128i hi = _mm_unpackhi_epi8(vd, zero);
                                    lo = _mm_add_epi16(_mm_mullo_epi16(lo, v_inv), v_src_a);
                                    hi = _mm_add_epi16(_mm_mullo_epi16(hi, v_inv), v_src_a);
                                    lo = _mm_srli_epi16(_mm_add_epi16(lo, _mm_srli_epi16(lo, 8)), 8);
                                    hi = _mm_srli_epi16(_mm_add_epi16(hi, _mm_srli_epi16(hi, 8)), 8);
                                    __m128i res = _mm_or_si128(_mm_packus_epi16(lo, hi), v_amask);
                                    _mm_storeu_si128((__m128i *)(void *)(dst_row + (size_t)px * 4u), res);
                                    continue;
                                }
                            }
                        }
                        for (int k = 0; k < 4; k++) {
                            int p = px + k;
                            float c = row_cov[p] * 0.25f;
                            row_cov[p] = 0.0f;
                            if (c <= 1e-6f) continue;
                            if (cm_row && !cm_row[p]) continue;
                            uint8_t *dst = dst_row + (size_t)p * 4u;
                            if (c >= 0.9999f) {
                                if (is_opaque) {
                                    dst[0] = full_r; dst[1] = full_g; dst[2] = full_b; dst[3] = 255u;
                                } else if (dst[3] == 255u) {
                                    float cr = sr_ta255 + (float)dst[0] * inv_ta;
                                    float cg = sg_ta255 + (float)dst[1] * inv_ta;
                                    float cb = sb_ta255 + (float)dst[2] * inv_ta;
                                    dst[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                                    dst[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                                    dst[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                                } else {
                                    composite_straight_px_u8(dst, t->r, t->g, t->b, ta, BP_BM_NORMAL);
                                }
                            } else {
                                composite_straight_px_u8(dst, t->r, t->g, t->b, ta * c, BP_BM_NORMAL);
                            }
                        }
                    }
                }
#elif defined(__aarch64__)
                {
                    const uint32_t a16 = (uint32_t)(ta * 255.0f + 0.5f);
                    const uint32_t inv16 = 255u - a16;
                    const uint32_t full_px_u = (uint32_t)full_r | ((uint32_t)full_g << 8) |
                                               ((uint32_t)full_b << 16) | 0xFF000000u;
                    const float32x4_t v_zero = vdupq_n_f32(0.0f);
                    const float32x4_t v_quarter = vdupq_n_f32(0.25f);
                    const float32x4_t v_one = vdupq_n_f32(1.0f);
                    const float32x4_t v_full_thresh = vdupq_n_f32(0.9999f);
                    const uint32x4_t v_amask = vdupq_n_u32(0xFF000000u);
                    const uint32x4_t v_fill = vdupq_n_u32(full_px_u);
                    const uint16x8_t v_inv = vdupq_n_u16((uint16_t)inv16);
                    const uint16_t src_a_arr[8] = {
                        (uint16_t)((uint16_t)full_r * a16 + 128u),
                        (uint16_t)((uint16_t)full_g * a16 + 128u),
                        (uint16_t)((uint16_t)full_b * a16 + 128u),
                        (uint16_t)(255u * a16 + 128u),
                        (uint16_t)((uint16_t)full_r * a16 + 128u),
                        (uint16_t)((uint16_t)full_g * a16 + 128u),
                        (uint16_t)((uint16_t)full_b * a16 + 128u),
                        (uint16_t)(255u * a16 + 128u)
                    };
                    const uint16x8_t v_src_a = vld1q_u16(src_a_arr);
                    const bool is_opaque = (ta >= 0.9999f);
                    const int end = max_tx + 1;
                    for (; px + 4 <= end; px += 4) {
                        uint32_t cm4 = 0xFFFFFFFFu;
                        if (cm_row) {
                            memcpy(&cm4, cm_row + px, 4u);
                            if (cm4 == 0u) {
                                vst1q_f32(&row_cov[px], v_zero);
                                continue;
                            }
                        }
                        if (cm4 == 0xFFFFFFFFu) {
                            float32x4_t raw = vld1q_f32(&row_cov[px]);
                            float32x4_t cov = vmulq_f32(raw, v_quarter);
                            if (vmaxvq_f32(cov) <= 1e-6f) {
                                vst1q_f32(&row_cov[px], v_zero);
                                continue;
                            }
                            uint32x4_t is_full = vcgeq_f32(vminq_f32(cov, v_one), v_full_thresh);
                            if (vminvq_u32(is_full) != 0u) {
                                if (is_opaque) {
                                    vst1q_f32(&row_cov[px], v_zero);
                                    vst1q_u32((uint32_t *)(void *)(dst_row + (size_t)px * 4u), v_fill);
                                    continue;
                                }
                                uint8x16_t vd8 = vld1q_u8(dst_row + (size_t)px * 4u);
                                uint32x4_t va = vandq_u32(vreinterpretq_u32_u8(vd8), v_amask);
                                if (vminvq_u32(va) == 0xFF000000u) {
                                    vst1q_f32(&row_cov[px], v_zero);
                                    uint16x8_t lo = vmlaq_u16(v_src_a, vmovl_u8(vget_low_u8(vd8)), v_inv);
                                    uint16x8_t hi = vmlaq_u16(v_src_a, vmovl_u8(vget_high_u8(vd8)), v_inv);
                                    lo = vshrq_n_u16(vaddq_u16(lo, vshrq_n_u16(lo, 8)), 8);
                                    hi = vshrq_n_u16(vaddq_u16(hi, vshrq_n_u16(hi, 8)), 8);
                                    uint8x16_t packed = vcombine_u8(vqmovn_u16(lo), vqmovn_u16(hi));
                                    uint32x4_t res = vorrq_u32(vreinterpretq_u32_u8(packed), v_amask);
                                    vst1q_u32((uint32_t *)(void *)(dst_row + (size_t)px * 4u), res);
                                    continue;
                                }
                            }
                        }
                        for (int k = 0; k < 4; k++) {
                            int p = px + k;
                            float c = row_cov[p] * 0.25f;
                            row_cov[p] = 0.0f;
                            if (c <= 1e-6f) continue;
                            if (cm_row && !cm_row[p]) continue;
                            uint8_t *dst = dst_row + (size_t)p * 4u;
                            if (c >= 0.9999f) {
                                if (is_opaque) {
                                    dst[0] = full_r; dst[1] = full_g; dst[2] = full_b; dst[3] = 255u;
                                } else if (dst[3] == 255u) {
                                    float cr = sr_ta255 + (float)dst[0] * inv_ta;
                                    float cg = sg_ta255 + (float)dst[1] * inv_ta;
                                    float cb = sb_ta255 + (float)dst[2] * inv_ta;
                                    dst[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                                    dst[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                                    dst[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                                } else {
                                    composite_straight_px_u8(dst, t->r, t->g, t->b, ta, BP_BM_NORMAL);
                                }
                            } else {
                                composite_straight_px_u8(dst, t->r, t->g, t->b, ta * c, BP_BM_NORMAL);
                            }
                        }
                    }
                }
#endif
                for (; px <= max_tx; px++) {
                    float cov = row_cov[px] * 0.25f;
                    row_cov[px] = 0.0f;
                    if (cov <= 1e-6f) continue;
                    if (cm_row && !cm_row[px]) continue;
                    uint8_t *dst = dst_row + (size_t)px * 4u;
                    if (cov >= 0.9999f) {
                        if (ta >= 0.9999f) {
                            dst[0] = full_r; dst[1] = full_g; dst[2] = full_b; dst[3] = 255u;
                        } else if (dst[3] == 255u) {
                            float cr = sr_ta255 + (float)dst[0] * inv_ta;
                            float cg = sg_ta255 + (float)dst[1] * inv_ta;
                            float cb = sb_ta255 + (float)dst[2] * inv_ta;
                            dst[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                            dst[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                            dst[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                        } else {
                            composite_straight_px_u8(dst, t->r, t->g, t->b, ta, BP_BM_NORMAL);
                        }
                    } else {
                        composite_straight_px_u8(dst, t->r, t->g, t->b, ta * cov, BP_BM_NORMAL);
                    }
                }
            } else if (!t->surf->premul && t->surf->rgba8_direct && !t->surf->rgba) {
                uint8_t *dst_row = &t->surf->rgba8_direct[row_off * 4u];
                const uint8_t *cm_row = t->clip_mask ? &t->clip_mask[row_off] : NULL;
                switch (t->bm) {
                case BP_BM_MULTIPLY:   scanline_blend_row_u8(dst_row, row_cov, cm_row, min_tx, max_tx, t->r, t->g, t->b, t->a, BP_BM_MULTIPLY); break;
                case BP_BM_SCREEN:     scanline_blend_row_u8(dst_row, row_cov, cm_row, min_tx, max_tx, t->r, t->g, t->b, t->a, BP_BM_SCREEN); break;
                case BP_BM_OVERLAY:    scanline_blend_row_u8(dst_row, row_cov, cm_row, min_tx, max_tx, t->r, t->g, t->b, t->a, BP_BM_OVERLAY); break;
                case BP_BM_DARKEN:     scanline_blend_row_u8(dst_row, row_cov, cm_row, min_tx, max_tx, t->r, t->g, t->b, t->a, BP_BM_DARKEN); break;
                case BP_BM_LIGHTEN:    scanline_blend_row_u8(dst_row, row_cov, cm_row, min_tx, max_tx, t->r, t->g, t->b, t->a, BP_BM_LIGHTEN); break;
                case BP_BM_DIFFERENCE: scanline_blend_row_u8(dst_row, row_cov, cm_row, min_tx, max_tx, t->r, t->g, t->b, t->a, BP_BM_DIFFERENCE); break;
                case BP_BM_EXCLUSION:  scanline_blend_row_u8(dst_row, row_cov, cm_row, min_tx, max_tx, t->r, t->g, t->b, t->a, BP_BM_EXCLUSION); break;
                default:               scanline_blend_row_u8(dst_row, row_cov, cm_row, min_tx, max_tx, t->r, t->g, t->b, t->a, t->bm); break;
                }
            } else {
                for (int px = min_tx; px <= max_tx; px++) {
                    float cov = row_cov[px] * 0.25f;
                    row_cov[px] = 0.0f;
                    if (cov <= 1e-6f) continue;
                    if (cov > 1.0f) cov = 1.0f;
                    size_t idx = row_off + (size_t)px;
                    if (t->clip_mask && !t->clip_mask[idx]) continue;
                    if (plain_u8) {
                        float sa = t->a * cov;
                        if (sa > 1.0f) sa = 1.0f;
                        if (sa >= 0.9999f) {
                            uint8_t *dst = &t->surf->rgba8_direct[idx * 4];
                            dst[0] = full_r;
                            dst[1] = full_g;
                            dst[2] = full_b;
                            dst[3] = 255u;
                            continue;
                        }
                    }
                    if (!t->surf->premul && t->surf->rgba) {
                        composite_straight_px(&t->surf->rgba[idx * 4],
                                              t->r, t->g, t->b, t->a * cov, t->bm);
                    } else if (!t->surf->premul && t->surf->rgba8_direct) {
                        composite_straight_px_u8(&t->surf->rgba8_direct[idx * 4],
                                                 t->r, t->g, t->b, t->a * cov, t->bm);
                    } else {
                        bp_composite_pixel(t->surf, (int)idx,
                                           t->r, t->g, t->b, t->a * cov, t->bm);
                    }
                }
            }
        }
    }

    free(row_cov_heap);
    if (act_on_heap) {
        free(act);
        free(xs);
    }
    return NULL;
}

/* Fast Path 3: Parallel analytical area-coverage cell rasterizer for large
 * paths (>= 8192 vertices, e.g. bridged needle paths or dense vector meshes).
 * Avoids O(H * active_edges * log(active_edges)) per-scanline AET sorting:
 * edges are extracted in parallel (unsorted) and walked once per horizontal
 * strip into an L2-resident float derivative grid d[row][w + 2]. */
typedef struct analytic_extract_task {
    const bp_path *path;
    bp_mat ctm;
    int si0, si1;
    float cy0, cy1;
    bp_edge *out;
    int count;
    float ymin, ymax;
} analytic_extract_task;

static void *analytic_extract_worker(void *arg) {
    analytic_extract_task *t = (analytic_extract_task *)arg;
    const bp_path *path = t->path;
    bp_mat ctm = t->ctm;
    float cy0 = t->cy0, cy1 = t->cy1;
    bp_edge *out = t->out;
    int ne = 0;
    float gmin = cy1, gmax = cy0;
    for (int si = t->si0; si < t->si1; si++) {
        const bp_subpath *sub = &path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt < 2) continue;
        bp_pt sp0 = path->pts[sub->start];
        double fx = ctm.a * sp0.x + ctm.c * sp0.y + ctm.e;
        double fy = ctm.b * sp0.x + ctm.d * sp0.y + ctm.f;
        double p0x = fx, p0y = fy;
        for (int i = 0; i < cnt; i++) {
            double p1x, p1y;
            if (i + 1 == cnt) {
                p1x = fx; p1y = fy;
            } else {
                bp_pt sp1 = path->pts[sub->start + i + 1];
                p1x = ctm.a * sp1.x + ctm.c * sp1.y + ctm.e;
                p1y = ctm.b * sp1.x + ctm.d * sp1.y + ctm.f;
            }
            double dy = p1y - p0y;
            if (fabs(dy) >= 1e-12 && isfinite(p0x) && isfinite(p0y) && isfinite(p1x) && isfinite(p1y)) {
                double ymin, ymax, x0, x1;
                float sgn;
                if (dy > 0.0) {
                    ymin = p0y; ymax = p1y; x0 = p0x; x1 = p1x; sgn = 1.0f;
                } else {
                    ymin = p1y; ymax = p0y; x0 = p1x; x1 = p0x; sgn = -1.0f;
                }
                if (ymax > (double)cy0 && ymin < (double)cy1) {
                    double dx_dy = (x1 - x0) / (ymax - ymin);
                    if (ymin < (double)cy0) {
                        x0 += ((double)cy0 - ymin) * dx_dy;
                        ymin = (double)cy0;
                    }
                    if (ymax > (double)cy1) ymax = (double)cy1;
                    if (ymax > ymin) {
                        float fymin = (float)ymin;
                        float fymax = (float)ymax;
                        if (fymax > fymin) {
                            if (fymin < gmin) gmin = fymin;
                            if (fymax > gmax) gmax = fymax;
                            out[ne].ymin = fymin;
                            out[ne].ymax_s = sgn * fymax;
                            out[ne].x0 = (float)x0;
                            out[ne].dx_dy = (float)dx_dy;
                            ne++;
                        }
                    }
                }
            }
            p0x = p1x; p0y = p1y;
        }
    }
    t->count = ne;
    t->ymin = gmin;
    t->ymax = gmax;
    return NULL;
}

typedef struct analytic_rast_task {
    const analytic_extract_task *chunks;
    int nchunks;
    int y0, y1, w;
    bool even_odd;
    bp_surface *surf;
    const uint8_t *clip_mask;
    float r, g, b, a;
    bp_blend_mode bm;
} analytic_rast_task;

static inline void analytic_add_row_seg(float *row, int w, float xa, float xb, float v) {
    float xl, xr;
    if (xa <= xb) { xl = xa; xr = xb; }
    else          { xl = xb; xr = xa; }
    if (xr <= 0.0f) {
        row[0] += v;
        return;
    }
    if (xl >= (float)w) return;
    if (xl >= 0.0f && xr <= (float)w) {
        int ix0 = (int)xl;
        int ix1 = (int)xr;
        if (ix0 == ix1) {
            if (ix0 < w) {
                float fx = 0.5f * (xl + xr) - (float)ix0;
                row[ix0]     += v * (1.0f - fx);
                row[ix0 + 1] += v * fx;
            }
            return;
        }
        float dx = xr - xl;
        if (dx <= 1e-12f) {
            if (ix0 < w) {
                float fx = xl - (float)ix0;
                row[ix0]     += v * (1.0f - fx);
                row[ix0 + 1] += v * fx;
            }
            return;
        }
        float s = v / dx;
        float w0 = (float)(ix0 + 1) - xl;
        float h0 = 0.5f * w0 * w0;
        row[ix0]     += s * h0;
        row[ix0 + 1] += s * (w0 - h0);
        if (ix0 + 1 < ix1) {
            row[ix0 + 1] += 0.5f * s;
            for (int ix = ix0 + 2; ix < ix1; ix++) row[ix] += s;
            row[ix1]     += 0.5f * s;
        }
        if (ix1 < w) {
            float w1 = xr - (float)ix1;
            float h1 = 0.5f * w1 * w1;
            row[ix1]     += s * (w1 - h1);
            row[ix1 + 1] += s * h1;
        }
        return;
    }
    /* Segment crosses x = 0 or x = w */
    float dx = xr - xl;
    if (dx <= 1e-12f) {
        if (xl <= 0.0f) row[0] += v;
        return;
    }
    float s = v / dx;
    if (xl < 0.0f) {
        row[0] += s * (-xl);
        xl = 0.0f;
    }
    if (xr > (float)w) xr = (float)w;
    if (xr <= xl) return;
    int ix0 = (int)xl;
    int ix1 = (int)xr;
    if (ix0 == ix1) {
        if (ix0 < w) {
            float fx = 0.5f * (xl + xr) - (float)ix0;
            float sv = s * (xr - xl);
            row[ix0]     += sv * (1.0f - fx);
            row[ix0 + 1] += sv * fx;
        }
        return;
    }
    float w0 = (float)(ix0 + 1) - xl;
    float h0 = 0.5f * w0 * w0;
    row[ix0]     += s * h0;
    row[ix0 + 1] += s * (w0 - h0);
    if (ix0 + 1 < ix1) {
        row[ix0 + 1] += 0.5f * s;
        for (int ix = ix0 + 2; ix < ix1; ix++) row[ix] += s;
        row[ix1]     += 0.5f * s;
    }
    if (ix1 < w) {
        float w1 = xr - (float)ix1;
        float h1 = 0.5f * w1 * w1;
        row[ix1]     += s * (w1 - h1);
        row[ix1 + 1] += s * h1;
    }
}

static void *analytic_rast_worker(void *arg) {
    analytic_rast_task *t = (analytic_rast_task *)arg;
    int w = t->w;
    int stride = w + 2;
    /* Keep per-thread strip buffer <= ~512 KB so it stays L2-resident. */
    int max_rows = 131072 / stride;
    if (max_rows < 16) max_rows = 16;
    if (max_rows > 128) max_rows = 128;
    int total_rows = t->y1 - t->y0;
    if (max_rows > total_rows) max_rows = total_rows;

    float *grid = (float *)malloc((size_t)max_rows * (size_t)stride * sizeof(float));
    if (!grid) return NULL;

    bool fast_u8 = (!t->surf->premul && t->surf->rgba8_direct && !t->surf->rgba &&
                    t->bm == BP_BM_NORMAL);
    uint8_t full_r = bp_f32_to_u8(t->r);
    uint8_t full_g = bp_f32_to_u8(t->g);
    uint8_t full_b = bp_f32_to_u8(t->b);
    float ta = t->a;
    bool is_opaque = (ta >= 0.9999f);

    for (int sy0 = t->y0; sy0 < t->y1; sy0 += max_rows) {
        int sy1 = sy0 + max_rows;
        if (sy1 > t->y1) sy1 = t->y1;
        int sh = sy1 - sy0;
        memset(grid, 0, (size_t)sh * (size_t)stride * sizeof(float));

        float fsy0 = (float)sy0;
        float fsy1 = (float)sy1;
        float fw = (float)w;

        for (int ci = 0; ci < t->nchunks; ci++) {
            const bp_edge *edges = t->chunks[ci].out;
            int ne = t->chunks[ci].count;
            for (int ei = 0; ei < ne; ei++) {
                float ey0 = edges[ei].ymin;
                if (ey0 >= fsy1) continue;
                float ym_s = edges[ei].ymax_s;
                float ey1 = fabsf(ym_s);
                if (ey1 <= fsy0) continue;

                float dir = (ym_s >= 0.0f) ? 1.0f : -1.0f;
                float dx_dy = edges[ei].dx_dy;
                float x = edges[ei].x0;
                if (ey0 < fsy0) {
                    x += (fsy0 - ey0) * dx_dy;
                    ey0 = fsy0;
                }
                if (ey1 > fsy1) ey1 = fsy1;
                if (ey0 >= ey1) continue;

                float x_end = x + (ey1 - ey0) * dx_dy;
                float xmin = x < x_end ? x : x_end;
                if (xmin >= fw) continue;
                float xmax = x > x_end ? x : x_end;

                int iy0 = (int)ey0;
                int iy1 = (int)ey1;
                if (ey1 == (float)iy1 && iy1 > iy0) iy1--;
                if (iy1 >= sy1) iy1 = sy1 - 1;

                if (xmax <= 0.0f) {
                    if (iy0 == iy1) {
                        grid[(size_t)(iy0 - sy0) * (size_t)stride] += dir * (ey1 - ey0);
                    } else {
                        grid[(size_t)(iy0 - sy0) * (size_t)stride] += dir * ((float)(iy0 + 1) - ey0);
                        for (int iy = iy0 + 1; iy < iy1; iy++)
                            grid[(size_t)(iy - sy0) * (size_t)stride] += dir;
                        grid[(size_t)(iy1 - sy0) * (size_t)stride] += dir * (ey1 - (float)iy1);
                    }
                    continue;
                }

                if (iy0 == iy1) {
                    analytic_add_row_seg(grid + (size_t)(iy0 - sy0) * (size_t)stride,
                                         w, x, x_end, dir * (ey1 - ey0));
                } else {
                    float dy0 = (float)(iy0 + 1) - ey0;
                    float xb = x + dy0 * dx_dy;
                    analytic_add_row_seg(grid + (size_t)(iy0 - sy0) * (size_t)stride,
                                         w, x, xb, dir * dy0);
                    x = xb;
                    for (int iy = iy0 + 1; iy < iy1; iy++) {
                        xb = x + dx_dy;
                        analytic_add_row_seg(grid + (size_t)(iy - sy0) * (size_t)stride,
                                             w, x, xb, dir);
                        x = xb;
                    }
                    float dy1 = ey1 - (float)iy1;
                    analytic_add_row_seg(grid + (size_t)(iy1 - sy0) * (size_t)stride,
                                         w, x, x_end, dir * dy1);
                }
            }
        }

        /* Prefix sum + composite each row in [sy0, sy1) */
        for (int r_i = 0; r_i < sh; r_i++) {
            int py = sy0 + r_i;
            const float *row = grid + (size_t)r_i * (size_t)stride;
            size_t row_off = (size_t)py * (size_t)w;
            const uint8_t *cm_row = t->clip_mask ? &t->clip_mask[row_off] : NULL;
            float acc = 0.0f;
            if (fast_u8) {
                uint8_t *dst_row = &t->surf->rgba8_direct[row_off * 4u];
                for (int px = 0; px < w; px++) {
                    acc += row[px];
                    float cov;
                    if (t->even_odd) {
                        float m = fabsf(acc - 2.0f * roundf(acc * 0.5f));
                        cov = m > 1.0f ? 1.0f : m;
                    } else {
                        float m = fabsf(acc);
                        cov = m > 1.0f ? 1.0f : m;
                    }
                    if (cov <= 1e-6f) continue;
                    if (cm_row && !cm_row[px]) continue;
                    uint8_t *dst = dst_row + (size_t)px * 4u;
                    if (cov >= 0.9999f && is_opaque) {
                        dst[0] = full_r; dst[1] = full_g; dst[2] = full_b; dst[3] = 255u;
                    } else {
                        composite_straight_px_u8(dst, t->r, t->g, t->b, ta * cov, BP_BM_NORMAL);
                    }
                }
            } else {
                for (int px = 0; px < w; px++) {
                    acc += row[px];
                    float cov;
                    if (t->even_odd) {
                        float m = fabsf(acc - 2.0f * roundf(acc * 0.5f));
                        cov = m > 1.0f ? 1.0f : m;
                    } else {
                        float m = fabsf(acc);
                        cov = m > 1.0f ? 1.0f : m;
                    }
                    if (cov <= 1e-6f) continue;
                    if (cm_row && !cm_row[px]) continue;
                    size_t idx = row_off + (size_t)px;
                    if (!t->surf->premul && t->surf->rgba) {
                        composite_straight_px(&t->surf->rgba[idx * 4],
                                              t->r, t->g, t->b, ta * cov, t->bm);
                    } else if (!t->surf->premul && t->surf->rgba8_direct) {
                        composite_straight_px_u8(&t->surf->rgba8_direct[idx * 4],
                                                 t->r, t->g, t->b, ta * cov, t->bm);
                    } else {
                        bp_composite_pixel(t->surf, (int)idx,
                                           t->r, t->g, t->b, ta * cov, t->bm);
                    }
                }
            }
        }
    }
    free(grid);
    return NULL;
}

static bool try_fast_analytic_fill(const bp_path *path, bp_mat ctm, bool even_odd,
                                   float r, float g, float b, float a, bp_blend_mode bm,
                                   const uint8_t *clip_mask, int band_min_y, int band_max_y,
                                   bp_surface *surf, int num_threads) {
    if (path->pt_len < 8192 || path->sub_len <= 0) return false;
    /* Cap edge buffer allocation under tight memory / huge vertex counts */
    size_t max_edges = (size_t)path->pt_len;
    if (max_edges > 32000000u) return false;
    bp_edge *edges_all = (bp_edge *)malloc(max_edges * sizeof(bp_edge));
    if (!edges_all) return false;

    int nt = num_threads > 1 ? num_threads : 1;
    if (nt > 64) nt = 64;

    analytic_extract_task etasks[64];
    int nchunks = 0;
    if (nt == 1 || path->sub_len < 2) {
        etasks[0] = (analytic_extract_task){
            path, ctm, 0, path->sub_len, (float)band_min_y, (float)band_max_y,
            edges_all, 0, (float)band_max_y, (float)band_min_y
        };
        analytic_extract_worker(&etasks[0]);
        nchunks = 1;
    } else {
        int cur_si = 0;
        for (int t = 0; t < nt && cur_si < path->sub_len; t++) {
            int si0 = cur_si;
            int target_pt = (int)(((int64_t)path->pt_len * (t + 1)) / nt);
            if (t == nt - 1) {
                cur_si = path->sub_len;
            } else {
                while (cur_si < path->sub_len && path->subs[cur_si].start < target_pt) cur_si++;
                if (cur_si == si0) cur_si++;
            }
            etasks[nchunks++] = (analytic_extract_task){
                path, ctm, si0, cur_si, (float)band_min_y, (float)band_max_y,
                edges_all + path->subs[si0].start, 0, (float)band_max_y, (float)band_min_y
            };
        }
        bp_pool_run_range(nchunks, analytic_extract_worker, etasks, sizeof(etasks[0]));
    }

    int total_ne = 0;
    float gmin = (float)band_max_y, gmax = (float)band_min_y;
    for (int i = 0; i < nchunks; i++) {
        total_ne += etasks[i].count;
        if (etasks[i].count > 0) {
            if (etasks[i].ymin < gmin) gmin = etasks[i].ymin;
            if (etasks[i].ymax > gmax) gmax = etasks[i].ymax;
        }
    }
    if (total_ne == 0 || gmin >= gmax) {
        free(edges_all);
        return true;
    }

    int y0 = (int)floorf(gmin);
    int y1 = (int)ceilf(gmax);
    if (y0 < band_min_y) y0 = band_min_y;
    if (y1 > band_max_y) y1 = band_max_y;
    if (y0 >= y1) {
        free(edges_all);
        return true;
    }

    int bh = y1 - y0;
    int nt_r = nt;
    if (bh < 32) nt_r = 1;
    if (nt_r > bh) nt_r = bh;

    if (nt_r == 1) {
        analytic_rast_task rt = {
            etasks, nchunks, y0, y1, surf->w, even_odd, surf, clip_mask, r, g, b, a, bm
        };
        analytic_rast_worker(&rt);
    } else {
        analytic_rast_task rtasks[64];
        for (int i = 0; i < nt_r; i++) {
            int ty0 = y0 + (int)((int64_t)bh * i / nt_r);
            int ty1 = y0 + (int)((int64_t)bh * (i + 1) / nt_r);
            rtasks[i] = (analytic_rast_task){
                etasks, nchunks, ty0, ty1, surf->w, even_odd, surf, clip_mask, r, g, b, a, bm
            };
        }
        bp_pool_run_range(nt_r, analytic_rast_worker, rtasks, sizeof(rtasks[0]));
    }

    free(edges_all);
    return true;
}

void bp_rast_fill_path_clipped(const bp_path *path, bp_mat ctm, bool even_odd,
                               float r, float g, float b, float a, bp_blend_mode bm,
                               const uint8_t *clip_mask, int band_min_y, int band_max_y,
                               bp_surface *surf, int num_threads) {
    if (!path || path->sub_len == 0 || !surf || (!surf->rgba && !surf->rgba8_direct) ||
        surf->w <= 0 || surf->h <= 0 || a <= 1e-7f) {
        return;
    }
    if (band_min_y < 0) band_min_y = 0;
    if (band_max_y > surf->h) band_max_y = surf->h;
    if (band_min_y >= band_max_y) return;
    if (surf->pending_bg && surf->rgba8_direct && !surf->rgba && !surf->rgba16 && !surf->premul &&
        !clip_mask && bm == BP_BM_NORMAL && a >= 1.0f - 1e-6f &&
        band_min_y == 0 && band_max_y == surf->h && path->sub_len == 1) {
        int np = BP_SUB_COUNT(&path->subs[0]);
        if (np == 4 || np == 5) {
            double vx[5], vy[5];
            for (int pi = 0; pi < np; pi++) {
                bp_pt sp = path->pts[path->subs[0].start + pi];
                bp_mat_apply(ctm, sp.x, sp.y, &vx[pi], &vy[pi]);
            }
            if (np == 5 && fabs(vx[4] - vx[0]) < 1e-6 && fabs(vy[4] - vy[0]) < 1e-6) np = 4;
            if (np == 4) {
                bool e0h = fabs(vy[0] - vy[1]) < 1e-6;
                bool e0v = fabs(vx[0] - vx[1]) < 1e-6;
                bool rect_ok = (e0h && fabs(vx[1] - vx[2]) < 1e-6 && fabs(vy[2] - vy[3]) < 1e-6 && fabs(vx[3] - vx[0]) < 1e-6) ||
                               (e0v && fabs(vy[1] - vy[2]) < 1e-6 && fabs(vx[2] - vx[3]) < 1e-6 && fabs(vy[3] - vy[0]) < 1e-6);
                if (rect_ok) {
                    double rx0 = vx[0] < vx[2] ? vx[0] : vx[2];
                    double rx1 = vx[0] > vx[2] ? vx[0] : vx[2];
                    double ry0 = vy[0] < vy[2] ? vy[0] : vy[2];
                    double ry1 = vy[0] > vy[2] ? vy[0] : vy[2];
                    if (rx0 <= 0.0 && ry0 <= 0.0 && rx1 >= (double)surf->w && ry1 >= (double)surf->h) {
                        uint8_t br = bp_f32_to_u8(r), bg = bp_f32_to_u8(g), bb = bp_f32_to_u8(b);
                        surf->pending_bg_px = (uint32_t)br | ((uint32_t)bg << 8) | ((uint32_t)bb << 16) | 0xFF000000u;
                        return;
                    }
                }
            }
        }
    }
    bp_surface_ensure_bg(surf);
    if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);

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
    if (try_fast_thin_fill(path, ctm, even_odd, r, g, b, a, bm, clip_mask, surf, num_threads)) {
        return;
    }

    /* Fast Path 3: parallel analytical cell rasterizer for large paths */
    if (try_fast_analytic_fill(path, ctm, even_odd, r, g, b, a, bm, clip_mask,
                               band_min_y, band_max_y, surf, num_threads)) {
        return;
    }

    /* Standard Path: analytical 4x scanline AA winding rasterizer.
     * For massive paths on low-core/low-RAM systems, extract & scanline-fill in
     * horizontal bands so peak edge memory stays O(N / n_bands) instead of O(N). */
    int total_h = band_max_y - band_min_y;
    int n_edge_bands = 1;
    if (path->pt_len >= 200000 && total_h >= 256 && num_threads <= 2) {
        n_edge_bands = (path->pt_len >= 400000) ? 8 : 4;
    }

    bp_edge edge_stk[256];
    for (int eb = 0; eb < n_edge_bands; eb++) {
        int clip_y0 = band_min_y + (total_h * eb) / n_edge_bands;
        int clip_y1 = band_min_y + (total_h * (eb + 1)) / n_edge_bands;
        int ne = 0, y0 = 0, y1 = 0;
        int *left_w = NULL;
        bool edge_heap = false;
        bp_edge *edges = build_clipped_edges_band(path, ctm, surf->w, clip_y0, clip_y1,
                                                  &ne, &y0, &y1, &left_w, edge_stk, 256, &edge_heap);
        if ((!edges && !left_w) || y0 >= y1) {
            if (edge_heap) free(edges);
            free(left_w);
            continue;
        }

        int bh = y1 - y0;
        int nt = num_threads > 1 ? num_threads : 1;
        if (bh < 32) nt = 1;
        else if (ne <= 256) {
            /* Medium paths gain from one helper, but waking the whole pool
             * costs more than their raster work. */
            if (nt > 2) nt = 2;
        }
        if (nt > bh) nt = bh;
        if (nt > 64) nt = 64;

        if (nt == 1) {
            scanline_fill_task t = {
                edges, ne, left_w, clip_y0, even_odd, y0, y1, surf->w,
                surf, clip_mask, NULL, r, g, b, a, bm
            };
            scanline_fill_worker(&t);
        } else {
            scanline_fill_task tasks[64];
            for (int i = 0; i < nt; i++) {
                int ty0 = y0 + (int)((int64_t)bh * i / nt);
                int ty1 = y0 + (int)((int64_t)bh * (i + 1) / nt);
                tasks[i] = (scanline_fill_task){
                    edges, ne, left_w, clip_y0, even_odd, ty0, ty1, surf->w,
                    surf, clip_mask, NULL, r, g, b, a, bm
                };
            }
            bp_pool_run_range(nt, scanline_fill_worker, tasks, sizeof(tasks[0]));
        }

        if (edge_heap) free(edges);
        free(left_w);
    }
}

void bp_rast_fill_path(const bp_path *path, bp_mat ctm, bool even_odd,
                       float r, float g, float b, float a, bp_blend_mode bm,
                       const uint8_t *clip_mask, bp_surface *surf, int num_threads) {
    bp_rast_fill_path_clipped(path, ctm, even_odd, r, g, b, a, bm,
                              clip_mask, 0, surf ? surf->h : 0, surf, num_threads);
}

/* A single span per subsample needs no width-sized coverage buffer.
 * Evaluate only the uncertain pixels between the union and intersection
 * of the four spans. Keep the same float additions as scanline_fill_worker. */
static inline bool clip_contains_px(const double l[4], const double r[4], int x) {
    /* Sum the four float-rounded sample overlaps exactly in double first.
     * The step-by-step float sum differs from that total by well under 1e-5,
     * so only values right at the 2.0 threshold need the stored float sum. */
    double exact = 0.0;
    for (int k = 0; k < 4; k++) {
        double a = l[k] > x ? l[k] : x;
        double b = r[k] < x + 1 ? r[k] : x + 1;
        if (b > a) exact += (double)(float)(b - a);
    }
    if (exact > 2.00002) return true;
    if (exact < 1.99998) return false;
    /* The reference stores the sum after each sample, even under fast-math. */
    volatile float sum = 0;
    for (int k = 0; k < 4; k++) {
        double a = l[k] > x ? l[k] : x;
        double b = r[k] < x + 1 ? r[k] : x + 1;
        if (b > a) sum += (float)(b - a);
    }
    return sum >= 2.0f;
}

static void clip_retire(uint8_t *mask, uint8_t *dst, int lo, int hi, const uint8_t *prev) {
    if (lo >= hi) return;
    if (prev) for (int i = lo; i < hi; i++) {
        if (mask[i]) memcpy(dst + (size_t)i * 4, prev, 4);
    }
    memset(mask + lo, 0, (size_t)(hi - lo));
}

static bool clip_row_general(const bp_edge *edges, const int *active, int n, const int *left,
                             int w, int y, bool even_odd, int a, int b,
                             int *out_lo, int *out_hi) {
    double l[4], r[4], outer_l = b, outer_r = a, inner_l = a, inner_r = b;
    for (int k = 0; k < 4; k++) {
        double ys = y + 0.125 + k * 0.25;
        int wind = left ? left[4*y + k] : 0;
        double x[2]; int dir[2], hits = 0;
        for (int j = 0; j < n; j++) {
            const bp_edge *e = &edges[active[j]];
            if (e->ymin > ys || ys >= bp_edge_ymax(e)) continue;
            double ex = e->x0 + (ys - e->ymin) * e->dx_dy;
            if (ex <= 0) wind += bp_edge_dir(e);
            else if (ex < w) {
                if (hits == 2) return false;
                x[hits] = (float)ex; /* Match bp_act_x precision. */
                dir[hits++] = bp_edge_dir(e);
            }
        }
        bool inside = even_odd ? (wind & 1) : wind != 0;
        if (hits == 2) {
            if (inside || dir[0] == dir[1]) return false;
            l[k] = fmin(x[0], x[1]); r[k] = fmax(x[0], x[1]);
        } else if (hits == 1) {
            if (inside && !even_odd && wind + dir[0] != 0) return false;
            l[k] = inside ? 0 : x[0]; r[k] = inside ? x[0] : w;
        } else {
            l[k] = 0; r[k] = inside ? w : 0;
        }
        if (r[k] > l[k]) {
            outer_l = fmin(outer_l, l[k]); outer_r = fmax(outer_r, r[k]);
        }
        inner_l = fmax(inner_l, l[k]); inner_r = fmin(inner_r, r[k]);
    }
    if (inner_l <= a && inner_r >= b) { *out_lo = a; *out_hi = b; return true; }
    int lo = (int)outer_l, hi = (int)ceil(outer_r);
    if (lo < a) lo = a;
    if (hi > b) hi = b;
    if (hi <= lo) { *out_lo = a; *out_hi = a; return true; }
    while (lo < hi && !clip_contains_px(l, r, lo)) lo++;
    while (hi > lo && !clip_contains_px(l, r, hi-1)) hi--;
    if (ceil(inner_l) >= floor(inner_r)) {
        for (int i = lo+1; i < hi-1; i++) if (!clip_contains_px(l, r, i)) return false;
    }
    *out_lo = lo; *out_hi = hi;
    return true;
}

/* Exact per-row semantics of the original shrink step (linear fast path then
 * general four-subsample path). Used for rows where the linear run test does
 * not hold; the caller guarantees active[] holds every edge active at y. */

/* Fast general-row evaluation for the common simple case: at each of the four
 * sub-scanlines every crossing lies strictly inside the clip box, there are
 * exactly two crossings with opposite directions, and none sits left of x=0
 * (so the winding at x=0 is zero). Produces the exact same l[]/r[] spans and
 * span decisions as clip_row_general; returns false to request the fully
 * general path whenever any sub-scanline deviates. */
static bool clip_row_fastgen(const bp_edge *edges, const int *active, int n,
                             int w, int y, int a, int b,
                             int *out_lo, int *out_hi) {
    double l[4], r[4];
    double dw = (double)w;
#if defined(__ARM_NEON) || defined(__aarch64__)
    /* Four subsample scanlines evaluated together against every active edge:
     * the common simple-span case needs two interior crossings with opposite
     * directions per scanline; anything else falls back to the general row. */
    {
        double ysa[2] = { (double)y + 0.125, (double)y + 0.375 };
        double ysb[2] = { (double)y + 0.625, (double)y + 0.875 };
        float64x2_t ys01 = vld1q_f64(ysa), ys23 = vld1q_f64(ysb);
        float64x2_t zero = vdupq_n_f64(0.0), wv = vdupq_n_f64(dw);
        float64x2_t pov = vdupq_n_f64(INFINITY), nov = vdupq_n_f64(-INFINITY);
        float64x2_t xmin01 = pov, xmin23 = pov, xmax01 = nov, xmax23 = nov;
        float64x2_t cnt01 = zero, cnt23 = zero, dsum01 = zero, dsum23 = zero;
        float64x2_t onev = vdupq_n_f64(1.0);
        uint64x2_t bad01 = vdupq_n_u64(0), bad23 = vdupq_n_u64(0);
        for (int j = 0; j < n; j++) {
            const bp_edge *e = &edges[active[j]];
            float64x2_t x0 = vdupq_n_f64((double)e->x0);
            float64x2_t dx = vdupq_n_f64((double)e->dx_dy);
            float64x2_t ym = vdupq_n_f64((double)e->ymin);
            float64x2_t ymaxv = vdupq_n_f64(bp_edge_ymax(e));
            float64x2_t ex01 = vfmaq_f64(x0, vsubq_f64(ys01, ym), dx);
            float64x2_t ex23 = vfmaq_f64(x0, vsubq_f64(ys23, ym), dx);
            uint64x2_t ok01 = vandq_u64(vcleq_f64(ym, ys01), vcltq_f64(ys01, ymaxv));
            uint64x2_t ok23 = vandq_u64(vcleq_f64(ym, ys23), vcltq_f64(ys23, ymaxv));
            uint64x2_t out01 = vorrq_u64(vcleq_f64(ex01, zero), vcgeq_f64(ex01, wv));
            uint64x2_t out23 = vorrq_u64(vcleq_f64(ex23, zero), vcgeq_f64(ex23, wv));
            bad01 = vorrq_u64(bad01, vandq_u64(ok01, out01));
            bad23 = vorrq_u64(bad23, vandq_u64(ok23, out23));
            xmin01 = vminq_f64(xmin01, vbslq_f64(ok01, ex01, pov));
            xmin23 = vminq_f64(xmin23, vbslq_f64(ok23, ex23, pov));
            xmax01 = vmaxq_f64(xmax01, vbslq_f64(ok01, ex01, nov));
            xmax23 = vmaxq_f64(xmax23, vbslq_f64(ok23, ex23, nov));
            cnt01 = vaddq_f64(cnt01, vbslq_f64(ok01, onev, zero));
            cnt23 = vaddq_f64(cnt23, vbslq_f64(ok23, onev, zero));
            float64x2_t dv = vdupq_n_f64((double)bp_edge_dir(e));
            dsum01 = vaddq_f64(dsum01, vbslq_f64(ok01, dv, zero));
            dsum23 = vaddq_f64(dsum23, vbslq_f64(ok23, dv, zero));
        }
        uint64x2_t bad = vorrq_u64(bad01, bad23);
        if (vgetq_lane_u64(bad, 0) | vgetq_lane_u64(bad, 1)) return false;
        if (vgetq_lane_f64(cnt01, 0) != 2.0 || vgetq_lane_f64(cnt01, 1) != 2.0 ||
            vgetq_lane_f64(cnt23, 0) != 2.0 || vgetq_lane_f64(cnt23, 1) != 2.0) return false;
        if (vgetq_lane_f64(dsum01, 0) != 0.0 || vgetq_lane_f64(dsum01, 1) != 0.0 ||
            vgetq_lane_f64(dsum23, 0) != 0.0 || vgetq_lane_f64(dsum23, 1) != 0.0) return false;
        float lf[4], rf[4];
        vst1q_f32(lf, vcombine_f32(vcvt_f32_f64(xmin01), vcvt_f32_f64(xmin23)));
        vst1q_f32(rf, vcombine_f32(vcvt_f32_f64(xmax01), vcvt_f32_f64(xmax23)));
        for (int k = 0; k < 4; k++) { l[k] = lf[k]; r[k] = rf[k]; }
    }
#else
    for (int k = 0; k < 4; k++) {
        double ys = y + 0.125 + k * 0.25;
        int hits = 0;
        double x0 = 0.0, x1 = 0.0;
        int d0 = 0, d1 = 0;
        for (int j = 0; j < n; j++) {
            const bp_edge *e = &edges[active[j]];
            if (e->ymin > ys || ys >= bp_edge_ymax(e)) continue;
            double ex = e->x0 + (ys - e->ymin) * e->dx_dy;
            if (!(ex > 0.0) || !(ex < dw)) return false;
            if (hits == 2) return false;
            if (hits == 0) { x0 = (float)ex; d0 = bp_edge_dir(e); }
            else { x1 = (float)ex; d1 = bp_edge_dir(e); }
            hits++;
        }
        if (hits != 2 || d0 == d1) return false;
        l[k] = fmin(x0, x1);
        r[k] = fmax(x0, x1);
    }
#endif
    double outer_l = b, outer_r = a, inner_l = a, inner_r = b;
    for (int k = 0; k < 4; k++) {
        if (r[k] > l[k]) {
            outer_l = fmin(outer_l, l[k]);
            outer_r = fmax(outer_r, r[k]);
        }
        inner_l = fmax(inner_l, l[k]);
        inner_r = fmin(inner_r, r[k]);
    }
    if (inner_l <= a && inner_r >= b) { *out_lo = a; *out_hi = b; return true; }
    int lo = (int)outer_l, hi = (int)ceil(outer_r);
    if (lo < a) lo = a;
    if (hi > b) hi = b;
    if (hi <= lo) { *out_lo = a; *out_hi = a; return true; }
    while (lo < hi && !clip_contains_px(l, r, lo)) lo++;
    while (hi > lo && !clip_contains_px(l, r, hi - 1)) hi--;
    if (ceil(inner_l) >= floor(inner_r)) {
        for (int i = lo + 1; i < hi - 1; i++) {
            if (!clip_contains_px(l, r, i)) return false;
        }
    }
    *out_lo = lo; *out_hi = hi;
    return true;
}

static bool clip_row_orig(const bp_edge *edges, const int *active, int n, const int *left,
                          int w, int y, bool even_odd, int a, int b,
                          int *out_lo, int *out_hi) {
    if (n == 2 && !left) {
        const bp_edge *p = &edges[active[0]], *q = &edges[active[1]];
        if (p->ymin <= y + 0.125 && q->ymin <= y + 0.125 &&
            bp_edge_ymax(p) > y + 0.875 && bp_edge_ymax(q) > y + 0.875 &&
            bp_edge_dir(p) != bp_edge_dir(q)) {
            double px = p->x0 + (y + 0.125 - p->ymin) * p->dx_dy;
            double qx = q->x0 + (y + 0.125 - q->ymin) * q->dx_dy;
            if (px > qx) {
                const bp_edge *tmp = p; p = q; q = tmp;
                double t = px; px = qx; qx = t;
            }
            double end_p = p->x0 + (y + 0.875 - p->ymin) * p->dx_dy;
            double end_q = q->x0 + (y + 0.875 - q->ymin) * q->dx_dy;
            if (px <= a && qx >= b && end_p <= a && end_q >= b) { *out_lo = a; *out_hi = b; return true; }
            if (fmax(px, end_p) <= a + 1 && fmin(qx, end_q) >= b - 1 && b - a >= 3) {
                double l[4], r[4];
                for (int k = 0; k < 4; k++) {
                    double ys = y + 0.125 + k * 0.25;
                    l[k] = (float)(p->x0 + (ys - p->ymin) * p->dx_dy);
                    r[k] = (float)(q->x0 + (ys - q->ymin) * q->dx_dy);
                }
                int nlo = a, nhi = b;
                if (!clip_contains_px(l, r, a)) nlo = a + 1;
                if (!clip_contains_px(l, r, b - 1)) nhi = b - 1;
                *out_lo = nlo; *out_hi = nhi;
                return true;
            }
        }
    }
    if (!left && n <= 8 && clip_row_fastgen(edges, active, n, w, y, a, b, out_lo, out_hi)) {
        return true;
    }
    return clip_row_general(edges, active, n, left, w, y, even_odd, a, b, out_lo, out_hi);
}

#if defined(__ARM_NEON) || defined(__aarch64__)
/* Evaluate an edge's x at four consecutive rows (yy..yy+3) plus `off`,
 * returning the two double pairs and their float32x4 casts. */
static inline void clip_eval_edge4(const bp_edge *e, int yy, double off,
                                   float64x2_t *d01, float64x2_t *d23) {
    float64x2_t x0 = vdupq_n_f64((double)e->x0);
    float64x2_t dx = vdupq_n_f64((double)e->dx_dy);
    float64x2_t ym = vdupq_n_f64((double)e->ymin);
    double ys01[2] = { (double)yy + off, (double)yy + 1.0 + off };
    double ys23[2] = { (double)yy + 2.0 + off, (double)yy + 3.0 + off };
    float64x2_t y01 = vsubq_f64(vld1q_f64(ys01), ym);
    float64x2_t y23 = vsubq_f64(vld1q_f64(ys23), ym);
    *d01 = vfmaq_f64(x0, y01, dx);
    *d23 = vfmaq_f64(x0, y23, dx);
}

static inline int clip_bad64(uint64x2_t m) {
    return (int)((vgetq_lane_u64(m, 0) | vgetq_lane_u64(m, 1)) != 0);
}

/* Four consecutive rows under the two-edge linear fast path. Decides whether
 * each row's span shrinks by a pixel at either end. Returns false (and stores
 * nothing) unless every row is away from the thresholds, in which case the
 * caller runs the exact scalar code for those rows. */
static bool clip_rows_heavy4_neon(const bp_clip_row *rows, int yy,
                                  const bp_edge *L, const bp_edge *Rt, int *out) {
    int32x4x2_t ab = vld2q_s32((const int32_t *)(rows + yy));
    int32x4_t alo = ab.val[0], bhi = ab.val[1];
    if (vminvq_u32(vcgtq_s32(bhi, alo)) != 0xFFFFFFFFu) return false;
    float64x2_t px01, px23, ep01, ep23, qx01, qx23, eq01, eq23;
    clip_eval_edge4(L, yy, 0.125, &px01, &px23);
    clip_eval_edge4(L, yy, 0.875, &ep01, &ep23);
    clip_eval_edge4(Rt, yy, 0.125, &qx01, &qx23);
    clip_eval_edge4(Rt, yy, 0.875, &eq01, &eq23);
    float64x2_t a01 = vcvtq_f64_s64(vmovl_s32(vget_low_s32(alo)));
    float64x2_t a23 = vcvtq_f64_s64(vmovl_s32(vget_high_s32(alo)));
    float64x2_t b01 = vcvtq_f64_s64(vmovl_s32(vget_low_s32(bhi)));
    float64x2_t b23 = vcvtq_f64_s64(vmovl_s32(vget_high_s32(bhi)));
    float64x2_t one = vdupq_n_f64(1.0);
    float64x2_t eps = vdupq_n_f64(1e-9);
    float64x2_t three = vdupq_n_f64(3.0);
    float64x2_t d1_01 = vsubq_f64(vaddq_f64(a01, one), vmaxq_f64(px01, ep01));
    float64x2_t d1_23 = vsubq_f64(vaddq_f64(a23, one), vmaxq_f64(px23, ep23));
    float64x2_t d2_01 = vsubq_f64(vminq_f64(qx01, eq01), vsubq_f64(b01, one));
    float64x2_t d2_23 = vsubq_f64(vminq_f64(qx23, eq23), vsubq_f64(b23, one));
    float64x2_t d3_01 = vsubq_f64(vsubq_f64(b01, a01), three);
    float64x2_t d3_23 = vsubq_f64(vsubq_f64(b23, a23), three);
    uint64x2_t bad = vorrq_u64(vcltq_f64(d1_01, eps), vcltq_f64(d1_23, eps));
    bad = vorrq_u64(bad, vorrq_u64(vcltq_f64(d2_01, eps), vcltq_f64(d2_23, eps)));
    bad = vorrq_u64(bad, vorrq_u64(vcltq_f64(d3_01, vdupq_n_f64(0.0)), vcltq_f64(d3_23, vdupq_n_f64(0.0))));
    if (clip_bad64(bad)) return false;
    float32x4_t l0 = vcombine_f32(vcvt_f32_f64(px01), vcvt_f32_f64(px23));
    float32x4_t l3 = vcombine_f32(vcvt_f32_f64(ep01), vcvt_f32_f64(ep23));
    float32x4_t r0 = vcombine_f32(vcvt_f32_f64(qx01), vcvt_f32_f64(qx23));
    float32x4_t r3 = vcombine_f32(vcvt_f32_f64(eq01), vcvt_f32_f64(eq23));
    float64x2_t t01, t23;
    clip_eval_edge4(L, yy, 0.375, &t01, &t23);
    float32x4_t l1 = vcombine_f32(vcvt_f32_f64(t01), vcvt_f32_f64(t23));
    clip_eval_edge4(L, yy, 0.625, &t01, &t23);
    float32x4_t l2 = vcombine_f32(vcvt_f32_f64(t01), vcvt_f32_f64(t23));
    clip_eval_edge4(Rt, yy, 0.375, &t01, &t23);
    float32x4_t r1 = vcombine_f32(vcvt_f32_f64(t01), vcvt_f32_f64(t23));
    clip_eval_edge4(Rt, yy, 0.625, &t01, &t23);
    float32x4_t r2 = vcombine_f32(vcvt_f32_f64(t01), vcvt_f32_f64(t23));
    float32x4_t af = vcvtq_f32_s32(alo), bf = vcvtq_f32_s32(bhi);
    float32x4_t ones = vdupq_n_f32(1.0f), zeros = vdupq_n_f32(0.0f), two = vdupq_n_f32(2.0f);
    float32x4_t a1 = vaddq_f32(af, ones);
    float32x4_t sa = vmaxq_f32(vsubq_f32(a1, vmaxq_f32(l0, af)), zeros);
    sa = vaddq_f32(sa, vmaxq_f32(vsubq_f32(a1, vmaxq_f32(l1, af)), zeros));
    sa = vaddq_f32(sa, vmaxq_f32(vsubq_f32(a1, vmaxq_f32(l2, af)), zeros));
    sa = vaddq_f32(sa, vmaxq_f32(vsubq_f32(a1, vmaxq_f32(l3, af)), zeros));
    float32x4_t bm1 = vsubq_f32(bf, ones);
    float32x4_t sb = vmaxq_f32(vsubq_f32(vminq_f32(r0, bf), bm1), zeros);
    sb = vaddq_f32(sb, vmaxq_f32(vsubq_f32(vminq_f32(r1, bf), bm1), zeros));
    sb = vaddq_f32(sb, vmaxq_f32(vsubq_f32(vminq_f32(r2, bf), bm1), zeros));
    sb = vaddq_f32(sb, vmaxq_f32(vsubq_f32(vminq_f32(r3, bf), bm1), zeros));
    float32x4_t meps = vdupq_n_f32(2e-3f);
    uint32x4_t near = vorrq_u32(vcltq_f32(vabsq_f32(vsubq_f32(sa, two)), meps),
                                vcltq_f32(vabsq_f32(vsubq_f32(sb, two)), meps));
    if ((vgetq_lane_u32(near, 0) | vgetq_lane_u32(near, 1) |
         vgetq_lane_u32(near, 2) | vgetq_lane_u32(near, 3)) != 0) return false;
    int32x4_t inca = vreinterpretq_s32_u32(vandq_u32(vcltq_f32(sa, two), vdupq_n_u32(1u)));
    int32x4_t incb = vreinterpretq_s32_u32(vandq_u32(vcltq_f32(sb, two), vdupq_n_u32(1u)));
    int32x4_t nlo = vaddq_s32(alo, inca);
    int32x4_t nhi = vsubq_s32(bhi, incb);
    vst1q_s32(out, nlo);
    vst1q_s32(out + 4, nhi);
    return true;
}
#else
static bool clip_rows_heavy4_neon(const bp_clip_row *rows, int yy,
                                  const bp_edge *L, const bp_edge *Rt, int *out) {
    (void)rows; (void)yy; (void)L; (void)Rt; (void)out;
    return false;
}
#endif

bool bp_clip_shrink(const bp_path *path, bp_mat ctm, bool even_odd, uint8_t *mask,
                    bp_surface *surf, bp_clip_row *rows, const uint8_t *previous,
                    int *act_y0, int *act_y1) {
    int w = surf->w, h = surf->h, ne = 0, y0 = 0, y1 = 0, *left = NULL;
    /* Retiring pixels with `previous` writes rgba8_direct; a deferred page
       background must be materialized first or those writes are overwritten
       by the later backfill. */
    if (previous) bp_surface_ensure_bg(surf);
    int A0 = *act_y0, A1 = *act_y1;
    if (A0 < 0) A0 = 0;
    if (A1 > h) A1 = h;
    /* An already empty clip is the intersection of nothing: intersecting it
     * with any further path stays empty and the mask is already all zero. */
    if (A0 >= A1) { *act_y0 = 0; *act_y1 = 0; return true; }
    /* Per-thread scratch for the common moderate-sized clip path avoids a
     * malloc/free pair per clip; larger paths still allocate on the heap. */
    static _Thread_local bp_edge clip_scratch_edges[512];
    bool edges_heap = false;
    bp_edge *edges = build_clipped_edges_band(path, ctm, w, 0, h, &ne, &y0, &y1, &left,
                                              clip_scratch_edges, 512, &edges_heap);
    if (!edges && !left) return false;
    /* Changed rows are staged in a compact list (rows + h, two entries per row:
     * {y, new_lo}, {new_hi, 0}) so an unsupported shape falls back without side
     * effects and unchanged rows are never rescanned. */
    bp_clip_row *dirty = rows + h;
    int ndirty = 0;
    int ei = 0, active[8], n = 0;
    int lo_y = y0 > A0 ? y0 : A0;
    int hi_y = y1 < A1 ? y1 : A1;
    /* Rows of the current clip outside the new path's vertical band become empty. */
    {
        int c0 = lo_y < A1 ? lo_y : A1;
        for (int yy = A0; yy < c0; yy++) {
            if (rows[yy].lo < rows[yy].hi) {
                dirty[2*ndirty] = (bp_clip_row){yy, rows[yy].lo};
                dirty[2*ndirty+1] = (bp_clip_row){rows[yy].lo, 0};
                ndirty++;
            }
        }
    }
    int y = lo_y;
    while (y < hi_y) {
        int keep = 0;
        for (int j = 0; j < n; j++) if (bp_edge_ymax(&edges[active[j]]) > y) active[keep++] = active[j];
        n = keep;
        while (ei < ne && edges[ei].ymin < y + 1) {
            if (bp_edge_ymax(&edges[ei]) > y) {
                if (n == 8) goto fallback;
                active[n++] = ei;
            }
            ei++;
        }
        /* Number of consecutive rows over which the active edge set is unchanged. */
        int R = hi_y - y;
        if (ei < ne) {
            double t = edges[ei].ymin;
            int ya = t >= (double)hi_y ? hi_y : (int)floor(t);
            if (ya > y) { int r = ya - y; if (r < R) R = r; }
        }
        for (int j = 0; j < n; j++) {
            double ym = bp_edge_ymax(&edges[active[j]]);
            int yr = ym >= (double)hi_y ? hi_y : (int)ceil(ym);
            if (yr > y) { int r = yr - y; if (r < R) R = r; }
        }
        if (R < 1) R = 1;
        if (n == 2 && !left) {
            const bp_edge *pp = &edges[active[0]], *qq = &edges[active[1]];
            if (bp_edge_dir(pp) != bp_edge_dir(qq) &&
                pp->ymin <= y + 0.125 && qq->ymin <= y + 0.125 &&
                bp_edge_ymax(pp) > y + R - 0.125 && bp_edge_ymax(qq) > y + R - 0.125) {
                double yy_top = y + 0.125, yy_bot = y + R - 0.125;
                double px0 = pp->x0 + (yy_top - pp->ymin) * pp->dx_dy;
                double qx0 = qq->x0 + (yy_top - qq->ymin) * qq->dx_dy;
                double px1 = pp->x0 + (yy_bot - pp->ymin) * pp->dx_dy;
                double qx1 = qq->x0 + (yy_bot - qq->ymin) * qq->dx_dy;
                if (px0 != qx0 && px1 != qx1 && ((px0 < qx0) == (px1 < qx1))) {
                    const bp_edge *L = pp, *Rt = qq;
                    if (!(px0 < qx0)) { L = qq; Rt = pp; }
                    int yend = y + R;
                    int yy = y;
                    while (yy < yend) {
                        int blk = yend - yy;
                        if (blk > 16) blk = 16;
                        /* Linear left edge never reaches min_a and the right
                         * edge never falls below max_b across this block:
                         * every active row is contained, nothing changes. */
                        double plo = L->x0 + (yy + 0.125 - L->ymin) * L->dx_dy;
                        double phi = L->x0 + (yy + blk - 0.125 - L->ymin) * L->dx_dy;
                        double pmax = plo > phi ? plo : phi;
                        double qlo = Rt->x0 + (yy + 0.125 - Rt->ymin) * Rt->dx_dy;
                        double qhi = Rt->x0 + (yy + blk - 0.125 - Rt->ymin) * Rt->dx_dy;
                        double qmin = qlo < qhi ? qlo : qhi;
                        int min_a = 0x7fffffff, max_b = -0x7fffffff;
                        bool any = false;
                        for (int t = 0; t < blk; t++) {
                            int ta = rows[yy + t].lo, tb = rows[yy + t].hi;
                            if (ta >= tb) continue;
                            any = true;
                            if (ta < min_a) min_a = ta;
                            if (tb > max_b) max_b = tb;
                        }
                        if (!any) { yy += blk; continue; }
                        /* Covering every sample position (from first sample of
                         * min_a to last sample of max_b-1) forces every pixel
                         * of the interval to full coverage. */
                        if (pmax <= (double)min_a + 0.125 && qmin >= (double)max_b - 0.125) { yy += blk; continue; }
                        for (int t = 0; t < blk; ) {
                            if (t + 4 <= blk) {
                                int out4[8];
                                if (clip_rows_heavy4_neon(rows, yy + t, L, Rt, out4)) {
                                    for (int u = 0; u < 4; u++) {
                                        int y2 = yy + t + u;
                                        int a = rows[y2].lo, b = rows[y2].hi;
                                        int nlo = out4[u], nhi = out4[4 + u];
                                        if (nlo != a || nhi != b) {
                                            dirty[2*ndirty] = (bp_clip_row){y2, nlo};
                                            dirty[2*ndirty+1] = (bp_clip_row){nhi, 0};
                                            ndirty++;
                                        }
                                    }
                                    t += 4;
                                    continue;
                                }
                            }
                            int y2 = yy + t;
                            int a = rows[y2].lo, b = rows[y2].hi;
                            if (a < b) {
                                double yt = (double)y2 + 0.125, yb = (double)y2 + 0.875;
                                double l0 = (double)L->x0 + (yt - (double)L->ymin) * (double)L->dx_dy;
                                double l1 = (double)L->x0 + (yb - (double)L->ymin) * (double)L->dx_dy;
                                double r0 = (double)Rt->x0 + (yt - (double)Rt->ymin) * (double)Rt->dx_dy;
                                double r1 = (double)Rt->x0 + (yb - (double)Rt->ymin) * (double)Rt->dx_dy;
                                double lm = l0 > l1 ? l0 : l1, rm = r0 < r1 ? r0 : r1;
                                if (lm <= (double)a + 0.125 && rm >= (double)b - 0.125) { t++; continue; }
                                int nlo = a, nhi = b;
                                if (!clip_row_orig(edges, active, n, left, w, y2, even_odd, a, b, &nlo, &nhi)) goto fallback;
                                if (nlo != a || nhi != b) {
                                    dirty[2*ndirty] = (bp_clip_row){y2, nlo};
                                    dirty[2*ndirty+1] = (bp_clip_row){nhi, 0};
                                    ndirty++;
                                }
                            }
                            t++;
                        }
                        yy += blk;
                    }
                    y = yend;
                    continue;
                }
            }
        }
        for (int yy = y; yy < y + R; yy++) {
            int a = rows[yy].lo, b = rows[yy].hi;
            if (a >= b) continue;
            int nlo = a, nhi = b;
            if (!clip_row_orig(edges, active, n, left, w, yy, even_odd, a, b, &nlo, &nhi)) goto fallback;
            if (nlo != a || nhi != b) {
                dirty[2*ndirty] = (bp_clip_row){yy, nlo};
                dirty[2*ndirty+1] = (bp_clip_row){nhi, 0};
                ndirty++;
            }
        }
        y += R;
    }
    /* Rows below the new path's band become empty. */
    {
        int base = lo_y > A0 ? lo_y : A0;
        int t0 = hi_y > base ? hi_y : base;
        for (int yy = t0; yy < A1; yy++) {
            if (rows[yy].lo < rows[yy].hi) {
                dirty[2*ndirty] = (bp_clip_row){yy, rows[yy].lo};
                dirty[2*ndirty+1] = (bp_clip_row){rows[yy].lo, 0};
                ndirty++;
            }
        }
    }
    for (int i = 0; i < ndirty; i++) {
        int y2 = dirty[2*i].lo;
        int nlo = dirty[2*i].hi, nhi = dirty[2*i+1].lo;
        bp_clip_row old = rows[y2];
        size_t off = (size_t)y2 * w;
        clip_retire(mask + off, surf->rgba8_direct + 4*off, old.lo, nlo, previous);
        clip_retire(mask + off, surf->rgba8_direct + 4*off, nhi, old.hi, previous);
        rows[y2] = (bp_clip_row){nlo, nhi};
    }
    int nA0 = A0, nA1 = A1;
    while (nA0 < nA1 && rows[nA0].lo >= rows[nA0].hi) nA0++;
    while (nA1 > nA0 && rows[nA1-1].lo >= rows[nA1-1].hi) nA1--;
    *act_y0 = nA0; *act_y1 = nA1;
    if (edges_heap) free(edges);
    free(left); return true;
fallback:
    if (edges_heap) free(edges);
    free(left); return false;
}

/* ----------------------------------------------------------------------------
 * Antialiased clip runs.
 *
 * A sequence of path clips followed by opaque full-page paints can defer its
 * paints while the surviving region shrinks.  The binary mask above answers
 * "is the pixel mostly inside"; it loses the fractional boundary pixels that
 * an averaging rasterizer keeps.  Alongside it, retain the exact 4x4 sample
 * membership of each pixel.  Samples that leave the clip freeze at the
 * previous paint colour, and the final pixel is the average of all 16 samples.
 * ------------------------------------------------------------------------- */
typedef struct bp_clip_aa {
    int w, h, ay0, ay1;
    uint16_t *bits;      /* 16 sample bits per pixel; row-major */
    float *sum;          /* 3 floats per pixel: sum of frozen sample colours */
    uint8_t *bare;       /* per pixel: samples retired with nothing painted under them */
    int *lo, *hi;        /* rows that still have at least one live sample */
    uint8_t *rowstate;   /* per row: 0 pristine, 1 ledgered, 2 pristine row dropped whole */
    float color[3];      /* last paint applied to the live samples */
    bool have_color;
} bp_clip_aa;

bp_clip_aa *bp_clip_aa_create(int w, int h) {
    if (w <= 0 || h <= 0) return NULL;
    bp_clip_aa *aa = (bp_clip_aa *)calloc(1, sizeof(*aa));
    if (!aa) return NULL;
    size_t n = (size_t)w * (size_t)h;
    aa->w = w; aa->h = h; aa->ay0 = 0; aa->ay1 = h;
    aa->bits = (uint16_t *)malloc(n * sizeof(*aa->bits));
    aa->sum = (float *)calloc(n * 3u, sizeof(*aa->sum));
    aa->bare = (uint8_t *)calloc(n, sizeof(*aa->bare));
    aa->lo = (int *)malloc((size_t)h * sizeof(*aa->lo));
    aa->hi = (int *)malloc((size_t)h * sizeof(*aa->hi));
    aa->rowstate = (uint8_t *)calloc((size_t)h, sizeof(*aa->rowstate));
    if (!aa->bits || !aa->sum || !aa->bare || !aa->lo || !aa->hi || !aa->rowstate) {
        free(aa->bits); free(aa->sum); free(aa->bare); free(aa->lo); free(aa->hi);
        free(aa->rowstate);
        free(aa);
        return NULL;
    }
    for (size_t i = 0; i < n; i++) aa->bits[i] = 0xFFFFu;
    for (int y = 0; y < h; y++) { aa->lo[y] = 0; aa->hi[y] = w; }
    return aa;
}

bp_clip_aa *bp_clip_aa_create_from_mask(int w, int h, const uint8_t *mask) {
    if (!mask) return bp_clip_aa_create(w, h);
    if (w <= 0 || h <= 0) return NULL;
    bp_clip_aa *aa = (bp_clip_aa *)calloc(1, sizeof(*aa));
    if (!aa) return NULL;
    size_t n = (size_t)w * (size_t)h;
    aa->w = w; aa->h = h;
    aa->bits = (uint16_t *)calloc(n, sizeof(*aa->bits));
    aa->sum = (float *)calloc(n * 3u, sizeof(*aa->sum));
    aa->bare = (uint8_t *)calloc(n, sizeof(*aa->bare));
    aa->lo = (int *)malloc((size_t)h * sizeof(*aa->lo));
    aa->hi = (int *)malloc((size_t)h * sizeof(*aa->hi));
    aa->rowstate = (uint8_t *)calloc((size_t)h, sizeof(*aa->rowstate));
    if (!aa->bits || !aa->sum || !aa->bare || !aa->lo || !aa->hi || !aa->rowstate) {
        free(aa->bits); free(aa->sum); free(aa->bare); free(aa->lo); free(aa->hi);
        free(aa->rowstate);
        free(aa);
        return NULL;
    }
    int ay0 = h, ay1 = 0;
    for (int y = 0; y < h; y++) {
        const uint8_t *m = mask + (size_t)y * (size_t)w;
        int lo = 0;
        while (lo < w && m[lo] == 0) lo++;
        if (lo >= w) {
            aa->lo[y] = 0;
            aa->hi[y] = 0;
            aa->rowstate[y] = 2;
            continue;
        }
        int hi = w;
        while (hi > lo && m[hi - 1] == 0) hi--;
        aa->lo[y] = lo;
        aa->hi[y] = hi;
        aa->rowstate[y] = 1;
        uint16_t *b = aa->bits + (size_t)y * (size_t)w;
        for (int x = lo; x < hi; x++) b[x] = m[x] ? 0xFFFFu : 0u;
        if (y < ay0) ay0 = y;
        ay1 = y + 1;
    }
    aa->ay0 = ay0;
    aa->ay1 = ay1;
    return aa;
}

void bp_clip_aa_destroy(bp_clip_aa *aa) {
    if (!aa) return;
    free(aa->bits); free(aa->sum); free(aa->bare); free(aa->lo); free(aa->hi);
    free(aa->rowstate);
    free(aa);
}

void bp_clip_aa_set_color(bp_clip_aa *aa, const float color[3]) {
    if (!aa) return;
    aa->color[0] = color[0];
    aa->color[1] = color[1];
    aa->color[2] = color[2];
    aa->have_color = true;
}

bool bp_clip_aa_get_color(const bp_clip_aa *aa, float color[3]) {
    if (!aa || !aa->have_color) return false;
    color[0] = aa->color[0];
    color[1] = aa->color[1];
    color[2] = aa->color[2];
    return true;
}

void bp_clip_aa_init_rows(const bp_clip_aa *aa, bp_clip_row *rows, int *ay0, int *ay1) {
    if (!aa || !rows) return;
    int a0 = aa->ay0 < 0 ? 0 : aa->ay0;
    int a1 = aa->ay1 > aa->h ? aa->h : aa->ay1;
    for (int y = 0; y < a0; y++) rows[y] = (bp_clip_row){0, 0};
    for (int y = a0; y < a1; y++) rows[y] = (bp_clip_row){aa->lo[y], aa->hi[y]};
    for (int y = a1; y < aa->h; y++) rows[y] = (bp_clip_row){0, 0};
    if (ay0) *ay0 = a0;
    if (ay1) *ay1 = a1;
}

static void bp_clip_aa_apply_color(bp_clip_aa *aa, bp_surface *surf, const float color[3]) {
    if (!aa || !surf || !surf->rgba8_direct) return;
    int w = aa->w, h = aa->h;
    uint8_t *dst = surf->rgba8_direct;
    const uint8_t *rs = aa->rowstate;
    for (int y = 0; y < h; y++) {
        size_t rowbase = (size_t)y * (size_t)w;
        if (rs[y] == 2) {
            /* Row dropped from the clip while its ledger was still empty: all
             * 16 samples were retired at the pixel's own colour (or bare over
             * a transparent canvas), so opaque pixels only settle their alpha
             * and transparent ones stay untouched. */
            for (int x = 0; x < w; x++) {
                uint8_t *p = dst + (rowbase + (size_t)x) * 4u;
                if (p[3] != 0u) p[3] = 255u;
            }
            continue;
        }
        for (size_t i = rowbase; i < rowbase + (size_t)w; i++) {
            int cnt = bp_popcnt16((unsigned)aa->bits[i]);
            const float *s = aa->sum + i * 3u;
            int bare = aa->bare[i];
            /* Samples retired before anything painted the transparent page canvas
             * carry no colour and no coverage.  Every other retired sample is
             * opaque, even when its frozen colour is black and its colour sum is
             * zero, so coverage is decided by the retirement ledger and never by
             * the sum.  Live samples plus opaque retired samples make the pixel;
             * a pixel with only bare retired samples stays untouched. */
            int opaque = 16 - bare;
            if (opaque <= 0) continue;
            if (bare == 0) {
                float r = (s[0] + (float)cnt * color[0]) * (1.0f / 16.0f);
                float g = (s[1] + (float)cnt * color[1]) * (1.0f / 16.0f);
                float b = (s[2] + (float)cnt * color[2]) * (1.0f / 16.0f);
                dst[i * 4u + 0u] = bp_f32_to_u8(r);
                dst[i * 4u + 1u] = bp_f32_to_u8(g);
                dst[i * 4u + 2u] = bp_f32_to_u8(b);
                dst[i * 4u + 3u] = 255u;
                continue;
            }
            float inv = 1.0f / (float)opaque;
            float r = (s[0] + (float)cnt * color[0]) * inv;
            float g = (s[1] + (float)cnt * color[1]) * inv;
            float b = (s[2] + (float)cnt * color[2]) * inv;
            dst[i * 4u + 0u] = bp_f32_to_u8(r);
            dst[i * 4u + 1u] = bp_f32_to_u8(g);
            dst[i * 4u + 2u] = bp_f32_to_u8(b);
            dst[i * 4u + 3u] = (uint8_t)(opaque * 16);
        }
    }
}

void bp_clip_aa_finish(bp_clip_aa *aa, bp_surface *surf) {
    if (!aa) return;
    if (aa->have_color) bp_clip_aa_apply_color(aa, surf, aa->color);
    bp_clip_aa_destroy(aa);
}

/* Spans of the four sub-scanlines through row y for a simple single interval
 * per scanline.  Any winding/hole shape returns false and leaves the binary
 * fast path in charge. */
static bool clip_row_spans(const bp_edge *edges, const int *active, int n,
                           const int *left, int w, int y, bool even_odd,
                           double l[4], double r[4]) {
    double dw = (double)w;
    if (n == 2 && !left) {
        const bp_edge *e0 = &edges[active[0]], *e1 = &edges[active[1]];
        if (bp_edge_dir(e0) != bp_edge_dir(e1) &&
            e0->ymin <= (double)y + 0.125 && e1->ymin <= (double)y + 0.125 &&
            bp_edge_ymax(e0) > (double)y + 0.875 && bp_edge_ymax(e1) > (double)y + 0.875) {
            double x0 = (double)e0->x0, dx0 = (double)e0->dx_dy, ym0 = (double)e0->ymin;
            double x1 = (double)e1->x0, dx1 = (double)e1->dx_dy, ym1 = (double)e1->ymin;
            double yb = (double)y + 0.125;
            bool inside = true;
            for (int k = 0; k < 4; k++) {
                double ys = yb + (double)k * 0.25;
                double a = x0 + (ys - ym0) * dx0;
                double b = x1 + (ys - ym1) * dx1;
                if (!(a > 0.0) || !(a < dw) || !(b > 0.0) || !(b < dw)) { inside = false; break; }
                l[k] = a < b ? a : b;
                r[k] = a < b ? b : a;
            }
            if (inside) return true;
        }
    }
    for (int k = 0; k < 4; k++) {
        double ys = (double)y + 0.125 + (double)k * 0.25;
        int wind = left ? left[4 * y + k] : 0;
        double x[2]; int dir[2], hits = 0;
        for (int j = 0; j < n; j++) {
            const bp_edge *e = &edges[active[j]];
            if (e->ymin > ys || ys >= bp_edge_ymax(e)) continue;
            double ex = (double)e->x0 + (ys - (double)e->ymin) * (double)e->dx_dy;
            if (ex <= 0.0) {
                wind += bp_edge_dir(e);
            } else if (ex < dw) {
                if (hits == 2) return false;
                x[hits] = ex; dir[hits] = bp_edge_dir(e); hits++;
            }
        }
        bool inside = even_odd ? ((wind & 1) != 0) : (wind != 0);
        if (hits == 2) {
            if (inside || dir[0] == dir[1]) return false;
            l[k] = x[0] < x[1] ? x[0] : x[1];
            r[k] = x[0] < x[1] ? x[1] : x[0];
        } else if (hits == 1) {
            if (inside && !even_odd && wind + dir[0] != 0) return false;
            l[k] = inside ? 0.0 : x[0];
            r[k] = inside ? x[0] : dw;
        } else {
            l[k] = 0.0;
            r[k] = inside ? dw : 0.0;
        }
    }
    return true;
}

static inline void aa_retire(bp_clip_aa *aa, const bp_surface *surf,
                             size_t idx, int count) {
    if (count <= 0) return;
    float r, g, b;
    if (aa->have_color) {
        r = aa->color[0]; g = aa->color[1]; b = aa->color[2];
    } else {
        const uint8_t *p = surf->rgba8_direct + idx * 4u;
        const float inv = 1.0f / 255.0f;
        if (p[3] == 0u) {
            /* Nothing painted here yet: the pixel is still the transparent
             * page canvas, whose finished colour is the background that the
             * final flatten supplies.  A transparent pending background means
             * the sample stays bare (no colour, no coverage); surfaces without
             * a page background carry 0 here, so their pixels stay
             * transparent. */
            uint8_t bg8[4];
            memcpy(bg8, &surf->pending_bg_px, 4);
            if (bg8[3] == 0u) {
                aa->bare[idx] = (uint8_t)(aa->bare[idx] + count);
                return;
            }
            r = (float)bg8[0] * inv; g = (float)bg8[1] * inv; b = (float)bg8[2] * inv;
        } else {
            r = (float)p[0] * inv; g = (float)p[1] * inv; b = (float)p[2] * inv;
        }
    }
    float *s = aa->sum + idx * 3u;
    s[0] += (float)count * r;
    s[1] += (float)count * g;
    s[2] += (float)count * b;
}

#if !defined(__AVX2__) && (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
static int aa_avx2_state; /* 0 unknown, 1 scalar, 2 avx2 */
#endif

static inline void aa_clear_range(bp_clip_aa *aa, const bp_surface *surf, int w, int y,
                                  int x0, int x1) {
    if (x0 >= x1) return;
    size_t base = (size_t)y * (size_t)w;
    uint16_t * restrict row = aa->bits + base;
    if (aa->have_color) {
        const float r = aa->color[0], g = aa->color[1], b = aa->color[2];
        const float r16 = 16.0f * r, g16 = 16.0f * g, b16 = 16.0f * b;
        float * restrict sum = aa->sum + base * 3u;
        int x = x0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        const uint16x8_t vzero16 = vdupq_n_u16(0);
        const float32x4_t vr16 = vdupq_n_f32(r16);
        const float32x4_t vg16 = vdupq_n_f32(g16);
        const float32x4_t vb16 = vdupq_n_f32(b16);
        for (; x + 8 <= x1; x += 8) {
            uint16x8_t v = vld1q_u16(row + x);
            if (vmaxvq_u16(v) == 0u) continue;
            if (vminvq_u16(v) == 0xFFFFu) {
                float32x4x3_t s0 = vld3q_f32(sum + (size_t)x * 3u);
                s0.val[0] = vaddq_f32(s0.val[0], vr16);
                s0.val[1] = vaddq_f32(s0.val[1], vg16);
                s0.val[2] = vaddq_f32(s0.val[2], vb16);
                vst3q_f32(sum + (size_t)x * 3u, s0);
                float32x4x3_t s1 = vld3q_f32(sum + (size_t)(x + 4) * 3u);
                s1.val[0] = vaddq_f32(s1.val[0], vr16);
                s1.val[1] = vaddq_f32(s1.val[1], vg16);
                s1.val[2] = vaddq_f32(s1.val[2], vb16);
                vst3q_f32(sum + (size_t)(x + 4) * 3u, s1);
                vst1q_u16(row + x, vzero16);
                continue;
            }
            for (int k = 0; k < 8; k++) {
                uint16_t old = row[x + k];
                if (!old) continue;
                float *s = sum + (size_t)(x + k) * 3u;
                if (old == 0xFFFFu) {
                    s[0] += r16; s[1] += g16; s[2] += b16;
                } else {
                    float c = (float)bp_popcnt16((unsigned)old);
                    s[0] += c * r; s[1] += c * g; s[2] += c * b;
                }
                row[x + k] = 0;
            }
        }
#endif
        for (; x < x1; x++) {
            uint16_t old = row[x];
            if (!old) continue;
            float *s = sum + (size_t)x * 3u;
            if (old == 0xFFFFu) {
                s[0] += r16; s[1] += g16; s[2] += b16;
            } else {
                float c = (float)bp_popcnt16((unsigned)old);
                s[0] += c * r; s[1] += c * g; s[2] += c * b;
            }
            row[x] = 0;
        }
        return;
    }
    for (int x = x0; x < x1; x++) {
        uint16_t old = row[x];
        if (!old) continue;
        aa_retire(aa, surf, base + (size_t)x, bp_popcnt16((unsigned)old));
        row[x] = 0;
    }
}

static inline void aa_scan_pixels_scalar(bp_clip_aa *aa, const bp_surface *surf, int w, int y,
                                         int x0, int x1, const double l[4], const double r[4]) {
    if (x0 >= x1) return;
    size_t base = (size_t)y * (size_t)w;
    uint16_t * restrict row = aa->bits + base;
    /* Fast skip when the tiny boundary span is already empty */
    if (x1 - x0 == 1) {
        if (!row[x0]) return;
    } else if (x1 - x0 == 2) {
        if ((row[x0] | row[x0 + 1]) == 0u) return;
    }
    int lx[4], rx[4];
    unsigned lm[4], rm[4];
    const double lo_edge = (double)x0 + 0.125;
    const double hi_edge = (double)(x1 - 1) + 0.875;
    for (int k = 0; k < 4; k++) {
        if (r[k] < l[k]) {
            lx[k] = x1; lm[k] = 0u;
            rx[k] = x0 - 1; rm[k] = 0u;
        } else {
            double lk = l[k];
            if (lk <= lo_edge) {
                lx[k] = x0 - 1; lm[k] = 0u;
            } else if (lk > hi_edge) {
                lx[k] = x1; lm[k] = 0u;
            } else {
                int ql = (int)ceil(lk * 4.0 - 0.5);
                lx[k] = ql >> 2;
                lm[k] = (0xFu << (ql & 3)) & 0xFu;
            }
            double rk = r[k];
            if (rk >= hi_edge) {
                rx[k] = x1; rm[k] = 0u;
            } else if (rk < lo_edge) {
                rx[k] = x0 - 1; rm[k] = 0u;
            } else {
                int qr = (int)floor(rk * 4.0 - 0.5);
                rx[k] = qr >> 2;
                rm[k] = 0xFu >> (3 - (qr & 3));
            }
        }
    }
    if (aa->have_color) {
        const float cr = aa->color[0], cg = aa->color[1], cb = aa->color[2];
        float * restrict sum = aa->sum + base * 3u;
        for (int x = x0; x < x1; x++) {
            uint16_t old = row[x];
            if (!old) continue;
            unsigned m0 = (x > lx[0] ? 0xFu : (x == lx[0] ? lm[0] : 0u)) & (x < rx[0] ? 0xFu : (x == rx[0] ? rm[0] : 0u));
            unsigned m1 = (x > lx[1] ? 0xFu : (x == lx[1] ? lm[1] : 0u)) & (x < rx[1] ? 0xFu : (x == rx[1] ? rm[1] : 0u));
            unsigned m2 = (x > lx[2] ? 0xFu : (x == lx[2] ? lm[2] : 0u)) & (x < rx[2] ? 0xFu : (x == rx[2] ? rm[2] : 0u));
            unsigned m3 = (x > lx[3] ? 0xFu : (x == lx[3] ? lm[3] : 0u)) & (x < rx[3] ? 0xFu : (x == rx[3] ? rm[3] : 0u));
            uint16_t nb = (uint16_t)(m0 | (m1 << 4) | (m2 << 8) | (m3 << 12));
            uint16_t now = (uint16_t)(old & nb);
            if (now == old) continue;
            float c = (float)bp_popcnt16((unsigned)(old & (uint16_t)~nb));
            float *s = sum + (size_t)x * 3u;
            s[0] += c * cr; s[1] += c * cg; s[2] += c * cb;
            row[x] = now;
        }
        return;
    }
    for (int x = x0; x < x1; x++) {
        uint16_t old = row[x];
        if (!old) continue;
        unsigned m0 = (x > lx[0] ? 0xFu : (x == lx[0] ? lm[0] : 0u)) & (x < rx[0] ? 0xFu : (x == rx[0] ? rm[0] : 0u));
        unsigned m1 = (x > lx[1] ? 0xFu : (x == lx[1] ? lm[1] : 0u)) & (x < rx[1] ? 0xFu : (x == rx[1] ? rm[1] : 0u));
        unsigned m2 = (x > lx[2] ? 0xFu : (x == lx[2] ? lm[2] : 0u)) & (x < rx[2] ? 0xFu : (x == rx[2] ? rm[2] : 0u));
        unsigned m3 = (x > lx[3] ? 0xFu : (x == lx[3] ? lm[3] : 0u)) & (x < rx[3] ? 0xFu : (x == rx[3] ? rm[3] : 0u));
        uint16_t nb = (uint16_t)(m0 | (m1 << 4) | (m2 << 8) | (m3 << 12));
        uint16_t now = (uint16_t)(old & nb);
        if (now == old) continue;
        aa_retire(aa, surf, base + (size_t)x,
                  bp_popcnt16((unsigned)(old & (uint16_t)~nb)));
        row[x] = now;
    }
}

#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2")))
static inline void aa_scan_pixels_avx2(bp_clip_aa *aa, const bp_surface *surf, int w, int y,
                                       int x0, int x1, const double l[4], const double r[4]) {
    if (x0 >= x1) return;
    size_t base = (size_t)y * (size_t)w;
    uint16_t *row = aa->bits + base;
    const __m256d off = _mm256_set_pd(0.875, 0.625, 0.375, 0.125);
    __m256d lv0 = _mm256_set1_pd(l[0]), rv0 = _mm256_set1_pd(r[0]);
    __m256d lv1 = _mm256_set1_pd(l[1]), rv1 = _mm256_set1_pd(r[1]);
    __m256d lv2 = _mm256_set1_pd(l[2]), rv2 = _mm256_set1_pd(r[2]);
    __m256d lv3 = _mm256_set1_pd(l[3]), rv3 = _mm256_set1_pd(r[3]);
    for (int x = x0; x < x1; x++) {
        uint16_t old = row[x];
        if (!old) continue;
        __m256d xs = _mm256_add_pd(_mm256_set1_pd((double)x), off);
        unsigned bits = 0;
        bits |= (unsigned)_mm256_movemask_pd(_mm256_and_pd(_mm256_cmp_pd(xs, lv0, _CMP_GE_OQ), _mm256_cmp_pd(xs, rv0, _CMP_LE_OQ)));
        bits |= (unsigned)_mm256_movemask_pd(_mm256_and_pd(_mm256_cmp_pd(xs, lv1, _CMP_GE_OQ), _mm256_cmp_pd(xs, rv1, _CMP_LE_OQ))) << 4;
        bits |= (unsigned)_mm256_movemask_pd(_mm256_and_pd(_mm256_cmp_pd(xs, lv2, _CMP_GE_OQ), _mm256_cmp_pd(xs, rv2, _CMP_LE_OQ))) << 8;
        bits |= (unsigned)_mm256_movemask_pd(_mm256_and_pd(_mm256_cmp_pd(xs, lv3, _CMP_GE_OQ), _mm256_cmp_pd(xs, rv3, _CMP_LE_OQ))) << 12;
        uint16_t nb = (uint16_t)bits;
        uint16_t now = (uint16_t)(old & nb);
        if (now == old) continue;
        aa_retire(aa, surf, base + (size_t)x,
                  bp_popcnt16((unsigned)(old & (uint16_t)~nb)));
        row[x] = now;
    }
}
#endif

static inline void aa_scan_pixels(bp_clip_aa *aa, const bp_surface *surf, int w, int y,
                                  int x0, int x1, const double l[4], const double r[4]) {
#if defined(__AVX2__)
    aa_scan_pixels_avx2(aa, surf, w, y, x0, x1, l, r);
    return;
#elif (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
    if (__builtin_expect(aa_avx2_state == 0, 0))
        aa_avx2_state = __builtin_cpu_supports("avx2") ? 2 : 1;
    if (aa_avx2_state == 2) { aa_scan_pixels_avx2(aa, surf, w, y, x0, x1, l, r); return; }
#endif
    aa_scan_pixels_scalar(aa, surf, w, y, x0, x1, l, r);
}

static inline void aa_clear_row(bp_clip_aa *aa, const bp_surface *surf, int w, int y) {
    int oldlo = aa->lo[y], oldhi = aa->hi[y];
    if (oldlo < oldhi) aa_clear_range(aa, surf, w, y, oldlo, oldhi);
    aa->lo[y] = aa->hi[y] = oldlo;
}

/* Intersect one row's live samples with the new spans.  Pixels strictly
 * inside every span keep all of their bits, pixels before the first or after
 * the last sample position lose all of them, and only the narrow strips
 * around the span boundaries need a per-sample test. */
static inline bool aa_process_row_lr(bp_clip_aa *aa, const bp_surface *surf, int w, int y,
                                     int oldlo, int oldhi, const double l[4], const double r[4]) {
    const double d_lo = (double)oldlo + 0.125;
    const double d_hi = (double)oldhi - 0.125;
    if (l[0] <= d_lo && l[1] <= d_lo && l[2] <= d_lo && l[3] <= d_lo &&
        r[0] >= d_hi && r[1] >= d_hi && r[2] >= d_hi && r[3] >= d_hi) {
        return true;
    }
    int nonempty = 0;
    int ql[4], qr[4];
    const int q_lo = oldlo << 2;
    const int q_hi = (oldhi << 2) - 1;
    int min_ql = q_hi + 1, max_ql = q_lo - 1;
    int min_qr = q_hi + 1, max_qr = q_lo - 1;
    for (int k = 0; k < 4; k++) {
        double lk = l[k], rk = r[k];
        if (rk > lk) {
            int q0;
            if (lk <= d_lo) q0 = q_lo;
            else if (lk > d_hi) q0 = q_hi + 1;
            else q0 = (int)ceil(lk * 4.0 - 0.5);
            int q1;
            if (rk >= d_hi) q1 = q_hi;
            else if (rk < d_lo) q1 = q_lo - 1;
            else q1 = (int)floor(rk * 4.0 - 0.5);
            ql[k] = q0;
            qr[k] = q1;
            if (q0 <= q1) {
                nonempty++;
                if (q0 < min_ql) min_ql = q0;
                if (q0 > max_ql) max_ql = q0;
                if (q1 < min_qr) min_qr = q1;
                if (q1 > max_qr) max_qr = q1;
            }
        } else {
            ql[k] = q_hi + 1;
            qr[k] = q_lo - 1;
        }
    }
    if (nonempty == 0) {
        aa_clear_range(aa, surf, w, y, oldlo, oldhi);
        aa->lo[y] = aa->hi[y] = oldlo;
        return true;
    }
    if (nonempty == 4 && max_ql <= q_lo && min_qr >= q_hi) return true;

    size_t base = (size_t)y * (size_t)w;
    uint16_t * restrict row = aa->bits + base;
    int clr_l_end = min_ql >> 2;
    if (clr_l_end < oldlo) clr_l_end = oldlo;
    else if (clr_l_end > oldhi) clr_l_end = oldhi;
    int clr_r_start = (max_qr >> 2) + 1;
    if (clr_r_start < oldlo) clr_r_start = oldlo;
    else if (clr_r_start > oldhi) clr_r_start = oldhi;
    if (clr_l_end > oldlo) aa_clear_range(aa, surf, w, y, oldlo, clr_l_end);
    if (clr_r_start < oldhi) aa_clear_range(aa, surf, w, y, clr_r_start, oldhi);
    int live_l = clr_l_end;
    int live_r = clr_r_start;

    if (nonempty == 4 && max_ql <= min_qr) {
        int full_lo = (max_ql + 3) >> 2;
        int full_hi = (min_qr + 1) >> 2;
        if (full_hi > full_lo) {
            int l1 = full_lo < live_r ? full_lo : live_r;
            if (l1 > live_l) {
                int lx0 = ql[0] >> 2, lx1 = ql[1] >> 2, lx2 = ql[2] >> 2, lx3 = ql[3] >> 2;
                unsigned lm0 = (0xFu << (ql[0] & 3)) & 0xFu;
                unsigned lm1 = (0xFu << (ql[1] & 3)) & 0xFu;
                unsigned lm2 = (0xFu << (ql[2] & 3)) & 0xFu;
                unsigned lm3 = (0xFu << (ql[3] & 3)) & 0xFu;
                if (aa->have_color) {
                    const float cr = aa->color[0], cg = aa->color[1], cb = aa->color[2];
                    float * restrict sum = aa->sum + base * 3u;
                    for (int x = live_l; x < l1; x++) {
                        uint16_t old = row[x];
                        if (!old) continue;
                        unsigned m0 = (x > lx0 ? 0xFu : (x == lx0 ? lm0 : 0u));
                        unsigned m1 = (x > lx1 ? 0xFu : (x == lx1 ? lm1 : 0u));
                        unsigned m2 = (x > lx2 ? 0xFu : (x == lx2 ? lm2 : 0u));
                        unsigned m3 = (x > lx3 ? 0xFu : (x == lx3 ? lm3 : 0u));
                        uint16_t nb = (uint16_t)(m0 | (m1 << 4) | (m2 << 8) | (m3 << 12));
                        uint16_t now = (uint16_t)(old & nb);
                        if (now == old) continue;
                        float c = (float)bp_popcnt16((unsigned)(old & (uint16_t)~nb));
                        float *s = sum + (size_t)x * 3u;
                        s[0] += c * cr; s[1] += c * cg; s[2] += c * cb;
                        row[x] = now;
                    }
                } else {
                    for (int x = live_l; x < l1; x++) {
                        uint16_t old = row[x];
                        if (!old) continue;
                        unsigned m0 = (x > lx0 ? 0xFu : (x == lx0 ? lm0 : 0u));
                        unsigned m1 = (x > lx1 ? 0xFu : (x == lx1 ? lm1 : 0u));
                        unsigned m2 = (x > lx2 ? 0xFu : (x == lx2 ? lm2 : 0u));
                        unsigned m3 = (x > lx3 ? 0xFu : (x == lx3 ? lm3 : 0u));
                        uint16_t nb = (uint16_t)(m0 | (m1 << 4) | (m2 << 8) | (m3 << 12));
                        uint16_t now = (uint16_t)(old & nb);
                        if (now == old) continue;
                        aa_retire(aa, surf, base + (size_t)x,
                                  bp_popcnt16((unsigned)(old & (uint16_t)~nb)));
                        row[x] = now;
                    }
                }
            }
            int r0 = full_hi > live_l ? full_hi : live_l;
            if (live_r > r0) {
                int rx0 = qr[0] >> 2, rx1 = qr[1] >> 2, rx2 = qr[2] >> 2, rx3 = qr[3] >> 2;
                unsigned rm0 = 0xFu >> (3 - (qr[0] & 3));
                unsigned rm1 = 0xFu >> (3 - (qr[1] & 3));
                unsigned rm2 = 0xFu >> (3 - (qr[2] & 3));
                unsigned rm3 = 0xFu >> (3 - (qr[3] & 3));
                if (aa->have_color) {
                    const float cr = aa->color[0], cg = aa->color[1], cb = aa->color[2];
                    float * restrict sum = aa->sum + base * 3u;
                    for (int x = r0; x < live_r; x++) {
                        uint16_t old = row[x];
                        if (!old) continue;
                        unsigned m0 = (x < rx0 ? 0xFu : (x == rx0 ? rm0 : 0u));
                        unsigned m1 = (x < rx1 ? 0xFu : (x == rx1 ? rm1 : 0u));
                        unsigned m2 = (x < rx2 ? 0xFu : (x == rx2 ? rm2 : 0u));
                        unsigned m3 = (x < rx3 ? 0xFu : (x == rx3 ? rm3 : 0u));
                        uint16_t nb = (uint16_t)(m0 | (m1 << 4) | (m2 << 8) | (m3 << 12));
                        uint16_t now = (uint16_t)(old & nb);
                        if (now == old) continue;
                        float c = (float)bp_popcnt16((unsigned)(old & (uint16_t)~nb));
                        float *s = sum + (size_t)x * 3u;
                        s[0] += c * cr; s[1] += c * cg; s[2] += c * cb;
                        row[x] = now;
                    }
                } else {
                    for (int x = r0; x < live_r; x++) {
                        uint16_t old = row[x];
                        if (!old) continue;
                        unsigned m0 = (x < rx0 ? 0xFu : (x == rx0 ? rm0 : 0u));
                        unsigned m1 = (x < rx1 ? 0xFu : (x == rx1 ? rm1 : 0u));
                        unsigned m2 = (x < rx2 ? 0xFu : (x == rx2 ? rm2 : 0u));
                        unsigned m3 = (x < rx3 ? 0xFu : (x == rx3 ? rm3 : 0u));
                        uint16_t nb = (uint16_t)(m0 | (m1 << 4) | (m2 << 8) | (m3 << 12));
                        uint16_t now = (uint16_t)(old & nb);
                        if (now == old) continue;
                        aa_retire(aa, surf, base + (size_t)x,
                                  bp_popcnt16((unsigned)(old & (uint16_t)~nb)));
                        row[x] = now;
                    }
                }
            }
        } else if (live_r > live_l) {
            aa_scan_pixels(aa, surf, w, y, live_l, live_r, l, r);
        }
    } else if (live_r > live_l) {
        aa_scan_pixels(aa, surf, w, y, live_l, live_r, l, r);
    }
    int nlo = live_l, nhi = live_r;
    if (nlo > nhi) nlo = nhi;
    while (nlo < nhi && !row[nlo]) nlo++;
    while (nhi > nlo && !row[nhi - 1]) nhi--;
    aa->lo[y] = nlo;
    aa->hi[y] = nhi;
    return true;
}

static bool aa_process_row(bp_clip_aa *aa, const bp_surface *surf,
                           const bp_edge *edges, const int *active, int n,
                           const int *left, int w, int y, bool even_odd) {
    int oldlo = aa->lo[y], oldhi = aa->hi[y];
    if (oldlo >= oldhi) return true;
    if (n == 0) {
        aa_clear_range(aa, surf, w, y, oldlo, oldhi);
        aa->lo[y] = aa->hi[y] = oldlo;
        return true;
    }
    double l[4], r[4];
    if (!clip_row_spans(edges, active, n, left, w, y, even_odd, l, r)) return false;
    return aa_process_row_lr(aa, surf, w, y, oldlo, oldhi, l, r);
}

/* Direct two-linear-edge row: the caller has already established that the
 * same two edges stay active and keep their left/right order across the run.
 * If both crossings stay inside the page, the four spans need no generic
 * dispatch; otherwise fall back to the general row path. */
static inline bool aa_process_row_linear(bp_clip_aa *aa, const bp_surface *surf, int w, int y,
                                         const bp_edge *Le, const bp_edge *Re,
                                         const bp_edge *edges, const int *active, int n,
                                         const int *left, bool even_odd) {
    int oldlo = aa->lo[y], oldhi = aa->hi[y];
    if (oldlo >= oldhi) return true;
    double dw = (double)w;
    double yt = (double)y + 0.125, yb = (double)y + 0.875;
    double ymL = (double)Le->ymin, ymR = (double)Re->ymin;
    double xL0 = (double)Le->x0 + (yt - ymL) * (double)Le->dx_dy;
    double xR0 = (double)Re->x0 + (yt - ymR) * (double)Re->dx_dy;
    double xL3 = (double)Le->x0 + (yb - ymL) * (double)Le->dx_dy;
    double xR3 = (double)Re->x0 + (yb - ymR) * (double)Re->dx_dy;
    if (xL0 > 0.0 && xL0 < dw && xR0 > 0.0 && xR0 < dw &&
        xL3 > 0.0 && xL3 < dw && xR3 > 0.0 && xR3 < dw &&
        xL0 < xR0 && xL3 < xR3) {
        double lmaxr = xL0 > xL3 ? xL0 : xL3;
        double rminr = xR0 < xR3 ? xR0 : xR3;
        if (lmaxr <= (double)oldlo + 0.125 && rminr >= (double)oldhi - 0.125) return true;
        double y1 = yt + 0.25, y2 = yt + 0.5;
        double l[4] = { xL0,
            (double)Le->x0 + (y1 - ymL) * (double)Le->dx_dy,
            (double)Le->x0 + (y2 - ymL) * (double)Le->dx_dy, xL3 };
        double r[4] = { xR0,
            (double)Re->x0 + (y1 - ymR) * (double)Re->dx_dy,
            (double)Re->x0 + (y2 - ymR) * (double)Re->dx_dy, xR3 };
        return aa_process_row_lr(aa, surf, w, y, oldlo, oldhi, l, r);
    }
    return aa_process_row(aa, surf, edges, active, n, left, w, y, even_odd);
}

bool bp_clip_aa_shrink(const bp_path *path, bp_mat ctm, bool even_odd,
                       bp_surface *surf, bp_clip_aa *aa) {
    if (!aa || !surf || !surf->rgba8_direct) return false;
    /* Retired samples take the previous colour from the surface: settle any
       deferred background before reading it. */
    bp_surface_ensure_bg(surf);
    if (aa->ay0 >= aa->ay1) return true;
    int w = surf->w, h = surf->h, ne = 0, y0 = 0, y1 = 0, *left = NULL;
    static _Thread_local bp_edge aa_scratch[512];
    bool heap = false;
    bp_edge *edges = build_clipped_edges_band(path, ctm, w, 0, h, &ne, &y0, &y1, &left,
                                              aa_scratch, 512, &heap);
    if (!edges && !left) return false;
    int scan0 = aa->ay0 > y0 ? aa->ay0 : y0;
    int scan1 = aa->ay1 < y1 ? aa->ay1 : y1;
    if (scan0 > scan1) scan0 = scan1;
    bool ok = true;
    /* Pristine rows dropped outside the path band need no ledger: their 16
     * samples would only freeze the surface's own colour, which apply_color
     * reproduces from row state 2.  Rows inside the band are ledgered as
     * usual (state 1); touched rows keep the full per-pixel accounting. */
    uint8_t *rs = aa->rowstate;
    for (int y = aa->ay0; y < scan0; y++) {
        if (rs[y] == 0) { rs[y] = 2; aa->lo[y] = aa->hi[y] = 0; }
        else aa_clear_row(aa, surf, w, y);
    }
    for (int y = scan1; y < aa->ay1; y++) {
        if (rs[y] == 0) { rs[y] = 2; aa->lo[y] = aa->hi[y] = 0; }
        else aa_clear_row(aa, surf, w, y);
    }
    for (int y = scan0; y < scan1; y++) if (rs[y] == 0) rs[y] = 1;
    if (scan0 < scan1) {
        int active[16], n = 0, ei = 0;
        while (ei < ne && edges[ei].ymin < (float)scan0) {
            if (bp_edge_ymax(&edges[ei]) > (float)scan0) {
                if (n == 16) { ok = false; goto done; }
                active[n++] = ei;
            }
            ei++;
        }
        int y = scan0;
        while (y < scan1) {
            int keep = 0;
            for (int j = 0; j < n; j++)
                if (bp_edge_ymax(&edges[active[j]]) > (float)y) active[keep++] = active[j];
            n = keep;
            while (ei < ne && edges[ei].ymin < (float)(y + 1)) {
                if (bp_edge_ymax(&edges[ei]) > (float)y) {
                    if (n == 16) { ok = false; goto done; }
                    active[n++] = ei;
                }
                ei++;
            }
            int R = scan1 - y;
            if (ei < ne) {
                double t = edges[ei].ymin;
                int ya = t >= (double)scan1 ? scan1 : (int)floor(t);
                if (ya > y) { int r = ya - y; if (r < R) R = r; }
            }
            for (int j = 0; j < n; j++) {
                double ym = bp_edge_ymax(&edges[active[j]]);
                int yr = ym >= (double)scan1 ? scan1 : (int)ceil(ym);
                if (yr > y) { int r = yr - y; if (r < R) R = r; }
            }
            if (R < 1) R = 1;
            /* A run of rows whose two linear edges keep the same left/right
             * order can be skipped in blocks when both edges enclose every
             * live row interval of the block, for all four subsamples. */
            bool linear2 = false;
            const bp_edge *Le = NULL, *Re = NULL;
            if (n == 2 && !left) {
                const bp_edge *p = &edges[active[0]], *q = &edges[active[1]];
                double yt = (double)y + 0.125, yb = (double)y + R - 0.125;
                if (bp_edge_dir(p) != bp_edge_dir(q) &&
                    p->ymin <= yt && q->ymin <= yt &&
                    bp_edge_ymax(p) > yb && bp_edge_ymax(q) > yb) {
                    double px0 = (double)p->x0 + (yt - (double)p->ymin) * (double)p->dx_dy;
                    double qx0 = (double)q->x0 + (yt - (double)q->ymin) * (double)q->dx_dy;
                    double px1 = (double)p->x0 + (yb - (double)p->ymin) * (double)p->dx_dy;
                    double qx1 = (double)q->x0 + (yb - (double)q->ymin) * (double)q->dx_dy;
                    if (px0 != qx0 && px1 != qx1 && ((px0 < qx0) == (px1 < qx1))) {
                        Le = px0 < qx0 ? p : q;
                        Re = px0 < qx0 ? q : p;
                        linear2 = true;
                    }
                }
            }
            int yend = y + R;
            int yy = y;
            while (yy < yend) {
                int blk = yend - yy;
                if (blk > 16) blk = 16;
                if (linear2) {
                    int min_a = 0x7fffffff, max_b = -0x7fffffff;
                    bool any = false;
                    for (int t = 0; t < blk; t++) {
                        int ta = aa->lo[yy + t], tb = aa->hi[yy + t];
                        if (ta >= tb) continue;
                        any = true;
                        if (ta < min_a) min_a = ta;
                        if (tb > max_b) max_b = tb;
                    }
                    if (!any) { yy += blk; continue; }
                    double yt = (double)yy + 0.125, yb = (double)yy + blk - 0.125;
                    double l0 = (double)Le->x0 + (yt - (double)Le->ymin) * (double)Le->dx_dy;
                    double l1 = (double)Le->x0 + (yb - (double)Le->ymin) * (double)Le->dx_dy;
                    double lmaxb = l0 > l1 ? l0 : l1;
                    double r0 = (double)Re->x0 + (yt - (double)Re->ymin) * (double)Re->dx_dy;
                    double r1 = (double)Re->x0 + (yb - (double)Re->ymin) * (double)Re->dx_dy;
                    double rminb = r0 < r1 ? r0 : r1;
                    if (lmaxb <= (double)min_a + 0.125 && rminb >= (double)max_b - 0.125) {
                        yy += blk;
                        continue;
                    }
                }
                for (int t = 0; t < blk; t++) {
                    bool rok;
                    if (linear2)
                        rok = aa_process_row_linear(aa, surf, w, yy + t, Le, Re,
                                                    edges, active, n, left, even_odd);
                    else
                        rok = aa_process_row(aa, surf, edges, active, n, left, w, yy + t, even_odd);
                    if (!rok) {
                        ok = false;
                        goto done;
                    }
                }
                yy += blk;
            }
            y = yend;
        }
    }
    int n0 = aa->ay0, n1 = aa->ay1;
    while (n0 < n1 && aa->lo[n0] >= aa->hi[n0]) n0++;
    while (n1 > n0 && aa->lo[n1 - 1] >= aa->hi[n1 - 1]) n1--;
    aa->ay0 = n0;
    aa->ay1 = n1;
done:
    if (heap) free(edges);
    free(left);
    return ok;
}


/* Binary interval for a row whose four AA spans are already known. */
static inline bool clip_row_from_aa_spans(int a, int b, const double l[4], const double r[4],
                                          int *out_lo, int *out_hi) {
    double outer_l = b, outer_r = a, inner_l = a, inner_r = b;
    for (int k = 0; k < 4; k++) {
        if (r[k] > l[k]) {
            outer_l = fmin(outer_l, l[k]);
            outer_r = fmax(outer_r, r[k]);
        }
        inner_l = fmax(inner_l, l[k]);
        inner_r = fmin(inner_r, r[k]);
    }
    if (inner_l <= a && inner_r >= b) { *out_lo = a; *out_hi = b; return true; }
    int lo = (int)outer_l, hi = (int)ceil(outer_r);
    if (lo < a) lo = a;
    if (hi > b) hi = b;
    if (hi <= lo) { *out_lo = a; *out_hi = a; return true; }
    while (lo < hi && !clip_contains_px(l, r, lo)) lo++;
    while (hi > lo && !clip_contains_px(l, r, hi - 1)) hi--;
    if (ceil(inner_l) >= floor(inner_r)) {
        for (int i = lo + 1; i < hi - 1; i++)
            if (!clip_contains_px(l, r, i)) return false;
    }
    *out_lo = lo; *out_hi = hi;
    return true;
}

static inline void stage_binary_row(bp_clip_row *rows, bp_clip_row *dirty, int *ndirty,
                                    int y, int nlo, int nhi) {
    int a = rows[y].lo, b = rows[y].hi;
    if (nlo == a && nhi == b) return;
    dirty[2 * (*ndirty)] = (bp_clip_row){y, nlo};
    dirty[2 * (*ndirty) + 1] = (bp_clip_row){nhi, 0};
    (*ndirty)++;
}

/* Drive binary interval updates from the spans the 4x4 AA row already
 * computes.  The binary inside set is a subset of the AA live set, so rows
 * that the AA leaves untouched cannot change in the binary mask either. */
/* True when the four sub-scanline spans [l[k], r[k]] still keep every pixel
 * of the binary row interval [a, b) at or above the half-coverage threshold.
 * `slack` must cover the rounding of l/r to float (0 when l/r already are
 * float-rounded).  When all four spans share a common x their summed overlap
 * with a unit pixel rises to the shared plateau and falls again, so it is
 * enough to test the two end pixels. */
static inline bool aa_row_kept_full(const double *l, const double *r,
                                    int a, int b, double slack) {
    double lmax = l[0], rmin = r[0];
    for (int k = 1; k < 4; k++) {
        if (l[k] > lmax) lmax = l[k];
        if (r[k] < rmin) rmin = r[k];
    }
    if (lmax > rmin) return false;
    double need_r = (b == a + 1) ? (double)b : (double)b - 0.5;
    if (lmax <= (double)a + 0.5 - slack && rmin >= need_r + slack) return true;
    double ca = 0.0, cb = 0.0;
    int a1 = a + 1, b1 = b - 1;
    for (int k = 0; k < 4; k++) {
        double lo = l[k] > (double)a ? l[k] : (double)a;
        double hi = r[k] < (double)a1 ? r[k] : (double)a1;
        if (hi > lo) ca += hi - lo;
        lo = l[k] > (double)b1 ? l[k] : (double)b1;
        hi = r[k] < (double)b ? r[k] : (double)b;
        if (hi > lo) cb += hi - lo;
    }
    return ca >= 2.001 + slack && cb >= 2.001 + slack;
}

static inline bool aa_rows_apply(bp_clip_aa *aa, const bp_surface *surf, int w, int y,
                                 bool linear2, const bp_edge *Le, const bp_edge *Re,
                                 const bp_edge *edges, const int *active, int n,
                                 const int *left, bool even_odd,
                                 bp_clip_row *rows, bp_clip_row *dirty, int *ndirty) {
    int oldlo = aa->lo[y], oldhi = aa->hi[y];
    if (oldlo >= oldhi) return true;
    if (n == 0) {
        if (rows[y].lo < rows[y].hi) {
            aa_clear_range(aa, surf, w, y, oldlo, oldhi);
            stage_binary_row(rows, dirty, ndirty, y, rows[y].lo, rows[y].lo);
        } else {
            aa_clear_range(aa, surf, w, y, oldlo, oldhi);
        }
        aa->lo[y] = aa->hi[y] = oldlo;
        return true;
    }
    double l[4], r[4];
    bool have_lr = false;
    if (linear2) {
        double dw = (double)w;
        double yt = (double)y + 0.125, yb = (double)y + 0.875;
        double ymL = (double)Le->ymin, ymR = (double)Re->ymin;
        double xL0 = (double)Le->x0 + (yt - ymL) * (double)Le->dx_dy;
        double xR0 = (double)Re->x0 + (yt - ymR) * (double)Re->dx_dy;
        double xL3 = (double)Le->x0 + (yb - ymL) * (double)Le->dx_dy;
        double xR3 = (double)Re->x0 + (yb - ymR) * (double)Re->dx_dy;
        if (xL0 > 0.0 && xL0 < dw && xR0 > 0.0 && xR0 < dw &&
            xL3 > 0.0 && xL3 < dw && xR3 > 0.0 && xR3 < dw &&
            xL0 < xR0 && xL3 < xR3) {
            double lmaxr = xL0 > xL3 ? xL0 : xL3;
            double rminr = xR0 < xR3 ? xR0 : xR3;
            if (lmaxr <= (double)oldlo + 0.125 && rminr >= (double)oldhi - 0.125) return true;
            double y1 = yt + 0.25, y2 = yt + 0.5;
            l[0] = xL0;
            l[1] = (double)Le->x0 + (y1 - ymL) * (double)Le->dx_dy;
            l[2] = (double)Le->x0 + (y2 - ymL) * (double)Le->dx_dy;
            l[3] = xL3;
            r[0] = xR0;
            r[1] = (double)Re->x0 + (y1 - ymR) * (double)Re->dx_dy;
            r[2] = (double)Re->x0 + (y2 - ymR) * (double)Re->dx_dy;
            r[3] = xR3;
            have_lr = true;
        }
    }
    if (!have_lr) {
        if (!clip_row_spans(edges, active, n, left, w, y, even_odd, l, r)) return false;
        double lmax0 = l[0] > l[1] ? l[0] : l[1];
        double lmax1 = l[2] > l[3] ? l[2] : l[3];
        double lmaxr = lmax0 > lmax1 ? lmax0 : lmax1;
        double rmin0 = r[0] < r[1] ? r[0] : r[1];
        double rmin1 = r[2] < r[3] ? r[2] : r[3];
        double rminr = rmin0 < rmin1 ? rmin0 : rmin1;
        if (lmaxr <= (double)oldlo + 0.125 && rminr >= (double)oldhi - 0.125) {
            int ra = rows[y].lo, rb = rows[y].hi;
            if (ra >= rb || (lmaxr <= (double)ra + 0.125 && rminr >= (double)rb - 0.125))
                return true;
        }
    }
    if (!aa_process_row_lr(aa, surf, w, y, oldlo, oldhi, l, r)) return false;
    int a = rows[y].lo, b = rows[y].hi;
    if (a < b) {
        bool bin_full = false;
        double lmaxd, rmind;
        if (have_lr) {
            lmaxd = l[0] > l[3] ? l[0] : l[3];
            rmind = r[0] < r[3] ? r[0] : r[3];
        } else {
            lmaxd = -1e300; rmind = 1e300;
            for (int k = 0; k < 4; k++) {
                if (l[k] > lmaxd) lmaxd = l[k];
                if (r[k] < rmind) rmind = r[k];
            }
        }
        bin_full = lmaxd <= (double)a + 0.125 && rmind >= (double)b - 0.125;
        if (!bin_full) {
            double slack = 0.001 + 8.0 * 1.1920929e-7 * (double)w;
            if (aa_row_kept_full(l, r, a, b, slack)) {
                bin_full = true;
            } else {
                int nlo = a, nhi = b;
                double ld[4], rd[4];
                for (int k = 0; k < 4; k++) {
                    ld[k] = (double)(float)l[k];
                    rd[k] = (double)(float)r[k];
                }
                if (aa_row_kept_full(ld, rd, a, b, 0.0)) {
                    bin_full = true;
                } else {
                    bool ok = clip_row_from_aa_spans(a, b, ld, rd, &nlo, &nhi);
                    if (!ok)
                        ok = clip_row_orig(edges, active, n, left, w, y, even_odd, a, b, &nlo, &nhi);
                    if (!ok) return false;
                    stage_binary_row(rows, dirty, ndirty, y, nlo, nhi);
                }
            }
        }
    }
    return true;
}

bool bp_clip_aa_shrink_rows(const bp_path *path, bp_mat ctm, bool even_odd,
                            bp_surface *surf, bp_clip_aa *aa, uint8_t *mask,
                            bp_clip_row *rows, const uint8_t *previous,
                            int *act_y0, int *act_y1, bool *aa_ok) {
    if (aa_ok) *aa_ok = true;
    if (!aa || !surf || !surf->rgba8_direct || !rows) {
        if (aa_ok) *aa_ok = false;
        return false;
    }
    /* Retired samples take the previous colour from the surface: settle any
       deferred background before reading it. */
    bp_surface_ensure_bg(surf);
    if (aa->ay0 >= aa->ay1)
        return bp_clip_shrink(path, ctm, even_odd, mask, surf, rows, previous, act_y0, act_y1);
    int w = surf->w, h = surf->h, ne = 0, y0 = 0, y1 = 0, *left = NULL;
    static _Thread_local bp_edge aa_scratch[512];
    bool heap = false;
    bp_edge *edges = build_clipped_edges_band(path, ctm, w, 0, h, &ne, &y0, &y1, &left,
                                              aa_scratch, 512, &heap);
    if (!edges && !left) { if (aa_ok) *aa_ok = false; return false; }
    int scan0 = aa->ay0 > y0 ? aa->ay0 : y0;
    int scan1 = aa->ay1 < y1 ? aa->ay1 : y1;
    if (scan0 > scan1) scan0 = scan1;
    bp_clip_row *dirty = rows + h;
    int ndirty = 0;
    /* Outside the path's vertical band both states shrink to empty.  A row
     * still pristine here (no sample retired, no binary step taken yet) only
     * gets its extent dropped: apply_color treats row state 2 as the snapshot
     * its empty ledger would have held, without touching the 20 bytes a pixel
     * the ledger would fill in.  Rows in the band are ledgered as usual. */
    uint8_t *rs = aa->rowstate;
    for (int y = aa->ay0; y < scan0; y++) {
        if (rs[y] == 0) { rs[y] = 2; aa->lo[y] = aa->hi[y] = 0; }
        else if (aa->lo[y] < aa->hi[y]) aa_clear_row(aa, surf, w, y);
        if (rows[y].lo < rows[y].hi) stage_binary_row(rows, dirty, &ndirty, y, rows[y].lo, rows[y].lo);
    }
    for (int y = scan1; y < aa->ay1; y++) {
        if (rs[y] == 0) { rs[y] = 2; aa->lo[y] = aa->hi[y] = 0; }
        else if (aa->lo[y] < aa->hi[y]) aa_clear_row(aa, surf, w, y);
        if (rows[y].lo < rows[y].hi) stage_binary_row(rows, dirty, &ndirty, y, rows[y].lo, rows[y].lo);
    }
    for (int y = scan0; y < scan1; y++) if (rs[y] == 0) rs[y] = 1;
    bool ok = true;
    if (scan0 < scan1) {
        int active[16], n = 0, ei = 0;
        while (ei < ne && edges[ei].ymin < (float)scan0) {
            if (bp_edge_ymax(&edges[ei]) > (float)scan0) {
                if (n == 16) { ok = false; goto done; }
                active[n++] = ei;
            }
            ei++;
        }
        int y = scan0;
        while (y < scan1) {
            int keep = 0;
            for (int j = 0; j < n; j++)
                if (bp_edge_ymax(&edges[active[j]]) > (float)y) active[keep++] = active[j];
            n = keep;
            while (ei < ne && edges[ei].ymin < (float)(y + 1)) {
                if (bp_edge_ymax(&edges[ei]) > (float)y) {
                    if (n == 16) { ok = false; goto done; }
                    active[n++] = ei;
                }
                ei++;
            }
            int R = scan1 - y;
            if (ei < ne) {
                double t = edges[ei].ymin;
                int ya = t >= (double)scan1 ? scan1 : (int)floor(t);
                if (ya > y) { int r = ya - y; if (r < R) R = r; }
            }
            for (int j = 0; j < n; j++) {
                double ym = bp_edge_ymax(&edges[active[j]]);
                int yr = ym >= (double)scan1 ? scan1 : (int)ceil(ym);
                if (yr > y) { int r = yr - y; if (r < R) R = r; }
            }
            if (R < 1) R = 1;
            bool linear2 = false;
            const bp_edge *Le = NULL, *Re = NULL;
            if (n == 2 && !left) {
                const bp_edge *p = &edges[active[0]], *q = &edges[active[1]];
                double yt = (double)y + 0.125, yb = (double)y + R - 0.125;
                if (bp_edge_dir(p) != bp_edge_dir(q) &&
                    p->ymin <= yt && q->ymin <= yt &&
                    bp_edge_ymax(p) > yb && bp_edge_ymax(q) > yb) {
                    double px0 = (double)p->x0 + (yt - (double)p->ymin) * (double)p->dx_dy;
                    double qx0 = (double)q->x0 + (yt - (double)q->ymin) * (double)q->dx_dy;
                    double px1 = (double)p->x0 + (yb - (double)p->ymin) * (double)p->dx_dy;
                    double qx1 = (double)q->x0 + (yb - (double)q->ymin) * (double)q->dx_dy;
                    if (px0 != qx0 && px1 != qx1 && ((px0 < qx0) == (px1 < qx1))) {
                        Le = px0 < qx0 ? p : q;
                        Re = px0 < qx0 ? q : p;
                        linear2 = true;
                    }
                }
            }
            int yend = y + R;
            int yy = y;
            while (yy < yend) {
                int blk = yend - yy;
                if (blk > 16) blk = 16;
                if (linear2) {
                    int min_a = 0x7fffffff, max_b = -0x7fffffff;
                    bool any = false;
                    for (int t = 0; t < blk; t++) {
                        int ta = aa->lo[yy + t], tb = aa->hi[yy + t];
                        if (ta >= tb) continue;
                        any = true;
                        if (ta < min_a) min_a = ta;
                        if (tb > max_b) max_b = tb;
                    }
                    if (!any) { yy += blk; continue; }
                    double yt = (double)yy + 0.125, yb = (double)yy + blk - 0.125;
                    double l0 = (double)Le->x0 + (yt - (double)Le->ymin) * (double)Le->dx_dy;
                    double l1 = (double)Le->x0 + (yb - (double)Le->ymin) * (double)Le->dx_dy;
                    double lmaxb = l0 > l1 ? l0 : l1;
                    double r0 = (double)Re->x0 + (yt - (double)Re->ymin) * (double)Re->dx_dy;
                    double r1 = (double)Re->x0 + (yb - (double)Re->ymin) * (double)Re->dx_dy;
                    double rminb = r0 < r1 ? r0 : r1;
                    if (lmaxb <= (double)min_a + 0.125 && rminb >= (double)max_b - 0.125) {
                        yy += blk;
                        continue;
                    }
                }
                for (int t = 0; t < blk; t++) {
                    if (!aa_rows_apply(aa, surf, w, yy + t, linear2, Le, Re,
                                       edges, active, n, left, even_odd,
                                       rows, dirty, &ndirty)) {
                        ok = false;
                        goto done;
                    }
                }
                yy += blk;
            }
            y = yend;
        }
    }
    {
        int n0 = aa->ay0, n1 = aa->ay1;
        while (n0 < n1 && aa->lo[n0] >= aa->hi[n0]) n0++;
        while (n1 > n0 && aa->lo[n1 - 1] >= aa->hi[n1 - 1]) n1--;
        aa->ay0 = n0;
        aa->ay1 = n1;
    }
    for (int i = 0; i < ndirty; i++) {
        int y2 = dirty[2 * i].lo;
        int nlo = dirty[2 * i].hi, nhi = dirty[2 * i + 1].lo;
        bp_clip_row old = rows[y2];
        size_t off = (size_t)y2 * w;
        clip_retire(mask + off, surf->rgba8_direct + 4 * off, old.lo, nlo, previous);
        clip_retire(mask + off, surf->rgba8_direct + 4 * off, nhi, old.hi, previous);
        rows[y2] = (bp_clip_row){nlo, nhi};
    }
    {
        int A0 = *act_y0, A1 = *act_y1;
        if (A0 < 0) A0 = 0;
        if (A1 > h) A1 = h;
        int n0 = A0, n1 = A1;
        while (n0 < n1 && rows[n0].lo >= rows[n0].hi) n0++;
        while (n1 > n0 && rows[n1 - 1].lo >= rows[n1 - 1].hi) n1--;
        *act_y0 = n0;
        *act_y1 = n1;
    }
done:
    if (!ok) {
        /* AA rows may already be advanced; ask the caller to rebuild AA and
         * leave rows/mask untouched (dirty changes were only staged). */
        if (aa_ok) *aa_ok = false;
    }
    if (heap) free(edges);
    free(left);
    return ok;
}

typedef struct bp_clip_built {
    bp_edge *edges;
    int ne, y0, y1;
    int *left;
    bool simple;
    bool heap;
    bool is_ellipse;
    bool is_rect;
    bool noop;
    double ell_cx, ell_cy, ell_rx, ell_ry; /* or rect rx0, ry0, rx1, ry1 when is_rect */
    float f_cx, f_cy, f_rx, f_inv_rx, f_inv_ry;
} bp_clip_built;

/* Exact Jordan Curve Theorem containment test: returns true iff the closed
 * single-subpath polygon strictly contains the axis-aligned box [rx0,rx1]x[ry0,ry1]
 * (zero edges intersect the box, and the box center lies inside the polygon). */
static bool bp_path_contains_rect(const bp_path *path, bp_mat ctm, bool even_odd,
                                  double rx0, double ry0, double rx1, double ry1) {
    if (!path || path->sub_len != 1) return false;
    int n = (int)path->pt_len;
    if (n < 3 || n > 64) return false;
    double vx[64], vy[64];
    for (int i = 0; i < n; i++) {
        double ux = path->pts[i].x, uy = path->pts[i].y;
        vx[i] = ctm.a * ux + ctm.c * uy + ctm.e;
        vy[i] = ctm.b * ux + ctm.d * uy + ctm.f;
    }
    double cx = 0.5 * (rx0 + rx1), cy = 0.5 * (ry0 + ry1);
    int wn = 0;
    for (int i = 0; i < n; i++) {
        int j = (i + 1 == n) ? 0 : (i + 1);
        double x0 = vx[i], y0 = vy[i], x1 = vx[j], y1 = vy[j];
        /* Fast bbox reject for edge vs box */
        double ex0 = x0 < x1 ? x0 : x1, ex1 = x0 > x1 ? x0 : x1;
        double ey0 = y0 < y1 ? y0 : y1, ey1 = y0 > y1 ? y0 : y1;
        if (!(ex1 < rx0 || ex0 > rx1 || ey1 < ry0 || ey0 > ry1)) {
            /* Liang-Barsky exact segment-box intersection test */
            double dx = x1 - x0, dy = y1 - y0;
            double t0 = 0.0, t1 = 1.0;
            double p[4] = { -dx, dx, -dy, dy };
            double q[4] = { x0 - rx0, rx1 - x0, y0 - ry0, ry1 - y0 };
            bool hit = true;
            for (int k = 0; k < 4; k++) {
                if (p[k] == 0.0) {
                    if (q[k] < 0.0) { hit = false; break; }
                } else {
                    double r = q[k] / p[k];
                    if (p[k] < 0.0) {
                        if (r > t1) { hit = false; break; }
                        if (r > t0) t0 = r;
                    } else {
                        if (r < t0) { hit = false; break; }
                        if (r < t1) t1 = r;
                    }
                }
            }
            if (hit) return false;
        }
        /* Ray-cast at (cx, cy) along +x */
        if ((y0 <= cy && y1 > cy) || (y1 <= cy && y0 > cy)) {
            double xint = x0 + (cy - y0) * (x1 - x0) / (y1 - y0);
            if (xint > cx) wn += (y1 > y0) ? 1 : -1;
        }
    }
    return even_odd ? ((wn & 1) != 0) : (wn != 0);
}

/* Recognize closed 4-cubic or 8-cubic axis-aligned ellipses directly from raw
 * cubic control points so clip batches skip flattening, edge sorting, and AET. */
static bool bp_try_detect_ellipse(const bp_clip_batch_item *it,
                                  double *out_cx, double *out_cy,
                                  double *out_rx, double *out_ry) {
    int cn = it->raw_cn;
    if (cn != 4 && cn != 8) return false;
    bp_mat m = it->ctm;
    double sx = m.a * it->raw_mx + m.c * it->raw_my + m.e;
    double sy = m.b * it->raw_mx + m.d * it->raw_my + m.f;
    double minx = sx, maxx = sx, miny = sy, maxy = sy;
    double ex[8], ey[8];
    for (int i = 0; i < cn; i++) {
        double ux = it->raw_c[i][4], uy = it->raw_c[i][5];
        double dx = m.a * ux + m.c * uy + m.e;
        double dy = m.b * ux + m.d * uy + m.f;
        ex[i] = dx; ey[i] = dy;
        if (dx < minx) minx = dx;
        if (dx > maxx) maxx = dx;
        if (dy < miny) miny = dy;
        if (dy > maxy) maxy = dy;
    }
    /* Must be a closed loop */
    if (fabs(ex[cn - 1] - sx) > 1e-2 || fabs(ey[cn - 1] - sy) > 1e-2) return false;
    double cx = 0.5 * (minx + maxx);
    double cy = 0.5 * (miny + maxy);
    double rx = 0.5 * (maxx - minx);
    double ry = 0.5 * (maxy - miny);
    if (rx < 1.0 || ry < 1.0) return false;
    double inv_rx = 1.0 / rx, inv_ry = 1.0 / ry;
    /* Verify all endpoints and cubic midpoints lie on the axis-aligned ellipse
     * and sweep monotonically around the center using 2D cross-product sign
     * (zero trig calls). */
    double prev_x = sx, prev_y = sy;
    int sign_dir = 0;
    for (int i = 0; i < cn; i++) {
        double nx = (ex[i] - cx) * inv_rx;
        double ny = (ey[i] - cy) * inv_ry;
        if (fabs(nx * nx + ny * ny - 1.0) > 5e-4) return false;
        double cross = (prev_x - cx) * (ey[i] - cy) - (prev_y - cy) * (ex[i] - cx);
        if (fabs(cross) < 1e-6 * rx * ry) return false;
        int sd = (cross > 0.0) ? 1 : -1;
        if (sign_dir == 0) sign_dir = sd;
        else if (sd != sign_dir) return false;
        double c1x = m.a * it->raw_c[i][0] + m.c * it->raw_c[i][1] + m.e;
        double c1y = m.b * it->raw_c[i][0] + m.d * it->raw_c[i][1] + m.f;
        double c2x = m.a * it->raw_c[i][2] + m.c * it->raw_c[i][3] + m.e;
        double c2y = m.b * it->raw_c[i][2] + m.d * it->raw_c[i][3] + m.f;
        double mx = 0.125 * prev_x + 0.375 * c1x + 0.375 * c2x + 0.125 * ex[i];
        double my = 0.125 * prev_y + 0.375 * c1y + 0.375 * c2y + 0.125 * ey[i];
        double mnx = (mx - cx) * inv_rx;
        double mny = (my - cy) * inv_ry;
        if (fabs(mnx * mnx + mny * mny - 1.0) > 2e-3) return false;
        prev_x = ex[i];
        prev_y = ey[i];
    }
    *out_cx = cx; *out_cy = cy; *out_rx = rx; *out_ry = ry;
    return true;
}

static bool bp_path_is_y_monotone(const bp_path *path, bp_mat ctm) {
    if (!path || path->sub_len != 1) return false;
    int n = (int)path->pt_len;
    if (n < 3) return false;
    const bp_pt *pts = path->pts;
    int first_dir = 0, prev_dir = 0, flips = 0;
    double y_prev = ctm.b * pts[0].x + ctm.d * pts[0].y + ctm.f;
    double y_first = y_prev;
    for (int i = 1; i <= n; i++) {
        double y_cur = (i < n) ? (ctm.b * pts[i].x + ctm.d * pts[i].y + ctm.f) : y_first;
        double dy = y_cur - y_prev;
        y_prev = y_cur;
        if (dy == 0.0) continue;
        int dir = dy > 0.0 ? 1 : -1;
        if (first_dir == 0) {
            first_dir = prev_dir = dir;
        } else if (dir != prev_dir) {
            flips++;
            if (flips > 2) return false;
            prev_dir = dir;
        }
    }
    if (first_dir == 0) return false;
    if (prev_dir != first_dir) flips++;
    return flips == 2;
}

static bool bp_edges_active_le16(const bp_edge *edges, int ne) {
    if (ne <= 16) return true;
    int active[16], n = 0;
    for (int i = 0; i < ne; i++) {
        int y = (int)floorf(edges[i].ymin);
        int keep = 0;
        for (int j = 0; j < n; j++) {
            if (bp_edge_ymax(&edges[active[j]]) > (float)y) active[keep++] = active[j];
        }
        n = keep;
        if (n >= 16) return false;
        active[n++] = i;
    }
    return true;
}

static bool bp_edges_single_span_in_aa(const bp_edge *edges, int ne, bool even_odd,
                                       int w, const bp_clip_aa *aa, int y0, int y1) {
    if (!aa || aa->ay0 >= aa->ay1) return false;
    int scan0 = aa->ay0 > y0 ? aa->ay0 : y0;
    int scan1 = aa->ay1 < y1 ? aa->ay1 : y1;
    if (scan0 >= scan1) return true;
    int active[16], n = 0, ei = 0;
    while (ei < ne && edges[ei].ymin < (float)scan0) {
        if (bp_edge_ymax(&edges[ei]) > (float)scan0) {
            if (n == 16) return false;
            active[n++] = ei;
        }
        ei++;
    }
    for (int y = scan0; y < scan1; y++) {
        int keep = 0;
        for (int j = 0; j < n; j++)
            if (bp_edge_ymax(&edges[active[j]]) > (float)y) active[keep++] = active[j];
        n = keep;
        while (ei < ne && edges[ei].ymin < (float)(y + 1)) {
            if (bp_edge_ymax(&edges[ei]) > (float)y) {
                if (n == 16) return false;
                active[n++] = ei;
            }
            ei++;
        }
        if (aa->lo[y] >= aa->hi[y] || n == 0) continue;
        if (n == 2) {
            const bp_edge *p = &edges[active[0]], *q = &edges[active[1]];
            if (bp_edge_dir(p) != bp_edge_dir(q) &&
                p->ymin <= (float)y && q->ymin <= (float)y &&
                bp_edge_ymax(p) >= (float)(y + 1) && bp_edge_ymax(q) >= (float)(y + 1))
                continue;
        }
        double l[4], r[4];
        if (!clip_row_spans(edges, active, n, NULL, w, y, even_odd, l, r)) return false;
    }
    return true;
}

enum { BP_CLIP_SLAB_EDGES = 256 };

typedef struct bp_clip_build_job {
    bp_clip_batch_item *items;
    bp_clip_built *built;
    bp_edge *slab;
    int count, w, h;
    int *next_k;
    const bp_clip_aa *aa;
    bool has_act_box;
    double ax0, ay0, ax1, ay1;
} bp_clip_build_job;

static void *bp_clip_build_worker(void *arg) {
    bp_clip_build_job *j = (bp_clip_build_job *)arg;
    for (;;) {
        int k0 = __atomic_fetch_add(j->next_k, 8, __ATOMIC_RELAXED);
        if (k0 >= j->count) break;
        int k1 = k0 + 8;
        if (k1 > j->count) k1 = j->count;
        for (int k = k0; k < k1; k++) {
            bp_clip_batch_item *it = &j->items[k];
            bp_clip_built *b = &j->built[k];
            b->heap = false;
            b->is_ellipse = false;
            b->is_rect = false;
            b->noop = false;
            if (it->pre_ellipse) {
                if (j->has_act_box) {
                    /* Exact containment check for axis-aligned ellipse vs active bbox */
                    double dx0 = j->ax0 - it->ell_cx, dx1 = j->ax1 - it->ell_cx;
                    double dy0 = j->ay0 - it->ell_cy, dy1 = j->ay1 - it->ell_cy;
                    double mx = fabs(dx0) > fabs(dx1) ? fabs(dx0) : fabs(dx1);
                    double my = fabs(dy0) > fabs(dy1) ? fabs(dy0) : fabs(dy1);
                    double qx = mx / it->ell_rx, qy = my / it->ell_ry;
                    if (qx * qx + qy * qy < 0.9999) {
                        b->noop = true;
                        it->pre_ellipse = false;
                        continue;
                    }
                }
                int y0 = (int)floor(it->ell_cy - it->ell_ry);
                int y1 = (int)ceil(it->ell_cy + it->ell_ry);
                if (y0 < 0) y0 = 0;
                if (y1 > j->h) y1 = j->h;
                b->edges = NULL; b->ne = 0; b->left = NULL;
                b->y0 = y0; b->y1 = y1;
                b->is_ellipse = true;
                b->ell_cx = it->ell_cx; b->ell_cy = it->ell_cy;
                b->ell_rx = it->ell_rx; b->ell_ry = it->ell_ry;
                b->f_cx = (float)it->ell_cx; b->f_cy = (float)it->ell_cy;
                b->f_rx = (float)it->ell_rx; b->f_inv_rx = (float)(1.0 / it->ell_rx); b->f_inv_ry = (float)(1.0 / it->ell_ry);
                b->simple = true;
                it->pre_ellipse = false;
                continue;
            }
            if (it->raw_cn > 0) {
                double ecx, ecy, erx, ery;
                if (bp_try_detect_ellipse(it, &ecx, &ecy, &erx, &ery)) {
                    int y0 = (int)floor(ecy - ery);
                    int y1 = (int)ceil(ecy + ery);
                    if (y0 < 0) y0 = 0;
                    if (y1 > j->h) y1 = j->h;
                    b->edges = NULL;
                    b->ne = 0;
                    b->left = NULL;
                    b->y0 = y0;
                    b->y1 = y1;
                    b->is_ellipse = true;
                    b->ell_cx = ecx;
                    b->ell_cy = ecy;
                    b->ell_rx = erx;
                    b->ell_ry = ery;
                    b->f_cx = (float)ecx;
                    b->f_cy = (float)ecy;
                    b->f_rx = (float)erx;
                    b->f_inv_rx = (float)(1.0 / erx);
                    b->f_inv_ry = (float)(1.0 / ery);
                    b->simple = true;
                    it->raw_cn = 0;
                    continue;
                }
                bp_path_reset(&it->path);
                bp_path_move(&it->path, it->raw_mx, it->raw_my);
                for (int c = 0; c < it->raw_cn; c++) {
                    bp_path_cubic(&it->path,
                                  it->raw_c[c][0], it->raw_c[c][1],
                                  it->raw_c[c][2], it->raw_c[c][3],
                                  it->raw_c[c][4], it->raw_c[c][5], it->raw_flat);
                }
                it->raw_cn = 0;
            }
            /* Fast axis-aligned rectangle detection BEFORE general bp_path_contains_rect */
            if (it->path.sub_len == 1 && (it->path.pt_len == 4 || it->path.pt_len == 5)) {
                int np = (int)it->path.pt_len;
                double vx[5], vy[5];
                for (int pi = 0; pi < np; pi++) {
                    double ux = it->path.pts[pi].x, uy = it->path.pts[pi].y;
                    vx[pi] = it->ctm.a * ux + it->ctm.c * uy + it->ctm.e;
                    vy[pi] = it->ctm.b * ux + it->ctm.d * uy + it->ctm.f;
                }
                if (np == 5 && fabs(vx[4] - vx[0]) < 1e-6 && fabs(vy[4] - vy[0]) < 1e-6) np = 4;
                if (np == 4) {
                    bool e0h = fabs(vy[0] - vy[1]) < 1e-6;
                    bool e0v = fabs(vx[0] - vx[1]) < 1e-6;
                    bool rect_ok = (e0h && fabs(vx[1] - vx[2]) < 1e-6 && fabs(vy[2] - vy[3]) < 1e-6 && fabs(vx[3] - vx[0]) < 1e-6) ||
                                   (e0v && fabs(vy[1] - vy[2]) < 1e-6 && fabs(vx[2] - vx[3]) < 1e-6 && fabs(vy[3] - vy[0]) < 1e-6);
                    if (rect_ok) {
                        double rx0 = vx[0] < vx[2] ? vx[0] : vx[2];
                        double rx1 = vx[0] > vx[2] ? vx[0] : vx[2];
                        double ry0 = vy[0] < vy[2] ? vy[0] : vy[2];
                        double ry1 = vy[0] > vy[2] ? vy[0] : vy[2];
                        if (rx1 > rx0 && ry1 > ry0) {
                            if (j->has_act_box &&
                                rx0 <= j->ax0 && rx1 >= j->ax1 &&
                                ry0 <= j->ay0 && ry1 >= j->ay1) {
                                b->noop = true;
                                continue;
                            }
                            int y0 = (int)floor(ry0), y1 = (int)ceil(ry1);
                            if (y0 < 0) y0 = 0;
                            if (y1 > j->h) y1 = j->h;
                            b->edges = NULL; b->ne = 0; b->left = NULL;
                            b->y0 = y0; b->y1 = y1;
                            b->is_rect = true;
                            b->ell_cx = rx0; b->ell_cy = ry0;
                            b->ell_rx = rx1; b->ell_ry = ry1;
                            b->simple = true;
                            continue;
                        }
                    }
                }
            }
            if (j->has_act_box &&
                bp_path_contains_rect(&it->path, it->ctm, it->even_odd,
                                      j->ax0, j->ay0, j->ax1, j->ay1)) {
                b->noop = true;
                continue;
            }
            bp_edge *sc = j->slab ? (j->slab + (size_t)k * BP_CLIP_SLAB_EDGES) : NULL;
            int sc_cap = j->slab ? BP_CLIP_SLAB_EDGES : 0;
            b->edges = build_clipped_edges_band(&it->path, it->ctm,
                                                j->w, 0, j->h, &b->ne, &b->y0, &b->y1,
                                                &b->left, sc, sc_cap, &b->heap);
            bool sim = (b->edges != NULL && b->left == NULL &&
                        bp_edges_active_le16(b->edges, b->ne));
            if (sim && !bp_path_is_y_monotone(&it->path, it->ctm)) {
                sim = bp_edges_single_span_in_aa(b->edges, b->ne, it->even_odd,
                                                 j->w, j->aa, b->y0, b->y1);
            }
            b->simple = sim;
        }
    }
    return NULL;
}

typedef struct bp_clip_band_job {
    const bp_clip_batch_item *items;
    const bp_clip_built *built;
    int k0, k1;
    bp_surface *surf;
    const bp_clip_aa *aa_template;
    uint8_t *mask;
    bp_clip_row *rows;
    int ay0, ay1, n_bands;
    int *next_band;
    bool ok;
} bp_clip_band_job;

static void *bp_clip_band_worker(void *arg) {
    bp_clip_band_job *jb = (bp_clip_band_job *)arg;
    bp_surface *surf = jb->surf;
    uint8_t *mask = jb->mask;
    bp_clip_row *rows = jb->rows;
    int w = jb->aa_template->w, h = jb->aa_template->h;
    int span = jb->ay1 - jb->ay0;
    jb->ok = true;

#if defined(__ARM_NEON) || defined(__aarch64__)
    int kn = jb->k1 - jb->k0;
    bool all_ell_job = (kn > 0);
    for (int k = jb->k0; k < jb->k1; k++) {
        if (jb->built[k].noop || !jb->built[k].is_ellipse) { all_ell_job = false; break; }
    }
    float soa_cx[1028], soa_cy[1028], soa_irx[1028], soa_iry[1028];
    bool have_soa = (all_ell_job && kn <= 1024);
    if (have_soa) {
        for (int i = 0; i < kn; i++) {
            const bp_clip_built *b = &jb->built[jb->k0 + i];
            soa_cx[i]  = b->f_cx;
            soa_cy[i]  = b->f_cy;
            soa_irx[i] = b->f_inv_rx;
            soa_iry[i] = b->f_inv_ry;
        }
        for (int i = kn; i < ((kn + 3) & ~3); i++) {
            soa_cx[i] = 0.0f; soa_cy[i] = 0.0f; soa_irx[i] = 1e9f; soa_iry[i] = 1e9f;
        }
    }
#endif

    for (;;) {
        int bidx = __atomic_fetch_add(jb->next_band, 1, __ATOMIC_RELAXED);
        if (bidx >= jb->n_bands) break;
        int band_y0 = jb->ay0 + (span * bidx) / jb->n_bands;
        int band_y1 = jb->ay0 + (span * (bidx + 1)) / jb->n_bands;
        if (band_y0 >= band_y1) continue;

        bp_clip_aa local_aa = *jb->aa_template;
        local_aa.ay0 = band_y0;
        local_aa.ay1 = band_y1;
        bp_clip_row *dirty = rows + h + 2 * band_y0;
        uint8_t *rs = local_aa.rowstate;

#if defined(__ARM_NEON) || defined(__aarch64__)
        if (all_ell_job) {
            const float32x4_t voffs = { 0.125f, 0.375f, 0.625f, 0.875f };
            const float32x4_t vone  = vdupq_n_f32(1.0f);
            const float32x4_t vone_safe = vdupq_n_f32(0.99995f);
            const float32x4_t vzero = vdupq_n_f32(0.0f);
            const float32x4_t v4    = vdupq_n_f32(4.0f);
            const float32x4_t vhalf = vdupq_n_f32(0.5f);
            const float32x4_t v025  = vdupq_n_f32(0.25f);
            for (int y = band_y0; y < band_y1; y++) {
                int oldlo = local_aa.lo[y], oldhi = local_aa.hi[y];
                if (oldlo >= oldhi) continue;
                int rlo = rows[y].lo, rhi = rows[y].hi;
                size_t base = (size_t)y * (size_t)w;
                uint16_t * restrict row = local_aa.bits + base;
                float * restrict sum = local_aa.sum + base * 3u;
                uint8_t * restrict mrow = mask + base;
                uint8_t * restrict pxrow = surf->rgba8_direct + 4u * base;
                int32x4_t cql = vdupq_n_s32(oldlo << 2);
                int32x4_t cqr = vdupq_n_s32((oldhi << 2) - 1);
                float32x4_t vxl = vmulq_f32(vaddq_f32(vcvtq_f32_s32(cql), vhalf), v025);
                float32x4_t vxr = vmulq_f32(vaddq_f32(vcvtq_f32_s32(cqr), vhalf), v025);
                float32x4_t vys = vaddq_f32(vdupq_n_f32((float)y), voffs);
                const float32x4_t vrym = vdupq_n_f32((float)y + 0.5f);
                const float32x4_t vryh = vdupq_n_f32(0.375f);
                float xl_min = vminvq_f32(vxl), xr_max = vmaxvq_f32(vxr);
                float32x4_t vrxm = vdupq_n_f32(0.5f * (xl_min + xr_max));
                float32x4_t vrxh = vdupq_n_f32(0.5f * (xr_max - xl_min));

                for (int k = jb->k0; k < jb->k1; k++) {
                    if (have_soa && rs[y] != 0) {
                        int i0 = k - jb->k0;
                        while (i0 + 4 <= kn) {
                            float32x4_t cx4 = vld1q_f32(soa_cx + i0);
                            float32x4_t cy4 = vld1q_f32(soa_cy + i0);
                            float32x4_t irx4 = vld1q_f32(soa_irx + i0);
                            float32x4_t iry4 = vld1q_f32(soa_iry + i0);
                            float32x4_t dx = vmulq_f32(vaddq_f32(vabdq_f32(cx4, vrxm), vrxh), irx4);
                            float32x4_t dy = vmulq_f32(vaddq_f32(vabdq_f32(cy4, vrym), vryh), iry4);
                            uint32x4_t vin = vcleq_f32(vmlaq_f32(vmulq_f32(dx, dx), dy, dy), vone_safe);
                            if (vminvq_u32(vin) != 0u) { i0 += 4; continue; }
                            uint32_t vm[4];
                            vst1q_u32(vm, vin);
                            if (vm[0]) { i0++; if (vm[1]) { i0++; if (vm[2]) i0++; } }
                            break;
                        }
                        k = jb->k0 + i0;
                        if (k >= jb->k1) break;
                    }
                    const bp_clip_built *b = &jb->built[k];
                    const bp_clip_batch_item *it = &jb->items[k];
                    if (y < b->y0 || y >= b->y1) {
                        local_aa.have_color = it->have_color;
                        local_aa.color[0] = it->prev_color_f[0];
                        local_aa.color[1] = it->prev_color_f[1];
                        local_aa.color[2] = it->prev_color_f[2];
                        if (rs[y] == 0) { rs[y] = 2; oldlo = oldhi = 0; }
                        else if (oldlo < oldhi) {
                            local_aa.lo[y] = oldlo; local_aa.hi[y] = oldhi;
                            aa_clear_row(&local_aa, surf, w, y);
                            oldlo = local_aa.lo[y]; oldhi = local_aa.hi[y];
                        }
                        if (rlo < rhi) {
                            const uint8_t *prev = it->prev_color[3] ? it->prev_color : NULL;
                            clip_retire(mrow, pxrow, rlo, rhi, prev);
                            rhi = rlo;
                        }
                        break;
                    }
                    if (rs[y] == 0) rs[y] = 1;
                    /* Exact per-subrow sqrt-free containment test: if all 4 subrows' outermost
                     * live quarter-pixel centers (vxl, vxr) are strictly inside ellipse k, skip! */
                    float32x4_t vcx = vdupq_n_f32(b->f_cx);
                    float32x4_t vdy = vmulq_f32(vsubq_f32(vys, vdupq_n_f32(b->f_cy)), vdupq_n_f32(b->f_inv_ry));
                    float32x4_t vdy2 = vmulq_f32(vdy, vdy);
                    float32x4_t virx = vdupq_n_f32(b->f_inv_rx);
                    float32x4_t vdxl = vmulq_f32(vsubq_f32(vxl, vcx), virx);
                    float32x4_t vdxr = vmulq_f32(vsubq_f32(vxr, vcx), virx);
                    uint32x4_t vin_l = vcleq_f32(vmlaq_f32(vdy2, vdxl, vdxl), vone);
                    uint32x4_t vin_r = vcleq_f32(vmlaq_f32(vdy2, vdxr, vdxr), vone);
                    if (vminvq_u32(vandq_u32(vin_l, vin_r)) != 0u) continue;

                    float32x4_t vq  = vsubq_f32(vone, vdy2);
                    uint32x4_t  vpos = vcgtq_f32(vq, vzero);
                    float32x4_t vdx = vmulq_f32(vdupq_n_f32(b->f_rx), vsqrtq_f32(vmaxq_f32(vq, vzero)));
                    float32x4_t vl  = vsubq_f32(vcx, vdx);
                    float32x4_t vr  = vaddq_f32(vcx, vdx);
                    if (vminvq_u32(vpos) != 0u) {
                        int32x4_t nql = vcvtpq_s32_f32(vsubq_f32(vmulq_f32(vl, v4), vhalf));
                        int32x4_t nqr = vcvtmq_s32_f32(vsubq_f32(vmulq_f32(vr, v4), vhalf));
                        uint32x4_t keep = vandq_u32(vcleq_s32(nql, cql), vcgeq_s32(nqr, cqr));
                        if (vminvq_u32(keep) != 0u) continue;
                        int32x4_t uql = vmaxq_s32(cql, nql);
                        int32x4_t uqr = vminq_s32(cqr, nqr);
                        int32_t dql_max = vmaxvq_s32(vsubq_s32(uql, cql));
                        int32_t dqr_max = vmaxvq_s32(vsubq_s32(cqr, uqr));
                        int32_t min_rem = vminvq_s32(vsubq_s32(uqr, uql));
                        if (dql_max <= 8 && dqr_max <= 8 && min_rem >= 0 && it->have_color) {
                            int32_t oql_a[4], oqr_a[4], uql_a[4], uqr_a[4];
                            vst1q_s32(oql_a, cql); vst1q_s32(oqr_a, cqr);
                            vst1q_s32(uql_a, uql); vst1q_s32(uqr_a, uqr);
                            cql = uql; cqr = uqr;
                            vxl = vmulq_f32(vaddq_f32(vcvtq_f32_s32(cql), vhalf), v025);
                            vxr = vmulq_f32(vaddq_f32(vcvtq_f32_s32(cqr), vhalf), v025);
                            xl_min = vminvq_f32(vxl); xr_max = vmaxvq_f32(vxr);
                            vrxm = vdupq_n_f32(0.5f * (xl_min + xr_max));
                            vrxh = vdupq_n_f32(0.5f * (xr_max - xl_min));
                            const float cr = it->prev_color_f[0], cg = it->prev_color_f[1], cb = it->prev_color_f[2];
                            for (int s = 0; s < 4; s++) {
                                int sh = s << 2;
                                for (int q = oql_a[s]; q < uql_a[s]; q++) {
                                    int px = q >> 2;
                                    if (px >= oldlo && px < oldhi) {
                                        uint16_t bit = (uint16_t)(1u << (sh | (q & 3)));
                                        if (row[px] & bit) {
                                            row[px] &= (uint16_t)~bit;
                                            float *ds = sum + (size_t)px * 3u;
                                            ds[0] += cr; ds[1] += cg; ds[2] += cb;
                                        }
                                    }
                                }
                                for (int q = uqr_a[s] + 1; q <= oqr_a[s]; q++) {
                                    int px = q >> 2;
                                    if (px >= oldlo && px < oldhi) {
                                        uint16_t bit = (uint16_t)(1u << (sh | (q & 3)));
                                        if (row[px] & bit) {
                                            row[px] &= (uint16_t)~bit;
                                            float *ds = sum + (size_t)px * 3u;
                                            ds[0] += cr; ds[1] += cg; ds[2] += cb;
                                        }
                                    }
                                }
                            }
                            while (oldlo < oldhi && row[oldlo] == 0) oldlo++;
                            while (oldhi > oldlo && row[oldhi - 1] == 0) oldhi--;
                            if (rlo < rhi) {
                                int mid_l = (uql_a[1] + uql_a[2]) >> 1;
                                int mid_r = (uqr_a[1] + uqr_a[2]) >> 1;
                                int nrlo = (mid_l + 2) >> 2;
                                int nrhi = (mid_r + 2) >> 2;
                                if (nrlo < rlo) nrlo = rlo;
                                if (nrhi > rhi) nrhi = rhi;
                                if (nrlo > nrhi) nrhi = nrlo;
                                if (nrlo != rlo || nrhi != rhi) {
                                    const uint8_t *prev = it->prev_color[3] ? it->prev_color : NULL;
                                    clip_retire(mrow, pxrow, rlo, nrlo, prev);
                                    clip_retire(mrow, pxrow, nrhi, rhi, prev);
                                    rlo = nrlo; rhi = nrhi;
                                }
                            }
                            if (oldlo >= oldhi) break;
                            continue;
                        }
                        cql = uql; cqr = uqr;
                        vxl = vmulq_f32(vaddq_f32(vcvtq_f32_s32(cql), vhalf), v025);
                        vxr = vmulq_f32(vaddq_f32(vcvtq_f32_s32(cqr), vhalf), v025);
                        xl_min = vminvq_f32(vxl); xr_max = vmaxvq_f32(vxr);
                        vrxm = vdupq_n_f32(0.5f * (xl_min + xr_max));
                        vrxh = vdupq_n_f32(0.5f * (xr_max - xl_min));
                    } else {
                        /* Cap row: refresh outer bounds after aa_process_row_lr */
                        cql = vdupq_n_s32(oldlo << 2);
                        cqr = vdupq_n_s32((oldhi << 2) - 1);
                    }
                    /* General fallback for large trims or top/bottom cap rows */
                    local_aa.have_color = it->have_color;
                    local_aa.color[0] = it->prev_color_f[0];
                    local_aa.color[1] = it->prev_color_f[1];
                    local_aa.color[2] = it->prev_color_f[2];
                    local_aa.lo[y] = oldlo; local_aa.hi[y] = oldhi;
                    double l[4], r[4];
                    float lf[4], rf[4];
                    uint32_t pm[4];
                    vst1q_f32(lf, vl); vst1q_f32(rf, vr); vst1q_u32(pm, vpos);
                    for (int s = 0; s < 4; s++) {
                        if (pm[s]) { l[s] = (double)lf[s]; r[s] = (double)rf[s]; }
                        else { l[s] = 1.0; r[s] = 0.0; }
                    }
                    if (!aa_process_row_lr(&local_aa, surf, w, y, oldlo, oldhi, l, r)) {
                        jb->ok = false;
                        return NULL;
                    }
                    oldlo = local_aa.lo[y]; oldhi = local_aa.hi[y];
                    if (vminvq_u32(vpos) == 0u && oldlo < oldhi) {
                        cql = vdupq_n_s32(oldlo << 2);
                        cqr = vdupq_n_s32((oldhi << 2) - 1);
                        vxl = vmulq_f32(vaddq_f32(vcvtq_f32_s32(cql), vhalf), v025);
                        vxr = vmulq_f32(vaddq_f32(vcvtq_f32_s32(cqr), vhalf), v025);
                        xl_min = vminvq_f32(vxl); xr_max = vmaxvq_f32(vxr);
                        vrxm = vdupq_n_f32(0.5f * (xl_min + xr_max));
                        vrxh = vdupq_n_f32(0.5f * (xr_max - xl_min));
                    }
                    if (rlo < rhi) {
                        int nrlo = rlo, nrhi = rhi;
                        if (clip_row_from_aa_spans(rlo, rhi, l, r, &nrlo, &nrhi) &&
                            (nrlo != rlo || nrhi != rhi)) {
                            const uint8_t *prev = it->prev_color[3] ? it->prev_color : NULL;
                            clip_retire(mrow, pxrow, rlo, nrlo, prev);
                            clip_retire(mrow, pxrow, nrhi, rhi, prev);
                            rlo = nrlo; rhi = nrhi;
                        }
                    }
                    if (oldlo >= oldhi) break;
                }
                local_aa.lo[y] = oldlo;
                local_aa.hi[y] = oldhi;
                rows[y] = (bp_clip_row){ rlo, rhi };
            }
            continue;
        }
#endif
        int band_h = band_y1 - band_y0;
        int32_t cur_ql_buf[64 * 4];
        int32_t cur_qr_buf[64 * 4];
        bool use_qtrack = (band_h <= 64);
        if (use_qtrack) {
            for (int r = 0; r < band_h; r++) {
                int y = band_y0 + r;
                int lo4 = local_aa.lo[y] << 2;
                int hi4 = (local_aa.hi[y] << 2) - 1;
                cur_ql_buf[r * 4 + 0] = lo4; cur_ql_buf[r * 4 + 1] = lo4;
                cur_ql_buf[r * 4 + 2] = lo4; cur_ql_buf[r * 4 + 3] = lo4;
                cur_qr_buf[r * 4 + 0] = hi4; cur_qr_buf[r * 4 + 1] = hi4;
                cur_qr_buf[r * 4 + 2] = hi4; cur_qr_buf[r * 4 + 3] = hi4;
            }
        }

        for (int k = jb->k0; k < jb->k1; k++) {
            if (local_aa.ay0 >= local_aa.ay1) break;
            const bp_clip_batch_item *it = &jb->items[k];
            const bp_clip_built *b = &jb->built[k];
            if (b->noop) continue;
            local_aa.have_color = it->have_color;
            local_aa.color[0] = it->prev_color_f[0];
            local_aa.color[1] = it->prev_color_f[1];
            local_aa.color[2] = it->prev_color_f[2];
            const uint8_t *previous = it->prev_color[3] ? it->prev_color : NULL;

            int scan0 = local_aa.ay0 > b->y0 ? local_aa.ay0 : b->y0;
            int scan1 = local_aa.ay1 < b->y1 ? local_aa.ay1 : b->y1;
            if (scan0 > scan1) scan0 = scan1;
            int ndirty = 0;

            for (int y = local_aa.ay0; y < scan0; y++) {
                if (rs[y] == 0) { rs[y] = 2; local_aa.lo[y] = local_aa.hi[y] = 0; }
                else if (local_aa.lo[y] < local_aa.hi[y]) aa_clear_row(&local_aa, surf, w, y);
                if (rows[y].lo < rows[y].hi) stage_binary_row(rows, dirty, &ndirty, y, rows[y].lo, rows[y].lo);
            }
            for (int y = scan1; y < local_aa.ay1; y++) {
                if (rs[y] == 0) { rs[y] = 2; local_aa.lo[y] = local_aa.hi[y] = 0; }
                else if (local_aa.lo[y] < local_aa.hi[y]) aa_clear_row(&local_aa, surf, w, y);
                if (rows[y].lo < rows[y].hi) stage_binary_row(rows, dirty, &ndirty, y, rows[y].lo, rows[y].lo);
            }
            for (int y = scan0; y < scan1; y++) if (rs[y] == 0) rs[y] = 1;

            if (scan0 < scan1 && b->is_rect) {
                const double rx0 = b->ell_cx, ry0 = b->ell_cy, rx1 = b->ell_rx, ry1 = b->ell_ry;
                const double l4[4] = { rx0, rx0, rx0, rx0 };
                const double r4[4] = { rx1, rx1, rx1, rx1 };
                for (int y = scan0; y < scan1; y++) {
                    int oldlo = local_aa.lo[y], oldhi = local_aa.hi[y];
                    if (oldlo >= oldhi) continue;
                    bool full_y = ((double)y + 0.125 >= ry0 && (double)y + 0.875 <= ry1);
                    if (full_y && rx0 <= (double)oldlo + 0.125 && rx1 >= (double)oldhi - 0.125) {
                        bp_clip_row oldr = rows[y];
                        if (oldr.lo >= oldr.hi || (rx0 <= (double)oldr.lo + 0.125 && rx1 >= (double)oldr.hi - 0.125))
                            continue;
                    }
                    double l[4], r[4];
                    if (full_y) {
                        memcpy(l, l4, sizeof(l));
                        memcpy(r, r4, sizeof(r));
                    } else {
                        for (int s = 0; s < 4; s++) {
                            double sy = (double)y + 0.125 + 0.25 * (double)s;
                            if (sy >= ry0 && sy <= ry1) { l[s] = rx0; r[s] = rx1; }
                            else { l[s] = 1.0; r[s] = 0.0; }
                        }
                    }
                    if (!aa_process_row_lr(&local_aa, surf, w, y, oldlo, oldhi, l, r)) {
                        jb->ok = false;
                        return NULL;
                    }
                    bp_clip_row oldr = rows[y];
                    if (oldr.lo < oldr.hi) {
                        int nlo = oldr.lo, nhi = oldr.hi;
                        if (clip_row_from_aa_spans(oldr.lo, oldr.hi, l, r, &nlo, &nhi) &&
                            (nlo != oldr.lo || nhi != oldr.hi)) {
                            stage_binary_row(rows, dirty, &ndirty, y, nlo, nhi);
                        }
                    }
                }
            } else if (scan0 < scan1 && b->is_ellipse) {
                const float cx = (float)b->ell_cx, cy = (float)b->ell_cy;
                const float rx = (float)b->ell_rx, ry = (float)b->ell_ry;
                const float inv_ry = 1.0f / ry;
                int yy = scan0;
                while (yy < scan1) {
                    int blk = scan1 - yy;
                    if (blk > 16) blk = 16;
                    int min_a = 0x7fffffff, max_b = -0x7fffffff;
                    bool any = false;
                    for (int t = 0; t < blk; t++) {
                        int ta = local_aa.lo[yy + t], tb = local_aa.hi[yy + t];
                        if (ta >= tb) continue;
                        any = true;
                        if (ta < min_a) min_a = ta;
                        if (tb > max_b) max_b = tb;
                    }
                    if (!any) { yy += blk; continue; }
                    float dy0 = fabsf(((float)yy + 0.125f) - cy) * inv_ry;
                    float dy1 = fabsf(((float)(yy + blk) - 0.125f) - cy) * inv_ry;
                    float dym = dy0 > dy1 ? dy0 : dy1;
                    if (dym < 1.0f) {
                        float dx_min = rx * sqrtf(1.0f - dym * dym);
                        if (cx - dx_min <= (float)min_a + 0.125f &&
                            cx + dx_min >= (float)max_b - 0.125f) {
                            yy += blk;
                            continue;
                        }
                    }
#if defined(__ARM_NEON) || defined(__aarch64__)
                    const float32x4_t voffs = { 0.125f, 0.375f, 0.625f, 0.875f };
                    const float32x4_t vcy = vdupq_n_f32(cy);
                    const float32x4_t vinv_ry = vdupq_n_f32(inv_ry);
                    const float32x4_t vcx = vdupq_n_f32(cx);
                    const float32x4_t vrx = vdupq_n_f32(rx);
                    const float32x4_t vone = vdupq_n_f32(1.0f);
                    const float32x4_t vzero = vdupq_n_f32(0.0f);
                    const float32x4_t v4 = vdupq_n_f32(4.0f);
                    const float32x4_t vhalf = vdupq_n_f32(0.5f);
#endif
                    for (int t = 0; t < blk; t++) {
                        int y = yy + t;
                        int oldlo = local_aa.lo[y], oldhi = local_aa.hi[y];
                        if (oldlo >= oldhi) continue;
                        double l[4], r[4];
#if defined(__ARM_NEON) || defined(__aarch64__)
                        float32x4_t vys = vaddq_f32(vdupq_n_f32((float)y), voffs);
                        float32x4_t vdy = vmulq_f32(vsubq_f32(vys, vcy), vinv_ry);
                        float32x4_t vq  = vmlsq_f32(vone, vdy, vdy);
                        uint32x4_t  vpos = vcgtq_f32(vq, vzero);
                        float32x4_t vdx = vmulq_f32(vrx, vsqrtq_f32(vmaxq_f32(vq, vzero)));
                        float32x4_t vl  = vsubq_f32(vcx, vdx);
                        float32x4_t vr  = vaddq_f32(vcx, vdx);
                        if (use_qtrack && vminvq_u32(vpos) != 0u) {
                            int ridx = (y - band_y0) * 4;
                            int32x4_t cql = vld1q_s32(cur_ql_buf + ridx);
                            int32x4_t cqr = vld1q_s32(cur_qr_buf + ridx);
                            int32x4_t nql = vcvtpq_s32_f32(vsubq_f32(vmulq_f32(vl, v4), vhalf));
                            int32x4_t nqr = vcvtmq_s32_f32(vsubq_f32(vmulq_f32(vr, v4), vhalf));
                            uint32x4_t keep = vandq_u32(vcleq_s32(nql, cql), vcgeq_s32(nqr, cqr));
                            if (vminvq_u32(keep) != 0u) continue;
                            int32x4_t uql = vmaxq_s32(cql, nql);
                            int32x4_t uqr = vminq_s32(cqr, nqr);
                            vst1q_s32(cur_ql_buf + ridx, uql);
                            vst1q_s32(cur_qr_buf + ridx, uqr);
                            /* Fast incremental subpixel retirement when the clip only trims a few
                             * quarter-pixels on this row (the common case for dense nested clips). */
                            int32_t dql_max = vmaxvq_s32(vsubq_s32(uql, cql));
                            int32_t dqr_max = vmaxvq_s32(vsubq_s32(cqr, uqr));
                            int32_t min_rem = vminvq_s32(vsubq_s32(uqr, uql));
                            if (dql_max <= 8 && dqr_max <= 8 && min_rem >= 0 && local_aa.have_color) {
                                int32_t oql_a[4], oqr_a[4], uql_a[4], uqr_a[4];
                                vst1q_s32(oql_a, cql); vst1q_s32(oqr_a, cqr);
                                vst1q_s32(uql_a, uql); vst1q_s32(uqr_a, uqr);
                                size_t base = (size_t)y * (size_t)w;
                                uint16_t * restrict row = local_aa.bits + base;
                                float * restrict sum = local_aa.sum + base * 3u;
                                const float cr = local_aa.color[0], cg = local_aa.color[1], cb = local_aa.color[2];
                                for (int s = 0; s < 4; s++) {
                                    int sh = s << 2;
                                    for (int q = oql_a[s]; q < uql_a[s]; q++) {
                                        int px = q >> 2;
                                        if (px >= oldlo && px < oldhi) {
                                            uint16_t bit = (uint16_t)(1u << (sh | (q & 3)));
                                            if (row[px] & bit) {
                                                row[px] &= (uint16_t)~bit;
                                                float *ds = sum + (size_t)px * 3u;
                                                ds[0] += cr; ds[1] += cg; ds[2] += cb;
                                            }
                                        }
                                    }
                                    for (int q = uqr_a[s] + 1; q <= oqr_a[s]; q++) {
                                        int px = q >> 2;
                                        if (px >= oldlo && px < oldhi) {
                                            uint16_t bit = (uint16_t)(1u << (sh | (q & 3)));
                                            if (row[px] & bit) {
                                                row[px] &= (uint16_t)~bit;
                                                float *ds = sum + (size_t)px * 3u;
                                                ds[0] += cr; ds[1] += cg; ds[2] += cb;
                                            }
                                        }
                                    }
                                }
                                int nlo = oldlo, nhi = oldhi;
                                while (nlo < nhi && row[nlo] == 0) nlo++;
                                while (nhi > nlo && row[nhi - 1] == 0) nhi--;
                                local_aa.lo[y] = nlo;
                                local_aa.hi[y] = nhi;
                                bp_clip_row oldr = rows[y];
                                if (oldr.lo < oldr.hi) {
                                    /* Center-sample y + 0.5 for binary rows[y] */
                                    int mid_l = (uql_a[1] + uql_a[2]) >> 1;
                                    int mid_r = (uqr_a[1] + uqr_a[2]) >> 1;
                                    int rlo = (mid_l + 2) >> 2;
                                    int rhi = (mid_r + 2) >> 2;
                                    if (rlo < oldr.lo) rlo = oldr.lo;
                                    if (rhi > oldr.hi) rhi = oldr.hi;
                                    if (rlo > rhi) rhi = rlo;
                                    if (rlo != oldr.lo || rhi != oldr.hi) {
                                        stage_binary_row(rows, dirty, &ndirty, y, rlo, rhi);
                                    }
                                }
                                continue;
                            }
                        }
                        float lf[4], rf[4];
                        uint32_t pm[4];
                        vst1q_f32(lf, vl);
                        vst1q_f32(rf, vr);
                        vst1q_u32(pm, vpos);
                        for (int s = 0; s < 4; s++) {
                            if (pm[s]) { l[s] = (double)lf[s]; r[s] = (double)rf[s]; }
                            else { l[s] = 1.0; r[s] = 0.0; }
                        }
#else
                        for (int s = 0; s < 4; s++) {
                            float dy = ((float)y + 0.125f + 0.25f * (float)s - cy) * inv_ry;
                            float q = 1.0f - dy * dy;
                            if (q > 0.0f) {
                                float dx = rx * sqrtf(q);
                                l[s] = (double)(cx - dx);
                                r[s] = (double)(cx + dx);
                            } else {
                                l[s] = 1.0;
                                r[s] = 0.0;
                            }
                        }
#endif
                        if (!aa_process_row_lr(&local_aa, surf, w, y, oldlo, oldhi, l, r)) {
                            jb->ok = false;
                            return NULL;
                        }
                        bp_clip_row oldr = rows[y];
                        if (oldr.lo < oldr.hi) {
                            double lmaxd = l[0] > l[3] ? l[0] : l[3];
                            double rmind = r[0] < r[3] ? r[0] : r[3];
                            if (!(lmaxd <= (double)oldr.lo + 0.125 && rmind >= (double)oldr.hi - 0.125)) {
                                int nlo = oldr.lo, nhi = oldr.hi;
                                if (clip_row_from_aa_spans(oldr.lo, oldr.hi, l, r, &nlo, &nhi) &&
                                    (nlo != oldr.lo || nhi != oldr.hi)) {
                                    stage_binary_row(rows, dirty, &ndirty, y, nlo, nhi);
                                }
                            }
                        }
                    }
                    yy += blk;
                }
            } else if (scan0 < scan1) {
                const bp_edge *edges = b->edges;
                int ne = b->ne;
                int active[16], n = 0, ei = 0;
                while (ei < ne && edges[ei].ymin < (float)scan0) {
                    if (bp_edge_ymax(&edges[ei]) > (float)scan0) {
                        if (n == 16) { jb->ok = false; return NULL; }
                        active[n++] = ei;
                    }
                    ei++;
                }
                int y = scan0;
                while (y < scan1) {
                    int keep = 0;
                    for (int j = 0; j < n; j++)
                        if (bp_edge_ymax(&edges[active[j]]) > (float)y) active[keep++] = active[j];
                    n = keep;
                    while (ei < ne && edges[ei].ymin < (float)(y + 1)) {
                        if (bp_edge_ymax(&edges[ei]) > (float)y) {
                            if (n == 16) { jb->ok = false; return NULL; }
                            active[n++] = ei;
                        }
                        ei++;
                    }
                    int R = scan1 - y;
                    if (ei < ne) {
                        double t = edges[ei].ymin;
                        int ya = t >= (double)scan1 ? scan1 : (int)floor(t);
                        if (ya > y) { int r = ya - y; if (r < R) R = r; }
                    }
                    for (int j = 0; j < n; j++) {
                        double ym = bp_edge_ymax(&edges[active[j]]);
                        int yr = ym >= (double)scan1 ? scan1 : (int)ceil(ym);
                        if (yr > y) { int r = yr - y; if (r < R) R = r; }
                    }
                    if (R < 1) R = 1;
                    bool linear2 = false;
                    const bp_edge *Le = NULL, *Re = NULL;
                    if (n == 2 && !b->left) {
                        const bp_edge *p = &edges[active[0]], *q = &edges[active[1]];
                        double yt = (double)y + 0.125, yb = (double)y + R - 0.125;
                        if (bp_edge_dir(p) != bp_edge_dir(q) &&
                            p->ymin <= yt && q->ymin <= yt &&
                            bp_edge_ymax(p) > yb && bp_edge_ymax(q) > yb) {
                            double px0 = (double)p->x0 + (yt - (double)p->ymin) * (double)p->dx_dy;
                            double qx0 = (double)q->x0 + (yt - (double)q->ymin) * (double)q->dx_dy;
                            double px1 = (double)p->x0 + (yb - (double)p->ymin) * (double)p->dx_dy;
                            double qx1 = (double)q->x0 + (yb - (double)q->ymin) * (double)q->dx_dy;
                            if (px0 != qx0 && px1 != qx1 && ((px0 < qx0) == (px1 < qx1))) {
                                Le = px0 < qx0 ? p : q;
                                Re = px0 < qx0 ? q : p;
                                linear2 = true;
                            }
                        }
                    }
                    int yend = y + R;
                    int yy = y;
                    while (yy < yend) {
                        int blk = yend - yy;
                        if (blk > 16) blk = 16;
                        if (linear2) {
                            int min_a = 0x7fffffff, max_b = -0x7fffffff;
                            bool any = false;
                            for (int t = 0; t < blk; t++) {
                                int ta = local_aa.lo[yy + t], tb = local_aa.hi[yy + t];
                                if (ta >= tb) continue;
                                any = true;
                                if (ta < min_a) min_a = ta;
                                if (tb > max_b) max_b = tb;
                            }
                            if (!any) { yy += blk; continue; }
                            double yt = (double)yy + 0.125, yb = (double)yy + blk - 0.125;
                            double l0 = (double)Le->x0 + (yt - (double)Le->ymin) * (double)Le->dx_dy;
                            double l1 = (double)Le->x0 + (yb - (double)Le->ymin) * (double)Le->dx_dy;
                            double lmaxb = l0 > l1 ? l0 : l1;
                            double r0 = (double)Re->x0 + (yt - (double)Re->ymin) * (double)Re->dx_dy;
                            double r1 = (double)Re->x0 + (yb - (double)Re->ymin) * (double)Re->dx_dy;
                            double rminb = r0 < r1 ? r0 : r1;
                            if (lmaxb <= (double)min_a + 0.125 && rminb >= (double)max_b - 0.125) {
                                yy += blk;
                                continue;
                            }
                        }
                        for (int t = 0; t < blk; t++) {
                            if (!aa_rows_apply(&local_aa, surf, w, yy + t, linear2, Le, Re,
                                               edges, active, n, b->left, it->even_odd,
                                               rows, dirty, &ndirty)) {
                                jb->ok = false;
                                return NULL;
                            }
                        }
                        yy += blk;
                    }
                    y = yend;
                }
            }
            {
                int n0 = local_aa.ay0, n1 = local_aa.ay1;
                while (n0 < n1 && local_aa.lo[n0] >= local_aa.hi[n0]) n0++;
                while (n1 > n0 && local_aa.lo[n1 - 1] >= local_aa.hi[n1 - 1]) n1--;
                local_aa.ay0 = n0;
                local_aa.ay1 = n1;
            }
            for (int i = 0; i < ndirty; i++) {
                int y2 = dirty[2 * i].lo;
                int nlo = dirty[2 * i].hi, nhi = dirty[2 * i + 1].lo;
                bp_clip_row old = rows[y2];
                size_t off = (size_t)y2 * (size_t)w;
                clip_retire(mask + off, surf->rgba8_direct + 4 * off, old.lo, nlo, previous);
                clip_retire(mask + off, surf->rgba8_direct + 4 * off, nhi, old.hi, previous);
                rows[y2] = (bp_clip_row){nlo, nhi};
            }
        }
    }
    return NULL;
}

bool bp_clip_aa_shrink_batch(bp_clip_batch_item *items, int count,
                             bp_surface *surf, bp_clip_aa *aa, uint8_t *mask,
                             bp_clip_row *rows, int *act_y0, int *act_y1,
                             int num_threads, bool *aa_ok) {
    if (aa_ok) *aa_ok = true;
    if (count <= 0) return true;
    if (!aa || !surf || !surf->rgba8_direct || !rows) {
        if (aa_ok) *aa_ok = false;
        return false;
    }
    bp_surface_ensure_bg(surf);

    /* Save caller's latest color (it may have changed after the last queued clip). */
    bool saved_have = aa->have_color;
    float saved_col[3] = { aa->color[0], aa->color[1], aa->color[2] };

    bool all_pre_ell = true;
    bool all_raw_ell_cand = true;
    for (int i = 0; i < count; i++) {
        if (!items[i].pre_ellipse) all_pre_ell = false;
        if (!items[i].pre_ellipse && items[i].raw_cn != 4 && items[i].raw_cn != 8) all_raw_ell_cand = false;
    }

    int nt = num_threads;
    if (nt > BP_POOL_MAX_WORKERS + 1) nt = BP_POOL_MAX_WORKERS + 1;
    if (!all_pre_ell && (nt <= 1 || count < 4 || aa->ay1 - aa->ay0 < 32)) {
        bool all_ok = true;
        for (int k = 0; k < count; k++) {
            if (items[k].pre_ellipse) {
                /* Reconstruct 4-cubic ellipse path for sequential fallback */
                bp_path_reset(&items[k].path);
                const double kap = 0.5522847498307933984;
                double cx = items[k].ell_cx, cy = items[k].ell_cy;
                double rx = items[k].ell_rx, ry = items[k].ell_ry;
                double kx = rx * kap, ky = ry * kap;
                bp_path_move(&items[k].path, cx + rx, cy);
                bp_path_cubic(&items[k].path, cx + rx, cy + ky, cx + kx, cy + ry, cx, cy + ry, 0.25);
                bp_path_cubic(&items[k].path, cx - kx, cy + ry, cx - rx, cy + ky, cx - rx, cy, 0.25);
                bp_path_cubic(&items[k].path, cx - rx, cy - ky, cx - kx, cy - ry, cx, cy - ry, 0.25);
                bp_path_cubic(&items[k].path, cx + kx, cy - ry, cx + rx, cy - ky, cx + rx, cy, 0.25);
                bp_path_close(&items[k].path);
                items[k].ctm = (bp_mat){1.0, 0.0, 0.0, 1.0, 0.0, 0.0};
                items[k].pre_ellipse = false;
            } else if (items[k].raw_cn > 0) {
                bp_path_reset(&items[k].path);
                bp_path_move(&items[k].path, items[k].raw_mx, items[k].raw_my);
                for (int c = 0; c < items[k].raw_cn; c++) {
                    bp_path_cubic(&items[k].path,
                                  items[k].raw_c[c][0], items[k].raw_c[c][1],
                                  items[k].raw_c[c][2], items[k].raw_c[c][3],
                                  items[k].raw_c[c][4], items[k].raw_c[c][5],
                                  items[k].raw_flat);
                }
                items[k].raw_cn = 0;
            }
            aa->have_color = items[k].have_color;
            aa->color[0] = items[k].prev_color_f[0];
            aa->color[1] = items[k].prev_color_f[1];
            aa->color[2] = items[k].prev_color_f[2];
            bool ok_k = true;
            if (!bp_clip_aa_shrink_rows(&items[k].path, items[k].ctm, items[k].even_odd,
                                        surf, aa, mask, rows,
                                        items[k].prev_color[3] ? items[k].prev_color : NULL,
                                        act_y0, act_y1, &ok_k)) {
                if (!ok_k && aa_ok) *aa_ok = false;
                all_ok = false;
                break;
            }
            if (!ok_k && aa_ok) *aa_ok = false;
        }
        aa->have_color = saved_have;
        aa->color[0] = saved_col[0]; aa->color[1] = saved_col[1]; aa->color[2] = saved_col[2];
        return all_ok;
    }

    static _Thread_local bp_clip_built *tl_built = NULL;
    static _Thread_local int tl_built_cap = 0;
    static _Thread_local bp_edge *tl_slab = NULL;
    static _Thread_local size_t tl_slab_cap = 0;

    if (count > tl_built_cap) {
        bp_clip_built *nb = (bp_clip_built *)realloc(tl_built, (size_t)count * sizeof(*nb));
        if (!nb) {
            aa->have_color = saved_have;
            aa->color[0] = saved_col[0]; aa->color[1] = saved_col[1]; aa->color[2] = saved_col[2];
            return bp_clip_aa_shrink_batch(items, count, surf, aa, mask, rows, act_y0, act_y1, 1, aa_ok);
        }
        tl_built = nb;
        tl_built_cap = count;
    }
    bp_clip_built *built = tl_built;
    memset(built, 0, (size_t)count * sizeof(*built));

    bp_edge *slab = NULL;
    if (all_pre_ell) {
        /* All clips already detected as ellipses in parallel tokenizer: skip Phase 1 pool & 3MB slab! */
        for (int i = 0; i < count; i++) {
            bp_clip_batch_item *it = &items[i];
            bp_clip_built *b = &built[i];
            int y0 = (int)floor(it->ell_cy - it->ell_ry);
            int y1 = (int)ceil(it->ell_cy + it->ell_ry);
            if (y0 < 0) y0 = 0;
            if (y1 > surf->h) y1 = surf->h;
            b->y0 = y0; b->y1 = y1;
            b->is_ellipse = true;
            b->ell_cx = it->ell_cx; b->ell_cy = it->ell_cy;
            b->ell_rx = it->ell_rx; b->ell_ry = it->ell_ry;
            b->f_cx = (float)it->ell_cx; b->f_cy = (float)it->ell_cy;
            b->f_rx = (float)it->ell_rx; b->f_inv_rx = (float)(1.0 / it->ell_rx); b->f_inv_ry = (float)(1.0 / it->ell_ry);
            b->simple = true;
            it->pre_ellipse = false;
        }
    } else {
        if (!all_raw_ell_cand) {
            size_t need = (size_t)count * BP_CLIP_SLAB_EDGES;
            if (need > tl_slab_cap) {
                bp_edge *ns = (bp_edge *)realloc(tl_slab, need * sizeof(bp_edge));
                if (ns) { tl_slab = ns; tl_slab_cap = need; }
            }
            slab = (need <= tl_slab_cap) ? tl_slab : NULL;
        }
        /* Compute active clip bounding box (union of aa and rows) padded by 0.5px
         * so Phase 1 can skip strictly containing polygons/ellipses in O(n_verts). */
        int min_x = surf->w, max_x = 0, min_y = surf->h, max_y = 0;
        for (int y = aa->ay0; y < aa->ay1; y++) {
            if (aa->lo[y] < aa->hi[y]) {
                if (aa->lo[y] < min_x) min_x = aa->lo[y];
                if (aa->hi[y] > max_x) max_x = aa->hi[y];
                if (y < min_y) min_y = y;
                if (y + 1 > max_y) max_y = y + 1;
            }
        }
        int A0 = *act_y0 < 0 ? 0 : *act_y0;
        int A1 = *act_y1 > surf->h ? surf->h : *act_y1;
        for (int y = A0; y < A1; y++) {
            if (rows[y].lo < rows[y].hi) {
                if (rows[y].lo < min_x) min_x = rows[y].lo;
                if (rows[y].hi > max_x) max_x = rows[y].hi;
                if (y < min_y) min_y = y;
                if (y + 1 > max_y) max_y = y + 1;
            }
        }
        bool has_act_box = (min_x < max_x && min_y < max_y);
        double ax0 = (double)min_x - 0.5, ay0 = (double)min_y - 0.5;
        double ax1 = (double)max_x + 0.5, ay1 = (double)max_y + 0.5;
        /* Phase 1: build clipped edges and verify single-span eligibility in parallel. */
        int bnt = nt < count ? nt : count;
        int next_k = 0;
        bp_clip_build_job bjobs[BP_POOL_MAX_WORKERS + 1];
        for (int t = 0; t < bnt; t++) {
            bjobs[t] = (bp_clip_build_job){
                items, built, slab, count, surf->w, surf->h, &next_k, aa,
                has_act_box, ax0, ay0, ax1, ay1
            };
        }
        bp_pool_run_range(bnt, bp_clip_build_worker, bjobs, sizeof(bjobs[0]));
    }

    /* Phase 2: run contiguous runs of simple y-monotone clips in parallel across row bands;
     * any non-simple clip runs sequentially through bp_clip_aa_shrink_rows. */
    bool all_ok = true;
    int k = 0;
    while (k < count && all_ok) {
        if (built[k].noop) { k++; continue; }
        if (built[k].simple && (built[k].is_ellipse || aa->ay1 - aa->ay0 >= 32) && aa->ay1 > aa->ay0) {
            int k0 = k;
            if (built[k].is_ellipse) {
                while (k < count && !built[k].noop && built[k].simple && built[k].is_ellipse) k++;
            } else {
                while (k < count && (built[k].noop || (built[k].simple && !built[k].is_ellipse))) k++;
            }
            int span = aa->ay1 - aa->ay0;
            int rnt = nt;
            if (rnt > span / 16) rnt = span / 16;
            if (rnt < 1) rnt = 1;
            int n_bands = span / 16;
            if (n_bands > 64) n_bands = 64;
            if (n_bands < rnt) n_bands = rnt;
            int next_band = 0;
            bp_clip_band_job rjobs[BP_POOL_MAX_WORKERS + 1];
            for (int t = 0; t < rnt; t++) {
                rjobs[t] = (bp_clip_band_job){
                    items, built, k0, k, surf, aa, mask, rows, aa->ay0, aa->ay1, n_bands, &next_band, true
                };
            }
            if (rnt == 1) bp_clip_band_worker(&rjobs[0]);
            else bp_pool_run_range(rnt, bp_clip_band_worker, rjobs, sizeof(rjobs[0]));
            for (int t = 0; t < rnt; t++) {
                if (!rjobs[t].ok) {
                    if (aa_ok) *aa_ok = false;
                    all_ok = false;
                }
            }
            int n0 = aa->ay0, n1 = aa->ay1;
            while (n0 < n1 && aa->lo[n0] >= aa->hi[n0]) n0++;
            while (n1 > n0 && aa->lo[n1 - 1] >= aa->hi[n1 - 1]) n1--;
            aa->ay0 = n0;
            aa->ay1 = n1;
            int A0 = *act_y0, A1 = *act_y1;
            if (A0 < 0) A0 = 0;
            if (A1 > surf->h) A1 = surf->h;
            int r0 = A0, r1 = A1;
            while (r0 < r1 && rows[r0].lo >= rows[r0].hi) r0++;
            while (r1 > r0 && rows[r1 - 1].lo >= rows[r1 - 1].hi) r1--;
            *act_y0 = r0;
            *act_y1 = r1;
        } else {
            aa->have_color = items[k].have_color;
            aa->color[0] = items[k].prev_color_f[0];
            aa->color[1] = items[k].prev_color_f[1];
            aa->color[2] = items[k].prev_color_f[2];
            bool ok_k = true;
            if (!bp_clip_aa_shrink_rows(&items[k].path, items[k].ctm, items[k].even_odd,
                                        surf, aa, mask, rows,
                                        items[k].prev_color[3] ? items[k].prev_color : NULL,
                                        act_y0, act_y1, &ok_k)) {
                if (!ok_k && aa_ok) *aa_ok = false;
                all_ok = false;
                break;
            }
            if (!ok_k && aa_ok) *aa_ok = false;
            k++;
        }
    }

    for (int i = 0; i < count; i++) {
        if (built[i].heap) free(built[i].edges);
        free(built[i].left);
    }

    aa->have_color = saved_have;
    aa->color[0] = saved_col[0]; aa->color[1] = saved_col[1]; aa->color[2] = saved_col[2];
    return all_ok;
}

void bp_rast_clip_path_mt(const bp_path *path, bp_mat ctm, bool even_odd,
                          uint8_t *clip_mask, int w, int h, int num_threads) {
    if (!clip_mask || w <= 0 || h <= 0) return;
    if (!path || path->sub_len == 0) {
        memset(clip_mask, 0, (size_t)w * (size_t)h);
        return;
    }

    /* Fast path: single axis-aligned rectangle clip (e.g. `x y w h re W n`).
     * Exact match to 4x scanline coverage threshold (cov >= 0.5) with zero
     * heap allocations and only two memsets per row. */
    if (path->sub_len == 1) {
        const bp_subpath *sub = &path->subs[0];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt == 4 || cnt == 5) {
            const bp_pt *sp = &path->pts[sub->start];
            bool closed_5 = (cnt == 5 && fabs(sp[4].x - sp[0].x) < 1e-9 && fabs(sp[4].y - sp[0].y) < 1e-9);
            if (cnt == 4 || closed_5) {
                double dx[4], dy[4];
                for (int i = 0; i < 4; i++) bp_mat_apply(ctm, sp[i].x, sp[i].y, &dx[i], &dy[i]);
                bool axis_a = (fabs(dx[0] - dx[3]) < 1e-6 && fabs(dx[1] - dx[2]) < 1e-6 &&
                               fabs(dy[0] - dy[1]) < 1e-6 && fabs(dy[2] - dy[3]) < 1e-6);
                bool axis_b = (fabs(dy[0] - dy[3]) < 1e-6 && fabs(dy[1] - dy[2]) < 1e-6 &&
                               fabs(dx[0] - dx[1]) < 1e-6 && fabs(dx[2] - dx[3]) < 1e-6);
                if (axis_a || axis_b) {
                    double rx0 = fmin(fmin(dx[0], dx[1]), fmin(dx[2], dx[3]));
                    double rx1 = fmax(fmax(dx[0], dx[1]), fmax(dx[2], dx[3]));
                    double ry0 = fmin(fmin(dy[0], dy[1]), fmin(dy[2], dy[3]));
                    double ry1 = fmax(fmax(dy[0], dy[1]), fmax(dy[2], dy[3]));
                    if (rx1 <= 0.0 || rx0 >= (double)w || ry1 <= 0.0 || ry0 >= (double)h ||
                        rx1 - rx0 < 0.5 || ry1 - ry0 < 0.5) {
                        memset(clip_mask, 0, (size_t)w * (size_t)h);
                        return;
                    }
                    int iy0 = (int)floor(ry0); if (iy0 < 0) iy0 = 0;
                    int iy1 = (int)ceil(ry1);  if (iy1 > h) iy1 = h;
                    if (iy0 > 0) memset(clip_mask, 0, (size_t)iy0 * (size_t)w);
                    if (iy1 < h) memset(&clip_mask[(size_t)iy1 * (size_t)w], 0, (size_t)(h - iy1) * (size_t)w);
                    for (int py = iy0; py < iy1; py++) {
                        uint8_t *cm = &clip_mask[(size_t)py * (size_t)w];
                        /* Count how many of the 4 sub-scanlines (py + 0.125, 0.375, 0.625, 0.875) fall in [ry0, ry1) */
                        int nsub = 0;
                        for (int s = 0; s < 4; s++) {
                            double sy = (double)py + ((double)s + 0.5) * 0.25;
                            if (sy >= ry0 && sy < ry1) nsub++;
                        }
                        if (nsub < 2) {
                            memset(cm, 0, (size_t)w);
                            continue;
                        }
                        /* Pixel px kept iff (x_ov * nsub * 0.25) >= 0.5 => x_ov >= 2.0 / nsub */
                        double need_x = 2.0 / (double)nsub;
                        int kx0 = (int)floor(rx0);
                        int kx1 = (int)ceil(rx1);
                        if (kx0 < 0) kx0 = 0;
                        if (kx1 > w) kx1 = w;
                        while (kx0 < kx1) {
                            double ov = fmin((double)(kx0 + 1), rx1) - fmax((double)kx0, rx0);
                            if (ov + 1e-6 >= need_x) break;
                            kx0++;
                        }
                        while (kx1 > kx0) {
                            int px = kx1 - 1;
                            double ov = fmin((double)(px + 1), rx1) - fmax((double)px, rx0);
                            if (ov + 1e-6 >= need_x) break;
                            kx1--;
                        }
                        if (kx0 >= kx1) {
                            memset(cm, 0, (size_t)w);
                        } else {
                            if (kx0 > 0) memset(cm, 0, (size_t)kx0);
                            if (kx1 < w) memset(cm + kx1, 0, (size_t)(w - kx1));
                        }
                    }
                    return;
                }
            }
        }
    }

    int ne = 0, y0 = 0, y1 = 0;
    int *left_w = NULL;
    bp_edge edge_stk[256];
    bool edge_heap = false;
    bp_edge *edges = build_clipped_edges_band(path, ctm, w, 0, h, &ne, &y0, &y1, &left_w,
                                              edge_stk, 256, &edge_heap);
    if ((!edges && !left_w) || y0 >= y1) {
        if (edge_heap) free(edges);
        free(left_w);
        memset(clip_mask, 0, (size_t)w * (size_t)h);
        return;
    }

    if (y0 > 0) memset(clip_mask, 0, (size_t)y0 * (size_t)w);
    if (y1 < h) memset(&clip_mask[(size_t)y1 * (size_t)w], 0, (size_t)(h - y1) * (size_t)w);

    int bh = y1 - y0;
    int nt = num_threads > 1 ? num_threads : 1;
    if (bh < 256 || ne < 64) nt = 1;
    else if (ne <= 256) {
        int max_nt = bh / 128;
        if (max_nt < 1) max_nt = 1;
        if (nt > max_nt) nt = max_nt;
    }
    if (nt > 64) nt = 64;
    if (nt <= 1) {
        scanline_fill_task t = {
            edges, ne, left_w, 0, even_odd, y0, y1, w,
            NULL, NULL, clip_mask, 0, 0, 0, 0, BP_BM_NORMAL
        };
        scanline_fill_worker(&t);
    } else {
        scanline_fill_task tasks[64];
        for (int i = 0; i < nt; i++) {
            int by0 = y0 + (int)((int64_t)bh * i / nt);
            int by1 = y0 + (int)((int64_t)bh * (i + 1) / nt);
            tasks[i] = (scanline_fill_task){
                edges, ne, left_w, 0, even_odd, by0, by1, w,
                NULL, NULL, clip_mask, 0, 0, 0, 0, BP_BM_NORMAL
            };
        }
        bp_pool_run_range(nt, scanline_fill_worker, tasks, sizeof(tasks[0]));
    }
    if (edge_heap) free(edges);
    free(left_w);
}

void bp_rast_clip_path(const bp_path *path, bp_mat ctm, bool even_odd,
                       uint8_t *clip_mask, int w, int h) {
    bp_rast_clip_path_mt(path, ctm, even_odd, clip_mask, w, h, 1);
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
        if ((unsigned)(px - cov_x0) >= (unsigned)cov_w) return;
        size_t ci = (size_t)(py - cov_y0) * (size_t)cov_w + (size_t)(px - cov_x0);
        if (cov > cov_buf[ci]) cov_buf[ci] = cov;
        return;
    }

    if (!surf->premul && surf->rgba) {
        composite_straight_px(&surf->rgba[idx * 4], r, g, b, eff_a * cov, bm);
    } else if (!surf->premul && surf->rgba16) {
        composite_straight_px_u16(&surf->rgba16[idx * 4], r, g, b, eff_a * cov, bm);
    } else if (!surf->premul && surf->rgba8_direct) {
        composite_straight_px_u8(&surf->rgba8_direct[idx * 4], r, g, b, eff_a * cov, bm);
    } else {
        bp_composite_pixel(surf, (int)idx, r, g, b, eff_a * cov, bm);
    }
}

/* A coverage-union buffer may cover only a window (tile) of the surface.
 * Clamp each rasteriser's bounding box to that window so a tile costs only
 * its own pixels; stroke_put_px also rejects out-of-window writes. */
static inline void cov_clamp_x(const float *cov_buf, int cov_x0, int cov_w,
                               int *bx0, int *bx1) {
    if (!cov_buf) return;
    if (*bx0 < cov_x0) *bx0 = cov_x0;
    if (*bx1 > cov_x0 + cov_w) *bx1 = cov_x0 + cov_w;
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
    cov_clamp_x(cov_buf, cov_x0, cov_w, &bx0, &bx1);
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
    cov_clamp_x(cov_buf, cov_x0, cov_w, &bx0, &bx1);
    if (bx0 >= bx1 || by0 >= by1) return;

    bool fast = (clip_mask == NULL && cov_buf == NULL && !surf->premul &&
                 surf->rgba8_direct != NULL && !surf->rgba && !surf->rgba16 &&
                 bm == BP_BM_NORMAL);
    if (fast) {
        const float r255 = r * 255.0f;
        const float g255 = g * 255.0f;
        const float b255 = b * 255.0f;
        if (bx1 - bx0 == 1 && by1 - by0 == 1) {
            double xlo = ((double)bx0 > xmin) ? (double)bx0 : xmin;
            double xhi = ((double)bx1 < xmax) ? (double)bx1 : xmax;
            double ylo = ((double)by0 > ymin) ? (double)by0 : ymin;
            double yhi = ((double)by1 < ymax) ? (double)by1 : ymax;
            double cx = xhi - xlo, cy = yhi - ylo;
            if (cx > 0.0 && cy > 0.0) {
                float cov = (float)(cx * cy);
                if (cov > 1e-6f) {
                    float sa = eff_a * cov;
                    uint8_t *dst = surf->rgba8_direct + ((size_t)by0 * (size_t)surf->w + (size_t)bx0) * 4u;
                    if (dst[3] == 255) {
                        if (sa >= 0.9999f) {
                            dst[0] = (uint8_t)(r255 + 0.5f);
                            dst[1] = (uint8_t)(g255 + 0.5f);
                            dst[2] = (uint8_t)(b255 + 0.5f);
                        } else {
                            dst[0] = (uint8_t)((float)dst[0] + (r255 - (float)dst[0]) * sa + 0.5f);
                            dst[1] = (uint8_t)((float)dst[1] + (g255 - (float)dst[1]) * sa + 0.5f);
                            dst[2] = (uint8_t)((float)dst[2] + (b255 - (float)dst[2]) * sa + 0.5f);
                        }
                    } else {
                        composite_straight_px_u8(dst, r, g, b, sa, BP_BM_NORMAL);
                    }
                }
            }
            return;
        }
        double xcov[1024];
        for (int cb = bx0; cb < bx1; cb += 1024) {
            int cw = bx1 - cb;
            if (cw > 1024) cw = 1024;
            for (int i = 0; i < cw; i++) {
                int px = cb + i;
                double lo = ((double)px > xmin) ? (double)px : xmin;
                double hi = ((double)(px + 1) < xmax) ? (double)(px + 1) : xmax;
                double cx = hi - lo;
                xcov[i] = cx > 0.0 ? cx : 0.0;
            }
            for (int py = by0; py < by1; py++) {
                double ylo = ((double)py > ymin) ? (double)py : ymin;
                double yhi = ((double)(py + 1) < ymax) ? (double)(py + 1) : ymax;
                double cy = yhi - ylo;
                if (cy <= 1e-7) continue;
                float ef_cy = (float)((double)eff_a * cy);
                uint8_t *dst = surf->rgba8_direct + ((size_t)py * (size_t)surf->w + (size_t)cb) * 4u;
                for (int i = 0; i < cw; i++, dst += 4) {
                    float cov = (float)(xcov[i] * cy);
                    if (cov > 1e-6f) {
                        float sa = (float)xcov[i] * ef_cy;
                        if (dst[3] == 255) {
                            if (sa >= 0.9999f) {
                                dst[0] = (uint8_t)(r255 + 0.5f);
                                dst[1] = (uint8_t)(g255 + 0.5f);
                                dst[2] = (uint8_t)(b255 + 0.5f);
                            } else {
                                dst[0] = (uint8_t)((float)dst[0] + (r255 - (float)dst[0]) * sa + 0.5f);
                                dst[1] = (uint8_t)((float)dst[1] + (g255 - (float)dst[1]) * sa + 0.5f);
                                dst[2] = (uint8_t)((float)dst[2] + (b255 - (float)dst[2]) * sa + 0.5f);
                            }
                        } else {
                            composite_straight_px_u8(dst, r, g, b, sa, BP_BM_NORMAL);
                        }
                    }
                }
            }
        }
        return;
    }

    /* Per-column x coverage is independent of the row: compute it once per
     * block of at most 1024 columns (fixed stack buffer, no heap allocation). */
    double xcov[1024];
    for (int cb = bx0; cb < bx1; cb += 1024) {
        int cw = bx1 - cb;
        if (cw > 1024) cw = 1024;
        for (int i = 0; i < cw; i++) {
            int px = cb + i;
            double lo = ((double)px > xmin) ? (double)px : xmin;
            double hi = ((double)(px + 1) < xmax) ? (double)(px + 1) : xmax;
            double cx = hi - lo;
            xcov[i] = cx > 0.0 ? cx : 0.0;
        }
        for (int py = by0; py < by1; py++) {
            double ylo = ((double)py > ymin) ? (double)py : ymin;
            double yhi = ((double)(py + 1) < ymax) ? (double)(py + 1) : ymax;
            double cy = yhi - ylo;
            if (cy <= 1e-7) continue;
            for (int i = 0; i < cw; i++) {
                float cov = (float)(xcov[i] * cy);
                if (cov > 1e-6f) {
                    stroke_put_px(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                                  cb + i, py, cov, r, g, b, eff_a, bm);
                }
            }
        }
    }
}

static inline void stroke_span_solid(bp_surface *surf, const uint8_t *clip_mask,
                                     float *cov_buf, int cov_x0, int cov_y0, int cov_w,
                                     int py, int rx0, int rx1,
                                     float r, float g, float b, float eff_a, bp_blend_mode bm) {
    if (!cov_buf && !clip_mask && !surf->premul && bm == BP_BM_NORMAL && surf->rgba16 && surf->all_opaque) {
        uint16_t * restrict dst = &surf->rgba16[((size_t)py * (size_t)surf->w + (size_t)rx0) * 4u];
        int n = rx1 - rx0;
        if (eff_a >= 0.9999f) {
            uint16_t px16[4] = {
                (uint16_t)(bp_clampf(r, 0.0f, 1.0f) * 32640.0f + 0.5f),
                (uint16_t)(bp_clampf(g, 0.0f, 1.0f) * 32640.0f + 0.5f),
                (uint16_t)(bp_clampf(b, 0.0f, 1.0f) * 32640.0f + 0.5f),
                32640u
            };
            uint64_t w64;
            memcpy(&w64, px16, 8);
            for (int i = 0; i < n; i++) memcpy(dst + (size_t)i * 4u, &w64, 8);
        } else {
            int32_t inv_s = (int32_t)((1.0f - eff_a) * 32768.0f + 0.5f);
            if (inv_s > 32767) inv_s = 32767;
            if (inv_s < 0) inv_s = 0;
#if defined(__AVX2__) || defined(__ARM_NEON) || defined(__aarch64__)
            int16_t inv15 = (int16_t)inv_s;
#endif
            int16_t sr15 = (int16_t)(bp_clampf(r * eff_a, 0.0f, 1.0f) * 32640.0f + 0.5f);
            int16_t sg15 = (int16_t)(bp_clampf(g * eff_a, 0.0f, 1.0f) * 32640.0f + 0.5f);
            int16_t sb15 = (int16_t)(bp_clampf(b * eff_a, 0.0f, 1.0f) * 32640.0f + 0.5f);
            int i = 0;
#if defined(__AVX2__)
            const __m256i v_inv = _mm256_setr_epi16(
                inv15, inv15, inv15, 0, inv15, inv15, inv15, 0,
                inv15, inv15, inv15, 0, inv15, inv15, inv15, 0);
            const __m256i v_src = _mm256_setr_epi16(
                sr15, sg15, sb15, 32640, sr15, sg15, sb15, 32640,
                sr15, sg15, sb15, 32640, sr15, sg15, sb15, 32640);
            for (; i + 4 <= n; i += 4, dst += 16) {
                __m256i d = _mm256_loadu_si256((const __m256i *)dst);
                __m256i r256 = _mm256_add_epi16(_mm256_mulhrs_epi16(d, v_inv), v_src);
                _mm256_storeu_si256((__m256i *)dst, r256);
            }
#elif defined(__ARM_NEON) || defined(__aarch64__)
            int16_t inv_arr[8] = { inv15, inv15, inv15, 0, inv15, inv15, inv15, 0 };
            int16_t src_arr[8] = { sr15, sg15, sb15, 32640, sr15, sg15, sb15, 32640 };
            int16x8_t v_inv8 = vld1q_s16(inv_arr);
            int16x8_t v_src8 = vld1q_s16(src_arr);
            for (; i + 2 <= n; i += 2, dst += 8) {
                int16x8_t d = vld1q_s16((const int16_t *)dst);
                int16x8_t r128 = vaddq_s16(vqrdmulhq_s16(d, v_inv8), v_src8);
                vst1q_s16((int16_t *)dst, r128);
            }
#endif
            for (; i < n; i++, dst += 4) {
                int32_t c0 = (((int32_t)dst[0] * inv_s + 16384) >> 15) + sr15;
                int32_t c1 = (((int32_t)dst[1] * inv_s + 16384) >> 15) + sg15;
                int32_t c2 = (((int32_t)dst[2] * inv_s + 16384) >> 15) + sb15;
                dst[0] = c0 > 32640 ? 32640u : (uint16_t)c0;
                dst[1] = c1 > 32640 ? 32640u : (uint16_t)c1;
                dst[2] = c2 > 32640 ? 32640u : (uint16_t)c2;
            }
        }
        return;
    }
    if (!cov_buf && !clip_mask && !surf->premul && bm == BP_BM_NORMAL && !surf->rgba && surf->rgba8_direct) {
        uint8_t * restrict dst = &surf->rgba8_direct[((size_t)py * (size_t)surf->w + (size_t)rx0) * 4u];
        int n = rx1 - rx0;
        if (eff_a >= 0.9999f) {
            uint8_t px8[4] = { bp_f32_to_u8(r), bp_f32_to_u8(g), bp_f32_to_u8(b), 255u };
            uint32_t w32;
            memcpy(&w32, px8, 4);
            for (int i = 0; i < n; i++) {
                memcpy(dst + (size_t)i * 4u, &w32, 4);
            }
        } else {
            float inv = 1.0f - eff_a;
            float sr255 = r * eff_a * 255.0f + 0.5f;
            float sg255 = g * eff_a * 255.0f + 0.5f;
            float sb255 = b * eff_a * 255.0f + 0.5f;
            for (int i = 0; i < n; i++, dst += 4) {
                if (dst[3] == 255u) {
                    float cr = (float)dst[0] * inv + sr255;
                    float cg = (float)dst[1] * inv + sg255;
                    float cb = (float)dst[2] * inv + sb255;
                    dst[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                    dst[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                    dst[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                } else {
                    composite_straight_px_u8(dst, r, g, b, eff_a, BP_BM_NORMAL);
                }
            }
        }
        return;
    }
    if (!cov_buf && !clip_mask && !surf->premul && bm == BP_BM_NORMAL && surf->rgba) {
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
    cov_clamp_x(cov_buf, cov_x0, cov_w, &bx0, &bx1);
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
        }
        /* Butt and square caps leave no mark on a zero-length subpath
         * (ISO 32000-1 8.5.3.2). */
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
    cov_clamp_x(cov_buf, cov_x0, cov_w, &bx0, &bx1);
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
    const bool fast_row = (clip_mask == NULL && cov_buf == NULL && !surf->premul &&
                           surf->rgba8_direct != NULL && !surf->rgba && !surf->rgba16 &&
                           bm == BP_BM_NORMAL);
    const double r_out = half_w + 0.5;
    const double r_out2 = r_out * r_out;
    const double r_in = half_w > 0.5 ? (half_w - 0.5) : 0.0;
    const double r_in2 = r_in * r_in;
    const float r255 = r * 255.0f, g255 = g * 255.0f, b255 = b * 255.0f;

    /* Fast incremental oblique thin-butt path (line_cap == 0, opaque RGBA8, no clip):
     * steps x_lo/x_hi incrementally per row like hard_butt and avoids cap branching. */
    if (fast_row && line_cap == 0 && inv_ux != 0.0 && inv_nx != 0.0) {
        const double min_cx = (double)bx0 + 0.5;
        const double max_cx = (double)(bx1 - 1) + 0.5;
        const double yoff0 = ((double)by0 + 0.5) - p0.y;
        double xt = (ux > 0.0 ? (-t_pad - yoff0 * uy) : (len + t_pad - yoff0 * uy)) * inv_ux + p0.x;
        const double dxt = -uy * inv_ux;
        const double xt_w = fabs((len + 2.0 * t_pad) * inv_ux);
        double xn = (nx > 0.0 ? (-w_pad - yoff0 * ny) : (w_pad - yoff0 * ny)) * inv_nx + p0.x;
        const double dxn = -ny * inv_nx;
        const double xn_w = fabs(2.0 * w_pad * inv_nx);
        const float f_ux = (float)ux, f_nx = (float)nx;
        const float f_len = (float)len, f_hw = (float)half_w;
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
            int rx0 = (int)(x_lo - 0.5);
            if ((double)rx0 > x_lo - 0.5) rx0--;
            int rx1 = (int)(x_hi + 0.5) + 1;
            if (rx0 < bx0) rx0 = bx0;
            if (rx1 > bx1) rx1 = bx1;
            uint8_t *dst = surf->rgba8_direct + ((size_t)py * (size_t)surf->w + (size_t)rx0) * 4u;
            double yoff = ((double)py + 0.5) - p0.y;
            double xoff = ((double)rx0 + 0.5) - p0.x;
            float t = (float)(xoff * ux + yoff * uy);
            float perp = (float)(xoff * nx + yoff * ny);
            for (int px = rx0; px < rx1; px++, t += f_ux, perp += f_nx, dst += 4) {
                float ma = -t, mb2 = t - f_len;
                float d_along = ma > mb2 ? ma : mb2;
                float d_across = fabsf(perp) - f_hw;
                float sd;
                if (d_along > 0.0f && d_across > 0.0f) {
                    float d2 = d_along * d_along + d_across * d_across;
                    if (d2 >= 0.25f) continue;
                    sd = sqrtf(d2);
                } else {
                    sd = d_along > d_across ? d_along : d_across;
                }
                float cov = 0.5f - sd;
                if (cov <= 1e-6f) continue;
                if (cov > 1.0f) cov = 1.0f;
                if (dst[3] == 255u) {
                    float sa = eff_a * cov;
                    float inv_sa = 1.0f - sa;
                    dst[0] = (uint8_t)(r255 * sa + (float)dst[0] * inv_sa + 0.5f);
                    dst[1] = (uint8_t)(g255 * sa + (float)dst[1] * inv_sa + 0.5f);
                    dst[2] = (uint8_t)(b255 * sa + (float)dst[2] * inv_sa + 0.5f);
                } else {
                    composite_straight_px_u8(dst, r, g, b, eff_a * cov, BP_BM_NORMAL);
                }
            }
        }
        return;
    }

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

        uint8_t *dst = fast_row
            ? surf->rgba8_direct + ((size_t)py * (size_t)surf->w + (size_t)rx0) * 4u
            : NULL;
        double xoff = ((double)rx0 + 0.5) - p0.x;
        double t = xoff * ux + yoff * uy;
        double perp = xoff * nx + yoff * ny;
        for (int px = rx0; px < rx1; px++, xoff += 1.0, t += ux, perp += nx) {
            float cov;
            if (line_cap == 1) {
                double tc = t < 0.0 ? 0.0 : (t > len ? len : t);
                double cx = xoff - tc * ux;
                double cy = yoff - tc * uy;
                double d2 = cx * cx + cy * cy;
                if (d2 >= r_out2) {
                    if (fast_row) dst += 4;
                    continue;
                }
                if (r_in > 0.0 && d2 <= r_in2) {
                    cov = 1.0f;
                } else {
                    cov = (float)bp_clampd(r_out - sqrt(d2), 0.0, 1.0);
                }
            } else {
                double d_perp = fabs(perp);
                double ma = -t, mb2 = t - len;
                double d_along = ma > mb2 ? ma : mb2;
                if (line_cap == 2) d_along -= half_w;
                double d_across = d_perp - half_w;
                double sd;
                if (d_along > 0.0 && d_across > 0.0) {
                    double d2 = d_along * d_along + d_across * d_across;
                    if (d2 >= 0.25) {
                        if (fast_row) dst += 4;
                        continue;
                    }
                    sd = sqrt(d2);
                } else {
                    sd = d_along > d_across ? d_along : d_across;
                }
                cov = (float)bp_clampd(0.5 - sd, 0.0, 1.0);
            }
            if (cov > 1e-6f) {
                if (fast_row) {
                    if (dst[3] == 255u) {
                        float sa = eff_a * cov;
                        float inv_sa = 1.0f - sa;
                        dst[0] = (uint8_t)(r255 * sa + (float)dst[0] * inv_sa + 0.5f);
                        dst[1] = (uint8_t)(g255 * sa + (float)dst[1] * inv_sa + 0.5f);
                        dst[2] = (uint8_t)(b255 * sa + (float)dst[2] * inv_sa + 0.5f);
                    } else {
                        composite_straight_px_u8(dst, r, g, b, eff_a * cov, BP_BM_NORMAL);
                    }
                } else {
                    stroke_put_px(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                                  px, py, cov, r, g, b, eff_a, bm);
                }
            }
            if (fast_row) dst += 4;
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
    cov_clamp_x(cov_buf, cov_x0, cov_w, &bx0, &bx1);
    if (bx0 >= bx1 || by0 >= by1) return;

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
        const double pad = (t->line_cap == 2 ? t->half_w * 1.41421356237 : t->half_w) + 1.0;
        const double ylo = (double)t->band_y0 - pad;
        const double yhi = (double)t->band_y1 + pad;
        const double xhi = (double)t->surf->w + pad;
        const bp_seg * restrict segs = t->segs;
        const int n = t->num_segs;
        for (int i = 0; i < n; i++) {
            double y0 = segs[i].p0.y, y1 = segs[i].p1.y;
            if ((y0 < ylo && y1 < ylo) || (y0 >= yhi && y1 >= yhi)) continue;
            double x0 = segs[i].p0.x, x1 = segs[i].p1.x;
            if ((x0 < -pad && x1 < -pad) || (x0 >= xhi && x1 >= xhi)) continue;
            raster_aa_segment(t->surf, t->clip_mask, NULL, 0, 0, 0,
                              segs[i].p0, segs[i].p1, t->half_w, t->line_cap,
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
    const double pad = t->half_w * 1.42 + 2.0;
    const bool aa_y = (m.b == 0.0 && m.c == 0.0 && m.d != 0.0 &&
                       (t->band_y0 > 0 || t->band_y1 < t->surf->h));
    double uy_lo = 0.0, uy_hi = 0.0;
    if (aa_y) {
        double a0 = ((double)t->band_y0 - pad - m.f) / m.d;
        double a1 = ((double)t->band_y1 + pad - m.f) / m.d;
        uy_lo = a0 < a1 ? a0 : a1;
        uy_hi = a0 > a1 ? a0 : a1;
    }

    for (int si = 0; si < path->sub_len; si++) {
        const bp_subpath *sub = &path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        bool closed = BP_SUB_CLOSED(sub);
        if (cnt <= 0) continue;

        if (aa_y) {
            const bp_pt *sp = &path->pts[sub->start];
            double smin = sp[0].y, smax = sp[0].y;
            for (int i = 1; i < cnt; i++) {
                double y = sp[i].y;
                if (y < smin) smin = y;
                else if (y > smax) smax = y;
            }
            if (smax < uy_lo || smin > uy_hi) continue;
        }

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
        const bp_pt *sp_base = &path->pts[sub->start];
        for (int i = 0; i < cnt; i++) {
            double dy = m.b * sp_base[i].x + m.d * sp_base[i].y + m.f;
            dpts[i].y = dy;
            if (dy < miny) miny = dy;
            if (dy > maxy) maxy = dy;
        }
        if (maxy + pad < (double)t->band_y0 || miny - pad >= (double)t->band_y1) {
            continue;
        }
        double minx = 1e300, maxx = -1e300;
        for (int i = 0; i < cnt; i++) {
            double dx = m.a * sp_base[i].x + m.c * sp_base[i].y + m.e;
            dpts[i].x = dx;
            if (dx < minx) minx = dx;
            if (dx > maxx) maxx = dx;
        }
        if (maxx + pad < 0.0 || minx - pad >= (double)t->surf->w) {
            continue;
        }

        /* Sub-pixel closed hairline fast path: when a closed subpath is <= 1.2x1.2 px
         * and the stroke is a thin sub-pixel hairline (eff_a <= 0.05), all segments
         * fall inside one pixel; accumulate perimeter * eff_a directly instead of
         * rasterizing cnt separate AA segments. */
        if (closed && cnt >= 3 && t->half_w <= 0.55 && t->eff_a <= 0.05f &&
            (maxx - minx) <= 1.2 && (maxy - miny) <= 1.2) {
            double cx = 0.5 * (minx + maxx);
            double cy = 0.5 * (miny + maxy);
            int ix = (cx >= 0.0) ? (int)cx : (int)floor(cx);
            int iy = (cy >= 0.0) ? (int)cy : (int)floor(cy);
            if (iy >= t->band_y0 && iy < t->band_y1 &&
                (unsigned)ix < (unsigned)t->surf->w) {
                int idx = iy * t->surf->w + ix;
                if (!t->clip_mask || t->clip_mask[idx]) {
                    double perim = 0.0;
                    for (int i = 0; i < cnt; i++) {
                        int j = (i + 1 == cnt) ? 0 : (i + 1);
                        double sdx = dpts[j].x - dpts[i].x;
                        double sdy = dpts[j].y - dpts[i].y;
                        perim += sqrt(sdx * sdx + sdy * sdy);
                    }
                    float sa = t->eff_a * (float)(perim < 1.0 ? perim : (perim > 4.0 ? 4.0 : perim));
                    if (sa > 1.0f) sa = 1.0f;
                    if (sa > 1e-6f) {
                        uint8_t *rgba8 = (!t->surf->rgba && !t->surf->rgba16 && !t->surf->premul)
                                         ? t->surf->rgba8_direct : NULL;
                        if (rgba8 && t->bm == BP_BM_NORMAL && rgba8[(size_t)idx * 4u + 3u] == 255u) {
                            uint8_t *d = rgba8 + (size_t)idx * 4u;
                            float inv = 1.0f - sa;
                            float sa255 = sa * 255.0f;
                            float cr = t->r * sa255 + (float)d[0] * inv + 0.5f;
                            float cg = t->g * sa255 + (float)d[1] * inv + 0.5f;
                            float cb = t->b * sa255 + (float)d[2] * inv + 0.5f;
                            d[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                            d[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                            d[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                        } else {
                            bp_composite_pixel(t->surf, idx, t->r, t->g, t->b, sa, t->bm);
                        }
                    }
                }
            }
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

static void bp_dash_advance(const double *pat, int pat_len, double period,
                            double dist, int *d_idx, double *d_left, bool *d_on) {
    if (dist <= 1e-12) return;
    double adv = fmod(dist, period);
    int guard = 0;
    while (adv > 1e-12 && guard++ < pat_len * 3) {
        if (adv < *d_left - 1e-12) {
            *d_left -= adv;
            return;
        }
        adv -= *d_left;
        int zguard = 0;
        do {
            *d_idx = (*d_idx + 1) % pat_len;
            *d_left = pat[*d_idx];
            *d_on = ((*d_idx & 1) == 0);
        } while (*d_left <= 1e-12 && ++zguard < pat_len);
    }
}

/* Liang-Barsky clip of device segment p0->p1 against [xmin,xmax]x[ymin,ymax].
 * Returns true if any portion intersects the box, writing [t0, t1] in [0, 1]. */
static bool bp_clip_seg_t(bp_pt p0, bp_pt p1, double xmin, double ymin,
                          double xmax, double ymax, double *t0_out, double *t1_out) {
    double dx = p1.x - p0.x, dy = p1.y - p0.y;
    double t0 = 0.0, t1 = 1.0;
    double p[4] = {-dx, dx, -dy, dy};
    double q[4] = {p0.x - xmin, xmax - p0.x, p0.y - ymin, ymax - p0.y};
    for (int i = 0; i < 4; i++) {
        if (fabs(p[i]) < 1e-18) {
            if (q[i] < 0.0) return false;
        } else {
            double t = q[i] / p[i];
            if (p[i] < 0.0) {
                if (t > t1) return false;
                if (t > t0) t0 = t;
            } else {
                if (t < t0) return false;
                if (t < t1) t1 = t;
            }
        }
    }
    *t0_out = t0;
    *t1_out = t1;
    return t0 <= t1;
}

typedef struct bp_dash_job {
    const bp_path *path;
    bp_mat ctm;
    const double *pat;
    int pat_len;
    double period;
    int init_d_idx;
    double init_d_left;
    bool init_d_on;
    double cxmin, cymin, cxmax, cymax;
    int si0, si1;
    bp_seg *segs;
    int len;
    int err;
} bp_dash_job;

static void bp_dash_expand_range(bp_dash_job *j) {
    const bp_path *path = j->path;
    const bp_mat ctm = j->ctm;
    const double *pat = j->pat;
    const int pat_len = j->pat_len;
    const double period = j->period;
    const double cxmin = j->cxmin, cymin = j->cymin, cxmax = j->cxmax, cymax = j->cymax;
    int est = 64;
    if (j->si1 > j->si0) {
        const bp_subpath *first_sub = &path->subs[j->si0];
        const bp_subpath *last_sub = &path->subs[j->si1 - 1];
        int pt_span = (last_sub->start + BP_SUB_COUNT(last_sub)) - first_sub->start;
        if (pt_span > 0) est = pt_span * 2 + 64;
    }
    int cap = est;
    int len = 0;
    bp_seg *segs = (bp_seg *)malloc((size_t)cap * sizeof(bp_seg));
    if (!segs) { j->err = 1; return; }

    for (int si = j->si0; si < j->si1; si++) {
        const bp_subpath *sub = &path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        bool closed = BP_SUB_CLOSED(sub);
        if (cnt < 2) continue;

        int d_idx = j->init_d_idx;
        double d_left = j->init_d_left;
        bool d_on = j->init_d_on;

        int n_edges = closed ? cnt : (cnt - 1);
        const bp_pt *pts = path->pts + sub->start;
        for (int ei = 0; ei < n_edges; ei++) {
            bp_pt u0 = pts[ei];
            bp_pt u1 = pts[(ei + 1 == cnt) ? 0 : (ei + 1)];
            double dx = u1.x - u0.x;
            double dy = u1.y - u0.y;
            double seg_len = (dy == 0.0) ? fabs(dx) : ((dx == 0.0) ? fabs(dy) : sqrt(dx * dx + dy * dy));
            if (seg_len < 1e-12) continue;

            bp_pt dp0, dp1;
            bp_mat_apply(ctm, u0.x, u0.y, &dp0.x, &dp0.y);
            bp_mat_apply(ctm, u1.x, u1.y, &dp1.x, &dp1.y);

            double tc0 = 0.0, tc1 = 1.0;
            if (!bp_clip_seg_t(dp0, dp1, cxmin, cymin, cxmax, cymax, &tc0, &tc1)) {
                bp_dash_advance(pat, pat_len, period, seg_len, &d_idx, &d_left, &d_on);
                continue;
            }

            double pos_start = tc0 * seg_len;
            double loc_end = (tc1 - tc0) * seg_len;
            if (pos_start > 1e-12) {
                bp_dash_advance(pat, pat_len, period, pos_start, &d_idx, &d_left, &d_on);
            }
            double ddx_full = dp1.x - dp0.x;
            double ddy_full = dp1.y - dp0.y;
            double dsx = dp0.x + ddx_full * tc0;
            double dsy = dp0.y + ddy_full * tc0;
            double ddx = ddx_full * (tc1 - tc0);
            double ddy = ddy_full * (tc1 - tc0);
            double inv_loc_end = (loc_end > 1e-12) ? (1.0 / loc_end) : 0.0;
            double loc = 0.0;
            int dash_iters = 0;
            while (loc < loc_end - 1e-12 && ++dash_iters <= 2000000) {
                if (d_on && d_left <= 1e-12) {
                    /* Zero-length ON dash (ISO 32000-1 8.4.3.6): emit a degenerate
                     * segment (p, p) so round caps paint a dot of diameter line_width. */
                    double lt0 = loc * inv_loc_end;
                    if (len == cap) {
                        cap *= 2;
                        bp_seg *ns = (bp_seg *)realloc(segs, (size_t)cap * sizeof(bp_seg));
                        if (!ns) { free(segs); j->err = 1; return; }
                        segs = ns;
                    }
                    bp_pt p = { dsx + ddx * lt0, dsy + ddy * lt0 };
                    segs[len].p0 = p;
                    segs[len].p1 = p;
                    len++;
                    int zguard = 0;
                    do {
                        if (++d_idx == pat_len) d_idx = 0;
                        d_left = pat[d_idx];
                        d_on = ((d_idx & 1) == 0);
                    } while (d_left <= 1e-12 && ++zguard < pat_len);
                    continue;
                }
                double rem_loc = loc_end - loc;
                double step = d_left < rem_loc ? d_left : rem_loc;
                if (d_on && step > 1e-12) {
                    double lt0 = loc * inv_loc_end;
                    double lt1 = (loc + step) * inv_loc_end;
                    if (len == cap) {
                        cap *= 2;
                        bp_seg *ns = (bp_seg *)realloc(segs, (size_t)cap * sizeof(bp_seg));
                        if (!ns) { free(segs); j->err = 1; return; }
                        segs = ns;
                    }
                    segs[len].p0.x = dsx + ddx * lt0;
                    segs[len].p0.y = dsy + ddy * lt0;
                    segs[len].p1.x = dsx + ddx * lt1;
                    segs[len].p1.y = dsy + ddy * lt1;
                    len++;
                }
                double next_loc = loc + step;
                if (next_loc <= loc) break;
                loc = next_loc;
                d_left -= step;
                if (d_left <= 1e-12) {
                    int zguard = 0;
                    do {
                        if (++d_idx == pat_len) d_idx = 0;
                        d_left = pat[d_idx];
                        d_on = ((d_idx & 1) == 0);
                        if (d_on && d_left <= 1e-12) break;
                    } while (d_left <= 1e-12 && ++zguard < pat_len);
                }
            }
            double tail_len = (1.0 - tc1) * seg_len;
            if (tail_len > 1e-12) {
                bp_dash_advance(pat, pat_len, period, tail_len, &d_idx, &d_left, &d_on);
            }
        }
    }
    j->segs = segs;
    j->len = len;
}

static void *bp_dash_worker(void *arg) {
    bp_dash_expand_range((bp_dash_job *)arg);
    return NULL;
}

static bp_seg *expand_dashed_segments(const bp_path *path, bp_mat ctm,
                                      const double *dash_arr, int dash_len,
                                      double dash_phase, int surf_w, int surf_h,
                                      double pad, int num_threads, int *out_len) {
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

    int init_d_idx = 0;
    double rem = phase;
    int guard = 0;
    while ((rem > pat[init_d_idx] || (rem == pat[init_d_idx] && pat[init_d_idx] > 0.0)) &&
           guard++ < pat_len * 2) {
        rem -= pat[init_d_idx];
        if (++init_d_idx == pat_len) init_d_idx = 0;
    }
    double init_d_left = pat[init_d_idx] - rem;
    bool init_d_on = ((init_d_idx & 1) == 0);

    const double cxmin = -pad, cymin = -pad;
    const double cxmax = (double)surf_w + pad, cymax = (double)surf_h + pad;

    int nt = (num_threads >= 2 && path->sub_len >= 4096) ? num_threads : 1;
    if (nt > 16) nt = 16;
    if (nt == 1) {
        bp_dash_job job = {
            path, ctm, pat, pat_len, period, init_d_idx, init_d_left, init_d_on,
            cxmin, cymin, cxmax, cymax, 0, path->sub_len, NULL, 0, 0
        };
        bp_dash_expand_range(&job);
        free(pat);
        if (job.err) { *out_len = 0; return NULL; }
        *out_len = job.len;
        return job.segs;
    }

    bp_dash_job jobs[16];
    for (int t = 0; t < nt; t++) {
        int s0 = (int)(((int64_t)path->sub_len * t) / nt);
        int s1 = (int)(((int64_t)path->sub_len * (t + 1)) / nt);
        jobs[t] = (bp_dash_job){
            path, ctm, pat, pat_len, period, init_d_idx, init_d_left, init_d_on,
            cxmin, cymin, cxmax, cymax, s0, s1, NULL, 0, 0
        };
    }
    bp_pool_run_range(nt, bp_dash_worker, jobs, sizeof(jobs[0]));
    free(pat);

    int total = 0;
    bool any_err = false;
    for (int t = 0; t < nt; t++) {
        if (jobs[t].err) any_err = true;
        total += jobs[t].len;
    }
    if (any_err || total == 0) {
        for (int t = 0; t < nt; t++) free(jobs[t].segs);
        *out_len = 0;
        return NULL;
    }
    bp_seg *segs = (bp_seg *)malloc((size_t)total * sizeof(bp_seg));
    if (!segs) {
        for (int t = 0; t < nt; t++) free(jobs[t].segs);
        *out_len = 0;
        return NULL;
    }
    int off = 0;
    for (int t = 0; t < nt; t++) {
        if (jobs[t].len > 0) {
            memcpy(segs + off, jobs[t].segs, (size_t)jobs[t].len * sizeof(bp_seg));
            off += jobs[t].len;
        }
        free(jobs[t].segs);
    }
    *out_len = total;
    return segs;
}

typedef struct bp_sbatch_item {
    bp_pt p0, p1;
    double half_w;
    float r, g, b, eff_a;
    int line_cap;
    int by0, by1;
} bp_sbatch_item;

typedef struct bp_dot {
    double x, y;
} bp_dot;

typedef struct bp_dot_band {
    bp_dot *d;
    int n, cap;
} bp_dot_band;

/* Zero-length strokes are painted as a disc the diameter of the line width
 * (ISO 32000-1 8.5.3.2) when the cap is round. Sub-pixel discs used to pay
 * one rasteriser call, a surface-type dispatch and a single-threaded loop per
 * dot. Dots that share paint state (colour, alpha, clip, radius) are queued
 * in row bands; each band is composited independently and in stroke order,
 * so every pixel gets exactly the same per-dot coverage and blend as the
 * direct raster_aa_disk call (including 8-bit rounding after each dot). */
#define BP_DOT_MAX_RADIUS 0.5
#define BP_DOT_BAND_H 32
#define BP_DOT_MAX_PENDING (1 << 19)

typedef struct bp_sbatch {
    bp_sbatch_item *items;
    int len;
    int cap;
    bp_dot_band *dbands;
    int nbands;
    int dtot;
    const uint8_t *dclip;
    double drad;
    float dr, dg, db, da;
} bp_sbatch;

static inline void bp_sbatch_blend_span_f32(float * restrict dst, int n,
                                            float r, float g, float b, float eff_a,
                                            float inv_sa, float sr_a, float sg_a, float sb_a) {
    if (eff_a >= 0.9999f) {
        for (int i = 0; i < n; i++, dst += 4) {
            dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = 1.0f;
        }
        return;
    }
    int i = 0;
#ifdef __AVX2__
    const __m256 v_inv = _mm256_setr_ps(inv_sa, inv_sa, inv_sa, 1.0f, inv_sa, inv_sa, inv_sa, 1.0f);
    const __m256 v_src = _mm256_setr_ps(sr_a, sg_a, sb_a, 0.0f, sr_a, sg_a, sb_a, 0.0f);
    for (; i + 2 <= n; i += 2, dst += 8) {
        __m256 d = _mm256_loadu_ps(dst);
        _mm256_storeu_ps(dst, _mm256_add_ps(_mm256_mul_ps(d, v_inv), v_src));
    }
    if (i < n) {
        __m128 v_inv4 = _mm256_castps256_ps128(v_inv);
        __m128 v_src4 = _mm256_castps256_ps128(v_src);
        __m128 d = _mm_loadu_ps(dst);
        _mm_storeu_ps(dst, _mm_add_ps(_mm_mul_ps(d, v_inv4), v_src4));
    }
#elif defined(__ARM_NEON) || defined(__aarch64__)
    const float inv_a[4] = { inv_sa, inv_sa, inv_sa, 1.0f };
    const float src_a[4] = { sr_a, sg_a, sb_a, 0.0f };
    const float32x4_t v_inv = vld1q_f32(inv_a);
    const float32x4_t v_src = vld1q_f32(src_a);
    for (; i < n; i++, dst += 4) {
        float32x4_t d = vld1q_f32(dst);
        vst1q_f32(dst, vfmaq_f32(v_src, d, v_inv));
    }
#else
    for (; i < n; i++, dst += 4) {
        dst[0] = dst[0] * inv_sa + sr_a;
        dst[1] = dst[1] * inv_sa + sg_a;
        dst[2] = dst[2] * inv_sa + sb_a;
    }
#endif
}

static void bp_sbatch_raster_item_tile(float * restrict tile, int w, int ty0, int ty1,
                                       const bp_sbatch_item *it) {
    const bp_pt p0 = it->p0, p1 = it->p1;
    const double half_w = it->half_w;
    const int line_cap = it->line_cap;
    const float r = it->r, g = it->g, b = it->b, eff_a = it->eff_a;
    const double dx = p1.x - p0.x, dy = p1.y - p0.y;
    const double len2 = dx * dx + dy * dy;
    const bool hard_butt = (line_cap == 0 && half_w >= 1.0 && len2 >= 1e-18);

    if (!hard_butt) {
        bp_surface tsurf = {w, ty1 - ty0, tile, false, NULL, NULL, 0, true, NULL, 1, 0u, 0, false, false};
        bp_pt s0 = {p0.x, p0.y - (double)ty0};
        bp_pt s1 = {p1.x, p1.y - (double)ty0};
        raster_aa_segment(&tsurf, NULL, NULL, 0, 0, 0, s0, s1, half_w, line_cap,
                          0, ty1 - ty0, r, g, b, eff_a, BP_BM_NORMAL);
        return;
    }

    const float inv_sa = 1.0f - eff_a;
    const float sr_a = r * eff_a, sg_a = g * eff_a, sb_a = b * eff_a;

    if (fabs(dy) < 1e-6) {
        double xmin = fmin(p0.x, p1.x), xmax = fmax(p0.x, p1.x);
        double yc = 0.5 * (p0.y + p1.y);
        int bx0 = (int)ceil(xmin - 0.5), bx1 = (int)floor(xmax - 0.5) + 1;
        int by0 = (int)ceil(yc - half_w - 0.5), by1 = (int)floor(yc + half_w - 0.5) + 1;
        if (bx0 < 0) bx0 = 0;
        if (bx1 > w) bx1 = w;
        if (by0 < ty0) by0 = ty0;
        if (by1 > ty1) by1 = ty1;
        if (bx0 >= bx1 || by0 >= by1) return;
        int n = bx1 - bx0;
        for (int py = by0; py < by1; py++) {
            float *dst = tile + ((size_t)(py - ty0) * (size_t)w + (size_t)bx0) * 4u;
            bp_sbatch_blend_span_f32(dst, n, r, g, b, eff_a, inv_sa, sr_a, sg_a, sb_a);
        }
        return;
    }
    if (fabs(dx) < 1e-6) {
        double ymin = fmin(p0.y, p1.y), ymax = fmax(p0.y, p1.y);
        double xc = 0.5 * (p0.x + p1.x);
        int bx0 = (int)ceil(xc - half_w - 0.5), bx1 = (int)floor(xc + half_w - 0.5) + 1;
        int by0 = (int)ceil(ymin - 0.5), by1 = (int)floor(ymax - 0.5) + 1;
        if (bx0 < 0) bx0 = 0;
        if (bx1 > w) bx1 = w;
        if (by0 < ty0) by0 = ty0;
        if (by1 > ty1) by1 = ty1;
        if (bx0 >= bx1 || by0 >= by1) return;
        int n = bx1 - bx0;
        for (int py = by0; py < by1; py++) {
            float *dst = tile + ((size_t)(py - ty0) * (size_t)w + (size_t)bx0) * 4u;
            bp_sbatch_blend_span_f32(dst, n, r, g, b, eff_a, inv_sa, sr_a, sg_a, sb_a);
        }
        return;
    }

    double pad = half_w + 1.0;
    int bx0 = (int)floor(fmin(p0.x, p1.x) - pad);
    int bx1 = (int)ceil(fmax(p0.x, p1.x) + pad);
    int by0 = it->by0 < ty0 ? ty0 : it->by0;
    int by1 = it->by1 > ty1 ? ty1 : it->by1;
    if (bx0 < 0) bx0 = 0;
    if (bx1 > w) bx1 = w;
    if (bx0 >= bx1 || by0 >= by1) return;

    double len = sqrt(len2);
    double inv_len = 1.0 / len;
    double ux = dx * inv_len, uy = dy * inv_len;
    double nx = -uy, ny = ux;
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

        /* Hoist SIMD blend vectors once per segment across all rows in this tile */
#ifdef __AVX2__
        const __m256 v_inv = _mm256_setr_ps(inv_sa, inv_sa, inv_sa, 1.0f, inv_sa, inv_sa, inv_sa, 1.0f);
        const __m256 v_src = _mm256_setr_ps(sr_a, sg_a, sb_a, 0.0f, sr_a, sg_a, sb_a, 0.0f);
        const __m128 v_inv4 = _mm256_castps256_ps128(v_inv);
        const __m128 v_src4 = _mm256_castps256_ps128(v_src);
#elif defined(__ARM_NEON) || defined(__aarch64__)
        const float inv_a[4] = { inv_sa, inv_sa, inv_sa, 1.0f };
        const float src_a[4] = { sr_a, sg_a, sb_a, 0.0f };
        const float32x4_t v_inv = vld1q_f32(inv_a);
        const float32x4_t v_src = vld1q_f32(src_a);
#endif
        const bool is_opaque = (eff_a >= 0.9999f);
        for (int py = by0; py < by1; py++) {
            double x_lo = xt > xn ? xt : xn;
            if (min_cx > x_lo) x_lo = min_cx;
            double xt_hi = xt + xt_w, xn_hi = xn + xn_w;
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
            int n = rx1 - rx0;
            if (n <= 0) continue;
            float * restrict dst = tile + ((size_t)(py - ty0) * (size_t)w + (size_t)rx0) * 4u;
            if (is_opaque) {
                for (int i = 0; i < n; i++, dst += 4) {
                    dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = 1.0f;
                }
            } else {
                int i = 0;
#ifdef __AVX2__
                for (; i + 2 <= n; i += 2, dst += 8) {
                    __m256 d = _mm256_loadu_ps(dst);
                    _mm256_storeu_ps(dst, _mm256_add_ps(_mm256_mul_ps(d, v_inv), v_src));
                }
                if (i < n) {
                    __m128 d = _mm_loadu_ps(dst);
                    _mm_storeu_ps(dst, _mm_add_ps(_mm_mul_ps(d, v_inv4), v_src4));
                }
#elif defined(__ARM_NEON) || defined(__aarch64__)
                for (; i < n; i++, dst += 4) {
                    float32x4_t d = vld1q_f32(dst);
                    vst1q_f32(dst, vfmaq_f32(v_src, d, v_inv));
                }
#else
                for (; i < n; i++, dst += 4) {
                    dst[0] = dst[0] * inv_sa + sr_a;
                    dst[1] = dst[1] * inv_sa + sg_a;
                    dst[2] = dst[2] * inv_sa + sb_a;
                }
#endif
            }
        }
    } else {
        bp_surface tsurf = {w, ty1 - ty0, tile, false, NULL, NULL, 0, true, NULL, 1, 0u, 0, false, false};
        bp_pt s0 = {p0.x, p0.y - (double)ty0};
        bp_pt s1 = {p1.x, p1.y - (double)ty0};
        raster_aa_segment(&tsurf, NULL, NULL, 0, 0, 0, s0, s1, half_w, line_cap,
                          0, ty1 - ty0, r, g, b, eff_a, BP_BM_NORMAL);
    }
}

typedef struct bp_sbatch_job {
    bp_surface *surf;
    const bp_sbatch_item *items;
    int n_items;
    int band_y0, band_y1;
} bp_sbatch_job;

static void *bp_sbatch_worker(void *arg) {
    const bp_sbatch_job *j = (const bp_sbatch_job *)arg;
    bp_surface *surf = j->surf;
    const int w = surf->w;
    const int tile_h_max = 32;
    size_t tile_floats = (size_t)tile_h_max * (size_t)w * 4u;
    float *tile = (float *)malloc(tile_floats * sizeof(float));
    if (!tile) return NULL;
    const float inv255 = 1.0f / 255.0f;

    for (int ty0 = j->band_y0; ty0 < j->band_y1; ty0 += tile_h_max) {
        int ty1 = ty0 + tile_h_max;
        if (ty1 > j->band_y1) ty1 = j->band_y1;
        /* Check if any stroke hits this tile */
        int first_hit = -1;
        for (int i = 0; i < j->n_items; i++) {
            if (j->items[i].by1 > ty0 && j->items[i].by0 < ty1) {
                first_hit = i;
                break;
            }
        }
        if (first_hit < 0) continue;

        size_t nvals = (size_t)(ty1 - ty0) * (size_t)w * 4u;
        uint8_t * restrict dst8 = surf->rgba8_direct + (size_t)ty0 * (size_t)w * 4u;
        for (size_t k = 0; k < nvals; k++) {
            tile[k] = (float)dst8[k] * inv255;
        }

        for (int i = first_hit; i < j->n_items; i++) {
            const bp_sbatch_item *it = &j->items[i];
            if (it->by1 <= ty0 || it->by0 >= ty1) continue;
            bp_sbatch_raster_item_tile(tile, w, ty0, ty1, it);
        }

        for (size_t k = 0; k < nvals; k++) {
            float v = tile[k];
            dst8[k] = v <= 0.0f ? 0u : (v >= 1.0f ? 255u : (uint8_t)(v * 255.0f + 0.5f));
        }
    }
    free(tile);
    return NULL;
}

typedef struct bp_dot_job {
    bp_surface *surf;
    bp_dot_band *band;
    int y0, y1;
    double rad;
    float r, g, b, a;
    const uint8_t *clip;
} bp_dot_job;

/* Composite one row band of queued zero-length dots. The per-pixel maths is
 * raster_aa_disk + stroke_put_px for an opaque straight RGBA8 surface with
 * normal blending, which is the only surface that reaches the dot queue. */
static void *bp_dot_worker(void *arg) {
    const bp_dot_job *j = (const bp_dot_job *)arg;
    const bp_dot_band *band = j->band;
    const int w = j->surf->w;
    const int y0 = j->y0, y1 = j->y1;
    if (band->n <= 0 || y1 <= y0 || w <= 0) return NULL;
    uint8_t *dst = j->surf->rgba8_direct + (size_t)y0 * (size_t)w * 4u;
    const double rad = j->rad;
    const double r_out = rad + 0.5;
    const double r_out2 = r_out * r_out;
    const double r_in = rad > 0.5 ? (rad - 0.5) : 0.0;
    const double r_in2 = r_in * r_in;
    const float r = j->r, g = j->g, b = j->b, eff_a = j->a;
    const uint8_t r8 = bp_f32_to_u8(r), g8 = bp_f32_to_u8(g), b8 = bp_f32_to_u8(b);
    uint8_t px_arr[4] = {r8, g8, b8, 255u};
    uint32_t px32;
    memcpy(&px32, px_arr, 4);
    const bool full_opaque = (eff_a >= 1.0f - 1e-6f);
    const uint8_t *clip = j->clip;
    for (int i = 0; i < band->n; i++) {
        const double cx = band->d[i].x, cy = band->d[i].y;
        int bx0 = (int)floor(cx - r_out);
        int bx1 = (int)ceil(cx + r_out);
        int by0 = (int)floor(cy - r_out);
        int by1 = (int)ceil(cy + r_out);
        if (bx0 < 0) bx0 = 0;
        if (bx1 > w) bx1 = w;
        if (by0 < y0) by0 = y0;
        if (by1 > y1) by1 = y1;
        for (int py = by0; py < by1; py++) {
            double dy = ((double)py + 0.5) - cy;
            double dy2 = dy * dy;
            if (dy2 >= r_out2) continue;
            uint8_t *drow = dst + (size_t)(py - y0) * (size_t)w * 4u;
            uint32_t *drow32 = (uint32_t *)drow;
            const uint8_t *crow = clip ? clip + (size_t)py * (size_t)w : NULL;
            for (int px = bx0; px < bx1; px++) {
                if (drow32[px] == px32) continue;
                double dx = ((double)px + 0.5) - cx;
                double r2 = dx * dx + dy2;
                if (r2 >= r_out2) continue;
                if (crow && !crow[px]) continue;
                float cov;
                if (r_in > 0.0 && r2 <= r_in2) {
                    cov = 1.0f;
                } else {
                    double sd = sqrt(r2) - rad;
                    cov = (float)bp_clampd(0.5 - sd, 0.0, 1.0);
                    if (cov <= 1e-6f) continue;
                }
                uint8_t *dp = drow + (size_t)px * 4u;
                float sa = eff_a * cov;
                if (full_opaque && cov >= 1.0f - 1e-6f) {
                    dp[0] = r8; dp[1] = g8; dp[2] = b8; dp[3] = 255u;
                } else {
                    float inv = 1.0f - sa;
                    float sa255 = sa * 255.0f;
                    float cr = r * sa255 + (float)dp[0] * inv + 0.5f;
                    float cg = g * sa255 + (float)dp[1] * inv + 0.5f;
                    float cb = b * sa255 + (float)dp[2] * inv + 0.5f;
                    dp[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                    dp[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                    dp[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                }
            }
        }
    }
    return NULL;
}

static void bp_dot_flush(bp_surface *surf, bp_sbatch *sb, int num_threads) {
    (void)num_threads;
    if (!sb || sb->dtot <= 0) return;
    sb->dtot = 0;
    if (!surf || !surf->rgba8_direct || !surf->all_opaque || surf->rgba || surf->rgba16 ||
        surf->premul || !sb->dbands) {
        return;
    }
    bp_dot_job jobs[64];
    int nj = 0;
    for (int bnd = 0; bnd < sb->nbands; bnd++) {
        bp_dot_band *bd = &sb->dbands[bnd];
        if (bd->n <= 0) continue;
        int y0 = bnd * BP_DOT_BAND_H, y1 = y0 + BP_DOT_BAND_H;
        if (y1 > surf->h) y1 = surf->h;
        if (y0 >= y1) { bd->n = 0; continue; }
        jobs[nj++] = (bp_dot_job){surf, bd, y0, y1, sb->drad, sb->dr, sb->dg, sb->db, sb->da, sb->dclip};
        if (nj == (int)(sizeof(jobs) / sizeof(jobs[0]))) {
            bp_pool_run_range(nj, bp_dot_worker, jobs, sizeof(jobs[0]));
            for (int k = 0; k < nj; k++) {
                bp_dot_band *bdk = jobs[k].band;
                bdk->n = 0;
                /* Release the large per-band buffers: peak occupancy moves
                 * from band to band as dots of different zones are queued. */
                if (bdk->cap > 1024) { free(bdk->d); bdk->d = NULL; bdk->cap = 0; }
            }
            nj = 0;
        }
    }
    if (nj > 0) {
        if (nj == 1) {
            bp_dot_worker(&jobs[0]);
        } else {
            bp_pool_run_range(nj, bp_dot_worker, jobs, sizeof(jobs[0]));
        }
        for (int k = 0; k < nj; k++) {
            bp_dot_band *bdk = jobs[k].band;
            bdk->n = 0;
            if (bdk->cap > 16384) { free(bdk->d); bdk->d = NULL; bdk->cap = 0; }
        }
    }
}

static void bp_dot_push(bp_surface *surf, double cx, double cy, double rad,
                        float r, float g, float b, float a, const uint8_t *clip_mask,
                        int num_threads) {
    if (!(rad > 0.0) || rad >= BP_DOT_MAX_RADIUS ||
        cx + rad <= 0.0 || cx - rad >= (double)surf->w ||
        cy + rad <= 0.0 || cy - rad >= (double)surf->h) return;
    bp_sbatch *sb = (bp_sbatch *)surf->sbatch;
    if (!sb) {
        sb = (bp_sbatch *)calloc(1, sizeof(bp_sbatch));
        if (!sb) {
            raster_aa_disk(surf, clip_mask, NULL, 0, 0, 0, cx, cy, rad, 0, surf->h, r, g, b, a, BP_BM_NORMAL);
            return;
        }
        surf->sbatch = sb;
    }
    if (num_threads > surf->sbatch_threads) surf->sbatch_threads = num_threads;
    /* Segments and dots never coexist: strokes are painted in call order. */
    if (sb->len > 0) bp_surface_flush_sbatch(surf, num_threads);
    if (sb->dtot >= BP_DOT_MAX_PENDING) bp_dot_flush(surf, sb, num_threads);
    if (sb->dtot == 0 || sb->dclip != clip_mask || sb->drad != rad ||
        sb->dr != r || sb->dg != g || sb->db != b || sb->da != a) {
        if (sb->dtot > 0) bp_dot_flush(surf, sb, num_threads);
        if (!sb->dbands) {
            sb->nbands = (surf->h + BP_DOT_BAND_H - 1) / BP_DOT_BAND_H;
            sb->dbands = (bp_dot_band *)calloc((size_t)sb->nbands, sizeof(bp_dot_band));
            if (!sb->dbands) {
                raster_aa_disk(surf, clip_mask, NULL, 0, 0, 0, cx, cy, rad, 0, surf->h, r, g, b, a, BP_BM_NORMAL);
                return;
            }
        }
        sb->dclip = clip_mask;
        sb->drad = rad;
        sb->dr = r; sb->dg = g; sb->db = b; sb->da = a;
    }
    /* Rows this disc can touch (the analytic disc kernel has radius rad + 1). */
    int ylo = (int)floor(cy - rad - 1.0), yhi = (int)ceil(cy + rad + 1.0) - 1;
    if (ylo < 0) ylo = 0;
    if (yhi >= surf->h) yhi = surf->h - 1;
    if (ylo > yhi) return;
    int b0 = ylo / BP_DOT_BAND_H, b1 = yhi / BP_DOT_BAND_H;
    bp_dot dot = {cx, cy};
    for (int bi = b0; bi <= b1; bi++) {
        bp_dot_band *bd = &sb->dbands[bi];
        if (bd->n >= bd->cap) {
            int ncap = bd->cap ? (bd->cap * 2) : 64;
            bp_dot *nd = (bp_dot *)realloc(bd->d, (size_t)ncap * sizeof(bp_dot));
            if (!nd) {
                /* Keep paint order exact: flush pending same-paint dots, then retry once. */
                bp_dot_flush(surf, sb, num_threads);
                nd = (bp_dot *)realloc(bd->d, (size_t)ncap * sizeof(bp_dot));
                if (!nd) {
                    /* Bands before bi were already painted by the flush; draw
                     * only the rows still pending, directly. */
                    raster_aa_disk(surf, clip_mask, NULL, 0, 0, 0, cx, cy, rad,
                                   bi * BP_DOT_BAND_H, surf->h, r, g, b, a, BP_BM_NORMAL);
                    return;
                }
                sb->dclip = clip_mask; sb->drad = rad; sb->dr = r; sb->dg = g; sb->db = b; sb->da = a;
            }
            bd->d = nd;
            bd->cap = ncap;
        }
        bd->d[bd->n++] = dot;
    }
    sb->dtot++;
}

static void bp_sbatch_push(bp_surface *surf, bp_pt p0, bp_pt p1, double half_w, int line_cap,
                           float r, float g, float b, float eff_a, int num_threads) {
    double pad = (line_cap == 2 ? half_w * 1.41421356237 : half_w) + 1.5;
    int by0 = (int)floor(fmin(p0.y, p1.y) - pad);
    int by1 = (int)ceil(fmax(p0.y, p1.y) + pad);
    if (by0 < 0) by0 = 0;
    if (by1 > surf->h) by1 = surf->h;
    if (by0 >= by1) return;
    double bminx = fmin(p0.x, p1.x) - pad;
    double bmaxx = fmax(p0.x, p1.x) + pad;
    if (bmaxx <= 0.0 || bminx >= (double)surf->w) return;

    bp_sbatch *sb = (bp_sbatch *)surf->sbatch;
    if (!sb) {
        sb = (bp_sbatch *)calloc(1, sizeof(bp_sbatch));
        if (!sb) {
            raster_aa_segment(surf, NULL, NULL, 0, 0, 0, p0, p1, half_w, line_cap,
                              0, surf->h, r, g, b, eff_a, BP_BM_NORMAL);
            return;
        }
        surf->sbatch = sb;
    }
    if (num_threads > surf->sbatch_threads) surf->sbatch_threads = num_threads;
    if (sb->dtot > 0) bp_dot_flush(surf, sb, num_threads);
    if (sb->len >= sb->cap) {
        int ncap = sb->cap ? (sb->cap * 2) : 64;
        bp_sbatch_item *ni = (bp_sbatch_item *)realloc(sb->items, (size_t)ncap * sizeof(bp_sbatch_item));
        if (!ni) {
            bp_surface_flush_sbatch(surf, num_threads);
            raster_aa_segment(surf, NULL, NULL, 0, 0, 0, p0, p1, half_w, line_cap,
                              0, surf->h, r, g, b, eff_a, BP_BM_NORMAL);
            return;
        }
        sb->items = ni;
        sb->cap = ncap;
    }
    sb->items[sb->len++] = (bp_sbatch_item){p0, p1, half_w, r, g, b, eff_a, line_cap, by0, by1};
}

void bp_surface_flush_sbatch(bp_surface *surf, int num_threads) {
    if (!surf || !surf->sbatch) return;
    bp_sbatch *sb = (bp_sbatch *)surf->sbatch;
    if (sb->dtot > 0) bp_dot_flush(surf, sb, num_threads);
    int n = sb->len;
    if (n <= 0) return;
    /* Detach length first to prevent re-entrancy */
    sb->len = 0;

    if (n == 1) {
        const bp_sbatch_item *it = &sb->items[0];
        raster_aa_segment(surf, NULL, NULL, 0, 0, 0, it->p0, it->p1, it->half_w, it->line_cap,
                          0, surf->h, it->r, it->g, it->b, it->eff_a, BP_BM_NORMAL);
        return;
    }

    if (surf->rgba16) {
        /* Flush legacy rgba16 before tiled float32 blend */
        uint16_t *old16 = surf->rgba16;
        size_t nv = (size_t)surf->w * (size_t)surf->h * 4u;
        uint8_t * restrict d = surf->rgba8_direct;
        for (size_t i = 0; i < nv; i++) {
            uint32_t v = ((uint32_t)old16[i] + 64u) >> 7;
            d[i] = v > 255u ? 255u : (uint8_t)v;
        }
        free(old16);
        surf->rgba16 = NULL;
    }

    int min_y = surf->h, max_y = 0;
    for (int i = 0; i < n; i++) {
        if (sb->items[i].by0 < min_y) min_y = sb->items[i].by0;
        if (sb->items[i].by1 > max_y) max_y = sb->items[i].by1;
    }
    if (min_y >= max_y) return;

    int nt = (num_threads > 0 ? num_threads : (surf->sbatch_threads > 0 ? surf->sbatch_threads : 1));
    int span_h = max_y - min_y;
    if (n < 16 || span_h < 64) nt = 1;
    if (nt > (span_h + 31) / 32) nt = (span_h + 31) / 32;
    if (nt > 32) nt = 32;
    if (nt < 1) nt = 1;

    if (nt == 1) {
        bp_sbatch_job j = {surf, sb->items, n, min_y, max_y};
        bp_sbatch_worker(&j);
        return;
    }

    bp_sbatch_job jobs[32];
    for (int t = 0; t < nt; t++) {
        int y0 = min_y + (span_h * t) / nt;
        int y1 = min_y + (span_h * (t + 1)) / nt;
        jobs[t] = (bp_sbatch_job){surf, sb->items, n, y0, y1};
    }
    bp_pool_run_range(nt, bp_sbatch_worker, jobs, sizeof(jobs[0]));
}

void bp_surface_free_sbatch(bp_surface *surf) {
    if (!surf || !surf->sbatch) return;
    bp_surface_flush_sbatch(surf, surf->sbatch_threads);
    bp_sbatch *sb = (bp_sbatch *)surf->sbatch;
    free(sb->items);
    if (sb->dbands) {
        for (int b = 0; b < sb->nbands; b++) free(sb->dbands[b].d);
        free(sb->dbands);
    }
    free(sb);
    surf->sbatch = NULL;
}

/* Zero-length path stroke. ISO 32000-1 8.5.3.2: a degenerate subpath (one
 * point) is painted as a disc the diameter of the line width with a round
 * cap, and paints nothing with butt or square caps. For sub-pixel diameters
 * the disc is folded into the area-LOD dot batch; larger discs go straight
 * to the analytic disc rasterizer. */
/* Tight direct inline dot rasterizer for opaque straight RGBA8 surfaces with
 * normal blending: avoids 293 MB of per-band queue traffic and repeated
 * bp_dot_flush wakeups when dots alternate with filled squares/polygons. */
static inline void bp_dot_splat_direct(uint8_t *dst, int w, int h, const uint8_t *clip,
                                       float cx, float cy, float rad, float r_out, float r_out2,
                                       float r_in, float r_in2,
                                       float r255, float g255, float b255, float eff_a,
                                       uint32_t px32, bool full_opaque) {
    if (cx + r_out <= 0.0f || cx - r_out >= (float)w ||
        cy + r_out <= 0.0f || cy - r_out >= (float)h) return;
    int bx0 = (int)floorf(cx - r_out);
    int bx1 = (int)ceilf(cx + r_out);
    int by0 = (int)floorf(cy - r_out);
    int by1 = (int)ceilf(cy + r_out);
    if (bx0 < 0) bx0 = 0;
    if (bx1 > w) bx1 = w;
    if (by0 < 0) by0 = 0;
    if (by1 > h) by1 = h;
    for (int py = by0; py < by1; py++) {
        float dy = ((float)py + 0.5f) - cy;
        float dy2 = dy * dy;
        if (dy2 >= r_out2) continue;
        uint8_t *drow = dst + (size_t)py * (size_t)w * 4u;
        uint32_t *drow32 = (uint32_t *)drow;
        const uint8_t *crow = clip ? clip + (size_t)py * (size_t)w : NULL;
        if (!crow) {
            for (int px = bx0; px < bx1; px++) {
                if (drow32[px] == px32) continue;
                float dx = ((float)px + 0.5f) - cx;
                float r2 = dx * dx + dy2;
                if (r2 >= r_out2) continue;
                float cov;
                if (r_in > 0.0f && r2 <= r_in2) {
                    cov = 1.0f;
                } else {
                    cov = (0.5f + rad) - sqrtf(r2);
                    if (cov > 1.0f) cov = 1.0f;
                }
                if (full_opaque && cov >= 1.0f - 1e-6f) {
                    drow32[px] = px32;
                } else {
                    uint8_t *dp = drow + (size_t)px * 4u;
                    float sa = eff_a * cov;
                    float inv = 1.0f - sa;
                    float cr = r255 * sa + (float)dp[0] * inv + 0.5f;
                    float cg = g255 * sa + (float)dp[1] * inv + 0.5f;
                    float cb = b255 * sa + (float)dp[2] * inv + 0.5f;
                    dp[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                    dp[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                    dp[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                }
            }
        } else {
            for (int px = bx0; px < bx1; px++) {
                if (drow32[px] == px32 || !crow[px]) continue;
                float dx = ((float)px + 0.5f) - cx;
                float r2 = dx * dx + dy2;
                if (r2 >= r_out2) continue;
                float cov;
                if (r_in > 0.0f && r2 <= r_in2) {
                    cov = 1.0f;
                } else {
                    cov = (0.5f + rad) - sqrtf(r2);
                    if (cov > 1.0f) cov = 1.0f;
                }
                if (full_opaque && cov >= 1.0f - 1e-6f) {
                    drow32[px] = px32;
                } else {
                    uint8_t *dp = drow + (size_t)px * 4u;
                    float sa = eff_a * cov;
                    float inv = 1.0f - sa;
                    float cr = r255 * sa + (float)dp[0] * inv + 0.5f;
                    float cg = g255 * sa + (float)dp[1] * inv + 0.5f;
                    float cb = b255 * sa + (float)dp[2] * inv + 0.5f;
                    dp[0] = cr <= 0.0f ? 0u : (cr >= 255.0f ? 255u : (uint8_t)cr);
                    dp[1] = cg <= 0.0f ? 0u : (cg >= 255.0f ? 255u : (uint8_t)cg);
                    dp[2] = cb <= 0.0f ? 0u : (cb >= 255.0f ? 255u : (uint8_t)cb);
                }
            }
        }
    }
}

void bp_rast_dot_stroke_many(const double *xy, int count, bp_mat ctm,
                             double line_width, int line_cap,
                             const double *dash_arr, int dash_len,
                             float r, float g, float b, float a, bp_blend_mode bm,
                             const uint8_t *clip_mask, bp_surface *surf, int num_threads) {
    if (!xy || count <= 0 || !surf || (!surf->rgba && !surf->rgba8_direct) ||
        surf->w <= 0 || surf->h <= 0 || a <= 1e-7f || line_cap != 1) {
        return;
    }
    bp_surface_ensure_bg(surf);
    double scale = bp_mat_scale(ctm);
    if (scale < 1e-12) scale = 1e-12;
    double lw_px = (line_width <= 0.0) ? 1.0 : (line_width * scale);
    double rad = 0.5 * lw_px;
    if (!(rad > 0.0) || !isfinite(rad)) return;
    float eff_a = a;
    if (dash_arr && dash_len > 0) {
        double P = 0.0;
        for (int i = 0; i < dash_len; i++) {
            if (dash_arr[i] > 0.0) P += dash_arr[i];
        }
        if (P > 1e-12) {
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
            } else {
                return;
            }
        }
    }
    if (eff_a <= 1e-6f) return;
    if (rad < BP_DOT_MAX_RADIUS && !surf->rgba && !surf->rgba16 && !surf->premul &&
        surf->rgba8_direct && surf->all_opaque && bm == BP_BM_NORMAL) {
        if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);
        uint8_t *dst = surf->rgba8_direct;
        const int w = surf->w, h = surf->h;
        const float rad_f = (float)rad;
        const float r_out = rad_f + 0.5f, r_out2 = r_out * r_out;
        const float r_in = rad_f > 0.5f ? (rad_f - 0.5f) : 0.0f;
        const float r_in2 = r_in * r_in;
        const float r255 = r * 255.0f, g255 = g * 255.0f, b255 = b * 255.0f;
        uint8_t px_arr[4] = {bp_f32_to_u8(r), bp_f32_to_u8(g), bp_f32_to_u8(b), 255u};
        uint32_t px32;
        memcpy(&px32, px_arr, 4);
        const bool full_opaque = (eff_a >= 1.0f - 1e-6f);
        if (fabs(ctm.b) < 1e-12 && fabs(ctm.c) < 1e-12) {
            for (int i = 0; i < count; i++) {
                float cx = (float)(ctm.a * xy[i * 2] + ctm.e);
                float cy = (float)(ctm.d * xy[i * 2 + 1] + ctm.f);
                bp_dot_splat_direct(dst, w, h, clip_mask, cx, cy, rad_f, r_out, r_out2,
                                    r_in, r_in2, r255, g255, b255, eff_a, px32, full_opaque);
            }
        } else {
            for (int i = 0; i < count; i++) {
                double ux = xy[i * 2], uy = xy[i * 2 + 1];
                float cx = (float)(ctm.a * ux + ctm.c * uy + ctm.e);
                float cy = (float)(ctm.b * ux + ctm.d * uy + ctm.f);
                bp_dot_splat_direct(dst, w, h, clip_mask, cx, cy, rad_f, r_out, r_out2,
                                    r_in, r_in2, r255, g255, b255, eff_a, px32, full_opaque);
            }
        }
        return;
    }
    if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);
    for (int i = 0; i < count; i++) {
        double dx, dy;
        bp_mat_apply(ctm, xy[i * 2], xy[i * 2 + 1], &dx, &dy);
        raster_aa_disk(surf, clip_mask, NULL, 0, 0, 0, dx, dy, rad, 0, surf->h, r, g, b, eff_a, bm);
    }
}

bool bp_rast_seg_stroke_many(const double *xy4, int count, bp_mat ctm,
                             double line_width, int line_cap,
                             const double *dash_arr, int dash_len,
                             float r, float g, float b, float a, bp_blend_mode bm,
                             const uint8_t *clip_mask, bp_surface *surf, int num_threads) {
    if (!xy4 || count <= 0 || !surf || (!surf->rgba && !surf->rgba8_direct) ||
        surf->w <= 0 || surf->h <= 0 || a <= 1e-7f) {
        return true;
    }
    if (dash_arr && dash_len > 0) return false;
    bp_surface_ensure_bg(surf);
    double scale = bp_mat_scale(ctm);
    if (scale < 1e-12) scale = 1e-12;
    double lw_px = (line_width <= 0.0) ? 1.0 : (line_width * scale);
    double rad = 0.5 * lw_px;
    if (!(rad > 0.0) || !isfinite(rad)) return true;

    bool fast_dot = (line_cap == 1 && rad < BP_DOT_MAX_RADIUS &&
                     !surf->rgba && !surf->rgba16 && !surf->premul &&
                     surf->rgba8_direct && surf->all_opaque && bm == BP_BM_NORMAL);
    double micro_thr2 = fast_dot ? (0.04 * rad * rad) : 0.0;
    if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);

    uint8_t *dst = surf->rgba8_direct;
    const int w = surf->w, h = surf->h;
    const float rad_f = (float)rad;
    const float r_out = rad_f + 0.5f, r_out2 = r_out * r_out;
    const float r_in = rad_f > 0.5f ? (rad_f - 0.5f) : 0.0f;
    const float r_in2 = r_in * r_in;
    const float r255 = r * 255.0f, g255 = g * 255.0f, b255 = b * 255.0f;
    uint8_t px_arr[4] = {bp_f32_to_u8(r), bp_f32_to_u8(g), bp_f32_to_u8(b), 255u};
    uint32_t px32;
    memcpy(&px32, px_arr, 4);
    const bool full_opaque = (a >= 1.0f - 1e-6f);
    const bool aa_ctm = (fabs(ctm.b) < 1e-12 && fabs(ctm.c) < 1e-12);

    for (int i = 0; i < count; i++) {
        const double *s = xy4 + (size_t)i * 4u;
        double px0, py0, px1, py1;
        if (aa_ctm) {
            px0 = ctm.a * s[0] + ctm.e;
            py0 = ctm.d * s[1] + ctm.f;
            px1 = ctm.a * s[2] + ctm.e;
            py1 = ctm.d * s[3] + ctm.f;
        } else {
            px0 = ctm.a * s[0] + ctm.c * s[1] + ctm.e;
            py0 = ctm.b * s[0] + ctm.d * s[1] + ctm.f;
            px1 = ctm.a * s[2] + ctm.c * s[3] + ctm.e;
            py1 = ctm.b * s[2] + ctm.d * s[3] + ctm.f;
        }
        double ddx = px1 - px0;
        double ddy = py1 - py0;
        double len2 = ddx * ddx + ddy * ddy;
        if (len2 < 1e-18) {
            if (line_cap == 1) {
                if (fast_dot) {
                    bp_dot_splat_direct(dst, w, h, clip_mask, (float)px0, (float)py0, rad_f, r_out, r_out2,
                                        r_in, r_in2, r255, g255, b255, a, px32, full_opaque);
                } else {
                    raster_aa_disk(surf, clip_mask, NULL, 0, 0, 0, px0, py0, rad, 0, surf->h, r, g, b, a, bm);
                }
            }
            continue;
        }
        if (fast_dot && len2 <= micro_thr2) {
            bp_dot_splat_direct(dst, w, h, clip_mask, (float)(0.5 * (px0 + px1)), (float)(0.5 * (py0 + py1)),
                                rad_f, r_out, r_out2, r_in, r_in2, r255, g255, b255, a, px32, full_opaque);
            continue;
        }
        bp_pt p0 = {px0, py0}, p1 = {px1, py1};
        raster_aa_segment(surf, clip_mask, NULL, 0, 0, 0, p0, p1, rad, line_cap, 0, surf->h, r, g, b, a, bm);
    }
    return true;
}

void bp_rast_dot_stroke(double ux, double uy, bp_mat ctm,
                        double line_width, int line_cap,
                        const double *dash_arr, int dash_len,
                        float r, float g, float b, float a, bp_blend_mode bm,
                        const uint8_t *clip_mask, bp_surface *surf, int num_threads) {
    if (!surf || (!surf->rgba && !surf->rgba8_direct) || surf->w <= 0 || surf->h <= 0 ||
        a <= 1e-7f || line_cap != 1) {
        return;
    }
    bp_surface_ensure_bg(surf);
    double scale = bp_mat_scale(ctm);
    if (scale < 1e-12) scale = 1e-12;
    double lw_px = (line_width <= 0.0) ? 1.0 : (line_width * scale);
    double rad = 0.5 * lw_px;
    if (!(rad > 0.0) || !isfinite(rad)) return;
    float eff_a = a;
    if (dash_arr && dash_len > 0) {
        double P = 0.0;
        for (int i = 0; i < dash_len; i++) {
            if (dash_arr[i] > 0.0) P += dash_arr[i];
        }
        if (P > 1e-12) {
            double P_px = P * scale;
            if (P_px < 0.25) {
                /* Sub-pixel dash collapse: same uniform duty rule as full strokes. */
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
            } else {
                return; /* a dashed zero-length segment produces no dabs */
            }
        }
    }
    if (eff_a <= 1e-6f) return;
    double dx, dy;
    bp_mat_apply(ctm, ux, uy, &dx, &dy);
    if (rad < BP_DOT_MAX_RADIUS) {
        if (!surf->rgba && !surf->rgba16 && !surf->premul && surf->rgba8_direct &&
            surf->all_opaque && bm == BP_BM_NORMAL) {
            bp_dot_push(surf, dx, dy, rad, r, g, b, eff_a, clip_mask, num_threads);
            return;
        }
        if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);
        raster_aa_disk(surf, clip_mask, NULL, 0, 0, 0, dx, dy, rad, 0, surf->h, r, g, b, eff_a, bm);
        return;
    }
    if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);
    raster_aa_disk(surf, clip_mask, NULL, 0, 0, 0, dx, dy, rad, 0, surf->h, r, g, b, eff_a, bm);
}

/* A subpath with no extent: a closed move-to, or a line whose points all
 * coincide in device space. Painted by its cap alone (ISO 32000-1 8.5.3.2).
 * The comparison matches the stroker's zero-length threshold (squared
 * device length below 1e-18, as in raster_aa_segment) and tolerates the few
 * ULPs a parsed coordinate may pick up on its way into the path. */
static bool bp_subpath_is_dot(const bp_path *path, const bp_subpath *sub, bp_mat ctm) {
    int cnt = BP_SUB_COUNT(sub);
    if (cnt <= 0) return false;
    if (cnt == 1) return BP_SUB_CLOSED(sub) != 0;
    const bp_pt *q = &path->pts[sub->start];
    double x0, y0;
    bp_mat_apply(ctm, q[0].x, q[0].y, &x0, &y0);
    for (int i = 1; i < cnt; i++) {
        double xi, yi;
        bp_mat_apply(ctm, q[i].x, q[i].y, &xi, &yi);
        double dx = xi - x0, dy = yi - y0;
        if (dx * dx + dy * dy < 1e-18) continue;
        double tol = 1e-12 * (fabs(x0) + fabs(xi) + fabs(y0) + fabs(yi) + 1.0);
        if (fabs(dx) > tol || fabs(dy) > tol) return false;
    }
    return true;
}

/* Max-accumulate one dot into a coverage-union buffer. The analytic disc
 * kernel is the same one raster_aa_disk uses; weight folds the dot into the
 * buffer's alpha scale when it shares a stroke with thin approximated lines. */
static void raster_cov_dot(float *cov_buf, int bx0, int by0, int bw, int bh,
                           const uint8_t *clip_mask, int surf_w,
                           double cx, double cy, double rad, float weight) {
    int x0 = (int)floor(cx - rad - 1.0);
    int x1 = (int)ceil(cx + rad + 1.0);
    int y0 = (int)floor(cy - rad - 1.0);
    int y1 = (int)ceil(cy + rad + 1.0);
    if (x0 < bx0) x0 = bx0;
    if (y0 < by0) y0 = by0;
    if (x1 > bx0 + bw) x1 = bx0 + bw;
    if (y1 > by0 + bh) y1 = by0 + bh;
    for (int py = y0; py < y1; py++) {
        double dy = ((double)py + 0.5) - cy;
        for (int px = x0; px < x1; px++) {
            double dx = ((double)px + 0.5) - cx;
            float cov = (float)bp_clampd(0.5 - (hypot(dx, dy) - rad), 0.0, 1.0);
            if (cov <= 1e-6f) continue;
            if (clip_mask && !clip_mask[(size_t)py * (size_t)surf_w + (size_t)px]) continue;
            float *ci = &cov_buf[(size_t)(py - by0) * (size_t)bw + (size_t)(px - bx0)];
            float v = cov * weight;
            if (v > *ci) *ci = v;
        }
    }
}

#define BP_UNION_TILE 64
#define BP_UNION_MAX_PIXELS (4u * 1024u * 1024u)

/* Rasterise one subpath of a coverage-union stroke into cov_buf. A dot uses
 * the lone-dot disc kernel; any other subpath uses the stroker's segments,
 * caps and joins at the buffer's shared alpha scale. */
static void raster_union_subpath(const bp_path *path, const bp_subpath *sub, bp_mat ctm,
                                 bool is_dot, double dot_rad, float dot_w,
                                 bp_surface *surf, const uint8_t *clip_mask,
                                 float *cov_buf, int cov_x0, int cov_y0, int cov_w, int cov_h,
                                 double half_w, int line_cap, int line_join, double miter_limit,
                                 float r, float g, float b, float eff_a, bp_blend_mode bm) {
    int cnt = BP_SUB_COUNT(sub);
    bool closed = BP_SUB_CLOSED(sub);
    if (cnt <= 0) return;
    int band_y0 = cov_y0, band_y1 = cov_y0 + cov_h;
    if (is_dot) {
        double dx, dy;
        bp_mat_apply(ctm, path->pts[sub->start].x, path->pts[sub->start].y, &dx, &dy);
        raster_cov_dot(cov_buf, cov_x0, cov_y0, cov_w, cov_h, clip_mask, surf->w,
                       dx, dy, dot_rad, dot_w);
        return;
    }
    bp_pt dpts[512];
    for (int i = 0; i < cnt; i++) {
        bp_mat_apply(ctm, path->pts[sub->start + i].x,
                     path->pts[sub->start + i].y, &dpts[i].x, &dpts[i].y);
    }
    if (cnt == 1) {
        if (closed && line_cap != 0) {
            raster_aa_segment(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                              dpts[0], dpts[0], half_w, line_cap, band_y0, band_y1,
                              r, g, b, eff_a, bm);
        }
        return;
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
                    raster_aa_disk(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                                   p0.x, p0.y, half_w, band_y0, band_y1, r, g, b, eff_a, bm);
                } else {
                    bp_pt ext = {p0.x - (dx / l) * half_w, p0.y - (dy / l) * half_w};
                    raster_aa_segment(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                                      ext, p0, half_w, 0, band_y0, band_y1, r, g, b, eff_a, bm);
                }
            }
        }
        if (!closed && n_segs > 1 && i == n_segs - 1 && line_cap != 0) {
            double dx = p1.x - p0.x, dy = p1.y - p0.y, l = hypot(dx, dy);
            if (l > 1e-9) {
                if (line_cap == 1) {
                    raster_aa_disk(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                                   p1.x, p1.y, half_w, band_y0, band_y1, r, g, b, eff_a, bm);
                } else {
                    bp_pt ext = {p1.x + (dx / l) * half_w, p1.y + (dy / l) * half_w};
                    raster_aa_segment(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                                      p1, ext, half_w, 0, band_y0, band_y1, r, g, b, eff_a, bm);
                }
            }
        }
        raster_aa_segment(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                          p0, p1, half_w, sc, band_y0, band_y1, r, g, b, eff_a, bm);
    }
    if (half_w > 1.0 && cnt >= 3) {
        int n_joins = closed ? cnt : (cnt - 2);
        for (int i = 0; i < n_joins; i++) {
            raster_line_join(surf, clip_mask, cov_buf, cov_x0, cov_y0, cov_w,
                             dpts[i], dpts[(i + 1) % cnt], dpts[(i + 2) % cnt],
                             half_w, line_join, miter_limit, band_y0, band_y1,
                             r, g, b, eff_a, bm);
        }
    }
}

/* Composite one window of a coverage-union buffer into the surface. */
static void raster_union_composite(bp_surface *surf, const float *cov_buf,
                                   int x0, int y0, int w, int h,
                                   float r, float g, float b, float out_a, bp_blend_mode bm) {
    int x1 = x0 + w, y1 = y0 + h;
    if (!surf->premul && surf->rgba) {
        for (int py = y0; py < y1; py++) {
            size_t row_off = (size_t)(py - y0) * (size_t)w;
            size_t dst_row = (size_t)py * (size_t)surf->w;
            for (int px = x0; px < x1; px++) {
                float cov = cov_buf[row_off + (size_t)(px - x0)];
                if (cov > 1e-6f) {
                    composite_straight_px(&surf->rgba[(dst_row + (size_t)px) * 4],
                                          r, g, b, out_a * cov, bm);
                }
            }
        }
    } else if (!surf->premul && surf->rgba8_direct) {
        for (int py = y0; py < y1; py++) {
            size_t row_off = (size_t)(py - y0) * (size_t)w;
            size_t dst_row = (size_t)py * (size_t)surf->w;
            for (int px = x0; px < x1; px++) {
                float cov = cov_buf[row_off + (size_t)(px - x0)];
                if (cov > 1e-6f) {
                    composite_straight_px_u8(&surf->rgba8_direct[(dst_row + (size_t)px) * 4],
                                             r, g, b, out_a * cov, bm);
                }
            }
        }
    } else {
        for (int py = y0; py < y1; py++) {
            for (int px = x0; px < x1; px++) {
                float cov = cov_buf[(size_t)(py - y0) * (size_t)w + (size_t)(px - x0)];
                if (cov > 1e-6f) {
                    bp_composite_pixel(surf, py * surf->w + px, r, g, b, out_a * cov, bm);
                }
            }
        }
    }
}

/* Device-space box a subpath can touch, clipped to the union bounds: the
 * exact disc support for a dot, or path points plus the buffer padding for
 * a stroked subpath. */
static bool raster_union_box(const bp_path *path, const bp_subpath *sub, bp_mat ctm,
                             bool is_dot, double pad, double dot_rad,
                             int bx0, int by0, int bx1, int by1,
                             int *sx0, int *sy0, int *sx1, int *sy1) {
    double x0, y0, x1, y1;
    if (is_dot) {
        double cx, cy;
        bp_mat_apply(ctm, path->pts[sub->start].x, path->pts[sub->start].y, &cx, &cy);
        x0 = floor(cx - dot_rad - 1.0);
        x1 = ceil(cx + dot_rad + 1.0);
        y0 = floor(cy - dot_rad - 1.0);
        y1 = ceil(cy + dot_rad + 1.0);
    } else {
        int cnt = BP_SUB_COUNT(sub);
        if (cnt <= 0) return false;
        double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
        for (int i = 0; i < cnt; i++) {
            double dx, dy;
            bp_mat_apply(ctm, path->pts[sub->start + i].x, path->pts[sub->start + i].y, &dx, &dy);
            if (dx < minx) minx = dx;
            if (dx > maxx) maxx = dx;
            if (dy < miny) miny = dy;
            if (dy > maxy) maxy = dy;
        }
        x0 = floor(minx - pad);
        x1 = ceil(maxx + pad);
        y0 = floor(miny - pad);
        y1 = ceil(maxy + pad);
    }
    if (!(x1 > (double)bx0) || !(x0 < (double)bx1) ||
        !(y1 > (double)by0) || !(y0 < (double)by1)) return false;
    if (x0 < (double)bx0) x0 = (double)bx0;
    if (y0 < (double)by0) y0 = (double)by0;
    if (x1 > (double)bx1) x1 = (double)bx1;
    if (y1 > (double)by1) y1 = (double)by1;
    int ix0 = (int)x0, iy0 = (int)y0, ix1 = (int)x1, iy1 = (int)y1;
    if (ix0 >= ix1 || iy0 >= iy1) return false;
    *sx0 = ix0; *sy0 = iy0; *sx1 = ix1; *sy1 = iy1;
    return true;
}

static bool raster_union_tile_range(const bp_path *path, const bp_subpath *sub, bp_mat ctm,
                                    bool is_dot, double pad, double dot_rad,
                                    int bx0, int by0, int bx1, int by1,
                                    int *tx0, int *ty0, int *tx1, int *ty1) {
    int sx0, sy0, sx1, sy1;
    if (!raster_union_box(path, sub, ctm, is_dot, pad, dot_rad,
                          bx0, by0, bx1, by1, &sx0, &sy0, &sx1, &sy1)) return false;
    *tx0 = (sx0 - bx0) / BP_UNION_TILE;
    *tx1 = (sx1 - 1 - bx0) / BP_UNION_TILE;
    *ty0 = (sy0 - by0) / BP_UNION_TILE;
    *ty1 = (sy1 - 1 - by0) / BP_UNION_TILE;
    return true;
}

/* Coverage-union raster for a stroke whose bounding box exceeds the single
 * buffer budget. Only tiles touched by some subpath's support are visited;
 * each tile allocates a bounded BP_UNION_TILE^2 buffer over the tight union
 * of its subpaths' supports, so sparse dots across a large page cost their
 * own supports rather than the page area. Every pixel is still max-covered
 * and composited exactly once, like the single buffer. */
static bool raster_union_tiled(const bp_path *path, bp_mat ctm, bool dots_union,
                               double dot_rad, float dot_w, float out_a,
                               double half_w, int line_cap, int line_join, double miter_limit,
                               float r, float g, float b, float eff_a, bp_blend_mode bm,
                               const uint8_t *clip_mask, bp_surface *surf,
                               int bx0, int by0, int bx1, int by1) {
    int bw = bx1 - bx0, bh = by1 - by0;
    int tw = (bw + BP_UNION_TILE - 1) / BP_UNION_TILE;
    int th = (bh + BP_UNION_TILE - 1) / BP_UNION_TILE;
    if (tw <= 0 || th <= 0) return true;
    size_t nt = (size_t)tw * (size_t)th;
    if (nt > (size_t)0x7fffffff / sizeof(int) - 1) return false;
    double pad = half_w * 2.0 + 2.0;
    int *offsets = (int *)calloc(nt + 1, sizeof(int));
    if (!offsets) return false;

    for (int si = 0; si < path->sub_len; si++) {
        const bp_subpath *sub = &path->subs[si];
        bool is_dot = dots_union && bp_subpath_is_dot(path, sub, ctm);
        if (!is_dot && BP_SUB_COUNT(sub) <= 1) continue;
        int tx0, ty0, tx1, ty1;
        if (!raster_union_tile_range(path, sub, ctm, is_dot, pad, dot_rad,
                                     bx0, by0, bx1, by1, &tx0, &ty0, &tx1, &ty1)) continue;
        for (int ty = ty0; ty <= ty1; ty++)
            for (int tx = tx0; tx <= tx1; tx++)
                offsets[(size_t)ty * (size_t)tw + (size_t)tx + 1]++;
    }
    size_t total = 0;
    for (size_t t = 1; t <= nt; t++) {
        total += (size_t)offsets[t];
        if (total > (size_t)0x7fffffff) { free(offsets); return false; }
        offsets[t] = (int)total;
    }
    if (total == 0) { free(offsets); return true; }

    int *cursor = (int *)malloc(nt * sizeof(int));
    int *entries = (int *)malloc(total * sizeof(int));
    float *cov_buf = (float *)malloc((size_t)BP_UNION_TILE * (size_t)BP_UNION_TILE * sizeof(float));
    if (!cursor || !entries || !cov_buf) {
        free(offsets); free(cursor); free(entries); free(cov_buf);
        return false;
    }
    memcpy(cursor, offsets, nt * sizeof(int));
    for (int si = 0; si < path->sub_len; si++) {
        const bp_subpath *sub = &path->subs[si];
        bool is_dot = dots_union && bp_subpath_is_dot(path, sub, ctm);
        if (!is_dot && BP_SUB_COUNT(sub) <= 1) continue;
        int tx0, ty0, tx1, ty1;
        if (!raster_union_tile_range(path, sub, ctm, is_dot, pad, dot_rad,
                                     bx0, by0, bx1, by1, &tx0, &ty0, &tx1, &ty1)) continue;
        for (int ty = ty0; ty <= ty1; ty++)
            for (int tx = tx0; tx <= tx1; tx++)
                entries[cursor[(size_t)ty * (size_t)tw + (size_t)tx]++] = si;
    }

    for (int ty = 0; ty < th; ty++) {
        for (int tx = 0; tx < tw; tx++) {
            size_t ti = (size_t)ty * (size_t)tw + (size_t)tx;
            int e0 = offsets[ti], e1 = offsets[ti + 1];
            if (e0 >= e1) continue;
            int tile_x0 = bx0 + tx * BP_UNION_TILE;
            int tile_y0 = by0 + ty * BP_UNION_TILE;
            int tile_x1 = tile_x0 + BP_UNION_TILE; if (tile_x1 > bx1) tile_x1 = bx1;
            int tile_y1 = tile_y0 + BP_UNION_TILE; if (tile_y1 > by1) tile_y1 = by1;
            /* Tight window: union of the supports these entries have in this tile. */
            int rx0 = tile_x1, ry0 = tile_y1, rx1 = tile_x0, ry1 = tile_y0;
            for (int ei = e0; ei < e1; ei++) {
                const bp_subpath *sub = &path->subs[entries[ei]];
                bool is_dot = dots_union && bp_subpath_is_dot(path, sub, ctm);
                if (!is_dot && BP_SUB_COUNT(sub) <= 1) continue;
                int sx0, sy0, sx1, sy1;
                if (!raster_union_box(path, sub, ctm, is_dot, pad, dot_rad,
                                      bx0, by0, bx1, by1, &sx0, &sy0, &sx1, &sy1)) continue;
                if (sx0 < tile_x0) sx0 = tile_x0;
                if (sy0 < tile_y0) sy0 = tile_y0;
                if (sx1 > tile_x1) sx1 = tile_x1;
                if (sy1 > tile_y1) sy1 = tile_y1;
                if (sx0 >= sx1 || sy0 >= sy1) continue;
                if (sx0 < rx0) rx0 = sx0;
                if (sy0 < ry0) ry0 = sy0;
                if (sx1 > rx1) rx1 = sx1;
                if (sy1 > ry1) ry1 = sy1;
            }
            if (rx0 >= rx1 || ry0 >= ry1) continue;
            int rw = rx1 - rx0, rh = ry1 - ry0;
            memset(cov_buf, 0, (size_t)rw * (size_t)rh * sizeof(float));
            for (int ei = e0; ei < e1; ei++) {
                const bp_subpath *sub = &path->subs[entries[ei]];
                bool is_dot = dots_union && bp_subpath_is_dot(path, sub, ctm);
                if (!is_dot && BP_SUB_COUNT(sub) <= 1) continue;
                raster_union_subpath(path, sub, ctm, is_dot, dot_rad, dot_w,
                                     surf, clip_mask, cov_buf, rx0, ry0, rw, rh,
                                     half_w, line_cap, line_join, miter_limit,
                                     r, g, b, eff_a, bm);
            }
            raster_union_composite(surf, cov_buf, rx0, ry0, rw, rh, r, g, b, out_a, bm);
        }
    }
    free(cov_buf); free(entries); free(cursor); free(offsets);
    return true;
}

void bp_rast_stroke_path(const bp_path *path, bp_mat ctm,
                         double line_width, int line_cap, int line_join, double miter_limit,
                         const double *dash_arr, int dash_len, double dash_phase,
                         float r, float g, float b, float a, bp_blend_mode bm,
                         const uint8_t *clip_mask, bp_surface *surf, int num_threads) {
    if (!path || path->sub_len == 0 || !surf || (!surf->rgba && !surf->rgba8_direct) ||
        surf->w <= 0 || surf->h <= 0 || a <= 1e-7f) {
        return;
    }
    bp_surface_ensure_bg(surf);

    /* A lone degenerate subpath (zero-length line or closed single point). */
    if (path->sub_len == 1 && bp_subpath_is_dot(path, &path->subs[0], ctm)) {
        const bp_pt *q = &path->pts[path->subs[0].start];
        bp_rast_dot_stroke(q[0].x, q[0].y, ctm, line_width, line_cap, dash_arr, dash_len,
                           r, g, b, a, bm, clip_mask, surf, num_threads);
        return;
    }

    int n_dots = 0, n_real = 0;
    for (int si = 0; si < path->sub_len; si++) {
        const bp_subpath *sub = &path->subs[si];
        if (BP_SUB_COUNT(sub) <= 0) continue;
        if (bp_subpath_is_dot(path, sub, ctm)) n_dots++;
        else {
            n_real++;
            if (path->sub_len >= 64) break;
        }
    }
    const bool all_dots = (n_dots > 0 && n_real == 0);
    if (all_dots && line_cap != 1) return;

    double scale = bp_mat_scale(ctm);
    if (scale < 1e-12) scale = 1e-12;
    if (miter_limit <= 0.0) miter_limit = 10.0;

    double lw_px = (line_width <= 0.0) ? 1.0 : (line_width * scale);
    double eff_w = (lw_px < 1.0) ? 1.0 : lw_px;
    float geom_w = (lw_px < 1.0) ? (float)bp_clampd(lw_px, 0.0, 1.0) : 1.0f;
    float eff_a = a * geom_w;
    float dot_a = a;
    if (eff_a <= 1e-6f && !(all_dots && dot_a > 1e-6f && eff_a > 0.0f)) return;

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
                float duty_scale = (float)bp_clampd(duty, 0.0, 1.0);
                eff_a *= duty_scale;
                dot_a *= duty_scale;
                if (eff_a <= 1e-6f && !(all_dots && dot_a > 1e-6f)) return;
                eff_dash_len = 0;
            }
        }
    } else {
        eff_dash_len = 0;
    }

    bp_seg *dash_segs = NULL;
    int num_dash_segs = 0;
    if (eff_dash_len > 0) {
        dash_segs = expand_dashed_segments(path, ctm, dash_arr, eff_dash_len, dash_phase,
                                           surf->w, surf->h, half_w + 4.0, num_threads, &num_dash_segs);
        if (!dash_segs || num_dash_segs == 0) {
            free(dash_segs);
            return;
        }
    }

    /* Anisotropic CTM stroke expansion in user space (e.g. non-uniform scale or shear):
     * expand each segment by half line_width perpendicular in user space, then fill
     * through ctm so the pen transforms into the exact skewed/elliptical device stroke. */
    if (!dash_segs && line_width > 0.0 && lw_px >= 1.0 && !all_dots) {
        double s1 = ctm.a * ctm.a + ctm.b * ctm.b;
        double s2 = ctm.c * ctm.c + ctm.d * ctm.d;
        double dot = ctm.a * ctm.c + ctm.b * ctm.d;
        double ssum = s1 + s2;
        if (ssum > 1e-18 && (fabs(s1 - s2) > 1e-3 * ssum || fabs(dot) > 1e-3 * ssum) &&
            path->pt_len <= 1024) {
            double hw = 0.5 * line_width;
            bp_path sp;
            bp_path_init(&sp);
            for (int si = 0; si < path->sub_len; si++) {
                const bp_subpath *sub = &path->subs[si];
                int n = BP_SUB_COUNT(sub);
                if (n < 2) continue;
                bool closed = BP_SUB_CLOSED(sub);
                int nseg = closed ? n : (n - 1);
                for (int i = 0; i < nseg; i++) {
                    bp_pt p0 = path->pts[sub->start + i];
                    bp_pt p1 = path->pts[sub->start + ((i + 1) % n)];
                    double dx = p1.x - p0.x, dy = p1.y - p0.y;
                    double len = hypot(dx, dy);
                    if (len <= 1e-12) continue;
                    double tx = dx / len, ty = dy / len;
                    double nx = -ty * hw, ny = tx * hw;
                    double x0 = p0.x, y0 = p0.y, x1 = p1.x, y1 = p1.y;
                    if (!closed && line_cap == 2) {
                        if (i == 0) { x0 -= tx * hw; y0 -= ty * hw; }
                        if (i == nseg - 1) { x1 += tx * hw; y1 += ty * hw; }
                    }
                    bp_path_move(&sp, x0 + nx, y0 + ny);
                    bp_path_line(&sp, x1 + nx, y1 + ny);
                    bp_path_line(&sp, x1 - nx, y1 - ny);
                    bp_path_line(&sp, x0 - nx, y0 - ny);
                    bp_path_close(&sp);
                    if (line_cap == 1 && !closed) {
                        const int n_arc = 16;
                        if (i == 0) {
                            for (int k = 0; k < n_arc; k++) {
                                double ang = 2.0 * M_PI * (double)k / (double)n_arc;
                                double cx = p0.x + hw * cos(ang), cy = p0.y + hw * sin(ang);
                                if (k == 0) bp_path_move(&sp, cx, cy);
                                else bp_path_line(&sp, cx, cy);
                            }
                            bp_path_close(&sp);
                        }
                        if (i == nseg - 1) {
                            for (int k = 0; k < n_arc; k++) {
                                double ang = 2.0 * M_PI * (double)k / (double)n_arc;
                                double cx = p1.x + hw * cos(ang), cy = p1.y + hw * sin(ang);
                                if (k == 0) bp_path_move(&sp, cx, cy);
                                else bp_path_line(&sp, cx, cy);
                            }
                            bp_path_close(&sp);
                        }
                    }
                }
            }
            if (sp.pt_len > 0) {
                if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);
                bp_rast_fill_path_clipped(&sp, ctm, false, r, g, b, a, bm, clip_mask, 0, surf->h, surf, num_threads);
                bp_path_free(&sp);
                return;
            }
            bp_path_free(&sp);
        }
    }

    /* Fast path for single open straight segment (cannot self-overlap: zero allocation!) */
    if (!dash_segs && path->sub_len == 1 && !BP_SUB_CLOSED(&path->subs[0]) && BP_SUB_COUNT(&path->subs[0]) == 2) {
        bp_pt sp0 = path->pts[path->subs[0].start];
        bp_pt sp1 = path->pts[path->subs[0].start + 1];
        bp_pt p0, p1;
        bp_mat_apply(ctm, sp0.x, sp0.y, &p0.x, &p0.y);
        bp_mat_apply(ctm, sp1.x, sp1.y, &p1.x, &p1.y);
        if (!clip_mask && !surf->rgba && surf->rgba8_direct && surf->all_opaque &&
            !surf->premul && bm == BP_BM_NORMAL) {
            /* Batch simple single-segment strokes for L2-tiled parallel float32 execution */
            bp_sbatch_push(surf, p0, p1, half_w, line_cap, r, g, b, eff_a, num_threads);
            return;
        }
        if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);
        raster_aa_segment(surf, clip_mask, NULL, 0, 0, 0,
                          p0, p1, half_w, line_cap, 0, surf->h,
                          r, g, b, eff_a, bm);
        return;
    }

    if (surf->sbatch) bp_surface_flush_sbatch(surf, num_threads);

    bool single_pt = (path->sub_len == 1 && BP_SUB_COUNT(&path->subs[0]) <= 1);

    /* Coverage-union buffer when translucent multi-segment stroke has joins/caps that would double-blend.
     * A path holding degenerate subpaths always takes it:
     * every subpath of the stroke then shares one composite, so overlapping
     * dots paint once, and each dot is drawn with the lone-dot geometry
     * (true radius lw_px / 2 at stroke alpha) instead of the one-pixel
     * thin-stroke approximation used for ordinary sub-pixel lines.
     * Past BP_UNION_MAX_PIXELS the bounded tile raster keeps the same
     * semantics, so sparse strokes across a large page stay correct. */
    bool dots_union = (n_dots > 0 && line_cap == 1);
    bool use_union = !dash_segs && !single_pt &&
                     ((eff_a < 0.999f && path->sub_len < 64 && path->pt_len < 512 && half_w > 0.75) ||
                      (dots_union && (all_dots || (path->sub_len < 64 && path->pt_len < 512))));
    if (use_union) {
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
        if (bw > 0 && bh > 0) {
            /* All-dot strokes composite at the dot's own alpha, identical
             * to a lone dot. In a mixed stroke the buffer keeps eff_a as
             * its scale, so dots carry the reciprocal thin-stroke weight. */
            double dot_rad = 0.5 * lw_px;
            float dot_w = (all_dots || lw_px >= 1.0) ? 1.0f : (float)(1.0 / lw_px);
            float out_a = all_dots ? dot_a : eff_a;
            if ((size_t)bw * (size_t)bh <= BP_UNION_MAX_PIXELS) {
                float *cov_buf = (float *)calloc((size_t)bw * (size_t)bh, sizeof(float));
                if (cov_buf) {
                    for (int si = 0; si < path->sub_len; si++) {
                        const bp_subpath *sub = &path->subs[si];
                        bool is_dot = dots_union && bp_subpath_is_dot(path, sub, ctm);
                        raster_union_subpath(path, sub, ctm, is_dot, dot_rad, dot_w,
                                             surf, clip_mask, cov_buf, bx0, by0, bw, bh,
                                             half_w, line_cap, line_join, miter_limit,
                                             r, g, b, eff_a, bm);
                    }
                    raster_union_composite(surf, cov_buf, bx0, by0, bw, bh, r, g, b, out_a, bm);
                    free(cov_buf);
                    return;
                }
            } else if (raster_union_tiled(path, ctm, dots_union, dot_rad, dot_w, out_a,
                                          half_w, line_cap, line_join, miter_limit,
                                          r, g, b, eff_a, bm, clip_mask, surf,
                                          bx0, by0, bx1, by1)) {
                return;
            }
        }
    }

    int h = surf->h;
    int nt = num_threads > 1 ? num_threads : 1;
    bool many = dash_segs ? (num_dash_segs >= 512)
                          : (path->sub_len >= 512 || path->pt_len >= 2048);
    if (!many || h < 32 || bp_pool_is_busy()) nt = 1;
    if (nt > h) nt = h;
    if (nt > BP_POOL_MAX_WORKERS + 1) nt = BP_POOL_MAX_WORKERS + 1;

    if (nt == 1) {
        stroke_path_task t = {
            path, dash_segs, num_dash_segs, ctm,
            half_w, line_cap, line_join, miter_limit,
            surf, clip_mask, r, g, b, eff_a, bm, 0, h
        };
        stroke_path_worker(&t);
    } else {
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
        bp_pool_run_range(nt, stroke_path_worker, tasks, sizeof(tasks[0]));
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

#include "bp_builtin_font.h"

static bool load_font_face(bp_font_face *face, const char *dir, const char *filename) {
    if (face->tried) return face->loaded;
    face->tried = true;
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, filename);
    size_t len = 0;
    bool is_mmap = false;
    uint8_t *data = read_entire_file(path, &len, &is_mmap);
#if !defined(_WIN32) && !defined(__APPLE__)
    if (!data) {
        static const char * const extra_dirs[] = {
            "/usr/share/fonts/truetype/liberation",
            "/usr/share/fonts/truetype/liberation2",
            "/usr/share/fonts/TTF",
            "/usr/share/fonts/liberation-sans",
            "/usr/share/fonts/liberation-serif",
            "/usr/share/fonts/liberation-mono"
        };
        for (size_t di = 0; di < sizeof(extra_dirs) / sizeof(extra_dirs[0]) && !data; di++) {
            snprintf(path, sizeof(path), "%s/%s", extra_dirs[di], filename);
            data = read_entire_file(path, &len, &is_mmap);
        }
    }
#endif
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

static int select_font_id_uncached(bp_font_cache *fc, const char *base_font) {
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

/* Memoise the face pick per thread: the result depends only on the cache and
 * the BaseFont name, and text-heavy pages call this once per shown string.
 * The first call for a name runs the full case-insensitive classification and
 * loads the face; later calls matching the same name are a plain lookup. */
static int select_font_id(bp_font_cache *fc, const char *base_font) {
    enum { BP_SF_N = 8, BP_SF_KEY = 48 };
    static _Thread_local struct {
        const bp_font_cache *fc;
        int id;
        char key[BP_SF_KEY];
    } memo[BP_SF_N];
    if (base_font && fc) {
        size_t n = 0;
        uint32_t h = 2166136261u;
        while (base_font[n] && n + 1 < BP_SF_KEY) {
            h = (h ^ (uint8_t)base_font[n]) * 16777619u;
            n++;
        }
        if (!base_font[n]) {
            unsigned slot = (h ^ (h >> 16)) & (BP_SF_N - 1u);
            /* A font cache is allocated per document and freed on close, so a
             * new cache can land on the same address. The raw pointer alone
             * does not prove the memo belongs to this cache: only trust it when
             * the memoised face is actually loaded in the cache at hand. */
            if (memo[slot].fc == fc && memo[slot].id >= 0 && fc->faces[memo[slot].id].loaded &&
                strcmp(memo[slot].key, base_font) == 0) {
                return memo[slot].id;
            }
            int id = select_font_id_uncached(fc, base_font);
            if (id >= 0) {
                memo[slot].fc = fc;
                memo[slot].id = id;
                memcpy(memo[slot].key, base_font, n + 1u);
            }
            return id;
        }
    }
    return select_font_id_uncached(fc, base_font);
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
                       double *advance_out, bool floor_baseline) {
    if (advance_out) *advance_out = 0.0;
    if (!fc || !bytes || len == 0 || font_size <= 0.0) return;
    bp_surface_ensure_bg(surf);

    int font_id = select_font_id(fc, base_font);
    if (font_id < 0) {
        /* No system TrueType fonts available (e.g. minimal container without
         * /usr/share/fonts): render with the built-in vector stroke fallback
         * font so text is never silently dropped. */
        bool is_bold = bp_strcasestr_has(base_font, "Bold") || bp_strcasestr_has(base_font, "Black") ||
                       bp_strcasestr_has(base_font, "Heavy");
        bool is_italic = bp_strcasestr_has(base_font, "Italic") || bp_strcasestr_has(base_font, "Oblique");
        bool is_mono = bp_strcasestr_has(base_font, "Courier") || bp_strcasestr_has(base_font, "Mono") ||
                       bp_strcasestr_has(base_font, "Consolas") || bp_strcasestr_has(base_font, "Fixed");
        bool utf16be_fb = (len >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF);
        size_t pos_fb = utf16be_fb ? 2 : 0;
        double px_w_fb = font_size * hypot(text_to_dev.a, text_to_dev.b);
        double px_h_fb = font_size * hypot(text_to_dev.c, text_to_dev.d);
        if (px_h_fb < 0.5 || !surf || (!surf->rgba && !surf->rgba8_direct) ||
            surf->w <= 0 || surf->h <= 0 || a <= 1e-7f) {
            if (advance_out) {
                double total_adv = 0.0;
                while (pos_fb < len) {
                    uint32_t cp = decode_next_cp(bytes, len, &pos_fb, utf16be_fb);
                    total_adv += bp_builtin_adv_em(cp, is_mono) * font_size;
                }
                *advance_out = total_adv;
            }
            return;
        }
        uint8_t fb_id = (uint8_t)(BP_FONT_COUNT + (is_bold ? 1 : 0) + (is_italic ? 2 : 0));
        int32_t q_sx = (int32_t)llround(px_w_fb * 4.0);
        int32_t q_sy = (int32_t)llround(px_h_fb * 4.0);
        if (q_sx < 1) q_sx = 1;
        if (q_sy < 1) q_sy = 1;
        const float a_scale_fb = a * (1.0f / 255.0f);
        double cur_tx_fb = 0.0;
        while (pos_fb < len) {
            uint32_t cp = decode_next_cp(bytes, len, &pos_fb, utf16be_fb);
            double adv_em = bp_builtin_adv_em(cp, is_mono);
            double gx_dev, gy_dev;
            bp_mat_apply(text_to_dev, cur_tx_fb, 0.0, &gx_dev, &gy_dev);
            double g_margin = 2.2 * (px_w_fb > px_h_fb ? px_w_fb : px_h_fb) + 4.0;
            if (cp > 0x20u &&
                !(gx_dev + g_margin < 0.0 || gx_dev - g_margin > (double)surf->w ||
                  gy_dev + g_margin < 0.0 || gy_dev - g_margin > (double)surf->h)) {
                int gw = 0, gh = 0, xoff = 0, yoff = 0;
                const uint8_t *bmp = NULL;
                uint8_t *owned = NULL;
                if (px_w_fb <= 128.0 && px_h_fb <= 128.0) {
                    uint32_t slot = glyph_hash(fb_id, cp, q_sx, q_sy) & (BP_GLYPH_CACHE_SIZE - 1);
                    pthread_mutex_lock(&fc->mu);
                    bp_glyph_entry *e = &fc->cache[slot];
                    if (e->occupied && e->font_id == fb_id && e->codepoint == cp &&
                        e->q_sx == q_sx && e->q_sy == q_sy) {
                        gw = e->w; gh = e->h; xoff = e->xoff; yoff = e->yoff; bmp = e->bitmap;
                        pthread_mutex_unlock(&fc->mu);
                    } else {
                        pthread_mutex_unlock(&fc->mu);
                        uint8_t *nbmp = bp_builtin_raster_glyph(cp, (double)q_sx * 0.25, (double)q_sy * 0.25,
                                                                is_bold, is_italic, &gw, &gh, &xoff, &yoff);
                        if (nbmp && gw > 0 && gh > 0) {
                            pthread_mutex_lock(&fc->mu);
                            e = &fc->cache[slot];
                            size_t old_sz = (e->occupied && e->bitmap) ? ((size_t)e->w * (size_t)e->h) : 0;
                            size_t new_sz = (size_t)gw * (size_t)gh;
                            if (fc->glyph_bytes - old_sz + new_sz > BP_GLYPH_CACHE_MAX_BYTES) {
                                for (int i = 0; i < BP_GLYPH_CACHE_SIZE; i++) {
                                    free(fc->cache[i].bitmap);
                                    fc->cache[i].bitmap = NULL;
                                    fc->cache[i].occupied = false;
                                }
                                fc->glyph_bytes = 0;
                            } else if (e->occupied) {
                                free(e->bitmap);
                                fc->glyph_bytes -= old_sz;
                            }
                            e->occupied = true;
                            e->font_id = fb_id;
                            e->codepoint = cp;
                            e->q_sx = q_sx; e->q_sy = q_sy;
                            e->w = gw; e->h = gh; e->xoff = xoff; e->yoff = yoff;
                            e->bitmap = nbmp;
                            fc->glyph_bytes += new_sz;
                            bmp = nbmp;
                            pthread_mutex_unlock(&fc->mu);
                        } else {
                            free(nbmp);
                        }
                    }
                } else {
                    owned = bp_builtin_raster_glyph(cp, px_w_fb, px_h_fb, is_bold, is_italic,
                                                    &gw, &gh, &xoff, &yoff);
                    bmp = owned;
                }
                if (bmp && gw > 0 && gh > 0) {
                    int dst_x0 = (int)llround(gx_dev) + xoff;
                    int dst_y0 = (int)llround(gy_dev) + yoff;
                    int cx0 = dst_x0 < 0 ? 0 : dst_x0;
                    int cy0 = dst_y0 < 0 ? 0 : dst_y0;
                    int cx1 = (dst_x0 + gw) > surf->w ? surf->w : (dst_x0 + gw);
                    int cy1 = (dst_y0 + gh) > surf->h ? surf->h : (dst_y0 + gh);
                    if (cx0 < cx1 && cy0 < cy1) {
                        const int bx_off = cx0 - dst_x0;
                        const int span = cx1 - cx0;
                        if (!clip_mask && !surf->premul && bm == BP_BM_NORMAL && surf->rgba8_direct) {
                            for (int py = cy0; py < cy1; py++) {
                                const uint8_t *brow = &bmp[(size_t)(py - dst_y0) * (size_t)gw + (size_t)bx_off];
                                uint8_t *drow = &surf->rgba8_direct[((size_t)py * (size_t)surf->w + (size_t)cx0) * 4u];
                                for (int i = 0; i < span; i++) {
                                    uint8_t cov_u8 = brow[i];
                                    if (cov_u8 == 0) continue;
                                    composite_straight_px_u8(&drow[(size_t)i * 4u], r, g, b, (float)cov_u8 * a_scale_fb, BP_BM_NORMAL);
                                }
                            }
                        } else {
                            for (int py = cy0; py < cy1; py++) {
                                const uint8_t *brow = &bmp[(size_t)(py - dst_y0) * (size_t)gw + (size_t)bx_off];
                                size_t srow = (size_t)py * (size_t)surf->w + (size_t)cx0;
                                for (int i = 0; i < span; i++) {
                                    uint8_t cov_u8 = brow[i];
                                    if (cov_u8 == 0) continue;
                                    size_t idx = srow + (size_t)i;
                                    if (clip_mask && !clip_mask[idx]) continue;
                                    float sa = (float)cov_u8 * a_scale_fb;
                                    if (!surf->premul && surf->rgba)
                                        composite_straight_px(&surf->rgba[idx * 4], r, g, b, sa, bm);
                                    else if (!surf->premul && surf->rgba8_direct)
                                        composite_straight_px_u8(&surf->rgba8_direct[idx * 4], r, g, b, sa, bm);
                                    else
                                        bp_composite_pixel(surf, (int)idx, r, g, b, sa, bm);
                                }
                            }
                        }
                    }
                }
                free(owned);
            }
            cur_tx_fb += adv_em * font_size;
        }
        if (advance_out) *advance_out = cur_tx_fb;
        return;
    }
    /* The monospace substitute is taller than Courier; rounding its baseline
     * to nearest already matches Poppler better than flooring it. */
    if (font_id == BP_FONT_MONO || font_id == BP_FONT_MONO_BOLD)
        floor_baseline = false;
    bp_font_face *face = &fc->faces[font_id];

    bool utf16be = (len >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF);
    size_t start_pos = utf16be ? 2 : 0;

    double px_w = font_size * hypot(text_to_dev.a, text_to_dev.b);
    double px_h = font_size * hypot(text_to_dev.c, text_to_dev.d);

    /* Sub-pixel culling */
    if (px_h < 0.5 || !surf || (!surf->rgba && !surf->rgba8_direct) || surf->w <= 0 || surf->h <= 0 || a <= 1e-7f) {
        if (advance_out) {
            double total_adv = 0.0;
            size_t pos = start_pos;
            while (pos < len) {
                uint32_t cp;
                if (!utf16be && bytes[pos] < 0x80u) cp = bytes[pos++];
                else cp = decode_next_cp(bytes, len, &pos, utf16be);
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
                /* Poppler anchors substitute glyphs at floor(baseline); rounding
                 * to nearest dropped most upright text one pixel below it. */
                int dst_y0 = (int)(floor_baseline ? floor(gy_dev + 1e-4) : llround(gy_dev)) + yoff;
                int cx0 = dst_x0 < 0 ? 0 : dst_x0;
                int cy0 = dst_y0 < 0 ? 0 : dst_y0;
                int cx1 = (dst_x0 + gw) > surf->w ? surf->w : (dst_x0 + gw);
                int cy1 = (dst_y0 + gh) > surf->h ? surf->h : (dst_y0 + gh);

                const float a_scale = a * (1.0f / 255.0f);
                const int bx_off = cx0 - dst_x0;
                const int span = cx1 - cx0;
                if (!clip_mask && !surf->premul && bm == BP_BM_NORMAL && surf->rgba8_direct) {
                    for (int py = cy0; py < cy1; py++) {
                        const uint8_t *brow = &bmp[(size_t)(py - dst_y0) * (size_t)gw + (size_t)bx_off];
                        uint8_t *drow = &surf->rgba8_direct[((size_t)py * (size_t)surf->w + (size_t)cx0) * 4u];
                        for (int i = 0; i < span; i++) {
                            uint8_t cov_u8 = brow[i];
                            if (cov_u8 == 0) continue;
                            composite_straight_px_u8(&drow[(size_t)i * 4u], r, g, b, (float)cov_u8 * a_scale, BP_BM_NORMAL);
                        }
                    }
                } else if (!clip_mask && !surf->premul && bm == BP_BM_NORMAL && surf->rgba) {
                    for (int py = cy0; py < cy1; py++) {
                        const uint8_t *brow = &bmp[(size_t)(py - dst_y0) * (size_t)gw + (size_t)bx_off];
                        float *drow = &surf->rgba[((size_t)py * (size_t)surf->w + (size_t)cx0) * 4u];
                        for (int i = 0; i < span; i++) {
                            uint8_t cov_u8 = brow[i];
                            if (cov_u8 == 0) continue;
                            composite_straight_px(&drow[(size_t)i * 4u], r, g, b, (float)cov_u8 * a_scale, BP_BM_NORMAL);
                        }
                    }
                } else {
                    for (int py = cy0; py < cy1; py++) {
                        int by = py - dst_y0;
                        const uint8_t *brow = &bmp[(size_t)by * (size_t)gw];
                        size_t srow = (size_t)py * (size_t)surf->w;
                        for (int px = cx0; px < cx1; px++) {
                            uint8_t cov_u8 = brow[px - dst_x0];
                            if (cov_u8 == 0) continue;
                            size_t idx = srow + (size_t)px;
                            if (clip_mask && !clip_mask[idx]) continue;
                            float sa = (float)cov_u8 * a_scale;
                            if (!surf->premul && surf->rgba) {
                                composite_straight_px(&surf->rgba[idx * 4], r, g, b, sa, bm);
                            } else if (!surf->premul && surf->rgba8_direct) {
                                composite_straight_px_u8(&surf->rgba8_direct[idx * 4], r, g, b, sa, bm);
                            } else {
                                bp_composite_pixel(surf, (int)idx, r, g, b, sa, bm);
                            }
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
                            if (!surf->premul && surf->rgba) {
                                composite_straight_px(&surf->rgba[idx * 4], r, g, b, a * cov, bm);
                            } else if (!surf->premul && surf->rgba8_direct) {
                                composite_straight_px_u8(&surf->rgba8_direct[idx * 4], r, g, b, a * cov, bm);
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
