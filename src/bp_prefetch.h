/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_PREFETCH_H
#define BP_PREFETCH_H

#include "kret_pdf_engine.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Opt-in, bounded, caller-scheduled adjacent page prefetch for manual
 * navigation.
 *
 * This module never creates a thread.  The native document render contract is
 * one render at a time per bp_doc (bp_render_page() mutates document-owned
 * caches and low-memory renders call bp_trim_caches()), so a background
 * worker rendering the same document concurrently with the foreground would
 * be unsafe.  Instead the owner calls bp_prefetch_note_manual_nav() after a
 * user-driven page change settles, then calls bp_prefetch_step() from the
 * same thread or serialization domain that performs foreground renders, at
 * points where no foreground render is in flight.  Each step performs at most
 * one render callback.  The module never calls the callback concurrently with
 * itself: a second stepping thread gets BP_PREFETCH_BUSY.
 *
 * Bounds and work:
 *   - Only the immediate neighbours of the current page are targeted (at
 *     most two pages: next then previous when direction >= 0, previous then
 *     next when direction < 0; out-of-range neighbours are dropped).
 *   - A request supersedes the whole previous queue.  Cancellation,
 *     bp_prefetch_trim() and destroy also supersede it.
 *   - Each target gets exactly two passes.  The engine page cache is lazy:
 *     the first occurrence of a key only records a fingerprint and the second
 *     renders and retains the pixels, so the first foreground render after
 *     prefetch is a cache hit.  Prefetching a page therefore costs two
 *     speculative renders the first time and two cheap cache hits if the
 *     target is already cached.
 *   - Targets whose image cannot be retained by the page cache for budget
 *     (budget 0, non-positive dimensions, or larger than
 *     bp_pagecache_max_entry_bytes(budget)) are not queued at all.
 *   - The only retained allocation besides the small object is one scratch
 *     image bounded by that same per-entry limit; it is allocated lazily by
 *     the first step, reused, and released by bp_prefetch_trim().
 *
 * There is no default cost: without this object and requests, nothing is
 * allocated, no callback runs and no thread exists.  bp_prefetch_create() is
 * the opt-in point.
 *
 * Threading.  note_manual_nav, cancel, trim, step and get_stats may be called
 * from any thread.  A request, cancel or trim issued while a step is inside
 * its render callback takes effect immediately for scheduling purposes: the
 * in-flight callback is not interrupted (it cannot be), its result is
 * discarded and counted as cancelled, and no further pass is made for it.
 * bp_prefetch_trim() also releases the scratch image if no step is active;
 * otherwise the active step frees it on return.  bp_prefetch_destroy() waits
 * for an in-flight step to return, so it is safe to call from a lifecycle
 * thread while a scheduler thread is inside bp_prefetch_step().  No new call
 * may start after destroy returns, and the render callback must not use the
 * object once it returns to a destroying step.
 */

#define BP_PREFETCH_FONT_DIR_MAX 1024u

typedef struct bp_prefetch bp_prefetch;

/* Render callback.  Same contract as bp_render_page(): returns 0 after
 * filling rgba_out with wpx * hpx * 4 RGBA8888 bytes.  In the engine wiring it
 * is the cache-aware bp_render_page(), so the two passes per target drive the
 * page cache's admission (observe, then retain).  The callback is always
 * invoked with at most one call in flight and never concurrently with another
 * prefetch callback.  The caller must keep it serialized with foreground
 * renders of the same document. */
typedef int (*bp_prefetch_render_fn)(void *render_ctx, int page_idx,
                                     int wpx, int hpx,
                                     const bp_render_opts *opts,
                                     uint8_t *rgba_out);

typedef enum bp_prefetch_status {
    BP_PREFETCH_IDLE = 0,      /* nothing pending; no callback was called */
    BP_PREFETCH_PROGRESS = 1,  /* one pass finished; targets still pending */
    BP_PREFETCH_DONE = 2,      /* one pass finished; no targets remain */
    BP_PREFETCH_CANCELLED = 3, /* in-flight pass was superseded, trimmed or destroyed */
    BP_PREFETCH_BUSY = 4,      /* another thread is already inside step */
    BP_PREFETCH_FAILED = 5,    /* callback returned non-zero; target dropped */
    BP_PREFETCH_NO_MEMORY = 6, /* scratch allocation failed; nothing rendered */
    BP_PREFETCH_INVALID = 7    /* NULL prefetch object */
} bp_prefetch_status;

typedef struct bp_prefetch_stats {
    size_t budget_bytes; /* page-cache budget supplied at create */
    size_t scheduled;    /* targets accepted into the queue (cumulative) */
    size_t completed;    /* targets whose two passes both completed while current */
    size_t pending;      /* targets still queued for at least one pass */
    size_t passes;       /* render callback invocations */
    size_t failed;       /* callback invocations that returned non-zero */
    size_t cancelled;    /* successful passes discarded because request changed */
} bp_prefetch_stats;

/* Opt-in lifecycle.  budget_bytes is the document's page-cache budget
 * (bp_pagecache_budget(doc->mem_budget_bytes)); 0 disables all scheduling.
 * render is required.  Returns NULL on allocation or render == NULL. */
bp_prefetch *bp_prefetch_create(size_t budget_bytes,
                                bp_prefetch_render_fn render, void *render_ctx);

/* Wait for an in-flight step to return, release scratch, then free.  NULL is
 * a no-op. */
void bp_prefetch_destroy(bp_prefetch *pf);

/* Record a settled manual page change.  current_page is 0-based, page_count
 * is the document page count, wpx/hpx and opts are the geometry and options
 * of the foreground render of current_page.  direction > 0 or 0 puts
 * current_page + 1 before current_page - 1; direction < 0 reverses that.
 * opts and opts->font_dir are copied (an over-long font_dir rejects the
 * request rather than prefetching a different key).  The previous queue and
 * any in-progress pass are superseded.  Returns the number of targets queued
 * (0, 1 or 2). */
int bp_prefetch_note_manual_nav(bp_prefetch *pf, int current_page,
                                int page_count, int wpx, int hpx,
                                const bp_render_opts *opts, int direction);

/* Caller-scheduled work: perform at most one render callback pass for the
 * next pending target.  Call on the document's rendering thread/domain while
 * no foreground render of that document is in flight, then call again while
 * it returns BP_PREFETCH_PROGRESS.  BP_PREFETCH_DONE means the last pass just
 * finished; a further call returns BP_PREFETCH_IDLE. */
bp_prefetch_status bp_prefetch_step(bp_prefetch *pf);

/* Drop all queued targets and supersede any in-flight pass.  The scratch
 * image is kept for reuse. */
void bp_prefetch_cancel(bp_prefetch *pf);

/* Explicit lifecycle trim: cancel all work like bp_prefetch_cancel() and also
 * release the scratch image.  Safe alongside an in-flight step; in that case
 * the step frees the scratch when it returns. */
void bp_prefetch_trim(bp_prefetch *pf);

/* Snapshot counters and queue depth.  out is zeroed when pf is NULL. */
void bp_prefetch_get_stats(bp_prefetch *pf, bp_prefetch_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* BP_PREFETCH_H */
