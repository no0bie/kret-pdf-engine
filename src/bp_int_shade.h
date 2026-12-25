/* SPDX-License-Identifier: AGPL-3.0-only */
/* Independent pixels hide the latency of dependent modular arithmetic.
 * All operands and intermediates fit nonnegative signed 31-bit arithmetic. */
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif

#if defined(__AVX2__)
/* Floor reciprocal estimate using IEEE-754 single-precision float:
 * for 0 <= t < 4*d^2 + 3*d and d <= 23169, inv_f = (float)((1.0 - 4e-7)/d)
 * guarantees floor(t/d) - 1 <= trunc((float)t * inv_f) <= floor(t/d),
 * keeping lazy residues strictly in [0, 2*d) in 3 single-uop instructions. */
static inline __m256i ps_avx2_div_f32(__m256i t, __m256 inv_f) {
    return _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_cvtepi32_ps(t), inv_f));
}
#endif

#if defined(__SSE2__) && !defined(__AVX2__)
static inline __m128i ps_sse2_mullo(__m128i a, __m128i b) {
    const __m128i lo = _mm_set1_epi64x(0xffffffffLL);
    __m128i even = _mm_and_si128(_mm_mul_epu32(a, b), lo);
    __m128i odd = _mm_slli_epi64(_mm_mul_epu32(_mm_srli_epi64(a, 32), _mm_srli_epi64(b, 32)), 32);
    return _mm_or_si128(even, odd);
}
/* Floor reciprocal estimate for four nonnegative 31-bit lanes. */
static inline __m128i ps_sse2_div_est(__m128i t, __m128i inv) {
    __m128i even = _mm_srli_epi64(_mm_mul_epu32(t, inv), 31);
    __m128i odd = _mm_slli_epi64(_mm_srli_epi64(_mm_mul_epu32(_mm_srli_epi64(t, 32), inv), 31), 32);
    return _mm_or_si128(even, odd);
}
#endif

#if defined(__SSE2__) && !defined(__AVX2__)
#if defined(__SSE4_1__)
#define PS_SSE2_BLENDV(a,b,m) _mm_blendv_epi8((a),(b),(m))
#else
static inline __m128i ps_sse2_blendv(__m128i a, __m128i b, __m128i m) {
    return _mm_or_si128(_mm_and_si128(m,b), _mm_andnot_si128(m,a));
}
#define PS_SSE2_BLENDV(a,b,m) ps_sse2_blendv((a),(b),(m))
#endif
#endif

/* One exact scalar recurrence step: b*b for a quadratic step (coef < 0),
 * otherwise coef*b.  Both products stay exact in int64. */
static inline void ps_int_scalar_step(int *pa, int *pb, int bias, int coef, int d, int is_xor) {
    int a=*pa, b=*pb; int64_t bb=b;
    int64_t f=(coef<0) ? bb*bb+bias : (int64_t)coef*bb+bias;
    int64_t t=is_xor ? ((int64_t)a ^ f) : ((int64_t)a + f);
    *pa=b; *pb=(int)(t%d);
}

#if defined(__aarch64__)
static void ps_int_run_canon_a64(int *a, int *b, int n, const bp_canon_p1 *cp) {
    const uint32_t d = cp->d;
    const uint32_t half = d >> 1;
    const float df = (float)d;
    const float ivf = (float)(1.0 / (double)d);
    float32x4_t vdf = vdupq_n_f32(df);
    float32x4_t viv = vdupq_n_f32(ivf);
    const float *fsteps = cp->fsteps;
    const uint32_t nseg = cp->nseg;
    __asm__ volatile("" : "+w"(vdf), "+w"(viv));

    for (int off = 0; off < n; off += 32) {
        int chunk = n - off;
        if (chunk > 32) chunk = 32;
        float fv_buf[32], fu_buf[32];
        for (int j = 0; j < chunk; j++) {
            uint32_t aj = (uint32_t)a[off + j] % d;
            uint32_t bj = (uint32_t)b[off + j] % d;
            uint32_t iv = (uint32_t)(((uint64_t)cp->A0 * aj + (uint64_t)cp->B0 * bj + cp->E0) % d);
            uint32_t iu = (uint32_t)(((uint64_t)cp->C0 * aj + (uint64_t)cp->D0 * bj + cp->F0) % d);
            fv_buf[j] = (iv > half) ? (float)((int32_t)iv - (int32_t)d) : (float)iv;
            fu_buf[j] = (iu > half) ? (float)((int32_t)iu - (int32_t)d) : (float)iu;
        }
        for (int j = chunk; j < 32; j++) fv_buf[j] = fu_buf[j] = 0.0f;

        float32x4_t fv[8], fu[8];
        for (int j = 0; j < 8; j++) {
            fv[j] = vld1q_f32(fv_buf + j * 4);
            fu[j] = vld1q_f32(fu_buf + j * 4);
        }

        uint32_t s = nseg;
        for (uint32_t t = 0u; ; t++) {
            uint32_t f_end;
            memcpy(&f_end, &fsteps[t * 2u], sizeof(uint32_t));
            for (; s + 1u < f_end; s += 2u) {
                float32x4_t k01 = vld1q_f32(fsteps + s * 2u);
                float32x4_t k0x = vdupq_laneq_f32(k01, 0);
                float32x4_t k1x = vdupq_laneq_f32(k01, 2);
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                for (int j = 0; j < 8; j++) {
                    float32x4_t v = vfmaq_f32(vfmaq_laneq_f32(k0x, fv[j], k01, 1), fu[j], fu[j]);
                    fv[j] = vfmsq_f32(v, vrndnq_f32(vmulq_f32(v, viv)), vdf);
                }
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                for (int j = 0; j < 8; j++) {
                    float32x4_t u = vfmaq_f32(vfmaq_laneq_f32(k1x, fu[j], k01, 3), fv[j], fv[j]);
                    fu[j] = vfmsq_f32(u, vrndnq_f32(vmulq_f32(u, viv)), vdf);
                }
            }
            for (; s < f_end; s++) {
                float32x4_t k0x = vdupq_n_f32(fsteps[s * 2u + 0u]);
                float32x4_t k0y = vdupq_n_f32(fsteps[s * 2u + 1u]);
                for (int j = 0; j < 8; j++) {
                    float32x4_t v = vfmaq_f32(vfmaq_f32(k0x, k0y, fv[j]), fu[j], fu[j]);
                    v = vfmsq_f32(v, vrndnq_f32(vmulq_f32(v, viv)), vdf);
                    fv[j] = fu[j];
                    fu[j] = v;
                }
            }
            if (t + 1u == nseg) break;
            float32x4_t ky = vdupq_n_f32(fsteps[t * 2u + 1u]);
            for (int j = 0; j < 8; j++) {
                float32x4_t sw = vaddq_f32(fv[j], ky);
                fv[j] = fu[j];
                fu[j] = vfmsq_f32(sw, vrndnq_f32(vmulq_f32(sw, viv)), vdf);
            }
        }

        for (int j = 0; j < 8; j++) {
            vst1q_f32(fv_buf + j * 4, fv[j]);
            vst1q_f32(fu_buf + j * 4, fu[j]);
        }
        for (int j = 0; j < chunk; j++) {
            int32_t ov = (int32_t)fv_buf[j];
            if (ov < 0) ov += (int32_t)d;
            if (ov >= (int32_t)d) ov -= (int32_t)d;
            int32_t ou = (int32_t)fu_buf[j];
            if (ou < 0) ou += (int32_t)d;
            if (ou >= (int32_t)d) ou -= (int32_t)d;
            a[off + j] = (int)(((uint64_t)cp->ga * (uint32_t)ov + (uint64_t)cp->la * (uint32_t)ou + cp->mu) % d);
            b[off + j] = (int)(((uint64_t)cp->al * (uint32_t)ou) % d);
        }
    }
}

static void ps_int_run_phase_a64(int *a, int *b, int n, int G,
                                 const int *bias, const int *coef, const uint8_t *sxor,
                                 int s0, int s1, int d, bool has_lin, bool has_xor,
                                 int steps_bmin) {
    if (s0 >= s1) return;
    bool all_nonneg = (steps_bmin >= 0);
    if (all_nonneg && d >= 2 && (d & (d - 1)) == 0) {
        for (int j = 0; j < n; j++) {
            if (a[j] < 0 || b[j] < 0) { all_nonneg = false; break; }
        }
        if (all_nonneg && d <= 65536) {
            /* Exact power-of-2 modulus for d <= 65536 in uint16x8_t (8 px/vec x 8 vecs = 64 px):
             * low k bits of add/mul/xor never depend on bits >= k, so mask only once at the end. */
            uint16_t mask16 = (uint16_t)(d - 1);
            uint16x8_t vmask = vdupq_n_u16(mask16);
            for (int off = 0; off < n; off += 64) {
                int chunk = n - off;
                if (chunk > 64) chunk = 64;
                uint16_t ua[64], ub[64];
                for (int j = 0; j < chunk; j++) {
                    ua[j] = (uint16_t)(a[off + j] & mask16);
                    ub[j] = (uint16_t)(b[off + j] & mask16);
                }
                for (int j = chunk; j < 64; j++) ua[j] = ub[j] = 0;
                uint16x8_t ax[8], by[8];
                for (int j = 0; j < 8; j++) {
                    ax[j] = vld1q_u16(ua + j * 8);
                    by[j] = vld1q_u16(ub + j * 8);
                }
                int i = s0;
                for (; i + 1 < s1; i += 2) {
                    int k1 = coef[i], k2 = coef[i + 1];
                    uint16x8_t c1 = vdupq_n_u16((uint16_t)bias[i]);
                    uint16x8_t c2 = vdupq_n_u16((uint16_t)bias[i + 1]);
                    uint16x8_t kv1 = vdupq_n_u16((uint16_t)k1);
                    uint16x8_t kv2 = vdupq_n_u16((uint16_t)k2);
                    uint16x8_t qm1 = vdupq_n_u16((uint16_t)-(k1 < 0));
                    uint16x8_t qm2 = vdupq_n_u16((uint16_t)-(k2 < 0));
                    uint16x8_t xm1 = vdupq_n_u16((uint16_t)-(sxor[i] != 0));
                    uint16x8_t xm2 = vdupq_n_u16((uint16_t)-(sxor[i + 1] != 0));
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                    for (int j = 0; j < 8; j++) {
                        uint16x8_t f1 = vmlaq_u16(c1, by[j], vbslq_u16(qm1, by[j], kv1));
                        ax[j] = vbslq_u16(xm1, veorq_u16(ax[j], f1), vaddq_u16(ax[j], f1));
                    }
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                    for (int j = 0; j < 8; j++) {
                        uint16x8_t f2 = vmlaq_u16(c2, ax[j], vbslq_u16(qm2, ax[j], kv2));
                        by[j] = vbslq_u16(xm2, veorq_u16(by[j], f2), vaddq_u16(by[j], f2));
                    }
                }
                for (int j = 0; j < 8; j++) {
                    vst1q_u16(ua + j * 8, vandq_u16(ax[j], vmask));
                    vst1q_u16(ub + j * 8, vandq_u16(by[j], vmask));
                }
                for (int j = 0; j < chunk; j++) {
                    a[off + j] = (int)ua[j];
                    b[off + j] = (int)ub[j];
                }
                for (; i < s1; i++) {
                    for (int j = 0; j < chunk; j++)
                        ps_int_scalar_step(&a[off + j], &b[off + j], bias[i], coef[i], d, sxor[i]);
                }
            }
            return;
        }
    }
    int bmin = bias[s0], bmax = bias[s0];
    bool ph_xor = false, ph_lin = false;
    for (int i = s0; i < s1; i++) {
        if (bias[i] < bmin) bmin = bias[i];
        if (bias[i] > bmax) bmax = bias[i];
        if (sxor[i]) ph_xor = true;
        if (coef[i] >= 0) ph_lin = true;
    }
    (void)has_lin; (void)has_xor;
    all_nonneg = (bmin >= 0);
    if (all_nonneg) {
        for (int j = 0; j < n; j++) {
            if (a[j] < 0 || b[j] < 0) { all_nonneg = false; break; }
        }
    }
    bool pow2 = (all_nonneg && d >= 2 && (d & (d - 1)) == 0);
    if (pow2) {
        /* Exact power-of-2 modulus for non-negative residues: t & (d - 1) in NEON,
         * handling both add/xor and quadratic/linear steps. 8 vectors = 32 pixels
         * per chunk so state stays in registers with zero NEON spills. */
        int mask_val = d - 1;
        int32x4_t vmask = vdupq_n_s32(mask_val);
        for (int off = 0; off < n; off += 32) {
            int chunk = n - off;
            if (chunk > 32) chunk = 32;
            for (int j = chunk; j < 32; j++) a[off + j] = b[off + j] = 0;
            int32x4_t ax[8], by[8];
            for (int j = 0; j < 8; j++) {
                ax[j] = vld1q_s32(a + off + j * 4);
                by[j] = vld1q_s32(b + off + j * 4);
            }
            int i = s0;
            for (; i + 1 < s1; i += 2) {
                int k1 = coef[i], k2 = coef[i + 1];
                int x1 = sxor[i], x2 = sxor[i + 1];
                int32x4_t c1 = vld1q_dup_s32(bias + i);
                int32x4_t c2 = vld1q_dup_s32(bias + i + 1);
                int32x4_t kv1 = vdupq_n_s32(k1);
                int32x4_t kv2 = vdupq_n_s32(k2);
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                for (int j = 0; j < 8; j++) {
                    int32x4_t f1 = (k1 < 0) ? vmlaq_s32(c1, by[j], by[j]) : vmlaq_s32(c1, by[j], kv1);
                    int32x4_t t1 = x1 ? veorq_s32(ax[j], f1) : vaddq_s32(ax[j], f1);
                    int32x4_t n1 = vandq_s32(t1, vmask);
                    int32x4_t f2 = (k2 < 0) ? vmlaq_s32(c2, n1, n1) : vmlaq_s32(c2, n1, kv2);
                    int32x4_t t2 = x2 ? veorq_s32(by[j], f2) : vaddq_s32(by[j], f2);
                    by[j] = vandq_s32(t2, vmask);
                    ax[j] = n1;
                }
            }
            for (int j = 0; j < 8; j++) {
                vst1q_s32(a + off + j * 4, ax[j]);
                vst1q_s32(b + off + j * 4, by[j]);
            }
            for (; i < s1; i++) {
                for (int j = 0; j < chunk; j++)
                    ps_int_scalar_step(&a[off + j], &b[off + j], bias[i], coef[i], d, sxor[i]);
            }
        }
        return;
    }
    bool lazy = (!ph_xor && d >= 2 && bmin >= 0 && bmax < d &&
                 (int64_t)4 * (int64_t)d * (int64_t)d + 2 * (int64_t)d + bmax + 32768 < 0x7fffffffLL &&
                 32767LL + 32767LL * 32767LL + (int64_t)d < 0x7fffffffLL);
    if (!ph_lin && !ph_xor) {
        for (int j = n; j < G; j++) a[j] = b[j] = 0;
        if (lazy) {
            int32x4_t ax[10], by[10];
            for (int j = 0; j < 10; j++) { ax[j] = vld1q_s32(a + j * 4); by[j] = vld1q_s32(b + j * 4); }
            int32x4_t inv = vdupq_n_s32((int)(2147483648u / (unsigned)d));
            int32x4_t mod = vdupq_n_s32(d);
            __asm__ volatile("" : "+w"(inv), "+w"(mod));
            int i = s0;
            for (; i + 1 < s1; i += 2) {
                int32x4_t c1 = vld1q_dup_s32(bias + i), c2 = vld1q_dup_s32(bias + i + 1);
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                for (int j = 0; j < 10; j++) {
                    int32x4_t t = vmlaq_s32(vaddq_s32(ax[j], c1), by[j], by[j]);
                    int32x4_t q = vqdmulhq_s32(t, inv);
                    int32x4_t n1 = vmlsq_s32(t, q, mod);
                    t = vmlaq_s32(vaddq_s32(by[j], c2), n1, n1);
                    q = vqdmulhq_s32(t, inv);
                    by[j] = vmlsq_s32(t, q, mod);
                    ax[j] = n1;
                }
            }
            for (int j = 0; j < 10; j++) { vst1q_s32(a + j * 4, ax[j]); vst1q_s32(b + j * 4, by[j]); }
            for (int j = 0; j < n; j++) { if (a[j] >= d) a[j] -= d; if (b[j] >= d) b[j] -= d; }
            for (; i < s1; i++) {
                for (int j = 0; j < n; j++) ps_int_scalar_step(&a[j], &b[j], bias[i], coef[i], d, 0);
            }
        } else {
            int32x4_t ax[8], by[8];
            for (int j = 0; j < 8; j++) { ax[j] = vld1q_s32(a + j * 4); by[j] = vld1q_s32(b + j * 4); }
            int32x4_t inv = vdupq_n_s32((int)(2147483648u / (unsigned)d));
            int32x4_t mod = vdupq_n_s32(d);
            for (int i = s0; i < s1; i++) {
                int32x4_t c = vdupq_n_s32(bias[i]);
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                for (int j = 0; j < 8; j++) {
                    int32x4_t t = vmlaq_s32(vaddq_s32(ax[j], c), by[j], by[j]);
                    int32x4_t rem = vmlsq_s32(t, vqdmulhq_s32(t, inv), mod);
                    ax[j] = by[j];
                    by[j] = vreinterpretq_s32_u32(vminq_u32(vreinterpretq_u32_s32(rem), vreinterpretq_u32_s32(vsubq_s32(rem, mod))));
                }
            }
            for (int j = 0; j < 8; j++) { vst1q_s32(a + j * 4, ax[j]); vst1q_s32(b + j * 4, by[j]); }
        }
        return;
    }
    if (lazy) {
        /* Mixed quadratic/linear steps with lazy reduction in NEON (8 vectors = 32 px). */
        for (int j = n; j < 32; j++) a[j] = b[j] = 0;
        int32x4_t ax[8], by[8];
        for (int j = 0; j < 8; j++) { ax[j] = vld1q_s32(a + j * 4); by[j] = vld1q_s32(b + j * 4); }
        int32x4_t inv = vdupq_n_s32((int)(2147483648u / (unsigned)d));
        int32x4_t mod = vdupq_n_s32(d);
        __asm__ volatile("" : "+w"(inv), "+w"(mod));
        int i = s0;
        for (; i + 1 < s1; i += 2) {
            int k1 = coef[i], k2 = coef[i + 1];
            int32x4_t c1 = vld1q_dup_s32(bias + i);
            int32x4_t c2 = vld1q_dup_s32(bias + i + 1);
            int32x4_t kv1 = vdupq_n_s32(k1);
            int32x4_t kv2 = vdupq_n_s32(k2);
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
            for (int j = 0; j < 8; j++) {
                int32x4_t t = (k1 < 0) ? vmlaq_s32(vaddq_s32(ax[j], c1), by[j], by[j])
                                       : vmlaq_s32(vaddq_s32(ax[j], c1), by[j], kv1);
                int32x4_t q = vqdmulhq_s32(t, inv);
                int32x4_t n1 = vmlsq_s32(t, q, mod);
                t = (k2 < 0) ? vmlaq_s32(vaddq_s32(by[j], c2), n1, n1)
                             : vmlaq_s32(vaddq_s32(by[j], c2), n1, kv2);
                q = vqdmulhq_s32(t, inv);
                by[j] = vmlsq_s32(t, q, mod);
                ax[j] = n1;
            }
        }
        for (int j = 0; j < 8; j++) { vst1q_s32(a + j * 4, ax[j]); vst1q_s32(b + j * 4, by[j]); }
        for (int j = 0; j < n; j++) { if (a[j] >= d) a[j] -= d; if (b[j] >= d) b[j] -= d; }
        for (; i < s1; i++) {
            for (int j = 0; j < n; j++) ps_int_scalar_step(&a[j], &b[j], bias[i], coef[i], d, 0);
        }
        return;
    }
    if (all_nonneg && d >= 2 && bmin >= 0 && bmax < d &&
        (int64_t)d * (int64_t)d + 2 * (int64_t)d + bmax + 65536 < 0x7fffffffLL) {
        /* Exact NEON reduction for phases containing XOR (and/or linear+quadratic):
         * keeps residues strictly in [0, d) so veorq_s32 matches scalar bit-for-bit. */
        int32x4_t inv = vdupq_n_s32((int)(2147483648u / (unsigned)d));
        int32x4_t mod = vdupq_n_s32(d);
        __asm__ volatile("" : "+w"(inv), "+w"(mod));
        for (int off = 0; off < n; off += 32) {
            int chunk = n - off;
            if (chunk > 32) chunk = 32;
            for (int j = chunk; j < 32; j++) a[off + j] = b[off + j] = 0;
            int32x4_t ax[8], by[8];
            for (int j = 0; j < 8; j++) {
                ax[j] = vld1q_s32(a + off + j * 4);
                by[j] = vld1q_s32(b + off + j * 4);
            }
            for (int i = s0; i < s1; i++) {
                int k = coef[i];
                int is_x = sxor[i];
                int32x4_t c = vld1q_dup_s32(bias + i);
                int32x4_t kv = vdupq_n_s32(k);
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                for (int j = 0; j < 8; j++) {
                    int32x4_t f = (k < 0) ? vmlaq_s32(c, by[j], by[j]) : vmlaq_s32(c, by[j], kv);
                    int32x4_t t = is_x ? veorq_s32(ax[j], f) : vaddq_s32(ax[j], f);
                    int32x4_t rem = vmlsq_s32(t, vqdmulhq_s32(t, inv), mod);
                    ax[j] = by[j];
                    by[j] = vreinterpretq_s32_u32(vminq_u32(vreinterpretq_u32_s32(rem),
                                                           vreinterpretq_u32_s32(vsubq_s32(rem, mod))));
                }
            }
            for (int j = 0; j < 8; j++) {
                vst1q_s32(a + off + j * 4, ax[j]);
                vst1q_s32(b + off + j * 4, by[j]);
            }
        }
        return;
    }
    for (int i = s0; i < s1; i++) {
        for (int j = 0; j < n; j++) ps_int_scalar_step(&a[j], &b[j], bias[i], coef[i], d, sxor[i]);
    }
}
#endif

static int ps_int_shade_row(const sh_type1_ctx *ctx, int y, bool opaque, int nc) {
    const bp_ps_func *fn=ctx->funcs[0]; const bp_ps_prog *p=fn->u.t4.prog;
    if (fn->n_in!=2 || fn->n_out!=nc || nc>4) return 0;
    int x=0, d=p->divisor, w=ctx->surf->w;
    /* Lazy reduction keeps residues in [0,2d): valid while every bias is a
     * canonical residue and both the first-round and steady-state seeds stay
     * below 2^31 (initial coordinates below 32768, steady residues below 2d). */
    bool lazy = (d>=2 && p->steps_bmin>=0 && p->steps_bmax<d &&
                 (int64_t)4*(int64_t)d*(int64_t)d + 2*(int64_t)d + p->steps_bmax + 32768 < 0x7fffffffLL &&
                 32767LL + 32767LL*32767LL + (int64_t)d < 0x7fffffffLL);
    /* Keep 5 AVX2 pairs (40 pixels) for the centered FP32 kernel (d <= 8100,
     * pure quadratic), 5 SSE2 pairs (20 pixels) on SSE2-only x86-64 so state
     * stays in 16 XMM/YMM registers without spills. */
#if defined(__AVX2__)
    int G = (lazy && !p->has_linear && d <= 8100) ? 40 : 32;
#elif defined(__aarch64__)
    bool p1_pow2 = (p->steps_bmin >= 0 && d >= 2 && (d & (d - 1)) == 0 && d <= 65536);
    bool p2_pow2 = (p->phase2_start >= p->steps ||
                    (p->steps_bmin >= 0 && p->divisor2 >= 2 &&
                     (p->divisor2 & (p->divisor2 - 1)) == 0 && p->divisor2 <= 65536));
    int G = ((p->canon_p1 || p1_pow2) && p2_pow2) ? 64 : (lazy ? (p->has_linear ? 32 : 40) : 32);
#elif defined(__SSE2__)
    int G = (lazy && !p->has_linear && d <= 8100) ? 24 : 32;
#else
    int G = lazy ? (p->has_linear ? 32 : 40) : 32;
#endif
    while (x<w) {
        /* Final block may hold 1..3 pixels; unused lanes are zero padded. */
        int a[64], b[64], n=w-x<G?w-x:G;
        for (int j=0;j<n;j+=4) {
            double u,v; bp_mat_apply(ctx->inv,x+j+0.5,y+0.5,&u,&v);
            for (int k=0;k<4;k++) {
                if (j+k>=n) break;
                double r=u+k*ctx->inv.a, s=v+k*ctx->inv.b;
                if (!(r>=ctx->dom[0] && r<=ctx->dom[1] && s>=ctx->dom[2] && s<=ctx->dom[3] &&
                      r>=fn->domain[0] && r<=fn->domain[1] && s>=fn->domain[2] && s<=fn->domain[3] &&
                      r>=0 && r<32768 && s>=0 && s<32768)) return x;
                a[j+k]=(int)r; b[j+k]=(int)s;
            }
        }
#if defined(__aarch64__)
        int p2 = p->phase2_start;
        if (p->canon_p1) {
            ps_int_run_canon_a64(a, b, n, p->canon_p1);
        } else {
            ps_int_run_phase_a64(a, b, n, G, p->bias, p->coef, p->step_xor,
                                 0, p2, d, p->has_linear != 0, p->has_xor != 0, p->steps_bmin);
        }
        if (p2 < p->steps) {
            ps_int_run_phase_a64(a, b, n, G, p->bias, p->coef, p->step_xor,
                                 p2, p->steps, p->divisor2, p->has_linear != 0, p->has_xor != 0, p->steps_bmin);
        }
#elif defined(__AVX2__)
        if (p->has_xor || p->phase2_start < p->steps) lazy = 0;
        if (lazy && !p->has_linear && d <= 8100) {
            /* Exact centered-residue FP32 FMA kernel:
             * With residues centered in [-d/2, d/2] (bounded within +-0.501*d),
             * every intermediate b*b + a + c and q*d stays strictly below 2^24
             * for d <= 8100, so all arithmetic is 100% bit-exact in float32:
             * 5 FP instructions per 8-pixel vector step, zero int<->FP crossings. */
            int i=0;
            int half_d = d >> 1;
            for(int j=0;j<n;j++) {
                int aj = a[j] % d; if (aj > half_d) aj -= d; a[j] = aj;
                int bj = b[j] % d; if (bj > half_d) bj -= d; b[j] = bj;
            }
            for(int j=n;j<G;j++) a[j]=b[j]=0;
            const __m256 inv_f = _mm256_set1_ps(1.0f / (float)d);
            const __m256 mod_f = _mm256_set1_ps((float)d);
            __m256 ax[5], by[5];
            for(int j=0;j<5;j++) {
                ax[j] = _mm256_cvtepi32_ps(_mm256_loadu_si256((const __m256i *)(a+j*8)));
                by[j] = _mm256_cvtepi32_ps(_mm256_loadu_si256((const __m256i *)(b+j*8)));
            }
            const int *bias=p->bias;
            const float *bias_f=p->bias_f;
            for(; i+1<p->steps; i+=2) {
                const __m256 c1 = bias_f ? _mm256_broadcast_ss(bias_f + i)
                                         : _mm256_set1_ps((float)(bias[i] > half_d ? bias[i] - d : bias[i]));
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 5
#endif
                for(int j=0;j<5;j++) {
                    __m256 t = _mm256_fmadd_ps(by[j], by[j], _mm256_add_ps(ax[j], c1));
                    __m256 q = _mm256_round_ps(_mm256_mul_ps(t, inv_f), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
                    ax[j] = _mm256_fnmadd_ps(q, mod_f, t);
                }
                const __m256 c2 = bias_f ? _mm256_broadcast_ss(bias_f + i + 1)
                                         : _mm256_set1_ps((float)(bias[i+1] > half_d ? bias[i+1] - d : bias[i+1]));
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 5
#endif
                for(int j=0;j<5;j++) {
                    __m256 t = _mm256_fmadd_ps(ax[j], ax[j], _mm256_add_ps(by[j], c2));
                    __m256 q = _mm256_round_ps(_mm256_mul_ps(t, inv_f), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
                    by[j] = _mm256_fnmadd_ps(q, mod_f, t);
                }
            }
            for(int j=0;j<5;j++) {
                _mm256_storeu_si256((__m256i *)(a+j*8), _mm256_cvtps_epi32(ax[j]));
                _mm256_storeu_si256((__m256i *)(b+j*8), _mm256_cvtps_epi32(by[j]));
            }
            for(int j=0;j<n;j++) {
                int aj = a[j] % d; if (aj < 0) aj += d; a[j] = aj;
                int bj = b[j] % d; if (bj < 0) bj += d; b[j] = bj;
            }
            if (i<p->steps) {
                int c=p->bias[i];
                for(int j=0;j<n;j++) {
                    int64_t t=(int64_t)a[j]+(int64_t)b[j]*b[j]+c;
                    a[j]=b[j]; b[j]=(int)(t%d);
                }
            }
        } else if (lazy && !p->has_linear) {
            int i=0;
            /* Reduce initial coordinates once into [0, d) so step 0 obeys the
             * same t < 4*d^2 + 3*d bound as steady-state lazy residues. */
            for(int j=0;j<n;j++) { a[j] %= d; b[j] %= d; }
            for(int j=n;j<G;j++) a[j]=b[j]=0;
            const __m256 inv_f=_mm256_set1_ps((float)((1.0 - 4e-7) / (double)d));
            const __m256i mod=_mm256_set1_epi32(d);
            __m256i ax[4], by[4];
            for(int j=0;j<4;j++) {
                ax[j]=_mm256_loadu_si256((const __m256i *)(a+j*8));
                by[j]=_mm256_loadu_si256((const __m256i *)(b+j*8));
            }
            const int *bias=p->bias;
            for(; i+1<p->steps; i+=2) {
                const __m256i c1=_mm256_set1_epi32(bias[i]);
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 4
#endif
                for(int j=0;j<4;j++) {
                    __m256i t=_mm256_add_epi32(_mm256_add_epi32(ax[j],c1),_mm256_mullo_epi32(by[j],by[j]));
                    ax[j]=_mm256_sub_epi32(t,_mm256_mullo_epi32(ps_avx2_div_f32(t,inv_f),mod));
                }
                const __m256i c2=_mm256_set1_epi32(bias[i+1]);
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 4
#endif
                for(int j=0;j<4;j++) {
                    __m256i t=_mm256_add_epi32(_mm256_add_epi32(by[j],c2),_mm256_mullo_epi32(ax[j],ax[j]));
                    by[j]=_mm256_sub_epi32(t,_mm256_mullo_epi32(ps_avx2_div_f32(t,inv_f),mod));
                }
            }
            for(int j=0;j<4;j++) {
                _mm256_storeu_si256((__m256i *)(a+j*8),ax[j]);
                _mm256_storeu_si256((__m256i *)(b+j*8),by[j]);
            }
            for(int j=0;j<n;j++){ if(a[j]>=d) a[j]-=d; if(b[j]>=d) b[j]-=d; }
            if (i<p->steps) {
                int c=p->bias[i];
                for(int j=0;j<n;j++) {
                    int64_t t=(int64_t)a[j]+(int64_t)b[j]*b[j]+c;
                    a[j]=b[j]; b[j]=(int)(t%d);
                }
            }
        } else if (lazy) {
            /* Mixed quadratic/linear steps: a mask picks b for quadratic
             * steps and the constant multiplier for linear ones, so the
             * inner loop stays branchless.  The mask is all ones exactly
             * when coef == -1. */
            int i=0;
            for(int j=0;j<n;j++) { a[j] %= d; b[j] %= d; }
            for(int j=n;j<G;j++) a[j]=b[j]=0;
            const __m256 inv_f=_mm256_set1_ps((float)((1.0 - 4e-7) / (double)d));
            const __m256i mod=_mm256_set1_epi32(d);
            const __m256i neg1=_mm256_set1_epi32(-1);
            __m256i ax[4], by[4];
            for(int j=0;j<4;j++) {
                ax[j]=_mm256_loadu_si256((const __m256i *)(a+j*8));
                by[j]=_mm256_loadu_si256((const __m256i *)(b+j*8));
            }
            const int *bias=p->bias, *coef=p->coef;
            for(; i+1<p->steps; i+=2) {
                const __m256i c1=_mm256_set1_epi32(bias[i]);
                const __m256i k1=_mm256_set1_epi32(coef[i]);
                const __m256i sq1=_mm256_cmpeq_epi32(k1,neg1);
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 4
#endif
                for(int j=0;j<4;j++) {
                    __m256i f1=_mm256_blendv_epi8(k1,by[j],sq1);
                    __m256i t=_mm256_add_epi32(_mm256_add_epi32(ax[j],c1),_mm256_mullo_epi32(by[j],f1));
                    ax[j]=_mm256_sub_epi32(t,_mm256_mullo_epi32(ps_avx2_div_f32(t,inv_f),mod));
                }
                const __m256i c2=_mm256_set1_epi32(bias[i+1]);
                const __m256i k2=_mm256_set1_epi32(coef[i+1]);
                const __m256i sq2=_mm256_cmpeq_epi32(k2,neg1);
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 4
#endif
                for(int j=0;j<4;j++) {
                    __m256i f2=_mm256_blendv_epi8(k2,ax[j],sq2);
                    __m256i t=_mm256_add_epi32(_mm256_add_epi32(by[j],c2),_mm256_mullo_epi32(ax[j],f2));
                    by[j]=_mm256_sub_epi32(t,_mm256_mullo_epi32(ps_avx2_div_f32(t,inv_f),mod));
                }
            }
            for(int j=0;j<4;j++) {
                _mm256_storeu_si256((__m256i *)(a+j*8),ax[j]);
                _mm256_storeu_si256((__m256i *)(b+j*8),by[j]);
            }
            for(int j=0;j<n;j++){ if(a[j]>=d) a[j]-=d; if(b[j]>=d) b[j]-=d; }
            if (i<p->steps) {
                int c=bias[i], k=coef[i];
                for(int j=0;j<n;j++) ps_int_scalar_step(&a[j],&b[j],c,k,d,0);
            }
        } else {
            for(int i=0;i<p->steps;i++) {
                int dd = (i < p->phase2_start) ? d : p->divisor2;
                for(int j=0;j<n;j++)
                    ps_int_scalar_step(&a[j],&b[j],p->bias[i],p->coef[i],dd,p->step_xor[i]);
            }
        }
#elif defined(__SSE2__)
        if (p->has_xor || p->phase2_start < p->steps) lazy = 0;
        if (lazy && !p->has_linear && d <= 8100) {
            /* Exact centered-residue SSE2 FP32 kernel:
             * Same mathematical invariant as the AVX2 kernel (all intermediates
             * strictly below 2^24 for d <= 8100), using only base SSE2
             * instructions (cvtps2dq + cvtdq2ps for round-to-nearest-even) and
             * 5 XMM pairs (20 pixels) with zero register spills on x86-64. */
            int i=0;
            int half_d = d >> 1;
            for(int j=0;j<n;j++) {
                int aj = a[j] % d; if (aj > half_d) aj -= d; a[j] = aj;
                int bj = b[j] % d; if (bj > half_d) bj -= d; b[j] = bj;
            }
            for(int j=n;j<G;j++) a[j]=b[j]=0;
            const __m128 inv_f = _mm_set1_ps(1.0f / (float)d);
            const __m128 mod_f = _mm_set1_ps((float)d);
            __m128 ax[6], by[6];
            for(int j=0;j<6;j++) {
                ax[j] = _mm_cvtepi32_ps(_mm_loadu_si128((const __m128i *)(a+j*4)));
                by[j] = _mm_cvtepi32_ps(_mm_loadu_si128((const __m128i *)(b+j*4)));
            }
            const int *bias=p->bias;
            const float *bias_f=p->bias_f;
            for(; i+1<p->steps; i+=2) {
                const __m128 c1 = bias_f ? _mm_load1_ps(bias_f + i)
                                         : _mm_set1_ps((float)(bias[i] > half_d ? bias[i] - d : bias[i]));
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 6
#endif
                for(int j=0;j<6;j++) {
                    ax[j] = _mm_add_ps(ax[j], c1);
                }
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 6
#endif
                for(int j=0;j<6;j++) {
                    __m128 t = _mm_add_ps(ax[j], _mm_mul_ps(by[j], by[j]));
                    __m128 q = _mm_cvtepi32_ps(_mm_cvtps_epi32(_mm_mul_ps(t, inv_f)));
                    ax[j] = _mm_sub_ps(t, _mm_mul_ps(q, mod_f));
                }
                const __m128 c2 = bias_f ? _mm_load1_ps(bias_f + i + 1)
                                         : _mm_set1_ps((float)(bias[i+1] > half_d ? bias[i+1] - d : bias[i+1]));
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 6
#endif
                for(int j=0;j<6;j++) {
                    by[j] = _mm_add_ps(by[j], c2);
                }
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 6
#endif
                for(int j=0;j<6;j++) {
                    __m128 t = _mm_add_ps(by[j], _mm_mul_ps(ax[j], ax[j]));
                    __m128 q = _mm_cvtepi32_ps(_mm_cvtps_epi32(_mm_mul_ps(t, inv_f)));
                    by[j] = _mm_sub_ps(t, _mm_mul_ps(q, mod_f));
                }
            }
            for(int j=0;j<6;j++) {
                _mm_storeu_si128((__m128i *)(a+j*4), _mm_cvtps_epi32(ax[j]));
                _mm_storeu_si128((__m128i *)(b+j*4), _mm_cvtps_epi32(by[j]));
            }
            for(int j=0;j<n;j++) {
                int aj = a[j] % d; if (aj < 0) aj += d; a[j] = aj;
                int bj = b[j] % d; if (bj < 0) bj += d; b[j] = bj;
            }
            if (i<p->steps) {
                int c=p->bias[i];
                for(int j=0;j<n;j++) {
                    int64_t t=(int64_t)a[j]+(int64_t)b[j]*b[j]+c;
                    a[j]=b[j]; b[j]=(int)(t%d);
                }
            }
        } else if (lazy && !p->has_linear) {
            int i=0;
            const __m128i inv=_mm_set1_epi32((int)(2147483648u/(unsigned)d));
            const __m128i mod=_mm_set1_epi32(d);
            for(int j=n;j<G;j++) a[j]=b[j]=0;
            __m128i ax[10], by[10];
            for(int j=0;j<10;j++) {
                ax[j]=_mm_loadu_si128((const __m128i *)(a+j*4));
                by[j]=_mm_loadu_si128((const __m128i *)(b+j*4));
            }
            const int *bias=p->bias;
            for(; i+1<p->steps; i+=2) {
                const __m128i c1=_mm_set1_epi32(bias[i]);
                const __m128i c2=_mm_set1_epi32(bias[i+1]);
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 10
#endif
                for(int j=0;j<10;j++) {
                    __m128i t=_mm_add_epi32(_mm_add_epi32(ax[j],c1),ps_sse2_mullo(by[j],by[j]));
                    __m128i n1=_mm_sub_epi32(t,ps_sse2_mullo(ps_sse2_div_est(t,inv),mod));
                    t=_mm_add_epi32(_mm_add_epi32(by[j],c2),ps_sse2_mullo(n1,n1));
                    by[j]=_mm_sub_epi32(t,ps_sse2_mullo(ps_sse2_div_est(t,inv),mod));
                    ax[j]=n1;
                }
            }
            for(int j=0;j<10;j++) {
                _mm_storeu_si128((__m128i *)(a+j*4),ax[j]);
                _mm_storeu_si128((__m128i *)(b+j*4),by[j]);
            }
            for(int j=0;j<n;j++){ if(a[j]>=d) a[j]-=d; if(b[j]>=d) b[j]-=d; }
            if (i<p->steps) {
                int c=p->bias[i];
                for(int j=0;j<n;j++) {
                    int64_t t=(int64_t)a[j]+(int64_t)b[j]*b[j]+c;
                    a[j]=b[j]; b[j]=(int)(t%d);
                }
            }
        } else if (lazy) {
            /* Mixed quadratic/linear steps, branchless mask as in AVX2. */
            int i=0;
            const __m128i inv=_mm_set1_epi32((int)(2147483648u/(unsigned)d));
            const __m128i mod=_mm_set1_epi32(d);
            const __m128i neg1=_mm_set1_epi32(-1);
            for(int j=n;j<G;j++) a[j]=b[j]=0;
            __m128i ax[8], by[8];
            for(int j=0;j<8;j++) {
                ax[j]=_mm_loadu_si128((const __m128i *)(a+j*4));
                by[j]=_mm_loadu_si128((const __m128i *)(b+j*4));
            }
            const int *bias=p->bias, *coef=p->coef;
            for(; i+1<p->steps; i+=2) {
                const __m128i c1=_mm_set1_epi32(bias[i]);
                const __m128i c2=_mm_set1_epi32(bias[i+1]);
                const __m128i k1=_mm_set1_epi32(coef[i]);
                const __m128i k2=_mm_set1_epi32(coef[i+1]);
                const __m128i sq1=_mm_cmpeq_epi32(k1,neg1);
                const __m128i sq2=_mm_cmpeq_epi32(k2,neg1);
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 8
#endif
                for(int j=0;j<8;j++) {
                    __m128i f1=PS_SSE2_BLENDV(k1,by[j],sq1);
                    __m128i t=_mm_add_epi32(_mm_add_epi32(ax[j],c1),ps_sse2_mullo(by[j],f1));
                    __m128i n1=_mm_sub_epi32(t,ps_sse2_mullo(ps_sse2_div_est(t,inv),mod));
                    __m128i f2=PS_SSE2_BLENDV(k2,n1,sq2);
                    t=_mm_add_epi32(_mm_add_epi32(by[j],c2),ps_sse2_mullo(n1,f2));
                    by[j]=_mm_sub_epi32(t,ps_sse2_mullo(ps_sse2_div_est(t,inv),mod));
                    ax[j]=n1;
                }
            }
            for(int j=0;j<8;j++) {
                _mm_storeu_si128((__m128i *)(a+j*4),ax[j]);
                _mm_storeu_si128((__m128i *)(b+j*4),by[j]);
            }
            for(int j=0;j<n;j++){ if(a[j]>=d) a[j]-=d; if(b[j]>=d) b[j]-=d; }
            if (i<p->steps) {
                int c=bias[i], k=coef[i];
                for(int j=0;j<n;j++) ps_int_scalar_step(&a[j],&b[j],c,k,d,0);
            }
        } else {
            for(int i=0;i<p->steps;i++) {
                int dd = (i < p->phase2_start) ? d : p->divisor2;
                for(int j=0;j<n;j++)
                    ps_int_scalar_step(&a[j],&b[j],p->bias[i],p->coef[i],dd,p->step_xor[i]);
            }
        }
#else
        (void)lazy;
        for(int i=0;i<p->steps;i++) {
            int dd = (i < p->phase2_start) ? d : p->divisor2;
            for(int j=0;j<n;j++)
                ps_int_scalar_step(&a[j],&b[j],p->bias[i],p->coef[i],dd,p->step_xor[i]);
        }
#endif
        const uint8_t *cm_row = (ctx->clip_mask && y < ctx->clip_h && ctx->clip_w >= w)
                              ? (ctx->clip_mask + (size_t)y * (size_t)ctx->clip_w + (size_t)x) : NULL;
        bool use_aff = (p->ep_affine && p->ep_nout == nc);
        for(int j=0;j<n;j++) {
            uint8_t cov = cm_row ? cm_row[j] : 255u;
            if (cov == 0) continue;
            double comp[4]={0};
            if (use_aff) {
                double da = (double)a[j], db = (double)b[j];
                for (int k = 0; k < nc; k++) comp[k] = p->ep_a[k] * da + p->ep_b[k] * db + p->ep_c[k];
            } else {
                double stack[BP_PS_STACK_MAX]; uint8_t types[BP_PS_STACK_MAX];
                stack[0]=a[j]; stack[1]=b[j]; types[0]=types[1]=0;
                ps_prog_exec_from(p,p->resume,stack,types,2,comp,nc);
            }
            if(fn->range) for(int k=0;k<nc;k++) {
                double l=fn->range[k*2], h=fn->range[k*2+1];
                comp[k]=bp_clampd(comp[k],fmin(l,h),fmax(l,h));
            }
            float r,g,bl; sh_comp_to_rgb(ctx->cs_kind,comp,nc,&r,&g,&bl);
            sh_write_pixel(ctx->surf,y*w+x+j,r,g,bl,cov,opaque && cov == 255u,ctx->alpha,ctx->bm);
        }
        x+=n;
    }
    return x;
}
