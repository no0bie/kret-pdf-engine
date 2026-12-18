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
 * sorted and resolved into disjoint ranges, so lookup is a binary search.
 *
 * Bounds: the lexer and every block loop only move forward through the input;
 * strings longer than BP_TOK_MAX bytes are rejected instead of buffered; a
 * bfrange becomes a single range entry regardless of its span; the number of
 * mapping statements and the memory used are capped by BP_CMAP_MAX_RAW. */

#define BP_TOK_MAX 8u           /* decoded bytes kept per string token (4 UTF-16 code units) */
#define BP_CMAP_MAX_RAW 131072u /* mapping statements kept per CMap */

/* Raw mapping statement: source codes low..high of length nbytes, destination
 * held as an integer of `units` UTF-16 code units (for code c the value is
 * dst + (c - low), modulo 16 * units bits). */
typedef struct {
    uint64_t dst;
    uint32_t low, high;
    uint32_t seq; /* statement order; later statements win */
    uint8_t nbytes, units;
} bp_raw;

/* Resolved range: code c in low..high maps to dst + (c - low). */
typedef struct {
    uint64_t dst;
    uint32_t low, high;
    uint8_t nbytes, units;
} bp_entry;

struct bp_cmap {
    bp_entry *entries; /* sorted by (nbytes, low), ranges disjoint */
    size_t count;
};

/* ---------------------------------------------------------------- lexer -- */

typedef enum { TK_EOF = 0, TK_WORD, TK_HEX, TK_LSTR, TK_LBRACK, TK_RBRACK, TK_OTHER } bp_tk;

typedef struct {
    const uint8_t *s; /* TK_WORD text, points into the input */
    size_t slen;
    uint8_t bytes[BP_TOK_MAX];
    uint8_t n;        /* decoded string bytes, at most BP_TOK_MAX */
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
    memset(t, 0, sizeof *t);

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
    if (i >= n) { lx->pos = n; t->kind = TK_EOF; return; }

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
    uint32_t seq;
    int oom, stop;
} bp_builder;

static void bp_raw_add(bp_builder *b, uint32_t low, uint32_t high, uint8_t nbytes,
                       uint64_t dst, uint8_t units) {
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
    r->dst = dst;
    r->low = low;
    r->high = high;
    r->seq = b->seq++;
    r->nbytes = nbytes;
    r->units = units;
}

/* Source code: string of 1..4 bytes, big-endian. */
static int bp_src_code(const bp_tok *t, uint32_t *code, uint8_t *nbytes) {
    if ((t->kind != TK_HEX && t->kind != TK_LSTR) || t->overflow || t->n == 0 || t->n > 4) return 0;
    uint32_t v = 0;
    for (unsigned i = 0; i < t->n; i++) v = (v << 8) | t->bytes[i];
    *code = v;
    *nbytes = t->n;
    return 1;
}

/* Destination: string of 1..8 bytes read as UTF-16BE, so (n + 1) / 2 code
 * units with a zero pad byte implied when n is odd. */
static int bp_dst_val(const bp_tok *t, uint64_t *val, uint8_t *units) {
    if ((t->kind != TK_HEX && t->kind != TK_LSTR) || t->overflow || t->n == 0) return 0;
    uint64_t v = 0;
    for (unsigned i = 0; i < t->n; i++) v = (v << 8) | t->bytes[i];
    *val = v;
    *units = (uint8_t)((t->n + 1u) / 2u);
    return 1;
}

static void bp_parse_bfchar(bp_builder *b, bp_lex *lx) {
    bp_tok src, dst;
    uint32_t code = 0;
    uint8_t nb = 0, units = 0;
    uint64_t v = 0;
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
        if ((dst.kind == TK_HEX || dst.kind == TK_LSTR) && bp_src_code(&src, &code, &nb) &&
            bp_dst_val(&dst, &v, &units)) {
            bp_raw_add(b, code, code, nb, v, units);
            if (b->stop) return;
        }
    }
}

static void bp_parse_bfrange(bp_builder *b, bp_lex *lx) {
    bp_tok lo, hi, d, el;
    uint32_t c0 = 0, c1 = 0;
    uint64_t v = 0;
    uint8_t n0 = 0, n1 = 0, units = 0;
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
            uint64_t code = c0;
            for (;;) {
                bp_lex_next(lx, &el);
                if (el.kind == TK_EOF) return;
                if (el.kind == TK_RBRACK) break;
                if (bp_word(&el, "endbfrange")) return;
                if (el.kind == TK_HEX || el.kind == TK_LSTR) {
                    if (ok && code <= c1 && bp_dst_val(&el, &v, &units))
                        bp_raw_add(b, (uint32_t)code, (uint32_t)code, n0, v, units);
                    code++; /* every string element consumes one code, mapped or not */
                    if (b->stop) return;
                }
            }
            continue;
        }
        /* <lo> <hi> <dst>: one range; code lo + k maps to dst incremented by k. */
        if ((d.kind == TK_HEX || d.kind == TK_LSTR) && bp_src_code(&lo, &c0, &n0) &&
            bp_src_code(&hi, &c1, &n1) && n0 == n1 && bp_dst_val(&d, &v, &units)) {
            bp_raw_add(b, c0, c1, n0, v, units);
            if (b->stop) return;
        }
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

static uint64_t bp_mask(uint8_t units) {
    return units >= 4 ? ~(uint64_t)0 : (((uint64_t)1 << (16u * units)) - 1u);
}

/* Sort raw statements in place and sweep them per source length into disjoint
 * ranges. Where statements overlap, the latest one wins; a range split by a
 * later one yields up to two fragments, so the output holds at most 2 * n
 * entries. Returns 1 on success, 0 on allocation failure. */
static int bp_normalize(bp_raw *raw, size_t n, bp_entry **out, size_t *out_n) {
    size_t cap = 2 * n, cnt = 0, i = 0;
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
                o->dst = (w->dst + (x - w->low)) & bp_mask(w->units);
                o->low = (uint32_t)x;
                o->high = (uint32_t)(end - 1);
                o->nbytes = w->nbytes;
                o->units = w->units;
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
    if (b.oom || b.n == 0) { free(b.raw); return NULL; }

    bp_entry *entries = NULL;
    size_t count = 0;
    if (!bp_normalize(b.raw, b.n, &entries, &count)) {
        free(b.raw);
        return NULL;
    }
    free(b.raw);

    bp_cmap *map = malloc(sizeof *map);
    if (!map) { free(entries); return NULL; }
    map->entries = entries;
    map->count = count;
    return map;
}

/* First Unicode scalar of a destination held as `units` UTF-16 code units. */
static uint32_t bp_decode(uint64_t v, uint8_t units) {
    uint32_t hi = (uint32_t)((v >> (16u * (units - 1u))) & 0xFFFFu);
    if (hi >= 0xD800u && hi <= 0xDBFFu && units >= 2u) {
        uint32_t lo = (uint32_t)((v >> (16u * (units - 2u))) & 0xFFFFu);
        if (lo >= 0xDC00u && lo <= 0xDFFFu)
            return 0x10000u + ((hi - 0xD800u) << 10) + (lo - 0xDC00u);
    }
    return hi;
}

uint32_t bp_cmap_lookup(const bp_cmap *map, uint32_t code, int nbytes) {
    if (!map || nbytes < 1 || nbytes > 4 || map->count == 0) return 0;
    unsigned nb = (unsigned)nbytes;
    size_t lo = 0, hi = map->count;
    /* First entry with (nbytes, low) greater than (nb, code). */
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const bp_entry *e = &map->entries[mid];
        if (e->nbytes < nb || (e->nbytes == nb && e->low <= code)) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return 0;
    const bp_entry *e = &map->entries[lo - 1];
    if (e->nbytes != nb || code > e->high) return 0;
    uint64_t v = (e->dst + (uint64_t)(code - e->low)) & bp_mask(e->units);
    return bp_decode(v, e->units);
}

void bp_cmap_free(bp_cmap *map) {
    if (!map) return;
    free(map->entries);
    free(map);
}
