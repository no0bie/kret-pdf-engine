/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_DOCFONTS_H
#define BP_DOCFONTS_H

#include "bp_internal.h"

/* Document-level cache of decoded embedded-font programs.
 *
 * WHAT IS CACHED
 * Only the immutable decoded bytes produced by bp_decode_stream() from an
 * indirect stream object (a /FontFile, /FontFile2 or /FontFile3 value). The
 * key is the stream's object number, so reparsing the same object in a new
 * arena, on another page or during another navigation hits the same entry.
 * Direct stream values (obj_num <= 0) are not font-program objects and are
 * rejected. Decoding runs outside the cache lock; an arena is used only while
 * a miss is being decoded and is never retained by the cache.
 *
 * WHAT IS NOT SHARED
 * No mutable font face or interpreter state is cached. Each bp_embedded face
 * is still opened by its owning arena over the read-only program bytes, so two
 * active arenas never share a FreeType face. bp_font_program_data() exposes a
 * const pointer that must not be modified or freed.
 *
 * LIFETIME
 * bp_docfonts_program_acquire() returns one caller reference. Retain/release
 * are thread-safe and may be used independently of bp_doc. Eviction, trim and
 * destroy drop only the cache's reference: a program still held by an active
 * arena stays alive and readable until its last release, and a program may
 * outlive bp_close() if a caller still holds it.
 *
 * SIZE AND CONCURRENCY
 * The cache charges sizeof(struct bp_font_program) + max(length, 1) per entry;
 * its byte limit covers that full charge and the entry-count limit bounds the
 * index even for tiny or empty programs. LRU eviction keeps bytes <= max_bytes
 * and entries <= max_entries on every mutation. A valid program that is too
 * large for the entry or total limit is returned uncached (counted as a
 * bypass), so bounding the cache never makes a font unreadable.
 *
 * Inputs are bounded before decoding (raw stream length) and after decoding
 * (program length): both must be <= BP_DOCFONTS_MAX_PROGRAM_BYTES. The
 * transient buffer inside bp_decode_stream() is not capped by this module.
 *
 * The cache is created lazily by the first acquire or explicit set_limits().
 * get_stats(), trim() and destroy() do not allocate it. A per-document mutex
 * already present in bp_doc (cache_mu) serializes lazy creation; a private
 * mutex inside the cache protects entries, limits and statistics. Calls may
 * therefore run concurrently from render, extraction and navigation threads.
 * bp_docfonts_destroy() is for bp_close(), when no other thread is using the
 * document. No global mutable state is used.
 *
 * Default limits at creation, chosen from doc->mem_budget_bytes:
 *   budget <= 64 MiB:   max_bytes 8 MiB,  max_entry_bytes 8 MiB
 *   budget <= 256 MiB:  max_bytes 16 MiB, max_entry_bytes 16 MiB
 *   otherwise:          max_bytes 32 MiB, max_entry_bytes 16 MiB
 *   max_entries: 64 (0 or a larger value passed to set_limits is capped at
 *                    BP_DOCFONTS_HARD_MAX_ENTRIES).
 */

#define BP_DOCFONTS_MAX_PROGRAM_BYTES (32u * 1024u * 1024u)
#define BP_DOCFONTS_HARD_MAX_ENTRIES 4096u

typedef struct bp_font_program bp_font_program;

/* Counters and current limits for one document. All counters are cumulative
 * since the cache was created (trim does not reset them; destroy discards the
 * cache and its counters). A request is a call with a valid indirect stream
 * after the cache exists. hits + misses == requests. A miss that loses an
 * insertion race to another thread still counts as a miss, so decodes may
 * exceed misses. evictions counts entries removed by capacity pressure,
 * set_limits(), trim() and destroy(). bypasses counts valid decoded programs
 * returned without being stored. */
typedef struct bp_docfonts_stats {
    uint64_t requests;
    uint64_t hits;
    uint64_t misses;
    uint64_t decodes;
    uint64_t decode_failures;
    uint64_t insertions;
    uint64_t evictions;
    uint64_t bypasses;
    size_t entries;            /* entries currently in the cache */
    size_t bytes;              /* charged heap bytes currently cached */
    size_t peak_bytes;         /* highest bytes reached (historical) */
    size_t peak_entries;       /* highest entry count reached (historical) */
    size_t payload_bytes;      /* sum of decoded program lengths cached */
    size_t max_bytes;          /* effective total charge limit */
    size_t max_entry_bytes;    /* effective per-entry charge limit */
    size_t max_entries;        /* effective entry-count limit */
} bp_docfonts_stats;

/* Return the decoded program for indirect stream `stream`, with one reference
 * owned by the caller. The program is served from the document cache on a hit,
 * otherwise decoded, inserted if it fits, and returned. On failure returns
 * NULL without a reference. `from_cache`, when non-NULL, is set to true only
 * when the returned program was already a cache entry (a hit, including a
 * concurrent-insertion win); it is false for a fresh decode, a bypass and
 * failure. `arena` is used only to resolve filter objects during a miss and
 * must be a live arena for this call; it is not retained. Neither doc nor
 * stream is stored. Thread-safe for a live document. */
bp_font_program *bp_docfonts_program_acquire(bp_doc *doc, bp_arena *arena,
                                             const bp_val *stream, bool *from_cache);

/* Take one more reference. NULL is a no-op. */
void bp_font_program_retain(bp_font_program *program);

/* Drop one reference; the last release frees the program bytes. NULL is a
 * no-op. Exactly one release is required per acquire or retain. */
void bp_font_program_release(bp_font_program *program);

/* Read-only decoded font program. `len`, when non-NULL, receives its length.
 * Returns NULL for a NULL program. The pointer stays valid until the last
 * release and must not be modified or freed by the caller. */
const uint8_t *bp_font_program_data(const bp_font_program *program, size_t *len);

/* Decoded length, or 0 for NULL. */
size_t bp_font_program_size(const bp_font_program *program);

/* Source stream object number, or 0 for NULL. */
int bp_font_program_object(const bp_font_program *program);

/* Change the limits and immediately evict LRU entries until the cache obeys
 * them (entries over a lowered max_entry_bytes are removed first). max_bytes
 * or max_entry_bytes of 0 therefore disables storage. max_entries == 0 or a
 * value above BP_DOCFONTS_HARD_MAX_ENTRIES is capped at the hard maximum.
 * This is the only way to configure limits before the first acquire, and it
 * creates the cache. Returns false only for a NULL doc or allocation failure.
 * Thread-safe; evicted programs held elsewhere remain alive. */
bool bp_docfonts_set_limits(bp_doc *doc, size_t max_bytes, size_t max_entry_bytes,
                            size_t max_entries);

/* Evict every cached entry (counted as evictions). Does not create the cache.
 * References held by active arenas remain valid. Thread-safe. */
void bp_docfonts_trim(bp_doc *doc);

/* Free the cache, its index and its references. Intended for bp_close(), when
 * no other thread is using the document. Does not create a cache; safe to call
 * repeatedly. Programs still referenced elsewhere survive and must be released
 * by their owners. */
void bp_docfonts_destroy(bp_doc *doc);

/* Snapshot counters and limits. Does not create the cache: before first use it
 * reports zero counters, zero usage and the default limits for this document.
 * `out` is zeroed first. Safe concurrently with acquire and trim. */
void bp_docfonts_get_stats(bp_doc *doc, bp_docfonts_stats *out);

#endif /* BP_DOCFONTS_H */
