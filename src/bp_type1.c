/* SPDX-License-Identifier: AGPL-3.0-only */
/* Built-in Type 1 font program interpreter.
 *
 * PDF Type 1 fonts (FontFile) embed a PostScript font program whose outlines
 * live in eexec-encrypted CharStrings.  FreeType reads those when optional
 * libraries are enabled; this module is the fallback for the standalone build.
 * It understands PFA and PFB envelopes, private dictionaries, Subrs and the
 * Type 1 CharString operators, and emits real quadratic/cubic outlines into
 * the engine's path representation.  It is deliberately independent of any
 * particular document, font or test. */
#include "bp_type1.h"
#include "bp_encoding.h"

#define T1_MAX_GLYPHS 65535
#define T1_MAX_SUBRS 65536
#define T1_MAX_STACK 48
#define T1_MAX_CALL_DEPTH 16
#define T1_MAX_SEAC_DEPTH 4
#define T1_TOK_TEXT 256
#define T1_NAME_MAX 128

/* Adobe StandardEncoding, needed for seac accent lookups and as the default
 * built-in encoding when the program has no /Encoding of its own. */
static const char *const t1_std_names[256] = {
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    "space", "exclam", "quotedbl", "numbersign", "dollar", "percent", "ampersand", "quoteright",
    "parenleft", "parenright", "asterisk", "plus", "comma", "hyphen", "period", "slash",
    "zero", "one", "two", "three", "four", "five", "six", "seven",
    "eight", "nine", "colon", "semicolon", "less", "equal", "greater", "question",
    "at", "A", "B", "C", "D", "E", "F", "G",
    "H", "I", "J", "K", "L", "M", "N", "O",
    "P", "Q", "R", "S", "T", "U", "V", "W",
    "X", "Y", "Z", "bracketleft", "backslash", "bracketright", "asciicircum", "underscore",
    "quoteleft", "a", "b", "c", "d", "e", "f", "g",
    "h", "i", "j", "k", "l", "m", "n", "o",
    "p", "q", "r", "s", "t", "u", "v", "w",
    "x", "y", "z", "braceleft", "bar", "braceright", "asciitilde", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", "exclamdown", "cent", "sterling", "fraction", "yen", "florin", "section",
    "currency", "quotesingle", "quotedblleft", "guillemotleft", "guilsinglleft", "guilsinglright", "fi", "fl",
    ".notdef", "endash", "dagger", "daggerdbl", "periodcentered", ".notdef", "paragraph", "bullet",
    "quotesinglbase", "quotedblbase", "quotedblright", "guillemotright", "ellipsis", "perthousand", ".notdef", "questiondown",
    ".notdef", "grave", "acute", "circumflex", "tilde", "macron", "breve", "dotaccent",
    "dieresis", ".notdef", "ring", "cedilla", ".notdef", "hungarumlaut", "ogonek", "caron",
    "emdash", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", "AE", ".notdef", "ordfeminine", ".notdef", ".notdef", ".notdef", ".notdef",
    "Lslash", "Oslash", "OE", "ordmasculine", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", "ae", ".notdef", ".notdef", ".notdef", "dotlessi", ".notdef", ".notdef",
    "lslash", "oslash", "oe", "germandbls", ".notdef", ".notdef", ".notdef", ".notdef",
};

typedef struct {
    char *name;
    const uint8_t *raw;   /* into the decrypted eexec buffer while opening */
    size_t raw_len;
    uint8_t *data;        /* decrypted CharString owned by the font */
    size_t len;
    uint32_t uni;
} t1_glyph;

struct bp_type1 {
    t1_glyph *glyphs;
    int glyph_count, glyph_cap;
    uint8_t **subrs;
    size_t *subr_lens;
    int subr_count, subr_cap;
    bool subrs_owned;     /* subrs[] holds decrypted copies, not pointers into eexec */
    int enc_gid[256];
    bool enc_is_std;
    bool enc_set[256];
    char enc_names[256][T1_NAME_MAX];
    bp_mat fm;            /* 1000 * FontMatrix: CharString units -> 1000/em */
    int lenIV;
};

static bool t1_ws(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\0';
}

static int t1_hexval(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *t1_strdup(const char *s) {
    size_t n = strlen(s);
    char *d = malloc(n + 1);
    if (!d) return NULL;
    memcpy(d, s, n + 1);
    return d;
}

/* ------------------------------------------------------------------------
 * Generic PostScript token scanner (text portions only; binary RD data is
 * skipped by the private-dictionary parser below).
 * ------------------------------------------------------------------------ */
enum { T1_TOK_NONE, T1_TOK_WORD, T1_TOK_NAME, T1_TOK_NUM, T1_TOK_OTHER };

typedef struct {
    int kind;
    char text[T1_TOK_TEXT];
    long ival;
} t1_tok;

typedef struct {
    const uint8_t *p;
    size_t n, pos;
} t1_scan;

static bool t1_delim(uint8_t c) {
    return t1_ws(c) || c == '(' || c == ')' || c == '<' || c == '>' ||
           c == '[' || c == ']' || c == '{' || c == '}' || c == '/' || c == '%';
}

static bool t1_int_token(const char *s, long *out) {
    size_t i = 0;
    if (s[0] == '+' || s[0] == '-') i = 1;
    if (!s[i]) return false;
    for (size_t k = i; s[k]; k++)
        if (s[k] < '0' || s[k] > '9') return false;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (!end || *end) return false;
    *out = v;
    return true;
}

static bool t1_tok_next(t1_scan *s, t1_tok *t) {
    const uint8_t *p = s->p;
    size_t n = s->n, pos = s->pos;
    t->kind = T1_TOK_NONE;
    t->text[0] = 0;
    t->ival = 0;
    for (;;) {
        while (pos < n && t1_ws(p[pos])) pos++;
        if (pos < n && p[pos] == '%') {
            while (pos < n && p[pos] != '\n' && p[pos] != '\r') pos++;
            continue;
        }
        break;
    }
    if (pos >= n) { s->pos = pos; return false; }
    uint8_t c = p[pos];
    if (c == '/') {
        pos++;
        size_t k = 0;
        while (pos < n && !t1_delim(p[pos])) {
            if (k + 1 < T1_TOK_TEXT) t->text[k++] = (char)p[pos];
            pos++;
        }
        t->text[k] = 0;
        t->kind = T1_TOK_NAME;
        s->pos = pos;
        return true;
    }
    if (c == '(') {
        pos++;
        int depth = 1;
        while (pos < n && depth > 0) {
            uint8_t d = p[pos++];
            if (d == '\\' && pos < n) pos++;
            else if (d == '(') depth++;
            else if (d == ')') depth--;
        }
        t->kind = T1_TOK_OTHER;
        strcpy(t->text, "()");
        s->pos = pos;
        return true;
    }
    if (c == '<' && pos + 1 < n && p[pos + 1] == '<') {
        pos += 2;
        t->kind = T1_TOK_OTHER;
        strcpy(t->text, "<<");
        s->pos = pos;
        return true;
    }
    if (c == '<') {
        pos++;
        while (pos < n && p[pos] != '>') pos++;
        if (pos < n) pos++;
        t->kind = T1_TOK_OTHER;
        strcpy(t->text, "<>");
        s->pos = pos;
        return true;
    }
    if (c == ')' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}') {
        pos++;
        t->kind = T1_TOK_OTHER;
        t->text[0] = (char)c;
        t->text[1] = 0;
        s->pos = pos;
        return true;
    }
    size_t k = 0;
    while (pos < n && !t1_delim(p[pos])) {
        if (k + 1 < T1_TOK_TEXT) t->text[k++] = (char)p[pos];
        pos++;
    }
    t->text[k] = 0;
    if (t1_int_token(t->text, &t->ival)) t->kind = T1_TOK_NUM;
    else t->kind = T1_TOK_WORD;
    s->pos = pos;
    return true;
}

static bool t1_tok_real(const t1_tok *t, double *v) {
    if (t->kind == T1_TOK_NUM) { *v = (double)t->ival; return true; }
    if (t->kind != T1_TOK_WORD) return false;
    char *end = NULL;
    double d = strtod(t->text, &end);
    if (!end || end == t->text || *end || !isfinite(d)) return false;
    *v = d;
    return true;
}

/* ------------------------------------------------------------------------
 * Envelope extraction and eexec decryption
 * ------------------------------------------------------------------------ */
static uint8_t *t1_append(uint8_t *buf, size_t *len, size_t *cap,
                          const uint8_t *seg, size_t n) {
    if (n > (size_t)-1 - *len) return NULL;
    size_t need = *len + n;
    if (need > *cap) {
        size_t ncap = *cap ? *cap : 256;
        while (ncap < need) {
            if (ncap > ((size_t)-1) / 2) { ncap = need; break; }
            ncap *= 2;
        }
        uint8_t *nb = realloc(buf, ncap);
        if (!nb) return NULL;
        buf = nb;
        *cap = ncap;
    }
    memcpy(buf + *len, seg, n);
    *len = need;
    return buf;
}

/* eexec decryption: plain = c ^ (r >> 8), r = (c + r) * 52845 + 22719.
 * The first four decrypted bytes are random and discarded. */
static uint8_t *t1_eexec_plain(const uint8_t *enc, size_t n, size_t *out_len) {
    *out_len = 0;
    if (!enc || n <= 4) return NULL;
    uint8_t *plain = malloc(n);
    if (!plain) return NULL;
    uint32_t r = 55665;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = enc[i];
        plain[i] = (uint8_t)(c ^ (r >> 8));
        r = ((c + r) * 52845u + 22719u) & 0xffffu;
    }
    memmove(plain, plain + 4, n - 4);
    *out_len = n - 4;
    return plain;
}

static size_t t1_find_eexec(const uint8_t *p, size_t n, size_t from) {
    if (n < 5 || from > n - 5) return (size_t)-1;
    for (size_t i = from; i + 5 <= n; i++) {
        if (p[i] == 'e' && !memcmp(p + i, "eexec", 5) &&
            (i == 0 || t1_ws(p[i - 1])) && (i + 5 == n || t1_ws(p[i + 5])))
            return i;
    }
    return (size_t)-1;
}

/* Returns the decrypted eexec section of a PFA (ASCII hex) or raw binary
 * program starting at `epos`.  PFB is handled separately. */
static uint8_t *t1_pfa_eexec(const uint8_t *d, size_t n, size_t epos, size_t *out_len) {
    *out_len = 0;
    size_t i = epos + 5;
    if (i >= n) return NULL;
    size_t j = i;
    while (j < n && t1_ws(d[j])) j++;
    uint8_t *hex = NULL;
    size_t hex_len = 0, hex_cap = 0;
    size_t digits = 0;
    int hi = -1;
    for (size_t k = j; k < n; k++) {
        uint8_t c = d[k];
        if (t1_ws(c)) continue;
        int v = t1_hexval(c);
        if (v < 0) break;
        digits++;
        if (hi < 0) {
            hi = v;
        } else {
            uint8_t b = (uint8_t)((hi << 4) | v);
            hi = -1;
            uint8_t *nb = t1_append(hex, &hex_len, &hex_cap, &b, 1);
            if (!nb) { free(hex); return NULL; }
            hex = nb;
        }
    }
    /* A real PFA eexec payload is thousands of hex digits; random binary
     * data rarely starts with 32 hex digits, so this also recognises raw
     * binary programs written directly after a single whitespace byte. */
    if (digits >= 32 && hex_len > 0) {
        uint8_t *plain = t1_eexec_plain(hex, hex_len, out_len);
        free(hex);
        return plain;
    }
    free(hex);
    size_t s = i;
    if (s < n && t1_ws(d[s])) s++;
    return t1_eexec_plain(d + s, n - s, out_len);
}

/* Reads a PFB's type 1 (ASCII) and type 2 (binary eexec) segments. */
static bool t1_pfb_extract(const uint8_t *d, size_t n, uint8_t **clear, size_t *clear_len,
                           uint8_t **eexec, size_t *eexec_len) {
    size_t pos = 0, clen = 0, ccap = 0, elen = 0, ecap = 0;
    bool have_eexec = false;
    while (pos + 6 <= n && d[pos] == 0x80) {
        uint8_t type = d[pos + 1];
        uint32_t seglen = (uint32_t)d[pos + 2] | ((uint32_t)d[pos + 3] << 8) |
                          ((uint32_t)d[pos + 4] << 16) | ((uint32_t)d[pos + 5] << 24);
        pos += 6;
        if (seglen > n - pos) goto fail;
        if (type == 1) {
            uint8_t *nb = t1_append(*clear, &clen, &ccap, d + pos, seglen);
            if (!nb) goto fail;
            *clear = nb;
        } else if (type == 2) {
            uint8_t *nb = t1_append(*eexec, &elen, &ecap, d + pos, seglen);
            if (!nb) goto fail;
            *eexec = nb;
            have_eexec = true;
        }
        pos += seglen;
    }
    if (!have_eexec || elen == 0) goto fail;
    *clear_len = clen;
    *eexec_len = elen;
    return true;
fail:
    free(*clear); *clear = NULL;
    free(*eexec); *eexec = NULL;
    return false;
}

/* ------------------------------------------------------------------------
 * Cleartext font dictionary: /FontMatrix and /Encoding
 * ------------------------------------------------------------------------ */
static void t1_parse_clear(bp_type1 *f, const uint8_t *clear, size_t n) {
    t1_scan s = {clear, n, 0};
    t1_tok t;
    while (t1_tok_next(&s, &t)) {
        if (t.kind != T1_TOK_NAME) continue;
        if (!strcmp(t.text, "FontMatrix")) {
            double m[6];
            int got = 0;
            t1_tok x;
            while (got < 6 && t1_tok_next(&s, &x)) {
                if (x.kind == T1_TOK_OTHER && (!strcmp(x.text, "[") || !strcmp(x.text, "]")))
                    continue;
                double d;
                if (!t1_tok_real(&x, &d)) break;
                m[got++] = d;
            }
            if (got == 6) {
                bool ok = true;
                for (int i = 0; i < 6; i++) if (!isfinite(m[i])) ok = false;
                if (ok && fabs(m[0] * m[3] - m[1] * m[2]) > 1e-12) {
                    f->fm.a = m[0] * 1000.0; f->fm.b = m[1] * 1000.0;
                    f->fm.c = m[2] * 1000.0; f->fm.d = m[3] * 1000.0;
                    f->fm.e = m[4] * 1000.0; f->fm.f = m[5] * 1000.0;
                }
            }
        } else if (!strcmp(t.text, "Encoding")) {
            t1_tok v;
            if (!t1_tok_next(&s, &v)) continue;
            if ((v.kind == T1_TOK_WORD || v.kind == T1_TOK_NAME) &&
                !strcmp(v.text, "StandardEncoding")) {
                f->enc_is_std = true;
                continue;
            }
            if (v.kind != T1_TOK_NUM && !(v.kind == T1_TOK_WORD && !strcmp(v.text, "array")))
                continue; /* an unknown named encoding keeps StandardEncoding */
            f->enc_is_std = false;
            memset(f->enc_set, 0, sizeof f->enc_set);
            t1_tok x;
            while (t1_tok_next(&s, &x)) {
                if (x.kind == T1_TOK_WORD && (!strcmp(x.text, "readonly") || !strcmp(x.text, "def")))
                    break;
                if (x.kind == T1_TOK_WORD && !strcmp(x.text, "dup")) {
                    t1_tok code, nm, put;
                    if (!t1_tok_next(&s, &code) || code.kind != T1_TOK_NUM) continue;
                    if (!t1_tok_next(&s, &nm) || nm.kind != T1_TOK_NAME) continue;
                    if (!t1_tok_next(&s, &put) || put.kind != T1_TOK_WORD || strcmp(put.text, "put"))
                        continue;
                    if (code.ival >= 0 && code.ival < 256) {
                        size_t nl = strlen(nm.text);
                        if (nl >= T1_NAME_MAX) nl = T1_NAME_MAX - 1;
                        memcpy(f->enc_names[code.ival], nm.text, nl);
                        f->enc_names[code.ival][nl] = 0;
                        f->enc_set[code.ival] = true;
                    }
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------
 * Private dictionary: /lenIV, /Subrs and /CharStrings
 * ------------------------------------------------------------------------ */
static int t1_add_glyph(bp_type1 *f, const char *name, const uint8_t *raw, size_t raw_len) {
    if (!name || !*name || f->glyph_count >= T1_MAX_GLYPHS) return 0;
    if (f->glyph_count == f->glyph_cap) {
        int ncap = f->glyph_cap ? f->glyph_cap * 2 : 64;
        if (ncap > T1_MAX_GLYPHS) ncap = T1_MAX_GLYPHS;
        t1_glyph *ng = realloc(f->glyphs, (size_t)ncap * sizeof *ng);
        if (!ng) return 0;
        f->glyphs = ng;
        f->glyph_cap = ncap;
    }
    t1_glyph *g = &f->glyphs[f->glyph_count];
    memset(g, 0, sizeof *g);
    g->name = t1_strdup(name);
    if (!g->name) return 0;
    g->raw = raw;
    g->raw_len = raw_len;
    f->glyph_count++;
    return 1;
}

static int t1_add_subr(bp_type1 *f, int idx, const uint8_t *raw, size_t raw_len) {
    if (idx < 0 || idx >= T1_MAX_SUBRS) return 0;
    if (idx >= f->subr_cap) {
        int ncap = f->subr_cap ? f->subr_cap : 16;
        while (ncap <= idx) {
            if (ncap > T1_MAX_SUBRS / 2) { ncap = T1_MAX_SUBRS; break; }
            ncap *= 2;
        }
        if (ncap > T1_MAX_SUBRS) ncap = T1_MAX_SUBRS;
        uint8_t **nd = realloc(f->subrs, (size_t)ncap * sizeof *nd);
        if (!nd) return 0;
        f->subrs = nd;
        size_t *nl = realloc(f->subr_lens, (size_t)ncap * sizeof *nl);
        if (!nl) return 0;
        f->subr_lens = nl;
        for (int i = f->subr_cap; i < ncap; i++) {
            f->subrs[i] = NULL;
            f->subr_lens[i] = 0;
        }
        f->subr_cap = ncap;
    }
    if (!f->subrs[idx]) {
        f->subrs[idx] = (uint8_t *)raw;
        f->subr_lens[idx] = raw_len;
    }
    if (f->subr_count <= idx) f->subr_count = idx + 1;
    return 1;
}

/* Splits the decrypted eexec section into Subrs and CharStrings.  Binary
 * tokens (`<len> RD <bytes>` or `<len> -| <bytes>`) are consumed by their
 * declared length so arbitrary bytes inside them are never tokenised. */
static bool t1_parse_private(bp_type1 *f, const uint8_t *p, size_t n) {
    enum { ST_SCAN, ST_SUBRS, ST_CS_COUNT, ST_CS } state = ST_SCAN;
    t1_scan s = {p, n, 0};
    t1_tok t, prev, prev2;
    memset(&prev, 0, sizeof prev);
    memset(&prev2, 0, sizeof prev2);
    bool want_leniv = false;
    int lenIV = 4;
    long cs_declared = -1;
    int subr_next = 0;

    while (t1_tok_next(&s, &t)) {
        if (t.kind == T1_TOK_WORD && (!strcmp(t.text, "RD") || !strcmp(t.text, "-|")) &&
            prev.kind == T1_TOK_NUM && prev.ival >= 0) {
            long blen = prev.ival;
            size_t ds = s.pos;
            if (ds < n && t1_ws(p[ds])) ds++; /* the delimiter RD consumed */
            if ((size_t)blen > n - ds) break;
            const uint8_t *bd = p + ds;
            s.pos = ds + (size_t)blen;
            if (state == ST_SUBRS) {
                int idx = (prev2.kind == T1_TOK_NUM && prev2.ival >= 0) ? (int)prev2.ival : subr_next;
                if (!t1_add_subr(f, idx, bd, (size_t)blen)) return false;
                subr_next = idx + 1;
            } else if (state == ST_CS) {
                if (prev2.kind == T1_TOK_NAME && prev2.text[0]) {
                    if (!t1_add_glyph(f, prev2.text, bd, (size_t)blen)) return false;
                    if (cs_declared > 0 && f->glyph_count >= cs_declared) break;
                }
            }
            prev2.kind = T1_TOK_NONE;
            prev.kind = T1_TOK_NONE;
            continue;
        }
        if (want_leniv) {
            want_leniv = false;
            if (t.kind == T1_TOK_NUM && t.ival >= -1 && t.ival <= 65535) lenIV = (int)t.ival;
        }
        if (t.kind == T1_TOK_NAME) {
            if (!strcmp(t.text, "lenIV")) {
                want_leniv = true;
            } else if (state == ST_SCAN && !strcmp(t.text, "Subrs")) {
                state = ST_SUBRS;
                subr_next = 0;
            } else if ((state == ST_SCAN || state == ST_SUBRS) && !strcmp(t.text, "CharStrings")) {
                state = ST_CS_COUNT;
            }
        } else if (state == ST_CS_COUNT && t.kind == T1_TOK_NUM) {
            cs_declared = t.ival;
            state = ST_CS;
        } else if (state == ST_CS && t.kind == T1_TOK_WORD && !strcmp(t.text, "end") &&
                   f->glyph_count > 0) {
            break;
        }
        prev2 = prev;
        prev = t;
    }
    f->lenIV = lenIV;
    return f->glyph_count > 0;
}

/* ------------------------------------------------------------------------
 * CharString decryption and finishing
 * ------------------------------------------------------------------------ */
static uint8_t *t1_charstring_plain(const uint8_t *src, size_t n, int lenIV, size_t *out_len) {
    *out_len = 0;
    size_t alloc = n ? n : 1;
    uint8_t *o = malloc(alloc);
    if (!o) return NULL;
    if (lenIV < 0) {
        if (n) memcpy(o, src, n);
        *out_len = n;
        return o;
    }
    uint32_t r = 4330;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = src[i];
        o[i] = (uint8_t)(c ^ (r >> 8));
        r = ((c + r) * 52845u + 22719u) & 0xffffu;
    }
    size_t skip = (size_t)lenIV;
    if (skip > n) skip = n;
    if (n > skip) memmove(o, o + skip, n - skip);
    *out_len = n - skip;
    return o;
}

static int t1_find_gid(const bp_type1 *f, const char *name) {
    if (!f || !name) return -1;
    for (int i = 0; i < f->glyph_count; i++)
        if (f->glyphs[i].name && !strcmp(f->glyphs[i].name, name)) return i;
    return -1;
}

static bool t1_finish(bp_type1 *f) {
    if (f->glyph_count <= 0) return false;
    /* Keep glyph 0 as .notdef so callers that test `named_gid > 0` resolve
     * every other glyph by name / Unicode / code. */
    if (strcmp(f->glyphs[0].name, ".notdef") != 0) {
        int k = -1;
        for (int i = 1; i < f->glyph_count; i++)
            if (!strcmp(f->glyphs[i].name, ".notdef")) { k = i; break; }
        if (k > 0) {
            t1_glyph tmp = f->glyphs[0];
            f->glyphs[0] = f->glyphs[k];
            f->glyphs[k] = tmp;
        } else if (f->glyph_count < T1_MAX_GLYPHS) {
            if (f->glyph_count == f->glyph_cap) {
                int ncap = f->glyph_cap ? f->glyph_cap * 2 : 64;
                if (ncap > T1_MAX_GLYPHS) ncap = T1_MAX_GLYPHS;
                t1_glyph *ng = realloc(f->glyphs, (size_t)ncap * sizeof *ng);
                if (!ng) return false;
                f->glyphs = ng;
                f->glyph_cap = ncap;
            }
            memmove(f->glyphs + 1, f->glyphs, (size_t)f->glyph_count * sizeof *f->glyphs);
            f->glyph_count++;
            memset(&f->glyphs[0], 0, sizeof f->glyphs[0]);
            f->glyphs[0].name = t1_strdup(".notdef");
            if (!f->glyphs[0].name) return false;
        }
    }
    for (int i = 0; i < f->glyph_count; i++) {
        t1_glyph *g = &f->glyphs[i];
        g->data = t1_charstring_plain(g->raw, g->raw_len, f->lenIV, &g->len);
        if (!g->data) return false;
        g->raw = NULL;
        g->raw_len = 0;
        g->uni = g->name ? bp_encoding_glyph_unicode(g->name) : 0;
    }
    if (f->subr_count > 0) {
        uint8_t **owned = calloc((size_t)f->subr_count, sizeof *owned);
        size_t *owned_lens = calloc((size_t)f->subr_count, sizeof *owned_lens);
        if (!owned || !owned_lens) { free(owned); free(owned_lens); return false; }
        for (int i = 0; i < f->subr_count; i++) {
            if (!f->subrs[i]) continue;
            owned[i] = t1_charstring_plain(f->subrs[i], f->subr_lens[i], f->lenIV, &owned_lens[i]);
            if (!owned[i]) {
                for (int j = 0; j < i; j++) free(owned[j]);
                free(owned); free(owned_lens);
                return false;
            }
        }
        free(f->subrs);
        free(f->subr_lens);
        f->subrs = owned;
        f->subr_lens = owned_lens;
        f->subrs_owned = true;
    }
    for (int code = 0; code < 256; code++) {
        const char *nm = NULL;
        if (f->enc_is_std) nm = t1_std_names[code];
        else if (f->enc_set[code]) nm = f->enc_names[code];
        f->enc_gid[code] = -1;
        if (nm && *nm) {
            int g = t1_find_gid(f, nm);
            if (g >= 0) f->enc_gid[code] = g;
            else if (!strcmp(nm, ".notdef")) f->enc_gid[code] = 0;
        }
    }
    return true;
}

void bp_type1_close(bp_type1 *f) {
    if (!f) return;
    if (f->glyphs) {
        for (int i = 0; i < f->glyph_count; i++) {
            free(f->glyphs[i].name);
            if (f->glyphs[i].data != f->glyphs[i].raw) free(f->glyphs[i].data);
        }
        free(f->glyphs);
    }
    if (f->subrs) {
        if (f->subrs_owned)
            for (int i = 0; i < f->subr_count; i++) free(f->subrs[i]);
        free(f->subrs);
        free(f->subr_lens);
    }
    free(f);
}

static bp_type1 *t1_new(void) {
    bp_type1 *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->fm = (bp_mat){1.0, 0.0, 0.0, 1.0, 0.0, 0.0};
    f->enc_is_std = true;
    f->lenIV = 4;
    for (int i = 0; i < 256; i++) f->enc_gid[i] = -1;
    return f;
}

bp_type1 *bp_type1_open(const uint8_t *data, size_t len) {
    if (!data || len < 16) return NULL;
    if (data[0] == 0x80 && data[1] == 0x01) { /* PFB */
        uint8_t *clear = NULL, *eexec = NULL;
        size_t clen = 0, elen = 0, plen = 0;
        if (!t1_pfb_extract(data, len, &clear, &clen, &eexec, &elen)) return NULL;
        uint8_t *plain = t1_eexec_plain(eexec, elen, &plen);
        free(eexec);
        bp_type1 *f = t1_new();
        if (!f) { free(clear); free(plain); return NULL; }
        t1_parse_clear(f, clear, clen);
        free(clear);
        if (!plain || !t1_parse_private(f, plain, plen) || !t1_finish(f)) {
            free(plain);
            bp_type1_close(f);
            return NULL;
        }
        free(plain);
        return f;
    }
    /* PFA or raw binary eexec.  Try each eexec token: a comment or header
     * mentioning the word must not hide the real encrypted section. */
    size_t from = 0;
    while (from < len) {
        size_t epos = t1_find_eexec(data, len, from);
        if (epos == (size_t)-1) break;
        size_t plen = 0;
        uint8_t *plain = t1_pfa_eexec(data, len, epos, &plen);
        bp_type1 *f = plain ? t1_new() : NULL;
        if (f) {
            t1_parse_clear(f, data, epos);
            if (t1_parse_private(f, plain, plen) && t1_finish(f)) {
                free(plain);
                return f;
            }
            bp_type1_close(f);
        }
        free(plain);
        from = epos + 5;
    }
    return NULL;
}

/* ------------------------------------------------------------------------
 * CharString interpreter
 * ------------------------------------------------------------------------ */
typedef struct {
    bp_type1 *font;
    bp_path *path;
    bp_mat fm;
    double flat;
    double off_x, off_y;  /* seac accent displacement, CharString units */
    double x, y;          /* current point, CharString units */
    double lsb;           /* left side bearing from hsbw */
    double width;
    double st[T1_MAX_STACK];
    int sp;
    bool done;
    int flex_state;
    int flex_count;
    double flex_x[6], flex_y[6];
} t1_run;

static bool t1_push(t1_run *r, double v) {
    if (r->sp >= T1_MAX_STACK) r->sp = 0;
    r->st[r->sp++] = v;
    return true;
}

static void t1_map(const t1_run *r, double x, double y, double *ox, double *oy) {
    bp_mat_apply(r->fm, x + r->off_x, y + r->off_y, ox, oy);
}

static void t1_close_last(t1_run *r) {
    bp_path *p = r->path;
    if (p && p->sub_len > 0 && !BP_SUB_CLOSED(&p->subs[p->sub_len - 1]))
        bp_path_close(p);
}

static void t1_move_to(t1_run *r, double x, double y) {
    double ox, oy;
    t1_map(r, x, y, &ox, &oy);
    bp_path_move(r->path, ox, oy);
}

static void t1_line_to(t1_run *r, double x, double y) {
    double ox, oy;
    t1_map(r, x, y, &ox, &oy);
    bp_path_line(r->path, ox, oy);
}

static void t1_curve_to(t1_run *r, double x1, double y1, double x2, double y2,
                        double x3, double y3) {
    double ox1, oy1, ox2, oy2, ox3, oy3;
    t1_map(r, x1, y1, &ox1, &oy1);
    t1_map(r, x2, y2, &ox2, &oy2);
    t1_map(r, x3, y3, &ox3, &oy3);
    bp_path_cubic(r->path, ox1, oy1, ox2, oy2, ox3, oy3, r->flat);
}

static bool t1_render_glyph(bp_type1 *f, int gid, bp_path *path, bp_mat fm, double flat,
                            double off_x, double off_y, int depth);

static bool t1_seac(t1_run *r, double asb, double adx, double ady,
                    int bchar, int achar, bool add_lsb, int depth) {
    if (depth >= T1_MAX_SEAC_DEPTH) return false;
    if (bchar < 0 || bchar > 255 || achar < 0 || achar > 255) return false;
    const char *bn = t1_std_names[bchar], *an = t1_std_names[achar];
    if (!bn || !an || !strcmp(bn, ".notdef") || !strcmp(an, ".notdef")) return false;
    int bg = t1_find_gid(r->font, bn), ag = t1_find_gid(r->font, an);
    if (bg < 0 || ag < 0) return false;
    double dx = adx - asb + (add_lsb ? r->lsb : 0.0), dy = ady;
    if (!t1_render_glyph(r->font, bg, r->path, r->fm, r->flat,
                         r->off_x, r->off_y, depth + 1)) return false;
    if (!t1_render_glyph(r->font, ag, r->path, r->fm, r->flat,
                         r->off_x + dx, r->off_y + dy, depth + 1)) return false;
    return true;
}

static bool t1_exec(t1_run *r, const uint8_t *code, size_t len, int depth) {
    if (depth > T1_MAX_CALL_DEPTH) return false;
    size_t i = 0;
    while (i < len && !r->done) {
        uint8_t b = code[i++];
        if (b >= 32) {
            double v;
            if (b <= 246) {
                v = (double)b - 139.0;
            } else if (b <= 250) {
                if (i >= len) return false;
                v = (double)((int)b - 247) * 256.0 + (double)code[i++] + 108.0;
            } else if (b <= 254) {
                if (i >= len) return false;
                v = -((double)((int)b - 251) * 256.0 + (double)code[i++] + 108.0);
            } else {
                if (i + 4 > len) return false;
                int32_t s = ((int32_t)code[i] << 24) | ((int32_t)code[i + 1] << 16) |
                            ((int32_t)code[i + 2] << 8) | (int32_t)code[i + 3];
                i += 4;
                v = (double)s;
            }
            t1_push(r, v);
            continue;
        }
        double *a = (r->sp > 0) ? &r->st[r->sp] : NULL;
        switch (b) {
        case 13: /* hsbw: sbx wx */
            if (r->sp < 2) { r->sp = 0; break; }
            r->lsb = a[-2];
            r->width = a[-1];
            r->x = a[-2];
            r->y = 0.0;
            r->sp = 0;
            break;
        case 14: /* endchar, with the Type 2 style four operand seac form */
            if (r->sp >= 4) {
                double adx = a[-4], ady = a[-3];
                int bc = (int)a[-2], ac = (int)a[-1];
                r->sp = 0;
                if (!t1_seac(r, 0.0, adx, ady, bc, ac, false, depth)) return false;
            }
            t1_close_last(r);
            r->sp = 0;
            r->done = true;
            break;
        case 21: /* rmoveto */
            if (r->sp < 2) { r->sp = 0; break; }
            r->x += a[-2]; r->y += a[-1];
            if (!r->flex_state) { t1_close_last(r); t1_move_to(r, r->x, r->y); }
            r->sp = 0;
            break;
        case 22: /* hmoveto */
            if (r->sp < 1) { r->sp = 0; break; }
            r->x += a[-1];
            if (!r->flex_state) { t1_close_last(r); t1_move_to(r, r->x, r->y); }
            r->sp = 0;
            break;
        case 4: /* vmoveto */
            if (r->sp < 1) { r->sp = 0; break; }
            r->y += a[-1];
            if (!r->flex_state) { t1_close_last(r); t1_move_to(r, r->x, r->y); }
            r->sp = 0;
            break;
        case 5: /* rlineto */
            if (r->sp >= 2) {
                r->x += a[-2]; r->y += a[-1];
                t1_line_to(r, r->x, r->y);
            }
            r->sp = 0;
            break;
        case 6: /* hlineto */
            if (r->sp >= 1) {
                r->x += a[-1];
                t1_line_to(r, r->x, r->y);
            }
            r->sp = 0;
            break;
        case 7: /* vlineto */
            if (r->sp >= 1) {
                r->y += a[-1];
                t1_line_to(r, r->x, r->y);
            }
            r->sp = 0;
            break;
        case 8: /* rrcurveto */
            if (r->sp >= 6) {
                double x1 = r->x + a[-6], y1 = r->y + a[-5];
                double x2 = x1 + a[-4], y2 = y1 + a[-3];
                double x3 = x2 + a[-2], y3 = y2 + a[-1];
                t1_curve_to(r, x1, y1, x2, y2, x3, y3);
                r->x = x3; r->y = y3;
            }
            r->sp = 0;
            break;
        case 30: /* vhcurveto: dy1 dx2 dy2 dx3 */
            if (r->sp >= 4) {
                double x1 = r->x, y1 = r->y + a[-4];
                double x2 = x1 + a[-3], y2 = y1 + a[-2];
                double x3 = x2 + a[-1], y3 = y2;
                t1_curve_to(r, x1, y1, x2, y2, x3, y3);
                r->x = x3; r->y = y3;
            }
            r->sp = 0;
            break;
        case 31: /* hvcurveto: dx1 dx2 dy2 dy3 */
            if (r->sp >= 4) {
                double x1 = r->x + a[-4], y1 = r->y;
                double x2 = x1 + a[-3], y2 = y1 + a[-2];
                double x3 = x2, y3 = y2 + a[-1];
                t1_curve_to(r, x1, y1, x2, y2, x3, y3);
                r->x = x3; r->y = y3;
            }
            r->sp = 0;
            break;
        case 1:  /* hstem */
        case 3:  /* vstem */
            r->sp = 0;
            break;
        case 9:  /* closepath */
            t1_close_last(r);
            r->sp = 0;
            break;
        case 10: /* callsubr */
            if (r->sp < 1) { r->sp = 0; break; }
            {
                int idx = (int)r->st[--r->sp];
                if (idx < 0 || idx >= r->font->subr_count || !r->font->subrs[idx] ||
                    !t1_exec(r, r->font->subrs[idx], r->font->subr_lens[idx], depth + 1))
                    return false;
            }
            break;
        case 11: /* return */
            return true;
        case 12: { /* escaped operators */
            if (i >= len) return false;
            uint8_t e = code[i++];
            if (e == 16) { /* callothersubr: ... args arg_cnt subr_no */
                if (r->sp < 2) { r->sp = 0; break; }
                int subr_no = (int)r->st[r->sp - 1];
                int arg_cnt = (int)r->st[r->sp - 2];
                r->sp -= 2;
                if (arg_cnt < 0 || arg_cnt > r->sp) { r->sp = 0; break; }
                r->sp -= arg_cnt;
                if (subr_no == 1) { /* start flex */
                    r->flex_state = 1;
                    r->flex_count = 0;
                    if (r->path->sub_len == 0 || !r->path->has_cur) t1_move_to(r, r->x, r->y);
                } else if (subr_no == 2) { /* add one flex vector */
                    if (!r->flex_state) return false;
                    int idx = r->flex_count++;
                    if (idx > 0 && idx < 7) {
                        r->flex_x[idx - 1] = r->x;
                        r->flex_y[idx - 1] = r->y;
                    }
                } else if (subr_no == 0) { /* end flex */
                    if (r->flex_state && r->flex_count == 7) {
                        t1_curve_to(r, r->flex_x[0], r->flex_y[0], r->flex_x[1], r->flex_y[1],
                                    r->flex_x[2], r->flex_y[2]);
                        t1_curve_to(r, r->flex_x[3], r->flex_y[3], r->flex_x[4], r->flex_y[4],
                                    r->flex_x[5], r->flex_y[5]);
                        r->x = r->flex_x[5];
                        r->y = r->flex_y[5];
                        t1_push(r, r->x);
                        t1_push(r, r->y);
                    }
                    r->flex_state = 0;
                } else if (subr_no == 3) {
                    t1_push(r, 0.0);
                } else if (subr_no == 12 || subr_no == 13) {
                    r->sp = 0;
                }
                break;
            }
            if (e == 17) { /* pop */
                if (r->sp > 0) r->sp--;
                break;
            }
            if (e == 12) { /* div */
                if (r->sp >= 2) {
                    double db = r->st[r->sp - 1], da = r->st[r->sp - 2];
                    r->sp -= 2;
                    if (db != 0.0) t1_push(r, da / db);
                } else r->sp = 0;
                break;
            }
            if (e == 33) { /* setcurrentpoint: x y */
                if (r->sp >= 2) { r->x = a[-2]; r->y = a[-1]; }
                r->sp = 0;
                break;
            }
            if (e == 6) { /* seac: asb adx ady bchar achar */
                if (r->sp >= 5) {
                    double asb = a[-5], adx = a[-4], ady = a[-3];
                    int bc = (int)a[-2], ac = (int)a[-1];
                    r->sp = 0;
                    if (!t1_seac(r, asb, adx, ady, bc, ac, true, depth)) return false;
                } else r->sp = 0;
                break;
            }
            if (e == 9) { /* closepath */
                t1_close_last(r);
                r->sp = 0;
                break;
            }
            /* dotsection, hstem3, vstem3 and other hint operators: no
             * outline effect, but they consume their operands. */
            r->sp = 0;
            break;
        }
        default:
            r->sp = 0;
            break;
        }
    }
    return true;
}

static bool t1_render_glyph(bp_type1 *f, int gid, bp_path *path, bp_mat fm, double flat,
                            double off_x, double off_y, int depth) {
    if (gid < 0 || gid >= f->glyph_count) return false;
    t1_glyph *g = &f->glyphs[gid];
    t1_run r;
    memset(&r, 0, sizeof r);
    r.font = f;
    r.path = path;
    r.fm = fm;
    r.flat = flat;
    r.off_x = off_x;
    r.off_y = off_y;
    if (!g->data || g->len == 0) return true;
    return t1_exec(&r, g->data, g->len, depth);
}

int bp_type1_named_gid(const bp_type1 *f, const char *name) {
    if (!f || !name || !*name) return 0;
    int g = t1_find_gid(f, name);
    return g > 0 ? g : 0;
}

static int t1_resolve_gid(const bp_type1 *f, uint32_t unicode, unsigned code) {
    if (unicode) {
        for (int i = 0; i < f->glyph_count; i++) {
            if (f->glyphs[i].uni && f->glyphs[i].uni == unicode) return i;
        }
    }
    unsigned c = code;
    if (c >= 256 && unicode >= 0xf000 && unicode <= 0xf0ff) c = unicode & 0xffu;
    if (c < 256 && f->enc_gid[c] >= 0) return f->enc_gid[c];
    return -1;
}

int bp_type1_outline(bp_type1 *f, int gid, uint32_t unicode, unsigned code,
                     bp_path *out, double flatness, double *out_upem) {
    if (out_upem) *out_upem = 1000.0;
    if (!f || !out) return -1;
    int g = gid >= 0 ? gid : t1_resolve_gid(f, unicode, code);
    if (g < 0 || g >= f->glyph_count) return -1;
    bp_path_reset(out);
    double flat = flatness;
    if (!isfinite(flat) || flat <= 0.0) flat = 0.01;
    if (flat < 1e-4) flat = 1e-4;
    if (flat > 1e6) flat = 1e6;
    if (!t1_render_glyph(f, g, out, f->fm, flat, 0.0, 0.0, 0)) {
        bp_path_reset(out);
        return -1;
    }
    if (out->pt_len == 0 || out->sub_len == 0) return 0;
    return 1;
}
