/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_PAGECACHE_H
#define BP_PAGECACHE_H

#include "kret_pdf_engine.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Bounded, lazy, per-document exact page render cache.
 *
 * A cache entry is the exact RGBA8888 byte image a render produces for one
 * canonical key:
 *   - page_idx, output width and height (pixels);
 *   - effective background colour (bg_rgba == 0 means opaque white, the
 *     renderer default, so it is the same key as 0xFFFFFFFF);
 *   - effective viewport (only when use_viewport is set, both spans are
 *     positive and the rectangle is not the full unit square);
 *   - fallback font directory path bytes (NULL and "" are the same).
 * num_threads is deliberately not part of the key: it changes scheduling, not
 * pixels.  If bp_render_opts gains another field that changes output, that
 * field must be added to this module's key normalisation, equality and
 * fingerprint functions.
 *
 * Admission is lazy.  The cache object is created only after the first
 * eligible render succeeds, and the first occurrence of a key only records a
 * small fingerprint.  Pixels are copied and retained on the second occurrence;
 * a one-off page therefore never gets a pixel allocation or copy.  Images
 * larger than bp_pagecache_max_entry_bytes(budget_bytes) (giant pages), invalid
 * dimensions and a zero budget bypass the cache before the slot is touched.
 *
 * The budget covers retained pixel bytes plus each entry's metadata, and the
 * entry count is capped independently.  trim drops all unpinned entries and
 * forgets admission fingerprints; a pinned entry (being copied by a concurrent
 * hit) is retired instead and freed when that copy releases it.
 *
 * Concurrency.  bp_pagecache_render() may be called concurrently through the
 * same cache slot.  Slot attachment, lookup, insertion and trim are
 * synchronized internally; the render callback itself runs unlocked on a
 * miss.  A hit pins its entry while copying and releases it afterwards.
 * Destroy is only valid after all calls using the cache have returned.  The
 * slot must be used only through this API (it is attached with atomic
 * compare-exchange) until it is passed to bp_pagecache_destroy().
 */

typedef struct bp_pagecache bp_pagecache;

/* Render callback used by bp_pagecache_render() on a miss.  Same contract as
 * bp_render_page(): returns 0 after filling rgba_out (wpx * hpx * 4 bytes). */
typedef int (*bp_pagecache_render_fn)(void *render_ctx, int page_idx,
                                      int wpx, int hpx,
                                      const bp_render_opts *opts,
                                      uint8_t *rgba_out);

typedef struct bp_pagecache_stats {
    size_t budget_bytes;   /* current total budget */
    size_t bytes;          /* retained pixel bytes */
    size_t charged_bytes;  /* retained pixel bytes + entry metadata */
    size_t entries;        /* allocated entries, including retired pinned ones */
    size_t hits;           /* cache hits served by copying a pinned entry */
    size_t misses;         /* lookups that missed (only while a cache exists) */
    size_t stores;         /* entries inserted */
    size_t evictions;      /* entries removed by the budget / entry-count limit */
} bp_pagecache_stats;

/* Map bp_doc.mem_budget_bytes to a total page-cache budget:
 *   0 (unknown)        -> 64 MiB
 *   below 96 MiB       -> 0 (tight-memory documents keep no page images)
 *   below 192 MiB      -> 16 MiB
 *   below 384 MiB      -> 32 MiB
 *   otherwise          -> 64 MiB
 */
size_t bp_pagecache_budget(size_t doc_mem_budget_bytes);

/* Largest single image worth caching for a total budget: half the budget,
 * capped at 32 MiB.  Returns 0 when budget_bytes is zero or tiny. */
size_t bp_pagecache_max_entry_bytes(size_t budget_bytes);

/* Explicit lifecycle.  bp_pagecache_render() creates and attaches a cache
 * lazily, so most users only need destroy/trim/get_stats. */
bp_pagecache *bp_pagecache_create(void);
void bp_pagecache_destroy(bp_pagecache *pc);
void bp_pagecache_trim(bp_pagecache *pc);

/* Render page_idx into rgba_out using *slot as the per-document cache pointer.
 * A hit copies the retained image and returns 0 without calling render.  A
 * miss calls render(); only a successful result is offered to the cache.  The
 * return value of a miss is render()'s return value.  slot may be NULL for a
 * pure pass-through, and ineligible calls never read or write *slot. */
int bp_pagecache_render(bp_pagecache **slot, int page_idx, int wpx, int hpx,
                        const bp_render_opts *opts, uint8_t *rgba_out,
                        size_t budget_bytes,
                        bp_pagecache_render_fn render, void *render_ctx);

/* Slot lifecycle helpers for document owners (bp_trim_caches / bp_close).
 * They load or detach *slot with the same atomics used for lazy attachment,
 * so they never race with bp_pagecache_render() installing a new cache.
 * trim_slot is safe alongside concurrent renders: a cache installed after the
 * load simply misses the trim.  destroy_slot still requires that no call
 * using the slot remains in flight when it is invoked. */
void bp_pagecache_trim_slot(bp_pagecache **slot);
void bp_pagecache_destroy_slot(bp_pagecache **slot);

/* Snapshot stats.  out is zeroed when pc is NULL. */
void bp_pagecache_get_stats(bp_pagecache *pc, bp_pagecache_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* BP_PAGECACHE_H */
