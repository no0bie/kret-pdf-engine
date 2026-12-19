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
 * Bounded, cost-gated, per-document exact page render cache.
 *
 * A cache entry decodes to the exact RGBA8888 byte image a render produces
 * for one canonical key; pixels are stored losslessly in compact 32x32 tiles
 * (solid tiles as one colour, low-colour tiles as a palette, the rest raw):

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
 * Admission is cost-gated and keeps the cold path cheap.  The cache object is
 * created only after the first eligible render succeeds.  Images smaller than
 * 256 KiB of RGBA are admitted lazily: the first occurrence of a key records
 * only a small fingerprint and the second retains the compact tiles, so a
 * one-off page gets no allocation or copy.  Larger images are timed with a
 * monotonic clock after a miss: a first occurrence retains tiles only when the
 * render took clearly long enough that a re-render would cost more than the
 * compact store (so cheap pages and one-off scans never pay it), and a repeat
 * retains only when re-rendering is estimated to cost at least the store.
 * After consecutive evictions without a hit, speculation pauses until a hit or
 * trim resets the scan signal; correct results never depend on admission.
 * Images larger than bp_pagecache_max_entry_bytes(budget_bytes) (giant pages),
 * invalid dimensions and a zero budget bypass the cache before the slot is
 * touched.
 *
 * The budget covers retained compact tile bytes (tile descriptors plus
 * encoded stream) plus each entry's metadata, and the entry count is capped
 * independently.  A store reserves its upper-bound charge when the budget has
 * room so concurrent stores cannot overshoot it; in a tight budget the compact
 * candidate is encoded first and room is made atomically at insert, bounding
 * transient overshoot to one compact entry.  trim drops all unpinned entries
 * and forgets admission fingerprints; a pinned entry (being decoded by a
 * concurrent hit) is retired instead and freed when that hit releases it.
 *
 * Concurrency.  bp_pagecache_render() may be called concurrently through the
 * same cache slot.  Slot attachment, lookup, insertion and trim are
 * synchronized internally; the render callback itself runs unlocked on a
 * miss, and tile encoding/decoding runs unlocked on pinned or candidate data.
 * A hit pins its entry while decoding and releases it afterwards.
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
    size_t bytes;          /* retained compact tile bytes (descriptors + stream) */
    size_t charged_bytes;  /* compact tile bytes + entry metadata + reservations */
    size_t entries;        /* allocated entries, including retired pinned ones */
    size_t hits;           /* cache hits served by decoding a pinned entry */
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
 * A hit decodes the retained tiles into rgba_out and returns 0 without calling
 * render.  A miss calls render(); only a successful result is offered to the
 * cache.  The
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
