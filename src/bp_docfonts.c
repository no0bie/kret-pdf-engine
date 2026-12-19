/* SPDX-License-Identifier: AGPL-3.0-only */
/* Lazy, size-bounded, thread-safe document cache of decoded font programs.
 * See bp_docfonts.h for the contract and ownership rules. */
#include "bp_docfonts.h"

#include <stdatomic.h>

/* One immutable decoded program. The cache holds one reference per entry and
 * every arena/font that keeps the bytes holds its own. refs is the only field
 * that changes after construction. */
struct bp_font_program {
    _Atomic size_t refs;
    uint8_t *data;
    size_t len;
    size_t charge;
    int obj_num;
};

/* Entries are kept in LRU order: index 0 is the least recently used, the last
 * entry is the most recently used. The default count is small, so a linear
 * lookup with one move-to-back on a hit is cheaper than a second index. */
typedef struct bp_docfonts_entry {
    int obj_num;
    bp_font_program *program;
} bp_docfonts_entry;

typedef struct bp_docfonts bp_docfonts;

struct bp_docfonts {
    pthread_mutex_t mu;
    bp_docfonts_entry *entries;
    size_t len;
    size_t cap;
    size_t max_bytes;
    size_t max_entry_bytes;
    size_t max_entries;
    size_t bytes;
    size_t payload_bytes;
    size_t peak_bytes;
    size_t peak_entries;
    uint64_t requests;
    uint64_t hits;
    uint64_t misses;
    uint64_t decodes;
    uint64_t decode_failures;
    uint64_t insertions;
    uint64_t evictions;
    uint64_t bypasses;
};

/* struct bp_font_program carries a reference count, buffer pointer, length,
 * charge and object number. The decoded allocation is at least one byte even
 * for an empty stream, hence max(len, 1) in the charge. */
static size_t program_charge(size_t len) {
    size_t payload = len ? len : 1u;
    return sizeof(bp_font_program) + payload;
}

static void docfonts_default_limits(const bp_doc *doc, size_t *max_bytes,
                                    size_t *max_entry_bytes, size_t *max_entries) {
    const size_t mib = 1024u * 1024u;
    size_t budget = doc ? doc->mem_budget_bytes : 0;
    size_t total = 16u * mib;
    size_t entry = 16u * mib;
    if (budget > 0 && budget <= 64u * mib) {
        total = 8u * mib;
        entry = 8u * mib;
    } else if (budget > 256u * mib) {
        total = 32u * mib;
        entry = 16u * mib;
    }
    *max_bytes = total;
    *max_entry_bytes = entry;
    *max_entries = 64u;
}

static bp_font_program *program_new(int obj_num, uint8_t *data, size_t len) {
    if (!data || len > SIZE_MAX - sizeof(bp_font_program)) return NULL;
    bp_font_program *p = (bp_font_program *)malloc(sizeof(*p));
    if (!p) return NULL;
    atomic_init(&p->refs, (size_t)1);
    p->data = data;
    p->len = len;
    p->charge = program_charge(len);
    p->obj_num = obj_num;
    return p;
}

void bp_font_program_retain(bp_font_program *program) {
    if (!program) return;
    atomic_fetch_add_explicit(&program->refs, (size_t)1, memory_order_relaxed);
}

void bp_font_program_release(bp_font_program *program) {
    if (!program) return;
    if (atomic_fetch_sub_explicit(&program->refs, (size_t)1, memory_order_acq_rel) == (size_t)1) {
        free(program->data);
        free(program);
    }
}

const uint8_t *bp_font_program_data(const bp_font_program *program, size_t *len) {
    if (!program) {
        if (len) *len = 0;
        return NULL;
    }
    if (len) *len = program->len;
    return program->data;
}

size_t bp_font_program_size(const bp_font_program *program) {
    return program ? program->len : 0;
}

int bp_font_program_object(const bp_font_program *program) {
    return program ? program->obj_num : 0;
}

/* Lazily create the cache under the document mutex that bp_open* already
 * initialized. The pointer is stable until bp_docfonts_destroy(). */
static bp_docfonts *docfonts_ensure(bp_doc *doc) {
    pthread_mutex_lock(&doc->cache_mu);
    bp_docfonts *c = doc->docfonts;
    if (!c) {
        c = (bp_docfonts *)calloc(1, sizeof(*c));
        if (c && pthread_mutex_init(&c->mu, NULL) != 0) {
            free(c);
            c = NULL;
        }
        if (c) {
            docfonts_default_limits(doc, &c->max_bytes, &c->max_entry_bytes,
                                    &c->max_entries);
            doc->docfonts = c;
        }
    }
    pthread_mutex_unlock(&doc->cache_mu);
    return c;
}

/* All helpers below require c->mu to be held. */
static size_t docfonts_find_locked(const bp_docfonts *c, int obj_num) {
    for (size_t i = 0; i < c->len; i++) {
        if (c->entries[i].obj_num == obj_num) return i;
    }
    return c->len;
}

static void docfonts_touch_locked(bp_docfonts *c, size_t idx) {
    if (idx + 1 >= c->len) return;
    bp_docfonts_entry e = c->entries[idx];
    memmove(&c->entries[idx], &c->entries[idx + 1],
            (c->len - idx - 1) * sizeof(c->entries[0]));
    c->entries[c->len - 1] = e;
}

/* Remove one entry and drop the cache's reference. The caller must already
 * hold its own reference if it still needs the bytes afterwards. */
static void docfonts_remove_locked(bp_docfonts *c, size_t idx) {
    bp_font_program *p = c->entries[idx].program;
    c->bytes -= p->charge;
    c->payload_bytes -= p->len;
    if (idx + 1 < c->len) {
        memmove(&c->entries[idx], &c->entries[idx + 1],
                (c->len - idx - 1) * sizeof(c->entries[0]));
    }
    c->len--;
    c->evictions++;
    /* Release while holding the cache lock. If no arena holds the program
     * this frees it immediately; an arena reference keeps it alive. */
    bp_font_program_release(p);
}

static void docfonts_clear_locked(bp_docfonts *c) {
    for (size_t i = 0; i < c->len; i++) bp_font_program_release(c->entries[i].program);
    c->evictions += (uint64_t)c->len;
    c->len = 0;
    c->bytes = 0;
    c->payload_bytes = 0;
}

/* Drop entries that violate a lowered per-entry limit, then evict the least
 * recently used entries until the total byte and count limits hold. */
static void docfonts_apply_limits_locked(bp_docfonts *c) {
    size_t i = 0;
    while (i < c->len) {
        if (c->entries[i].program->charge > c->max_entry_bytes) docfonts_remove_locked(c, i);
        else i++;
    }
    while (c->len > 0 && (c->len > c->max_entries || c->bytes > c->max_bytes)) {
        docfonts_remove_locked(c, 0);
    }
}

bp_font_program *bp_docfonts_program_acquire(bp_doc *doc, bp_arena *arena,
                                             const bp_val *stream, bool *from_cache) {
    if (from_cache) *from_cache = false;
    if (!doc || !arena || !stream || stream->type != BP_VAL_STREAM) return NULL;
    int obj_num = stream->u.stream.obj_num;
    if (obj_num <= 0) return NULL; /* only indirect stream objects are keys */

    /* If even the cache object cannot be allocated, decoding still proceeds:
     * the caller receives an uncached, normally referenced program. */
    bp_docfonts *c = docfonts_ensure(doc);

    if (c) {
        pthread_mutex_lock(&c->mu);
        c->requests++;
        size_t idx = docfonts_find_locked(c, obj_num);
        if (idx < c->len) {
            bp_font_program *p = c->entries[idx].program;
            bp_font_program_retain(p);
            docfonts_touch_locked(c, idx);
            c->hits++;
            pthread_mutex_unlock(&c->mu);
            if (from_cache) *from_cache = true;
            return p;
        }
        c->misses++;
        pthread_mutex_unlock(&c->mu);
    }

    /* Do not hand an unbounded input to bp_decode_stream. The raw length bound
     * mirrors the decoded bound and the historical font limit. */
    if (stream->u.stream.data_len > BP_DOCFONTS_MAX_PROGRAM_BYTES) {
        if (c) {
            pthread_mutex_lock(&c->mu);
            c->decode_failures++;
            pthread_mutex_unlock(&c->mu);
        }
        return NULL;
    }

    size_t n = 0;
    uint8_t *decoded = bp_decode_stream(doc, arena, stream, &n);
    if (!decoded) {
        if (c) {
            pthread_mutex_lock(&c->mu);
            c->decode_failures++;
            pthread_mutex_unlock(&c->mu);
        }
        return NULL;
    }
    if (n > BP_DOCFONTS_MAX_PROGRAM_BYTES || n > SIZE_MAX - sizeof(bp_font_program)) {
        free(decoded);
        if (c) {
            pthread_mutex_lock(&c->mu);
            c->decode_failures++;
            pthread_mutex_unlock(&c->mu);
        }
        return NULL;
    }

    /* program_new takes ownership of the decoder's buffer. No second copy of
     * the font program is made. */
    bp_font_program *p = program_new(obj_num, decoded, n);
    if (!p) {
        free(decoded);
        if (c) {
            pthread_mutex_lock(&c->mu);
            c->decode_failures++;
            pthread_mutex_unlock(&c->mu);
        }
        return NULL;
    }
    if (!c) return p;

    pthread_mutex_lock(&c->mu);
    /* Another thread may have inserted this object while this call decoded
     * without the lock. Keep the existing immutable program and discard the
     * duplicate decode rather than replacing a pointer arenas may already use. */
    size_t idx = docfonts_find_locked(c, obj_num);
    if (idx < c->len) {
        bp_font_program *existing = c->entries[idx].program;
        bp_font_program_retain(existing);
        docfonts_touch_locked(c, idx);
        c->decodes++;
        pthread_mutex_unlock(&c->mu);
        bp_font_program_release(p);
        if (from_cache) *from_cache = true;
        return existing;
    }

    /* p owns one caller reference. It can be stored only if its full charge
     * fits an empty cache; otherwise return it uncached. */
    if (p->charge > c->max_entry_bytes || p->charge > c->max_bytes || c->max_entries == 0) {
        c->decodes++;
        c->bypasses++;
        pthread_mutex_unlock(&c->mu);
        return p;
    }

    /* Evict LRU entries until p fits. The subtraction is safe because
     * p->charge <= max_bytes was checked above. */
    while (c->len > 0 && (c->len >= c->max_entries ||
                          c->bytes > c->max_bytes - p->charge)) {
        docfonts_remove_locked(c, 0);
    }

    if (c->len >= c->cap && c->cap < c->max_entries) {
        size_t ncap = c->cap ? c->cap * 2u : 8u;
        if (ncap > c->max_entries) ncap = c->max_entries;
        if (ncap <= c->cap) {
            /* Cannot grow the index (should not happen after eviction). */
            c->decodes++;
            c->bypasses++;
            pthread_mutex_unlock(&c->mu);
            return p;
        }
        bp_docfonts_entry *ne = (bp_docfonts_entry *)realloc(
            c->entries, ncap * sizeof(*ne));
        if (!ne) {
            c->decodes++;
            c->bypasses++;
            pthread_mutex_unlock(&c->mu);
            return p;
        }
        c->entries = ne;
        c->cap = ncap;
    }

    /* One reference for the caller (already owned by p) and one for the cache. */
    bp_font_program_retain(p);
    c->entries[c->len].obj_num = obj_num;
    c->entries[c->len].program = p;
    c->len++;
    c->bytes += p->charge;
    c->payload_bytes += p->len;
    c->insertions++;
    c->decodes++;
    if (c->bytes > c->peak_bytes) c->peak_bytes = c->bytes;
    if (c->len > c->peak_entries) c->peak_entries = c->len;
    pthread_mutex_unlock(&c->mu);
    return p;
}

bool bp_docfonts_set_limits(bp_doc *doc, size_t max_bytes, size_t max_entry_bytes,
                            size_t max_entries) {
    if (!doc) return false;
    if (max_entries == 0 || max_entries > BP_DOCFONTS_HARD_MAX_ENTRIES) {
        max_entries = BP_DOCFONTS_HARD_MAX_ENTRIES;
    }
    bp_docfonts *c = docfonts_ensure(doc);
    if (!c) return false;
    pthread_mutex_lock(&c->mu);
    c->max_bytes = max_bytes;
    c->max_entry_bytes = max_entry_bytes;
    c->max_entries = max_entries;
    docfonts_apply_limits_locked(c);
    pthread_mutex_unlock(&c->mu);
    return true;
}

void bp_docfonts_trim(bp_doc *doc) {
    if (!doc) return;
    pthread_mutex_lock(&doc->cache_mu);
    bp_docfonts *c = doc->docfonts;
    if (c) {
        pthread_mutex_lock(&c->mu);
        docfonts_clear_locked(c);
        pthread_mutex_unlock(&c->mu);
    }
    pthread_mutex_unlock(&doc->cache_mu);
}

void bp_docfonts_destroy(bp_doc *doc) {
    if (!doc || !doc->docfonts) return;
    /* bp_close() is not concurrent with document users. Checking before the
     * lock also keeps an early bp_close() on a partially opened bp_doc safe,
     * where cache_mu may not have been initialized yet and docfonts is NULL. */
    pthread_mutex_lock(&doc->cache_mu);
    bp_docfonts *c = doc->docfonts;
    doc->docfonts = NULL;
    if (c) {
        pthread_mutex_lock(&c->mu);
        docfonts_clear_locked(c);
        pthread_mutex_unlock(&c->mu);
        pthread_mutex_destroy(&c->mu);
        free(c->entries);
        free(c);
    }
    pthread_mutex_unlock(&doc->cache_mu);
}

void bp_docfonts_get_stats(bp_doc *doc, bp_docfonts_stats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!doc) return;

    pthread_mutex_lock(&doc->cache_mu);
    bp_docfonts *c = doc->docfonts;
    if (!c) {
        /* Report what the first acquire would use without creating anything. */
        docfonts_default_limits(doc, &out->max_bytes, &out->max_entry_bytes,
                                &out->max_entries);
        pthread_mutex_unlock(&doc->cache_mu);
        return;
    }
    pthread_mutex_lock(&c->mu);
    out->requests = c->requests;
    out->hits = c->hits;
    out->misses = c->misses;
    out->decodes = c->decodes;
    out->decode_failures = c->decode_failures;
    out->insertions = c->insertions;
    out->evictions = c->evictions;
    out->bypasses = c->bypasses;
    out->entries = c->len;
    out->bytes = c->bytes;
    out->peak_bytes = c->peak_bytes;
    out->peak_entries = c->peak_entries;
    out->payload_bytes = c->payload_bytes;
    out->max_bytes = c->max_bytes;
    out->max_entry_bytes = c->max_entry_bytes;
    out->max_entries = c->max_entries;
    pthread_mutex_unlock(&c->mu);
    pthread_mutex_unlock(&doc->cache_mu);
}
