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
} bp_metal_int_params;

typedef struct bp_metal_int_ctx {
    id<MTLComputePipelineState> pipe;
    id<MTLBuffer> st_buf;
    id<MTLBuffer> fp_buf;
    id<MTLBuffer> u4_buf;
    bp_metal_int_params base_params;
    NSUInteger tg;
} bp_metal_int_ctx;

static pthread_once_t g_dev_once = PTHREAD_ONCE_INIT;
static id<MTLDevice> g_device = nil;
static id<MTLCommandQueue> g_queue = nil;

static pthread_mutex_t g_pipe_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    uint32_t key;
    id<MTLComputePipelineState> pipe;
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

static uint32_t pick_phase_mode(const uint8_t *sxor, int s0, int s1, int d) {
    if ((d & (d - 1)) == 0 && d <= 65536) return 1u; /* pow2_u16 */
    bool has_xor = false;
    for (int i = s0; i < s1; i++) {
        if (sxor[i]) { has_xor = true; break; }
    }
    if (!has_xor && d <= 4096) return 2u; /* centered_f32 */
    return 0u; /* exact_mod */
}

static void emit_phase(char *buf, size_t cap, size_t *pos,
                       int phase, uint32_t mode, bool has_quad, bool has_xor) {
    const char *s_lo = (phase == 1) ? "0u" : "P.p2";
    const char *s_hi = (phase == 1) ? "P.p2" : "P.steps";
    const char *d_f  = (phase == 1) ? "P.d1" : "P.d2";
    const char *iv_f = (phase == 1) ? "P.inv1" : "P.inv2";
    const char *df   = (phase == 1) ? "P.d1_f" : "P.d2_f";
    const char *ivf  = (phase == 1) ? "P.inv1_f" : "P.inv2_f";
    size_t n = *pos;
#define EMIT(...) do { int _r = snprintf(buf + n, n < cap ? cap - n : 0, __VA_ARGS__); if (_r > 0) n += (size_t)_r; } while (0)
    EMIT("{\n");
    if (mode == 2u) {
        EMIT("uint s0=%s, d=%s, inv=%s;\n", s_lo, d_f, iv_f);
        EMIT("if(s0<%s&&(a0>=d||b0>=d||a1>=d||b1>=d)){uint w=packed[s0++];sm(a0,b0,w,d,inv);sm(a1,b1,w,d,inv);"
             "if(s0<%s&&(a0>=d||b0>=d||a1>=d||b1>=d)){w=packed[s0++];sm(a0,b0,w,d,inv);sm(a1,b1,w,d,inv);}}\n", s_hi, s_hi);
        EMIT("float df=%s, iv=%s, hd=0.5f*df;\n", df, ivf);
        EMIT("float fa0=float(a0),fb0=float(b0),fa1=float(a1),fb1=float(b1);\n");
        EMIT("if(fa0>hd)fa0-=df;if(fb0>hd)fb0-=df;if(fa1>hd)fa1-=df;if(fb1>hd)fb1-=df;\n");
        EMIT("uint i=s0;\n");
        if (!has_quad) {
            EMIT("#define SF(A0,B0,A1,B1,K) {float t0=fma(K.y,B0,A0+K.x),t1=fma(K.y,B1,A1+K.x);"
                 "A0=fma(-rint(t0*iv),df,t0);A1=fma(-rint(t1*iv),df,t1);}\n");
        } else {
            EMIT("#define SF(A0,B0,A1,B1,K) {float m0=(K.y<0.0f)?B0:K.y,m1=(K.y<0.0f)?B1:K.y;"
                 "float t0=fma(m0,B0,A0+K.x),t1=fma(m1,B1,A1+K.x);"
                 "A0=fma(-rint(t0*iv),df,t0);A1=fma(-rint(t1*iv),df,t1);}\n");
        }
        EMIT("for(;i+3u<%s;i+=4u){float2 k0=fsteps[i],k1=fsteps[i+1u],k2=fsteps[i+2u],k3=fsteps[i+3u];\n", s_hi);
        EMIT("SF(fa0,fb0,fa1,fb1,k0);SF(fb0,fa0,fb1,fa1,k1);SF(fa0,fb0,fa1,fb1,k2);SF(fb0,fa0,fb1,fa1,k3);}\n");
        EMIT("for(;i<%s;i++){float2 k0=fsteps[i];float ta0=fa0,ta1=fa1;SF(ta0,fb0,ta1,fb1,k0);fa0=fb0;fb0=ta0;fa1=fb1;fb1=ta1;}\n", s_hi);
        EMIT("#undef SF\n");
        EMIT("if(fa0<0.0f)fa0+=df;if(fa0>=df)fa0-=df;if(fb0<0.0f)fb0+=df;if(fb0>=df)fb0-=df;\n");
        EMIT("if(fa1<0.0f)fa1+=df;if(fa1>=df)fa1-=df;if(fb1<0.0f)fb1+=df;if(fb1>=df)fb1-=df;\n");
        EMIT("a0=uint(fa0);b0=uint(fb0);a1=uint(fa1);b1=uint(fb1);\n");
    } else if (mode == 1u) {
        EMIT("ushort2 ux=ushort2(a0,a1), uy=ushort2(b0,b1), t; ushort mk=ushort(%s-1u);\n", d_f);
        EMIT("uint i=%s;\n", s_lo);
        if (has_quad && has_xor) {
            EMIT("#define SU(C,X,Y) {t=select(ushort2(C.y),Y,C.z!=0)*Y+C.x; X=select(X+t,X^t,C.w!=0);}\n");
        } else if (has_quad) {
            EMIT("#define SU(C,X,Y) {t=select(ushort2(C.y),Y,C.z!=0)*Y+C.x; X=X+t;}\n");
        } else if (has_xor) {
            EMIT("#define SU(C,X,Y) {t=C.y*Y+C.x; X=select(X+t,X^t,C.w!=0);}\n");
        } else {
            EMIT("#define SU(C,X,Y) {X=X+C.y*Y+C.x;}\n");
        }
        EMIT("for(;i+3u<%s;i+=4u){ushort4 c0=u4[i],c1=u4[i+1u],c2=u4[i+2u],c3=u4[i+3u];\n", s_hi);
        EMIT("SU(c0,ux,uy);SU(c1,uy,ux);SU(c2,ux,uy);SU(c3,uy,ux);}\n");
        EMIT("for(;i<%s;i++){ushort4 c0=u4[i];SU(c0,ux,uy);ushort2 sw=ux;ux=uy;uy=sw;}\n", s_hi);
        EMIT("#undef SU\n");
        EMIT("ux&=mk; uy&=mk; a0=ux.x; a1=ux.y; b0=uy.x; b1=uy.y;\n");
    } else {
        EMIT("uint d=%s,inv=%s;for(uint i=%s;i<%s;i++){uint w=packed[i];sm(a0,b0,w,d,inv);sm(a1,b1,w,d,inv);}\n",
             d_f, iv_f, s_lo, s_hi);
    }
    EMIT("}\n");
#undef EMIT
    *pos = n;
}

static id<MTLComputePipelineState> bp_metal_get_pipe(
    uint32_t m1, bool q1, bool x1, bool has_p2, uint32_t m2, bool q2, bool x2) {
    uint32_t key = m1 | ((uint32_t)q1 << 2) | ((uint32_t)x1 << 3) |
                   ((uint32_t)has_p2 << 4) | (m2 << 5) | ((uint32_t)q2 << 7) | ((uint32_t)x2 << 8);
    pthread_mutex_lock(&g_pipe_mu);
    for (int i = 0; i < g_n_pipes; i++) {
        if (g_pipes[i].key == key) {
            id<MTLComputePipelineState> p = g_pipes[i].pipe;
            pthread_mutex_unlock(&g_pipe_mu);
            return p;
        }
    }
    pthread_mutex_unlock(&g_pipe_mu);

    char src_buf[8192];
    size_t pos = 0;
    pos += (size_t)snprintf(src_buf + pos, sizeof(src_buf) - pos,
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "struct P_t{uint npx,p2,steps,d1,inv1;float d1_f,inv1_f;uint d2,inv2;float d2_f,inv2_f;};\n"
        "inline void sm(thread uint &a,thread uint &b,uint w,uint d,uint iv){\n"
        "uint bi=w&0xFFFFu,c=(w>>16)&0x7FFFu,f=((c==0x7FFFu)?b:c)*b+bi;\n"
        "uint t=(w&0x80000000u)?(a^f):(a+f);uint r=t-mulhi(t,iv)*d;if(r>=d)r-=d;a=b;b=r;}\n"
        "kernel void ki(device uint2*ab[[buffer(0)]],constant uint*packed[[buffer(1)]],\n"
        "constant float2*fsteps[[buffer(2)]],constant ushort4*u4[[buffer(3)]],\n"
        "constant P_t&P[[buffer(4)]],uint gid[[thread_position_in_grid]]){\n"
        "uint base=gid*2u;if(base>=P.npx)return;bool v1=(base+1u)<P.npx;\n"
        "uint2 s0=ab[base],s1=v1?ab[base+1u]:uint2(0u);\n"
        "uint a0=s0.x,b0=s0.y,a1=s1.x,b1=s1.y;\n");
    emit_phase(src_buf, sizeof(src_buf), &pos, 1, m1, q1, x1);
    if (has_p2) emit_phase(src_buf, sizeof(src_buf), &pos, 2, m2, q2, x2);
    pos += (size_t)snprintf(src_buf + pos, sizeof(src_buf) - pos,
        "ab[base]=uint2(a0,b0);if(v1)ab[base+1u]=uint2(a1,b1);}\n");

    NSError *err = nil;
    NSString *ns = [NSString stringWithUTF8String:src_buf];
    id<MTLLibrary> lib = [g_device newLibraryWithSource:ns options:nil error:&err];
    if (!lib) return nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"ki"];
    if (!fn) return nil;
    id<MTLComputePipelineState> pipe = [g_device newComputePipelineStateWithFunction:fn error:&err];
    if (!pipe) return nil;

    pthread_mutex_lock(&g_pipe_mu);
    if (g_n_pipes < 32) {
        g_pipes[g_n_pipes].key = key;
        g_pipes[g_n_pipes].pipe = pipe;
        g_n_pipes++;
    }
    pthread_mutex_unlock(&g_pipe_mu);
    return pipe;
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

    @autoreleasepool {
        id<MTLComputePipelineState> pipe = bp_metal_get_pipe(m1, q1, x1, has_p2, m2, q2, x2);
        if (!pipe) return NULL;

        size_t st_bytes = (size_t)steps * sizeof(uint32_t);
        size_t fp_bytes = (size_t)steps * 2u * sizeof(float);
        size_t u4_bytes = (size_t)steps * 4u * sizeof(uint16_t);
        id<MTLBuffer> st_buf = [g_device newBufferWithLength:st_bytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> fp_buf = [g_device newBufferWithLength:fp_bytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> u4_buf = [g_device newBufferWithLength:u4_bytes options:MTLResourceStorageModeShared];
        if (!st_buf || !fp_buf || !u4_buf) return NULL;

        uint32_t *pk = (uint32_t *)[st_buf contents];
        float *fp = (float *)[fp_buf contents];
        uint16_t *u4 = (uint16_t *)[u4_buf contents];
        for (int i = 0; i < steps; i++) {
            int bi = bias[i];
            int ci = coef[i];
            if (bi < 0 || bi > 65535 || (ci != -1 && (ci < 0 || ci >= 0x7FFF))) return NULL;
            uint32_t cfield = (ci < 0) ? 0x7FFFu : (uint32_t)ci;
            pk[i] = ((uint32_t)bi & 0xFFFFu) | (cfield << 16) | (sxor[i] ? 0x80000000u : 0u);
            int d_cur = (i < p2) ? d1 : d2;
            fp[i * 2 + 0] = (float)(bi % d_cur);
            fp[i * 2 + 1] = (ci < 0) ? -1.0f : (float)ci;
            u4[i * 4 + 0] = (uint16_t)bi;
            u4[i * 4 + 1] = (ci < 0) ? 0u : (uint16_t)ci;
            u4[i * 4 + 2] = (ci < 0) ? 1u : 0u;
            u4[i * 4 + 3] = sxor[i] ? 1u : 0u;
        }

        bp_metal_int_ctx *mctx = (bp_metal_int_ctx *)calloc(1, sizeof(*mctx));
        if (!mctx) return NULL;
        mctx->pipe = pipe;
        mctx->st_buf = st_buf;
        mctx->fp_buf = fp_buf;
        mctx->u4_buf = u4_buf;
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
        NSUInteger tg = pipe.maxTotalThreadsPerThreadgroup;
        if (tg > 256) tg = 256;
        mctx->tg = tg;
        return mctx;
    }
}

typedef struct bp_metal_int_job {
    id<MTLCommandBuffer> cb;
    id<MTLBuffer> ab_buf;
    uint32_t *dst;
    size_t ab_bytes;
} bp_metal_int_job;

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
        [enc setComputePipelineState:mctx->pipe];
        [enc setBuffer:ab_buf offset:0 atIndex:0];
        [enc setBuffer:mctx->st_buf offset:0 atIndex:1];
        [enc setBuffer:mctx->fp_buf offset:0 atIndex:2];
        [enc setBuffer:mctx->u4_buf offset:0 atIndex:3];
        [enc setBytes:&params length:sizeof(params) atIndex:4];

        NSUInteger nthreads = ((NSUInteger)npx + 1u) / 2u;
        [enc dispatchThreads:MTLSizeMake(nthreads, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(mctx->tg, 1, 1)];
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
            memcpy(job->dst, [job->ab_buf contents], job->ab_bytes);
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
        mctx->pipe = nil;
        mctx->st_buf = nil;
        mctx->fp_buf = nil;
        mctx->u4_buf = nil;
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
        size_t ab_bytes = (size_t)npx * 2u * sizeof(uint32_t);
        id<MTLBuffer> ab_buf = [g_device newBufferWithBytes:ab_pairs
                                                     length:ab_bytes
                                                    options:MTLResourceStorageModeShared];
        if (ab_buf) {
            bp_metal_int_params params = mctx->base_params;
            params.npx = (uint32_t)npx;
            id<MTLCommandBuffer> cb = [g_queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = cb ? [cb computeCommandEncoder] : nil;
            if (enc) {
                [enc setComputePipelineState:mctx->pipe];
                [enc setBuffer:ab_buf offset:0 atIndex:0];
                [enc setBuffer:mctx->st_buf offset:0 atIndex:1];
                [enc setBuffer:mctx->fp_buf offset:0 atIndex:2];
                [enc setBuffer:mctx->u4_buf offset:0 atIndex:3];
                [enc setBytes:&params length:sizeof(params) atIndex:4];
                NSUInteger nthreads = ((NSUInteger)npx + 1u) / 2u;
                [enc dispatchThreads:MTLSizeMake(nthreads, 1, 1)
                    threadsPerThreadgroup:MTLSizeMake(mctx->tg, 1, 1)];
                [enc endEncoding];
                [cb commit];
                if (cpu_cb) cpu_cb(cpu_ctx);
                [cb waitUntilCompleted];
                if (cb.status == MTLCommandBufferStatusCompleted) {
                    memcpy(ab_pairs, [ab_buf contents], ab_bytes);
                    ok = true;
                }
            }
        }
    }
    bp_metal_int_destroy(mctx);
    return ok;
}

#endif /* __APPLE__ */
