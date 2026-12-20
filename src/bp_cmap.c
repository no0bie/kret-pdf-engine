/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_cmap.h"

#include <stdlib.h>
#include <string.h>

/* Bounded PDF ToUnicode CMap reader.
 *
 * The input is lexed as a stream of PostScript-like tokens. Only the inside of
 * beginbfchar ... endbfchar and beginbfrange ... endbfrange blocks is
 * interpreted; everything else (prolog, codespace ranges, dictionaries,
 * comments) is skipped token by token. Mapping statements are collected,
 * sorted and resolved into disjoint ranges, so that later statements override
 * earlier ones. A destination is a UTF-16BE string of up to 512 bytes (256
 * code units); it is stored once in a shared pool and decoded to Unicode
 * scalars at lookup time, so ligatures and surrogate pairs are returned in
 * full. A bfrange with a single destination stays a range: looking up code c
 * advances the destination units by c - low as a big-endian UTF-16 integer,
 * modulo the destination length.
 *
 * Lookup index: 1-byte codes use a 256-slot direct table; 2-byte codes use a
 * 256-page directory with a direct 256-slot table for pages holding at least
 * BP_PAGE_DENSE_MIN entries and a binary search inside the page otherwise;
 * point entries of 3- and 4-byte codes use an open-addressing hash table while
 * their ranges fall back to a binary search. If index allocation fails the
 * map is still usable through binary search over the sorted entries.
 *
 * Bounds: the lexer and every block loop only move forward through the input;
 * string tokens longer than BP_TOK_MAX bytes are rejected instead of buffered;
 * the number of mapping statements is capped by BP_CMAP_MAX_RAW and the total
 * destination units retained by BP_CMAP_MAX_POOL_UNITS, beyond which parsing
 * stops and keeps the mappings collected so far. Resolved entries are at most
 * twice the number of statements. */

#define BP_TOK_MAX 512u                 /* decoded bytes kept per string token */
#define BP_CMAP_MAX_RAW 131072u         /* mapping statements kept per CMap */
#define BP_CMAP_MAX_DST_UNITS 256u      /* 512 bytes / 2 */
#define BP_CMAP_MAX_POOL_UNITS 1048576u /* total destination UTF-16 units kept */
#define BP_PAGE_DENSE_MIN 8u            /* entries per 2-byte page for direct table */

_Static_assert((BP_TOK_MAX + 1u) / 2u <= BP_CMAP_MAX_DST_UNITS,
               "token buffer holds more than a destination may use");

/* Raw mapping statement: source codes low..high of length nbytes; destination
 * is `units` UTF-16 code units at pool[dst_off], with low's destination as
 * stored (code c's destination adds c - low to that value). */
typedef struct {
    uint32_t dst_off;
    uint32_t low, high;
    uint32_t seq; /* statement order; later statements win */
    uint16_t units;
    uint8_t nbytes;
} bp_raw;

/* Resolved range: code c in low..high maps to the destination at
 * pool[dst_off] (units code units) advanced by (c - low) + delta. delta is the
 * advance already needed at entry low when the fragment starts after the
 * source range's original low. */
typedef struct {
    uint32_t low, high;
    uint32_t dst_off;
    uint32_t delta;
    uint32_t seq;
    uint16_t units;
    uint8_t nbytes;
} bp_entry;

/* One 256-code page of 2-byte codes. first and count are relative to the
 * start of the 2-byte entry group; dense is the direct table id or -1. */
typedef struct {
    uint16_t first, count;
    int16_t dense;
} bp_page2;

typedef struct {
    uint32_t code;
    uint32_t entry; /* entry index + 1; 0 means empty slot */
} bp_hslot;

struct bp_cmap {
    bp_entry *entries; /* sorted by (nbytes, low), ranges disjoint */
    uint32_t count;
    uint16_t *pool;    /* destination UTF-16 code units */
    uint32_t pool_units;
    uint32_t gstart[5]; /* first entry and count for each source length */
    uint32_t gcount[5];
    uint8_t has_ranges[5];
    uint16_t *idx1;     /* 256 slots: entry offset+1 in group 1, 0 absent */
    bp_page2 *page2;    /* 256 pages for 2-byte codes */
    uint16_t *dense2;   /* dense pages * 256 slots: page entry offset+1 */
    bp_hslot *hash34;   /* point entries of 3- and 4-byte codes */
    uint32_t hash34_cap;
};

/* ---------------------------------------------------------------- lexer -- */

typedef enum { TK_EOF = 0, TK_WORD, TK_HEX, TK_LSTR, TK_LBRACK, TK_RBRACK, TK_OTHER } bp_tk;

typedef struct {
    const uint8_t *s; /* TK_WORD text, points into the input */
    size_t slen;
    uint8_t bytes[BP_TOK_MAX];
    uint16_t n;       /* decoded string bytes, at most BP_TOK_MAX */
    uint8_t kind;
    uint8_t overflow; /* string longer than bytes[] or malformed */
} bp_tok;

typedef struct {
    const uint8_t *p;
    size_t len, pos;
} bp_lex;

static int bp_ws(uint8_t c) {
    return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32;
}

static int bp_delim(uint8_t c) {
    return bp_ws(c) || c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '/' || c == '%';
}

static int bp_hexval(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static void bp_put(bp_tok *t, uint8_t b) {
    if (t->n < BP_TOK_MAX) t->bytes[t->n++] = b;
    else t->overflow = 1;
}

static void bp_lex_next(bp_lex *lx, bp_tok *t) {
    const uint8_t *d = lx->p;
    size_t n = lx->len, i = lx->pos;
    t->s = NULL;
    t->slen = 0;
    t->n = 0;
    t->kind = TK_EOF;
    t->overflow = 0;

    /* White space and % comments. */
    while (i < n) {
        uint8_t c = d[i];
        if (bp_ws(c)) { i++; continue; }
        if (c == '%') {
            while (i < n && d[i] != '\r' && d[i] != '\n') i++;
            continue;
        }
        break;
    }
    if (i >= n) { lx->pos = n; return; }

    uint8_t c = d[i];
    if (c == '<') {
        if (i + 1 < n && d[i + 1] == '<') { lx->pos = i + 2; t->kind = TK_OTHER; return; }
        /* Hex string <..>, white space allowed inside; an odd digit count is
         * padded with a trailing zero. */
        int hi = -1, closed = 0;
        t->kind = TK_HEX;
        for (i++; i < n; i++) {
            uint8_t ch = d[i];
            if (ch == '>') { i++; closed = 1; break; }
            if (bp_ws(ch)) continue;
            int v = bp_hexval(ch);
            if (v < 0) break;
            if (hi < 0) hi = v;
            else { bp_put(t, (uint8_t)((hi << 4) | v)); hi = -1; }
        }
        if (closed) {
            if (hi >= 0) bp_put(t, (uint8_t)(hi << 4));
        } else {
            /* Malformed or truncated: not a usable string. A bad character is
             * re-lexed on the next call, end of input yields TK_EOF. */
            t->kind = TK_OTHER;
            t->n = 0;
        }
        lx->pos = i;
        return;
    }
    if (c == '(') {
        /* Literal string, nested balanced parentheses, backslash escapes. */
        size_t depth = 1;
        t->kind = TK_LSTR;
        for (i++; i < n && depth > 0;) {
            uint8_t ch = d[i++];
            if (ch == '(') { depth++; bp_put(t, ch); }
            else if (ch == ')') { depth--; if (depth > 0) bp_put(t, ch); }
            else if (ch == '\\') {
                if (i >= n) break;
                uint8_t e = d[i++];
                if (e == '\r') { if (i < n && d[i] == '\n') i++; }
                else if (e == '\n') { /* line continuation: nothing */ }
                else if (e == 'n') bp_put(t, '\n');
                else if (e == 'r') bp_put(t, '\r');
                else if (e == 't') bp_put(t, '\t');
                else if (e == 'b') bp_put(t, '\b');
                else if (e == 'f') bp_put(t, '\f');
                else if (e >= '0' && e <= '7') {
                    unsigned v = (unsigned)(e - '0');
                    for (int k = 0; k < 2 && i < n && d[i] >= '0' && d[i] <= '7'; k++)
                        v = (v << 3) | (unsigned)(d[i++] - '0');
                    bp_put(t, (uint8_t)v);
                } else bp_put(t, e);
            } else bp_put(t, ch);
        }
        if (depth > 0) t->overflow = 1; /* unterminated */
        lx->pos = i;
        return;
    }
    if (c == '[') { lx->pos = i + 1; t->kind = TK_LBRACK; return; }
    if (c == ']') { lx->pos = i + 1; t->kind = TK_RBRACK; return; }
    if (bp_delim(c)) { lx->pos = i + 1; t->kind = TK_OTHER; return; }

    /* Run of regular characters: keyword, number or name body. */
    size_t start = i;
    while (i < n && !bp_delim(d[i])) i++;
    t->kind = TK_WORD;
    t->s = d + start;
    t->slen = i - start;
    lx->pos = i;
}

static int bp_word(const bp_tok *t, const char *kw) {
    size_t n = strlen(kw);
    return t->kind == TK_WORD && t->slen == n && memcmp(t->s, kw, n) == 0;
}

/* Consume tokens through the closing ']'. Returns 0 if endkw or end of input
 * was reached first (the keyword has then been consumed). */
static int bp_skip_array(bp_lex *lx, const char *endkw) {
    bp_tok t;
    for (;;) {
        bp_lex_next(lx, &t);
        if (t.kind == TK_EOF) return 0;
        if (t.kind == TK_RBRACK) return 1;
        if (bp_word(&t, endkw)) return 0;
    }
}

/* ------------------------------------------------------------ collection -- */

typedef struct {
    bp_raw *raw;
    size_t n, cap;
    uint16_t *pool;
    uint32_t pool_n, pool_cap;
    uint32_t seq;
    int oom, stop;
} bp_builder;

static void bp_raw_add(bp_builder *b, uint32_t low, uint32_t high, uint8_t nbytes,
                       uint32_t dst_off, uint16_t units) {
    if (b->stop || low > high) return;
    if (b->n >= BP_CMAP_MAX_RAW) { b->stop = 1; return; }
    if (b->n == b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 64;
        if (ncap > BP_CMAP_MAX_RAW) ncap = BP_CMAP_MAX_RAW;
        bp_raw *p = realloc(b->raw, ncap * sizeof *p);
        if (!p) { b->oom = 1; b->stop = 1; return; }
        b->raw = p;
        b->cap = ncap;
    }
    bp_raw *r = &b->raw[b->n++];
    r->dst_off = dst_off;
    r->low = low;
    r->high = high;
    r->seq = b->seq++;
    r->units = units;
    r->nbytes = nbytes;
}

/* Source code: string of 1..4 bytes, big-endian. */
static int bp_src_code(const bp_tok *t, uint32_t *code, uint8_t *nbytes) {
    if ((t->kind != TK_HEX && t->kind != TK_LSTR) || t->overflow || t->n == 0 || t->n > 4) return 0;
    uint32_t v = 0;
    for (unsigned i = 0; i < (unsigned)t->n; i++) v = (v << 8) | t->bytes[i];
    *code = v;
    *nbytes = (uint8_t)t->n;
    return 1;
}

/* Destination: UTF-16BE string of 1..512 bytes, read as (n + 1) / 2 code
 * units with a leading zero byte implied when n is odd (so <41> is U+0041).
 * The decoded units are appended to the builder's pool. Returns 1 when stored
 * and fills off/units; returns 0 for an invalid token (ignored) or for pool
 * exhaustion/allocation failure (which set stop). */
static int bp_dst_store(bp_builder *b, const bp_tok *t, uint32_t *off, uint16_t *units) {
    if ((t->kind != TK_HEX && t->kind != TK_LSTR) || t->overflow || t->n == 0) return 0;
    unsigned u = ((unsigned)t->n + 1u) / 2u;
    if (u > BP_CMAP_MAX_DST_UNITS) return 0;
    if ((uint64_t)b->pool_n + u > BP_CMAP_MAX_POOL_UNITS) { b->stop = 1; return 0; }
    uint32_t need = b->pool_n + u;
    if (need > b->pool_cap) {
        uint32_t ncap = b->pool_cap ? b->pool_cap : 256u;
        while (ncap < need) {
            if (ncap > BP_CMAP_MAX_POOL_UNITS / 2u) { ncap = BP_CMAP_MAX_POOL_UNITS; break; }
            ncap *= 2u;
        }
        uint16_t *p = realloc(b->pool, (size_t)ncap * sizeof *p);
        if (!p) { b->oom = 1; b->stop = 1; return 0; }
        b->pool = p;
        b->pool_cap = ncap;
    }
    unsigned pad = 2u * u - (unsigned)t->n; /* 0 for even n, 1 for odd n */
    uint16_t *dst = b->pool + b->pool_n;
    for (unsigned j = 0; j < u; j++) {
        unsigned hi_i = 2u * j, lo_i = hi_i + 1u;
        uint8_t hi = hi_i >= pad ? t->bytes[hi_i - pad] : 0;
        uint8_t lo = lo_i >= pad ? t->bytes[lo_i - pad] : 0;
        dst[j] = (uint16_t)(((uint16_t)hi << 8) | lo);
    }
    *off = b->pool_n;
    *units = (uint16_t)u;
    b->pool_n = need;
    return 1;
}

static void bp_parse_bfchar(bp_builder *b, bp_lex *lx) {
    bp_tok src, dst;
    uint32_t code = 0, off = 0;
    uint8_t nb = 0;
    uint16_t units = 0;
    for (;;) {
        bp_lex_next(lx, &src);
        if (src.kind == TK_EOF || b->stop) return;
        if (bp_word(&src, "endbfchar")) return;
        if (src.kind != TK_HEX && src.kind != TK_LSTR) continue;
        bp_lex_next(lx, &dst);
        if (dst.kind == TK_EOF) return;
        if (bp_word(&dst, "endbfchar")) return;
        if (dst.kind == TK_LBRACK) {
            if (!bp_skip_array(lx, "endbfchar")) return;
            continue;
        }
        if (bp_src_code(&src, &code, &nb) && bp_dst_store(b, &dst, &off, &units))
            bp_raw_add(b, code, code, nb, off, units);
        if (b->stop) return;
    }
}

static void bp_parse_bfrange(bp_builder *b, bp_lex *lx) {
    bp_tok lo, hi, d, el;
    uint32_t c0 = 0, c1 = 0, off = 0;
    uint8_t n0 = 0, n1 = 0;
    uint16_t units = 0;
    for (;;) {
        bp_lex_next(lx, &lo);
        if (lo.kind == TK_EOF || b->stop) return;
        if (bp_word(&lo, "endbfrange")) return;
        if (lo.kind == TK_LBRACK) {
            if (!bp_skip_array(lx, "endbfrange")) return;
            continue;
        }
        if (lo.kind != TK_HEX && lo.kind != TK_LSTR) continue;

        bp_lex_next(lx, &hi);
        if (hi.kind == TK_EOF) return;
        if (bp_word(&hi, "endbfrange")) return;
        if (hi.kind != TK_HEX && hi.kind != TK_LSTR) continue;

        bp_lex_next(lx, &d);
        if (d.kind == TK_EOF) return;
        if (bp_word(&d, "endbfrange")) return;

        if (d.kind == TK_LBRACK) {
            /* <lo> <hi> [<dst> ...]: element i is for code lo + i. */
            int ok = bp_src_code(&lo, &c0, &n0) && bp_src_code(&hi, &c1, &n1) && n0 == n1;
            uint64_t code = ok ? c0 : 0;
            uint32_t last = ok ? c1 : 0;
            for (;;) {
                bp_lex_next(lx, &el);
                if (el.kind == TK_EOF) return;
                if (el.kind == TK_RBRACK) break;
                if (bp_word(&el, "endbfrange")) return;
                if (el.kind == TK_HEX || el.kind == TK_LSTR) {
                    if (ok && code <= last) {
                        if (bp_dst_store(b, &el, &off, &units))
                            bp_raw_add(b, (uint32_t)code, (uint32_t)code, n0, off, units);
                        if (b->stop) return;
                    }
                    code++; /* every string element consumes one code, mapped or not */
                }
            }
            continue;
        }
        /* <lo> <hi> <dst>: one range; code lo + k maps to dst incremented by k. */
        if (bp_src_code(&lo, &c0, &n0) && bp_src_code(&hi, &c1, &n1) && n0 == n1 && c0 <= c1 &&
            bp_dst_store(b, &d, &off, &units)) {
            bp_raw_add(b, c0, c1, n0, off, units);
            if (b->stop) return;
        }
        if (b->stop) return;
    }
}

/* --------------------------------------------------------- normalisation -- */

static int bp_raw_cmp(const void *pa, const void *pb) {
    const bp_raw *a = pa, *b = pb;
    if (a->nbytes != b->nbytes) return a->nbytes < b->nbytes ? -1 : 1;
    if (a->low != b->low) return a->low < b->low ? -1 : 1;
    if (a->seq != b->seq) return a->seq < b->seq ? -1 : 1;
    return 0;
}

/* Max-heap of raw indices ordered by seq: the most recent statement wins. */
static void bp_heap_push(const bp_raw *raw, uint32_t *heap, size_t *hn, uint32_t idx) {
    size_t i = (*hn)++;
    heap[i] = idx;
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (raw[heap[p]].seq >= raw[heap[i]].seq) break;
        uint32_t t = heap[p];
        heap[p] = heap[i];
        heap[i] = t;
        i = p;
    }
}

static void bp_heap_pop(const bp_raw *raw, uint32_t *heap, size_t *hn) {
    size_t i = 0;
    heap[0] = heap[--(*hn)];
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < *hn && raw[heap[l]].seq > raw[heap[m]].seq) m = l;
        if (r < *hn && raw[heap[r]].seq > raw[heap[m]].seq) m = r;
        if (m == i) break;
        uint32_t t = heap[m];
        heap[m] = heap[i];
        heap[i] = t;
        i = m;
    }
}

/* Sort raw statements in place and sweep them per source length into disjoint
 * ranges. Where statements overlap, the latest one wins; a range split by a
 * later one yields up to two fragments, so the output holds at most 2 * n
 * entries. Returns 1 on success, 0 on allocation failure. */
static int bp_normalize(bp_raw *raw, size_t n, bp_entry **out, size_t *out_n) {
    size_t cap = 2 * n + 1, cnt = 0, i = 0;
    bp_entry *e = malloc(cap * sizeof *e);
    uint32_t *heap = malloc(n * sizeof *heap);
    if (!e || !heap) { free(e); free(heap); return 0; }
    qsort(raw, n, sizeof *raw, bp_raw_cmp);

    while (i < n) {
        size_t g = i + 1, j = i, hn = 0;
        uint64_t x = raw[i].low;
        while (g < n && raw[g].nbytes == raw[i].nbytes) g++;
        while (j < g || hn > 0) {
            while (j < g && (uint64_t)raw[j].low <= x) {
                bp_heap_push(raw, heap, &hn, (uint32_t)j);
                j++;
            }
            while (hn > 0 && (uint64_t)raw[heap[0]].high < x) bp_heap_pop(raw, heap, &hn);
            if (hn == 0) {
                if (j >= g) break;
                x = raw[j].low;
                continue;
            }
            const bp_raw *w = &raw[heap[0]];
            /* Next event: winner expires, or a not yet pushed range starts. */
            uint64_t end = (uint64_t)w->high + 1;
            if (j < g && (uint64_t)raw[j].low < end) end = raw[j].low;
            if (cnt < cap) {
                bp_entry *o = &e[cnt++];
                o->low = (uint32_t)x;
                o->high = (uint32_t)(end - 1);
                o->dst_off = w->dst_off;
                o->delta = (uint32_t)(x - (uint64_t)w->low);
                o->units = w->units;
                o->nbytes = w->nbytes;
                o->seq = w->seq;
            }
            x = end;
        }
        i = g;
    }
    free(heap);
    *out = e;
    *out_n = cnt;
    return 1;
}

/* --------------------------------------------------------------- lookup -- */

static uint32_t bp_hash_code(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static const bp_entry *bp_find_slow(const bp_cmap *m, uint32_t code, unsigned nb) {
    uint32_t base = m->gstart[nb];
    uint32_t lo = 0, hi = m->gcount[nb];
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (m->entries[base + mid].low <= code) lo = mid + 1u;
        else hi = mid;
    }
    if (lo == 0) return NULL;
    const bp_entry *e = &m->entries[base + lo - 1u];
    return code <= e->high ? e : NULL;
}

/* Entry covering `code` for source length nb (1..4), or NULL. The caller has
 * validated nb; code is checked against the domain of nb bytes here so the
 * direct tables are only indexed in range. */
static const bp_entry *bp_find(const bp_cmap *m, uint32_t code, unsigned nb) {
    if (nb == 1) {
        if (code > 0xFFu) return NULL;
        if (!m->idx1) return bp_find_slow(m, code, 1);
        uint16_t slot = m->idx1[code];
        if (!slot) return NULL;
        const bp_entry *e = &m->entries[m->gstart[1] + (uint32_t)slot - 1u];
        return (e->low <= code && code <= e->high) ? e : NULL;
    }
    if (nb == 2) {
        if (code > 0xFFFFu) return NULL;
        if (!m->page2) return bp_find_slow(m, code, 2);
        unsigned p = (unsigned)(code >> 8);
        const bp_page2 *pg = &m->page2[p];
        if (!pg->count) return NULL;
        uint32_t base = m->gstart[2];
        const bp_entry *e;
        if (pg->dense >= 0) {
            unsigned d = (unsigned)pg->dense;
            uint16_t slot = m->dense2[(size_t)d * 256u + (size_t)(code & 0xFFu)];
            if (!slot) return NULL;
            e = &m->entries[base + (uint32_t)pg->first + (uint32_t)slot - 1u];
        } else {
            uint32_t lo = (uint32_t)pg->first;
            uint32_t hi = (uint32_t)pg->first + (uint32_t)pg->count;
            uint32_t first = lo;
            while (lo < hi) {
                uint32_t mid = lo + (hi - lo) / 2u;
                if (m->entries[base + mid].low <= code) lo = mid + 1u;
                else hi = mid;
            }
            if (lo == first) return NULL;
            e = &m->entries[base + lo - 1u];
        }
        return (e->low <= code && code <= e->high) ? e : NULL;
    }
    if (code > 0xFFFFFFu && nb == 3) return NULL;
    if (!m->gcount[nb]) return NULL;
    if (m->hash34) {
        uint32_t mask = m->hash34_cap - 1u;
        uint32_t slot = bp_hash_code(code) & mask;
        for (;;) {
            const bp_hslot *s = &m->hash34[slot];
            if (!s->entry) break;
            if (s->code == code) {
                const bp_entry *e = &m->entries[s->entry - 1u];
                if (e->nbytes == nb && e->low == code && e->high == code) return e;
            }
            slot = (slot + 1u) & mask;
        }
        if (!m->has_ranges[nb]) return NULL;
    }
    return bp_find_slow(m, code, nb);
}

/* Decode `units` UTF-16 code units at src after advancing their big-endian
 * value by delta (modulo 16 * units bits), writing up to cap Unicode scalars to
 * out and returning how many were written. Unpaired surrogates become U+FFFD. */
static size_t bp_emit_units(const uint16_t *src, unsigned units, uint32_t delta,
                            uint32_t *out, size_t cap) {
    uint16_t buf[BP_CMAP_MAX_DST_UNITS];
    const uint16_t *u = src;
    if (delta) {
        uint32_t carry = delta;
        for (unsigned i = units; i-- > 0;) {
            uint32_t s = (uint32_t)src[i] + (carry & 0xFFFFu);
            buf[i] = (uint16_t)(s & 0xFFFFu);
            carry = (carry >> 16) + (s >> 16);
        }
        u = buf;
    }
    size_t w = 0;
    for (unsigned i = 0; i < units && w < cap;) {
        uint32_t a = u[i], cp;
        if (a >= 0xD800u && a <= 0xDBFFu && i + 1u < units) {
            uint32_t b = u[i + 1u];
            if (b >= 0xDC00u && b <= 0xDFFFu) {
                cp = 0x10000u + ((a - 0xD800u) << 10) + (b - 0xDC00u);
                i += 2u;
            } else {
                cp = 0xFFFDu;
                i++;
            }
        } else if (a >= 0xD800u && a <= 0xDFFFu) {
            cp = 0xFFFDu;
            i++;
        } else {
            cp = a;
            i++;
        }
        out[w++] = cp;
    }
    return w;
}

/* -------------------------------------------------------------- indexing -- */

static void bp_free_index(bp_cmap *m) {
    free(m->idx1);
    m->idx1 = NULL;
    free(m->page2);
    m->page2 = NULL;
    free(m->dense2);
    m->dense2 = NULL;
    free(m->hash34);
    m->hash34 = NULL;
    m->hash34_cap = 0;
}

static int bp_build_idx1(bp_cmap *m) {
    m->idx1 = malloc(256u * sizeof *m->idx1);
    if (!m->idx1) return 0;
    memset(m->idx1, 0, 256u * sizeof *m->idx1);
    uint32_t base = m->gstart[1], n = m->gcount[1];
    for (uint32_t r = 0; r < n; r++) {
        const bp_entry *e = &m->entries[base + r];
        for (uint32_t c = e->low; c <= e->high; c++)
            m->idx1[c] = (uint16_t)(r + 1u);
    }
    return 1;
}

static int bp_build_page2(bp_cmap *m) {
    m->page2 = malloc(256u * sizeof *m->page2);
    if (!m->page2) return 0;
    for (unsigned p = 0; p < 256; p++) {
        m->page2[p].first = 0;
        m->page2[p].count = 0;
        m->page2[p].dense = -1;
    }
    const bp_entry *ent = m->entries + m->gstart[2];
    uint32_t n = m->gcount[2], cur = 0;
    for (unsigned p = 0; p < 256; p++) {
        uint32_t p_lo = (uint32_t)p << 8, p_hi = p_lo + 255u;
        while (cur < n && ent[cur].high < p_lo) cur++;
        if (cur >= n) break;
        uint32_t j = cur;
        while (j < n && ent[j].low <= p_hi) j++;
        if (j > cur) {
            m->page2[p].first = (uint16_t)cur;
            m->page2[p].count = (uint16_t)(j - cur);
            m->page2[p].dense = -1;
        }
    }
    unsigned nd = 0;
    for (unsigned p = 0; p < 256; p++)
        if ((unsigned)m->page2[p].count >= BP_PAGE_DENSE_MIN) nd++;
    if (!nd) return 1;
    m->dense2 = calloc((size_t)nd * 256u, sizeof *m->dense2);
    if (!m->dense2) return 0;
    unsigned d = 0;
    for (unsigned p = 0; p < 256; p++) {
        bp_page2 *pg = &m->page2[p];
        if ((unsigned)pg->count < BP_PAGE_DENSE_MIN) continue;
        pg->dense = (int16_t)d;
        uint16_t *tab = m->dense2 + (size_t)d * 256u;
        uint32_t p_lo = (uint32_t)p << 8, p_hi = p_lo + 255u;
        uint32_t first = (uint32_t)pg->first, cnt = (uint32_t)pg->count;
        for (uint32_t r = 0; r < cnt; r++) {
            const bp_entry *e = &ent[first + r];
            uint32_t a = e->low > p_lo ? e->low : p_lo;
            uint32_t b = e->high < p_hi ? e->high : p_hi;
            for (uint32_t c = a; c <= b; c++) tab[c & 0xFFu] = (uint16_t)(r + 1u);
        }
        d++;
    }
    return 1;
}

static int bp_build_hash34(bp_cmap *m) {
    uint32_t pcount = 0;
    for (uint32_t idx = 0; idx < m->count; idx++) {
        const bp_entry *e = &m->entries[idx];
        if (e->nbytes >= 3 && e->low == e->high) pcount++;
    }
    if (!pcount) return 1;
    uint32_t cap = 2;
    while (cap < pcount * 2u) cap <<= 1;
    m->hash34 = calloc(cap, sizeof *m->hash34);
    if (!m->hash34) return 0;
    m->hash34_cap = cap;
    uint32_t mask = cap - 1u;
    for (uint32_t idx = 0; idx < m->count; idx++) {
        const bp_entry *e = &m->entries[idx];
        if (e->nbytes < 3 || e->low != e->high) continue;
        uint32_t slot = bp_hash_code(e->low) & mask;
        while (m->hash34[slot].entry) slot = (slot + 1u) & mask;
        m->hash34[slot].code = e->low;
        m->hash34[slot].entry = idx + 1u;
    }
    return 1;
}

/* Build whatever index allocations succeed; on allocation failure the partial
 * index is released and lookups fall back to binary search. */
static void bp_build_index(bp_cmap *m) {
    uint32_t idx = 0;
    for (unsigned nb = 1; nb <= 4; nb++) {
        m->gstart[nb] = idx;
        m->has_ranges[nb] = 0;
        while (idx < m->count && m->entries[idx].nbytes == nb) {
            if (m->entries[idx].low < m->entries[idx].high) m->has_ranges[nb] = 1;
            idx++;
        }
        m->gcount[nb] = idx - m->gstart[nb];
    }
    if (m->gcount[1] && !bp_build_idx1(m)) goto fail;
    if (m->gcount[2] && !bp_build_page2(m)) goto fail;
    if (!bp_build_hash34(m)) goto fail;
    return;
fail:
    bp_free_index(m);
}

/* ------------------------------------------------------------ public API -- */

bp_cmap *bp_cmap_parse(const uint8_t *data, size_t len) {
    if (!data || len == 0) return NULL;

    bp_builder b;
    memset(&b, 0, sizeof b);
    bp_lex lx = { data, len, 0 };
    bp_tok t;

    for (;;) {
        bp_lex_next(&lx, &t);
        if (t.kind == TK_EOF) break;
        if (bp_word(&t, "beginbfchar")) bp_parse_bfchar(&b, &lx);
        else if (bp_word(&t, "beginbfrange")) bp_parse_bfrange(&b, &lx);
        else continue;
        if (b.stop) break;
    }
    if (b.oom || b.n == 0) { free(b.raw); free(b.pool); return NULL; }

    bp_entry *entries = NULL;
    size_t count = 0;
    if (!bp_normalize(b.raw, b.n, &entries, &count)) {
        free(b.raw);
        free(b.pool);
        return NULL;
    }
    free(b.raw);
    if (count == 0 || count > (size_t)UINT32_MAX) {
        free(entries);
        free(b.pool);
        return NULL;
    }

    bp_cmap *map = calloc(1, sizeof *map);
    if (!map) { free(entries); free(b.pool); return NULL; }
    map->entries = entries;
    map->count = (uint32_t)count;
    map->pool = b.pool;
    map->pool_units = b.pool_n;
    bp_build_index(map);
    return map;
}

static size_t bp_entry_emit(const bp_cmap *map, const bp_entry *e, uint32_t code,
                            uint32_t *out, size_t cap) {
    uint32_t d = (uint32_t)(code - e->low) + e->delta;
    if (e->units == 1u) {
        uint32_t u = ((uint32_t)map->pool[e->dst_off] + (d & 0xFFFFu)) & 0xFFFFu;
        if (u >= 0xD800u && u <= 0xDFFFu) u = 0xFFFDu;
        out[0] = u;
        return 1;
    }
    return bp_emit_units(map->pool + e->dst_off, (unsigned)e->units, d, out, cap);
}

uint32_t bp_cmap_lookup(const bp_cmap *map, uint32_t code, int nbytes) {
    if (!map || nbytes < 1 || nbytes > 4) return 0;
    const bp_entry *e = bp_find(map, code, (unsigned)nbytes);
    if (!e) return 0;
    uint32_t d = (uint32_t)(code - e->low) + e->delta;
    if (e->units == 1u) {
        uint32_t u = ((uint32_t)map->pool[e->dst_off] + (d & 0xFFFFu)) & 0xFFFFu;
        return (u >= 0xD800u && u <= 0xDFFFu) ? 0xFFFDu : u;
    }
    uint32_t out = 0;
    bp_emit_units(map->pool + e->dst_off, (unsigned)e->units, d, &out, 1);
    return out;
}

size_t bp_cmap_sequence(const bp_cmap *map, uint32_t code, int nbytes, uint32_t *out, size_t cap) {
    if (!map || !out || cap == 0 || nbytes < 1 || nbytes > 4) return 0;
    const bp_entry *e = bp_find(map, code, (unsigned)nbytes);
    if (!e) return 0;
    return bp_entry_emit(map, e, code, out, cap);
}

size_t bp_cmap_sequence_padded(const bp_cmap *map, uint32_t code, uint32_t *out, size_t cap) {
    if (!map || !out || cap == 0 || code > 0xFFu) return 0;
    const bp_entry *e = bp_find(map, code, 1);
    if (!e) {
        /* No one-byte mapping: accept the same value written with leading zero
         * bytes, as some simple-font ToUnicode CMaps do. The latest padded
         * statement wins; an exact key is never overridden by these. */
        for (unsigned nb = 2; nb <= 4; nb++) {
            if (!map->gcount[nb]) continue;
            const bp_entry *p = bp_find(map, code, nb);
            if (p && (!e || p->seq > e->seq)) e = p;
        }
    }
    if (!e) return 0;
    return bp_entry_emit(map, e, code, out, cap);
}

void bp_cmap_free(bp_cmap *map) {
    if (!map) return;
    bp_free_index(map);
    free(map->entries);
    free(map->pool);
    free(map);
}
