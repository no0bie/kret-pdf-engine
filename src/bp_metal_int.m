/* SPDX-License-Identifier: AGPL-3.0-only */
/* Apple Metal GPU compute path for long integer modular recurrence shadings
 * (PostScript Type 4 functions recognized by ps_int_run_compile).
 * Uses threadgroup-cached step chunks and 4 pixels/thread ILP to hide the
 * serial modular dependency chain. Bit-exact identical to ps_int_scalar_step. */
#ifdef __APPLE__

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

static const char *k_metal_int_src =
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct IntParams {\n"
"    uint npx;\n"
"    uint p2;\n"
"    uint steps;\n"
"    uint d1;\n"
"    uint inv1;\n"
"    uint d2;\n"
"    uint inv2;\n"
"    uint pow2_1;\n"
"    uint pow2_2;\n"
"};\n"
"inline void step_mod(thread uint &a, thread uint &b, uint w, uint d, uint inv) {\n"
"    uint bias = w & 0xFFFFu;\n"
"    uint coef = (w >> 16) & 0x7FFFu;\n"
"    uint f = (coef == 0x7FFFu) ? (b * b + bias) : (coef * b + bias);\n"
"    uint t = (w & 0x80000000u) ? (a ^ f) : (a + f);\n"
"    uint q = mulhi(t, inv);\n"
"    uint r = t - q * d;\n"
"    if (r >= d) r -= d;\n"
"    a = b;\n"
"    b = r;\n"
"}\n"
"inline void step_pow2(thread uint &a, thread uint &b, uint w, uint mask) {\n"
"    uint bias = w & 0xFFFFu;\n"
"    uint coef = (w >> 16) & 0x7FFFu;\n"
"    uint f = (coef == 0x7FFFu) ? (b * b + bias) : (coef * b + bias);\n"
"    uint t = (w & 0x80000000u) ? (a ^ f) : (a + f);\n"
"    a = b;\n"
"    b = t & mask;\n"
"}\n"
"kernel void ps_int_kernel(\n"
"    device uint2 *ab [[buffer(0)]],\n"
"    device const uint *packed [[buffer(1)]],\n"
"    constant IntParams &P [[buffer(2)]],\n"
"    uint gid [[thread_position_in_grid]],\n"
"    uint tid [[thread_index_in_threadgroup]])\n"
"{\n"
"    threadgroup uint s_pk[256];\n"
"    uint base = gid * 4u;\n"
"    bool v0 = base + 0u < P.npx;\n"
"    bool v1 = base + 1u < P.npx;\n"
"    bool v2 = base + 2u < P.npx;\n"
"    bool v3 = base + 3u < P.npx;\n"
"    uint2 st0 = v0 ? ab[base + 0u] : uint2(0u);\n"
"    uint2 st1 = v1 ? ab[base + 1u] : uint2(0u);\n"
"    uint2 st2 = v2 ? ab[base + 2u] : uint2(0u);\n"
"    uint2 st3 = v3 ? ab[base + 3u] : uint2(0u);\n"
"    uint a0 = st0.x, b0 = st0.y;\n"
"    uint a1 = st1.x, b1 = st1.y;\n"
"    uint a2 = st2.x, b2 = st2.y;\n"
"    uint a3 = st3.x, b3 = st3.y;\n"
"    uint d1 = P.d1, inv1 = P.inv1, mask1 = d1 - 1u;\n"
"    for (uint blk = 0; blk < P.p2; blk += 256u) {\n"
"        uint cnt = min(256u, P.p2 - blk);\n"
"        if (tid < cnt) s_pk[tid] = packed[blk + tid];\n"
"        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"        if (P.pow2_1) {\n"
"            for (uint i = 0; i < cnt; i++) {\n"
"                uint w = s_pk[i];\n"
"                step_pow2(a0, b0, w, mask1);\n"
"                step_pow2(a1, b1, w, mask1);\n"
"                step_pow2(a2, b2, w, mask1);\n"
"                step_pow2(a3, b3, w, mask1);\n"
"            }\n"
"        } else {\n"
"            for (uint i = 0; i < cnt; i++) {\n"
"                uint w = s_pk[i];\n"
"                step_mod(a0, b0, w, d1, inv1);\n"
"                step_mod(a1, b1, w, d1, inv1);\n"
"                step_mod(a2, b2, w, d1, inv1);\n"
"                step_mod(a3, b3, w, d1, inv1);\n"
"            }\n"
"        }\n"
"        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"    }\n"
"    if (P.p2 < P.steps) {\n"
"        uint d2 = P.d2, inv2 = P.inv2, mask2 = d2 - 1u;\n"
"        for (uint blk = P.p2; blk < P.steps; blk += 256u) {\n"
"            uint cnt = min(256u, P.steps - blk);\n"
"            if (tid < cnt) s_pk[tid] = packed[blk + tid];\n"
"            threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"            if (P.pow2_2) {\n"
"                for (uint i = 0; i < cnt; i++) {\n"
"                    uint w = s_pk[i];\n"
"                    step_pow2(a0, b0, w, mask2);\n"
"                    step_pow2(a1, b1, w, mask2);\n"
"                    step_pow2(a2, b2, w, mask2);\n"
"                    step_pow2(a3, b3, w, mask2);\n"
"                }\n"
"            } else {\n"
"                for (uint i = 0; i < cnt; i++) {\n"
"                    uint w = s_pk[i];\n"
"                    step_mod(a0, b0, w, d2, inv2);\n"
"                    step_mod(a1, b1, w, d2, inv2);\n"
"                    step_mod(a2, b2, w, d2, inv2);\n"
"                    step_mod(a3, b3, w, d2, inv2);\n"
"                }\n"
"            }\n"
"            threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"        }\n"
"    }\n"
"    if (v0) ab[base + 0u] = uint2(a0, b0);\n"
"    if (v1) ab[base + 1u] = uint2(a1, b1);\n"
"    if (v2) ab[base + 2u] = uint2(a2, b2);\n"
"    if (v3) ab[base + 3u] = uint2(a3, b3);\n"
"}\n";

typedef struct {
    uint32_t npx;
    uint32_t p2;
    uint32_t steps;
    uint32_t d1;
    uint32_t inv1;
    uint32_t d2;
    uint32_t inv2;
    uint32_t pow2_1;
    uint32_t pow2_2;
} bp_metal_int_params;

static pthread_once_t g_metal_once = PTHREAD_ONCE_INIT;
static id<MTLDevice> g_device = nil;
static id<MTLCommandQueue> g_queue = nil;
static id<MTLComputePipelineState> g_pipe = nil;

static void bp_metal_init_once(void) {
    @autoreleasepool {
        g_device = MTLCreateSystemDefaultDevice();
        if (!g_device) return;
        g_queue = [g_device newCommandQueue];
        if (!g_queue) { g_device = nil; return; }
        NSError *err = nil;
        NSString *src = [NSString stringWithUTF8String:k_metal_int_src];
        id<MTLLibrary> lib = [g_device newLibraryWithSource:src options:nil error:&err];
        if (!lib) { g_queue = nil; g_device = nil; return; }
        id<MTLFunction> fn = [lib newFunctionWithName:@"ps_int_kernel"];
        if (!fn) { g_queue = nil; g_device = nil; return; }
        g_pipe = [g_device newComputePipelineStateWithFunction:fn error:&err];
        if (!g_pipe) { g_queue = nil; g_device = nil; return; }
    }
}

bool bp_metal_int_run(uint32_t *ab_pairs, int npx,
                      const int *bias, const int *coef, const uint8_t *sxor,
                      int steps, int p2, int d1, int d2) {
    if (!ab_pairs || npx <= 0 || steps <= 0) return false;
    if (d1 < 2 || d1 > 32768 || d2 < 2 || d2 > 32768) return false;
    if (p2 < 0 || p2 > steps) return false;

    pthread_once(&g_metal_once, bp_metal_init_once);
    if (!g_pipe || !g_queue || !g_device) return false;

    @autoreleasepool {
        size_t ab_bytes = (size_t)npx * 2u * sizeof(uint32_t);
        size_t st_bytes = (size_t)steps * sizeof(uint32_t);
        id<MTLBuffer> ab_buf = [g_device newBufferWithBytes:ab_pairs
                                                     length:ab_bytes
                                                    options:MTLResourceStorageModeShared];
        id<MTLBuffer> st_buf = [g_device newBufferWithLength:st_bytes
                                                     options:MTLResourceStorageModeShared];
        if (!ab_buf || !st_buf) return false;

        uint32_t *pk = (uint32_t *)[st_buf contents];
        for (int i = 0; i < steps; i++) {
            int bi = bias[i];
            int ci = coef[i];
            if (bi < 0 || bi > 65535 || (ci != -1 && (ci < 0 || ci >= 0x7FFF))) return false;
            uint32_t cfield = (ci < 0) ? 0x7FFFu : (uint32_t)ci;
            pk[i] = ((uint32_t)bi & 0xFFFFu) | (cfield << 16) | (sxor[i] ? 0x80000000u : 0u);
        }

        bp_metal_int_params params;
        params.npx = (uint32_t)npx;
        params.p2 = (uint32_t)p2;
        params.steps = (uint32_t)steps;
        params.d1 = (uint32_t)d1;
        params.inv1 = (uint32_t)((1ULL << 32) / (uint64_t)d1);
        params.d2 = (uint32_t)d2;
        params.inv2 = (uint32_t)((1ULL << 32) / (uint64_t)d2);
        params.pow2_1 = ((d1 & (d1 - 1)) == 0) ? 1u : 0u;
        params.pow2_2 = ((d2 & (d2 - 1)) == 0) ? 1u : 0u;

        id<MTLCommandBuffer> cb = [g_queue commandBuffer];
        if (!cb) return false;
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:g_pipe];
        [enc setBuffer:ab_buf offset:0 atIndex:0];
        [enc setBuffer:st_buf offset:0 atIndex:1];
        [enc setBytes:&params length:sizeof(params) atIndex:2];

        NSUInteger tg = 256;
        NSUInteger nthreads = ((NSUInteger)npx + 3u) / 4u;
        NSUInteger ngroups = (nthreads + tg - 1u) / tg;
        [enc dispatchThreadgroups:MTLSizeMake(ngroups, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return false;

        memcpy(ab_pairs, [ab_buf contents], ab_bytes);
        return true;
    }
}

#endif /* __APPLE__ */
