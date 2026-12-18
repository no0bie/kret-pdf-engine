/* SPDX-License-Identifier: AGPL-3.0-only */
/* Bounded, lazy, per-document exact page render cache.  See bp_pagecache.h for
 * the key, admission, budget and concurrency contract. */
/* Standalone test builds of this file (tests/pagecache.c) define
 * BP_PAGECACHE_STANDALONE: they exercise the cache in isolation and do not
 * link the renderer, so the public bp_render_page() wrapper is omitted. The
 * engine build leaves the macro undefined and links bp_render_page_uncached
 * from bp_render.c. */
#ifndef BP_PAGECACHE_STANDALONE
#include "bp_internal.h"
#endif
#include "bp_pagecache.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BP_PAGECACHE_MAX_ENTRIES 64u
#define BP_PAGECACHE_SEEN_SLOTS 16u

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

typedef struct bp_pagecache_entry {
    bp_pagecache_key key;
    char *font_dir_owned;
    uint8_t *rgba;
    size_t bytes;   /* pixel bytes, also the copy length */
    size_t charge;  /* bytes + this entry + owned font-dir path */
    uint64_t lru;
    unsigned pins;  /* concurrent hits copying rgba; pinned entries are not freed */
    bool retired;   /* trimmed while pinned: free on last release, never reuse */
} bp_pagecache_entry;

struct bp_pagecache {
    pthread_mutex_t mu;
    bp_pagecache_entry **entries;
    size_t len;
    size_t cap;
    size_t bytes;
    size_t charged;
    size_t budget;
    uint64_t tick;
    uint64_t seen[BP_PAGECACHE_SEEN_SLOTS];
    uint8_t seen_valid[BP_PAGECACHE_SEEN_SLOTS];
    unsigned seen_next;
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

/* ==================== Entry / List Helpers (mu held) ==================== */

static void pc_entry_free(bp_pagecache_entry *e) {
    if (!e) return;
    free(e->rgba);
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
 * remaining entry is pinned by an in-flight hit copy. */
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

/* Record an admission observation.  First sighting stores the fingerprint and
 * returns false (do not retain pixels); a repeat consumes it and returns true. */
static bool pc_seen_admit(bp_pagecache *pc, uint64_t fp) {
    for (unsigned i = 0; i < BP_PAGECACHE_SEEN_SLOTS; i++) {
        if (pc->seen_valid[i] && pc->seen[i] == fp) {
            pc->seen_valid[i] = 0;
            return true;
        }
    }
    unsigned slot = pc->seen_next;
    pc->seen[slot] = fp;
    pc->seen_valid[slot] = 1;
    pc->seen_next = (slot + 1u) % BP_PAGECACHE_SEEN_SLOTS;
    return false;
}

static bool pc_entry_charge(const bp_pagecache_key *key, size_t bytes,
                            size_t *charge_out, size_t *font_len_out) {
    size_t font_len = key->font_dir ? strlen(key->font_dir) : 0u;
    size_t meta = sizeof(bp_pagecache_entry);
    if (font_len != 0u) {
        if (font_len > SIZE_MAX - meta - 1u) return false;
        meta += font_len + 1u;
    }
    if (bytes > SIZE_MAX - meta) return false;
    *charge_out = bytes + meta;
    *font_len_out = font_len;
    return true;
}

/* Build a detached candidate entry outside the cache lock. */
static bp_pagecache_entry *pc_entry_new(const bp_pagecache_key *key,
                                        const uint8_t *src, size_t bytes,
                                        size_t charge, size_t font_len) {
    bp_pagecache_entry *e = (bp_pagecache_entry *)calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->key = *key;
    e->key.font_dir = NULL;
    if (key->font_dir && font_len != 0u) {
        e->font_dir_owned = (char *)malloc(font_len + 1u);
        if (!e->font_dir_owned) {
            pc_entry_free(e);
            return NULL;
        }
        memcpy(e->font_dir_owned, key->font_dir, font_len + 1u);
        e->key.font_dir = e->font_dir_owned;
    }
    e->rgba = (uint8_t *)malloc(bytes);
    if (!e->rgba) {
        pc_entry_free(e);
        return NULL;
    }
    memcpy(e->rgba, src, bytes);
    e->bytes = bytes;
    e->charge = charge;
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
            /* An in-flight hit still reads rgba; retire so its release frees
             * the entry and no later lookup can reuse it. */
            e->retired = true;
            i++;
        }
    }
    memset(pc->seen_valid, 0, sizeof(pc->seen_valid));
    pc->seen_next = 0;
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

/* Pin and return the cached image for key, or NULL on a miss.  Pixels stay
 * immutable until pc_release(pc, pixels) is called. */
static const uint8_t *pc_acquire(bp_pagecache *pc, const bp_pagecache_key *key,
                                 size_t budget_bytes, size_t *bytes_out) {
    pthread_mutex_lock(&pc->mu);
    pc->budget = budget_bytes;
    pc_enforce_budget(pc);
    size_t idx = pc_find_entry(pc, key);
    if (idx != SIZE_MAX) {
        bp_pagecache_entry *e = pc->entries[idx];
        e->pins++;
        e->lru = ++pc->tick;
        pc->hits++;
        *bytes_out = e->bytes;
        const uint8_t *pixels = e->rgba;
        pthread_mutex_unlock(&pc->mu);
        return pixels;
    }
    pc->misses++;
    pthread_mutex_unlock(&pc->mu);
    return NULL;
}

static void pc_release(bp_pagecache *pc, const uint8_t *pixels) {
    pthread_mutex_lock(&pc->mu);
    for (size_t i = 0; i < pc->len; i++) {
        bp_pagecache_entry *e = pc->entries[i];
        if (e->rgba != pixels) continue;
        if (e->pins != 0) e->pins--;
        if (e->pins == 0 && e->retired) pc_remove_at(pc, i);
        break;
    }
    /* A release can free the last pinned victim after a budget shrink. */
    pc_enforce_budget(pc);
    pthread_mutex_unlock(&pc->mu);
}

/* Offer a successful render to the cache.  The first sighting of a key only
 * records its fingerprint; a repeat allocates and copies the image.  All
 * allocation and copying happen outside the mutex. */
static void pc_commit(bp_pagecache *pc, const bp_pagecache_key *key,
                      const uint8_t *src, size_t bytes, size_t budget_bytes) {
    pthread_mutex_lock(&pc->mu);
    pc->budget = budget_bytes;
    pc_enforce_budget(pc);
    if (pc_find_entry(pc, key) != SIZE_MAX) {
        /* Another miss rendered and stored this key while we were unlocked. */
        pthread_mutex_unlock(&pc->mu);
        return;
    }
    bool admit = pc_seen_admit(pc, pc_key_fingerprint(key));
    pthread_mutex_unlock(&pc->mu);
    if (!admit) return;

    size_t charge = 0, font_len = 0;
    if (!pc_entry_charge(key, bytes, &charge, &font_len)) return;
    bp_pagecache_entry *candidate = pc_entry_new(key, src, bytes, charge, font_len);
    if (!candidate) return;

    pthread_mutex_lock(&pc->mu);
    /* Re-check under the lock: a concurrent commit may have inserted the key
     * or lowered the budget while the copy was in progress. */
    pc_enforce_budget(pc);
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
        size_t cached_bytes = 0;
        const uint8_t *pixels = pc_acquire(pc, &key, budget_bytes, &cached_bytes);
        if (pixels) {
            if (cached_bytes == bytes) {
                memcpy(rgba_out, pixels, bytes);
                pc_release(pc, pixels);
                return 0;
            }
            /* Dimensions are part of the key, so this cannot happen; if the
             * cache were ever corrupted, fall back to the render path. */
            pc_release(pc, pixels);
        }
    }

    int rc = render(render_ctx, page_idx, wpx, hpx, opts, rgba_out);
    if (rc != 0) return rc; /* failures are neither admitted nor stored */

    if (!pc) {
        bp_pagecache *fresh = bp_pagecache_create();
        if (!fresh) return rc; /* cache allocation is optional; result is valid */
        pc = pc_slot_install(slot, fresh);
    }
    pc_commit(pc, &key, rgba_out, bytes, budget_bytes);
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
