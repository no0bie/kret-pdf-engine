/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_DLIST_H
#define BP_DLIST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Bounded, reusable per-document page display list.
 *
 * A page display list is the parsed, device-independent form of a page's
 * content stream: graphics state, path construction, colour, painting and
 * text operators, with their decoded operands.  It is built once from the
 * concatenated decoded content stream of one page and can then be replayed
 * any number of times at different sizes, viewports and rotations (zoom/pan)
 * without decompressing, tokenizing or re-parsing the PDF operators.
 *
 * Supported pages are those whose content uses the vector and text operator
 * set listed in bp_dlist.c (path construction and painting, clipping, basic
 * colour, text state and showing, line state, ExtGState selection and the
 * no-op marked-content/compatibility operators).  Anything else makes the
 * whole page unsupported: inline images, XObjects (Do), shadings (sh), type 4
 * function operators, property dictionaries, procedure braces, unknown or
 * malformed operators, over-long operand runs, oversized strings.  A page
 * that contains an unsupported operator or construct is rejected as a unit
 * and must be rendered by the normal content-stream path, which leaves the
 * output unchanged.  The list never stores pixels and does not depend on the
 * target resolution or CTM; it is complementary to bp_pagecache.
 *
 * Ownership and lifecycle
 * -----------------------
 * One bp_dlist belongs to one document and is keyed by 0-based page index;
 * page contents are immutable for the lifetime of a bp_doc.  Create it
 * lazily with bp_dlist_create() and free it with bp_dlist_destroy() at
 * document close (after all renders have returned).  bp_dlist_trim() drops
 * all cached lists and admission memory while pinned pages stay alive until
 * released.  All entry points are safe to call concurrently on the same
 * object; a returned bp_dlist_page is immutable and may be replayed by
 * several threads at once.
 *
 * Admission protocol (per render of page_idx)
 * -------------------------------------------
 *   1. Call bp_dlist_prepare().
 *        BP_DLIST_REPLAY   -> *out_page is pinned; replay it, then release.
 *        BP_DLIST_FIRST    -> first sight of this page: render normally; the
 *                             page is now remembered, nothing was built.
 *        BP_DLIST_ADMIT    -> second sight: obtain the decoded concatenated
 *                             content stream and call bp_dlist_admit().
 *        BP_DLIST_REJECTED -> known unsupported/oversized page: render
 *                             normally and do not call admit again.
 *        BP_DLIST_DISABLED -> no cache / zero budget / invalid arguments.
 *   2. bp_dlist_admit() parses the stream once.  On success it returns
 *      BP_DLIST_REPLAY with *out_page pinned (the caller may replay this very
 *      render from it) and caches the list.  Unsupported or oversized pages
 *      return BP_DLIST_REJECTED and leave a small negative marker so later
 *      renders fall back without decoding or parsing again.  A failed
 *      admission never changes what the fallback path draws.
 *   3. A pinned page is released with bp_dlist_page_release().  Releasing
 *      the last reference frees it; evicted or trimmed pages remain valid
 *      while pinned.
 *
 * Bounds
 * ------
 * The budget covers the exact retained bytes of live positive entries
 * (page structures, command arrays, numeric arguments, string/name bytes and
 * TJ element arrays) plus one small entry header per positive page.  A page
 * whose list would exceed bp_dlist_max_page_bytes(budget) is rejected as too
 * large.  The least recently used positive page is evicted until the new
 * entry fits; at most BP_DLIST_MAX_PAGES positive entries are kept.
 * Negative markers carry no page data and are capped separately at
 * BP_DLIST_MAX_REJECTED entries.  Admission "seen" memory is a fixed-size
 * ring inside the cache object.
 */

#define BP_DLIST_MAX_PAGES     64u
#define BP_DLIST_MAX_REJECTED  128u
#define BP_DLIST_MAX_PAGE_CAP  (16u * 1024u * 1024u)

/* Returned by bp_dlist_prepare() and bp_dlist_admit(). */
enum {
    BP_DLIST_REPLAY = 0,    /* *out_page pinned and ready to replay */
    BP_DLIST_FIRST = 1,     /* first sight; render normally */
    BP_DLIST_ADMIT = 2,     /* admitted for building; decode and call admit */
    BP_DLIST_REJECTED = 3,  /* unsupported/oversized; fall back to normal path */
    BP_DLIST_DISABLED = 4   /* cache NULL/zero budget/invalid arguments */
};

/*
 * One command in a page list.  Operands are stored out of line:
 *   kind == BP_DLIST_KIND_NUMS (0): arg_off/n_args index the numeric pool.
 *   kind == BP_DLIST_KIND_NAME (1) or BP_DLIST_KIND_STR (2): str_off/str_len
 *        locate decoded name or string bytes, and arg_off/n_args locate any
 *        numeric operands of the same operator (for example "Tf" size or the
 *        two spacing numbers before a '"' string).
 *   kind == BP_DLIST_KIND_TJ (8): arg_off indexes the TJ element pool and
 *        str_len is the element count; n_args is zero.
 *   kind == BP_DLIST_KIND_DASH (9): arg_off/n_args index the numeric pool
 *        holding the dash array values followed by the dash phase.
 * op_code uses the engine's operator encoding: one to three ASCII bytes,
 * least significant byte first.  The layout is deliberately identical to
 * the renderer's internal binary command record so a wired renderer can
 * replay a page without copying or converting commands.
 */
typedef struct bp_dlist_cmd {
    uint32_t op_code;
    uint32_t arg_off;
    uint32_t str_off;
    uint16_t str_len;
    uint8_t  n_args;
    uint8_t  kind;
} bp_dlist_cmd;

enum {
    BP_DLIST_KIND_NUMS = 0,
    BP_DLIST_KIND_NAME = 1,
    BP_DLIST_KIND_STR  = 2,
    BP_DLIST_KIND_TJ   = 8,
    BP_DLIST_KIND_DASH = 9
};

/*
 * One element of a TJ array: either a string or a numeric adjustment.
 * Numeric elements use `num`.  String elements use `str_off` (offset into the
 * page's decoded byte pool) and `str_len_flag`, whose low 31 bits hold the
 * byte length and whose top bit BP_DLIST_TJ_STR_BIT is set.
 */
#define BP_DLIST_TJ_STR_BIT 0x80000000u
typedef struct bp_dlist_tj_elem {
    double num;
    uint32_t str_off;
    uint32_t str_len_flag;
} bp_dlist_tj_elem;

typedef struct bp_dlist bp_dlist;
typedef struct bp_dlist_page bp_dlist_page;

typedef struct bp_dlist_stats {
    size_t budget_bytes;       /* current cache budget */
    size_t charged_bytes;      /* retained positive entry bytes + headers */
    size_t entries;            /* live positive page lists */
    size_t rejected;           /* live negative markers */
    uint64_t hits;             /* prepare returned REPLAY */
    uint64_t misses;           /* prepare calls that did not return REPLAY */
    uint64_t first_seen;       /* prepare returned FIRST */
    uint64_t admit_requests;   /* prepare returned ADMIT */
    uint64_t rejected_hits;    /* prepare returned REJECTED from a marker */
    uint64_t builds;           /* successful admissions stored or reused */
    uint64_t build_unsupported;/* admissions rejected by the operator whitelist/parser */
    uint64_t build_too_large;  /* admissions rejected by the page-size bound */
    uint64_t build_nomem;      /* admissions abandoned for lack of memory */
    uint64_t evictions;        /* positive entries evicted by the budget/page cap */
    uint64_t trims;            /* bp_dlist_trim calls */
} bp_dlist_stats;

/* Map a document memory budget to a display-list budget:
 *   0 (unknown)   -> 32 MiB
 *   below 192 MiB -> 0 (tight-memory documents keep no display lists)
 *   below 512 MiB -> 16 MiB
 *   below 2 GiB   -> 32 MiB
 *   otherwise     -> 64 MiB
 * Returns 0 when display lists should stay disabled. */
size_t bp_dlist_budget(size_t doc_mem_budget_bytes);

/* Largest single page list (all retained bytes including the page header)
 * for a cache budget: budget/2 capped at BP_DLIST_MAX_PAGE_CAP.  0 for a
 * zero budget. */
size_t bp_dlist_max_page_bytes(size_t budget_bytes);

/* Create/destroy a cache.  bp_dlist_create returns NULL for a zero budget or
 * allocation failure.  Destroy requires that no call using the cache is in
 * flight. */
bp_dlist *bp_dlist_create(size_t budget_bytes);
void bp_dlist_destroy(bp_dlist *dl);

/* Drop every positive entry and negative marker and forget admission state.
 * Entries still pinned by a replayer remain valid until released. */
void bp_dlist_trim(bp_dlist *dl);

/* Optional lazy per-document slot helpers (for a `bp_dlist *dlist;` field in
 * bp_doc).  bp_dlist_slot_acquire() returns the slot's cache, creating it on
 * first use with bp_dlist_budget(doc_mem_budget_bytes); it returns NULL when
 * the budget maps to 0 or allocation fails.  Concurrent first calls install
 * exactly one cache.  trim/destroy are the bp_trim_caches()/bp_close() hooks;
 * destroy atomically empties the slot, so call it only when no render that
 * could use the slot is in flight. */
bp_dlist *bp_dlist_slot_acquire(bp_dlist **slot, size_t doc_mem_budget_bytes);
void bp_dlist_trim_slot(bp_dlist **slot);
void bp_dlist_destroy_slot(bp_dlist **slot);

/* Step 1 of the admission protocol.  See above for return values.  out_page
 * must be non-NULL and is written NULL unless REPLAY is returned. */
int bp_dlist_prepare(bp_dlist *dl, int page_idx, bp_dlist_page **out_page);

/* Step 2: parse `stream` (the decoded concatenated content stream) and admit
 * it for page_idx.  Returns REPLAY with *out_page pinned on success, or
 * REJECTED (a negative marker is retained) when the stream is unsupported,
 * too large or cannot be built.  out_page must be non-NULL and is written
 * NULL unless REPLAY is returned.  Never changes caller-visible rendering. */
int bp_dlist_admit(bp_dlist *dl, int page_idx, const uint8_t *stream,
                   size_t stream_len, bp_dlist_page **out_page);

/* Snapshot statistics; out is zeroed when dl is NULL. */
void bp_dlist_get_stats(const bp_dlist *dl, bp_dlist_stats *out);

/* Immutable page data accessors.  Pointers stay valid while the page is
 * pinned (including after eviction/trim).  The optional count output may be
 * NULL. */
const bp_dlist_cmd *bp_dlist_page_commands(const bp_dlist_page *page, size_t *count);
const double *bp_dlist_page_nums(const bp_dlist_page *page, size_t *count);
const uint8_t *bp_dlist_page_strings(const bp_dlist_page *page, size_t *count);
const bp_dlist_tj_elem *bp_dlist_page_tj(const bp_dlist_page *page, size_t *count);
int bp_dlist_page_index(const bp_dlist_page *page);
size_t bp_dlist_page_bytes(const bp_dlist_page *page);
void bp_dlist_page_release(bp_dlist_page *page);

#ifdef __cplusplus
}
#endif

#endif /* BP_DLIST_H */
