/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_encoding.h"
#include "bp_docfonts.h"
#include "bp_encoding_data.h"

uint32_t bp_glyph_name_unicode(const char *s) {
    size_t n = strcspn(s, ".");
    if (n == 1) return (unsigned char)*s;
    if (n > 63 || !n) return 0;
    char key[64];
    memcpy(key, s, n);
    key[n] = 0;
    if ((n == 7 && !strncmp(key, "uni", 3)) || (n >= 5 && n <= 7 && *key == 'u')) {
        char *end;
        unsigned long c = strtoul(key + (!strncmp(key, "uni", 3) ? 3 : 1), &end, 16);
        if (!*end && c <= 0x10ffff) return (uint32_t)c;
    }
    if (!strcmp(key, "f_i")) return 0xfb01;
    if (!strcmp(key, "f_l")) return 0xfb02;
    if (!strcmp(key, "f_f")) return 0xfb00;
    if (!strcmp(key, "f_f_i")) return 0xfb03;
    if (!strcmp(key, "f_f_l")) return 0xfb04;
    size_t lo = 0, hi = sizeof(names)/sizeof(names[0]);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int cmp = strcmp(key, names[mid].name);
        if (!cmp) return names[mid].cp;
        if (cmp < 0) hi = mid; else lo = mid + 1;
    }
    lo = 0; hi = sizeof(tex_names)/sizeof(tex_names[0]);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int cmp = strcmp(key, tex_names[mid].name);
        if (!cmp) return tex_names[mid].cp;
        if (cmp < 0) hi = mid; else lo = mid + 1;
    }
    return 0;
}

uint32_t bp_encoding_glyph_unicode(const char *name) {
    return name ? bp_glyph_name_unicode(name) : 0;
}

/* ------------------------------------------------------------------------
 * Decimal glyph-index names and the font-wide evidence for reading them.
 *
 * Some subset fonts (Microchip's MCP2515 and ATmega datasheets among the
 * manuals) name glyphs with a decimal number: /g47, /g72, /g177.  There is
 * no Unicode table for such names, and the number is often an unrelated
 * glyph id, so a name alone is never evidence.  Poppler's Gfx8BitFont reads
 * them as decimal code points only after a font-wide test of the /Differences
 * array (parseNumericName / testForNumericNames): every entry is a numeric
 * name and every sequence starts at a code from 0 to 5.  The same evidence
 * is required here, plus that at least two thirds of the values are
 * plausible printable text scalars, so that a run of small glyph ids
 * (g0, g1, g2, ...) or a handful of names in an otherwise normal encoding
 * stays unmapped.
 *
 * A name is read as Poppler's decimal parseNumericName reads it: up to two
 * leading ASCII letters, a decimal integer, then only non-alphanumeric junk.
 * "g47" and "g65." parse; "g47x", "g65.alt", "gA", negative or out-of-range
 * values do not.  Hex-style names (Axx, xx) are not read here.
 * ------------------------------------------------------------------------ */
static int numeric_glyph_name(const char *s, uint32_t *cp) {
    size_t i = 0;
    while (i < 2 && ((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= 'a' && s[i] <= 'z'))) i++;
    if (s[i] == '-') return 0;
    if (s[i] == '+') i++;
    size_t digits = i;
    unsigned long v = 0;
    while (s[i] >= '0' && s[i] <= '9') {
        if (v <= 0x10fffful) v = v * 10 + (unsigned long)(s[i] - '0');
        i++;
    }
    if (i == digits || v > 0x10fffful) return 0;
    for (; s[i]; i++) {
        char c = s[i];
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) return 0;
    }
    if (cp) *cp = (uint32_t)v;
    return 1;
}

static int numeric_text_scalar(uint32_t cp) {
    return cp >= 0x20u && cp <= 0x10ffffu && !(cp >= 0x7fu && cp < 0xa0u) &&
           !(cp >= 0xd800u && cp <= 0xdfffu) && (cp & 0xfffeu) != 0xfffeu &&
           !(cp >= 0xfdd0u && cp <= 0xfdefu);
}

/* True when the font's /Differences array is a consistent, plausible decimal
 * name encoding: every entry is a numeric name or a sequence start in 0..5,
 * there is at least one name, and two thirds or more of the values are
 * printable text.  An /Encoding that is not a dictionary with /Differences has
 * no such evidence (built-in font encodings are never read this way). */
static int numeric_name_encoding(bp_doc *doc, bp_arena *arena, bp_val *enc) {
    if (!enc || enc->type != BP_VAL_DICT) return 0;
    bp_val *diff = bp_dict_get_resolved(doc, arena, enc, "Differences");
    if (!diff || diff->type != BP_VAL_ARRAY) return 0;
    int names = 0, plausible = 0;
    for (int i = 0; i < diff->u.arr.len; i++) {
        bp_val *v = bp_resolve(doc, arena, diff->u.arr.items[i]);
        if (!v) return 0;
        if (v->type == BP_VAL_INT) {
            if (v->u.i < 0 || v->u.i > 5) return 0;
        } else if (v->type == BP_VAL_NAME) {
            uint32_t cp = 0;
            if (!numeric_glyph_name(v->u.str.s, &cp)) return 0;
            names++;
            if (numeric_text_scalar(cp)) plausible++;
        } else {
            return 0;
        }
    }
    return names > 0 && plausible * 3 >= names * 2;
}

/* ------------------------------------------------------------------------
 * Built-in encoding of an embedded simple Type 1 font.
 *
 * PDF 32000-1 9.6.6.2: when a simple Type 1 font has no /Encoding (or an
 * /Encoding dictionary without /BaseEncoding), the base encoding is the one
 * built into the font program, not StandardEncoding and not a guess from the
 * BaseFont name.  A subset Symbol font is the common case where guessing the
 * Adobe Symbol vector is wrong.  The program is consulted only when the PDF
 * /Encoding supplies no base and the font has no /ToUnicode, so ordinary
 * extraction still never opens font programs.  Type 1 programs keep the encoding as
 * plain text before eexec; Type 1C programs (CFF) keep it in the Top DICT
 * with a charset that maps glyph ids to names.  Glyph names then go through
 * the same Adobe Glyph List lookup as /Differences names.  Anything the
 * program does not encode is left at zero (U+FFFD), never guessed.
 * ------------------------------------------------------------------------ */

#define BP_BUILTIN_PROGRAM_LIMIT (16u * 1024u * 1024u)

typedef struct {
    const uint8_t *data; /* start of INDEX data */
    const uint8_t *offs; /* (count + 1) offsets, offSize bytes each */
    unsigned os;
    unsigned count;
    size_t end;
} cff_index;

static unsigned cff_be16(const uint8_t *p) { return ((unsigned)p[0] << 8) | p[1]; }

static uint32_t cff_off(const uint8_t *p, unsigned os) {
    uint32_t v = 0;
    for (unsigned i = 0; i < os; i++) v = (v << 8) | p[i];
    return v;
}

static int cff_read_index(const uint8_t *d, size_t n, size_t off, cff_index *ix) {
    memset(ix, 0, sizeof *ix);
    if (off > n || n - off < 2) return 0;
    unsigned count = cff_be16(d + off);
    ix->count = count;
    if (!count) { ix->end = off + 2; return 1; }
    if (n - off < 3) return 0;
    unsigned os = d[off + 2];
    if (os < 1 || os > 4) return 0;
    size_t table = (size_t)(count + 1) * os;
    if (table > n - off - 3) return 0;
    ix->os = os;
    ix->offs = d + off + 3;
    uint32_t prev = cff_off(ix->offs, os);
    if (prev != 1) return 0;
    for (unsigned i = 1; i <= count; i++) {
        uint32_t v = cff_off(ix->offs + (size_t)i * os, os);
        if (v < prev) return 0;
        prev = v;
    }
    size_t start = off + 3 + table;
    if ((size_t)(prev - 1) > n - start) return 0;
    ix->data = d + start;
    ix->end = start + (prev - 1);
    return 1;
}

static int cff_index_get(const cff_index *ix, unsigned i, const uint8_t **p, size_t *len) {
    if (!ix->count || i >= ix->count) return 0;
    uint32_t a = cff_off(ix->offs + (size_t)i * ix->os, ix->os);
    uint32_t b = cff_off(ix->offs + (size_t)(i + 1) * ix->os, ix->os);
    if (a < 1 || b < a) return 0;
    *p = ix->data + (a - 1);
    *len = (size_t)(b - a);
    return 1;
}

enum { CFF_TOP_CHARSET = 1, CFF_TOP_ENCODING = 2, CFF_TOP_CHARSTRINGS = 4 };

typedef struct {
    long charset, encoding, charstrings;
    unsigned got;
} cff_top;

/* Only the three offset operators are needed from the Top DICT.  The operand
 * stack is reset at every operator; a real operand is dropped because none of
 * the offsets may be real, so a malformed stack cannot masquerade as one. */
static int cff_parse_top(const uint8_t *p, size_t n, cff_top *t) {
    long st[48];
    unsigned sn = 0;
    size_t i = 0;
    memset(t, 0, sizeof *t);
    while (i < n) {
        uint8_t b = p[i];
        if (b <= 21) {
            if (b == 12) {
                if (n - i < 2) return 0;
                i += 2;
                sn = 0;
                continue;
            }
            i++;
            if (b == 15 || b == 16 || b == 17) {
                if (!sn || st[sn - 1] < 0) return 0;
                if (b == 15) { t->charset = st[sn - 1]; t->got |= CFF_TOP_CHARSET; }
                else if (b == 16) { t->encoding = st[sn - 1]; t->got |= CFF_TOP_ENCODING; }
                else { t->charstrings = st[sn - 1]; t->got |= CFF_TOP_CHARSTRINGS; }
            }
            sn = 0;
        } else if (b == 28) {
            if (n - i < 3) return 0;
            if (sn < 48) st[sn++] = (int16_t)cff_be16(p + i + 1);
            i += 3;
        } else if (b == 29) {
            if (n - i < 5) return 0;
            uint32_t u = ((uint32_t)p[i + 1] << 24) | ((uint32_t)p[i + 2] << 16) |
                         ((uint32_t)p[i + 3] << 8) | p[i + 4];
            if (sn < 48) st[sn++] = (int32_t)u;
            i += 5;
        } else if (b == 30) {
            i++;
            for (;;) {
                if (i >= n) return 0;
                uint8_t nib = p[i++];
                if ((nib & 0x0f) == 0x0f || (nib >> 4) == 0x0f) break;
            }
        } else if (b >= 32 && b <= 246) {
            if (sn < 48) st[sn++] = (long)b - 139;
            i++;
        } else if (b >= 247 && b <= 250) {
            if (n - i < 2) return 0;
            if (sn < 48) st[sn++] = (long)(b - 247) * 256 + p[i + 1] + 108;
            i += 2;
        } else if (b >= 251 && b <= 254) {
            if (n - i < 2) return 0;
            if (sn < 48) st[sn++] = -(long)(b - 251) * 256 - p[i + 1] - 108;
            i += 2;
        } else {
            return 0;
        }
    }
    return 1;
}

/* SID -> Unicode for the glyph ids an encoding can reach (0..255), so the
 * charset walk never allocates more than 256 entries. */
static int cff_charset_sids(const uint8_t *d, size_t n, long charset_off, unsigned nglyphs,
                            unsigned sids[256]) {
    unsigned maxgid = nglyphs > 1 ? nglyphs - 1 : 0;
    if (maxgid > 255) maxgid = 255;
    if (charset_off == 0) { /* ISOAdobe: SID == GID for glyphs 1..228 */
        if (maxgid > 228) return 0;
        for (unsigned g = 1; g <= maxgid; g++) sids[g] = g;
        return 1;
    }
    if (charset_off == 1 || charset_off == 2) return 0; /* Expert charsets */
    if (charset_off < 0 || (size_t)charset_off >= n) return 0;
    size_t off = (size_t)charset_off;
    uint8_t fmt = d[off++];
    if (fmt == 0) {
        if ((size_t)maxgid * 2 > n - off) return 0;
        for (unsigned g = 1; g <= maxgid; g++, off += 2) sids[g] = cff_be16(d + off);
        return 1;
    }
    if (fmt == 1 || fmt == 2) {
        unsigned g = 1;
        while (g <= maxgid) {
            unsigned first, left;
            if (fmt == 1) {
                if (n - off < 3) return 0;
                first = cff_be16(d + off);
                left = d[off + 2];
                off += 3;
            } else {
                if (n - off < 4) return 0;
                first = cff_be16(d + off);
                left = cff_be16(d + off + 2);
                off += 4;
            }
            for (unsigned k = 0; k <= left && g <= maxgid; k++, g++) sids[g] = first + k;
        }
        return 1;
    }
    return 0;
}

/* SID -> glyph name bytes (without NUL).  The name is kept as well as the
 * Unicode value: a renderer can ask the embedded face for the glyph by its
 * name when Unicode lookup fails (subset fonts whose names are not in the
 * Adobe Glyph List, such as C0043). */
static int cff_sid_name(unsigned sid, const cff_index *strings, const char **name, size_t *len) {
    if (sid < sizeof(cff_std_names) / sizeof(cff_std_names[0])) {
        *name = cff_std_names[sid];
        *len = strlen(*name);
        return 1;
    }
    const uint8_t *p = NULL;
    size_t n = 0;
    if (!cff_index_get(strings, sid - 391, &p, &n) || !n || n > 127) return 0;
    *name = (const char *)p;
    *len = n;
    return 1;
}

/* Fills one encoding entry with its Unicode value and, when requested, its
 * glyph name (copied into the document arena). */
static void cff_sid_put(unsigned sid, const cff_index *strings, bp_arena *arena,
                        unsigned code, uint32_t out[256], const char *names[256]) {
    const char *nm = NULL;
    size_t len = 0;
    char key[128];
    if (code > 255) return;
    if (!cff_sid_name(sid, strings, &nm, &len)) {
        out[code] = 0;
        if (names) names[code] = NULL;
        return;
    }
    memcpy(key, nm, len);
    key[len] = 0;
    out[code] = bp_glyph_name_unicode(key);
    if (names) names[code] = bp_arena_strdup(arena, nm, len);
}

static int cff_builtin_encoding(const uint8_t *d, size_t n, bp_arena *arena,
                                uint32_t out[256], const char *names[256]) {
    if (n < 4 || d[0] != 1) return 0;
    size_t hdr = d[2];
    if (hdr < 4 || hdr > n) return 0;
    cff_index name, top, strings, gsubr, cs;
    if (!cff_read_index(d, n, hdr, &name)) return 0;
    if (!cff_read_index(d, n, name.end, &top)) return 0;
    if (!cff_read_index(d, n, top.end, &strings)) return 0;
    if (!cff_read_index(d, n, strings.end, &gsubr)) return 0;
    if (!top.count) return 0;
    const uint8_t *td = NULL;
    size_t tn = 0;
    if (!cff_index_get(&top, 0, &td, &tn)) return 0;
    cff_top t;
    if (!cff_parse_top(td, tn, &t) || !(t.got & CFF_TOP_CHARSTRINGS)) return 0;
    if ((uint64_t)t.charstrings >= n) return 0;
    if (!cff_read_index(d, n, (size_t)t.charstrings, &cs) || !cs.count) return 0;
    if (!(t.got & CFF_TOP_ENCODING) || t.encoding == 0) { /* StandardEncoding */
        for (int k = 0; k < 256; k++) out[k] = standard[k];
        return 1;
    }
    if (t.encoding == 1) return 0; /* Expert encoding: no table here, keep U+FFFD */
    if (!(t.got & CFF_TOP_CHARSET)) t.charset = 0;
    unsigned sids[256] = {0};
    if (!cff_charset_sids(d, n, t.charset, cs.count, sids)) return 0;
    if ((uint64_t)t.encoding >= n) return 0;
    size_t off = (size_t)t.encoding;
    uint8_t raw = d[off++];
    unsigned fmt = raw & 0x7fu;
    memset(out, 0, 256 * sizeof *out);
    if (fmt == 0) {
        if (off >= n) return 0;
        unsigned ncodes = d[off++];
        if (n - off < ncodes) return 0;
        for (unsigned i = 0; i < ncodes && i < 255; i++)
            cff_sid_put(sids[i + 1], &strings, arena, d[off + i], out, names);
        off += ncodes;
    } else if (fmt == 1) {
        if (off >= n) return 0;
        unsigned nranges = d[off++];
        unsigned gid = 1;
        for (unsigned r = 0; r < nranges; r++) {
            if (n - off < 2) return 0;
            unsigned first = d[off], left = d[off + 1];
            off += 2;
            for (unsigned k = 0; k <= left; k++, gid++)
                if (gid <= 255)
                    cff_sid_put(sids[gid], &strings, arena, (first + k) & 0xffu, out, names);
        }
    } else {
        return 0;
    }
    if (raw & 0x80u) { /* supplemental encodings: code -> SID directly */
        if (off >= n) return 0;
        unsigned nsups = d[off++];
        if (n - off < (size_t)nsups * 3) return 0;
        for (unsigned i = 0; i < nsups; i++, off += 3)
            cff_sid_put(cff_be16(d + off + 1), &strings, arena, d[off], out, names);
    }
    return 1;
}

static int ps_ws(uint8_t c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f'; }

static int type1_builtin_encoding(const uint8_t *d, size_t n, bp_arena *arena,
                                  uint32_t out[256], const char *names[256]) {
    const uint8_t *p = d;
    size_t len = n;
    if (n >= 6 && d[0] == 0x80 && d[1] == 0x01) { /* PFB ASCII segment */
        size_t seg = (size_t)d[2] | ((size_t)d[3] << 8) | ((size_t)d[4] << 16) | ((size_t)d[5] << 24);
        p = d + 6;
        len = seg < n - 6 ? seg : n - 6;
    }
    size_t limit = len;
    for (size_t i = 0; i + 4 <= len; i++) {
        if (p[i] == 'e' && p[i + 1] == 'e' && p[i + 2] == 'x' && p[i + 3] == 'e' && p[i + 4] == 'c' &&
            (i == 0 || ps_ws(p[i - 1]))) {
            limit = i;
            break;
        }
    }
    size_t at = SIZE_MAX;
    for (size_t i = 0; i + 9 <= limit; i++) {
        if (!memcmp(p + i, "/Encoding", 9) && (i + 9 == limit || ps_ws(p[i + 9]) || p[i + 9] == '[')) {
            at = i + 9;
            break;
        }
    }
    if (at == SIZE_MAX) return 0;
    size_t i = at;
    while (i < limit && ps_ws(p[i])) i++;
    if (limit - i >= 16 && !memcmp(p + i, "StandardEncoding", 16)) {
        for (int k = 0; k < 256; k++) out[k] = standard[k];
        return 1;
    }
    size_t digits = i;
    while (i < limit && p[i] >= '0' && p[i] <= '9') i++;
    if (i == digits && limit - i >= 5 && !memcmp(p + i, "array", 5)) i += 0;
    else {
        while (i < limit && ps_ws(p[i])) i++;
        if (limit - i < 5 || memcmp(p + i, "array", 5)) return 0;
        i += 5;
    }
    memset(out, 0, 256 * sizeof *out);
    int found = 0;
    while (i < limit) {
        while (i < limit && ps_ws(p[i])) i++;
        if (i >= limit) break;
        if (limit - i >= 8 && !memcmp(p + i, "readonly", 8)) break;
        if (limit - i >= 3 && !memcmp(p + i, "def", 3) && (i + 3 == limit || ps_ws(p[i + 3]))) break;
        if (limit - i >= 3 && !memcmp(p + i, "dup", 3) && (i + 3 == limit || ps_ws(p[i + 3]))) {
            i += 3;
            while (i < limit && ps_ws(p[i])) i++;
            unsigned code = 0;
            int ndig = 0;
            while (i < limit && p[i] >= '0' && p[i] <= '9') {
                code = code * 10u + (unsigned)(p[i] - '0');
                if (code > 100000u) code = 100000u;
                i++;
                ndig = 1;
            }
            if (!ndig) break;
            while (i < limit && ps_ws(p[i])) i++;
            if (i >= limit || p[i] != '/') break;
            i++;
            char nm[128];
            size_t nl = 0;
            while (i < limit && !ps_ws(p[i]) && !strchr("[]<>()/%{}", p[i]))
                if (nl + 1 < sizeof nm) nm[nl++] = (char)p[i++];
                else i++;
            nm[nl] = 0;
            while (i < limit && ps_ws(p[i])) i++;
            if (limit - i >= 3 && !memcmp(p + i, "put", 3) && (i + 3 == limit || ps_ws(p[i + 3]))) {
                i += 3;
                if (code < 256) {
                    out[code] = bp_glyph_name_unicode(nm);
                    if (names) names[code] = bp_arena_strdup(arena, nm, nl);
                }
                found = 1;
            }
            continue;
        }
        while (i < limit && !ps_ws(p[i])) i++;
    }
    return found;
}

static int embedded_builtin_encoding(bp_doc *doc, bp_arena *arena, bp_val *font,
                                     uint32_t out[256], const char *names[256]) {
    if (bp_val_is_name(bp_dict_get_resolved(doc, arena, font, "Subtype"), "Type3")) return 0;
    bp_val *fd = bp_dict_get_resolved(doc, arena, font, "FontDescriptor");
    if (!fd || fd->type != BP_VAL_DICT) return 0;
    bp_val *file = bp_dict_get_resolved(doc, arena, fd, "FontFile");
    int cff = 0;
    if (!file || file->type != BP_VAL_STREAM) {
        file = bp_dict_get_resolved(doc, arena, fd, "FontFile3");
        if (!file || file->type != BP_VAL_STREAM) return 0;
        if (!bp_val_is_name(bp_dict_get_resolved(doc, arena, file->u.stream.dict, "Subtype"), "Type1C"))
            return 0;
        cff = 1;
    }
    size_t n = 0;
    const uint8_t *bytes = NULL;
    uint8_t *owned = NULL;
    bp_font_program *program = NULL;
    /* Indirect font-program objects are decoded once per document through the
     * shared read-only program cache; direct streams live in this arena. */
    if (file->u.stream.obj_num > 0) {
        program = bp_docfonts_program_acquire(doc, arena, file, NULL);
        if (program) bytes = bp_font_program_data(program, &n);
    }
    if (!bytes) {
        owned = bp_decode_stream(doc, arena, file, &n);
        bytes = owned;
    }
    int ok = 0;
    if (bytes && n && n <= BP_BUILTIN_PROGRAM_LIMIT)
        ok = cff ? cff_builtin_encoding(bytes, n, arena, out, names)
                 : type1_builtin_encoding(bytes, n, arena, out, names);
    if (program) bp_font_program_release(program);
    free(owned);
    return ok;
}

void bp_encoding_init(bp_doc *doc, bp_arena *arena, bp_val *font, uint32_t out[256],
                      const char *names[256]) {
    const char *local_names[256];
    const char **gnames = names ? names : local_names;
    if (names) memset(names, 0, 256 * sizeof *names);
    else memset(local_names, 0, sizeof local_names);
    bp_val *enc = bp_dict_get_resolved(doc, arena, font, "Encoding");
    bp_val *base = enc && enc->type == BP_VAL_DICT ? bp_dict_get_resolved(doc, arena, enc, "BaseEncoding") : enc;
    bp_val *bf = bp_dict_get_resolved(doc, arena, font, "BaseFont");
    const char *name = base && base->type == BP_VAL_NAME ? base->u.str.s : "";
    const uint16_t *table = standard;
    if (!strcmp(name, "MacRomanEncoding")) table = macroman;
    else if (!strcmp(name, "WinAnsiEncoding")) table = winansi;
    else if (!*name && bf && bf->type == BP_VAL_NAME) {
        const char *family = bf->u.str.s;
        if (strspn(family, "ABCDEFGHIJKLMNOPQRSTUVWXYZ") == 6 && family[6] == '+') family += 7;
        if (!strncmp(family, "Symbol", 6) && (strchr("-,", family[6]) || !strcmp(family + 6, "MT")))
            table = symbol;
    }
    int have = 0;
    int no_base = !enc || enc->type == BP_VAL_NULL ||
                  (enc->type == BP_VAL_DICT && (!base || base->type != BP_VAL_NAME));
    if (no_base && !bp_dict_get_resolved(doc, arena, font, "ToUnicode"))
        have = embedded_builtin_encoding(doc, arena, font, out, gnames);
    if (!have) for (int i = 0; i < 256; i++) out[i] = table[i];
    if (!enc || enc->type != BP_VAL_DICT) return;
    bp_val *diff = bp_dict_get_resolved(doc, arena, enc, "Differences");
    if (!diff || diff->type != BP_VAL_ARRAY) return;
    int64_t code = 256;
    for (int i = 0; i < diff->u.arr.len; i++) {
        bp_val *v = bp_resolve(doc, arena, diff->u.arr.items[i]);
        if (!v) continue;
        if (v->type == BP_VAL_INT) code = v->u.i;
        else if (v->type == BP_VAL_NAME && code >= 0 && code < 256) {
            out[code] = bp_glyph_name_unicode(v->u.str.s);
            gnames[code] = bp_arena_strdup(arena, v->u.str.s, strlen(v->u.str.s));
            code++;
        }
    }
    /* Decimal names are read only when the whole /Differences array is that
     * kind of encoding.  Real names keep priority: a code the tables above
     * already resolved is never overwritten. */
    if (numeric_name_encoding(doc, arena, enc)) {
        for (int i = 0; i < 256; i++) {
            uint32_t cp = 0;
            if (!out[i] && gnames[i] && numeric_glyph_name(gnames[i], &cp)) out[i] = cp;
        }
    }
}
