/* SPDX-License-Identifier: AGPL-3.0-only */
/* Apple Metal GPU compute path for long integer modular recurrence shadings.
 * - Minimal specialized MSL kernel per phase mode (no dead loops)
 * - constant address space for uniform step tables (L1 uniform broadcast)
 * - 4x-unrolled centered FP32 FMA with rint() for non-XOR d <= 4096
 * - 4x-unrolled ushort2 with pre-unpacked ushort4 steps for pow2 d <= 65536
 * - Batch API (create/run_batch/destroy) for dynamic CPU+GPU work-stealing.
 * 100% bit-exact vs CPU. */
#ifdef __APPLE__

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t npx;
    uint32_t p2;
    uint32_t steps;
    uint32_t d1;
    uint32_t inv1;
    float d1_f;
    float inv1_f;
    uint32_t d2;
    uint32_t inv2;
    float d2_f;
    float inv2_f;
    uint32_t c_nseg;
    uint32_t c_A0, c_B0, c_E0, c_C0, c_D0, c_F0;
    uint32_t c_al, c_ga, c_la, c_mu;
} bp_metal_int_params;

typedef struct bp_metal_int_ctx {
    id<MTLComputePipelineState> pipe1;
    id<MTLComputePipelineState> pipe2;
    id<MTLBuffer> st_buf;
    id<MTLBuffer> fp_buf;
    id<MTLBuffer> u4_buf;
    id<MTLBuffer> ab_buf[2];
    size_t ab_cap[2];
    bp_metal_int_params base_params;
    NSUInteger tg1;
    NSUInteger tg2;
    uint32_t px1;
    uint32_t px2;
    bool has_p2;
} bp_metal_int_ctx;

static pthread_once_t g_dev_once = PTHREAD_ONCE_INIT;
static id<MTLDevice> g_device = nil;
static id<MTLCommandQueue> g_queue = nil;

static pthread_mutex_t g_pipe_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    uint32_t key;
    id<MTLComputePipelineState> pipe1;
    id<MTLComputePipelineState> pipe2;
} bp_metal_pipe_entry;
static bp_metal_pipe_entry g_pipes[32];
static int g_n_pipes = 0;

static void bp_metal_dev_init(void) {
    @autoreleasepool {
        g_device = MTLCreateSystemDefaultDevice();
        if (!g_device) return;
        g_queue = [g_device newCommandQueue];
        if (!g_queue) { g_device = nil; return; }
    }
}

static bool bp_is_odd_prime(uint32_t p) {
    if (p < 3u || (p & 1u) == 0u) return false;
    for (uint32_t q = 3u; q * q <= p; q += 2u) {
        if (p % q == 0u) return false;
    }
    return true;
}

static uint32_t bp_mod_pow(uint32_t a, uint32_t e, uint32_t p) {
    uint64_t r = 1u, b = a % p;
    while (e > 0u) {
        if (e & 1u) r = (r * b) % p;
        b = (b * b) % p;
        e >>= 1;
    }
    return (uint32_t)r;
}

static inline float bp_center_f32(uint32_t v, uint32_t p) {
    uint32_t half = p >> 1;
    return (v > half) ? (float)((int32_t)v - (int32_t)p) : (float)v;
}

/* Compile Phase 1 steps over odd prime field Z/pZ into canonical quadratic form:
 * every linear run is absorbed into the adjacent quadratic step (u^2 + d*v + k),
 * cutting mixed linear/quad chains ~2x with zero branches in the GPU inner loop. */
static bool bp_canon_compile_p1(const int *bias, const int *coef, int p2, uint32_t p,
                                float **out_fsteps, size_t *out_nfsteps,
                                bp_metal_int_params *par) {
    double H = 0.5 * (double)p + 3.0;
    if (H * H + 0.5 * (double)p * H + 0.5 * (double)p >= 16777216.0) return false;

    int n_quad = 0;
    for (int i = 0; i < p2; i++) {
        if (coef[i] < 0) n_quad++;
    }
    if (n_quad <= 0 || n_quad * 5 >= p2 * 4) return false;

    typedef struct { uint8_t is_sw; uint32_t a_lin, d_coef, c_const; } c_round;
    c_round *rds = (c_round *)malloc((size_t)(n_quad * 2 + 2) * sizeof(c_round));
    if (!rds) return false;
    int nr = 0;

    uint32_t M0[6] = { 1u, 0u, 0u, 0u, 1u, 0u };
    int i = 0;
    while (i < p2 && coef[i] >= 0) {
        uint32_t c = (uint32_t)(coef[i] % (int)p);
        uint32_t k = (uint32_t)(bias[i] % (int)p);
        uint32_t nA = (uint32_t)((M0[0] + (uint64_t)c * M0[3]) % p);
        uint32_t nB = (uint32_t)((M0[1] + (uint64_t)c * M0[4]) % p);
        uint32_t nE = (uint32_t)((M0[2] + (uint64_t)c * M0[5] + k) % p);
        M0[0] = M0[3]; M0[1] = M0[4]; M0[2] = M0[5];
        M0[3] = nA;    M0[4] = nB;    M0[5] = nE;
        i++;
    }

    uint32_t al = 1u, ga = 1u, la = 0u, mu = 0u;
    while (i < p2) {
        uint32_t kq = (uint32_t)(bias[i] % (int)p);
        i++;
        uint32_t M[6] = { 1u, 0u, 0u, 0u, 1u, 0u };
        while (i < p2 && coef[i] >= 0) {
            uint32_t c = (uint32_t)(coef[i] % (int)p);
            uint32_t k = (uint32_t)(bias[i] % (int)p);
            uint32_t nA = (uint32_t)((M[0] + (uint64_t)c * M[3]) % p);
            uint32_t nB = (uint32_t)((M[1] + (uint64_t)c * M[4]) % p);
            uint32_t nE = (uint32_t)((M[2] + (uint64_t)c * M[5] + k) % p);
            M[0] = M[3]; M[1] = M[4]; M[2] = M[5];
            M[3] = nA;   M[4] = nB;   M[5] = nE;
            i++;
        }
        uint32_t A = M[0], B = M[1], E = M[2], C = M[3], D = M[4], F = M[5];
        if (D != 0u) {
            uint32_t S = (uint32_t)(((uint64_t)D * al % p) * al % p);
            uint32_t invS = bp_mod_pow(S, p - 2u, p);
            uint32_t invD = bp_mod_pow(D, p - 2u, p);
            uint32_t a_lin = (uint32_t)((((uint64_t)C * al + (uint64_t)D * la) % p) * invS % p);
            uint32_t d_coef = (uint32_t)(((uint64_t)D * ga % p) * invS % p);
            uint32_t c_const = (uint32_t)((((uint64_t)D * ((mu + kq) % p) + F) % p) * invS % p);
            rds[nr++] = (c_round){ 0u, a_lin, d_coef, c_const };
            uint32_t ad = (uint32_t)((uint64_t)A * D % p);
            uint32_t bc = (uint32_t)((uint64_t)B * C % p);
            uint32_t det = (ad >= bc) ? (ad - bc) : (ad + p - bc);
            uint32_t ga_n = (uint32_t)(((uint64_t)det * invD % p) * al % p);
            uint32_t la_n = (uint32_t)(((uint64_t)B * invD % p) * S % p);
            uint32_t bf_d = (uint32_t)(((uint64_t)B * invD % p) * F % p);
            uint32_t mu_n = (E >= bf_d) ? (E - bf_d) : (E + p - bf_d);
            al = S; ga = ga_n; la = la_n; mu = mu_n;
        } else {
            uint32_t S = (uint32_t)((uint64_t)al * al % p);
            uint32_t invS = bp_mod_pow(S, p - 2u, p);
            uint32_t a_lin = (uint32_t)((uint64_t)la * invS % p);
            uint32_t d_coef = (uint32_t)((uint64_t)ga * invS % p);
            uint32_t c_const = (uint32_t)((uint64_t)((mu + kq) % p) * invS % p);
            rds[nr++] = (c_round){ 0u, a_lin, d_coef, c_const };
            uint32_t cal = (uint32_t)((uint64_t)C * al % p);
            uint32_t c_swap = (uint32_t)((uint64_t)F * bp_mod_pow(cal, p - 2u, p) % p);
            rds[nr++] = (c_round){ 1u, 0u, 1u, c_swap };
            uint32_t al_n = cal;
            uint32_t ga_n = (uint32_t)((uint64_t)B * S % p);
            uint32_t la_n = (uint32_t)((uint64_t)A * al % p);
            uint32_t aal_cs = (uint32_t)((uint64_t)la_n * c_swap % p);
            uint32_t mu_n = (E >= aal_cs) ? (E - aal_cs) : (E + p - aal_cs);
            al = al_n; ga = ga_n; la = la_n; mu = mu_n;
        }
    }

    uint32_t *sh = (uint32_t *)calloc((size_t)(nr + 2), sizeof(uint32_t));
    if (!sh) { free(rds); return false; }
    uint32_t inv2 = (p + 1u) >> 1;
    int n_swaps = 0;
    for (int r = 0; r < nr; r++) {
        if (rds[r].is_sw == 0u) {
            sh[r + 1] = (uint32_t)((uint64_t)rds[r].a_lin * inv2 % p);
        } else {
            n_swaps++;
        }
    }

    uint32_t n_seg = (uint32_t)(n_swaps + 1);
    size_t total_f2 = (size_t)n_seg + (size_t)(nr - n_swaps);
    float *fs = (float *)malloc(total_f2 * 2u * sizeof(float));
    if (!fs) { free(sh); free(rds); return false; }

    uint32_t seg = 0u;
    uint32_t pos = n_seg;
    for (int r = 0; r < nr; r++) {
        if (rds[r].is_sw == 0u) {
            uint64_t pos_part = (uint64_t)rds[r].c_const + sh[r + 2];
            uint64_t neg_part = ((uint64_t)sh[r + 1] * sh[r + 1] + (uint64_t)rds[r].d_coef * sh[r]) % p;
            uint32_t k_new = (uint32_t)((pos_part + p - neg_part) % p);
            fs[pos * 2u + 0u] = bp_center_f32(k_new, p);
            fs[pos * 2u + 1u] = bp_center_f32(rds[r].d_coef, p);
            pos++;
        } else {
            uint32_t k_new = (uint32_t)(((uint64_t)rds[r].c_const + sh[r + 2] + p - sh[r]) % p);
            uint32_t seg_end = pos;
            memcpy(&fs[seg * 2u + 0u], &seg_end, sizeof(uint32_t));
            fs[seg * 2u + 1u] = bp_center_f32(k_new, p);
            seg++;
        }
    }
    uint32_t final_end = pos;
    memcpy(&fs[seg * 2u + 0u], &final_end, sizeof(uint32_t));
    fs[seg * 2u + 1u] = 0.0f;

    par->c_nseg = n_seg;
    par->c_A0 = M0[0];
    par->c_B0 = M0[1];
    par->c_E0 = M0[2];
    par->c_C0 = M0[3];
    par->c_D0 = M0[4];
    par->c_F0 = (M0[5] + sh[1]) % p;
    par->c_al = al;
    par->c_ga = ga;
    par->c_la = la;
    uint32_t ga_s = (uint32_t)((uint64_t)ga * sh[nr] % p);
    par->c_mu = (mu >= ga_s) ? (mu - ga_s) : (mu + p - ga_s);

    free(sh);
    free(rds);
    *out_fsteps = fs;
    *out_nfsteps = total_f2;
    return true;
}

static uint32_t pick_phase_mode(const uint8_t *sxor, int s0, int s1, int d) {
    if ((d & (d - 1)) == 0 && d <= 65536) return 1u; /* pow2_u16 */
    bool has_xor = false;
    for (int i = s0; i < s1; i++) {
        if (sxor[i]) { has_xor = true; break; }
    }
    if (!has_xor && d <= 4096) return 2u; /* centered_f32 */
    return 0u; /* exact_mod */
}

static void emit_phase_kernel(char *buf, size_t cap, size_t *pos,
                              const char *kname, int phase, uint32_t mode,
                              bool has_quad, bool has_xor) {
    const char *s_lo = (phase == 1) ? "0u" : "P.p2";
    const char *s_hi = (phase == 1) ? "P.p2" : "P.steps";
    const char *d_f  = (phase == 1) ? "P.d1" : "P.d2";
    const char *iv_f = (phase == 1) ? "P.inv1" : "P.inv2";
    const char *df   = (phase == 1) ? "P.d1_f" : "P.d2_f";
    const char *ivf  = (phase == 1) ? "P.inv1_f" : "P.inv2_f";
    size_t n = *pos;
#define EMIT(...) do { int _r = snprintf(buf + n, n < cap ? cap - n : 0, __VA_ARGS__); if (_r > 0) n += (size_t)_r; } while (0)
    EMIT("kernel void %s(device uint2*ab[[buffer(0)]],constant uint*packed[[buffer(1)]],\n"
         "constant float2*fsteps[[buffer(2)]],constant ushort4*u4[[buffer(3)]],\n"
         "constant P_t&P[[buffer(4)]],uint gid[[thread_position_in_grid]]){\n", kname);
    if (mode == 3u) {
        /* 8 pixels/thread (2x independent float4) canonical quadratic chain:
         * interleaving two independent float4 streams hides FMA+rint latency
         * and halves constant-buffer step loads per pixel. */
        EMIT("uint base=gid*8u;if(base>=P.npx)return;\n"
             "uint d=%s;\n"
             "uint iv[8],iu[8];\n"
             "for(uint j=0u;j<8u;j++){uint idx=base+j;uint2 pj=(idx<P.npx)?ab[idx]:uint2(0u);\n"
             "uint aj=pj.x%%d,bj=pj.y%%d;\n"
             "iv[j]=(P.c_A0*aj+P.c_B0*bj+P.c_E0)%%d;iu[j]=(P.c_C0*aj+P.c_D0*bj+P.c_F0)%%d;}\n"
             "float df=%s,ivf=%s,hd=0.5f*df;\n"
             "float4 fv0=float4(iv[0],iv[1],iv[2],iv[3]),fu0=float4(iu[0],iu[1],iu[2],iu[3]);\n"
             "float4 fv1=float4(iv[4],iv[5],iv[6],iv[7]),fu1=float4(iu[4],iu[5],iu[6],iu[7]);\n"
             "fv0=select(fv0,fv0-df,fv0>hd);fu0=select(fu0,fu0-df,fu0>hd);\n"
             "fv1=select(fv1,fv1-df,fv1>hd);fu1=select(fu1,fu1-df,fu1>hd);\n"
             "#define QC2(K,V0,U0,V1,U1){"
             "V0=fma(U0,U0,fma(K.y,V0,K.x));V1=fma(U1,U1,fma(K.y,V1,K.x));"
             "V0=fma(-rint(V0*ivf),df,V0);V1=fma(-rint(V1*ivf),df,V1);}\n"
             "for(uint t=0u,s=P.c_nseg;;t++){\n"
             "uint f=as_type<uint2>(fsteps[t]).x;\n"
             "for(;s+3u<f;s+=4u){float2 k0=fsteps[s],k1=fsteps[s+1u],k2=fsteps[s+2u],k3=fsteps[s+3u];\n"
             "QC2(k0,fv0,fu0,fv1,fu1);QC2(k1,fu0,fv0,fu1,fv1);"
             "QC2(k2,fv0,fu0,fv1,fu1);QC2(k3,fu0,fv0,fu1,fv1);}\n"
             "for(;s<f;s++){float2 k0=fsteps[s];float4 t0=fv0,t1=fv1;QC2(k0,t0,fu0,t1,fu1);fv0=fu0;fu0=t0;fv1=fu1;fu1=t1;}\n"
             "if(t+1u==P.c_nseg)break;\n"
             "float ky=fsteps[t].y;float4 sw0=fv0+ky,sw1=fv1+ky;fv0=fu0;fv1=fu1;"
             "fu0=fma(-rint(sw0*ivf),df,sw0);fu1=fma(-rint(sw1*ivf),df,sw1);}\n"
             "#undef QC2\n"
             "fv0=select(fv0,fv0+df,fv0<0.0f);fv0=select(fv0,fv0-df,fv0>=df);\n"
             "fu0=select(fu0,fu0+df,fu0<0.0f);fu0=select(fu0,fu0-df,fu0>=df);\n"
             "fv1=select(fv1,fv1+df,fv1<0.0f);fv1=select(fv1,fv1-df,fv1>=df);\n"
             "fu1=select(fu1,fu1+df,fu1<0.0f);fu1=select(fu1,fu1-df,fu1>=df);\n"
             "uint ov[8]={uint(fv0.x),uint(fv0.y),uint(fv0.z),uint(fv0.w),uint(fv1.x),uint(fv1.y),uint(fv1.z),uint(fv1.w)};\n"
             "uint ou[8]={uint(fu0.x),uint(fu0.y),uint(fu0.z),uint(fu0.w),uint(fu1.x),uint(fu1.y),uint(fu1.z),uint(fu1.w)};\n"
             "for(uint j=0u;j<8u;j++){uint idx=base+j;if(idx<P.npx)"
             "ab[idx]=uint2((P.c_ga*ov[j]+P.c_la*ou[j]+P.c_mu)%%d,(P.c_al*ou[j])%%d);}}\n",
             d_f, df, ivf);
    } else if (mode == 2u) {
        /* 8 pixels/thread (2x independent float4) centered FMA */
        EMIT("uint base=gid*8u;if(base>=P.npx)return;\n"
             "uint a[8],b[8];\n"
             "for(uint j=0u;j<8u;j++){uint idx=base+j;uint2 pj=(idx<P.npx)?ab[idx]:uint2(0u);a[j]=pj.x;b[j]=pj.y;}\n"
             "uint s0=%s,d=%s,inv=%s;\n", s_lo, d_f, iv_f);
        EMIT("for(uint pre=0u;pre<2u&&s0<%s;pre++){\n"
             "bool big=false;for(uint j=0u;j<8u;j++)if(a[j]>=d||b[j]>=d){big=true;break;}\n"
             "if(!big)break;uint w=packed[s0++];for(uint j=0u;j<8u;j++)sm(a[j],b[j],w,d,inv);}\n", s_hi);
        EMIT("float df=%s,iv=%s,hd=0.5f*df;\n", df, ivf);
        EMIT("float4 fa0=float4(a[0],a[1],a[2],a[3]),fb0=float4(b[0],b[1],b[2],b[3]);\n"
             "float4 fa1=float4(a[4],a[5],a[6],a[7]),fb1=float4(b[4],b[5],b[6],b[7]);\n"
             "fa0=select(fa0,fa0-df,fa0>hd);fb0=select(fb0,fb0-df,fb0>hd);\n"
             "fa1=select(fa1,fa1-df,fa1>hd);fb1=select(fb1,fb1-df,fb1>hd);\n"
             "uint i=s0;\n");
        if (!has_quad) {
            EMIT("#define SF2(A0,B0,A1,B1,K){"
                 "float4 t0=fma(float4(K.y),B0,A0+K.x),t1=fma(float4(K.y),B1,A1+K.x);"
                 "A0=fma(-rint(t0*iv),df,t0);A1=fma(-rint(t1*iv),df,t1);}\n");
        } else {
            EMIT("#define SF2(A0,B0,A1,B1,K){"
                 "float4 m0=(K.y<0.0f)?B0:float4(K.y),m1=(K.y<0.0f)?B1:float4(K.y);"
                 "float4 t0=fma(m0,B0,A0+K.x),t1=fma(m1,B1,A1+K.x);"
                 "A0=fma(-rint(t0*iv),df,t0);A1=fma(-rint(t1*iv),df,t1);}\n");
        }
        EMIT("for(;i+3u<%s;i+=4u){float2 k0=fsteps[i],k1=fsteps[i+1u],k2=fsteps[i+2u],k3=fsteps[i+3u];\n"
             "SF2(fa0,fb0,fa1,fb1,k0);SF2(fb0,fa0,fb1,fa1,k1);SF2(fa0,fb0,fa1,fb1,k2);SF2(fb0,fa0,fb1,fa1,k3);}\n"
             "for(;i<%s;i++){float2 k0=fsteps[i];float4 t0=fa0,t1=fa1;SF2(t0,fb0,t1,fb1,k0);fa0=fb0;fb0=t0;fa1=fb1;fb1=t1;}\n"
             "#undef SF2\n", s_hi, s_hi);
        EMIT("fa0=select(fa0,fa0+df,fa0<0.0f);fa0=select(fa0,fa0-df,fa0>=df);\n"
             "fb0=select(fb0,fb0+df,fb0<0.0f);fb0=select(fb0,fb0-df,fb0>=df);\n"
             "fa1=select(fa1,fa1+df,fa1<0.0f);fa1=select(fa1,fa1-df,fa1>=df);\n"
             "fb1=select(fb1,fb1+df,fb1<0.0f);fb1=select(fb1,fb1-df,fb1>=df);\n"
             "uint oa[8]={uint(fa0.x),uint(fa0.y),uint(fa0.z),uint(fa0.w),uint(fa1.x),uint(fa1.y),uint(fa1.z),uint(fa1.w)};\n"
             "uint ob[8]={uint(fb0.x),uint(fb0.y),uint(fb0.z),uint(fb0.w),uint(fb1.x),uint(fb1.y),uint(fb1.z),uint(fb1.w)};\n"
             "for(uint j=0u;j<8u;j++){uint idx=base+j;if(idx<P.npx)ab[idx]=uint2(oa[j],ob[j]);}}\n");
    } else if (mode == 1u) {
        /* 8 pixels/thread (2x independent ushort4), 8x unrolled */
        EMIT("uint base=gid*8u;if(base>=P.npx)return;\n"
             "ushort a[8],b[8];\n"
             "for(uint j=0u;j<8u;j++){uint idx=base+j;uint2 pj=(idx<P.npx)?ab[idx]:uint2(0u);a[j]=ushort(pj.x);b[j]=ushort(pj.y);}\n"
             "ushort4 ux0=ushort4(a[0],a[1],a[2],a[3]),uy0=ushort4(b[0],b[1],b[2],b[3]);\n"
             "ushort4 ux1=ushort4(a[4],a[5],a[6],a[7]),uy1=ushort4(b[4],b[5],b[6],b[7]),t0,t1;\n"
             "ushort mk=ushort(%s-1u);uint i=%s;\n", d_f, s_lo);
        if (has_quad && has_xor) {
            EMIT("#define SU2(C,X0,Y0,X1,Y1){"
                 "t0=select(ushort4(C.y),Y0,C.z!=0)*Y0+C.x;t1=select(ushort4(C.y),Y1,C.z!=0)*Y1+C.x;"
                 "X0=select(X0+t0,X0^t0,C.w!=0);X1=select(X1+t1,X1^t1,C.w!=0);}\n");
        } else if (has_quad) {
            EMIT("#define SU2(C,X0,Y0,X1,Y1){"
                 "t0=select(ushort4(C.y),Y0,C.z!=0)*Y0+C.x;t1=select(ushort4(C.y),Y1,C.z!=0)*Y1+C.x;"
                 "X0=X0+t0;X1=X1+t1;}\n");
        } else if (has_xor) {
            EMIT("#define SU2(C,X0,Y0,X1,Y1){"
                 "t0=C.y*Y0+C.x;t1=C.y*Y1+C.x;"
                 "X0=select(X0+t0,X0^t0,C.w!=0);X1=select(X1+t1,X1^t1,C.w!=0);}\n");
        } else {
            EMIT("#define SU2(C,X0,Y0,X1,Y1){X0=X0+C.y*Y0+C.x;X1=X1+C.y*Y1+C.x;}\n");
        }
        EMIT("for(;i+7u<%s;i+=8u){ushort4 c0=u4[i],c1=u4[i+1u],c2=u4[i+2u],c3=u4[i+3u],"
             "c4=u4[i+4u],c5=u4[i+5u],c6=u4[i+6u],c7=u4[i+7u];\n"
             "SU2(c0,ux0,uy0,ux1,uy1);SU2(c1,uy0,ux0,uy1,ux1);SU2(c2,ux0,uy0,ux1,uy1);SU2(c3,uy0,ux0,uy1,ux1);"
             "SU2(c4,ux0,uy0,ux1,uy1);SU2(c5,uy0,ux0,uy1,ux1);SU2(c6,ux0,uy0,ux1,uy1);SU2(c7,uy0,ux0,uy1,ux1);}\n"
             "for(;i<%s;i++){ushort4 c0=u4[i];SU2(c0,ux0,uy0,ux1,uy1);ushort4 s0=ux0;ux0=uy0;uy0=s0;ushort4 s1=ux1;ux1=uy1;uy1=s1;}\n"
             "#undef SU2\n", s_hi, s_hi);
        EMIT("ux0&=mk;uy0&=mk;ux1&=mk;uy1&=mk;\n"
             "uint ox[8]={ux0.x,ux0.y,ux0.z,ux0.w,ux1.x,ux1.y,ux1.z,ux1.w};\n"
             "uint oy[8]={uy0.x,uy0.y,uy0.z,uy0.w,uy1.x,uy1.y,uy1.z,uy1.w};\n"
             "for(uint j=0u;j<8u;j++){uint idx=base+j;if(idx<P.npx)ab[idx]=uint2(ox[j],oy[j]);}}\n");
    } else {
        /* 2 pixels/thread exact integer Barrett */
        EMIT("uint base=gid*2u;if(base>=P.npx)return;bool v1=(base+1u)<P.npx;\n"
             "uint2 s0=ab[base],s1=v1?ab[base+1u]:uint2(0u);\n"
             "uint a0=s0.x,b0=s0.y,a1=s1.x,b1=s1.y,d=%s,inv=%s;\n"
             "for(uint i=%s;i<%s;i++){uint w=packed[i];sm(a0,b0,w,d,inv);sm(a1,b1,w,d,inv);}\n"
             "ab[base]=uint2(a0,b0);if(v1)ab[base+1u]=uint2(a1,b1);}\n", d_f, iv_f, s_lo, s_hi);
    }
#undef EMIT
    *pos = n;
}

static bool bp_metal_get_pipes(
    uint32_t m1, bool q1, bool x1, bool has_p2, uint32_t m2, bool q2, bool x2,
    id<MTLComputePipelineState> *out_p1, id<MTLComputePipelineState> *out_p2) {
    uint32_t key = m1 | ((uint32_t)q1 << 2) | ((uint32_t)x1 << 3) |
                   ((uint32_t)has_p2 << 4) | (m2 << 5) | ((uint32_t)q2 << 7) | ((uint32_t)x2 << 8);
    pthread_mutex_lock(&g_pipe_mu);
    for (int i = 0; i < g_n_pipes; i++) {
        if (g_pipes[i].key == key) {
            *out_p1 = g_pipes[i].pipe1;
            *out_p2 = g_pipes[i].pipe2;
            pthread_mutex_unlock(&g_pipe_mu);
            return true;
        }
    }
    pthread_mutex_unlock(&g_pipe_mu);

    char src_buf[12288];
    size_t pos = 0;
    pos += (size_t)snprintf(src_buf + pos, sizeof(src_buf) - pos,
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "struct P_t{uint npx,p2,steps,d1,inv1;float d1_f,inv1_f;uint d2,inv2;float d2_f,inv2_f;"
        "uint c_nseg,c_A0,c_B0,c_E0,c_C0,c_D0,c_F0,c_al,c_ga,c_la,c_mu;};\n"
        "inline void sm(thread uint &a,thread uint &b,uint w,uint d,uint iv){\n"
        "uint bi=w&0xFFFFu,c=(w>>16)&0x7FFFu,f=((c==0x7FFFu)?b:c)*b+bi;\n"
        "uint t=(w&0x80000000u)?(a^f):(a+f);uint r=t-mulhi(t,iv)*d;if(r>=d)r-=d;a=b;b=r;}\n");
    emit_phase_kernel(src_buf, sizeof(src_buf), &pos, "k1", 1, m1, q1, x1);
    if (has_p2) emit_phase_kernel(src_buf, sizeof(src_buf), &pos, "k2", 2, m2, q2, x2);

    NSError *err = nil;
    NSString *ns = [NSString stringWithUTF8String:src_buf];
    id<MTLLibrary> lib = [g_device newLibraryWithSource:ns options:nil error:&err];
    if (!lib) return false;
    id<MTLFunction> fn1 = [lib newFunctionWithName:@"k1"];
    if (!fn1) return false;

    NSString *archPath = [NSString stringWithFormat:@"%@/bp_metal_int_v6_%u.metallib", NSTemporaryDirectory(), key];
    NSURL *archURL = [NSURL fileURLWithPath:archPath];
    id<MTLBinaryArchive> arch = nil;
    bool arch_existed = [[NSFileManager defaultManager] fileExistsAtPath:archPath];
    if (@available(macOS 11.0, *)) {
        MTLBinaryArchiveDescriptor *bd = [MTLBinaryArchiveDescriptor new];
        if (arch_existed) bd.url = archURL;
        arch = [g_device newBinaryArchiveWithDescriptor:bd error:nil];
    }

    MTLComputePipelineDescriptor *pd1 = [MTLComputePipelineDescriptor new];
    pd1.computeFunction = fn1;
    if (arch) {
        if (@available(macOS 11.0, *)) pd1.binaryArchives = @[arch];
    }
    id<MTLComputePipelineState> p1 = [g_device newComputePipelineStateWithDescriptor:pd1 options:0 reflection:nil error:&err];
    if (!p1) return false;
    id<MTLComputePipelineState> p2 = nil;
    MTLComputePipelineDescriptor *pd2 = nil;
    if (has_p2) {
        id<MTLFunction> fn2 = [lib newFunctionWithName:@"k2"];
        if (!fn2) return false;
        pd2 = [MTLComputePipelineDescriptor new];
        pd2.computeFunction = fn2;
        if (arch) {
            if (@available(macOS 11.0, *)) pd2.binaryArchives = @[arch];
        }
        p2 = [g_device newComputePipelineStateWithDescriptor:pd2 options:0 reflection:nil error:&err];
        if (!p2) return false;
    }
    if (arch && !arch_existed) {
        if (@available(macOS 11.0, *)) {
            [arch addComputePipelineFunctionsWithDescriptor:pd1 error:nil];
            if (pd2) [arch addComputePipelineFunctionsWithDescriptor:pd2 error:nil];
            [arch serializeToURL:archURL error:nil];
        }
    }

    pthread_mutex_lock(&g_pipe_mu);
    if (g_n_pipes < 32) {
        g_pipes[g_n_pipes].key = key;
        g_pipes[g_n_pipes].pipe1 = p1;
        g_pipes[g_n_pipes].pipe2 = p2;
        g_n_pipes++;
    }
    pthread_mutex_unlock(&g_pipe_mu);
    *out_p1 = p1;
    *out_p2 = p2;
    return true;
}

bp_metal_int_ctx *bp_metal_int_create(const int *bias, const int *coef, const uint8_t *sxor,
                                      int steps, int p2, int d1, int d2) {
    if (steps <= 0 || d1 < 2 || d1 > 32768 || d2 < 2 || d2 > 32768 || p2 < 0 || p2 > steps) {
        return NULL;
    }
    pthread_once(&g_dev_once, bp_metal_dev_init);
    if (!g_device || !g_queue) return NULL;

    uint32_t m1 = pick_phase_mode(sxor, 0, p2, d1);
    bool has_p2 = (p2 < steps);
    uint32_t m2 = has_p2 ? pick_phase_mode(sxor, p2, steps, d2) : 0u;
    bool q1 = false, x1 = false, q2 = false, x2 = false;
    for (int i = 0; i < p2; i++) {
        if (coef[i] < 0) q1 = true;
        if (sxor[i]) x1 = true;
    }
    for (int i = p2; i < steps; i++) {
        if (coef[i] < 0) q2 = true;
        if (sxor[i]) x2 = true;
    }

    bp_metal_int_params canon_par;
    memset(&canon_par, 0, sizeof(canon_par));
    float *canon_fsteps = NULL;
    size_t canon_nfsteps = 0;
    if (m1 == 2u && d1 >= 3 && d1 <= 4096 && bp_is_odd_prime((uint32_t)d1) &&
        bp_canon_compile_p1(bias, coef, p2, (uint32_t)d1, &canon_fsteps, &canon_nfsteps, &canon_par)) {
        m1 = 3u;
    }

    @autoreleasepool {
        id<MTLComputePipelineState> pipe1 = nil, pipe2 = nil;
        if (!bp_metal_get_pipes(m1, q1, x1, has_p2, m2, q2, x2, &pipe1, &pipe2)) {
            free(canon_fsteps);
            return NULL;
        }

        size_t st_bytes = (size_t)steps * sizeof(uint32_t);
        size_t fp_elems = (m1 == 3u && canon_nfsteps > (size_t)steps) ? canon_nfsteps : (size_t)steps;
        size_t fp_bytes = fp_elems * 2u * sizeof(float);
        size_t u4_bytes = (size_t)steps * 4u * sizeof(uint16_t);
        id<MTLBuffer> st_buf = [g_device newBufferWithLength:st_bytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> fp_buf = [g_device newBufferWithLength:fp_bytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> u4_buf = [g_device newBufferWithLength:u4_bytes options:MTLResourceStorageModeShared];
        if (!st_buf || !fp_buf || !u4_buf) {
            free(canon_fsteps);
            return NULL;
        }

        uint32_t *pk = (uint32_t *)[st_buf contents];
        float *fp = (float *)[fp_buf contents];
        uint16_t *u4 = (uint16_t *)[u4_buf contents];
        if (m1 == 3u && canon_fsteps) {
            memcpy(fp, canon_fsteps, canon_nfsteps * 2u * sizeof(float));
        }
        free(canon_fsteps);
        canon_fsteps = NULL;
        for (int i = 0; i < steps; i++) {
            int bi = bias[i];
            int ci = coef[i];
            if (bi < 0 || bi > 65535 || (ci != -1 && (ci < 0 || ci >= 0x7FFF))) return NULL;
            uint32_t cfield = (ci < 0) ? 0x7FFFu : (uint32_t)ci;
            pk[i] = ((uint32_t)bi & 0xFFFFu) | (cfield << 16) | (sxor[i] ? 0x80000000u : 0u);
            if ((i < p2 && m1 == 2u) || (i >= p2 && has_p2 && m2 == 2u)) {
                int d_cur = (i < p2) ? d1 : d2;
                fp[i * 2 + 0] = (float)(bi % d_cur);
                fp[i * 2 + 1] = (ci < 0) ? -1.0f : (float)ci;
            }
            if ((i < p2 && m1 == 1u) || (i >= p2 && has_p2 && m2 == 1u)) {
                u4[i * 4 + 0] = (uint16_t)bi;
                u4[i * 4 + 1] = (ci < 0) ? 0u : (uint16_t)ci;
                u4[i * 4 + 2] = (ci < 0) ? 1u : 0u;
                u4[i * 4 + 3] = sxor[i] ? 1u : 0u;
            }
        }

        bp_metal_int_ctx *mctx = (bp_metal_int_ctx *)calloc(1, sizeof(*mctx));
        if (!mctx) return NULL;
        mctx->pipe1 = pipe1;
        mctx->pipe2 = pipe2;
        mctx->has_p2 = has_p2;
        mctx->px1 = (m1 == 0u) ? 2u : 8u;
        mctx->px2 = (m2 == 0u) ? 2u : 8u;
        mctx->st_buf = st_buf;
        mctx->fp_buf = fp_buf;
        mctx->u4_buf = u4_buf;
        mctx->base_params = canon_par;
        mctx->base_params.p2 = (uint32_t)p2;
        mctx->base_params.steps = (uint32_t)steps;
        mctx->base_params.d1 = (uint32_t)d1;
        mctx->base_params.inv1 = (uint32_t)((1ULL << 32) / (uint64_t)d1);
        mctx->base_params.d1_f = (float)d1;
        mctx->base_params.inv1_f = (float)(1.0 / (double)d1);
        mctx->base_params.d2 = (uint32_t)d2;
        mctx->base_params.inv2 = (uint32_t)((1ULL << 32) / (uint64_t)d2);
        mctx->base_params.d2_f = (float)d2;
        mctx->base_params.inv2_f = (float)(1.0 / (double)d2);
        NSUInteger tg1 = pipe1.maxTotalThreadsPerThreadgroup;
        if (tg1 > 256) tg1 = 256;
        mctx->tg1 = tg1;
        NSUInteger tg2 = pipe2 ? pipe2.maxTotalThreadsPerThreadgroup : 256;
        if (tg2 > 256) tg2 = 256;
        mctx->tg2 = tg2;
        return mctx;
    }
}

typedef struct bp_metal_int_job {
    id<MTLCommandBuffer> cb;
    id<MTLBuffer> ab_buf;
    uint32_t *dst;
    size_t ab_bytes;
} bp_metal_int_job;

uint32_t *bp_metal_int_slot_ptr(bp_metal_int_ctx *mctx, int slot, int max_npx) {
    if (!mctx || slot < 0 || slot > 1 || max_npx <= 0) return NULL;
    size_t need = (size_t)max_npx * 2u * sizeof(uint32_t);
    if (!mctx->ab_buf[slot] || mctx->ab_cap[slot] < need) {
        @autoreleasepool {
            id<MTLBuffer> nb = [g_device newBufferWithLength:need options:MTLResourceStorageModeShared];
            if (!nb) return NULL;
            mctx->ab_buf[slot] = nb;
            mctx->ab_cap[slot] = need;
        }
    }
    return (uint32_t *)[mctx->ab_buf[slot] contents];
}

bp_metal_int_job *bp_metal_int_submit_slot(bp_metal_int_ctx *mctx, int slot, int npx) {
    if (!mctx || slot < 0 || slot > 1 || npx <= 0 || !mctx->ab_buf[slot]) return NULL;
    @autoreleasepool {
        bp_metal_int_params params = mctx->base_params;
        params.npx = (uint32_t)npx;
        id<MTLCommandBuffer> cb = [g_queue commandBuffer];
        if (!cb) return NULL;
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!enc) return NULL;
        [enc setComputePipelineState:mctx->pipe1];
        [enc setBuffer:mctx->ab_buf[slot] offset:0 atIndex:0];
        [enc setBuffer:mctx->st_buf offset:0 atIndex:1];
        [enc setBuffer:mctx->fp_buf offset:0 atIndex:2];
        [enc setBuffer:mctx->u4_buf offset:0 atIndex:3];
        [enc setBytes:&params length:sizeof(params) atIndex:4];
        NSUInteger nthreads1 = ((NSUInteger)npx + mctx->px1 - 1u) / mctx->px1;
        [enc dispatchThreads:MTLSizeMake(nthreads1, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(mctx->tg1, 1, 1)];
        if (mctx->has_p2 && mctx->pipe2) {
            [enc setComputePipelineState:mctx->pipe2];
            NSUInteger nthreads2 = ((NSUInteger)npx + mctx->px2 - 1u) / mctx->px2;
            [enc dispatchThreads:MTLSizeMake(nthreads2, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(mctx->tg2, 1, 1)];
        }
        [enc endEncoding];
        [cb commit];

        bp_metal_int_job *job = (bp_metal_int_job *)calloc(1, sizeof(*job));
        if (!job) { [cb waitUntilCompleted]; return NULL; }
        job->cb = cb;
        job->ab_buf = nil;
        job->dst = NULL;
        job->ab_bytes = 0;
        return job;
    }
}

bp_metal_int_job *bp_metal_int_submit(bp_metal_int_ctx *mctx, uint32_t *ab_pairs, int npx) {
    if (!mctx || !ab_pairs || npx <= 0) return NULL;
    @autoreleasepool {
        size_t ab_bytes = (size_t)npx * 2u * sizeof(uint32_t);
        id<MTLBuffer> ab_buf = [g_device newBufferWithBytes:ab_pairs
                                                     length:ab_bytes
                                                    options:MTLResourceStorageModeShared];
        if (!ab_buf) return NULL;
        bp_metal_int_params params = mctx->base_params;
        params.npx = (uint32_t)npx;

        id<MTLCommandBuffer> cb = [g_queue commandBuffer];
        if (!cb) return NULL;
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!enc) return NULL;
        [enc setComputePipelineState:mctx->pipe1];
        [enc setBuffer:ab_buf offset:0 atIndex:0];
        [enc setBuffer:mctx->st_buf offset:0 atIndex:1];
        [enc setBuffer:mctx->fp_buf offset:0 atIndex:2];
        [enc setBuffer:mctx->u4_buf offset:0 atIndex:3];
        [enc setBytes:&params length:sizeof(params) atIndex:4];
        NSUInteger nthreads1 = ((NSUInteger)npx + mctx->px1 - 1u) / mctx->px1;
        [enc dispatchThreads:MTLSizeMake(nthreads1, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(mctx->tg1, 1, 1)];
        if (mctx->has_p2 && mctx->pipe2) {
            [enc setComputePipelineState:mctx->pipe2];
            NSUInteger nthreads2 = ((NSUInteger)npx + mctx->px2 - 1u) / mctx->px2;
            [enc dispatchThreads:MTLSizeMake(nthreads2, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(mctx->tg2, 1, 1)];
        }
        [enc endEncoding];
        [cb commit];

        bp_metal_int_job *job = (bp_metal_int_job *)calloc(1, sizeof(*job));
        if (!job) { [cb waitUntilCompleted]; return NULL; }
        job->cb = cb;
        job->ab_buf = ab_buf;
        job->dst = ab_pairs;
        job->ab_bytes = ab_bytes;
        return job;
    }
}

bool bp_metal_int_wait(bp_metal_int_job *job) {
    if (!job) return false;
    bool ok = false;
    @autoreleasepool {
        [job->cb waitUntilCompleted];
        if (job->cb.status == MTLCommandBufferStatusCompleted) {
            if (job->dst && job->ab_buf && job->ab_bytes > 0) {
                memcpy(job->dst, [job->ab_buf contents], job->ab_bytes);
            }
            ok = true;
        }
        job->cb = nil;
        job->ab_buf = nil;
        free(job);
    }
    return ok;
}

bool bp_metal_int_batch(bp_metal_int_ctx *mctx, uint32_t *ab_pairs, int npx) {
    bp_metal_int_job *job = bp_metal_int_submit(mctx, ab_pairs, npx);
    return bp_metal_int_wait(job);
}

void bp_metal_int_destroy(bp_metal_int_ctx *mctx) {
    if (!mctx) return;
    @autoreleasepool {
        mctx->pipe1 = nil;
        mctx->pipe2 = nil;
        mctx->st_buf = nil;
        mctx->fp_buf = nil;
        mctx->u4_buf = nil;
        mctx->ab_buf[0] = nil;
        mctx->ab_buf[1] = nil;
        free(mctx);
    }
}

bool bp_metal_int_run(uint32_t *ab_pairs, int npx,
                      const int *bias, const int *coef, const uint8_t *sxor,
                      int steps, int p2, int d1, int d2,
                      void (*cpu_cb)(void *), void *cpu_ctx) {
    bp_metal_int_ctx *mctx = bp_metal_int_create(bias, coef, sxor, steps, p2, d1, d2);
    if (!mctx) return false;
    bool ok = false;
    @autoreleasepool {
        bp_metal_int_job *job = bp_metal_int_submit(mctx, ab_pairs, npx);
        if (cpu_cb) cpu_cb(cpu_ctx);
        if (job) ok = bp_metal_int_wait(job);
    }
    bp_metal_int_destroy(mctx);
    return ok;
}

#endif /* __APPLE__ */
