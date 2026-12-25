/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_cidmap.h"
#include "bp_cmap.h"
#include "bp_gb1_ucs2_data.h"

/* Bounded CID encoding CMap reader.
 *
 * A CMap program is PostScript-like text. This reader only executes the parts
 * that define a character-code encoding: codespace ranges, cidchar, cidrange,
 * notdefchar, notdefrange, WMode and usecmap. Everything else (CIDSystemInfo,
 * bfchar/bfrange, XUID, procedures) is tokenized and ignored. Tokens are read
 * with a forward-only lexer into a fixed-size token: no token is buffered
 * beyond its fixed capacity, hex strings keep only their first 4 bytes, and
 * names are capped at 127 bytes.
 *
 * Mappings are collected as raw ranges with a statement order. A sweep over
 * the range endpoints resolves overlaps (later statements win) into sorted,
 * disjoint ranges, so lookup is a binary search and a CMap with huge ranges
 * never gets expanded. Mappings and codespaces inherited through usecmap or
 * /UseCMap are read into the same builder first, so the new CMap overrides
 * them. */

#define CM_MAX_INPUT      (8u * 1024u * 1024u) /* bytes per CMap stream/file */
#define CM_MAX_RAW        262144u              /* raw mapping statements kept */
#define CM_MAX_CODESPACES 256u
#define CM_MAX_DEPTH      8                    /* usecmap nesting limit */
#define CM_NAME_MAX       127u

typedef struct {
    uint64_t low;  /* ((uint64_t)nbytes << 32) | first code */
    uint64_t high; /* ((uint64_t)nbytes << 32) | last code */
    uint32_t cid;  /* CID for code `low` */
} cm_range;

typedef struct {
    uint8_t nbytes;
    uint32_t low, high;
} cm_cs;

struct bp_cidmap {
    cm_range *maps; /* sorted, disjoint */
    size_t nmaps;
    cm_range *notdefs; /* sorted, disjoint, used when maps has no match */
    size_t nnotdefs;
    cm_cs cs[CM_MAX_CODESPACES];
    size_t ncs;
    bool vertical;
};

/* Raw mapping statement; `seq` is its statement order. */
typedef struct {
    uint32_t low, high;
    uint32_t cid;
    uint32_t seq;
    uint8_t nbytes;
} cm_raw;

typedef struct {
    cm_raw *maps;
    size_t nmaps, mapcap;
    cm_raw *notdefs;
    size_t nnotdefs, ndcap;
    size_t nraw; /* stored statements in both lists, capped at CM_MAX_RAW */
    cm_cs cs[CM_MAX_CODESPACES];
    size_t ncs;
    uint32_t seq;
    int wmode;
    bool failed; /* allocation failure */
} cm_build;

/* ---------------------------------------------------------------- lexer -- */

enum {
    CM_T_EOF = 0,
    CM_T_WORD,
    CM_T_NAME,
    CM_T_HEX,
    CM_T_STRING,
    CM_T_LBRACK,
    CM_T_RBRACK,
    CM_T_LBRACE,
    CM_T_RBRACE,
    CM_T_DICTBEGIN,
    CM_T_DICTEND,
    CM_T_OTHER
};

typedef struct {
    uint8_t kind;
    const uint8_t *word; /* CM_T_WORD: points into the input */
    size_t wlen;
    int64_t ival;
    bool is_int;
    char name[CM_NAME_MAX + 1]; /* CM_T_NAME, #xx escapes decoded */
    size_t nlen;
    bool nover; /* name longer than CM_NAME_MAX */
    uint8_t hb[4]; /* CM_T_HEX: first decoded bytes */
    size_t hn;
    bool hover; /* hex string longer than 4 bytes */
    bool hbad;  /* malformed/unterminated hex string */
} cm_tok;

typedef struct {
    const uint8_t *data;
    size_t len, pos;
    bool has_push;
    cm_tok push;
} cm_lex;

static bool cm_ws(uint8_t c) {
    return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32;
}

static bool cm_delim(uint8_t c) {
    return cm_ws(c) || c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '/' || c == '%';
}

static int cm_hexval(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool cm_parse_int(const uint8_t *s, size_t n, int64_t *out) {
    size_t i = 0;
    bool neg = false;
    if (i < n && (s[i] == '+' || s[i] == '-')) {
        neg = s[i] == '-';
        i++;
    }
    if (i >= n) return false;
    uint64_t v = 0;
    uint64_t lim = neg ? (uint64_t)INT64_MAX + 1u : (uint64_t)INT64_MAX;
    for (; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        uint64_t d = (uint64_t)(s[i] - '0');
        if (v > (lim - d) / 10u) return false;
        v = v * 10u + d;
    }
    if (neg) *out = v == (uint64_t)INT64_MAX + 1u ? INT64_MIN : -(int64_t)v;
    else *out = (int64_t)v;
    return true;
}

static cm_tok cm_scan(cm_lex *lx) {
    cm_tok t;
    memset(&t, 0, sizeof(t));
    const uint8_t *d = lx->data;
    size_t len = lx->len, pos = lx->pos;

    for (;;) {
        while (pos < len && cm_ws(d[pos])) pos++;
        if (pos < len && d[pos] == '%') {
            while (pos < len && d[pos] != '\r' && d[pos] != '\n') pos++;
            continue;
        }
        break;
    }
    if (pos >= len) {
        lx->pos = pos;
        t.kind = CM_T_EOF;
        return t;
    }

    uint8_t c = d[pos];
    if (c == '<') {
        if (pos + 1 < len && d[pos + 1] == '<') {
            pos += 2;
            t.kind = CM_T_DICTBEGIN;
        } else {
            pos++;
            t.kind = CM_T_HEX;
            int hi = -1;
            bool closed = false;
            while (pos < len) {
                uint8_t ch = d[pos++];
                if (ch == '>') {
                    closed = true;
                    break;
                }
                if (cm_ws(ch)) continue;
                int v = cm_hexval(ch);
                if (v < 0) {
                    t.hbad = true;
                    continue;
                }
                if (hi < 0) {
                    hi = v;
                } else {
                    uint8_t b = (uint8_t)((hi << 4) | v);
                    hi = -1;
                    if (t.hn < sizeof(t.hb)) t.hb[t.hn++] = b;
                    else t.hover = true;
                }
            }
            if (!closed) t.hbad = true;
            if (hi >= 0) { /* PDF pads a trailing odd nibble with 0 */
                uint8_t b = (uint8_t)(hi << 4);
                if (t.hn < sizeof(t.hb)) t.hb[t.hn++] = b;
                else t.hover = true;
            }
        }
    } else if (c == '>') {
        if (pos + 1 < len && d[pos + 1] == '>') {
            pos += 2;
            t.kind = CM_T_DICTEND;
        } else {
            pos++;
            t.kind = CM_T_OTHER;
        }
    } else if (c == '(') {
        pos++;
        int depth = 1;
        while (pos < len && depth > 0) {
            uint8_t ch = d[pos++];
            if (ch == '\\') {
                if (pos >= len) break;
                uint8_t e = d[pos++];
                if (e == '\r') {
                    if (pos < len && d[pos] == '\n') pos++;
                } else if (e >= '0' && e <= '7') {
                    int k = 1;
                    while (k < 3 && pos < len && d[pos] >= '0' && d[pos] <= '7') {
                        pos++;
                        k++;
                    }
                }
            } else if (ch == '(') {
                depth++;
            } else if (ch == ')') {
                depth--;
            }
        }
        t.kind = CM_T_STRING;
    } else if (c == '[') {
        pos++;
        t.kind = CM_T_LBRACK;
    } else if (c == ']') {
        pos++;
        t.kind = CM_T_RBRACK;
    } else if (c == '{') {
        pos++;
        t.kind = CM_T_LBRACE;
    } else if (c == '}') {
        pos++;
        t.kind = CM_T_RBRACE;
    } else if (c == '/') {
        pos++;
        t.kind = CM_T_NAME;
        while (pos < len && !cm_delim(d[pos])) {
            uint8_t ch = d[pos++];
            if (ch == '#' && pos + 1 < len) {
                int h1 = cm_hexval(d[pos]), h2 = cm_hexval(d[pos + 1]);
                if (h1 >= 0 && h2 >= 0) {
                    ch = (uint8_t)((h1 << 4) | h2);
                    pos += 2;
                }
            }
            if (t.nlen < CM_NAME_MAX) t.name[t.nlen++] = (char)ch;
            else t.nover = true;
        }
        t.name[t.nlen] = '\0';
    } else if (c == ')') {
        pos++;
        t.kind = CM_T_OTHER;
    } else {
        size_t st = pos;
        pos++;
        while (pos < len && !cm_delim(d[pos])) pos++;
        t.kind = CM_T_WORD;
        t.word = d + st;
        t.wlen = pos - st;
        if (cm_parse_int(t.word, t.wlen, &t.ival)) t.is_int = true;
    }

    lx->pos = pos;
    return t;
}

static cm_tok cm_next(cm_lex *lx) {
    if (lx->has_push) {
        lx->has_push = false;
        return lx->push;
    }
    return cm_scan(lx);
}

/* At most one token of pushback is used at any time. EOF is never pushed. */
static void cm_unread(cm_lex *lx, cm_tok t) {
    if (t.kind != CM_T_EOF) {
        lx->push = t;
        lx->has_push = true;
    }
}

static bool cm_word_eq(const cm_tok *t, const char *s) {
    size_t n = strlen(s);
    return t->kind == CM_T_WORD && t->wlen == n && memcmp(t->word, s, n) == 0;
}

static bool cm_name_tok_eq(const cm_tok *t, const char *s) {
    size_t n = strlen(s);
    return t->kind == CM_T_NAME && !t->nover && t->nlen == n && memcmp(t->name, s, n) == 0;
}

static bool cm_name_is(const char *name, size_t n, const char *s) {
    size_t l = strlen(s);
    return l == n && memcmp(name, s, l) == 0;
}

/* Predefined CMap names and usecmap names are file names in the system data
 * directories: allow only a conservative set of characters so a name from a
 * PDF can never become a path (no separators, no leading dot, no ".."). */
static bool cm_name_valid(const char *s, size_t n) {
    if (!s || n == 0 || n > CM_NAME_MAX) return false;
    if (s[0] == '.') return false;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.' || c == '+';
        if (!ok) return false;
    }
    for (size_t i = 0; i + 1 < n; i++) {
        if (s[i] == '.' && s[i + 1] == '.') return false;
    }
    return true;
}

/* --------------------------------------------------------------- builder -- */

static void cm_build_clear(cm_build *b) {
    free(b->maps);
    free(b->notdefs);
    b->maps = NULL;
    b->notdefs = NULL;
    b->nmaps = b->mapcap = b->nnotdefs = b->ndcap = 0;
}

static bool cm_grow_raw(cm_raw **arr, size_t *cap, size_t need) {
    if (need <= *cap) return true;
    size_t nc = *cap ? *cap * 2 : 256;
    while (nc < need) nc *= 2;
    if (nc > CM_MAX_RAW) nc = CM_MAX_RAW;
    if (nc < need || nc > SIZE_MAX / sizeof(**arr)) return false;
    cm_raw *p = (cm_raw *)realloc(*arr, nc * sizeof(*p));
    if (!p) return false;
    *arr = p;
    *cap = nc;
    return true;
}

static void cm_add_raw(cm_build *b, bool notdef, uint8_t nbytes, uint32_t low, uint32_t high,
                       uint32_t cid) {
    if (b->failed || b->nraw >= CM_MAX_RAW) return;
    cm_raw **arr = notdef ? &b->notdefs : &b->maps;
    size_t *cnt = notdef ? &b->nnotdefs : &b->nmaps;
    size_t *cap = notdef ? &b->ndcap : &b->mapcap;
    if (!cm_grow_raw(arr, cap, *cnt + 1)) {
        b->failed = true;
        return;
    }
    cm_raw *r = &(*arr)[(*cnt)++];
    r->low = low;
    r->high = high;
    r->cid = cid;
    r->nbytes = nbytes;
    r->seq = ++b->seq;
    b->nraw++;
}

static void cm_add_cs(cm_build *b, uint8_t nbytes, uint32_t low, uint32_t high) {
    if (nbytes < 1 || nbytes > 4 || low > high) return;
    for (size_t i = 0; i < b->ncs; i++) {
        if (b->cs[i].nbytes == nbytes && b->cs[i].low == low && b->cs[i].high == high) return;
    }
    if (b->ncs >= CM_MAX_CODESPACES) return;
    b->cs[b->ncs].nbytes = nbytes;
    b->cs[b->ncs].low = low;
    b->cs[b->ncs].high = high;
    b->ncs++;
}

static void cm_add_identity(cm_build *b, bool vertical) {
    cm_add_cs(b, 2, 0, 0xFFFFu);
    cm_add_raw(b, false, 2, 0, 0xFFFFu, 0);
    b->wmode = vertical ? 1 : 0;
}

/* Decode a hex-string token into a 1..4 byte code. */
static bool cm_hex_code(const cm_tok *t, uint32_t *val, uint8_t *nbytes) {
    if (t->kind != CM_T_HEX || t->hbad || t->hover || t->hn < 1 || t->hn > 4) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < t->hn; i++) v = (v << 8) | t->hb[i];
    *val = v;
    *nbytes = (uint8_t)t->hn;
    return true;
}

/* ----------------------------------------------------------- CMap blocks -- */

static void cm_skip_block(cm_lex *lx, const char *end) {
    for (;;) {
        cm_tok t = cm_next(lx);
        if (t.kind == CM_T_EOF || cm_word_eq(&t, end)) return;
    }
}

static void cm_block_cs(cm_build *b, cm_lex *lx) {
    for (;;) {
        cm_tok a = cm_next(lx);
        if (a.kind == CM_T_EOF || cm_word_eq(&a, "endcodespacerange")) return;
        if (a.kind != CM_T_HEX) continue;
        cm_tok c = cm_next(lx);
        if (c.kind == CM_T_EOF || cm_word_eq(&c, "endcodespacerange")) return;
        if (c.kind != CM_T_HEX) {
            cm_unread(lx, c);
            continue;
        }
        uint32_t lo = 0, hi = 0;
        uint8_t ln = 0, hn = 0;
        if (cm_hex_code(&a, &lo, &ln) && cm_hex_code(&c, &hi, &hn) && ln == hn && lo <= hi)
            cm_add_cs(b, ln, lo, hi);
    }
}

/* begincidchar / beginnotdefchar: <code> <cid> pairs. */
static void cm_block_pair(cm_build *b, cm_lex *lx, bool notdef, const char *end) {
    for (;;) {
        cm_tok a = cm_next(lx);
        if (a.kind == CM_T_EOF || cm_word_eq(&a, end)) return;
        if (a.kind != CM_T_HEX) continue;
        cm_tok d = cm_next(lx);
        if (d.kind == CM_T_EOF || cm_word_eq(&d, end)) return;
        if (d.kind != CM_T_WORD || !d.is_int) {
            cm_unread(lx, d);
            continue;
        }
        uint32_t code = 0;
        uint8_t nb = 0;
        if (!cm_hex_code(&a, &code, &nb)) continue;
        if (d.ival < 0 || (uint64_t)d.ival > 0xFFFFFFFFULL) continue;
        cm_add_raw(b, notdef, nb, code, code, (uint32_t)d.ival);
    }
}

/* begincidrange / beginnotdefrange: <low> <high> <cid> triples. */
static void cm_block_range(cm_build *b, cm_lex *lx, bool notdef, const char *end) {
    for (;;) {
        cm_tok a = cm_next(lx);
        if (a.kind == CM_T_EOF || cm_word_eq(&a, end)) return;
        if (a.kind != CM_T_HEX) continue;
        cm_tok h = cm_next(lx);
        if (h.kind == CM_T_EOF || cm_word_eq(&h, end)) return;
        if (h.kind != CM_T_HEX) {
            cm_unread(lx, h);
            continue;
        }
        cm_tok d = cm_next(lx);
        if (d.kind == CM_T_EOF || cm_word_eq(&d, end)) return;
        if (d.kind != CM_T_WORD || !d.is_int) {
            cm_unread(lx, d);
            continue;
        }
        uint32_t lo = 0, hi = 0;
        uint8_t ln = 0, hn = 0;
        if (!cm_hex_code(&a, &lo, &ln) || !cm_hex_code(&h, &hi, &hn)) continue;
        if (ln != hn || lo > hi) continue;
        if (d.ival < 0 || (uint64_t)d.ival > 0xFFFFFFFFULL) continue;
        cm_add_raw(b, notdef, ln, lo, hi, (uint32_t)d.ival);
    }
}

/* ---------------------------------------------------- predefined CMap data -- */

static bool cm_load_named(cm_build *b, const char *name, size_t nlen, const char *rel_dir,
                          int depth);
static bool cm_load_stream(cm_build *b, bp_doc *doc, bp_arena *arena, bp_val *stm, int depth);

static bool cm_path_join(char *dst, size_t cap, const char *dir, const char *sub, const char *name) {
    int n;
    if (sub && sub[0]) n = snprintf(dst, cap, "%s/%s/%s", dir, sub, name);
    else if (dir && dir[0]) n = snprintf(dst, cap, "%s/%s", dir, name);
    else n = snprintf(dst, cap, "%s", name);
    return n > 0 && (size_t)n < cap;
}

static void cm_dir_of(const char *path, char *dir, size_t cap) {
    size_t n = strlen(path);
    if (n >= cap) n = cap - 1;
    memcpy(dir, path, n);
    dir[n] = '\0';
    while (n > 0 && dir[n - 1] != '/') n--;
    if (n > 0) n--; /* drop the slash too */
    dir[n] = '\0';
}

/* Returns 1 when read, 0 when the file does not exist, -1 when it exists but
 * is unusable (empty, larger than CM_MAX_INPUT, or a read/allocation error). */
static int cm_read_file(const char *path, uint8_t **out, size_t *out_len) {
    *out = NULL;
    *out_len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    long sz = ftell(f);
    if (sz <= 0 || (unsigned long)sz > (unsigned long)CM_MAX_INPUT) {
        fclose(f);
        return -1;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return -1;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    int err = ferror(f);
    fclose(f);
    if (got != (size_t)sz || err) {
        free(buf);
        return -1;
    }
    *out = buf;
    *out_len = (size_t)sz;
    return 1;
}

static bool cm_parse_program(cm_build *b, const uint8_t *data, size_t len, const char *dir,
                             int depth);

static const char *const cm_roots[] = {
    "/usr/share/poppler/cMap",
    "/usr/local/share/poppler/cMap",
    "/opt/homebrew/share/poppler/cMap",
    "/usr/share/fonts/cmap",
    "/usr/local/share/fonts/cmap",
    "/usr/share/ghostscript/Resource/CMap",
    "/usr/share/ghostscript/shared/ghostscript/Resource/CMap",
    NULL
};
static const char *const cm_subs[] = {
    "", "Adobe-Japan1", "Adobe-Japan2", "Adobe-GB1", "Adobe-CNS1", "Adobe-Korea1", "Adobe-KR",
    NULL
};

static bool cm_load_file(cm_build *b, const char *name, const char *rel_dir, int depth) {
    const char *const *roots = cm_roots;
    const char *const *subs = cm_subs;
    char path[1024];
    uint8_t *buf = NULL;
    size_t len = 0;
    int rc;

    if (rel_dir && rel_dir[0]) {
        if (!cm_path_join(path, sizeof(path), rel_dir, NULL, name)) return false;
        rc = cm_read_file(path, &buf, &len);
        if (rc > 0) goto loaded;
    }
    for (size_t ri = 0; roots[ri]; ri++) {
        for (size_t si = 0; subs[si]; si++) {
            if (!cm_path_join(path, sizeof(path), roots[ri], subs[si], name)) continue;
            rc = cm_read_file(path, &buf, &len);
            if (rc > 0) goto loaded;
        }
    }
    return false;

loaded: {
    char dir[1024];
    cm_dir_of(path, dir, sizeof(dir));
    bool ok = cm_parse_program(b, buf, len, dir, depth);
    free(buf);
    return ok && !b->failed;
}
}

static void cm_add_rksj(cm_build *b, bool vertical) {
    cm_add_cs(b, 1, 0x00u, 0x7Fu);
    cm_add_cs(b, 1, 0xA0u, 0xDFu);
    cm_add_cs(b, 2, 0x8140u, 0x9FFCu);
    cm_add_cs(b, 2, 0xE040u, 0xFCFCu);
    /* 1-byte ASCII 0x20..0x7E -> Adobe-Japan1 CID 1..95 */
    cm_add_raw(b, false, 1, 0x20u, 0x7Eu, 1u);
    /* 2-byte Shift-JIS fullwidth digits, Latin, Hiragana, Katakana */
    cm_add_raw(b, false, 2, 0x824Fu, 0x8258u, 771u);
    cm_add_raw(b, false, 2, 0x8260u, 0x8279u, 781u);
    cm_add_raw(b, false, 2, 0x8281u, 0x829Au, 807u);
    cm_add_raw(b, false, 2, 0x829Fu, 0x82F1u, 842u);
    cm_add_raw(b, false, 2, 0x8340u, 0x837Eu, 925u);
    cm_add_raw(b, false, 2, 0x8380u, 0x8396u, 988u);
    b->wmode = vertical ? 1 : 0;
}

static bool cm_load_named(cm_build *b, const char *name, size_t nlen, const char *rel_dir,
                          int depth) {
    if (b->failed || depth > CM_MAX_DEPTH) return false;
    if (!cm_name_valid(name, nlen)) return false;
    if (cm_name_is(name, nlen, "Identity-H")) {
        cm_add_identity(b, false);
        return !b->failed;
    }
    if (cm_name_is(name, nlen, "Identity-V")) {
        cm_add_identity(b, true);
        return !b->failed;
    }
    char nm[CM_NAME_MAX + 1];
    memcpy(nm, name, nlen);
    nm[nlen] = '\0';
    if (cm_load_file(b, nm, rel_dir, depth)) return true;
    if (cm_name_is(name, nlen, "90ms-RKSJ-V") || cm_name_is(name, nlen, "90msp-RKSJ-V")) {
        cm_add_rksj(b, true);
        return !b->failed;
    }
    if (cm_name_is(name, nlen, "90ms-RKSJ-H") || cm_name_is(name, nlen, "90msp-RKSJ-H")) {
        cm_add_rksj(b, false);
        return !b->failed;
    }
    return false;
}

/* Read a CMap stream: first its dictionary's /UseCMap base (name or stream),
 * then its own program. */
static bool cm_load_stream(cm_build *b, bp_doc *doc, bp_arena *arena, bp_val *stm, int depth) {
    if (b->failed || depth > CM_MAX_DEPTH) return false;
    if (!doc || !arena || !stm || stm->type != BP_VAL_STREAM) return false;

    size_t len = 0;
    uint8_t *buf = bp_decode_stream(doc, arena, stm, &len);
    if (!buf) return false;
    if (len > CM_MAX_INPUT) {
        free(buf);
        return false;
    }

    bp_val *dict = stm->u.stream.dict;
    bp_val *um = dict ? bp_dict_get_resolved(doc, arena, dict, "UseCMap") : NULL;
    if (um && um->type == BP_VAL_NAME) {
        if (!um->u.str.s || !cm_load_named(b, um->u.str.s, um->u.str.len, NULL, depth + 1)) {
            free(buf);
            return false;
        }
    } else if (um && um->type == BP_VAL_STREAM) {
        if (!cm_load_stream(b, doc, arena, um, depth + 1)) {
            free(buf);
            return false;
        }
    }

    bool ok = true;
    if (len > 0 && !b->failed) ok = cm_parse_program(b, buf, len, NULL, depth);
    free(buf);
    return ok && !b->failed;
}

/* ------------------------------------------------------------- program -- */

static bool cm_parse_program(cm_build *b, const uint8_t *data, size_t len, const char *dir,
                             int depth) {
    cm_lex lx;
    memset(&lx, 0, sizeof(lx));
    lx.data = data;
    lx.len = len;

    for (;;) {
        if (b->failed) return false;
        cm_tok t = cm_next(&lx);
        if (t.kind == CM_T_EOF) break;
        if (t.kind == CM_T_NAME) {
            cm_tok p = cm_next(&lx);
            if (cm_word_eq(&p, "usecmap")) {
                if (t.nover || !cm_name_valid(t.name, t.nlen)) return false;
                if (!cm_load_named(b, t.name, t.nlen, dir, depth + 1)) return false;
            } else if (cm_name_tok_eq(&t, "WMode")) {
                if (p.kind == CM_T_WORD && p.is_int) b->wmode = p.ival != 0 ? 1 : 0;
                else cm_unread(&lx, p);
            } else {
                cm_unread(&lx, p);
            }
        } else if (t.kind == CM_T_WORD) {
            if (cm_word_eq(&t, "begincodespacerange")) cm_block_cs(b, &lx);
            else if (cm_word_eq(&t, "begincidchar")) cm_block_pair(b, &lx, false, "endcidchar");
            else if (cm_word_eq(&t, "begincidrange")) cm_block_range(b, &lx, false, "endcidrange");
            else if (cm_word_eq(&t, "beginnotdefchar")) cm_block_pair(b, &lx, true, "endnotdefchar");
            else if (cm_word_eq(&t, "beginnotdefrange"))
                cm_block_range(b, &lx, true, "endnotdefrange");
            else if (cm_word_eq(&t, "beginbfchar")) cm_skip_block(&lx, "endbfchar");
            else if (cm_word_eq(&t, "beginbfrange")) cm_skip_block(&lx, "endbfrange");
        }
    }
    return !b->failed;
}

/* ---------------------------------------------------- resolve raw ranges -- */

static int cm_raw_cmp(const void *pa, const void *pb) {
    const cm_raw *a = (const cm_raw *)pa;
    const cm_raw *b = (const cm_raw *)pb;
    if (a->nbytes != b->nbytes) return a->nbytes < b->nbytes ? -1 : 1;
    if (a->low != b->low) return a->low < b->low ? -1 : 1;
    if (a->seq != b->seq) return a->seq < b->seq ? -1 : 1;
    return 0;
}

static int cm_u64_cmp(const void *pa, const void *pb) {
    uint64_t a = *(const uint64_t *)pa;
    uint64_t b = *(const uint64_t *)pb;
    return (a > b) - (a < b);
}

/* Max-heap of raw indices ordered by statement order. */
static void cm_heap_push(uint32_t *heap, size_t *hn, uint32_t val, const cm_raw *raw) {
    size_t i = (*hn)++;
    heap[i] = val;
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (raw[heap[p]].seq >= raw[heap[i]].seq) break;
        uint32_t tmp = heap[p];
        heap[p] = heap[i];
        heap[i] = tmp;
        i = p;
    }
}

static void cm_heap_pop(uint32_t *heap, size_t *hn, const cm_raw *raw) {
    uint32_t last = heap[--(*hn)];
    if (*hn == 0) return;
    size_t i = 0;
    for (;;) {
        size_t l = 2 * i + 1;
        if (l >= *hn) break;
        size_t r = l + 1;
        size_t best = l;
        if (r < *hn && raw[heap[r]].seq > raw[heap[l]].seq) best = r;
        if (raw[heap[best]].seq <= raw[last].seq) break;
        heap[i] = heap[best];
        i = best;
    }
    heap[i] = last;
}

static bool cm_emit(cm_range **res, size_t *rn, size_t *cap, uint64_t lowk, uint64_t highk,
                    uint64_t cid0) {
    if (*rn) {
        cm_range *last = &(*res)[*rn - 1];
        if (last->high + 1 == lowk && (uint64_t)last->cid + (lowk - last->low) == cid0) {
            last->high = highk;
            return true;
        }
    }
    if (*rn == *cap) {
        size_t nc = *cap ? *cap * 2 : 64;
        if (nc < *cap || nc > SIZE_MAX / sizeof(**res)) return false;
        cm_range *p = (cm_range *)realloc(*res, nc * sizeof(*p));
        if (!p) return false;
        *res = p;
        *cap = nc;
    }
    (*res)[*rn].low = lowk;
    (*res)[*rn].high = highk;
    (*res)[*rn].cid = (uint32_t)cid0;
    (*rn)++;
    return true;
}

/* Turn overlapping raw statements into sorted disjoint ranges. For each
 * byte-length group a sweep over all endpoints paints every segment with the
 * highest-sequence statement covering it, then adjacent segments with a
 * continuous CID are coalesced. O(n log n) in the number of raw statements,
 * independent of how wide the ranges are. */
static bool cm_resolve(cm_raw *raw, size_t n, cm_range **out, size_t *out_n) {
    *out = NULL;
    *out_n = 0;
    if (n == 0) return true;
    if (n > CM_MAX_RAW) return false;

    qsort(raw, n, sizeof(*raw), cm_raw_cmp);

    cm_range *res = NULL;
    size_t rn = 0, cap = 0;
    size_t start = 0;
    while (start < n) {
        uint8_t nb = raw[start].nbytes;
        size_t end = start + 1;
        while (end < n && raw[end].nbytes == nb) end++;
        size_t g = end - start;
        cm_raw *grp = raw + start;

        uint64_t *coords = (uint64_t *)malloc(2u * g * sizeof(uint64_t));
        uint32_t *heap = (uint32_t *)malloc(g * sizeof(uint32_t));
        if (!coords || !heap) {
            free(coords);
            free(heap);
            free(res);
            return false;
        }
        for (size_t i = 0; i < g; i++) {
            coords[2 * i] = grp[i].low;
            coords[2 * i + 1] = (uint64_t)grp[i].high + 1u;
        }
        qsort(coords, 2 * g, sizeof(uint64_t), cm_u64_cmp);
        size_t nc = 0;
        for (size_t i = 0; i < 2 * g; i++) {
            if (nc == 0 || coords[i] != coords[nc - 1]) coords[nc++] = coords[i];
        }

        size_t hn = 0, next_push = 0;
        for (size_t ci = 0; ci + 1 < nc; ci++) {
            uint64_t x = coords[ci], nx = coords[ci + 1];
            while (next_push < g && (uint64_t)grp[next_push].low <= x)
                cm_heap_push(heap, &hn, (uint32_t)next_push++, grp);
            while (hn && (uint64_t)grp[heap[0]].high < x) cm_heap_pop(heap, &hn, grp);
            if (hn == 0 || nx <= x) continue;
            if (x > 0xFFFFFFFFULL || nx - 1u > 0xFFFFFFFFULL) continue;
            const cm_raw *w = &grp[heap[0]];
            uint64_t cid0 = (uint64_t)w->cid + (x - (uint64_t)w->low);
            if (cid0 > 0xFFFFFFFFULL) continue;
            uint64_t lowk = ((uint64_t)nb << 32) | x;
            uint64_t highk = ((uint64_t)nb << 32) | (nx - 1u);
            if (!cm_emit(&res, &rn, &cap, lowk, highk, cid0)) {
                free(coords);
                free(heap);
                free(res);
                return false;
            }
        }
        free(coords);
        free(heap);
        start = end;
    }
    *out = res;
    *out_n = rn;
    return true;
}

/* --------------------------------------------------------------- lookup -- */

static bool cm_lookup(const cm_range *arr, size_t n, uint64_t key, uint32_t *cid) {
    size_t lo = 0, hi = n;
    /* first index whose low is greater than key */
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (arr[mid].low <= key) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return false;
    const cm_range *e = &arr[lo - 1];
    if (key > e->high) return false;
    uint64_t v = (uint64_t)e->cid + (key - e->low);
    if (v > 0xFFFFFFFFULL) return false;
    *cid = (uint32_t)v;
    return true;
}

/* Shortest codespace range that the leading bytes match completely. */
static int cm_match_code(const bp_cidmap *m, const uint8_t *bytes, size_t len, uint32_t *code) {
    unsigned best_len = 0;
    uint32_t best_code = 0;
    for (size_t i = 0; i < m->ncs; i++) {
        const cm_cs *cs = &m->cs[i];
        unsigned l = cs->nbytes;
        if (l < 1 || l > 4 || l > len || (best_len && l >= best_len)) continue;
        bool ok = true;
        uint32_t v = 0;
        for (unsigned j = 0; j < l; j++) {
            unsigned shift = 8u * (l - 1u - j);
            uint8_t lo = (uint8_t)(cs->low >> shift);
            uint8_t hi = (uint8_t)(cs->high >> shift);
            if (bytes[j] < lo || bytes[j] > hi) {
                ok = false;
                break;
            }
            v = (v << 8) | bytes[j];
        }
        if (ok) {
            best_len = l;
            best_code = v;
        }
    }
    if (!best_len) return 0;
    *code = best_code;
    return (int)best_len;
}

/* ------------------------------------------------------------------ API -- */

bp_cidmap *bp_cidmap_create(bp_doc *doc, bp_arena *arena, bp_val *encoding) {
    if (!encoding) return NULL;
    if (encoding->type == BP_VAL_REF) {
        if (!doc || !arena) return NULL;
        encoding = bp_resolve(doc, arena, encoding);
    }
    if (!encoding) return NULL;

    cm_build b;
    memset(&b, 0, sizeof(b));
    bool ok = false;

    if (encoding->type == BP_VAL_NAME) {
        if (!encoding->u.str.s) return NULL;
        ok = cm_load_named(&b, encoding->u.str.s, encoding->u.str.len, NULL, 0);
    } else if (encoding->type == BP_VAL_STREAM) {
        ok = cm_load_stream(&b, doc, arena, encoding, 0);
    } else {
        return NULL;
    }

    if (!ok || b.failed) {
        cm_build_clear(&b);
        return NULL;
    }
    if (b.nraw == 0 && b.ncs == 0) {
        cm_build_clear(&b);
        return NULL;
    }

    /* A CMap that lists mappings but no codespacerange: derive full-range
     * codespaces for the byte lengths it uses (shortest length wins). */
    if (b.ncs == 0) {
        bool seen[5] = {false, false, false, false, false};
        for (size_t i = 0; i < b.nmaps; i++) {
            if (b.maps[i].nbytes <= 4) seen[b.maps[i].nbytes] = true;
        }
        for (size_t i = 0; i < b.nnotdefs; i++) {
            if (b.notdefs[i].nbytes <= 4) seen[b.notdefs[i].nbytes] = true;
        }
        for (uint8_t nb = 1; nb <= 4; nb++) {
            if (!seen[nb]) continue;
            uint32_t hi = nb == 4 ? 0xFFFFFFFFu : ((1u << (8u * nb)) - 1u);
            cm_add_cs(&b, nb, 0, hi);
        }
    }

    bp_cidmap *m = (bp_cidmap *)calloc(1, sizeof(*m));
    if (!m) {
        cm_build_clear(&b);
        return NULL;
    }
    m->vertical = b.wmode != 0;
    m->ncs = b.ncs;
    if (b.ncs) memcpy(m->cs, b.cs, b.ncs * sizeof(b.cs[0]));

    if (!cm_resolve(b.maps, b.nmaps, &m->maps, &m->nmaps) ||
        !cm_resolve(b.notdefs, b.nnotdefs, &m->notdefs, &m->nnotdefs)) {
        bp_cidmap_free(m);
        cm_build_clear(&b);
        return NULL;
    }
    cm_build_clear(&b);
    return m;
}

int bp_cidmap_next(const bp_cidmap *map, const uint8_t *bytes, size_t len, uint32_t *code,
                   unsigned *cid) {
    if (code) *code = 0;
    if (cid) *cid = 0;
    if (!map || !bytes || len == 0) return 0;

    uint32_t c = 0;
    int consumed = cm_match_code(map, bytes, len, &c);
    if (consumed <= 0) return 0;

    uint64_t key = ((uint64_t)(unsigned)consumed << 32) | c;
    uint32_t out = 0;
    if (map->nmaps && cm_lookup(map->maps, map->nmaps, key, &out)) {
        /* mapped */
    } else if (map->nnotdefs && cm_lookup(map->notdefs, map->nnotdefs, key, &out)) {
        /* notdef range CID */
    }
    if (code) *code = c;
    if (cid) *cid = (unsigned)out;
    return consumed;
}

bool bp_cidmap_vertical(const bp_cidmap *map) {
    return map && map->vertical;
}

void bp_cidmap_free(bp_cidmap *map) {
    if (!map) return;
    free(map->maps);
    free(map->notdefs);
    free(map);
}

bool bp_cidmap_is_gb1(const char *registry, size_t registry_len,
                      const char *ordering, size_t ordering_len) {
    return registry && ordering && registry_len == 5 && ordering_len == 3 &&
           !memcmp(registry, "Adobe", 5) && !memcmp(ordering, "GB1", 3);
}

/* ------------------------------------------------- embedded Adobe-GB1 --- */

/* The run stream is stored as Base64 to keep the source small; decode one
 * byte at a time and only the bytes a lookup walks over. */
static unsigned gb1_b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return (unsigned)(c - 'A');
    if (c >= 'a' && c <= 'z') return (unsigned)(c - 'a' + 26);
    if (c >= '0' && c <= '9') return (unsigned)(c - '0' + 52);
    return c == '+' ? 62u : 63u;
}

static uint8_t gb1_run_byte(size_t i) {
    size_t q = (i / 3u) * 4u;
    uint32_t v = (gb1_b64_val(gb1_runs_b64[q]) << 18) |
                 (gb1_b64_val(gb1_runs_b64[q + 1]) << 12) |
                 (gb1_b64_val(gb1_runs_b64[q + 2]) << 6) |
                 gb1_b64_val(gb1_runs_b64[q + 3]);
    return (uint8_t)(v >> (16u - 8u * (i % 3u)));
}

static uint32_t gb1_uvar(size_t *off) {
    uint32_t v = 0;
    unsigned shift = 0;
    for (;;) {
        uint8_t b = gb1_run_byte((*off)++);
        v |= (uint32_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u) || shift >= 28) return v;
        shift += 7;
    }
}

static int32_t gb1_svar(size_t *off) {
    uint32_t z = gb1_uvar(off);
    int32_t v = (int32_t)(z >> 1);
    return (z & 1u) ? -v - 1 : v;
}

static bool gb1_extra(unsigned cid) {
    for (size_t i = 0; i < sizeof gb1_extra_cid / sizeof gb1_extra_cid[0]; i++)
        if (gb1_extra_cid[i] == cid) return true;
    return false;
}

size_t bp_cidmap_gb1_unicode(unsigned cid, uint32_t *out, size_t cap) {
    if (!out || !cap || cid > BP_GB1_UCS2_CID_MAX) return 0;
    const bp_gb1_page *pg = &gb1_pages[cid >> 8];
    size_t off = pg->off;
    uint32_t start = pg->first;
    int32_t prev = (int32_t)pg->prev;
    for (;;) {
        if (off >= BP_GB1_UCS2_RUN_BYTES) return 0;
        int32_t d = gb1_svar(&off);
        uint32_t len = gb1_uvar(&off) + 1u;
        uint32_t first = (uint32_t)(prev + d);
        if (cid < start + len) {
            out[0] = first + (cid - start);
            if (gb1_extra(cid) && cap > 1) {
                out[1] = 0xfe00u;
                return 2;
            }
            return 1;
        }
        start += len;
        prev = (int32_t)(first + len - 1u);
    }
}

bp_cmap *bp_cidmap_collection_unicode(const char *registry, size_t registry_len,
                                      const char *ordering, size_t ordering_len) {
    if (!cm_name_valid(registry, registry_len) || !cm_name_valid(ordering, ordering_len))
        return NULL;
    if (cm_name_is(ordering, ordering_len, "Identity")) return NULL;
    /* Adobe-GB1 is embedded (bp_cidmap_gb1_unicode); never take a system copy
     * for it, so extraction cannot silently depend on installed CMap data. */
    if (bp_cidmap_is_gb1(registry, registry_len, ordering, ordering_len)) return NULL;
    char name[CM_NAME_MAX + 1];
    int n = snprintf(name, sizeof(name), "%.*s-%.*s-UCS2", (int)registry_len, registry,
                     (int)ordering_len, ordering);
    if (n <= 0 || (size_t)n > CM_NAME_MAX) return NULL;

    char path[1024];
    uint8_t *buf = NULL;
    size_t len = 0;
    for (size_t ri = 0; cm_roots[ri] && !buf; ri++) {
        for (size_t si = 0; cm_subs[si] && !buf; si++) {
            if (!cm_path_join(path, sizeof(path), cm_roots[ri], cm_subs[si], name)) continue;
            if (cm_read_file(path, &buf, &len) > 0) break;
        }
    }
    if (!buf) return NULL;
    bp_cmap *map = bp_cmap_parse(buf, len);
    free(buf);
    return map;
}
