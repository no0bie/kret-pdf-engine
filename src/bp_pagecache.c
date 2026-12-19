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

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
#define BP_PC_MAX_COLORS 256u
#define BP_PC_HASH_SLOTS 512u

/* Cost gate.  Images smaller than this get the original lazy admission
 * (fingerprint on first sight, retain on the second) because their store and
 * re-render costs are both too small to measure reliably.  Larger images are
 * timed: retaining one is only worth it when the measured render took longer
 * than the estimated compact-store cost, and a first-sight speculative store
 * needs a wider margin because it may be wasted on a page never seen again. */
#define BP_PC_COST_GATE_BYTES ((size_t)256u * 1024u)
#define BP_PC_SPEC_MIN_BYTES ((size_t)256u * 1024u)
#define BP_PC_STORE_BASE_NS 100000ull
#define BP_PC_SPEC_BASE_NS 1000000ull
#define BP_PC_BYTES_PER_NS 4ull /* tile encode/decode rate, ~4 GB/s */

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
    memset(k, 0, sizeof(*k));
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
 * font_dir bytes; a hash match is never enough to serve a cached image. */
static uint64_t pc_fnv_bytes(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t pc_fnv_u64(uint64_t h, uint64_t v) {
    uint8_t b[8];
    memcpy(b, &v, sizeof(b));
    return pc_fnv_bytes(h, b, sizeof(b));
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

/* Encode src (wpx * hpx RGBA8888) into one compact allocation holding the
 * tile descriptor array followed by the tile stream.  Returns NULL on
 * allocation failure.  On success *storage_bytes is the exact allocation
 * size and is never larger than ntiles * sizeof(tile) + raw bytes + ntiles
 * (the raw per-tile kind byte accounts for the last term). */
static uint8_t *pc_tiles_encode(const uint8_t *src, int wpx, int hpx,
                                int *tw_out, int *th_out, size_t *storage_bytes) {
    int tw = 0, th = 0;
    size_t ntiles = pc_tile_grid(wpx, hpx, &tw, &th);
    size_t raw_bytes = (size_t)wpx * (size_t)hpx * 4u;
    size_t dstart = ntiles * sizeof(bp_pc_tile);
    size_t upper = dstart + raw_bytes + ntiles;
    if (upper < dstart || upper < raw_bytes) return NULL; /* overflow guard */
    uint8_t *buf = (uint8_t *)malloc(upper);
    if (!buf) return NULL;
    bp_pc_tile *tiles = (bp_pc_tile *)buf;
    size_t sp = dstart;

    uint32_t colors[BP_PC_MAX_COLORS];
    uint8_t idx[BP_PC_TILE_PIX];
    uint32_t keys[BP_PC_HASH_SLOTS];
    uint16_t vals[BP_PC_HASH_SLOTS];

    for (int ty = 0; ty < th; ty++) {
        for (int tx = 0; tx < tw; tx++) {
            int x0 = tx * BP_PC_TILE, y0 = ty * BP_PC_TILE;
            int cw = wpx - x0 < BP_PC_TILE ? wpx - x0 : BP_PC_TILE;
            int ch = hpx - y0 < BP_PC_TILE ? hpx - y0 : BP_PC_TILE;
            int np = cw * ch;
            bp_pc_tile *t = &tiles[(size_t)ty * (size_t)tw + (size_t)tx];
            const uint8_t *p0 = src + ((size_t)y0 * (size_t)wpx + (size_t)x0) * 4u;

            uint32_t c0 = pc_ld32(p0);
            bool uniform = true;
            for (int y = 0; y < ch && uniform; y++) {
                const uint8_t *row = p0 + (size_t)y * (size_t)wpx * 4u;
                for (int x = 0; x < cw; x++) {
                    if (pc_ld32(row + (size_t)x * 4u) != c0) {
                        uniform = false;
                        break;
                    }
                }
            }
            if (uniform) {
                t->a = c0;
                t->off = BP_PC_TILE_NONE;
                continue;
            }

            /* Try a palette.  A tile with more than 256 distinct colours
             * falls back to raw; the probe table is half empty at that cap. */
            memset(vals, 0xFF, sizeof(vals));
            unsigned ncol = 0;
            bool fits = true;
            for (int y = 0; y < ch && fits; y++) {
                const uint8_t *row = p0 + (size_t)y * (size_t)wpx * 4u;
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
                        if (ncol >= BP_PC_MAX_COLORS) {
                            fits = false;
                            break;
                        }
                        found = (int)ncol;
                        keys[slot] = c;
                        vals[slot] = (uint16_t)ncol;
                        colors[ncol++] = c;
                    }
                    idx[(size_t)y * (size_t)cw + (size_t)x] = (uint8_t)found;
                }
            }

            t->off = (uint32_t)(sp - dstart);
            bool use_pal = false;
            if (fits) {
                size_t payload = (ncol <= 16u) ? (size_t)((np + 1) / 2) : (size_t)np;
                size_t pal_bytes = 3u + (size_t)ncol * 4u + payload;
                use_pal = pal_bytes < (size_t)np * 4u;
            }
            if (use_pal) {
                buf[sp++] = (ncol <= 16u) ? (uint8_t)BP_PC_KIND_PAL16 : (uint8_t)BP_PC_KIND_PAL256;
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
            } else {
                buf[sp++] = (uint8_t)BP_PC_KIND_RAW;
                for (int y = 0; y < ch; y++) {
                    memcpy(buf + sp, p0 + (size_t)y * (size_t)wpx * 4u, (size_t)cw * 4u);
                    sp += (size_t)cw * 4u;
                }
            }
        }
    }

    /* Trim the upper-bound allocation (typically a large fraction of it was
     * never touched).  If shrinking fails the larger block stays valid. */
    uint8_t *shrunk = (uint8_t *)realloc(buf, sp);
    if (shrunk) buf = shrunk;
    *tw_out = tw;
    *th_out = th;
    *storage_bytes = sp;
    return buf;
}

/* Decode a compact entry into a wpx * hpx RGBA8888 caller buffer, byte-exact. */
static void pc_tiles_decode(const bp_pagecache_entry *e, int wpx, int hpx, uint8_t *out) {
    const bp_pc_tile *tiles = (const bp_pc_tile *)e->storage;
    const uint8_t *stream = e->storage + (size_t)e->tw * (size_t)e->th * sizeof(bp_pc_tile);
    int tw = e->tw, th = e->th;

    for (int ty = 0; ty < th; ty++) {
        for (int tx = 0; tx < tw; tx++) {
            int x0 = tx * BP_PC_TILE, y0 = ty * BP_PC_TILE;
            int cw = wpx - x0 < BP_PC_TILE ? wpx - x0 : BP_PC_TILE;
            int ch = hpx - y0 < BP_PC_TILE ? hpx - y0 : BP_PC_TILE;
            const bp_pc_tile *t = &tiles[(size_t)ty * (size_t)tw + (size_t)tx];
            uint8_t *o0 = out + ((size_t)y0 * (size_t)wpx + (size_t)x0) * 4u;

            if (t->off == BP_PC_TILE_NONE) {
                for (int y = 0; y < ch; y++) {
                    uint8_t *row = o0 + (size_t)y * (size_t)wpx * 4u;
                    for (int x = 0; x < cw; x++) pc_st32(row + (size_t)x * 4u, t->a);
                }
                continue;
            }
            const uint8_t *p = stream + t->off;
            if (p[0] == BP_PC_KIND_RAW) {
                const uint8_t *src = p + 1;
                for (int y = 0; y < ch; y++) {
                    memcpy(o0 + (size_t)y * (size_t)wpx * 4u,
                           src + (size_t)y * (size_t)cw * 4u, (size_t)cw * 4u);
                }
                continue;
            }
            uint16_t nc = 0;
            memcpy(&nc, p + 1, 2);
            const uint8_t *palp = p + 3;
            uint32_t pal[BP_PC_MAX_COLORS];
            if (nc == 0 || nc > BP_PC_MAX_COLORS) continue; /* corrupt entry guard */
            memcpy(pal, palp, (size_t)nc * 4u);
            const uint8_t *ip = palp + (size_t)nc * 4u;
            if (p[0] == BP_PC_KIND_PAL16) {
                for (int y = 0; y < ch; y++) {
                    uint8_t *row = o0 + (size_t)y * (size_t)wpx * 4u;
                    size_t base = (size_t)y * (size_t)cw;
                    for (int x = 0; x < cw; x++) {
                        size_t k = base + (size_t)x;
                        uint8_t b = ip[k >> 1];
                        unsigned ci = (k & 1u) ? (unsigned)(b >> 4) : (unsigned)(b & 15u);
                        pc_st32(row + (size_t)x * 4u, pal[ci & 15u]);
                    }
                }
            } else {
                for (int y = 0; y < ch; y++) {
                    uint8_t *row = o0 + (size_t)y * (size_t)wpx * 4u;
                    const uint8_t *irow = ip + (size_t)y * (size_t)cw;
                    for (int x = 0; x < cw; x++) pc_st32(row + (size_t)x * 4u, pal[irow[x]]);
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

/* Wider margin for a speculative first-sight store that may never be reused. */
static uint64_t pc_spec_est_ns(size_t bytes) {
    return BP_PC_SPEC_BASE_NS + (uint64_t)bytes / BP_PC_BYTES_PER_NS;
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
    int tw = 0, th = 0;
    size_t ntiles = pc_tile_grid(wpx, hpx, &tw, &th);
    size_t font_len = key->font_dir ? strlen(key->font_dir) : 0u;
    size_t dstart = ntiles * sizeof(bp_pc_tile);
    size_t upper_storage = dstart + raw_bytes + ntiles;
    if (upper_storage < dstart || upper_storage < raw_bytes) return;
    size_t extra = (key->font_dir && font_len != 0u) ? font_len + 1u : 0u;
    if (upper_storage > SIZE_MAX - sizeof(bp_pagecache_entry) - extra) return;
    size_t upper_charge = upper_storage + sizeof(bp_pagecache_entry) + extra;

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
