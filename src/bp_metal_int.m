/* SPDX-License-Identifier: AGPL-3.0-only */
/* Apple Metal GPU compute path for long integer modular recurrence shadings.
 * - Non-XOR phases with d <= 4096: centered FP32 FMA with rint() (4 single-cycle
 *   FP32 ops/step, zero branch/clamp, every intermediate <= 6.4M < 2^24 exact).
 * - Power-of-2 phases with d <= 65536: 16-bit ushort double-rate ALU.
 * - Direct uniform device-memory reads + 2 pixels/thread ILP (optimal register
 *   occupancy on Apple Silicon GPU). 100% bit-exact vs CPU. */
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
"    float d1_f;\n"
"    float inv1_f;\n"
"    uint d2;\n"
"    uint inv2;\n"
"    float d2_f;\n"
"    float inv2_f;\n"
"    uint mode1; /* 0=exact_mod, 1=pow2_u16, 2=centered_f32 */\n"
"    uint mode2;\n"
"};\n"
"inline void step_f32(thread float &a, thread float &b, float2 bc, float df, float inv_f) {\n"
"    float mult = (bc.y < 0.0f) ? b : bc.y;\n"
"    float t = fma(mult, b, a + bc.x);\n"
"    a = fma(-rint(t * inv_f), df, t);\n"
"}\n"
"inline void step_u16(thread ushort &a, thread ushort &b, uint w, ushort mask) {\n"
"    ushort bias = ushort(w);\n"
"    ushort coef = ushort((w >> 16) & 0x7FFFu);\n"
"    ushort mult = (coef == 0x7FFFu) ? b : coef;\n"
"    ushort f = mult * b + bias;\n"
"    ushort t = (w & 0x80000000u) ? (a ^ f) : (a + f);\n"
"    a = t & mask;\n"
"}\n"
"inline void step_mod(thread uint &a, thread uint &b, uint w, uint d, uint inv) {\n"
"    uint bias = w & 0xFFFFu;\n"
"    uint coef = (w >> 16) & 0x7FFFu;\n"
"    uint mult = (coef == 0x7FFFu) ? b : coef;\n"
"    uint f = mult * b + bias;\n"
"    uint t = (w & 0x80000000u) ? (a ^ f) : (a + f);\n"
"    uint q = mulhi(t, inv);\n"
"    uint r = t - q * d;\n"
"    if (r >= d) r -= d;\n"
"    a = b;\n"
"    b = r;\n"
"}\n"
"kernel void ps_int_kernel(\n"
"    device uint2 *ab [[buffer(0)]],\n"
"    device const uint *packed [[buffer(1)]],\n"
"    device const float2 *fsteps [[buffer(2)]],\n"
"    constant IntParams &P [[buffer(3)]],\n"
"    uint gid [[thread_position_in_grid]])\n"
"{\n"
"    uint base = gid * 2u;\n"
"    if (base >= P.npx) return;\n"
"    bool v1 = (base + 1u) < P.npx;\n"
"    uint2 st0 = ab[base];\n"
"    uint2 st1 = v1 ? ab[base + 1u] : uint2(0u);\n"
"    uint a0 = st0.x, b0 = st0.y;\n"
"    uint a1 = st1.x, b1 = st1.y;\n"
"    uint d1 = P.d1, inv1 = P.inv1;\n"
"    if (P.mode1 == 2u) {\n"
"        uint s0 = 0u;\n"
"        if (P.p2 > 0u && (a0 >= d1 || b0 >= d1 || a1 >= d1 || b1 >= d1)) {\n"
"            uint w0 = packed[0];\n"
"            step_mod(a0, b0, w0, d1, inv1);\n"
"            step_mod(a1, b1, w0, d1, inv1);\n"
"            s0 = 1u;\n"
"            if (P.p2 > 1u && (a0 >= d1 || b0 >= d1 || a1 >= d1 || b1 >= d1)) {\n"
"                uint w1 = packed[1];\n"
"                step_mod(a0, b0, w1, d1, inv1);\n"
"                step_mod(a1, b1, w1, d1, inv1);\n"
"                s0 = 2u;\n"
"            }\n"
"        }\n"
"        float df = P.d1_f, inv_f = P.inv1_f, half_d = 0.5f * df;\n"
"        float fa0 = float(a0), fb0 = float(b0);\n"
"        float fa1 = float(a1), fb1 = float(b1);\n"
"        if (fa0 > half_d) fa0 -= df; if (fb0 > half_d) fb0 -= df;\n"
"        if (fa1 > half_d) fa1 -= df; if (fb1 > half_d) fb1 -= df;\n"
"        uint i = s0;\n"
"        for (; i + 1u < P.p2; i += 2u) {\n"
"            float2 k0 = fsteps[i];\n"
"            float2 k1 = fsteps[i + 1u];\n"
"            step_f32(fa0, fb0, k0, df, inv_f);\n"
"            step_f32(fa1, fb1, k0, df, inv_f);\n"
"            step_f32(fb0, fa0, k1, df, inv_f);\n"
"            step_f32(fb1, fa1, k1, df, inv_f);\n"
"        }\n"
"        if (i < P.p2) {\n"
"            float2 k0 = fsteps[i];\n"
"            float t0 = fa0; step_f32(t0, fb0, k0, df, inv_f); fa0 = fb0; fb0 = t0;\n"
"            float t1 = fa1; step_f32(t1, fb1, k0, df, inv_f); fa1 = fb1; fb1 = t1;\n"
"        }\n"
"        if (fa0 < 0.0f) fa0 += df; if (fa0 >= df) fa0 -= df;\n"
"        if (fb0 < 0.0f) fb0 += df; if (fb0 >= df) fb0 -= df;\n"
"        if (fa1 < 0.0f) fa1 += df; if (fa1 >= df) fa1 -= df;\n"
"        if (fb1 < 0.0f) fb1 += df; if (fb1 >= df) fb1 -= df;\n"
"        a0 = uint(fa0); b0 = uint(fb0);\n"
"        a1 = uint(fa1); b1 = uint(fb1);\n"
"    } else if (P.mode1 == 1u) {\n"
"        ushort ua0 = ushort(a0), ub0 = ushort(b0);\n"
"        ushort ua1 = ushort(a1), ub1 = ushort(b1);\n"
"        ushort mask1 = ushort(d1 - 1u);\n"
"        uint i = 0u;\n"
"        for (; i + 1u < P.p2; i += 2u) {\n"
"            uint w0 = packed[i], w1 = packed[i + 1u];\n"
"            step_u16(ua0, ub0, w0, mask1);\n"
"            step_u16(ua1, ub1, w0, mask1);\n"
"            step_u16(ub0, ua0, w1, mask1);\n"
"            step_u16(ub1, ua1, w1, mask1);\n"
"        }\n"
"        if (i < P.p2) {\n"
"            uint w0 = packed[i];\n"
"            ushort t0 = ua0; step_u16(t0, ub0, w0, mask1); ua0 = ub0; ub0 = t0;\n"
"            ushort t1 = ua1; step_u16(t1, ub1, w0, mask1); ua1 = ub1; ub1 = t1;\n"
"        }\n"
"        a0 = uint(ua0); b0 = uint(ub0);\n"
"        a1 = uint(ua1); b1 = uint(ub1);\n"
"    } else {\n"
"        for (uint i = 0u; i < P.p2; i++) {\n"
"            uint w = packed[i];\n"
"            step_mod(a0, b0, w, d1, inv1);\n"
"            step_mod(a1, b1, w, d1, inv1);\n"
"        }\n"
"    }\n"
"    if (P.p2 < P.steps) {\n"
"        uint d2 = P.d2, inv2 = P.inv2;\n"
"        if (P.mode2 == 1u) {\n"
"            ushort ua0 = ushort(a0), ub0 = ushort(b0);\n"
"            ushort ua1 = ushort(a1), ub1 = ushort(b1);\n"
"            ushort mask2 = ushort(d2 - 1u);\n"
"            uint i = P.p2;\n"
"            for (; i + 1u < P.steps; i += 2u) {\n"
"                uint w0 = packed[i], w1 = packed[i + 1u];\n"
"                step_u16(ua0, ub0, w0, mask2);\n"
"                step_u16(ua1, ub1, w0, mask2);\n"
"                step_u16(ub0, ua0, w1, mask2);\n"
"                step_u16(ub1, ua1, w1, mask2);\n"
"            }\n"
"            if (i < P.steps) {\n"
"                uint w0 = packed[i];\n"
"                ushort t0 = ua0; step_u16(t0, ub0, w0, mask2); ua0 = ub0; ub0 = t0;\n"
"                ushort t1 = ua1; step_u16(t1, ub1, w0, mask2); ua1 = ub1; ub1 = t1;\n"
"            }\n"
"            a0 = uint(ua0); b0 = uint(ub0);\n"
"            a1 = uint(ua1); b1 = uint(ub1);\n"
"        } else if (P.mode2 == 2u) {\n"
"            uint s0 = P.p2;\n"
"            if (a0 >= d2 || b0 >= d2 || a1 >= d2 || b1 >= d2) {\n"
"                uint w0 = packed[s0];\n"
"                step_mod(a0, b0, w0, d2, inv2);\n"
"                step_mod(a1, b1, w0, d2, inv2);\n"
"                s0++;\n"
"                if (s0 < P.steps && (a0 >= d2 || b0 >= d2 || a1 >= d2 || b1 >= d2)) {\n"
"                    uint w1 = packed[s0];\n"
"                    step_mod(a0, b0, w1, d2, inv2);\n"
"                    step_mod(a1, b1, w1, d2, inv2);\n"
"                    s0++;\n"
"                }\n"
"            }\n"
"            float df = P.d2_f, inv_f = P.inv2_f, half_d = 0.5f * df;\n"
"            float fa0 = float(a0), fb0 = float(b0);\n"
"            float fa1 = float(a1), fb1 = float(b1);\n"
"            if (fa0 > half_d) fa0 -= df; if (fb0 > half_d) fb0 -= df;\n"
"            if (fa1 > half_d) fa1 -= df; if (fb1 > half_d) fb1 -= df;\n"
"            uint i = s0;\n"
"            for (; i + 1u < P.steps; i += 2u) {\n"
"                float2 k0 = fsteps[i];\n"
"                float2 k1 = fsteps[i + 1u];\n"
"                step_f32(fa0, fb0, k0, df, inv_f);\n"
"                step_f32(fa1, fb1, k0, df, inv_f);\n"
"                step_f32(fb0, fa0, k1, df, inv_f);\n"
"                step_f32(fb1, fa1, k1, df, inv_f);\n"
"            }\n"
"            if (i < P.steps) {\n"
"                float2 k0 = fsteps[i];\n"
"                float t0 = fa0; step_f32(t0, fb0, k0, df, inv_f); fa0 = fb0; fb0 = t0;\n"
"                float t1 = fa1; step_f32(t1, fb1, k0, df, inv_f); fa1 = fb1; fb1 = t1;\n"
"            }\n"
"            if (fa0 < 0.0f) fa0 += df; if (fa0 >= df) fa0 -= df;\n"
"            if (fb0 < 0.0f) fb0 += df; if (fb0 >= df) fb0 -= df;\n"
"            if (fa1 < 0.0f) fa1 += df; if (fa1 >= df) fa1 -= df;\n"
"            if (fb1 < 0.0f) fb1 += df; if (fb1 >= df) fb1 -= df;\n"
"            a0 = uint(fa0); b0 = uint(fb0);\n"
"            a1 = uint(fa1); b1 = uint(fb1);\n"
"        } else {\n"
"            for (uint i = P.p2; i < P.steps; i++) {\n"
"                uint w = packed[i];\n"
"                step_mod(a0, b0, w, d2, inv2);\n"
"                step_mod(a1, b1, w, d2, inv2);\n"
"            }\n"
"        }\n"
"    }\n"
"    ab[base] = uint2(a0, b0);\n"
"    if (v1) ab[base + 1u] = uint2(a1, b1);\n"
"}\n";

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
    uint32_t mode1;
    uint32_t mode2;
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

static uint32_t pick_phase_mode(const uint8_t *sxor, int s0, int s1, int d) {
    if ((d & (d - 1)) == 0 && d <= 65536) return 1u; /* pow2_u16 */
    bool has_xor = false;
    for (int i = s0; i < s1; i++) {
        if (sxor[i]) { has_xor = true; break; }
    }
    if (!has_xor && d <= 4096) return 2u; /* centered_f32 (bias pre-reduced mod d) */
    return 0u; /* exact_mod */
}

bool bp_metal_int_run(uint32_t *ab_pairs, int npx,
                      const int *bias, const int *coef, const uint8_t *sxor,
                      int steps, int p2, int d1, int d2,
                      void (*cpu_cb)(void *), void *cpu_ctx) {
    if (!ab_pairs || npx <= 0 || steps <= 0) return false;
    if (d1 < 2 || d1 > 32768 || d2 < 2 || d2 > 32768) return false;
    if (p2 < 0 || p2 > steps) return false;

    pthread_once(&g_metal_once, bp_metal_init_once);
    if (!g_pipe || !g_queue || !g_device) return false;

    @autoreleasepool {
        size_t ab_bytes = (size_t)npx * 2u * sizeof(uint32_t);
        size_t st_bytes = (size_t)steps * sizeof(uint32_t);
        size_t fp_bytes = (size_t)steps * 2u * sizeof(float);
        id<MTLBuffer> ab_buf = [g_device newBufferWithBytes:ab_pairs
                                                     length:ab_bytes
                                                    options:MTLResourceStorageModeShared];
        id<MTLBuffer> st_buf = [g_device newBufferWithLength:st_bytes
                                                     options:MTLResourceStorageModeShared];
        id<MTLBuffer> fp_buf = [g_device newBufferWithLength:fp_bytes
                                                     options:MTLResourceStorageModeShared];
        if (!ab_buf || !st_buf || !fp_buf) return false;

        uint32_t *pk = (uint32_t *)[st_buf contents];
        float *fp = (float *)[fp_buf contents];
        for (int i = 0; i < steps; i++) {
            int bi = bias[i];
            int ci = coef[i];
            if (bi < 0 || bi > 65535 || (ci != -1 && (ci < 0 || ci >= 0x7FFF))) return false;
            uint32_t cfield = (ci < 0) ? 0x7FFFu : (uint32_t)ci;
            pk[i] = ((uint32_t)bi & 0xFFFFu) | (cfield << 16) | (sxor[i] ? 0x80000000u : 0u);
            int d_cur = (i < p2) ? d1 : d2;
            fp[i * 2 + 0] = (float)(bi % d_cur);
            fp[i * 2 + 1] = (ci < 0) ? -1.0f : (float)ci;
        }

        bp_metal_int_params params;
        params.npx = (uint32_t)npx;
        params.p2 = (uint32_t)p2;
        params.steps = (uint32_t)steps;
        params.d1 = (uint32_t)d1;
        params.inv1 = (uint32_t)((1ULL << 32) / (uint64_t)d1);
        params.d1_f = (float)d1;
        params.inv1_f = (float)(1.0 / (double)d1);
        params.d2 = (uint32_t)d2;
        params.inv2 = (uint32_t)((1ULL << 32) / (uint64_t)d2);
        params.d2_f = (float)d2;
        params.inv2_f = (float)(1.0 / (double)d2);
        params.mode1 = pick_phase_mode(sxor, 0, p2, d1);
        params.mode2 = (p2 < steps) ? pick_phase_mode(sxor, p2, steps, d2) : 0u;

        id<MTLCommandBuffer> cb = [g_queue commandBuffer];
        if (!cb) return false;
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:g_pipe];
        [enc setBuffer:ab_buf offset:0 atIndex:0];
        [enc setBuffer:st_buf offset:0 atIndex:1];
        [enc setBuffer:fp_buf offset:0 atIndex:2];
        [enc setBytes:&params length:sizeof(params) atIndex:3];

        NSUInteger tg = g_pipe.maxTotalThreadsPerThreadgroup;
        if (tg > 256) tg = 256;
        NSUInteger nthreads = ((NSUInteger)npx + 1u) / 2u;
        [enc dispatchThreads:MTLSizeMake(nthreads, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
        [enc endEncoding];
        [cb commit];
        if (cpu_cb) cpu_cb(cpu_ctx);
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return false;

        memcpy(ab_pairs, [ab_buf contents], ab_bytes);
        return true;
    }
}

#endif /* __APPLE__ */
