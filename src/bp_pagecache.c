/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L /* clock_gettime(CLOCK_MONOTONIC) under -std=c11 */
#endif
/* Bounded, cost-gated, per-document exact page render cache.  See
 * bp_pagecache.h for the key, admission, storage, budget and concurrency
 * contract. */
/* Standalone test builds of this file (tests/pagecache.c) define
 * BP_PAGECACHE_STANDALONE: they exercise the cache in isolation and do not
 * link the renderer, so the public bp_render_page() wrapper is omitted. The
 * engine build leaves the macro undefined and links bp_render_page_uncached
 * from bp_render.c. */
#ifndef BP_PAGECACHE_STANDALONE
#include "bp_internal.h"
#endif
#include "bp_pagecache.h"
#include "bp_pool.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Full 32x32 tiles dominate a page, so their solid fill, raw copy and
 * palette expansion have straight-line SIMD paths.  Every path writes the
 * same bytes as the portable scalar loops used for partial edge tiles. */
#if defined(__AVX2__) || defined(__SSSE3__)
#include <tmmintrin.h>
#include <immintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

#define BP_PAGECACHE_MAX_ENTRIES 64u
#define BP_PAGECACHE_SEEN_SLOTS 16u

/* Compact lossless storage.  An image is cut into 32x32 RGBA tiles.  A tile
 * that is one repeated colour (margins, rules, solid panels) costs only the
 * descriptor, a tile with at most 256 distinct colours is stored as a palette
 * plus 4-bit or 8-bit indices, and anything else is stored raw.  Decoding
 * reproduces every RGBA byte exactly; nothing here is lossy or re-rendered. */
#define BP_PC_TILE 32
#define BP_PC_TILE_SHIFT 5
#define BP_PC_TILE_PIX (BP_PC_TILE * BP_PC_TILE)
#define BP_PC_TILE_NONE 0xFFFFFFFFu
#define BP_PC_KIND_RAW 0u
#define BP_PC_KIND_PAL16 1u
#define BP_PC_KIND_PAL256 2u
#define BP_PC_KIND_RAW_OPAQUE 3u /* raw tile stored as RGB24; alpha is 255 */
#define BP_PC_MAX_COLORS 256u
#define BP_PC_HASH_SLOTS 512u

/* Keeps the partial-width scalar palette scan out of line on AVX2 builds so it
 * keeps its own small frame and does not disturb the vector path's codegen. */
#if defined(_MSC_VER)
#define BP_PC_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define BP_PC_NOINLINE __attribute__((noinline))
#else
#define BP_PC_NOINLINE
#endif

/* Cost gate.  Images smaller than this get the original lazy admission
 * (fingerprint on first sight, retain on the second) because their store and
 * re-render costs are both too small to measure reliably.  Larger images are
 * timed: retaining one is only worth it when the measured render took longer
 * than the estimated compact-store cost, and a first-sight speculative store
 * needs a margin because it may be wasted on a page never seen again.
 *
 * The speculative margin is a cost estimate, not a fixed 1 ms penalty: a
 * compact store of a typical text page runs at 8-13 GB/s because solid tiles
 * are skipped and palette tiles are written densely, so a 3 MB page encodes
 * in 0.25-1.3 ms while its render can now finish under 1 ms.  The old
 * 1 ms + raw/5 bar sat above those renders, so fast pages skipped the store,
 * paid the full render again on the repeat only to store afterwards, and the
 * repeat/render ratio doubled.  The first-sight bar now uses the measured
 * encoder rate with a 25 us floor, which still stays far above a no-op
 * render (never stored) and below the repeats/test renders that must admit. */
#define BP_PC_COST_GATE_BYTES ((size_t)256u * 1024u)
#define BP_PC_SPEC_MIN_BYTES ((size_t)256u * 1024u)
#define BP_PC_STORE_BASE_NS 50000ull
#define BP_PC_SPEC_BASE_NS 25000ull
#define BP_PC_BYTES_PER_NS 5ull         /* repeat/lazy store estimate, ~5 GB/s */
#define BP_PC_SPEC_BYTES_PER_NS 10ull   /* first-sight estimate, ~10 GB/s encoder */

/* After this many evictions without a single hit the recent history is a
 * one-off scan, so stop paying speculative stores.  A hit (real reuse) or a
 * trim clears the streak.  Lazy stores after a proven repeat tolerate a
 * longer streak before they are suppressed too. */
#define BP_PC_SPEC_EVICT_STREAK 2u
#define BP_PC_LAZY_EVICT_STREAK 8u

/* A first occurrence only leaves one of these fingerprints in a small ring.
 * Fingerprints are an admission filter, never an identity check: a collision
 * can at worst admit a one-off image, while reuse always compares full keys. */
typedef struct bp_pagecache_key {
    int page_idx;
    int wpx;
    int hpx;
    uint32_t bg_rgba;
    int use_viewport;
    double vx0, vy0, vx1, vy1;
    const char *font_dir; /* borrowed for a lookup; owned by an entry */
} bp_pagecache_key;

typedef struct bp_pc_tile {
    uint32_t a;   /* uniform tile colour; unused for non-uniform tiles */
    uint32_t off; /* byte offset into the tile stream, or BP_PC_TILE_NONE */
} bp_pc_tile;

typedef struct bp_pagecache_entry {
    bp_pagecache_key key;
    char *font_dir_owned;
    uint8_t *storage;     /* tile descriptors followed by the compact tile stream */
    size_t bytes;         /* retained compact bytes (descriptors + stream) */
    size_t charge;        /* bytes + this entry + owned font-dir path */
    int tw, th;           /* tile grid */
    uint64_t lru;
    unsigned pins;        /* concurrent hits decoding; pinned entries are not freed */
    bool retired;         /* trimmed while pinned: free on last release, never reuse */
} bp_pagecache_entry;

struct bp_pagecache {
    pthread_mutex_t mu;
    bp_pagecache_entry **entries;
    size_t len;
    size_t cap;
    size_t bytes;
    size_t charged; /* entry charges plus pending store reservations */
    size_t pending; /* part of charged reserved by stores still being encoded */
    size_t budget;
    uint64_t tick;
    uint64_t seen[BP_PAGECACHE_SEEN_SLOTS];
    uint8_t seen_valid[BP_PAGECACHE_SEEN_SLOTS];
    unsigned seen_next;
    unsigned evict_streak; /* evictions since the last hit or trim */
    size_t hits;
    size_t misses;
    size_t stores;
    size_t evictions;
};

/* ==================== Key Normalisation ==================== */

static double pc_canon_double(double v) {
    /* The renderer treats either zero identically; keep one key for it. */
    return v == 0.0 ? 0.0 : v;
}

static void pc_key_make(bp_pagecache_key *k, int page_idx, int wpx, int hpx,
                        const bp_render_opts *opts) {
    /* Every field below is assigned; no need to clear the key first. */
    k->page_idx = page_idx;
    k->wpx = wpx;
    k->hpx = hpx;

    uint32_t bg = (opts && opts->bg_rgba != 0) ? opts->bg_rgba : 0xFFFFFFFFu;
    k->bg_rgba = bg;

    /* Match bp_compute_page_ctm(): the viewport is honoured only when enabled
     * with positive spans, and a full unit rectangle is the identity view. */
    int use_vp = 0;
    double vx0 = 0.0, vy0 = 0.0, vx1 = 1.0, vy1 = 1.0;
    if (opts && opts->use_viewport && opts->vx1 > opts->vx0 && opts->vy1 > opts->vy0) {
        double a = pc_canon_double(opts->vx0);
        double b = pc_canon_double(opts->vy0);
        double c = pc_canon_double(opts->vx1);
        double d = pc_canon_double(opts->vy1);
        if (!(a == 0.0 && b == 0.0 && c == 1.0 && d == 1.0)) {
            use_vp = 1;
            vx0 = a;
            vy0 = b;
            vx1 = c;
            vy1 = d;
        }
    }
    k->use_viewport = use_vp;
    k->vx0 = vx0;
    k->vy0 = vy0;
    k->vx1 = vx1;
    k->vy1 = vy1;

    k->font_dir = (opts && opts->font_dir && opts->font_dir[0]) ? opts->font_dir : NULL;
}

static bool pc_key_equal(const bp_pagecache_key *a, const bp_pagecache_key *b) {
    if (a->page_idx != b->page_idx || a->wpx != b->wpx || a->hpx != b->hpx ||
        a->bg_rgba != b->bg_rgba || a->use_viewport != b->use_viewport) {
        return false;
    }
    if (a->use_viewport &&
        !(a->vx0 == b->vx0 && a->vy0 == b->vy0 && a->vx1 == b->vx1 && a->vy1 == b->vy1)) {
        return false;
    }
    if (!a->font_dir || !b->font_dir) return a->font_dir == b->font_dir;
    return strcmp(a->font_dir, b->font_dir) == 0;
}

/* Admission-filter fingerprint.  It covers every key component, including the
 * font_dir bytes; a hash match is never enough to serve a cached image.  Each
 * 64-bit word is folded in one multiply rather than an eight-byte FNV loop,
 * and font_dir is folded in 8-byte chunks, which keeps the cold first-sight
 * path short without weakening coverage. */
static uint64_t pc_fnv_bytes(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    h ^= (uint64_t)n;
    h *= 1099511628211ULL;
    while (n >= 8u) {
        uint64_t v;
        memcpy(&v, p, sizeof(v));
        h ^= v;
        h *= 1099511628211ULL;
        p += 8;
        n -= 8;
    }
    if (n != 0u) {
        uint64_t tail = 0;
        for (size_t i = 0; i < n; i++) tail |= (uint64_t)p[i] << (8u * i);
        h ^= tail;
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t pc_fnv_u64(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
    return h;
}

static uint64_t pc_key_fingerprint(const bp_pagecache_key *k) {
    uint64_t h = 14695981039346656037ULL;
    uint64_t bits;
    h = pc_fnv_u64(h, (uint64_t)(int64_t)k->page_idx);
    h = pc_fnv_u64(h, (uint64_t)(int64_t)k->wpx);
    h = pc_fnv_u64(h, (uint64_t)(int64_t)k->hpx);
    h = pc_fnv_u64(h, (uint64_t)k->bg_rgba);
    h = pc_fnv_u64(h, (uint64_t)k->use_viewport);
    memcpy(&bits, &k->vx0, sizeof(bits));
    h = pc_fnv_u64(h, bits);
    memcpy(&bits, &k->vy0, sizeof(bits));
    h = pc_fnv_u64(h, bits);
    memcpy(&bits, &k->vx1, sizeof(bits));
    h = pc_fnv_u64(h, bits);
    memcpy(&bits, &k->vy1, sizeof(bits));
    h = pc_fnv_u64(h, bits);
    if (k->font_dir) {
        h = pc_fnv_u64(h, 1u);
        h = pc_fnv_bytes(h, k->font_dir, strlen(k->font_dir));
    } else {
        h = pc_fnv_u64(h, 0u);
    }
    return h;
}

/* ==================== Compact Tile Codec ==================== */

static inline uint32_t pc_ld32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline void pc_st32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static size_t pc_tile_grid(int wpx, int hpx, int *tw_out, int *th_out) {
    /* wpx/hpx are positive and bounded by the per-entry cap, so ceil division
     * without an additive overflow is safe. */
    int tw = (wpx - 1) / BP_PC_TILE + 1;
    int th = (hpx - 1) / BP_PC_TILE + 1;
    *tw_out = tw;
    *th_out = th;
    return (size_t)tw * (size_t)th;
}

/* Is one tile row all c0?  Comparing 64-bit pixel pairs halves the work of
 * the solid-tile fast path, which is the common case for margins and panels. */
static bool pc_row_uniform(const uint8_t *row, int cw, uint32_t c0, uint64_t c0pair) {
#if defined(__aarch64__)
    (void)c0pair;
    int x = 0;
    if (cw >= 4) {
        uint32x4_t vc0 = vdupq_n_u32(c0);
        uint32x4_t eq = vdupq_n_u32(0xFFFFFFFFu);
        for (; x + 16 <= cw; x += 16) {
            uint32x4_t a = vceqq_u32(vld1q_u32((const uint32_t *)(const void *)(row + (size_t)x * 4u)), vc0);
            uint32x4_t b = vceqq_u32(vld1q_u32((const uint32_t *)(const void *)(row + (size_t)(x + 4) * 4u)), vc0);
            uint32x4_t c = vceqq_u32(vld1q_u32((const uint32_t *)(const void *)(row + (size_t)(x + 8) * 4u)), vc0);
            uint32x4_t d = vceqq_u32(vld1q_u32((const uint32_t *)(const void *)(row + (size_t)(x + 12) * 4u)), vc0);
            eq = vandq_u32(eq, vandq_u32(vandq_u32(a, b), vandq_u32(c, d)));
        }
        for (; x + 4 <= cw; x += 4) {
            uint32x4_t a = vceqq_u32(vld1q_u32((const uint32_t *)(const void *)(row + (size_t)x * 4u)), vc0);
            eq = vandq_u32(eq, a);
        }
        if (vminvq_u32(eq) == 0u) return false;
    }
    for (; x < cw; x++) {
        if (pc_ld32(row + (size_t)x * 4u) != c0) return false;
    }
    return true;
#else
    int x = 0;
    for (; x + 1 < cw; x += 2) {
        uint64_t v;
        memcpy(&v, row + (size_t)x * 4u, sizeof(v));
        if (v != c0pair) return false;
    }
    if (x < cw) {
        uint32_t v;
        memcpy(&v, row + (size_t)x * 4u, sizeof(v));
        if (v != c0) return false;
    }
    return true;
#endif
}

/* Cheap proof that a tile has more than 256 distinct colours, and therefore
 * cannot use a palette.  A bitmap can only undercount colours when hash
 * positions collide, so more than 256 set bits proves the tile is true
 * colour.  It costs one load/store per pixel and no key comparisons, which
 * is much cheaper than probing an open-addressing table that is half full
 * (photo and noise tiles used to spend most of their encode time there).
 * When the bitmap is still sparse at a checkpoint the tile is likely
 * low-colour: return false and let the exact palette pass decide.  Both
 * outcomes are exact; the checkpoints only steer the cost. */
#define BP_PC_PROBE_WORDS 128u /* 8192 bits, 1 KiB on the stack */

static bool pc_tile_high_color(const uint8_t *p0, size_t row_bytes, int cw, int ch) {
    uint64_t bits[BP_PC_PROBE_WORDS];
    memset(bits, 0, sizeof(bits));
    unsigned nbits = 0;
    int k = 0;
    for (int y = 0; y < ch; y++) {
        const uint8_t *row = p0 + (size_t)y * row_bytes;
        for (int x = 0; x < cw; x++, k++) {
            uint32_t c = pc_ld32(row + (size_t)x * 4u);
            uint32_t h = c * 2654435761u;
            uint32_t w = (h >> 25) & (BP_PC_PROBE_WORDS - 1u);
            uint64_t bit = 1ull << ((h >> 18) & 63u);
            uint64_t old = bits[w];
            bits[w] = old | bit;
            nbits += (old & bit) ? 0u : 1u;
            if (nbits > BP_PC_MAX_COLORS) return true;
            int seen = k + 1;
            if (seen == 192 && nbits <= 40u) return false;
            if (seen == 256 && nbits <= 66u) return false;
            if (seen == 384 && nbits <= 96u) return false;
        }
    }
    return false;
}

#if defined(__AVX2__) || defined(__aarch64__)
/* Plain scalar palette scan for partial-width tiles (cw < BP_PC_TILE).  Those
 * rows hold fewer vector groups and often end in a scalar tail, and on
 * rendered pages the seed and vector compares cost them 8-29% more than this
 * loop, so they skip the vector path entirely.  Output order and index bytes
 * are identical to the vector path, and generic builds run the same loop. */
static BP_PC_NOINLINE bool pc_tile_palette_scalar(const uint8_t *p0, size_t row_bytes, int cw, int ch,
                                                  uint32_t *colors, uint8_t *idx, unsigned *ncol_out) {
    uint32_t keys[BP_PC_HASH_SLOTS];
    uint16_t vals[BP_PC_HASH_SLOTS];
    memset(vals, 0xFF, sizeof(vals));
    unsigned ncol = 0;
    for (int y = 0; y < ch; y++) {
        const uint8_t *row = p0 + (size_t)y * row_bytes;
        uint8_t *irow = idx + (size_t)y * (size_t)cw;
        for (int x = 0; x < cw; x++) {
            uint32_t c = pc_ld32(row + (size_t)x * 4u);
            uint32_t slot = (c * 2654435761u) >> 23;
            int found = -1;
            while (vals[slot] != 0xFFFFu) {
                if (keys[slot] == c) {
                    found = (int)vals[slot];
                    break;
                }
                slot = (slot + 1u) & (BP_PC_HASH_SLOTS - 1u);
            }
            if (found < 0) {
                if (ncol >= BP_PC_MAX_COLORS) return false;
                found = (int)ncol;
                keys[slot] = c;
                vals[slot] = (uint16_t)ncol;
                colors[ncol++] = c;
            }
            irow[x] = (uint8_t)found;
        }
    }
    *ncol_out = ncol;
    return true;
}
#endif

/* Exact palette scan: true when the tile has at most 256 distinct colours,
 * filling colours[0..ncol) and one byte index per pixel in idx (tile-local
 * row-major order with stride cw).  The vector run test only serves full
 * BP_PC_TILE-wide tiles; every partial-width tile takes the scalar scan. */
static bool pc_tile_palette(const uint8_t *p0, size_t row_bytes, int cw, int ch,
                            uint32_t *colors, uint8_t *idx, unsigned *ncol_out) {
#if defined(__AVX2__) || defined(__aarch64__)
    if (cw < BP_PC_TILE)
        return pc_tile_palette_scalar(p0, row_bytes, cw, ch, colors, idx, ncol_out);
#endif
    uint32_t keys[BP_PC_HASH_SLOTS];
    uint16_t vals[BP_PC_HASH_SLOTS];
    memset(vals, 0xFF, sizeof(vals));
    unsigned ncol = 0;
#if defined(__AVX2__) || defined(__aarch64__)
    /* Seed the first colour so the vector run test can use it before the
     * scalar scan reaches it.  Palette order is unchanged. */
    const uint32_t first_c = pc_ld32(p0);
    uint32_t first_slot = (first_c * 2654435761u) >> 23;
    keys[first_slot] = first_c;
    vals[first_slot] = 0;
    colors[0] = first_c;
    ncol = 1;
#endif
    for (int y = 0; y < ch; y++) {
        const uint8_t *row = p0 + (size_t)y * row_bytes;
        uint8_t *irow = idx + (size_t)y * (size_t)cw;
        int x = 0;
#if defined(__AVX2__)
        const __m256i vfirst = _mm256_set1_epi32((int)first_c);
        uint32_t prev_c = first_c;
        uint16_t prev_idx = 0;
        for (; x + 8 <= cw; x += 8) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(row + (size_t)x * 4u));
            int mf = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v, vfirst)));
            if (mf == 0xFF) {
                uint64_t z = 0;
                memcpy(irow + x, &z, 8u);
                prev_c = first_c;
                prev_idx = 0;
                continue;
            }
            __m256i vprev = _mm256_set1_epi32((int)prev_c);
            if (_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v, vprev))) == 0xFF) {
                uint64_t rep = 0x0101010101010101ULL * (uint64_t)prev_idx;
                memcpy(irow + x, &rep, 8u);
                continue;
            }
            /* Mixed eight-pixel group: exact scalar hash for each pixel. */
            for (int k = 0; k < 8; k++) {
                uint32_t c = pc_ld32(row + (size_t)(x + k) * 4u);
                uint32_t slot = (c * 2654435761u) >> 23;
                int found = -1;
                while (vals[slot] != 0xFFFFu) {
                    if (keys[slot] == c) {
                        found = (int)vals[slot];
                        break;
                    }
                    slot = (slot + 1u) & (BP_PC_HASH_SLOTS - 1u);
                }
                if (found < 0) {
                    if (ncol >= BP_PC_MAX_COLORS) return false;
                    found = (int)ncol;
                    keys[slot] = c;
                    vals[slot] = (uint16_t)ncol;
                    colors[ncol++] = c;
                }
                irow[x + k] = (uint8_t)found;
            }
            prev_c = pc_ld32(row + (size_t)(x + 7) * 4u);
            prev_idx = irow[x + 7];
        }
#elif defined(__aarch64__)
        const uint32x4_t vfirst = vdupq_n_u32(first_c);
        uint32_t prev_c = first_c;
        uint16_t prev_idx = 0;
        for (; x + 4 <= cw; x += 4) {
            uint32x4_t v = vld1q_u32((const uint32_t *)(const void *)(row + (size_t)x * 4u));
            if (vminvq_u32(vceqq_u32(v, vfirst)) != 0u) {
                uint32_t z = 0;
                memcpy(irow + x, &z, 4u);
                prev_c = first_c;
                prev_idx = 0;
                continue;
            }
            if (vminvq_u32(vceqq_u32(v, vdupq_n_u32(prev_c))) != 0u) {
                uint32_t rep = 0x01010101u * (uint32_t)prev_idx;
                memcpy(irow + x, &rep, 4u);
                continue;
            }
            for (int k = 0; k < 4; k++) {
                uint32_t c = pc_ld32(row + (size_t)(x + k) * 4u);
                uint32_t slot = (c * 2654435761u) >> 23;
                int found = -1;
                while (vals[slot] != 0xFFFFu) {
                    if (keys[slot] == c) {
                        found = (int)vals[slot];
                        break;
                    }
                    slot = (slot + 1u) & (BP_PC_HASH_SLOTS - 1u);
                }
                if (found < 0) {
                    if (ncol >= BP_PC_MAX_COLORS) return false;
                    found = (int)ncol;
                    keys[slot] = c;
                    vals[slot] = (uint16_t)ncol;
                    colors[ncol++] = c;
                }
                irow[x + k] = (uint8_t)found;
            }
            prev_c = pc_ld32(row + (size_t)(x + 3) * 4u);
            prev_idx = irow[x + 3];
        }
#endif
        for (; x < cw; x++) {
            uint32_t c = pc_ld32(row + (size_t)x * 4u);
            uint32_t slot = (c * 2654435761u) >> 23;
            int found = -1;
            while (vals[slot] != 0xFFFFu) {
                if (keys[slot] == c) {
                    found = (int)vals[slot];
                    break;
                }
                slot = (slot + 1u) & (BP_PC_HASH_SLOTS - 1u);
            }
            if (found < 0) {
                if (ncol >= BP_PC_MAX_COLORS) return false;
                found = (int)ncol;
                keys[slot] = c;
                vals[slot] = (uint16_t)ncol;
                colors[ncol++] = c;
            }
            irow[x] = (uint8_t)found;
        }
    }
    *ncol_out = ncol;
    return true;
}

/* One-pass encoder with a sampled size estimate.  Up to 16 tiles spread over
 * the page are classified first; their compact/raw byte ratio sizes the
 * output buffer (plus 25% and 4 KiB slack), so the common page is written
 * directly into an allocation close to its final compact size.  If the
 * estimate was low the buffer grows 1.5x; after a run of raw tiles a badly
 * underestimated page jumps straight to the raw upper bound, so a large
 * incompressible region never walks through repeated old+new realloc copies.
 * Final storage is trimmed to the exact stream length, as before. */
#define BP_PC_SAMPLE_TILES 16u

/* Payload bytes for a sample tile; also classifies it for the route hint. */
static size_t pc_sample_payload(const uint8_t *p0, size_t row_bytes, int cw, int ch,
                                unsigned *high_cnt, unsigned *pal_cnt) {
    int np = cw * ch;
    uint32_t c0 = pc_ld32(p0);
    uint64_t c0pair = ((uint64_t)c0 << 32) | (uint64_t)c0;
    bool uniform = true;
    for (int y = 0; y < ch; y++) {
        if (!pc_row_uniform(p0 + (size_t)y * row_bytes, cw, c0, c0pair)) {
            uniform = false;
            break;
        }
    }
    if (uniform) return 0u;
    uint32_t colors[BP_PC_MAX_COLORS];
    uint8_t idx[BP_PC_TILE_PIX];
    unsigned ncol = 0;
    if (!pc_tile_palette(p0, row_bytes, cw, ch, colors, idx, &ncol)) {
        (*high_cnt)++;
        return 1u + (size_t)np * 4u;
    }
    size_t pal_payload = 3u + (size_t)ncol * 4u +
                         ((ncol <= 16u) ? (size_t)((np + 1) / 2) : (size_t)np);
    if (pal_payload < (size_t)np * 4u) {
        (*pal_cnt)++;
        return pal_payload;
    }
    return 1u + (size_t)np * 4u;
}

/* True when every pixel in the tile has alpha 255, so a raw tile can be
 * retained as RGB24 and decoded with alpha restored to 255. */
static bool pc_tile_opaque(const uint8_t *p0, size_t row_bytes, int cw, int ch) {
#if defined(__aarch64__) && defined(__BYTE_ORDER__) && \
    defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint32x4_t amask = vdupq_n_u32(0xFF000000u);
    uint32x4_t acc = amask;
    for (int y = 0; y < ch; y++) {
        const uint8_t *row = p0 + (size_t)y * row_bytes;
        int x = 0;
        for (; x + 4 <= cw; x += 4) {
            acc = vandq_u32(acc, vld1q_u32((const uint32_t *)(const void *)(row + (size_t)x * 4u)));
        }
        for (; x < cw; x++) {
            if (row[(size_t)x * 4u + 3u] != 255u) return false;
        }
    }
    return vminvq_u32(acc) == 0xFF000000u;
#else
    for (int y = 0; y < ch; y++) {
        const uint8_t *row = p0 + (size_t)y * row_bytes;
        for (int x = 0; x < cw; x++) {
            if (row[(size_t)x * 4u + 3u] != 255u) return false;
        }
    }
    return true;
#endif
}

static inline void pc_pack_raw_opaque_row(uint8_t *dst, const uint8_t *src, int cw) {
    int x = 0;
#if defined(__aarch64__)
    for (; x + 16 <= cw; x += 16) {
        uint8x16x4_t rgba = vld4q_u8(src + (size_t)x * 4u);
        uint8x16x3_t rgb = {{ rgba.val[0], rgba.val[1], rgba.val[2] }};
        vst3q_u8(dst + (size_t)x * 3u, rgb);
    }
#endif
    for (; x < cw; x++) {
        dst[(size_t)x * 3u] = src[(size_t)x * 4u];
        dst[(size_t)x * 3u + 1u] = src[(size_t)x * 4u + 1u];
        dst[(size_t)x * 3u + 2u] = src[(size_t)x * 4u + 2u];
    }
}

/* Encode src (wpx * hpx RGBA8888) into one compact allocation holding the
 * tile descriptor array followed by the tile stream.  Returns NULL on
 * allocation failure.  On success *storage_bytes is the retained stream size
 * and is never larger than ntiles * sizeof(tile) + raw bytes + ntiles (the raw
 * per-tile kind byte accounts for the last term). */
typedef struct pc_enc_band {
    const uint8_t *src;
    int wpx, hpx, tw, ty0, ty1;
    size_t row_bytes;
    bool init_probe;
    bp_pc_tile *tiles;  /* full tile descriptor array */
    uint8_t *buf;       /* band stream buffer (owned by band) */
    size_t sp;
    size_t cap;
    bool failed;
} pc_enc_band;

static void *pc_enc_band_worker(void *arg) {
    pc_enc_band *b = (pc_enc_band *)arg;
    const uint8_t *src = b->src;
    int wpx = b->wpx, hpx = b->hpx, tw = b->tw;
    size_t row_bytes = b->row_bytes;
    int nrows = b->ty1 - b->ty0;
    size_t band_tiles = (size_t)nrows * (size_t)tw;
    size_t cap = band_tiles * 256u + 4096u;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) { b->failed = true; return NULL; }
    size_t sp = 0;

    uint32_t colors[BP_PC_MAX_COLORS];
    uint8_t idx[BP_PC_TILE_PIX];
    bool probe_mode = b->init_probe;
    unsigned pal_streak = 0;

    for (int ty = b->ty0; ty < b->ty1; ty++) {
        for (int tx = 0; tx < tw; tx++) {
            int x0 = tx * BP_PC_TILE, y0 = ty * BP_PC_TILE;
            int cw = wpx - x0 < BP_PC_TILE ? wpx - x0 : BP_PC_TILE;
            int ch = hpx - y0 < BP_PC_TILE ? hpx - y0 : BP_PC_TILE;
            int np = cw * ch;
            size_t ti = (size_t)ty * (size_t)tw + (size_t)tx;
            const uint8_t *p0 = src + ((size_t)y0 * (size_t)wpx + (size_t)x0) * 4u;

            uint32_t c0 = pc_ld32(p0);
            uint64_t c0pair = ((uint64_t)c0 << 32) | (uint64_t)c0;
            bool uniform = true;
            for (int y = 0; y < ch; y++) {
                if (!pc_row_uniform(p0 + (size_t)y * row_bytes, cw, c0, c0pair)) {
                    uniform = false;
                    break;
                }
            }
            if (uniform) {
                b->tiles[ti].a = c0;
                b->tiles[ti].off = BP_PC_TILE_NONE;
                continue;
            }

            bool used_probe = probe_mode;
            bool high = used_probe && pc_tile_high_color(p0, row_bytes, cw, ch);
            unsigned ncol = 0;
            if (!high) high = !pc_tile_palette(p0, row_bytes, cw, ch, colors, idx, &ncol);
            if (high) {
                probe_mode = true;
                pal_streak = 0;
            } else if (used_probe) {
                if (++pal_streak >= 2u) { probe_mode = false; pal_streak = 0; }
            } else {
                pal_streak = 0;
            }

            bool raw_opaque = false;
            if (high || np <= 513) raw_opaque = pc_tile_opaque(p0, row_bytes, cw, ch);
            size_t raw_payload = 1u + (size_t)np * (raw_opaque ? 3u : 4u);
            bool use_pal = false;
            size_t payload = raw_payload;
            if (!high) {
                size_t pal_payload = 3u + (size_t)ncol * 4u +
                                     ((ncol <= 16u) ? (size_t)((np + 1) / 2) : (size_t)np);
                if (pal_payload < raw_payload) {
                    use_pal = true;
                    payload = pal_payload;
                }
            }
            if (sp + payload > cap) {
                size_t ncap = cap;
                while (ncap < sp + payload) ncap = ncap + (ncap >> 1) + 4096u;
                uint8_t *grown = (uint8_t *)realloc(buf, ncap);
                if (!grown) { free(buf); b->failed = true; return NULL; }
                buf = grown;
                cap = ncap;
            }
            b->tiles[ti].off = (uint32_t)sp;
            if (!use_pal) {
                if (raw_opaque) {
                    buf[sp++] = (uint8_t)BP_PC_KIND_RAW_OPAQUE;
                    for (int y = 0; y < ch; y++) {
                        pc_pack_raw_opaque_row(buf + sp, p0 + (size_t)y * row_bytes, cw);
                        sp += (size_t)cw * 3u;
                    }
                } else {
                    buf[sp++] = (uint8_t)BP_PC_KIND_RAW;
                    for (int y = 0; y < ch; y++) {
                        memcpy(buf + sp, p0 + (size_t)y * row_bytes, (size_t)cw * 4u);
                        sp += (size_t)cw * 4u;
                    }
                }
            } else {
                buf[sp++] = (ncol <= 16u) ? (uint8_t)BP_PC_KIND_PAL16
                                          : (uint8_t)BP_PC_KIND_PAL256;
                uint16_t nc = (uint16_t)ncol;
                memcpy(buf + sp, &nc, 2);
                sp += 2;
                memcpy(buf + sp, colors, (size_t)ncol * 4u);
                sp += (size_t)ncol * 4u;
                if (ncol <= 16u) {
                    for (int k = 0; k < np; k += 2) {
                        uint8_t pb = (uint8_t)(idx[k] & 15u);
                        if (k + 1 < np) pb |= (uint8_t)((idx[k + 1] & 15u) << 4);
                        buf[sp++] = pb;
                    }
                } else {
                    for (int k = 0; k < np; k++) buf[sp++] = idx[k];
                }
            }
        }
    }
    b->buf = buf;
    b->sp = sp;
    b->cap = cap;
    return NULL;
}

static uint8_t *pc_tiles_encode(const uint8_t *src, int wpx, int hpx,
                                int *tw_out, int *th_out, size_t *storage_bytes) {
    int tw = 0, th = 0;
    size_t ntiles = pc_tile_grid(wpx, hpx, &tw, &th);
    size_t raw_bytes = (size_t)wpx * (size_t)hpx * 4u;
    size_t dstart = ntiles * sizeof(bp_pc_tile);
    size_t upper = dstart + raw_bytes + ntiles;
    if (upper < dstart || upper < raw_bytes) return NULL; /* overflow guard */
    size_t row_bytes = (size_t)wpx * 4u;

    /* Sample spread tiles to size the buffer and to learn whether this page
     * is likely true-colour. */
    unsigned nsample = ntiles < BP_PC_SAMPLE_TILES ? (unsigned)ntiles : BP_PC_SAMPLE_TILES;
    size_t sample_sum = 0;
    unsigned sample_high = 0, sample_pal = 0;
    for (unsigned k = 0; k < nsample; k++) {
        size_t ti = (size_t)(((uint64_t)k * (uint64_t)ntiles) / nsample);
        int ty = (int)(ti / (size_t)tw), tx = (int)(ti % (size_t)tw);
        int x0 = tx * BP_PC_TILE, y0 = ty * BP_PC_TILE;
        int cw = wpx - x0 < BP_PC_TILE ? wpx - x0 : BP_PC_TILE;
        int ch = hpx - y0 < BP_PC_TILE ? hpx - y0 : BP_PC_TILE;
        const uint8_t *p0 = src + ((size_t)y0 * (size_t)wpx + (size_t)x0) * 4u;
        sample_sum += pc_sample_payload(p0, row_bytes, cw, ch, &sample_high, &sample_pal);
    }

    if (ntiles >= 128u && th >= 8) {
        int nb = th >= 16 ? 8 : 2;
        bp_pc_tile *tmp_tiles = (bp_pc_tile *)malloc(dstart);
        if (tmp_tiles) {
            pc_enc_band bands[8];
            bool init_probe = sample_high > sample_pal;
            for (int i = 0; i < nb; i++) {
                bands[i].src = src;
                bands[i].wpx = wpx;
                bands[i].hpx = hpx;
                bands[i].tw = tw;
                bands[i].ty0 = (th * i) / nb;
                bands[i].ty1 = (th * (i + 1)) / nb;
                bands[i].row_bytes = row_bytes;
                bands[i].init_probe = init_probe;
                bands[i].tiles = tmp_tiles;
                bands[i].buf = NULL;
                bands[i].sp = 0;
                bands[i].cap = 0;
                bands[i].failed = false;
            }
            bp_pool_run_range(nb, pc_enc_band_worker, bands, sizeof(pc_enc_band));
            bool ok = true;
            size_t total_stream = 0;
            for (int i = 0; i < nb; i++) {
                if (bands[i].failed || bands[i].sp > upper - dstart - total_stream) { ok = false; break; }
                total_stream += bands[i].sp;
            }
            uint8_t *out = ok ? (uint8_t *)malloc(dstart + total_stream) : NULL;
            if (out) {
                size_t base_off = 0;
                for (int i = 0; i < nb; i++) {
                    for (int ty = bands[i].ty0; ty < bands[i].ty1; ty++) {
                        for (int tx = 0; tx < tw; tx++) {
                            size_t ti = (size_t)ty * (size_t)tw + (size_t)tx;
                            if (tmp_tiles[ti].off != BP_PC_TILE_NONE)
                                tmp_tiles[ti].off += (uint32_t)base_off;
                        }
                    }
                    if (bands[i].sp > 0) memcpy(out + dstart + base_off, bands[i].buf, bands[i].sp);
                    base_off += bands[i].sp;
                    free(bands[i].buf);
                }
                memcpy(out, tmp_tiles, dstart);
                free(tmp_tiles);
                *tw_out = tw;
                *th_out = th;
                *storage_bytes = dstart + total_stream;
                return out;
            }
            for (int i = 0; i < nb; i++) free(bands[i].buf);
            free(tmp_tiles);
        }
    }
    size_t est_stream = nsample ? (sample_sum / nsample) * ntiles +
                                  ((sample_sum % nsample) * ntiles) / nsample : 0u;
    if (est_stream > upper - dstart) est_stream = upper - dstart;
    size_t cap = dstart + est_stream + est_stream / 4u + 4096u;
    if (cap < dstart || cap > upper) cap = upper;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return NULL;
    size_t sp = dstart;

    uint32_t colors[BP_PC_MAX_COLORS];
    uint8_t idx[BP_PC_TILE_PIX];
    /* True-colour pages skip the hash-heavy palette scan for raw runs. */
    bool probe_mode = sample_high > sample_pal;
    unsigned pal_streak = 0;
    unsigned raw_run = 0;

    for (int ty = 0; ty < th; ty++) {
        for (int tx = 0; tx < tw; tx++) {
            int x0 = tx * BP_PC_TILE, y0 = ty * BP_PC_TILE;
            int cw = wpx - x0 < BP_PC_TILE ? wpx - x0 : BP_PC_TILE;
            int ch = hpx - y0 < BP_PC_TILE ? hpx - y0 : BP_PC_TILE;
            int np = cw * ch;
            size_t ti = (size_t)ty * (size_t)tw + (size_t)tx;
            const uint8_t *p0 = src + ((size_t)y0 * (size_t)wpx + (size_t)x0) * 4u;

            uint32_t c0 = pc_ld32(p0);
            uint64_t c0pair = ((uint64_t)c0 << 32) | (uint64_t)c0;
            bool uniform = true;
            for (int y = 0; y < ch; y++) {
                if (!pc_row_uniform(p0 + (size_t)y * row_bytes, cw, c0, c0pair)) {
                    uniform = false;
                    break;
                }
            }
            if (uniform) {
                bp_pc_tile *t = &((bp_pc_tile *)buf)[ti];
                t->a = c0;
                t->off = BP_PC_TILE_NONE;
                continue;
            }

            bool used_probe = probe_mode;
            bool high = used_probe && pc_tile_high_color(p0, row_bytes, cw, ch);
            unsigned ncol = 0;
            if (!high) high = !pc_tile_palette(p0, row_bytes, cw, ch, colors, idx, &ncol);
            if (high) {
                probe_mode = true;
                pal_streak = 0;
            } else if (used_probe) {
                if (++pal_streak >= 2u) {
                    probe_mode = false;
                    pal_streak = 0;
                }
            } else {
                pal_streak = 0;
            }

            bool raw_opaque = false;
            /* A palette tile only needs the alpha scan when a raw RGB24 tile
             * could still be smaller: pal_payload <= 3 + 4*BP_PC_MAX_COLORS
             * + np is strictly below 1 + 3*np once np > 513.  True-colour
             * tiles always need it to pick RGB24 vs RGBA raw. */
            if (high || np <= 513) raw_opaque = pc_tile_opaque(p0, row_bytes, cw, ch);
            size_t raw_payload = 1u + (size_t)np * (raw_opaque ? 3u : 4u);
            bool use_pal = false;
            size_t payload = raw_payload;
            if (!high) {
                size_t pal_payload = 3u + (size_t)ncol * 4u +
                                     ((ncol <= 16u) ? (size_t)((np + 1) / 2) : (size_t)np);
                if (pal_payload < raw_payload) {
                    use_pal = true;
                    payload = pal_payload;
                }
            }
            if (use_pal) raw_run = 0; else raw_run++;

            if (payload > upper - sp) {
                free(buf);
                return NULL;
            }
            if (sp + payload > cap) {
                size_t ncap;
                if (!use_pal && raw_run >= 4u && cap < upper / 2u) {
                    /* A hidden true-colour run: one jump to the raw bound
                     * avoids a chain of large old+new realloc copies. */
                    ncap = upper;
                } else {
                    ncap = cap;
                    while (ncap < sp + payload) {
                        size_t step = ncap / 2u;
                        if (step < 4096u) step = 4096u;
                        if (step >= upper - ncap) {
                            ncap = upper;
                            break;
                        }
                        ncap += step;
                    }
                    if (ncap < sp + payload) ncap = sp + payload;
                }
                uint8_t *grown = (uint8_t *)realloc(buf, ncap);
                if (!grown) {
                    free(buf);
                    return NULL;
                }
                buf = grown;
                cap = ncap;
            }
            bp_pc_tile *t = &((bp_pc_tile *)buf)[ti];
            t->off = (uint32_t)(sp - dstart);
            if (!use_pal) {
                if (raw_opaque) {
                    buf[sp++] = (uint8_t)BP_PC_KIND_RAW_OPAQUE;
                    for (int y = 0; y < ch; y++) {
                        pc_pack_raw_opaque_row(buf + sp, p0 + (size_t)y * row_bytes, cw);
                        sp += (size_t)cw * 3u;
                    }
                } else {
                    buf[sp++] = (uint8_t)BP_PC_KIND_RAW;
                    for (int y = 0; y < ch; y++) {
                        memcpy(buf + sp, p0 + (size_t)y * row_bytes, (size_t)cw * 4u);
                        sp += (size_t)cw * 4u;
                    }
                }
            } else {
                buf[sp++] = (ncol <= 16u) ? (uint8_t)BP_PC_KIND_PAL16
                                          : (uint8_t)BP_PC_KIND_PAL256;
                uint16_t nc = (uint16_t)ncol;
                memcpy(buf + sp, &nc, 2);
                sp += 2;
                memcpy(buf + sp, colors, (size_t)ncol * 4u);
                sp += (size_t)ncol * 4u;
                if (ncol <= 16u) {
                    for (int k = 0; k < np; k += 2) {
                        uint8_t b = (uint8_t)(idx[k] & 15u);
                        if (k + 1 < np) b |= (uint8_t)((idx[k + 1] & 15u) << 4);
                        buf[sp++] = b;
                    }
                } else {
                    for (int k = 0; k < np; k++) buf[sp++] = idx[k];
                }
            }
        }
    }

    /* Trim the slack to the exact retained size.  If the shrink fails the
     * larger block stays valid and storage_bytes still reports the stream. */
    if (sp < cap) {
        uint8_t *shrunk = (uint8_t *)realloc(buf, sp);
        if (shrunk) buf = shrunk;
    }
    *tw_out = tw;
    *th_out = th;
    *storage_bytes = sp;
    return buf;
}

static inline void pc_fill_row(uint8_t *row, int cw, uint32_t c) {
    uint64_t pair = ((uint64_t)c << 32) | (uint64_t)c;
    int x = 0;
    for (; x + 1 < cw; x += 2) memcpy(row + (size_t)x * 4u, &pair, 8);
    if (x < cw) memcpy(row + (size_t)x * 4u, &c, 4);
}

/* Solid 32x32 tile: broadcast the colour once, then store every row. */
static inline void pc_fill_full_tile(uint8_t *o0, size_t stride, uint32_t c) {
#if defined(__AVX2__)
    const __m256i v = _mm256_set1_epi32((int)c);
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        _mm256_storeu_si256((__m256i *)(void *)row, v);
        _mm256_storeu_si256((__m256i *)(void *)(row + 32), v);
        _mm256_storeu_si256((__m256i *)(void *)(row + 64), v);
        _mm256_storeu_si256((__m256i *)(void *)(row + 96), v);
    }
#elif defined(__SSE2__)
    const __m128i v = _mm_set1_epi32((int)c);
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        _mm_storeu_si128((__m128i *)(void *)row, v);
        _mm_storeu_si128((__m128i *)(void *)(row + 16), v);
        _mm_storeu_si128((__m128i *)(void *)(row + 32), v);
        _mm_storeu_si128((__m128i *)(void *)(row + 48), v);
        _mm_storeu_si128((__m128i *)(void *)(row + 64), v);
        _mm_storeu_si128((__m128i *)(void *)(row + 80), v);
        _mm_storeu_si128((__m128i *)(void *)(row + 96), v);
        _mm_storeu_si128((__m128i *)(void *)(row + 112), v);
    }
#elif defined(__aarch64__)
    const uint32x4_t v = vdupq_n_u32(c);
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        vst1q_u32((uint32_t *)(void *)(row + 0), v);
        vst1q_u32((uint32_t *)(void *)(row + 16), v);
        vst1q_u32((uint32_t *)(void *)(row + 32), v);
        vst1q_u32((uint32_t *)(void *)(row + 48), v);
        vst1q_u32((uint32_t *)(void *)(row + 64), v);
        vst1q_u32((uint32_t *)(void *)(row + 80), v);
        vst1q_u32((uint32_t *)(void *)(row + 96), v);
        vst1q_u32((uint32_t *)(void *)(row + 112), v);
    }
#else
    const uint64_t pair = ((uint64_t)c << 32) | (uint64_t)c;
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        for (int x = 0; x < BP_PC_TILE; x += 2) {
            memcpy(row + (size_t)x * 4u, &pair, 8);
        }
    }
#endif
}

/* Raw 32x32 tile: 128 bytes per row copied without a per-row libc call. */
static inline void pc_copy_raw_full(uint8_t *o0, size_t stride, const uint8_t *src) {
#if defined(__AVX2__)
    for (int y = 0; y < BP_PC_TILE; y++) {
        const uint8_t *s = src + (size_t)y * 128u;
        uint8_t *d = o0 + (size_t)y * stride;
        __m256i a = _mm256_loadu_si256((const __m256i *)(const void *)s);
        __m256i b = _mm256_loadu_si256((const __m256i *)(const void *)(s + 32));
        __m256i c = _mm256_loadu_si256((const __m256i *)(const void *)(s + 64));
        __m256i d4 = _mm256_loadu_si256((const __m256i *)(const void *)(s + 96));
        _mm256_storeu_si256((__m256i *)(void *)d, a);
        _mm256_storeu_si256((__m256i *)(void *)(d + 32), b);
        _mm256_storeu_si256((__m256i *)(void *)(d + 64), c);
        _mm256_storeu_si256((__m256i *)(void *)(d + 96), d4);
    }
#elif defined(__SSE2__)
    for (int y = 0; y < BP_PC_TILE; y++) {
        const uint8_t *s = src + (size_t)y * 128u;
        uint8_t *d = o0 + (size_t)y * stride;
        for (int k = 0; k < 128; k += 16) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(s + k));
            _mm_storeu_si128((__m128i *)(void *)(d + k), v);
        }
    }
#elif defined(__aarch64__)
    for (int y = 0; y < BP_PC_TILE; y++) {
        const uint8_t *s = src + (size_t)y * 128u;
        uint8_t *d = o0 + (size_t)y * stride;
        uint8x16_t a0 = vld1q_u8(s + 0), a1 = vld1q_u8(s + 16);
        uint8x16_t a2 = vld1q_u8(s + 32), a3 = vld1q_u8(s + 48);
        uint8x16_t a4 = vld1q_u8(s + 64), a5 = vld1q_u8(s + 80);
        uint8x16_t a6 = vld1q_u8(s + 96), a7 = vld1q_u8(s + 112);
        vst1q_u8(d + 0, a0); vst1q_u8(d + 16, a1);
        vst1q_u8(d + 32, a2); vst1q_u8(d + 48, a3);
        vst1q_u8(d + 64, a4); vst1q_u8(d + 80, a5);
        vst1q_u8(d + 96, a6); vst1q_u8(d + 112, a7);
    }
#else
    for (int y = 0; y < BP_PC_TILE; y++) {
        memcpy(o0 + (size_t)y * stride, src + (size_t)y * 128u, 128u);
    }
#endif
}

/* 4-bit palette tile.  A full 32-pixel row is 16 packed bytes because 32 is
 * even, so rows never share a nibble byte.  With AVX2 the nibbles expand to
 * 32 byte indices and are looked up in four 16-byte palette byte planes
 * broadcast to both 128-bit lanes; the per-lane results are rejoined into
 * four contiguous 32-byte row stores. */
static inline void pc_decode_pal16_full(const uint8_t *palp, int nc, const uint8_t *ip,
                                        uint8_t *o0, size_t stride) {
#if defined(__AVX2__) && defined(__BYTE_ORDER__) && \
    defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint8_t plane[4][16];
    memset(plane, 0, sizeof(plane));
    for (int i = 0; i < nc; i++) {
        uint32_t c = pc_ld32(palp + (size_t)i * 4u);
        plane[0][i] = (uint8_t)c;
        plane[1][i] = (uint8_t)(c >> 8);
        plane[2][i] = (uint8_t)(c >> 16);
        plane[3][i] = (uint8_t)(c >> 24);
    }
    const __m256i p0 = _mm256_broadcastsi128_si256(
        _mm_loadu_si128((const __m128i *)(const void *)plane[0]));
    const __m256i p1 = _mm256_broadcastsi128_si256(
        _mm_loadu_si128((const __m128i *)(const void *)plane[1]));
    const __m256i p2 = _mm256_broadcastsi128_si256(
        _mm_loadu_si128((const __m128i *)(const void *)plane[2]));
    const __m256i p3 = _mm256_broadcastsi128_si256(
        _mm_loadu_si128((const __m128i *)(const void *)plane[3]));
    const __m128i mask = _mm_set1_epi8(0x0f);
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        const uint8_t *irow = ip + (size_t)y * (BP_PC_TILE / 2);
        __m128i packed = _mm_loadu_si128((const __m128i *)(const void *)irow);
        __m128i lo = _mm_and_si128(packed, mask);
        __m128i hi = _mm_and_si128(_mm_srli_epi16(packed, 4), mask);
        __m128i il = _mm_unpacklo_epi8(lo, hi);
        __m128i ih = _mm_unpackhi_epi8(lo, hi);
        __m256i idx = _mm256_inserti128_si256(_mm256_castsi128_si256(il), ih, 1);
        __m256i r = _mm256_shuffle_epi8(p0, idx);
        __m256i g = _mm256_shuffle_epi8(p1, idx);
        __m256i b = _mm256_shuffle_epi8(p2, idx);
        __m256i a = _mm256_shuffle_epi8(p3, idx);
        __m256i rg0 = _mm256_unpacklo_epi8(r, g);
        __m256i rg1 = _mm256_unpackhi_epi8(r, g);
        __m256i ba0 = _mm256_unpacklo_epi8(b, a);
        __m256i ba1 = _mm256_unpackhi_epi8(b, a);
        __m256i out0 = _mm256_unpacklo_epi16(rg0, ba0);
        __m256i out1 = _mm256_unpackhi_epi16(rg0, ba0);
        __m256i out2 = _mm256_unpacklo_epi16(rg1, ba1);
        __m256i out3 = _mm256_unpackhi_epi16(rg1, ba1);
        _mm256_storeu_si256((__m256i *)(void *)(row + 0),
                            _mm256_permute2x128_si256(out0, out1, 0x20));
        _mm256_storeu_si256((__m256i *)(void *)(row + 32),
                            _mm256_permute2x128_si256(out2, out3, 0x20));
        _mm256_storeu_si256((__m256i *)(void *)(row + 64),
                            _mm256_permute2x128_si256(out0, out1, 0x31));
        _mm256_storeu_si256((__m256i *)(void *)(row + 96),
                            _mm256_permute2x128_si256(out2, out3, 0x31));
    }
#elif defined(__aarch64__) && defined(__BYTE_ORDER__) && \
    defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint8_t plane[4][16];
    memset(plane, 0, sizeof(plane));
    for (int i = 0; i < nc; i++) {
        uint32_t c = pc_ld32(palp + (size_t)i * 4u);
        plane[0][i] = (uint8_t)c;
        plane[1][i] = (uint8_t)(c >> 8);
        plane[2][i] = (uint8_t)(c >> 16);
        plane[3][i] = (uint8_t)(c >> 24);
    }
    const uint8x16_t p0 = vld1q_u8(plane[0]);
    const uint8x16_t p1 = vld1q_u8(plane[1]);
    const uint8x16_t p2 = vld1q_u8(plane[2]);
    const uint8x16_t p3 = vld1q_u8(plane[3]);
    const uint8x16_t mask = vdupq_n_u8(0x0Fu);
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        const uint8_t *irow = ip + (size_t)y * (BP_PC_TILE / 2);
        uint8x16_t packed = vld1q_u8(irow);
        uint8x16_t lo = vandq_u8(packed, mask);
        uint8x16_t hi = vshrq_n_u8(packed, 4);
        uint8x16_t idx0 = vzip1q_u8(lo, hi);
        uint8x16_t idx1 = vzip2q_u8(lo, hi);
        uint8x16x4_t out0 = {{ vqtbl1q_u8(p0, idx0), vqtbl1q_u8(p1, idx0),
                               vqtbl1q_u8(p2, idx0), vqtbl1q_u8(p3, idx0) }};
        vst4q_u8(row, out0);
        uint8x16x4_t out1 = {{ vqtbl1q_u8(p0, idx1), vqtbl1q_u8(p1, idx1),
                               vqtbl1q_u8(p2, idx1), vqtbl1q_u8(p3, idx1) }};
        vst4q_u8(row + 64, out1);
    }
#else
    (void)nc; /* every index is already bounded to 0..15 by the nibble */
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        const uint8_t *irow = ip + (size_t)y * (BP_PC_TILE / 2);
        for (int x = 0; x < BP_PC_TILE; x += 2) {
            uint8_t b = irow[x >> 1];
            uint32_t c0 = pc_ld32(palp + (size_t)(b & 15u) * 4u);
            uint32_t c1 = pc_ld32(palp + (size_t)(b >> 4) * 4u);
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            uint64_t pair = ((uint64_t)c1 << 32) | (uint64_t)c0;
            memcpy(row + (size_t)x * 4u, &pair, 8);
#else
            pc_st32(row + (size_t)x * 4u, c0);
            pc_st32(row + (size_t)(x + 1) * 4u, c1);
#endif
        }
    }
#endif
}

/* Scalar row decode for an 8-bit palette tile: one 32-bit index load feeds
 * four palette lookups and two pair stores. */
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static inline void pc_decode_pal256_row(const uint8_t *palp, const uint8_t *irow,
                                        uint8_t *row) {
    for (int x = 0; x < BP_PC_TILE; x += 4) {
        uint32_t w;
        memcpy(&w, irow + x, 4);
        uint32_t c0 = pc_ld32(palp + (size_t)(w & 0xffu) * 4u);
        uint32_t c1 = pc_ld32(palp + (size_t)((w >> 8) & 0xffu) * 4u);
        uint32_t c2 = pc_ld32(palp + (size_t)((w >> 16) & 0xffu) * 4u);
        uint32_t c3 = pc_ld32(palp + (size_t)((w >> 24) & 0xffu) * 4u);
        uint64_t p0 = (uint64_t)c0 | ((uint64_t)c1 << 32);
        uint64_t p1 = (uint64_t)c2 | ((uint64_t)c3 << 32);
        memcpy(row + (size_t)x * 4u, &p0, 8);
        memcpy(row + (size_t)x * 4u + 8u, &p1, 8);
    }
}
#endif

/* 8-bit palette tile.  The palette keeps first-seen order, so its early
 * entries already hold the tile's background and most common edge colours:
 * a little over half of the rows use only the first 16 entries, and a
 * further share only the first 32.  Those rows are expanded with the same
 * AVX2 byte-plane shuffles as the 4-bit tiles (one table for 16 colours,
 * two blended tables for 32); every other row uses the scalar lookup.  All
 * three paths write the same RGBA bytes. */
static inline void pc_decode_pal256_full(const uint8_t *palp, int nc, const uint8_t *ip,
                                         uint8_t *o0, size_t stride) {
#if defined(__AVX2__) && defined(__BYTE_ORDER__) && \
    defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint8_t plane[4][32];
    for (int i = 0; i < 32; i++) {
        uint32_t c = i < nc ? pc_ld32(palp + (size_t)i * 4u) : 0u;
        plane[0][i] = (uint8_t)c;
        plane[1][i] = (uint8_t)(c >> 8);
        plane[2][i] = (uint8_t)(c >> 16);
        plane[3][i] = (uint8_t)(c >> 24);
    }
    __m256i pa[4], pb[4];
    for (int c = 0; c < 4; c++) {
        pa[c] = _mm256_broadcastsi128_si256(
            _mm_loadu_si128((const __m128i *)(const void *)plane[c]));
        pb[c] = _mm256_broadcastsi128_si256(
            _mm_loadu_si128((const __m128i *)(const void *)(plane[c] + 16)));
    }
    const __m256i m16 = _mm256_set1_epi8((char)0xF0);
    const __m256i m32 = _mm256_set1_epi8((char)0xE0);
    const __m256i b16 = _mm256_set1_epi8(0x10);
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        const uint8_t *irow = ip + (size_t)y * BP_PC_TILE;
        __m256i idx = _mm256_loadu_si256((const __m256i *)(const void *)irow);
        __m256i hi = _mm256_and_si256(idx, m16);
        __m256i r, g, b, a;
        if (_mm256_testz_si256(hi, hi)) {
            r = _mm256_shuffle_epi8(pa[0], idx);
            g = _mm256_shuffle_epi8(pa[1], idx);
            b = _mm256_shuffle_epi8(pa[2], idx);
            a = _mm256_shuffle_epi8(pa[3], idx);
        } else {
            __m256i h32 = _mm256_and_si256(idx, m32);
            if (!_mm256_testz_si256(h32, h32)) {
                pc_decode_pal256_row(palp, irow, row);
                continue;
            }
            __m256i sel = _mm256_cmpeq_epi8(_mm256_and_si256(idx, b16), b16);
            r = _mm256_blendv_epi8(_mm256_shuffle_epi8(pa[0], idx),
                                   _mm256_shuffle_epi8(pb[0], idx), sel);
            g = _mm256_blendv_epi8(_mm256_shuffle_epi8(pa[1], idx),
                                   _mm256_shuffle_epi8(pb[1], idx), sel);
            b = _mm256_blendv_epi8(_mm256_shuffle_epi8(pa[2], idx),
                                   _mm256_shuffle_epi8(pb[2], idx), sel);
            a = _mm256_blendv_epi8(_mm256_shuffle_epi8(pa[3], idx),
                                   _mm256_shuffle_epi8(pb[3], idx), sel);
        }
        __m256i rg0 = _mm256_unpacklo_epi8(r, g);
        __m256i rg1 = _mm256_unpackhi_epi8(r, g);
        __m256i ba0 = _mm256_unpacklo_epi8(b, a);
        __m256i ba1 = _mm256_unpackhi_epi8(b, a);
        __m256i out0 = _mm256_unpacklo_epi16(rg0, ba0);
        __m256i out1 = _mm256_unpackhi_epi16(rg0, ba0);
        __m256i out2 = _mm256_unpacklo_epi16(rg1, ba1);
        __m256i out3 = _mm256_unpackhi_epi16(rg1, ba1);
        _mm256_storeu_si256((__m256i *)(void *)(row + 0),
                            _mm256_permute2x128_si256(out0, out1, 0x20));
        _mm256_storeu_si256((__m256i *)(void *)(row + 32),
                            _mm256_permute2x128_si256(out2, out3, 0x20));
        _mm256_storeu_si256((__m256i *)(void *)(row + 64),
                            _mm256_permute2x128_si256(out0, out1, 0x31));
        _mm256_storeu_si256((__m256i *)(void *)(row + 96),
                            _mm256_permute2x128_si256(out2, out3, 0x31));
    }
#elif defined(__aarch64__) && defined(__BYTE_ORDER__) && \
    defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint8_t plane[4][32];
    for (int i = 0; i < 32; i++) {
        uint32_t c = i < nc ? pc_ld32(palp + (size_t)i * 4u) : 0u;
        plane[0][i] = (uint8_t)c;
        plane[1][i] = (uint8_t)(c >> 8);
        plane[2][i] = (uint8_t)(c >> 16);
        plane[3][i] = (uint8_t)(c >> 24);
    }
    uint8x16x2_t tbl[4];
    for (int c = 0; c < 4; c++) {
        tbl[c].val[0] = vld1q_u8(plane[c]);
        tbl[c].val[1] = vld1q_u8(plane[c] + 16);
    }
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        const uint8_t *irow = ip + (size_t)y * BP_PC_TILE;
        uint8x16_t idx0 = vld1q_u8(irow);
        uint8x16_t idx1 = vld1q_u8(irow + 16);
        if (vmaxvq_u8(vorrq_u8(idx0, idx1)) >= 32u) {
            pc_decode_pal256_row(palp, irow, row);
            continue;
        }
        uint8x16x4_t out0 = {{ vqtbl2q_u8(tbl[0], idx0), vqtbl2q_u8(tbl[1], idx0),
                               vqtbl2q_u8(tbl[2], idx0), vqtbl2q_u8(tbl[3], idx0) }};
        vst4q_u8(row, out0);
        uint8x16x4_t out1 = {{ vqtbl2q_u8(tbl[0], idx1), vqtbl2q_u8(tbl[1], idx1),
                               vqtbl2q_u8(tbl[2], idx1), vqtbl2q_u8(tbl[3], idx1) }};
        vst4q_u8(row + 64, out1);
    }
#else
    (void)nc; /* palette entries past nc are never referenced by an index */
    for (int y = 0; y < BP_PC_TILE; y++) {
        uint8_t *row = o0 + (size_t)y * stride;
        const uint8_t *irow = ip + (size_t)y * BP_PC_TILE;
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        pc_decode_pal256_row(palp, irow, row);
#else
        for (int x = 0; x < BP_PC_TILE; x++) {
            pc_st32(row + (size_t)x * 4u, pc_ld32(palp + (size_t)irow[x] * 4u));
        }
#endif
    }
#endif
}

/* Expand one row of an RGB24 raw tile (alpha implicitly 255) to RGBA8888.
 * 16 pixels per iteration with SSSE3 shuffles when available; scalar
 * fallback is byte-identical. */
static inline void pc_expand_raw_opaque_row(uint8_t *dst, const uint8_t *src, int cw) {
#if defined(__SSSE3__) || defined(__AVX2__)
    const __m128i sh = _mm_setr_epi8(0, 1, 2, -128, 3, 4, 5, -128,
                                     6, 7, 8, -128, 9, 10, 11, -128);
    const __m128i af = _mm_set1_epi32((int)0xFF000000u);
    int x = 0;
    for (; x + 16 <= cw; x += 16) {
        __m128i a = _mm_loadu_si128((const __m128i *)(const void *)(src + (size_t)x * 3u));
        __m128i b = _mm_loadu_si128((const __m128i *)(const void *)(src + (size_t)x * 3u + 16u));
        __m128i c = _mm_loadu_si128((const __m128i *)(const void *)(src + (size_t)x * 3u + 32u));
        __m128i o0 = _mm_or_si128(_mm_shuffle_epi8(a, sh), af);
        __m128i d1 = _mm_alignr_epi8(b, a, 12);
        __m128i o1 = _mm_or_si128(_mm_shuffle_epi8(d1, sh), af);
        __m128i d2 = _mm_alignr_epi8(c, b, 8);
        __m128i o2 = _mm_or_si128(_mm_shuffle_epi8(d2, sh), af);
        __m128i d3 = _mm_alignr_epi8(c, c, 4);
        __m128i o3 = _mm_or_si128(_mm_shuffle_epi8(d3, sh), af);
        uint8_t *d = dst + (size_t)x * 4u;
        _mm_storeu_si128((__m128i *)(void *)(d), o0);
        _mm_storeu_si128((__m128i *)(void *)(d + 16), o1);
        _mm_storeu_si128((__m128i *)(void *)(d + 32), o2);
        _mm_storeu_si128((__m128i *)(void *)(d + 48), o3);
    }
    for (; x < cw; x++) {
        dst[(size_t)x * 4u] = src[(size_t)x * 3u];
        dst[(size_t)x * 4u + 1u] = src[(size_t)x * 3u + 1u];
        dst[(size_t)x * 4u + 2u] = src[(size_t)x * 3u + 2u];
        dst[(size_t)x * 4u + 3u] = 255u;
    }
#elif defined(__aarch64__)
    const uint8x16_t af = vdupq_n_u8(255u);
    int x = 0;
    for (; x + 16 <= cw; x += 16) {
        uint8x16x3_t rgb = vld3q_u8(src + (size_t)x * 3u);
        uint8x16x4_t rgba = {{ rgb.val[0], rgb.val[1], rgb.val[2], af }};
        vst4q_u8(dst + (size_t)x * 4u, rgba);
    }
    for (; x < cw; x++) {
        dst[(size_t)x * 4u] = src[(size_t)x * 3u];
        dst[(size_t)x * 4u + 1u] = src[(size_t)x * 3u + 1u];
        dst[(size_t)x * 4u + 2u] = src[(size_t)x * 3u + 2u];
        dst[(size_t)x * 4u + 3u] = 255u;
    }
#else
    for (int x = 0; x < cw; x++) {
        dst[(size_t)x * 4u] = src[(size_t)x * 3u];
        dst[(size_t)x * 4u + 1u] = src[(size_t)x * 3u + 1u];
        dst[(size_t)x * 4u + 2u] = src[(size_t)x * 3u + 2u];
        dst[(size_t)x * 4u + 3u] = 255u;
    }
#endif
}

/* Decode a compact entry into a wpx * hpx RGBA8888 caller buffer, byte-exact. */
static void pc_tiles_decode(const bp_pagecache_entry *e, int wpx, int hpx, uint8_t *out) {
    const bp_pc_tile *tiles = (const bp_pc_tile *)e->storage;
    const uint8_t *stream = e->storage + (size_t)e->tw * (size_t)e->th * sizeof(bp_pc_tile);
    int tw = e->tw, th = e->th;
    size_t stride = (size_t)wpx * 4u;

    for (int ty = 0; ty < th; ty++) {
        for (int tx = 0; tx < tw; tx++) {
            int x0 = tx * BP_PC_TILE, y0 = ty * BP_PC_TILE;
            int cw = wpx - x0 < BP_PC_TILE ? wpx - x0 : BP_PC_TILE;
            int ch = hpx - y0 < BP_PC_TILE ? hpx - y0 : BP_PC_TILE;
            const bp_pc_tile *t = &tiles[(size_t)ty * (size_t)tw + (size_t)tx];
            uint8_t *o0 = out + ((size_t)y0 * (size_t)wpx + (size_t)x0) * 4u;
            bool full = cw == BP_PC_TILE && ch == BP_PC_TILE;

            if (t->off == BP_PC_TILE_NONE) {
                if (full) {
                    pc_fill_full_tile(o0, stride, t->a);
                } else {
                    for (int y = 0; y < ch; y++) {
                        pc_fill_row(o0 + (size_t)y * stride, cw, t->a);
                    }
                }
                continue;
            }
            const uint8_t *p = stream + t->off;
            if (p[0] == BP_PC_KIND_RAW) {
                const uint8_t *src = p + 1;
                if (full) {
                    pc_copy_raw_full(o0, stride, src);
                } else {
                    for (int y = 0; y < ch; y++) {
                        memcpy(o0 + (size_t)y * stride,
                               src + (size_t)y * (size_t)cw * 4u, (size_t)cw * 4u);
                    }
                }
                continue;
            }
            if (p[0] == BP_PC_KIND_RAW_OPAQUE) {
                const uint8_t *src = p + 1;
                for (int y = 0; y < ch; y++) {
                    pc_expand_raw_opaque_row(o0 + (size_t)y * stride,
                                             src + (size_t)y * (size_t)cw * 3u, cw);
                }
                continue;
            }
            uint16_t nc = 0;
            memcpy(&nc, p + 1, 2);
            if (nc == 0 || nc > BP_PC_MAX_COLORS) continue; /* corrupt entry guard */
            const uint8_t *palp = p + 3;
            const uint8_t *ip = palp + (size_t)nc * 4u;
            if (p[0] == BP_PC_KIND_PAL16) {
                if (full) {
                    pc_decode_pal16_full(palp, nc, ip, o0, stride);
                } else {
                    for (int y = 0; y < ch; y++) {
                        uint8_t *row = o0 + (size_t)y * stride;
                        size_t base = (size_t)y * (size_t)cw;
                        for (int x = 0; x < cw; x++) {
                            size_t k = base + (size_t)x;
                            uint8_t b = ip[k >> 1];
                            unsigned ci = (k & 1u) ? (unsigned)(b >> 4) : (unsigned)(b & 15u);
                            pc_st32(row + (size_t)x * 4u, pc_ld32(palp + (size_t)(ci & 15u) * 4u));
                        }
                    }
                }
            } else {
                if (full) {
                    pc_decode_pal256_full(palp, (int)nc, ip, o0, stride);
                } else {
                    for (int y = 0; y < ch; y++) {
                        uint8_t *row = o0 + (size_t)y * stride;
                        const uint8_t *irow = ip + (size_t)y * (size_t)cw;
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                        int x = 0;
                        for (; x + 1 < cw; x += 2) {
                            uint32_t c0 = pc_ld32(palp + (size_t)irow[x] * 4u);
                            uint32_t c1 = pc_ld32(palp + (size_t)irow[x + 1] * 4u);
                            uint64_t pair = ((uint64_t)c1 << 32) | (uint64_t)c0;
                            memcpy(row + (size_t)x * 4u, &pair, 8);
                        }
                        if (x < cw) pc_st32(row + (size_t)x * 4u, pc_ld32(palp + (size_t)irow[x] * 4u));
#else
                        /* The 64-bit pair store puts c1 first on big-endian hosts. */
                        for (int x = 0; x < cw; x++) {
                            pc_st32(row + (size_t)x * 4u, pc_ld32(palp + (size_t)irow[x] * 4u));
                        }
#endif
                    }
                }
            }
        }
    }
}

/* ==================== Entry / List Helpers (mu held) ==================== */

static void pc_entry_free(bp_pagecache_entry *e) {
    if (!e) return;
    free(e->storage);
    free(e->font_dir_owned);
    free(e);
}

static void pc_remove_at(bp_pagecache *pc, size_t idx) {
    bp_pagecache_entry *e = pc->entries[idx];
    pc->bytes -= e->bytes;
    pc->charged -= e->charge;
    pc_entry_free(e);
    if (idx + 1u < pc->len) {
        memmove(&pc->entries[idx], &pc->entries[idx + 1u],
                (pc->len - idx - 1u) * sizeof(pc->entries[0]));
    }
    pc->len--;
}

static size_t pc_find_entry(const bp_pagecache *pc, const bp_pagecache_key *key) {
    for (size_t i = 0; i < pc->len; i++) {
        const bp_pagecache_entry *e = pc->entries[i];
        if (!e->retired && pc_key_equal(&e->key, key)) return i;
    }
    return SIZE_MAX;
}

/* Remove the least-recently-used unpinned entry.  Returns false when every
 * remaining entry is pinned by an in-flight hit decode. */
static bool pc_evict_one(bp_pagecache *pc) {
    size_t victim = SIZE_MAX;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < pc->len; i++) {
        const bp_pagecache_entry *e = pc->entries[i];
        if (e->pins != 0) continue;
        if (victim == SIZE_MAX || e->lru < oldest) {
            victim = i;
            oldest = e->lru;
        }
    }
    if (victim == SIZE_MAX) return false;
    pc_remove_at(pc, victim);
    pc->evictions++;
    if (pc->evict_streak < UINT_MAX) pc->evict_streak++;
    return true;
}

static void pc_enforce_budget(bp_pagecache *pc) {
    while (pc->charged > pc->budget) {
        if (!pc_evict_one(pc)) break;
    }
}

/* Make room for charge under the current budget and entry-count cap. */
static bool pc_make_room(bp_pagecache *pc, size_t charge) {
    if (charge > pc->budget) return false;
    while (pc->len >= BP_PAGECACHE_MAX_ENTRIES) {
        if (!pc_evict_one(pc)) return false;
    }
    while (pc->charged > pc->budget - charge) {
        if (!pc_evict_one(pc)) return false;
    }
    return true;
}

/* Find and consume a previous observation.  A first sighting returns false;
 * the caller then decides whether to record the fingerprint or speculate. */
static bool pc_seen_take(bp_pagecache *pc, uint64_t fp) {
    for (unsigned i = 0; i < BP_PAGECACHE_SEEN_SLOTS; i++) {
        if (pc->seen_valid[i] && pc->seen[i] == fp) {
            pc->seen_valid[i] = 0;
            return true;
        }
    }
    return false;
}

static void pc_seen_record(bp_pagecache *pc, uint64_t fp) {
    unsigned slot = pc->seen_next;
    pc->seen[slot] = fp;
    pc->seen_valid[slot] = 1;
    pc->seen_next = (slot + 1u) % BP_PAGECACHE_SEEN_SLOTS;
}

static uint64_t pc_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Estimated time to build/read back the compact representation of an image. */
static uint64_t pc_store_est_ns(size_t bytes) {
    return BP_PC_STORE_BASE_NS + (uint64_t)bytes / BP_PC_BYTES_PER_NS;
}

/* Cost estimate for a speculative first-sight store that may never be reused. */
static uint64_t pc_spec_est_ns(size_t bytes) {
    return BP_PC_SPEC_BASE_NS + (uint64_t)bytes / BP_PC_SPEC_BYTES_PER_NS;
}

/* Take ownership of storage and wrap it in a candidate entry.  Frees storage
 * itself on failure, so the caller only has to free the returned entry. */
static bp_pagecache_entry *pc_entry_wrap(const bp_pagecache_key *key, uint8_t *storage,
                                         size_t storage_bytes, int tw, int th,
                                         size_t font_len) {
    bp_pagecache_entry *e = (bp_pagecache_entry *)calloc(1, sizeof(*e));
    if (!e) {
        free(storage);
        return NULL;
    }
    e->key = *key;
    e->key.font_dir = NULL;
    size_t extra = 0;
    if (key->font_dir && font_len != 0u) {
        e->font_dir_owned = (char *)malloc(font_len + 1u);
        if (!e->font_dir_owned) {
            free(e);
            free(storage);
            return NULL;
        }
        memcpy(e->font_dir_owned, key->font_dir, font_len + 1u);
        e->key.font_dir = e->font_dir_owned;
        extra = font_len + 1u;
    }
    e->storage = storage;
    e->bytes = storage_bytes;
    e->charge = storage_bytes + sizeof(*e) + extra;
    e->tw = tw;
    e->th = th;
    return e;
}

/* ==================== Budget Policy ==================== */

size_t bp_pagecache_budget(size_t doc_mem_budget_bytes) {
    const size_t mib = (size_t)1024u * 1024u;
    if (doc_mem_budget_bytes == 0) return 64u * mib;
    if (doc_mem_budget_bytes < 96u * mib) return 0;
    if (doc_mem_budget_bytes < 192u * mib) return 16u * mib;
    if (doc_mem_budget_bytes < 384u * mib) return 32u * mib;
    return 64u * mib;
}

size_t bp_pagecache_max_entry_bytes(size_t budget_bytes) {
    const size_t hard_cap = 32u * 1024u * 1024u;
    size_t half = budget_bytes / 2u;
    if (half < 4u) return 0; /* no RGBA image fits in a sub-8-byte budget */
    return half < hard_cap ? half : hard_cap;
}

/* ==================== Lifecycle ==================== */

bp_pagecache *bp_pagecache_create(void) {
    bp_pagecache *pc = (bp_pagecache *)calloc(1, sizeof(*pc));
    if (!pc) return NULL;
    if (pthread_mutex_init(&pc->mu, NULL) != 0) {
        free(pc);
        return NULL;
    }
    return pc;
}

void bp_pagecache_destroy(bp_pagecache *pc) {
    if (!pc) return;
    /* Caller contract: no calls using pc remain.  Pinned entries are freed
     * here only if that contract was broken; their buffers must be idle. */
    for (size_t i = 0; i < pc->len; i++) pc_entry_free(pc->entries[i]);
    free(pc->entries);
    pthread_mutex_destroy(&pc->mu);
    free(pc);
}

void bp_pagecache_trim(bp_pagecache *pc) {
    if (!pc) return;
    pthread_mutex_lock(&pc->mu);
    for (size_t i = 0; i < pc->len;) {
        bp_pagecache_entry *e = pc->entries[i];
        if (e->pins == 0) {
            pc_remove_at(pc, i);
        } else {
            /* An in-flight hit still decodes storage; retire so its release
             * frees the entry and no later lookup can reuse it. */
            e->retired = true;
            i++;
        }
    }
    memset(pc->seen_valid, 0, sizeof(pc->seen_valid));
    pc->seen_next = 0;
    pc->evict_streak = 0;
    pthread_mutex_unlock(&pc->mu);
}

void bp_pagecache_get_stats(bp_pagecache *pc, bp_pagecache_stats *out) {
    if (!out) return;
    if (!pc) {
        memset(out, 0, sizeof(*out));
        return;
    }
    pthread_mutex_lock(&pc->mu);
    out->budget_bytes = pc->budget;
    out->bytes = pc->bytes;
    out->charged_bytes = pc->charged;
    out->entries = pc->len;
    out->hits = pc->hits;
    out->misses = pc->misses;
    out->stores = pc->stores;
    out->evictions = pc->evictions;
    pthread_mutex_unlock(&pc->mu);
}

/* ==================== Lookup / Insert / Release ==================== */

/* Pin and return the cached entry for key, or NULL on a miss. */
static bp_pagecache_entry *pc_acquire(bp_pagecache *pc, const bp_pagecache_key *key,
                                      size_t budget_bytes) {
    pthread_mutex_lock(&pc->mu);
    pc->budget = budget_bytes;
    pc_enforce_budget(pc);
    size_t idx = pc_find_entry(pc, key);
    if (idx != SIZE_MAX) {
        bp_pagecache_entry *e = pc->entries[idx];
        e->pins++;
        e->lru = ++pc->tick;
        pc->hits++;
        pc->evict_streak = 0; /* proven reuse: speculation is worthwhile again */
        pthread_mutex_unlock(&pc->mu);
        return e;
    }
    pc->misses++;
    pthread_mutex_unlock(&pc->mu);
    return NULL;
}

static void pc_release(bp_pagecache *pc, bp_pagecache_entry *entry) {
    pthread_mutex_lock(&pc->mu);
    for (size_t i = 0; i < pc->len; i++) {
        bp_pagecache_entry *e = pc->entries[i];
        if (e != entry) continue;
        if (e->pins != 0) e->pins--;
        if (e->pins == 0 && e->retired) pc_remove_at(pc, i);
        break;
    }
    /* A release can free the last pinned victim after a budget shrink. */
    pc_enforce_budget(pc);
    pthread_mutex_unlock(&pc->mu);
}

static void pc_cancel_reservation(bp_pagecache *pc, size_t charge) {
    pthread_mutex_lock(&pc->mu);
    if (pc->pending >= charge) pc->pending -= charge;
    if (pc->charged >= charge) pc->charged -= charge;
    pc_enforce_budget(pc);
    pthread_mutex_unlock(&pc->mu);
}

/* Offer a successful render to the cache.
 *
 * Admission: images below the timing gate are lazy, so a first sight only
 * records a fingerprint and a repeat stores.  Large images (timed == true)
 * are cost-gated on the measured render time: a first sight is retained
 * speculatively only when the render took clearly longer than the compact
 * store estimate, so cheap pages and one-off scans never pay for a store; a
 * repeat stores when a re-render is estimated to cost at least the store.
 * Consecutive evictions without a hit mark the history as a one-off scan and
 * pause speculation until a hit or trim clears the streak, with lazy stores
 * on proven repeats tolerating a longer streak.  All encoding runs
 * outside the mutex.  When the budget has room, the upper-bound charge is
 * reserved first so concurrent stores cannot overshoot the budget; in a tight
 * budget the candidate is encoded first and room is made atomically at insert
 * (transient overshoot is bounded by one compact entry). */
static void pc_commit(bp_pagecache *pc, const bp_pagecache_key *key, int wpx, int hpx,
                      const uint8_t *src, size_t raw_bytes, size_t budget_bytes,
                      bool timed, uint64_t render_ns) {
    pthread_mutex_lock(&pc->mu);
    pc->budget = budget_bytes;
    pc_enforce_budget(pc);
    if (pc_find_entry(pc, key) != SIZE_MAX) {
        /* Another miss rendered and stored this key while we were unlocked. */
        pthread_mutex_unlock(&pc->mu);
        return;
    }
    uint64_t fp = pc_key_fingerprint(key);
    bool seen = pc_seen_take(pc, fp);
    if (!seen) {
        /* First sight: small images only leave a fingerprint, so a one-off
         * page gets no allocation or copy.  A large render that clearly took
         * longer than the compact store estimate is worth retaining at once,
         * unless consecutive evictions without a hit mark a one-off scan. */
        bool speculate = timed && render_ns >= pc_spec_est_ns(raw_bytes) &&
                         pc->evict_streak < BP_PC_SPEC_EVICT_STREAK;
        if (!speculate) {
            pc_seen_record(pc, fp);
            pthread_mutex_unlock(&pc->mu);
            return;
        }
    } else if (timed && (render_ns < pc_store_est_ns(raw_bytes) ||
                         pc->evict_streak >= BP_PC_LAZY_EVICT_STREAK)) {
        /* Repeat sighting: store only when a re-render is estimated to cost
         * at least the compact store; proven reuse tolerates a longer
         * eviction streak than first-sight speculation. */
        pthread_mutex_unlock(&pc->mu);
        return;
    }

    /* Admission accepted: only now pay for the grid and storage-bound math
     * (a first-sight fingerprint-only call never needs it). */
    int tw = 0, th = 0;
    size_t ntiles = pc_tile_grid(wpx, hpx, &tw, &th);
    size_t font_len = key->font_dir ? strlen(key->font_dir) : 0u;
    size_t dstart = ntiles * sizeof(bp_pc_tile);
    size_t upper_storage = dstart + raw_bytes + ntiles;
    if (upper_storage < dstart || upper_storage < raw_bytes) {
        pthread_mutex_unlock(&pc->mu);
        return;
    }
    size_t extra = (key->font_dir && font_len != 0u) ? font_len + 1u : 0u;
    if (upper_storage > SIZE_MAX - sizeof(bp_pagecache_entry) - extra) {
        pthread_mutex_unlock(&pc->mu);
        return;
    }
    size_t upper_charge = upper_storage + sizeof(bp_pagecache_entry) + extra;

    /* Reserve only when the store fits without evicting anyone and the
     * entry table has room; otherwise encode first and evict at insert. */
    bool reserved = false;
    if (upper_charge <= pc->budget && pc->len < BP_PAGECACHE_MAX_ENTRIES &&
        pc->charged <= pc->budget - upper_charge) {
        pc->charged += upper_charge;
        pc->pending += upper_charge;
        reserved = true;
    }
    pthread_mutex_unlock(&pc->mu);

    int etw = 0, eth = 0;
    size_t storage_bytes = 0;
    uint8_t *storage = pc_tiles_encode(src, wpx, hpx, &etw, &eth, &storage_bytes);
    if (!storage) {
        if (reserved) pc_cancel_reservation(pc, upper_charge);
        return;
    }
    bp_pagecache_entry *candidate = pc_entry_wrap(key, storage, storage_bytes, etw, eth, font_len);
    if (!candidate) {
        if (reserved) pc_cancel_reservation(pc, upper_charge);
        return;
    }

    pthread_mutex_lock(&pc->mu);
    if (reserved) {
        pc->pending -= upper_charge;
        pc->charged -= upper_charge;
        pc_enforce_budget(pc);
    }
    /* Re-check under the lock: a concurrent commit may have inserted the key
     * or lowered the budget while the encode was in progress. */
    if (pc_find_entry(pc, key) != SIZE_MAX || !pc_make_room(pc, candidate->charge)) {
        pthread_mutex_unlock(&pc->mu);
        pc_entry_free(candidate);
        return;
    }
    if (pc->len == pc->cap) {
        size_t ncap = pc->cap ? pc->cap * 2u : 8u;
        if (ncap > BP_PAGECACHE_MAX_ENTRIES) ncap = BP_PAGECACHE_MAX_ENTRIES;
        bp_pagecache_entry **grown = (bp_pagecache_entry **)realloc(
            pc->entries, ncap * sizeof(pc->entries[0]));
        if (!grown) {
            pthread_mutex_unlock(&pc->mu);
            pc_entry_free(candidate);
            return;
        }
        pc->entries = grown;
        pc->cap = ncap;
    }
    candidate->lru = ++pc->tick;
    pc->entries[pc->len++] = candidate;
    pc->bytes += candidate->bytes;
    pc->charged += candidate->charge;
    pc->stores++;
    pthread_mutex_unlock(&pc->mu);
}

/* ==================== Atomic Slot Attachment ==================== */

static bp_pagecache *pc_slot_load(bp_pagecache **slot) {
#if defined(__GNUC__) || defined(__clang__)
    return __atomic_load_n(slot, __ATOMIC_ACQUIRE);
#else
    return *slot;
#endif
}

/* Install pc only if the slot is still empty.  On success the slot owns pc;
 * otherwise pc is an empty loser and is destroyed, and the winner is returned. */
static bp_pagecache *pc_slot_install(bp_pagecache **slot, bp_pagecache *pc) {
#if defined(__GNUC__) || defined(__clang__)
    bp_pagecache *expected = NULL;
    if (__atomic_compare_exchange_n(slot, &expected, pc, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return pc;
    }
    bp_pagecache_destroy(pc);
    return expected;
#else
    if (*slot) {
        bp_pagecache_destroy(pc);
        return *slot;
    }
    *slot = pc;
    return pc;
#endif
}

/* ==================== Public Render Wrapper ==================== */

/* Decide whether an image may ever be retained and compute its byte size.
 * This runs before any lock or slot access, so giant pages cost only a few
 * integer operations.  The wpx/hpx product cannot overflow uint64_t for
 * positive int inputs. */
static bool pc_image_bytes(int wpx, int hpx, size_t budget_bytes, size_t *bytes_out) {
    if (wpx <= 0 || hpx <= 0 || budget_bytes == 0) return false;
    size_t max_entry = bp_pagecache_max_entry_bytes(budget_bytes);
    if (max_entry < 4u) return false;
    uint64_t pixels = (uint64_t)(unsigned)wpx * (uint64_t)(unsigned)hpx;
    if (pixels > (uint64_t)(max_entry / 4u)) return false;
    *bytes_out = (size_t)pixels * 4u;
    return true;
}

int bp_pagecache_render(bp_pagecache **slot, int page_idx, int wpx, int hpx,
                        const bp_render_opts *opts, uint8_t *rgba_out,
                        size_t budget_bytes,
                        bp_pagecache_render_fn render, void *render_ctx) {
    if (!render) return -1;

    size_t bytes = 0;
    if (!slot || !rgba_out || !pc_image_bytes(wpx, hpx, budget_bytes, &bytes)) {
        /* Giant, invalid-budget or pass-through call: no key, no lock, and the
         * slot is not even read, so such a document never allocates a cache. */
        return render(render_ctx, page_idx, wpx, hpx, opts, rgba_out);
    }

    bp_pagecache_key key;
    pc_key_make(&key, page_idx, wpx, hpx, opts);

    bp_pagecache *pc = pc_slot_load(slot);
    if (pc) {
        bp_pagecache_entry *entry = pc_acquire(pc, &key, budget_bytes);
        if (entry) {
            pc_tiles_decode(entry, wpx, hpx, rgba_out);
            pc_release(pc, entry);
            return 0;
        }
    }

    /* Only large images are timed: the two clock reads are negligible next
     * to a render that is expensive enough for the cost gate to matter. */
    bool timed = bytes >= BP_PC_COST_GATE_BYTES;
    uint64_t t0 = timed ? pc_now_ns() : 0;
    int rc = render(render_ctx, page_idx, wpx, hpx, opts, rgba_out);
    uint64_t render_ns = 0;
    if (timed && rc == 0) {
        uint64_t t1 = pc_now_ns();
        render_ns = t1 > t0 ? t1 - t0 : 0;
    }
    if (rc != 0) return rc; /* failures are neither admitted nor stored */

    if (!pc) {
        bp_pagecache *fresh = bp_pagecache_create();
        if (!fresh) return rc; /* cache allocation is optional; result is valid */
        pc = pc_slot_install(slot, fresh);
    }
    pc_commit(pc, &key, wpx, hpx, rgba_out, bytes, budget_bytes, timed, render_ns);
    return rc;
}

/* Slot-based lifecycle used by bp_pdf.c.  trim loads the slot with the same
 * atomics as lazy attachment; destroy exchanges the slot with NULL first. */
void bp_pagecache_trim_slot(bp_pagecache **slot) {
    if (!slot) return;
    bp_pagecache *pc = pc_slot_load(slot);
    if (pc) bp_pagecache_trim(pc);
}

void bp_pagecache_destroy_slot(bp_pagecache **slot) {
    if (!slot) return;
#if defined(__GNUC__) || defined(__clang__)
    bp_pagecache *pc = __atomic_exchange_n(slot, NULL, __ATOMIC_ACQ_REL);
#else
    bp_pagecache *pc = *slot;
    *slot = NULL;
#endif
    bp_pagecache_destroy(pc);
}

/* ==================== Public Render Wrapper ==================== */
#ifndef BP_PAGECACHE_STANDALONE
/* Defined in bp_render.c (the original entry point renamed). Strong symbol:
 * the engine archive and static library always provide it. */
extern int bp_render_page_uncached(bp_doc *doc, int page_idx, int wpx, int hpx,
                                   const bp_render_opts *opts, uint8_t *rgba_out);

static int pc_render_uncached(void *render_ctx, int page_idx, int wpx, int hpx,
                              const bp_render_opts *opts, uint8_t *rgba_out) {
    return bp_render_page_uncached((bp_doc *)render_ctx, page_idx, wpx, hpx, opts, rgba_out);
}

/* Public entry point: exact cache in front of the uncached renderer.  The
 * document's budget policy decides whether images are retained; ineligible
 * renders (tight budget, giant images) pass straight through. */
int bp_render_page(bp_doc *doc, int page_idx, int wpx, int hpx,
                   const bp_render_opts *opts, uint8_t *rgba_out) {
    if (!doc) return -1;
    return bp_pagecache_render(&doc->pagecache, page_idx, wpx, hpx, opts, rgba_out,
                               bp_pagecache_budget(doc->mem_budget_bytes),
                               pc_render_uncached, doc);
}
#endif /* !BP_PAGECACHE_STANDALONE */
