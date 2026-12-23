/* SPDX-License-Identifier: AGPL-3.0-only */
/* Bounded, reusable per-document page display list.  See bp_dlist.h for the
 * admission protocol, bounds and ownership contract.
 *
 * The builder below is a strict, one-pass parser for the vector and text
 * subset of the PDF content-stream language.  It never tries to recover from
 * unusual syntax: the first unsupported operator, delimiter, operand shape or
 * malformed token rejects the whole page, and the renderer keeps using the
 * normal content-stream path for it.  After a successful parse the page is a
 * compact command array plus numeric, byte and TJ-element pools, all in page
 * space; replay does not depend on resolution, viewport or rotation. */
#include "bp_dlist.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* Engine operator encoding: 1..3 ASCII bytes, least significant first. */
#define DL_OP1(a)       ((uint32_t)(uint8_t)(a))
#define DL_OP2(a, b)    ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8))
#define DL_OP3(a, b, c) ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
                         ((uint32_t)(uint8_t)(c) << 16))

#define DL_MAX_OPERANDS 24
#define DL_MAX_DASH     16
#define DL_SEEN_SLOTS   64

enum {
    DL_BUILD_OK = 0,
    DL_BUILD_UNSUPPORTED = 1,
    DL_BUILD_TOO_LARGE = 2,
    DL_BUILD_NOMEM = 3
};

/* ==================== Page and Cache Objects ==================== */

struct bp_dlist_page {
    _Atomic uint32_t refs;
    int page_idx;
    size_t bytes;          /* retained bytes counted against the cache budget */
    bp_dlist_cmd *cmds;
    size_t n_cmds;
    double *nums;
    size_t n_nums;
    uint8_t *strs;
    size_t n_strs;
    bp_dlist_tj_elem *tjs;
    size_t n_tjs;
};

typedef struct bp_dlist_entry {
    int page_idx;
    bp_dlist_page *page;   /* NULL for a negative (rejected) marker */
    size_t charge;         /* positive entries: page bytes + this header */
    struct bp_dlist_entry *prev, *next; /* most recently used at head */
} bp_dlist_entry;

struct bp_dlist {
    pthread_mutex_t mu;
    bp_dlist_entry *head, *tail;
    size_t n_pos;
    size_t n_neg;
    size_t charged;
    size_t budget;
    int seen[DL_SEEN_SLOTS];
    uint8_t seen_valid[DL_SEEN_SLOTS];
    bp_dlist_stats stats;
};

size_t bp_dlist_budget(size_t doc_mem_budget_bytes) {
    const size_t mib = (size_t)1024u * 1024u;
    if (doc_mem_budget_bytes == 0) return 32u * mib;
    if (doc_mem_budget_bytes < 192u * mib) return 0;
    if (doc_mem_budget_bytes < 512u * mib) return 16u * mib;
    if (doc_mem_budget_bytes < 2048u * mib) return 32u * mib;
    return 64u * mib;
}

size_t bp_dlist_max_page_bytes(size_t budget_bytes) {
    size_t half = budget_bytes / 2u;
    if (half > (size_t)BP_DLIST_MAX_PAGE_CAP) half = (size_t)BP_DLIST_MAX_PAGE_CAP;
    return half;
}

bp_dlist *bp_dlist_create(size_t budget_bytes) {
    if (budget_bytes == 0) return NULL;
    bp_dlist *dl = (bp_dlist *)calloc(1, sizeof(*dl));
    if (!dl) return NULL;
    if (pthread_mutex_init(&dl->mu, NULL) != 0) {
        free(dl);
        return NULL;
    }
    dl->budget = budget_bytes;
    return dl;
}

static void dl_page_free(bp_dlist_page *page) {
    if (!page) return;
    free(page->cmds);
    free(page->nums);
    free(page->strs);
    free(page->tjs);
    free(page);
}

void bp_dlist_page_release(bp_dlist_page *page) {
    if (!page) return;
    if (atomic_fetch_sub_explicit(&page->refs, 1u, memory_order_release) == 1u) {
        atomic_thread_fence(memory_order_acquire);
        dl_page_free(page);
    }
}

static void dl_link_head(bp_dlist *dl, bp_dlist_entry *e) {
    e->prev = NULL;
    e->next = dl->head;
    if (dl->head) dl->head->prev = e;
    dl->head = e;
    if (!dl->tail) dl->tail = e;
}

static void dl_unlink(bp_dlist *dl, bp_dlist_entry *e) {
    if (e->prev) e->prev->next = e->next;
    else dl->head = e->next;
    if (e->next) e->next->prev = e->prev;
    else dl->tail = e->prev;
    e->prev = e->next = NULL;
}

static void dl_touch(bp_dlist *dl, bp_dlist_entry *e) {
    if (dl->head == e) return;
    dl_unlink(dl, e);
    dl_link_head(dl, e);
}

/* Remove an entry from the cache and drop the cache's reference to its page.
 * A page still pinned by a replayer stays alive until that replayer releases
 * it.  dl->mu must be held. */
static void dl_drop_entry(bp_dlist *dl, bp_dlist_entry *e) {
    dl_unlink(dl, e);
    if (e->page) {
        dl->n_pos--;
        dl->charged -= e->charge;
        bp_dlist_page_release(e->page);
    } else {
        dl->n_neg--;
    }
    free(e);
}

static bp_dlist_entry *dl_tail_positive(bp_dlist *dl) {
    for (bp_dlist_entry *e = dl->tail; e; e = e->prev) {
        if (e->page) return e;
    }
    return NULL;
}

static bp_dlist_entry *dl_tail_negative(bp_dlist *dl) {
    for (bp_dlist_entry *e = dl->tail; e; e = e->prev) {
        if (!e->page) return e;
    }
    return NULL;
}

/* Remember that page_idx is not display-list material.  Does nothing when a
 * positive entry already exists (a concurrent admission may have won). */
static void dl_add_negative(bp_dlist *dl, int page_idx) {
    for (bp_dlist_entry *e = dl->head; e; e = e->next) {
        if (e->page_idx == page_idx) {
            if (e->page) return;
            dl_touch(dl, e);
            return;
        }
    }
    while (dl->n_neg >= (size_t)BP_DLIST_MAX_REJECTED) {
        bp_dlist_entry *victim = dl_tail_negative(dl);
        if (!victim) break;
        dl_drop_entry(dl, victim);
    }
    bp_dlist_entry *e = (bp_dlist_entry *)calloc(1, sizeof(*e));
    if (!e) return; /* marker is only an optimization; fallback still works */
    e->page_idx = page_idx;
    dl_link_head(dl, e);
    dl->n_neg++;
}

static unsigned dl_seen_slot(int page_idx) {
    uint32_t x = (uint32_t)page_idx;
    x *= 2654435761u;
    x ^= x >> 16;
    return (unsigned)(x & (DL_SEEN_SLOTS - 1u));
}

void bp_dlist_trim(bp_dlist *dl) {
    if (!dl) return;
    pthread_mutex_lock(&dl->mu);
    while (dl->head) dl_drop_entry(dl, dl->head);
    memset(dl->seen_valid, 0, sizeof(dl->seen_valid));
    dl->stats.trims++;
    pthread_mutex_unlock(&dl->mu);
}

void bp_dlist_destroy(bp_dlist *dl) {
    if (!dl) return;
    /* No call may be in flight; release every cache reference directly. */
    bp_dlist_entry *e = dl->head;
    while (e) {
        bp_dlist_entry *next = e->next;
        if (e->page) bp_dlist_page_release(e->page);
        free(e);
        e = next;
    }
    pthread_mutex_destroy(&dl->mu);
    free(dl);
}

static bp_dlist *dl_slot_load(bp_dlist **slot) {
#if defined(__GNUC__) || defined(__clang__)
    return __atomic_load_n(slot, __ATOMIC_ACQUIRE);
#else
    return *slot;
#endif
}

bp_dlist *bp_dlist_slot_acquire(bp_dlist **slot, size_t doc_mem_budget_bytes) {
    if (!slot) return NULL;
    bp_dlist *dl = dl_slot_load(slot);
    if (dl) return dl;
    size_t budget = bp_dlist_budget(doc_mem_budget_bytes);
    if (budget == 0) return NULL;
    bp_dlist *fresh = bp_dlist_create(budget);
    if (!fresh) return NULL;
#if defined(__GNUC__) || defined(__clang__)
    bp_dlist *expected = NULL;
    if (__atomic_compare_exchange_n(slot, &expected, fresh, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    bp_dlist_destroy(fresh); /* another render installed the winner */
    return expected;
#else
    if (*slot) {
        bp_dlist_destroy(fresh);
        return *slot;
    }
    *slot = fresh;
    return fresh;
#endif
}

void bp_dlist_trim_slot(bp_dlist **slot) {
    if (!slot) return;
    bp_dlist *dl = dl_slot_load(slot);
    if (dl) bp_dlist_trim(dl);
}

void bp_dlist_destroy_slot(bp_dlist **slot) {
    if (!slot) return;
#if defined(__GNUC__) || defined(__clang__)
    bp_dlist *dl = __atomic_exchange_n(slot, NULL, __ATOMIC_ACQ_REL);
#else
    bp_dlist *dl = *slot;
    *slot = NULL;
#endif
    bp_dlist_destroy(dl);
}

void bp_dlist_get_stats(const bp_dlist *dl, bp_dlist_stats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!dl) return;
    bp_dlist *m = (bp_dlist *)dl; /* statistics snapshot locks the mutex */
    pthread_mutex_lock(&m->mu);
    *out = m->stats;
    out->budget_bytes = m->budget;
    out->charged_bytes = m->charged;
    out->entries = m->n_pos;
    out->rejected = m->n_neg;
    pthread_mutex_unlock(&m->mu);
}

int bp_dlist_prepare(bp_dlist *dl, int page_idx, bp_dlist_page **out_page) {
    if (out_page) *out_page = NULL;
    if (!dl || !out_page || page_idx < 0) return BP_DLIST_DISABLED;
    bp_dlist *m = dl;
    pthread_mutex_lock(&m->mu);
    for (bp_dlist_entry *e = m->head; e; e = e->next) {
        if (e->page_idx != page_idx) continue;
        if (e->page) {
            atomic_fetch_add_explicit(&e->page->refs, 1u, memory_order_relaxed);
            dl_touch(m, e);
            m->stats.hits++;
            *out_page = e->page;
            pthread_mutex_unlock(&m->mu);
            return BP_DLIST_REPLAY;
        }
        dl_touch(m, e);
        m->stats.misses++;
        m->stats.rejected_hits++;
        pthread_mutex_unlock(&m->mu);
        return BP_DLIST_REJECTED;
    }
    m->stats.misses++;
    unsigned slot = dl_seen_slot(page_idx);
    int result;
    if (m->seen_valid[slot] && m->seen[slot] == page_idx) {
        m->stats.admit_requests++;
        result = BP_DLIST_ADMIT;
    } else {
        m->seen[slot] = page_idx;
        m->seen_valid[slot] = 1;
        m->stats.first_seen++;
        result = BP_DLIST_FIRST;
    }
    pthread_mutex_unlock(&m->mu);
    return result;
}

/* ==================== Display List Builder ==================== */

typedef enum {
    DL_O_NUM = 0,   /* one number */
    DL_O_NAME,      /* decoded name bytes at strs[off..off+len) */
    DL_O_STR,       /* decoded string bytes at strs[off..off+len) */
    DL_O_ARR_NUM,   /* numeric-only array: arr[0..arr_n) */
    DL_O_ARR_TJ,    /* mixed TJ array: tjs[off..off+len) */
    DL_O_OTHER      /* arbitrary operand shape, only legal inside BX...EX */
} dl_op_kind;

typedef struct dl_operand {
    uint8_t kind;
    uint8_t arr_n;
    double num;
    uint32_t off, len;
    double arr[DL_MAX_DASH];
} dl_operand;

typedef struct bp_dlist_builder {
    const uint8_t *p, *end;
    uint64_t limit;          /* ceiling for command/argument/pool bytes */
    int err;                 /* DL_BUILD_* */
    bp_dlist_cmd *cmds;
    size_t n_cmds, cap_cmds;
    double *nums;
    size_t n_nums, cap_nums;
    uint8_t *strs;
    size_t n_strs, cap_strs;
    bp_dlist_tj_elem *tjs;
    size_t n_tjs, cap_tjs;
    dl_operand ops[DL_MAX_OPERANDS];
    int n_ops;
    int compat_depth;        /* nesting depth of BX...EX compatibility sections */
    bool ops_overflow;       /* more than DL_MAX_OPERANDS operands seen in a section */
    bool op_staged;          /* the current operand run may have added pool bytes */
    int skip_depth;          /* recursion guard while skipping arbitrary operands */
    size_t opn0, ops0, opt0; /* pool positions at the start of the operand run */
} bp_dlist_builder;

static bool dl_is_ws(uint8_t c) {
    return c == 0x00u || c == 0x09u || c == 0x0Au || c == 0x0Cu || c == 0x0Du || c == 0x20u;
}

static bool dl_is_delim(uint8_t c) {
    switch (c) {
    case '(': case ')': case '<': case '>': case '[': case ']':
    case '{': case '}': case '/': case '%':
        return true;
    default:
        return false;
    }
}

static bool dl_is_stop(uint8_t c) { return dl_is_ws(c) || dl_is_delim(c); }

static bool dl_is_digit(uint8_t c) { return (unsigned)(c - '0') < 10u; }

static int dl_hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    return -1;
}

/* Exact byte accounting for everything already committed to the pools. */
static uint64_t dl_builder_used(const bp_dlist_builder *b) {
    return (uint64_t)b->n_cmds * sizeof(bp_dlist_cmd) +
           (uint64_t)b->n_nums * sizeof(double) +
           (uint64_t)b->n_strs +
           (uint64_t)b->n_tjs * sizeof(bp_dlist_tj_elem);
}

static bool dl_builder_room(bp_dlist_builder *b, size_t add_cmds, size_t add_nums,
                            size_t add_strs, size_t add_tjs) {
    if (b->err) return false;
    uint64_t add = (uint64_t)add_cmds * sizeof(bp_dlist_cmd) +
                   (uint64_t)add_nums * sizeof(double) +
                   (uint64_t)add_strs +
                   (uint64_t)add_tjs * sizeof(bp_dlist_tj_elem);
    uint64_t used = dl_builder_used(b);
    if (add > b->limit || used > b->limit - add) {
        b->err = DL_BUILD_TOO_LARGE;
        return false;
    }
    return true;
}

/* Grow *ptr to hold at least `need` elements.  The final array is shrunk to
 * exact size before admission, so geometric growth here only affects the
 * transient build allocation. */
static bool dl_grow(void **ptr, size_t *cap, size_t need, size_t elem, size_t min_cap) {
    if (need <= *cap) return true;
    size_t ncap = *cap ? *cap : min_cap;
    while (ncap < need) {
        size_t step = ncap >> 1;
        if (step < 64u) step = 64u;
        if (ncap > SIZE_MAX - step) {
            ncap = need;
            break;
        }
        ncap += step;
    }
    if (ncap > SIZE_MAX / elem) {
        ncap = need;
        if (ncap > SIZE_MAX / elem) return false;
    }
    void *np = realloc(*ptr, ncap * elem);
    if (!np) return false;
    *ptr = np;
    *cap = ncap;
    return true;
}

static bool dl_push_num(bp_dlist_builder *b, double v) {
    if (!dl_builder_room(b, 0, 1, 0, 0)) return false;
    if (!dl_grow((void **)&b->nums, &b->cap_nums, b->n_nums + 1u, sizeof(double), 256u)) {
        b->err = DL_BUILD_NOMEM;
        return false;
    }
    b->nums[b->n_nums++] = v;
    return true;
}

static bool dl_push_byte(bp_dlist_builder *b, uint8_t ch) {
    if (!dl_builder_room(b, 0, 0, 1, 0)) return false;
    if (!dl_grow((void **)&b->strs, &b->cap_strs, b->n_strs + 1u, 1u, 512u)) {
        b->err = DL_BUILD_NOMEM;
        return false;
    }
    b->strs[b->n_strs++] = ch;
    return true;
}

static bool dl_push_tj(bp_dlist_builder *b, double num, uint32_t off, uint32_t len_flag) {
    if (!dl_builder_room(b, 0, 0, 0, 1)) return false;
    if (!dl_grow((void **)&b->tjs, &b->cap_tjs, b->n_tjs + 1u, sizeof(bp_dlist_tj_elem), 64u)) {
        b->err = DL_BUILD_NOMEM;
        return false;
    }
    bp_dlist_tj_elem *e = &b->tjs[b->n_tjs++];
    e->num = num;
    e->str_off = off;
    e->str_len_flag = len_flag;
    return true;
}

static bp_dlist_cmd *dl_push_cmd(bp_dlist_builder *b) {
    if (!dl_builder_room(b, 1, 0, 0, 0)) return NULL;
    if (!dl_grow((void **)&b->cmds, &b->cap_cmds, b->n_cmds + 1u, sizeof(bp_dlist_cmd), 256u)) {
        b->err = DL_BUILD_NOMEM;
        return NULL;
    }
    bp_dlist_cmd *c = &b->cmds[b->n_cmds++];
    memset(c, 0, sizeof(*c));
    return c;
}

static void dl_operand_begin(bp_dlist_builder *b) {
    if (b->n_ops == 0 && !b->ops_overflow) {
        b->opn0 = b->n_nums;
        b->ops0 = b->n_strs;
        b->opt0 = b->n_tjs;
        b->op_staged = true;
    }
}

static dl_operand *dl_new_operand(bp_dlist_builder *b) {
    if (b->n_ops >= DL_MAX_OPERANDS) {
        /* Inside a compatibility section the whole operand run may belong to
         * an unknown operator and be discarded, so do not reject it yet. */
        if (b->compat_depth > 0) {
            b->ops_overflow = true;
            return &b->ops[DL_MAX_OPERANDS - 1];
        }
        b->err = DL_BUILD_UNSUPPORTED;
        return NULL;
    }
    dl_operand *op = &b->ops[b->n_ops++];
    op->kind = DL_O_NUM;
    op->arr_n = 0;
    op->num = 0.0;
    op->off = op->len = 0;
    return op;
}

static bool dl_push_num_operand(bp_dlist_builder *b, double v) {
    dl_operand *op = dl_new_operand(b);
    if (!op) return false;
    op->kind = DL_O_NUM;
    op->num = v;
    return true;
}

static void dl_skip_ws(bp_dlist_builder *b) {
    for (;;) {
        while (b->p < b->end && dl_is_ws(*b->p)) b->p++;
        if (b->p < b->end && *b->p == '%') {
            while (b->p < b->end && *b->p != '\n' && *b->p != '\r') b->p++;
            continue;
        }
        break;
    }
}

/* Number conversion matching the renderer's fast interpreter and parallel
 * binary parser, which is where pages normally take their operands.  For a
 * plain decimal with 15 or fewer mantissa digits both build a uint64 mantissa
 * and multiply it by inv_pow10; with more digits both keep the integer and
 * fraction parts separate.  They agree bit for bit there.  Numbers the fast
 * paths cannot take (exponents, more than 18 integer or fraction digits) fall
 * back to the streaming tokenizer in the renderer, so use its conversion
 * (integer accumulation with overflow, fraction capped at 18 digits, then
 * pow(10, exponent)).  Mixing the two formulas was what changed a glyph edge
 * pixel on a real manual page. */
/* Two-step multiply/add helpers: the streaming tokenizer's conversion is
 * specified as separately rounded operations.  A fused multiply-add (which
 * compilers may contract x * 10.0 + d into) changes the low bits, so the
 * rounded product is forced through a volatile before the addition. */
static double dl_add_rounded_mul(double addend, double factor, double scale) {
    volatile double prod = factor * scale;
    return addend + prod;
}

static double dl_mul10_add_digit(double v, double digit) {
    return dl_add_rounded_mul(digit, v, 10.0);
}

static bool dl_parse_number(bp_dlist_builder *b, double *out) {
    static const double inv_pow10[19] = {
        1.0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7, 1e-8, 1e-9,
        1e-10, 1e-11, 1e-12, 1e-13, 1e-14, 1e-15, 1e-16, 1e-17, 1e-18
    };
    static const uint64_t pow10_u64[16] = {
        1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL,
        100000000ULL, 1000000000ULL, 10000000000ULL, 100000000000ULL,
        1000000000000ULL, 10000000000000ULL, 100000000000000ULL, 1000000000000000ULL
    };
    const uint8_t *p = b->p, *end = b->end, *q = p;
    bool neg = false;
    if (*q == '-') { neg = true; q++; }
    else if (*q == '+') q++;

    uint64_t int_part = 0;
    int digits = 0;
    double slow_val = 0.0;
    bool overflow = false;
    bool has_digit = false;

    while (q < end && dl_is_digit(*q)) {
        has_digit = true;
        if (digits < 18) {
            int_part = int_part * 10u + (uint64_t)(*q - '0');
            digits++;
        } else {
            if (!overflow) {
                slow_val = (double)int_part;
                overflow = true;
            }
            slow_val = dl_mul10_add_digit(slow_val, (double)(*q - '0'));
        }
        q++;
    }
    if (!overflow) slow_val = (double)int_part;

    uint64_t frac_int = 0;
    int frac_digits = 0;      /* digits consumed up to the 18th; more => slow */
    bool frac_long = false;
    if (q < end && *q == '.') {
        q++;
        while (q < end && dl_is_digit(*q)) {
            has_digit = true;
            if (frac_digits < 18) {
                frac_int = frac_int * 10u + (uint64_t)(*q - '0');
                frac_digits++;
            } else {
                frac_long = true;
            }
            q++;
        }
        if (frac_int != 0) {
            slow_val = dl_add_rounded_mul(slow_val, (double)frac_int, inv_pow10[frac_digits]);
        }
    }
    if (!has_digit) return false;

    bool has_exp = false;
    int expv = 0;
    if (q < end && (*q == 'e' || *q == 'E')) {
        const uint8_t *ep = q + 1;
        bool eneg = false;
        if (ep < end && *ep == '-') { eneg = true; ep++; }
        else if (ep < end && *ep == '+') ep++;
        if (ep < end && dl_is_digit(*ep)) {
            while (ep < end && dl_is_digit(*ep)) {
                if (expv < 400) expv = expv * 10 + (int)(*ep - '0');
                ep++;
            }
            q = ep;
            if (eneg) expv = -expv;
            has_exp = true;
        }
    }
    if (q != end && !dl_is_stop(*q)) return false;

    double val;
    if (has_exp || overflow || frac_long) {
        /* Streaming-tokenizer fallback: same operations as its conversion. */
        val = slow_val;
        if (has_exp) val *= pow(10.0, (double)expv);
    } else if (digits + frac_digits <= 15) {
        /* Fast paths: one uint64 mantissa times the inverse power of ten. */
        uint64_t mant = int_part * pow10_u64[frac_digits] + frac_int;
        val = (double)mant * inv_pow10[frac_digits];
    } else {
        /* Fast paths with more than 15 mantissa digits: parts stay separate. */
        val = dl_add_rounded_mul((double)int_part, (double)frac_int, inv_pow10[frac_digits]);
    }
    b->p = q;
    *out = neg ? -val : val;
    return true;
}

/* /Name with #xx escapes decoded. */
static bool dl_parse_name(bp_dlist_builder *b, uint32_t *off, uint32_t *len) {
    b->p++; /* '/' */
    uint32_t start = (uint32_t)b->n_strs;
    while (b->p < b->end && !dl_is_stop(*b->p)) {
        uint8_t ch = *b->p++;
        if (ch == '#' && b->p + 1u < b->end) {
            int h1 = dl_hex_val(b->p[0]);
            int h2 = dl_hex_val(b->p[1]);
            if (h1 >= 0 && h2 >= 0) {
                ch = (uint8_t)((h1 << 4) | h2);
                b->p += 2;
            }
        }
        if (!dl_push_byte(b, ch)) return false;
    }
    *off = start;
    *len = (uint32_t)(b->n_strs - start);
    return true;
}

/* Literal string (...) with nested parentheses, escapes, octal and EOL
 * normalisation, matching the renderer's tokenizer byte for byte. */
static bool dl_parse_literal(bp_dlist_builder *b, uint32_t *off, uint32_t *len) {
    b->p++; /* '(' */
    uint32_t start = (uint32_t)b->n_strs;
    int depth = 1;
    while (depth > 0) {
        if (b->p >= b->end) {
            if (!b->err) b->err = DL_BUILD_UNSUPPORTED;
            return false;
        }
        uint8_t ch = *b->p++;
        if (ch == '(') {
            depth++;
            if (!dl_push_byte(b, ch)) return false;
        } else if (ch == ')') {
            depth--;
            if (depth > 0 && !dl_push_byte(b, ch)) return false;
        } else if (ch == '\\') {
            if (b->p >= b->end) {
                if (!b->err) b->err = DL_BUILD_UNSUPPORTED;
                return false;
            }
            uint8_t esc = *b->p++;
            if (esc == 'n') { if (!dl_push_byte(b, (uint8_t)'\n')) return false; }
            else if (esc == 'r') { if (!dl_push_byte(b, (uint8_t)'\r')) return false; }
            else if (esc == 't') { if (!dl_push_byte(b, (uint8_t)'\t')) return false; }
            else if (esc == 'b') { if (!dl_push_byte(b, (uint8_t)'\b')) return false; }
            else if (esc == 'f') { if (!dl_push_byte(b, (uint8_t)'\f')) return false; }
            else if (esc == '\r') {
                if (b->p < b->end && *b->p == '\n') b->p++;
            } else if (esc == '\n') {
                /* line continuation */
            } else if (esc >= '0' && esc <= '7') {
                int oct = esc - '0';
                if (b->p < b->end && *b->p >= '0' && *b->p <= '7') {
                    oct = (oct << 3) | (*b->p++ - '0');
                    if (b->p < b->end && *b->p >= '0' && *b->p <= '7') {
                        oct = (oct << 3) | (*b->p++ - '0');
                    }
                }
                if (!dl_push_byte(b, (uint8_t)oct)) return false;
            } else {
                if (!dl_push_byte(b, esc)) return false;
            }
        } else if (ch == '\r') {
            if (!dl_push_byte(b, (uint8_t)'\n')) return false;
            if (b->p < b->end && *b->p == '\n') b->p++;
        } else {
            if (!dl_push_byte(b, ch)) return false;
        }
    }
    *off = start;
    *len = (uint32_t)(b->n_strs - start);
    return true;
}

/* Hex string <...>, whitespace ignored, odd final nibble padded with zero. */
static bool dl_parse_hex(bp_dlist_builder *b, uint32_t *off, uint32_t *len) {
    b->p++; /* '<' */
    uint32_t start = (uint32_t)b->n_strs;
    int hi = -1;
    bool closed = false;
    while (b->p < b->end) {
        uint8_t ch = *b->p++;
        if (ch == '>') { closed = true; break; }
        int hv = dl_hex_val(ch);
        if (hv < 0) continue;
        if (hi < 0) hi = hv;
        else {
            if (!dl_push_byte(b, (uint8_t)((hi << 4) | hv))) return false;
            hi = -1;
        }
    }
    if (!closed) {
        if (!b->err) b->err = DL_BUILD_UNSUPPORTED;
        return false;
    }
    if (hi >= 0 && !dl_push_byte(b, (uint8_t)(hi << 4))) return false;
    *off = start;
    *len = (uint32_t)(b->n_strs - start);
    return true;
}

/* ==================== Compatibility-Section Operand Skipper ==================== */

/* Inside BX...EX an unknown operator may carry operands of any PDF type,
 * including dictionaries, nested arrays, booleans and null.  These helpers
 * consume such an operand without allocating from the command pools: only
 * balanced delimiters and the lexical extent of strings, comments and names
 * matter.  Recursion is bounded; a pathologically nested operand simply
 * makes the page unsupported and the streaming interpreter renders it. */
#define DL_MAX_SKIP_DEPTH 128

static bool dl_skip_literal(bp_dlist_builder *b) {
    b->p++; /* '(' */
    int depth = 1;
    while (depth > 0) {
        if (b->p >= b->end) {
            if (!b->err) b->err = DL_BUILD_UNSUPPORTED;
            return false;
        }
        uint8_t ch = *b->p++;
        if (ch == '\\') {
            if (b->p >= b->end) {
                if (!b->err) b->err = DL_BUILD_UNSUPPORTED;
                return false;
            }
            b->p++;
        } else if (ch == '(') {
            depth++;
        } else if (ch == ')') {
            depth--;
        }
    }
    return true;
}

static bool dl_skip_hex(bp_dlist_builder *b) {
    b->p++; /* '<' */
    while (b->p < b->end) {
        if (*b->p++ == '>') return true;
    }
    if (!b->err) b->err = DL_BUILD_UNSUPPORTED;
    return false;
}

static bool dl_skip_name(bp_dlist_builder *b) {
    b->p++; /* '/' */
    while (b->p < b->end && !dl_is_stop(*b->p)) b->p++;
    return true;
}

static bool dl_skip_array(bp_dlist_builder *b);
static bool dl_skip_dict(bp_dlist_builder *b);

static bool dl_skip_array(bp_dlist_builder *b) {
    if (b->skip_depth >= DL_MAX_SKIP_DEPTH) {
        b->err = DL_BUILD_UNSUPPORTED;
        return false;
    }
    b->skip_depth++;
    b->p++; /* '[' */
    bool ok = true;
    for (;;) {
        dl_skip_ws(b);
        if (b->p >= b->end) { ok = false; break; }
        uint8_t c = *b->p;
        if (c == ']') { b->p++; break; }
        if (c == '[') { if (!dl_skip_array(b)) { ok = false; break; } continue; }
        if (c == '(') { if (!dl_skip_literal(b)) { ok = false; break; } continue; }
        if (c == '/') { dl_skip_name(b); continue; }
        if (c == '<') {
            if (b->p + 1u < b->end && b->p[1] == '<') {
                if (!dl_skip_dict(b)) { ok = false; break; }
            } else if (!dl_skip_hex(b)) { ok = false; break; }
            continue;
        }
        if (dl_is_stop(c)) { ok = false; break; } /* stray ')', '>', ']', ... */
        while (b->p < b->end && !dl_is_stop(*b->p)) b->p++; /* number / keyword */
    }
    b->skip_depth--;
    if (!ok && !b->err) b->err = DL_BUILD_UNSUPPORTED;
    return ok;
}

static bool dl_skip_dict(bp_dlist_builder *b) {
    if (b->skip_depth >= DL_MAX_SKIP_DEPTH) {
        b->err = DL_BUILD_UNSUPPORTED;
        return false;
    }
    b->skip_depth++;
    b->p += 2; /* '<<' */
    bool ok = true;
    for (;;) {
        dl_skip_ws(b);
        if (b->p >= b->end) { ok = false; break; }
        if (b->p + 1u < b->end && b->p[0] == '<' && b->p[1] == '<') {
            if (!dl_skip_dict(b)) { ok = false; break; }
            continue;
        }
        if (b->p + 1u < b->end && b->p[0] == '>' && b->p[1] == '>') {
            b->p += 2;
            break;
        }
        uint8_t c = *b->p;
        if (c == '(') { if (!dl_skip_literal(b)) { ok = false; break; } continue; }
        if (c == '/') { dl_skip_name(b); continue; }
        if (c == '<') { if (!dl_skip_hex(b)) { ok = false; break; } continue; }
        if (c == '[') { if (!dl_skip_array(b)) { ok = false; break; } continue; }
        if (dl_is_stop(c)) { ok = false; break; } /* lone '>', ']', ')', ... */
        while (b->p < b->end && !dl_is_stop(*b->p)) b->p++; /* key / value token */
    }
    b->skip_depth--;
    if (!ok && !b->err) b->err = DL_BUILD_UNSUPPORTED;
    return ok;
}

/* Arrays are supported only in the two shapes the whitelisted operators use:
 * numeric arrays for the dash operator and arrays of strings/numbers for TJ.
 * A numeric-only array is staged in the operand; an array that contains at
 * least one string is kept in the TJ element pool, including its numeric
 * adjustments in order. */
static bool dl_parse_array(bp_dlist_builder *b) {
    b->p++; /* '[' */
    uint32_t tj0 = (uint32_t)b->n_tjs;
    double an[DL_MAX_DASH];
    int ann = 0;
    bool num_overflow = false;
    bool has_str = false;

    for (;;) {
        dl_skip_ws(b);
        if (b->p >= b->end) {
            b->err = DL_BUILD_UNSUPPORTED;
            return false;
        }
        uint8_t c = *b->p;
        if (c == ']') { b->p++; break; }
        if (dl_is_digit(c) || c == '+' || c == '-' || c == '.') {
            double v = 0.0;
            if (!dl_parse_number(b, &v)) {
                b->err = DL_BUILD_UNSUPPORTED;
                return false;
            }
            if (ann < DL_MAX_DASH) an[ann++] = v;
            else num_overflow = true; /* only a numeric (dash) array has a 16-value limit */
            if (!dl_push_tj(b, v, 0, 0)) return false;
        } else if (c == '(' || c == '<') {
            if (c == '<' && b->p + 1u < b->end && b->p[1] == '<') {
                b->err = DL_BUILD_UNSUPPORTED;
                return false;
            }
            uint32_t so = 0, sl = 0;
            bool ok = (c == '(') ? dl_parse_literal(b, &so, &sl) : dl_parse_hex(b, &so, &sl);
            if (!ok) return false;
            if (sl >= BP_DLIST_TJ_STR_BIT) {
                b->err = DL_BUILD_UNSUPPORTED;
                return false;
            }
            if (!dl_push_tj(b, 0.0, so, sl | BP_DLIST_TJ_STR_BIT)) return false;
            has_str = true;
        } else {
            b->err = DL_BUILD_UNSUPPORTED;
            return false;
        }
    }

    dl_operand *op = dl_new_operand(b);
    if (!op) return false;
    if (has_str) {
        op->kind = DL_O_ARR_TJ;
        op->off = tj0;
        op->len = (uint32_t)(b->n_tjs - tj0);
    } else {
        if (num_overflow) {
            b->err = DL_BUILD_UNSUPPORTED; /* numeric arrays other than a <=16-entry dash */
            return false;
        }
        /* Staged numeric elements were only placeholders; keep the array in
         * the operand and release the TJ pool slots. */
        b->n_tjs = tj0;
        op->kind = DL_O_ARR_NUM;
        op->arr_n = (uint8_t)ann;
        for (int k = 0; k < ann; k++) op->arr[k] = an[k];
    }
    return true;
}

/* Arity of operators whose operands are exclusively numbers.  -1 means the
 * operator is not one of these. */
static int dl_simple_num_arity(uint32_t op) {
    switch (op) {
    /* path construction and painting */
    case DL_OP1('m'): case DL_OP1('l'): return 2;
    case DL_OP1('c'): return 6;
    case DL_OP1('v'): case DL_OP1('y'): return 4;
    case DL_OP1('h'): return 0;
    case DL_OP2('r', 'e'): return 4;
    case DL_OP1('S'): case DL_OP1('s'): case DL_OP1('f'): case DL_OP1('F'):
    case DL_OP2('f', '*'): case DL_OP1('B'): case DL_OP2('B', '*'):
    case DL_OP1('b'): case DL_OP2('b', '*'): case DL_OP1('n'):
    case DL_OP1('W'): case DL_OP2('W', '*'): return 0;

    /* graphics state */
    case DL_OP1('q'): case DL_OP1('Q'): return 0;
    case DL_OP2('c', 'm'): return 6;
    case DL_OP1('w'): case DL_OP1('J'): case DL_OP1('j'): case DL_OP1('M'):
    case DL_OP2('r', 'i'): case DL_OP1('i'): return 1;

    /* colour */
    case DL_OP1('g'): case DL_OP1('G'): return 1;
    case DL_OP2('r', 'g'): case DL_OP2('R', 'G'): return 3;
    case DL_OP1('k'): case DL_OP1('K'): return 4;

    /* text state */
    case DL_OP2('B', 'T'): case DL_OP2('E', 'T'): case DL_OP2('T', '*'): return 0;
    case DL_OP2('T', 'c'): case DL_OP2('T', 'w'): case DL_OP2('T', 'z'):
    case DL_OP2('T', 'L'): case DL_OP2('T', 'r'): case DL_OP2('T', 's'): return 1;
    case DL_OP2('T', 'd'): case DL_OP2('T', 'D'): return 2;
    case DL_OP2('T', 'm'): return 6;

    /* compatibility / marked content that the engine ignores */
    case DL_OP2('B', 'X'): case DL_OP2('E', 'X'): case DL_OP3('E', 'M', 'C'): return 0;
    default: return -1;
    }
}

static void dl_discard_operand_run(bp_dlist_builder *b) {
    if (b->op_staged) {
        b->n_nums = b->opn0;
        b->n_strs = b->ops0;
        b->n_tjs = b->opt0;
    }
    b->op_staged = false;
    b->ops_overflow = false;
    b->n_ops = 0;
}

/* Special (non-numeric-arity) operators accepted by dl_emit(). */
static bool dl_special_op_known(uint32_t op) {
    switch (op) {
    case DL_OP1('d'):
    case DL_OP2('g', 's'):
    case DL_OP2('c', 's'): case DL_OP2('C', 'S'):
    case DL_OP2('T', 'f'):
    case DL_OP2('s', 'c'): case DL_OP2('S', 'C'):
    case DL_OP3('s', 'c', 'n'): case DL_OP3('S', 'C', 'N'):
    case DL_OP2('T', 'j'): case DL_OP1('\''): case DL_OP1('"'):
    case DL_OP2('T', 'J'):
    case DL_OP3('B', 'M', 'C'): case DL_OP2('M', 'P'):
        return true;
    default:
        return false;
    }
}

/* Validate one operator's operands, append its numeric arguments and record
 * one command.  Operands are always cleared, including on failure.  Anything
 * outside the strict whitelist above rejects the page, except an unknown
 * operator inside BX...EX, whose operands are discarded and which emits no
 * command. */
static bool dl_emit(bp_dlist_builder *b, uint32_t op) {
    int n = b->n_ops;
    uint32_t aoff = (uint32_t)b->n_nums;
    uint8_t kind = BP_DLIST_KIND_NUMS;
    uint32_t str_off = 0, str_len = 0;
    bool use_special_off = false;
    uint32_t special_off = 0;
    int nargs = 0;
    bool ok = true;
    dl_operand *ops = b->ops;

    bool unknown_compat = false;
    int arity = dl_simple_num_arity(op);
    if (b->ops_overflow) {
        /* Extra operands were dropped: only an unknown operator inside a
         * compatibility section may legally discard them all. */
        if (b->compat_depth > 0 && arity < 0 && !dl_special_op_known(op)) unknown_compat = true;
        else ok = false;
    } else if (arity >= 0) {
        if (n != arity) {
            ok = false;
        } else {
            for (int k = 0; k < n; k++) {
                if (ops[k].kind != DL_O_NUM) { ok = false; break; }
            }
            for (int k = 0; ok && k < n; k++) {
                if (!dl_push_num(b, ops[k].num)) { ok = false; break; }
            }
            nargs = n;
        }
    } else {
        switch (op) {
        case DL_OP1('d'):
            if (n != 2 || ops[0].kind != DL_O_ARR_NUM || ops[1].kind != DL_O_NUM) { ok = false; break; }
            kind = BP_DLIST_KIND_DASH;
            for (int k = 0; ok && k < (int)ops[0].arr_n; k++) {
                if (!dl_push_num(b, ops[0].arr[k])) ok = false;
            }
            if (ok && !dl_push_num(b, ops[1].num)) ok = false;
            nargs = (int)ops[0].arr_n + 1;
            break;
        case DL_OP2('g', 's'):
        case DL_OP2('c', 's'):
        case DL_OP2('C', 'S'):
            if (n != 1 || ops[0].kind != DL_O_NAME) { ok = false; break; }
            kind = BP_DLIST_KIND_NAME;
            str_off = ops[0].off;
            str_len = ops[0].len;
            break;
        case DL_OP2('T', 'f'):
            if (n != 2 || ops[0].kind != DL_O_NAME || ops[1].kind != DL_O_NUM) { ok = false; break; }
            kind = BP_DLIST_KIND_NAME;
            str_off = ops[0].off;
            str_len = ops[0].len;
            if (!dl_push_num(b, ops[1].num)) { ok = false; break; }
            nargs = 1;
            break;
        case DL_OP2('s', 'c'):
        case DL_OP2('S', 'C'):
        case DL_OP3('s', 'c', 'n'):
        case DL_OP3('S', 'C', 'N'):
            if (n == 1 && ops[0].kind == DL_O_NAME) {
                kind = BP_DLIST_KIND_NAME;
                str_off = ops[0].off;
                str_len = ops[0].len;
            } else if (n >= 1 && n <= 16) {
                for (int k = 0; k < n; k++) {
                    if (ops[k].kind != DL_O_NUM || !dl_push_num(b, ops[k].num)) { ok = false; break; }
                }
                nargs = n;
            } else {
                ok = false;
            }
            break;
        case DL_OP2('T', 'j'):
        case DL_OP1('\''):
            if (n != 1 || ops[0].kind != DL_O_STR) { ok = false; break; }
            kind = BP_DLIST_KIND_STR;
            str_off = ops[0].off;
            str_len = ops[0].len;
            break;
        case DL_OP1('"'):
            if (n != 3 || ops[0].kind != DL_O_NUM || ops[1].kind != DL_O_NUM ||
                ops[2].kind != DL_O_STR) { ok = false; break; }
            if (!dl_push_num(b, ops[0].num) || !dl_push_num(b, ops[1].num)) { ok = false; break; }
            kind = BP_DLIST_KIND_STR;
            str_off = ops[2].off;
            str_len = ops[2].len;
            nargs = 2;
            break;
        case DL_OP2('T', 'J'):
            if (n != 1 || ops[0].kind != DL_O_ARR_TJ || ops[0].len > 65535u) { ok = false; break; }
            kind = BP_DLIST_KIND_TJ;
            use_special_off = true;
            special_off = ops[0].off;
            str_len = ops[0].len; /* element count for kind TJ */
            nargs = 0;
            break;
        case DL_OP3('B', 'M', 'C'):
        case DL_OP2('M', 'P'):
            if (n != 1 || ops[0].kind != DL_O_NAME) { ok = false; break; }
            kind = BP_DLIST_KIND_NAME;
            str_off = ops[0].off;
            str_len = ops[0].len;
            break;
        default:
            if (b->compat_depth > 0) unknown_compat = true;
            else ok = false;
            break;
        }
    }

    if (unknown_compat) {
        /* Unknown operator in a compatibility section: ignore it and every
         * operand it consumed, releasing any bytes those operands staged. */
        dl_discard_operand_run(b);
        return true;
    }

    b->n_ops = 0;
    b->ops_overflow = false;
    b->op_staged = false;
    if (!ok) {
        if (!b->err) b->err = DL_BUILD_UNSUPPORTED;
        return false;
    }
    bp_dlist_cmd *c = dl_push_cmd(b);
    if (!c) return false;
    c->op_code = op;
    c->arg_off = use_special_off ? special_off : aoff;
    c->str_off = str_off;
    c->str_len = (uint16_t)str_len;
    c->n_args = (uint8_t)nargs;
    c->kind = kind;
    if (op == DL_OP2('B', 'X')) b->compat_depth++;
    else if (op == DL_OP2('E', 'X') && b->compat_depth > 0) b->compat_depth--;
    return true;
}

static bool dl_parse_all(bp_dlist_builder *b) {
    for (;;) {
        dl_skip_ws(b);
        if (b->p >= b->end) return true;
        uint8_t c = *b->p;
        if (c == '/') {
            dl_operand_begin(b);
            uint32_t off = 0, len = 0;
            if (!dl_parse_name(b, &off, &len)) return false;
            if (len > 65535u) { b->err = DL_BUILD_UNSUPPORTED; return false; }
            dl_operand *op = dl_new_operand(b);
            if (!op) return false;
            op->kind = DL_O_NAME;
            op->off = off;
            op->len = len;
        } else if (c == '(') {
            dl_operand_begin(b);
            uint32_t off = 0, len = 0;
            if (!dl_parse_literal(b, &off, &len)) return false;
            if (len > 65535u) { b->err = DL_BUILD_UNSUPPORTED; return false; }
            dl_operand *op = dl_new_operand(b);
            if (!op) return false;
            op->kind = DL_O_STR;
            op->off = off;
            op->len = len;
        } else if (c == '<') {
            if (b->p + 1u < b->end && b->p[1] == '<') {
                if (b->compat_depth == 0) {
                    b->err = DL_BUILD_UNSUPPORTED; /* dictionaries outside BX...EX: fallback */
                    return false;
                }
                dl_operand_begin(b);
                if (!dl_skip_dict(b)) return false;
                dl_operand *op = dl_new_operand(b);
                if (!op) return false;
                op->kind = DL_O_OTHER;
            } else {
                dl_operand_begin(b);
                uint32_t off = 0, len = 0;
                if (!dl_parse_hex(b, &off, &len)) return false;
                if (len > 65535u) { b->err = DL_BUILD_UNSUPPORTED; return false; }
                dl_operand *op = dl_new_operand(b);
                if (!op) return false;
                op->kind = DL_O_STR;
                op->off = off;
                op->len = len;
            }
        } else if (c == '[') {
            dl_operand_begin(b);
            const uint8_t *start = b->p;
            uint32_t tj0 = (uint32_t)b->n_tjs;
            uint32_t str0 = (uint32_t)b->n_strs;
            if (!dl_parse_array(b)) {
                /* Inside BX...EX an array operand of any shape may belong to
                 * an unknown operator; skip its syntax instead of rejecting. */
                if (b->compat_depth > 0 && b->err == DL_BUILD_UNSUPPORTED) {
                    b->err = DL_BUILD_OK;
                    b->p = start;
                    b->n_tjs = tj0;
                    b->n_strs = str0;
                    if (!dl_skip_array(b)) return false;
                    dl_operand *op = dl_new_operand(b);
                    if (!op) return false;
                    op->kind = DL_O_OTHER;
                } else {
                    return false;
                }
            }
        } else if (dl_is_digit(c) || c == '+' || c == '-' || c == '.') {
            dl_operand_begin(b);
            double v = 0.0;
            if (!dl_parse_number(b, &v)) {
                b->err = DL_BUILD_UNSUPPORTED;
                return false;
            }
            if (!dl_push_num_operand(b, v)) return false;
        } else if (dl_is_delim(c)) {
            /* stray ')', ']', '>', '{', '}': unsupported syntax */
            b->err = DL_BUILD_UNSUPPORTED;
            return false;
        } else {
            /* operator / keyword */
            const uint8_t *w = b->p;
            while (b->p < b->end && !dl_is_stop(*b->p)) b->p++;
            size_t wn = (size_t)(b->p - w);
            bool non_op = (wn == 4u && (memcmp(w, "true", 4) == 0 || memcmp(w, "null", 4) == 0)) ||
                          (wn == 5u && memcmp(w, "false", 5) == 0);
            if (non_op) {
                if (b->compat_depth == 0) {
                    b->err = DL_BUILD_UNSUPPORTED;
                    return false;
                }
                dl_operand_begin(b);
                dl_operand *op = dl_new_operand(b);
                if (!op) return false;
                op->kind = DL_O_OTHER;
                continue;
            }
            if (wn < 1u || wn > 3u) {
                if (b->compat_depth > 0) {
                    /* Any >3-byte word in a compatibility section is an
                     * unknown operator: discard its operand run and go on. */
                    dl_discard_operand_run(b);
                    continue;
                }
                b->err = DL_BUILD_UNSUPPORTED;
                return false;
            }
            uint32_t code = (uint32_t)w[0];
            if (wn > 1u) code |= (uint32_t)w[1] << 8;
            if (wn > 2u) code |= (uint32_t)w[2] << 16;
            if (!dl_emit(b, code)) return false;
        }
    }
}

static void *dl_shrink_pool(void *ptr, size_t *cap, size_t n, size_t elem) {
    if (n == 0) {
        free(ptr);
        *cap = 0;
        return NULL;
    }
    if (n == *cap) return ptr;
    void *np = realloc(ptr, n * elem);
    if (np) {
        *cap = n;
        return np;
    }
    return ptr; /* keep the larger block; accounting uses the real capacity */
}

static void dl_builder_free(bp_dlist_builder *b) {
    if (!b) return;
    free(b->cmds);
    free(b->nums);
    free(b->strs);
    free(b->tjs);
}

/* Parse `stream` into a page list.  `limit` bounds command/argument/pool bytes
 * (the page header is accounted by the caller).  On success returns a page
 * with one reference for the caller; otherwise sets *err_out and returns NULL
 * with all partial storage freed. */
static bp_dlist_page *dl_build_page(const uint8_t *stream, size_t stream_len,
                                    int page_idx, uint64_t limit, int *err_out) {
    bp_dlist_builder *b = (bp_dlist_builder *)calloc(1, sizeof(*b));
    if (!b) {
        *err_out = DL_BUILD_NOMEM;
        return NULL;
    }
    b->p = stream;
    b->end = stream ? stream + stream_len : NULL;
    b->limit = limit;
    b->err = DL_BUILD_OK;

    bool parsed = dl_parse_all(b);
    int err = parsed ? DL_BUILD_OK : (b->err ? b->err : DL_BUILD_UNSUPPORTED);
    bp_dlist_page *page = NULL;

    if (err == DL_BUILD_OK) {
        b->cmds = (bp_dlist_cmd *)dl_shrink_pool(b->cmds, &b->cap_cmds, b->n_cmds, sizeof(bp_dlist_cmd));
        b->nums = (double *)dl_shrink_pool(b->nums, &b->cap_nums, b->n_nums, sizeof(double));
        b->strs = (uint8_t *)dl_shrink_pool(b->strs, &b->cap_strs, b->n_strs, 1u);
        b->tjs = (bp_dlist_tj_elem *)dl_shrink_pool(b->tjs, &b->cap_tjs, b->n_tjs, sizeof(bp_dlist_tj_elem));
        uint64_t retained = (uint64_t)b->cap_cmds * sizeof(bp_dlist_cmd) +
                            (uint64_t)b->cap_nums * sizeof(double) +
                            (uint64_t)b->cap_strs +
                            (uint64_t)b->cap_tjs * sizeof(bp_dlist_tj_elem);
        if (retained > limit) {
            err = DL_BUILD_TOO_LARGE;
        } else {
            page = (bp_dlist_page *)calloc(1, sizeof(*page));
            if (!page) {
                err = DL_BUILD_NOMEM;
            } else {
                atomic_init(&page->refs, 1u);
                page->page_idx = page_idx;
                page->bytes = sizeof(*page) + (size_t)retained;
                page->cmds = b->cmds;
                page->n_cmds = b->n_cmds;
                page->nums = b->nums;
                page->n_nums = b->n_nums;
                page->strs = b->strs;
                page->n_strs = b->n_strs;
                page->tjs = b->tjs;
                page->n_tjs = b->n_tjs;
                /* Ownership moved to the page. */
                b->cmds = NULL;
                b->nums = NULL;
                b->strs = NULL;
                b->tjs = NULL;
            }
        }
    }

    dl_builder_free(b);
    free(b);
    *err_out = err;
    return page;
}

int bp_dlist_admit(bp_dlist *dl, int page_idx, const uint8_t *stream,
                   size_t stream_len, bp_dlist_page **out_page) {
    if (out_page) *out_page = NULL;
    if (!dl || !out_page || page_idx < 0) return BP_DLIST_DISABLED;
    if (!stream && stream_len != 0) return BP_DLIST_DISABLED; /* invalid argument */

    size_t max_page = bp_dlist_max_page_bytes(dl->budget);
    int err = DL_BUILD_OK;
    bp_dlist_page *np = NULL;
    if (max_page <= sizeof(bp_dlist_page)) {
        err = DL_BUILD_TOO_LARGE;
    } else {
        np = dl_build_page(stream, stream_len, page_idx,
                           (uint64_t)(max_page - sizeof(bp_dlist_page)), &err);
    }

    if (!np) {
        pthread_mutex_lock(&dl->mu);
        if (err == DL_BUILD_TOO_LARGE) dl->stats.build_too_large++;
        else if (err == DL_BUILD_NOMEM) dl->stats.build_nomem++;
        else dl->stats.build_unsupported++;
        dl_add_negative(dl, page_idx);
        pthread_mutex_unlock(&dl->mu);
        return BP_DLIST_REJECTED;
    }

    bp_dlist_page *discard = NULL;
    pthread_mutex_lock(&dl->mu);
    bp_dlist_entry *existing = NULL, *negative = NULL;
    for (bp_dlist_entry *e = dl->head; e; e = e->next) {
        if (e->page_idx != page_idx) continue;
        if (e->page) { existing = e; break; }
        if (!negative) negative = e;
    }
    if (existing) {
        /* Another admission won the race: share its immutable page. */
        if (negative) dl_drop_entry(dl, negative);
        atomic_fetch_add_explicit(&existing->page->refs, 1u, memory_order_relaxed);
        dl_touch(dl, existing);
        dl->stats.builds++;
        *out_page = existing->page;
        discard = np;
        pthread_mutex_unlock(&dl->mu);
        bp_dlist_page_release(discard);
        return BP_DLIST_REPLAY;
    }
    if (negative) dl_drop_entry(dl, negative);

    size_t charge = np->bytes + sizeof(bp_dlist_entry);
    if (np->bytes > max_page || charge < np->bytes || charge > dl->budget) {
        dl->stats.build_too_large++;
        dl_add_negative(dl, page_idx);
        pthread_mutex_unlock(&dl->mu);
        bp_dlist_page_release(np);
        return BP_DLIST_REJECTED;
    }
    while (dl->n_pos > 0 &&
           (dl->n_pos >= (size_t)BP_DLIST_MAX_PAGES || charge > dl->budget - dl->charged)) {
        bp_dlist_entry *victim = dl_tail_positive(dl);
        if (!victim) break;
        dl_drop_entry(dl, victim);
        dl->stats.evictions++;
    }
    if (charge > dl->budget - dl->charged) {
        /* Unreachable when n_pos reached zero with a fitting charge, kept as
         * a defensive bound. */
        dl->stats.build_too_large++;
        dl_add_negative(dl, page_idx);
        pthread_mutex_unlock(&dl->mu);
        bp_dlist_page_release(np);
        return BP_DLIST_REJECTED;
    }
    bp_dlist_entry *e = (bp_dlist_entry *)calloc(1, sizeof(*e));
    if (!e) {
        dl->stats.build_nomem++;
        dl_add_negative(dl, page_idx);
        pthread_mutex_unlock(&dl->mu);
        bp_dlist_page_release(np);
        return BP_DLIST_REJECTED;
    }
    e->page_idx = page_idx;
    e->page = np;
    e->charge = charge;
    /* Cache reference; the builder's reference (refs == 1) becomes the
     * caller's pin returned in *out_page. */
    atomic_fetch_add_explicit(&np->refs, 1u, memory_order_relaxed);
    dl_link_head(dl, e);
    dl->n_pos++;
    dl->charged += charge;
    dl->stats.builds++;
    *out_page = np;
    pthread_mutex_unlock(&dl->mu);
    return BP_DLIST_REPLAY;
}

/* ==================== Page Accessors ==================== */

const bp_dlist_cmd *bp_dlist_page_commands(const bp_dlist_page *page, size_t *count) {
    if (count) *count = page ? page->n_cmds : 0;
    return page ? page->cmds : NULL;
}

const double *bp_dlist_page_nums(const bp_dlist_page *page, size_t *count) {
    if (count) *count = page ? page->n_nums : 0;
    return page ? page->nums : NULL;
}

const uint8_t *bp_dlist_page_strings(const bp_dlist_page *page, size_t *count) {
    if (count) *count = page ? page->n_strs : 0;
    return page ? page->strs : NULL;
}

const bp_dlist_tj_elem *bp_dlist_page_tj(const bp_dlist_page *page, size_t *count) {
    if (count) *count = page ? page->n_tjs : 0;
    return page ? page->tjs : NULL;
}

int bp_dlist_page_index(const bp_dlist_page *page) {
    return page ? page->page_idx : -1;
}

size_t bp_dlist_page_bytes(const bp_dlist_page *page) {
    return page ? page->bytes : 0;
}
