/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Standalone CFF (Type 1C / CIDFontType0C) glyph outlines.
 *
 * Reads the CFF 1 container (header, Name/Top DICT/String/Global Subr INDEX,
 * CharStrings, charset, encoding, Private DICT, and for CID-keyed fonts the
 * FDArray, FDSelect and charset CID ranges), or the "CFF " table of an
 * OpenType wrapper, and runs Type 2 charstrings into a bp_path in font units.
 * No FreeType and no allocation on the hot path beyond the scratch path.
 *
 * Everything read from the program is bounds-checked against the slice that
 * was passed in; malformed programs open as NULL (or a malformed charstring
 * fails that glyph only). Stack, subroutine nesting, executed operators,
 * points and subpaths are capped so hostile input cannot recurse or allocate
 * without bound.
 */
#include "bp_cff.h"
#include "bp_encoding.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Constant tables generated from fontTools cffLib and the Ghostscript
 * ExpertEncoding resource: CFF standard strings, Expert charsets and the
 * StandardEncoding / ExpertEncoding code-to-SID maps. */

static const char *const cff_std_strings[391] = {
    ".notdef", "space", "exclam", "quotedbl", "numbersign", "dollar", "percent", "ampersand",
    "quoteright", "parenleft", "parenright", "asterisk", "plus", "comma", "hyphen", "period",
    "slash", "zero", "one", "two", "three", "four", "five", "six",
    "seven", "eight", "nine", "colon", "semicolon", "less", "equal", "greater",
    "question", "at", "A", "B", "C", "D", "E", "F",
    "G", "H", "I", "J", "K", "L", "M", "N",
    "O", "P", "Q", "R", "S", "T", "U", "V",
    "W", "X", "Y", "Z", "bracketleft", "backslash", "bracketright", "asciicircum",
    "underscore", "quoteleft", "a", "b", "c", "d", "e", "f",
    "g", "h", "i", "j", "k", "l", "m", "n",
    "o", "p", "q", "r", "s", "t", "u", "v",
    "w", "x", "y", "z", "braceleft", "bar", "braceright", "asciitilde",
    "exclamdown", "cent", "sterling", "fraction", "yen", "florin", "section", "currency",
    "quotesingle", "quotedblleft", "guillemotleft", "guilsinglleft", "guilsinglright", "fi", "fl", "endash",
    "dagger", "daggerdbl", "periodcentered", "paragraph", "bullet", "quotesinglbase", "quotedblbase", "quotedblright",
    "guillemotright", "ellipsis", "perthousand", "questiondown", "grave", "acute", "circumflex", "tilde",
    "macron", "breve", "dotaccent", "dieresis", "ring", "cedilla", "hungarumlaut", "ogonek",
    "caron", "emdash", "AE", "ordfeminine", "Lslash", "Oslash", "OE", "ordmasculine",
    "ae", "dotlessi", "lslash", "oslash", "oe", "germandbls", "onesuperior", "logicalnot",
    "mu", "trademark", "Eth", "onehalf", "plusminus", "Thorn", "onequarter", "divide",
    "brokenbar", "degree", "thorn", "threequarters", "twosuperior", "registered", "minus", "eth",
    "multiply", "threesuperior", "copyright", "Aacute", "Acircumflex", "Adieresis", "Agrave", "Aring",
    "Atilde", "Ccedilla", "Eacute", "Ecircumflex", "Edieresis", "Egrave", "Iacute", "Icircumflex",
    "Idieresis", "Igrave", "Ntilde", "Oacute", "Ocircumflex", "Odieresis", "Ograve", "Otilde",
    "Scaron", "Uacute", "Ucircumflex", "Udieresis", "Ugrave", "Yacute", "Ydieresis", "Zcaron",
    "aacute", "acircumflex", "adieresis", "agrave", "aring", "atilde", "ccedilla", "eacute",
    "ecircumflex", "edieresis", "egrave", "iacute", "icircumflex", "idieresis", "igrave", "ntilde",
    "oacute", "ocircumflex", "odieresis", "ograve", "otilde", "scaron", "uacute", "ucircumflex",
    "udieresis", "ugrave", "yacute", "ydieresis", "zcaron", "exclamsmall", "Hungarumlautsmall", "dollaroldstyle",
    "dollarsuperior", "ampersandsmall", "Acutesmall", "parenleftsuperior", "parenrightsuperior", "twodotenleader", "onedotenleader", "zerooldstyle",
    "oneoldstyle", "twooldstyle", "threeoldstyle", "fouroldstyle", "fiveoldstyle", "sixoldstyle", "sevenoldstyle", "eightoldstyle",
    "nineoldstyle", "commasuperior", "threequartersemdash", "periodsuperior", "questionsmall", "asuperior", "bsuperior", "centsuperior",
    "dsuperior", "esuperior", "isuperior", "lsuperior", "msuperior", "nsuperior", "osuperior", "rsuperior",
    "ssuperior", "tsuperior", "ff", "ffi", "ffl", "parenleftinferior", "parenrightinferior", "Circumflexsmall",
    "hyphensuperior", "Gravesmall", "Asmall", "Bsmall", "Csmall", "Dsmall", "Esmall", "Fsmall",
    "Gsmall", "Hsmall", "Ismall", "Jsmall", "Ksmall", "Lsmall", "Msmall", "Nsmall",
    "Osmall", "Psmall", "Qsmall", "Rsmall", "Ssmall", "Tsmall", "Usmall", "Vsmall",
    "Wsmall", "Xsmall", "Ysmall", "Zsmall", "colonmonetary", "onefitted", "rupiah", "Tildesmall",
    "exclamdownsmall", "centoldstyle", "Lslashsmall", "Scaronsmall", "Zcaronsmall", "Dieresissmall", "Brevesmall", "Caronsmall",
    "Dotaccentsmall", "Macronsmall", "figuredash", "hypheninferior", "Ogoneksmall", "Ringsmall", "Cedillasmall", "questiondownsmall",
    "oneeighth", "threeeighths", "fiveeighths", "seveneighths", "onethird", "twothirds", "zerosuperior", "foursuperior",
    "fivesuperior", "sixsuperior", "sevensuperior", "eightsuperior", "ninesuperior", "zeroinferior", "oneinferior", "twoinferior",
    "threeinferior", "fourinferior", "fiveinferior", "sixinferior", "seveninferior", "eightinferior", "nineinferior", "centinferior",
    "dollarinferior", "periodinferior", "commainferior", "Agravesmall", "Aacutesmall", "Acircumflexsmall", "Atildesmall", "Adieresissmall",
    "Aringsmall", "AEsmall", "Ccedillasmall", "Egravesmall", "Eacutesmall", "Ecircumflexsmall", "Edieresissmall", "Igravesmall",
    "Iacutesmall", "Icircumflexsmall", "Idieresissmall", "Ethsmall", "Ntildesmall", "Ogravesmall", "Oacutesmall", "Ocircumflexsmall",
    "Otildesmall", "Odieresissmall", "OEsmall", "Oslashsmall", "Ugravesmall", "Uacutesmall", "Ucircumflexsmall", "Udieresissmall",
    "Yacutesmall", "Thornsmall", "Ydieresissmall", "001.000", "001.001", "001.002", "001.003", "Black",
    "Bold", "Book", "Light", "Medium", "Regular", "Roman", "Semibold",
};
static const uint16_t cff_expert_charset[166] = {
    0, 1, 229, 230, 231, 232, 233, 234, 235, 236, 237, 238, 13, 14, 15, 99,
    239, 240, 241, 242, 243, 244, 245, 246, 247, 248, 27, 28, 249, 250, 251, 252,
    253, 254, 255, 256, 257, 258, 259, 260, 261, 262, 263, 264, 265, 266, 109, 110,
    267, 268, 269, 270, 271, 272, 273, 274, 275, 276, 277, 278, 279, 280, 281, 282,
    283, 284, 285, 286, 287, 288, 289, 290, 291, 292, 293, 294, 295, 296, 297, 298,
    299, 300, 301, 302, 303, 304, 305, 306, 307, 308, 309, 310, 311, 312, 313, 314,
    315, 316, 317, 318, 158, 155, 163, 319, 320, 321, 322, 323, 324, 325, 326, 150,
    164, 169, 327, 328, 329, 330, 331, 332, 333, 334, 335, 336, 337, 338, 339, 340,
    341, 342, 343, 344, 345, 346, 347, 348, 349, 350, 351, 352, 353, 354, 355, 356,
    357, 358, 359, 360, 361, 362, 363, 364, 365, 366, 367, 368, 369, 370, 371, 372,
    373, 374, 375, 376, 377, 378,
};
static const uint16_t cff_expert_subset_charset[87] = {
    0, 1, 231, 232, 235, 236, 237, 238, 13, 14, 15, 99, 239, 240, 241, 242,
    243, 244, 245, 246, 247, 248, 27, 28, 249, 250, 251, 253, 254, 255, 256, 257,
    258, 259, 260, 261, 262, 263, 264, 265, 266, 109, 110, 267, 268, 269, 270, 272,
    300, 301, 302, 305, 314, 315, 158, 155, 163, 320, 321, 322, 323, 324, 325, 326,
    150, 164, 169, 327, 328, 329, 330, 331, 332, 333, 334, 335, 336, 337, 338, 339,
    340, 341, 342, 343, 344, 345, 346,
};
static const uint16_t cff_standard_encoding[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
    17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
    33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48,
    49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64,
    65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80,
    81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 96, 97, 98, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110,
    0, 111, 112, 113, 114, 0, 115, 116, 117, 118, 119, 120, 121, 122, 0, 123,
    0, 124, 125, 126, 127, 128, 129, 130, 131, 0, 132, 133, 0, 134, 135, 136,
    137, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 138, 0, 139, 0, 0, 0, 0, 140, 141, 142, 143, 0, 0, 0, 0,
    0, 144, 0, 0, 0, 145, 0, 0, 146, 147, 148, 149, 0, 0, 0, 0,
};
static const uint16_t cff_expert_encoding[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 229, 230, 0, 231, 232, 233, 234, 235, 236, 237, 238, 13, 14, 15, 99,
    239, 240, 241, 242, 243, 244, 245, 246, 247, 248, 27, 28, 249, 250, 251, 252,
    0, 253, 254, 255, 256, 257, 0, 0, 0, 258, 0, 0, 259, 260, 261, 262,
    0, 0, 263, 264, 265, 0, 266, 109, 110, 267, 268, 269, 0, 270, 271, 272,
    273, 274, 275, 276, 277, 278, 279, 280, 281, 282, 283, 284, 285, 286, 287, 288,
    289, 290, 291, 292, 293, 294, 295, 296, 297, 298, 299, 300, 301, 302, 303, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 304, 305, 306, 0, 0, 307, 308, 309, 310, 311, 0, 312, 0, 0, 313,
    0, 0, 314, 315, 0, 0, 316, 317, 318, 0, 0, 0, 158, 155, 163, 319,
    320, 321, 322, 323, 324, 325, 0, 0, 326, 150, 164, 169, 327, 328, 329, 330,
    331, 332, 333, 334, 335, 336, 337, 338, 339, 340, 341, 342, 343, 344, 345, 346,
    347, 348, 349, 350, 351, 352, 353, 354, 355, 356, 357, 358, 359, 360, 361, 362,
    363, 364, 365, 366, 367, 368, 369, 370, 371, 372, 373, 374, 375, 376, 377, 378,
};

/* ==========================================================================
 * Byte and number readers
 * ========================================================================== */

static unsigned cff_be16(const uint8_t *p) {
    return ((unsigned)p[0] << 8) | (unsigned)p[1];
}

static uint32_t cff_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t cff_get_off(const uint8_t *p, unsigned os) {
    uint32_t v = 0;
    for (unsigned i = 0; i < os; i++) v = (v << 8) | p[i];
    return v;
}

/* DICT/charset offset (a non-negative integer) to a byte position <= limit. */
static bool cff_val_off(double v, size_t limit, size_t *out) {
    if (!(v >= 0.0) || v > (double)limit) return false;
    size_t o = (size_t)v;
    if ((double)o != v) return false;
    *out = o;
    return true;
}

/* DICT operand (real numbers allowed). Advances *pp past the operand. */
static bool cff_dict_operand(const uint8_t **pp, const uint8_t *end, double *out) {
    const uint8_t *p = *pp;
    if (p >= end) return false;
    uint8_t b0 = *p;
    if (b0 == 28) {
        if (end - p < 3) return false;
        *out = (double)(int16_t)(((unsigned)p[1] << 8) | p[2]);
        *pp = p + 3;
        return true;
    }
    if (b0 == 29) {
        if (end - p < 5) return false;
        *out = (double)(int32_t)cff_be32(p + 1);
        *pp = p + 5;
        return true;
    }
    if (b0 == 30) {
        /* Real: nibbles 0-9, a '.', b 'E', c 'E-', e '-', f end, d reserved. */
        char buf[64];
        size_t n = 0;
        bool done = false, bad = false;
        p++;
        while (!done) {
            if (p >= end) return false;
            uint8_t b = *p++;
            for (int half = 0; half < 2 && !done; half++) {
                unsigned nib = half ? (b & 15u) : (b >> 4);
                if (nib == 15) { done = true; break; }
                char c;
                if (nib < 10) c = (char)('0' + nib);
                else if (nib == 10) c = '.';
                else if (nib == 11) c = 'e';
                else if (nib == 12) {
                    if (n + 2 >= sizeof buf) { bad = true; continue; }
                    buf[n++] = 'e';
                    c = '-';
                } else if (nib == 13) { bad = true; continue; }
                else c = '-';
                if (n + 2 >= sizeof buf) { bad = true; continue; }
                buf[n++] = c;
            }
        }
        if (bad || n == 0) return false;
        buf[n] = 0;
        char *ep = NULL;
        double v = strtod(buf, &ep);
        if (ep != buf + n || !isfinite(v)) return false;
        *out = v;
        *pp = p;
        return true;
    }
    if (b0 >= 32 && b0 <= 246) {
        *out = (double)((int)b0 - 139);
        *pp = p + 1;
        return true;
    }
    if (b0 >= 247 && b0 <= 250) {
        if (end - p < 2) return false;
        *out = (double)(((int)b0 - 247) * 256 + (int)p[1] + 108);
        *pp = p + 2;
        return true;
    }
    if (b0 >= 251 && b0 <= 254) {
        if (end - p < 2) return false;
        *out = (double)(-((int)b0 - 251) * 256 - (int)p[1] - 108);
        *pp = p + 2;
        return true;
    }
    return false; /* 22..27, 31, 255 are not DICT operands */
}

typedef struct {
    const uint8_t *p, *end;
    double stack[48]; /* operands of the operator last returned (valid up to n) */
    int sp;           /* operands collected for the next operator */
    int n;            /* operand count of the operator last returned */
} cff_dict_iter;

static void cff_dict_init(cff_dict_iter *it, const uint8_t *p, size_t len) {
    it->p = p;
    it->end = p + len;
    it->sp = 0;
    it->n = 0;
}

/* 1: operator in *op (escaped operator is 1200 + second byte), operands in
 * it->stack[0..it->n); 0: end of dict; -1: malformed. */
static int cff_dict_next(cff_dict_iter *it, int *op) {
    for (;;) {
        if (it->p >= it->end) { it->n = 0; return 0; }
        uint8_t b = *it->p;
        if (b <= 21) {
            it->p++;
            if (b == 12) {
                if (it->p >= it->end) return -1;
                uint8_t b2 = *it->p++;
                if (b2 > 63) return -1;
                *op = 1200 + (int)b2;
            } else {
                *op = (int)b;
            }
            it->n = it->sp;
            it->sp = 0;
            return 1;
        }
        if (b == 28 || b == 29 || b == 30 || b >= 32) {
            double v;
            if (it->sp >= 48 || !cff_dict_operand(&it->p, it->end, &v)) return -1;
            it->stack[it->sp++] = v;
            continue;
        }
        return -1; /* 22..27, 31 reserved */
    }
}

/* ==========================================================================
 * CFF INDEX
 * ========================================================================== */

typedef struct {
    const uint8_t *base; /* one byte before item 0: item i starts at base + offs[i] */
    const uint8_t *offs; /* count + 1 offsets of off_size bytes */
    uint32_t count;
    size_t data_len;     /* bytes from base to the end of the last item */
    uint8_t off_size;
} cff_index;

static bool cff_index_parse(cff_index *ix, const uint8_t *d, size_t len, size_t *pos) {
    memset(ix, 0, sizeof *ix);
    size_t p = *pos;
    if (p > len || len - p < 2) return false;
    uint32_t count = cff_be16(d + p);
    p += 2;
    if (count == 0) { *pos = p; return true; }
    if (len - p < 1) return false;
    unsigned os = d[p];
    if (os < 1 || os > 4) return false;
    size_t need = (size_t)(count + 1) * os;
    if (len - p - 1 < need) return false;
    const uint8_t *offs = d + p + 1;
    uint32_t prev = cff_get_off(offs, os);
    if (prev != 1) return false;
    for (uint32_t i = 1; i <= count; i++) {
        uint32_t o = cff_get_off(offs + (size_t)i * os, os);
        if (o < prev) return false;
        prev = o;
    }
    size_t data_start = p + 1 + need; /* first data byte */
    size_t last = (size_t)prev - 1;   /* total data length */
    if (data_start - 1 > len || len - (data_start - 1) < last) return false;
    ix->base = d + data_start - 1;
    ix->offs = offs;
    ix->count = count;
    ix->data_len = last;
    ix->off_size = (uint8_t)os;
    *pos = data_start + last;
    return true;
}

static bool cff_index_get(const cff_index *ix, uint32_t i, const uint8_t **ptr, size_t *len) {
    if (i >= ix->count) return false;
    uint32_t a = cff_get_off(ix->offs + (size_t)i * ix->off_size, ix->off_size);
    uint32_t b = cff_get_off(ix->offs + (size_t)(i + 1) * ix->off_size, ix->off_size);
    if (a < 1 || b < a || (size_t)b > ix->data_len + 1) return false;
    if (ptr) *ptr = ix->base + a;
    if (len) *len = (size_t)(b - a);
    return true;
}

/* ==========================================================================
 * Font structures
 * ========================================================================== */

typedef struct {
    cff_index subrs;      /* local subrs of this Private DICT */
    double default_w;
    double nominal_w;
} cff_fd;

typedef struct {
    uint32_t key;         /* CID or Unicode code point */
    uint16_t gid;
} cff_pair;

struct bp_cff {
    const uint8_t *data;  /* CFF program slice (inside caller data) */
    size_t len;
    bool cid;             /* Top DICT has ROS */
    bool otf;             /* wrapped in an OpenType sfnt */
    unsigned nglyphs;
    double upem;
    double fm[6];         /* FontMatrix, default 0.001 0 0 0.001 0 0 */

    cff_index charstrings;
    cff_index gsubrs;
    cff_index strings;
    cff_fd base_fd;       /* Private of a name-keyed font */
    cff_fd *fds;          /* FDArray of a CID-keyed font */
    unsigned nfd;
    uint16_t *gid_sid;    /* nglyphs entries: SID (name-keyed) or CID (CID-keyed) */
    uint16_t code_to_gid[256]; /* built-in encoding of a bare name-keyed font */
    uint8_t *fdsel;       /* nglyphs entries, CID-keyed only */
    cff_pair *cid_map;    /* CID-keyed: gid_sid pairs sorted by (CID, gid) */
    uint32_t cid_n;
    cff_pair *uni_map;    /* bare name-keyed: AGL code points sorted by (cp, gid) */
    uint32_t uni_n;
    int uni_state;        /* 0: not built, 1: built */
    uint8_t cmap_fmt;     /* OpenType Unicode cmap: 0 none, 4 or 12 */
    const uint8_t *cmap;
    size_t cmap_len;
    bp_path scratch;
};

static int cff_pair_cmp(const void *a, const void *b) {
    const cff_pair *x = (const cff_pair *)a;
    const cff_pair *y = (const cff_pair *)b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    if (x->gid != y->gid) return x->gid < y->gid ? -1 : 1;
    return 0;
}

void bp_cff_close(bp_cff *f) {
    if (!f) return;
    free(f->fds);
    free(f->gid_sid);
    free(f->fdsel);
    free(f->cid_map);
    free(f->uni_map);
    bp_path_free(&f->scratch);
    free(f);
}

/* ==========================================================================
 * Top DICT, Private DICT, charset, encoding, FDArray/FDSelect
 * ========================================================================== */

typedef struct {
    bool has_charset, has_encoding, has_charstrings, has_private, has_matrix, has_ros;
    bool has_fdarray, has_fdselect;
    double charset, encoding, charstrings, priv_size, priv_off, fdarray, fdselect;
    double matrix[6];
} cff_top;

static bool cff_parse_top(const uint8_t *d, size_t len, cff_top *t) {
    memset(t, 0, sizeof *t);
    cff_dict_iter it;
    cff_dict_init(&it, d, len);
    int op, rc;
    while ((rc = cff_dict_next(&it, &op)) == 1) {
        const double *s = it.stack;
        int sp = it.n;
        switch (op) {
        case 15:
            if (sp != 1) return false;
            t->has_charset = true;
            t->charset = s[0];
            break;
        case 16:
            if (sp != 1) return false;
            t->has_encoding = true;
            t->encoding = s[0];
            break;
        case 17:
            if (sp != 1) return false;
            t->has_charstrings = true;
            t->charstrings = s[0];
            break;
        case 18:
            if (sp != 2) return false;
            t->has_private = true;
            t->priv_size = s[0];
            t->priv_off = s[1];
            break;
        case 1206: /* CharstringType: only Type 2 is understood */
            if (sp != 1 || s[0] != 2.0) return false;
            break;
        case 1207:
            if (sp != 6) return false;
            t->has_matrix = true;
            for (int i = 0; i < 6; i++) t->matrix[i] = s[i];
            break;
        case 1230: /* ROS */
            if (sp != 3) return false;
            t->has_ros = true;
            break;
        case 1236:
            if (sp != 1) return false;
            t->has_fdarray = true;
            t->fdarray = s[0];
            break;
        case 1237:
            if (sp != 1) return false;
            t->has_fdselect = true;
            t->fdselect = s[0];
            break;
        default:
            break; /* other Top DICT operators do not affect outlines */
        }
    }
    return rc == 0 && t->has_charstrings;
}

/* Reads a Private DICT at data[poff..poff+psize) and its local Subrs INDEX
 * (offset relative to the Private DICT). Malformed Private data or Subrs
 * leave fd zeroed instead of rejecting the whole face. */
static void cff_private_load(bp_cff *f, size_t poff, size_t psize, cff_fd *fd) {
    memset(fd, 0, sizeof *fd);
    if (psize == 0 || poff > f->len || psize > f->len - poff) return;
    cff_dict_iter it;
    cff_dict_init(&it, f->data + poff, psize);
    int op;
    bool has_subrs = false;
    double subrs = 0.0;
    while (cff_dict_next(&it, &op) == 1) {
        if (it.n != 1) continue;
        if (op == 19) { has_subrs = true; subrs = it.stack[0]; }
        else if (op == 20) fd->default_w = it.stack[0];
        else if (op == 21) fd->nominal_w = it.stack[0];
    }
    if (!has_subrs) return;
    size_t so;
    if (!cff_val_off(subrs, f->len - poff, &so)) return;
    size_t pos = poff + so;
    cff_index ix;
    if (cff_index_parse(&ix, f->data, f->len, &pos)) fd->subrs = ix;
}

static bool cff_load_charset(bp_cff *f, bool has_off, double off_v) {
    size_t g = f->nglyphs;
    f->gid_sid = (uint16_t *)calloc(g, sizeof *f->gid_sid);
    if (!f->gid_sid) return false;
    size_t off = 0;
    if (has_off && !cff_val_off(off_v, f->len, &off)) return false;
    if (off == 0) { /* ISOAdobe: GID i has SID i */
        if (g > 229) return false;
        for (size_t i = 0; i < g; i++) f->gid_sid[i] = (uint16_t)i;
        return true;
    }
    if (off == 1) { /* Expert */
        if (g > 166) return false;
        for (size_t i = 0; i < g; i++) f->gid_sid[i] = cff_expert_charset[i];
        return true;
    }
    if (off == 2) { /* ExpertSubset */
        if (g > 87) return false;
        for (size_t i = 0; i < g; i++) f->gid_sid[i] = cff_expert_subset_charset[i];
        return true;
    }
    const uint8_t *d = f->data;
    size_t p = off;
    if (p >= f->len) return false;
    unsigned fmt = d[p++];
    f->gid_sid[0] = 0; /* .notdef */
    uint32_t produced = 0, want = (uint32_t)(g - 1);
    if (fmt == 0) {
        if ((size_t)want > (f->len - p) / 2) return false;
        for (uint32_t i = 0; i < want; i++) {
            f->gid_sid[1 + i] = (uint16_t)cff_be16(d + p);
            p += 2;
        }
        return true;
    }
    if (fmt != 1 && fmt != 2) return false;
    while (produced < want) {
        size_t hdr = fmt == 1 ? 3 : 4;
        if (f->len - p < hdr) return false;
        uint32_t first = cff_be16(d + p);
        uint32_t nleft = fmt == 1 ? d[p + 2] : cff_be16(d + p + 2);
        p += hdr;
        if (first + nleft > 0xFFFFu) return false;
        uint32_t n = nleft + 1;
        if (n > want - produced) return false;
        for (uint32_t k = 0; k < n; k++) f->gid_sid[1 + produced + k] = (uint16_t)(first + k);
        produced += n;
    }
    return true;
}

static int cff_sid_gid(const bp_cff *f, uint32_t sid) {
    for (unsigned i = 1; i < f->nglyphs; i++)
        if (f->gid_sid[i] == sid) return (int)i;
    return -1;
}

/* Built-in encoding of a bare name-keyed CFF. Offset 0 is StandardEncoding,
 * 1 ExpertEncoding; >= 2 is a custom format 0 or 1 (+supplements) table. A
 * malformed encoding leaves the table empty rather than rejecting the face. */
static void cff_load_encoding(bp_cff *f, bool has_off, double off_v) {
    size_t off = 0;
    if (has_off && !cff_val_off(off_v, f->len, &off)) return;
    uint16_t tmp[256];
    memset(tmp, 0, sizeof tmp);
    if (off < 2) {
        const uint16_t *table = off == 1 ? cff_expert_encoding : cff_standard_encoding;
        for (unsigned code = 0; code < 256; code++) {
            uint32_t sid = table[code];
            if (!sid) continue;
            int gid = cff_sid_gid(f, sid);
            if (gid > 0 && gid <= 255) tmp[code] = (uint16_t)gid;
        }
        memcpy(f->code_to_gid, tmp, sizeof tmp);
        return;
    }
    const uint8_t *d = f->data;
    size_t len = f->len, p = off;
    unsigned fmt = d[p++];
    if (fmt == 0) {
        if (len - p < 1) return;
        unsigned n = d[p++];
        if (len - p < n || (uint32_t)n > f->nglyphs - 1) return;
        for (unsigned i = 0; i < n; i++) tmp[d[p + i]] = (uint16_t)(i + 1);
    } else if (fmt == 1) {
        if (len - p < 1) return;
        unsigned nr = d[p++];
        if (len - p < (size_t)nr * 2) return;
        uint32_t gid = 1;
        for (unsigned r = 0; r < nr; r++) {
            unsigned first = d[p], nleft = d[p + 1];
            p += 2;
            if (first + nleft > 255 || gid + nleft > f->nglyphs - 1) return;
            for (unsigned k = 0; k <= nleft; k++) tmp[first + k] = (uint16_t)(gid + k);
            gid += nleft + 1;
        }
        if (len - p < 1) return;
        unsigned ns = d[p++];
        if (len - p < (size_t)ns * 3) return;
        for (unsigned s = 0; s < ns; s++) {
            unsigned code = d[p];
            uint32_t sid = cff_be16(d + p + 1);
            p += 3;
            int g = cff_sid_gid(f, sid);
            if (g > 0 && g <= 255) tmp[code] = (uint16_t)g;
        }
    } else {
        return;
    }
    memcpy(f->code_to_gid, tmp, sizeof tmp);
}

static bool cff_load_fdselect(bp_cff *f, size_t off) {
    if (off >= f->len || !f->nfd || !f->nglyphs) return false;
    const uint8_t *p = f->data + off;
    size_t rem = f->len - off;
    unsigned fmt = p[0];
    f->fdsel = (uint8_t *)calloc(f->nglyphs, 1);
    if (!f->fdsel) return false;
    if (fmt == 0) {
        if (rem < 1 + (size_t)f->nglyphs) return false;
        for (unsigned g = 0; g < f->nglyphs; g++) {
            if (p[1 + g] >= f->nfd) return false;
            f->fdsel[g] = p[1 + g];
        }
        return true;
    }
    if (fmt == 3) {
        if (rem < 3) return false;
        unsigned nr = cff_be16(p + 1);
        if (nr == 0 || nr > f->nglyphs || rem < 3 + (size_t)nr * 3 + 2) return false;
        if (cff_be16(p + 3 + (size_t)nr * 3) != f->nglyphs) return false;
        unsigned first = 0, fd = 0;
        for (unsigned r = 0; r < nr; r++) {
            const uint8_t *q = p + 3 + (size_t)r * 3;
            unsigned nf = cff_be16(q), nfd_idx = q[2];
            if (nfd_idx >= f->nfd) return false;
            if (r == 0) {
                if (nf != 0) return false;
            } else {
                if (nf <= first || nf > f->nglyphs) return false;
                memset(f->fdsel + first, (int)fd, nf - first);
            }
            first = nf;
            fd = nfd_idx;
        }
        memset(f->fdsel + first, (int)fd, f->nglyphs - first);
        return true;
    }
    return false; /* format 4 and anything else are CFF2 / invalid */
}

static bool cff_load_fdarray(bp_cff *f, size_t off) {
    size_t pos = off;
    cff_index fda;
    if (!cff_index_parse(&fda, f->data, f->len, &pos)) return false;
    if (fda.count == 0 || fda.count > 256) return false;
    f->fds = (cff_fd *)calloc(fda.count, sizeof *f->fds);
    if (!f->fds) return false;
    f->nfd = fda.count;
    for (uint32_t i = 0; i < fda.count; i++) {
        const uint8_t *dic;
        size_t dl;
        if (!cff_index_get(&fda, i, &dic, &dl)) return false;
        cff_dict_iter it;
        cff_dict_init(&it, dic, dl);
        int op, rc;
        bool have = false;
        size_t po = 0, ps = 0;
        while ((rc = cff_dict_next(&it, &op)) == 1) {
            if (op != 18) continue;
            if (it.n != 2) return false;
            if (!cff_val_off(it.stack[0], f->len, &ps) ||
                !cff_val_off(it.stack[1], f->len, &po) ||
                ps > f->len - po) return false;
            have = true;
        }
        if (rc < 0) return false;
        if (have) cff_private_load(f, po, ps, &f->fds[i]);
    }
    return true;
}

/* ==========================================================================
 * OpenType wrapper: "CFF " table and Unicode cmap
 * ========================================================================== */

static bool cff_sfnt_cff(const uint8_t *d, size_t len, const uint8_t **cff, size_t *cfflen,
                         const uint8_t **cmap, size_t *cmaplen) {
    *cff = NULL;
    *cfflen = 0;
    *cmap = NULL;
    *cmaplen = 0;
    if (len < 12 || memcmp(d, "OTTO", 4) != 0) return false;
    unsigned n = cff_be16(d + 4);
    if (n == 0 || n > 512 || len - 12 < (size_t)n * 16) return false;
    for (unsigned i = 0; i < n; i++) {
        const uint8_t *r = d + 12 + (size_t)i * 16;
        uint32_t off = cff_be32(r + 8), l = cff_be32(r + 12);
        if (off > len || l > len - off) continue;
        if (!memcmp(r, "CFF ", 4)) {
            *cff = d + off;
            *cfflen = l;
        } else if (!memcmp(r, "cmap", 4)) {
            *cmap = d + off;
            *cmaplen = l;
        }
    }
    return *cff != NULL && *cfflen > 0;
}

/* Picks the best Unicode subtable (format 12 first, then format 4). */
static void cff_parse_cmap(bp_cff *f, const uint8_t *cm, size_t len) {
    if (!cm || len < 4) return;
    unsigned version = cff_be16(cm);
    unsigned n = cff_be16(cm + 2);
    if (version != 0 || n == 0 || n > 256 || len - 4 < (size_t)n * 8) return;
    int best = 0;
    const uint8_t *best_p = NULL;
    unsigned best_fmt = 0, best_len = 0;
    for (unsigned i = 0; i < n; i++) {
        const uint8_t *r = cm + 4 + (size_t)i * 8;
        unsigned plat = cff_be16(r), enc = cff_be16(r + 2);
        uint32_t off = cff_be32(r + 4);
        if (off > len || len - off < 4) continue;
        const uint8_t *st = cm + off;
        unsigned fmt = cff_be16(st);
        int score = 0;
        unsigned slen = 0;
        if (fmt == 12) {
            if (len - off < 16) continue;
            uint32_t l = cff_be32(st + 4), groups = cff_be32(st + 12);
            if (l < 16 || l > len - off || (uint64_t)groups * 12 + 16 > l || groups == 0) continue;
            if (plat == 3 && enc == 10) score = 60;
            else if (plat == 0 && (enc == 4 || enc == 6)) score = 55;
            else if (plat == 0) score = 50;
            else if (plat == 3 && enc == 1) score = 40;
            else continue;
            slen = l;
        } else if (fmt == 4) {
            if (len - off < 16) continue;
            unsigned l = cff_be16(st + 2), segx2 = cff_be16(st + 6);
            if (l < 16 || l > len - off || segx2 < 2 || (segx2 & 1)) continue;
            unsigned seg = segx2 / 2;
            if (16 + (size_t)seg * 8 > l) continue;
            if (plat == 3 && enc == 1) score = 30;
            else if (plat == 0 && (enc == 3 || enc == 4 || enc == 6)) score = 28;
            else if (plat == 0) score = 24;
            else if (plat == 3 && enc == 0) score = 10; /* symbol */
            else continue;
            slen = l;
        } else {
            continue;
        }
        if (score > best) {
            best = score;
            best_p = st;
            best_fmt = fmt;
            best_len = slen;
        }
    }
    if (!best_p) return;
    f->cmap = best_p;
    f->cmap_fmt = (uint8_t)best_fmt;
    f->cmap_len = best_len;
}

static uint32_t cff_cmap_lookup(const bp_cff *f, uint32_t cp) {
    if (!f->cmap || cp > 0x10FFFFu) return 0;
    const uint8_t *p = f->cmap;
    if (f->cmap_fmt == 12) {
        uint32_t n = cff_be32(p + 12), lo = 0, hi = n;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            const uint8_t *g = p + 16 + (size_t)mid * 12;
            uint32_t start = cff_be32(g), end = cff_be32(g + 4);
            if (cp < start) hi = mid;
            else if (cp > end) lo = mid + 1;
            else {
                uint32_t gid = cff_be32(g + 8) + (cp - start);
                return gid <= 0xFFFFu ? gid : 0;
            }
        }
        return 0;
    }
    if (f->cmap_fmt == 4) {
        unsigned seg = cff_be16(p + 6) / 2;
        const uint8_t *ends = p + 14;
        const uint8_t *starts = ends + 2 * (size_t)seg + 2;
        const uint8_t *deltas = starts + 2 * (size_t)seg;
        const uint8_t *ranges = deltas + 2 * (size_t)seg;
        unsigned c = cp <= 0xFFFFu ? cp : 0xFFFFu;
        for (unsigned i = 0; i < seg; i++) {
            if (c > cff_be16(ends + 2 * (size_t)i)) continue;
            unsigned start = cff_be16(starts + 2 * (size_t)i);
            if (c < start) return 0;
            unsigned delta = cff_be16(deltas + 2 * (size_t)i);
            unsigned ro = cff_be16(ranges + 2 * (size_t)i);
            if (ro == 0) return (c + delta) & 0xFFFFu;
            size_t at = (size_t)(ranges - p) + 2 * (size_t)i + ro + 2 * (size_t)(c - start);
            if (at > f->cmap_len || f->cmap_len - at < 2) return 0;
            unsigned gid = cff_be16(p + at);
            if (gid == 0) return 0;
            return (gid + delta) & 0xFFFFu;
        }
        return 0;
    }
    return 0;
}

/* ==========================================================================
 * Names, CID mapping and simple-font lookup
 * ========================================================================== */

/* Copies the glyph name of SID `sid` into buf (NUL-terminated). False when
 * the SID is not a string of this font or the name does not fit. */
static bool cff_sid_string(const bp_cff *f, uint32_t sid, char *buf, size_t cap) {
    if (sid < 391) {
        size_t n = strlen(cff_std_strings[sid]);
        if (n + 1 > cap) return false;
        memcpy(buf, cff_std_strings[sid], n + 1);
        return true;
    }
    const uint8_t *p;
    size_t n;
    if (!cff_index_get(&f->strings, sid - 391, &p, &n) || n + 1 > cap) return false;
    memcpy(buf, p, n);
    buf[n] = 0;
    return true;
}

static bool cff_name_sid(const bp_cff *f, const char *name, size_t n, uint16_t *sid) {
    for (unsigned i = 0; i < 391; i++)
        if (strlen(cff_std_strings[i]) == n && !memcmp(cff_std_strings[i], name, n)) {
            *sid = (uint16_t)i;
            return true;
        }
    for (uint32_t i = 0; i < f->strings.count; i++) {
        const uint8_t *p;
        size_t l;
        if (!cff_index_get(&f->strings, i, &p, &l)) continue;
        if (l == n && !memcmp(p, name, n)) {
            uint32_t s = 391 + i;
            if (s > 0xFFFFu) return false;
            *sid = (uint16_t)s;
            return true;
        }
    }
    return false;
}

int bp_cff_named_gid(bp_cff *f, const char *name) {
    if (!f || !name || !*name || f->cid || !f->gid_sid) return 0;
    size_t n = strlen(name);
    if (n > 127) return 0;
    uint16_t sid;
    if (!cff_name_sid(f, name, n, &sid) || sid == 0) return 0;
    for (unsigned g = 1; g < f->nglyphs; g++)
        if (f->gid_sid[g] == sid) return (int)g;
    return 0;
}

bool bp_cff_is_cid(const bp_cff *f) {
    return f && f->cid;
}

bool bp_cff_cid_to_gid(const bp_cff *f, uint32_t cid, uint32_t *gid) {
    if (!f || !f->cid || !f->cid_map) return false;
    uint32_t lo = 0, hi = f->cid_n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (f->cid_map[mid].key < cid) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= f->cid_n || f->cid_map[lo].key != cid) return false;
    if (gid) *gid = f->cid_map[lo].gid;
    return true;
}

/* AGL code point of glyph `g`'s charset name (0 when the name has none). */
static uint32_t cff_gid_unicode(const bp_cff *f, unsigned g) {
    char buf[128];
    if (!cff_sid_string(f, f->gid_sid[g], buf, sizeof buf)) return 0;
    uint32_t cp = bp_glyph_name_unicode(buf);
    return cp <= 0x10FFFFu ? cp : 0;
}

static void cff_build_uni_map(bp_cff *f) {
    if (f->uni_state) return;
    f->uni_state = 1; /* built (possibly empty) or failed: never retried */
    if (f->cid || f->cmap || !f->gid_sid) return;
    cff_pair *map = (cff_pair *)malloc((size_t)f->nglyphs * sizeof *map);
    if (!map) return;
    uint32_t n = 0;
    for (unsigned g = 1; g < f->nglyphs; g++) {
        uint32_t cp = cff_gid_unicode(f, g);
        if (!cp) continue;
        map[n].key = cp;
        map[n].gid = (uint16_t)g;
        n++;
    }
    qsort(map, n, sizeof *map, cff_pair_cmp);
    f->uni_map = map;
    f->uni_n = n;
}

/* Unicode map lookup: OpenType cmap, or the AGL map built from charset names. */
static uint32_t cff_uni_lookup(bp_cff *f, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFFu) return 0;
    if (f->cmap) return cff_cmap_lookup(f, cp);
    if (f->cid) return 0;
    cff_build_uni_map(f);
    uint32_t lo = 0, hi = f->uni_n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (f->uni_map[mid].key < cp) lo = mid + 1;
        else hi = mid;
    }
    if (lo < f->uni_n && f->uni_map[lo].key == cp) return f->uni_map[lo].gid;
    return 0;
}

int bp_cff_lookup(bp_cff *f, uint32_t unicode, unsigned code) {
    if (!f) return 0;
    uint32_t g;
    if (unicode != 0) {
        g = cff_uni_lookup(f, unicode);
        if (g > 0 && g < f->nglyphs) return (int)g;
    }
    if (code != 0) {
        /* Raw code through the active map, then the CFF's own encoding. */
        g = cff_uni_lookup(f, code);
        if (g > 0 && g < f->nglyphs) return (int)g;
        if (!f->cid && code <= 255) {
            g = f->code_to_gid[code];
            if (g > 0 && g < f->nglyphs) return (int)g;
        }
    }
    /* Symbolic fallback: code through a Microsoft Symbol cmap as 0xF000 + code. */
    if (f->cmap && code <= 255) {
        g = cff_cmap_lookup(f, 0xF000u + code);
        if (g > 0 && g < f->nglyphs) return (int)g;
    }
    return 0;
}

/* ==========================================================================
 * Type 2 charstring interpreter
 * ========================================================================== */

#define CFF_MAX_STACK 48
#define CFF_MAX_DEPTH 10      /* Type 2 subroutine nesting limit */
#define CFF_MAX_TRANS 32      /* transient array size */
#define CFF_MAX_STEPS 200000  /* operators executed per glyph */
#define CFF_MAX_POINTS 24000  /* flattened points per glyph */
#define CFF_MAX_SUBPATHS 4000

typedef struct {
    bp_cff *font;
    bp_path *path;
    const cff_fd *fd;
    const uint8_t *ip, *end;
    const uint8_t *ret_ip[CFF_MAX_DEPTH];
    const uint8_t *ret_end[CFF_MAX_DEPTH];
    int depth;
    double stack[CFF_MAX_STACK];
    int sp;
    double trans[CFF_MAX_TRANS];
    double x, y;
    double off_x, off_y;
    int seac_depth;
    double flat;
    unsigned nstems;
    bool have_width, in_header, done;
    uint32_t rng;
    int steps;
} cff_cs;

static bool cs_push(cff_cs *c, double v) {
    if (c->sp >= CFF_MAX_STACK || !isfinite(v)) return false;
    c->stack[c->sp++] = v;
    return true;
}

/* Charstring coordinates -> font units through FontMatrix and units per em. */
static bool cs_xform(const cff_cs *c, double x, double y, double *ox, double *oy) {
    const double *m = c->font->fm;
    double u = c->font->upem;
    x += c->off_x;
    y += c->off_y;
    *ox = (m[0] * x + m[2] * y + m[4]) * u;
    *oy = (m[1] * x + m[3] * y + m[5]) * u;
    return isfinite(*ox) && isfinite(*oy);
}

static bool cs_room(const cff_cs *c) {
    return c->path->pt_len <= CFF_MAX_POINTS && c->path->sub_len <= CFF_MAX_SUBPATHS;
}

static void cs_close(cff_cs *c) {
    bp_path *p = c->path;
    /* A contour that has only its move point is left open: bp_path_move()
     * reuses that point, so empty contours vanish as FreeType drops them. */
    if (p->sub_len > 0) {
        bp_subpath *sub = &p->subs[p->sub_len - 1];
        if (!BP_SUB_CLOSED(sub) && BP_SUB_COUNT(sub) > 1) bp_path_close(p);
    }
}

static bool cs_move(cff_cs *c, double x, double y) {
    double tx, ty;
    if (!cs_xform(c, x, y, &tx, &ty)) return false;
    cs_close(c);
    bp_path_move(c->path, tx, ty);
    return cs_room(c) && c->path->sub_len > 0;
}

static bool cs_line(cff_cs *c, double x, double y) {
    double tx, ty;
    if (!cs_xform(c, x, y, &tx, &ty)) return false;
    bp_path_line(c->path, tx, ty);
    return cs_room(c);
}

static bool cs_curve(cff_cs *c, double x1, double y1, double x2, double y2,
                     double x3, double y3) {
    double a, b, d, e, f, g;
    if (!cs_xform(c, x1, y1, &a, &b) || !cs_xform(c, x2, y2, &d, &e) ||
        !cs_xform(c, x3, y3, &f, &g)) return false;
    bp_path_cubic(c->path, a, b, d, e, f, g, c->flat);
    return cs_room(c);
}

static bool cs_rcurve(cff_cs *c, double dx1, double dy1, double dx2, double dy2,
                      double dx3, double dy3) {
    double x1 = c->x + dx1, y1 = c->y + dy1;
    double x2 = x1 + dx2, y2 = y1 + dy2;
    double x3 = x2 + dx3, y3 = y2 + dy3;
    if (!isfinite(x3) || !isfinite(y3) || !cs_curve(c, x1, y1, x2, y2, x3, y3)) return false;
    c->x = x3;
    c->y = y3;
    return true;
}

static bool cs_rline(cff_cs *c, double dx, double dy) {
    double nx = c->x + dx, ny = c->y + dy;
    if (!isfinite(nx) || !isfinite(ny) || !cs_line(c, nx, ny)) return false;
    c->x = nx;
    c->y = ny;
    return true;
}

/* Pops the subroutine number and enters the local (op 10) or global (op 29)
 * subroutine INDEX entry, biased per its count. */
static bool cs_call(cff_cs *c, bool global) {
    if (c->sp < 1) return false;
    double v = c->stack[--c->sp];
    if (!(v > -1000000.0 && v < 1000000.0)) return false;
    const cff_index *ix = global ? &c->font->gsubrs : &c->fd->subrs;
    long bias = ix->count < 1240 ? 107 : ix->count < 33900 ? 1131 : 32768;
    long idx = (long)v + bias;
    if (idx < 0 || (uint32_t)idx >= ix->count || c->depth >= CFF_MAX_DEPTH) return false;
    const uint8_t *p;
    size_t l;
    if (!cff_index_get(ix, (uint32_t)idx, &p, &l)) return false;
    c->ret_ip[c->depth] = c->ip;
    c->ret_end[c->depth] = c->end;
    c->depth++;
    c->ip = p;
    c->end = p + l;
    return true;
}

static bool cs_run(cff_cs *c);

/* Operators shared by the single-byte and escaped tables. Returns false on a
 * malformed stack, out-of-range operand or drawing error. */
static bool cs_op(cff_cs *c, unsigned op) {
    double *s = c->stack;
    int sp = c->sp;

    switch (op) {
    /* ---- hints ---- */
    case 1:  /* hstem */
    case 3:  /* vstem */
    case 18: /* hstemhm */
    case 23: /* vstemhm */ {
        int base = 0;
        if (!c->have_width) { base = sp & 1; c->have_width = true; }
        if ((sp - base) & 1) return false;
        c->nstems += (unsigned)((sp - base) / 2);
        c->sp = 0;
        return true;
    }
    case 19: /* hintmask */
    case 20: /* cntrmask */ {
        int base = 0;
        if (!c->have_width) { base = sp & 1; c->have_width = true; }
        if ((sp - base) & 1) return false;
        if (c->in_header) c->nstems += (unsigned)((sp - base) / 2);
        size_t mask = ((size_t)c->nstems + 7) / 8;
        if ((size_t)(c->end - c->ip) < mask) return false;
        c->ip += mask;
        c->in_header = false;
        c->sp = 0;
        return true;
    }

    /* ---- moveto ---- */
    case 4: { /* vmoveto */
        int base = 0;
        if (!c->have_width) { base = sp > 1; c->have_width = true; }
        if (sp - base < 1) return false;
        c->y += s[sp - 1];
        c->sp = 0;
        c->in_header = false;
        return cs_move(c, c->x, c->y);
    }
    case 22: { /* hmoveto */
        int base = 0;
        if (!c->have_width) { base = sp > 1; c->have_width = true; }
        if (sp - base < 1) return false;
        c->x += s[sp - 1];
        c->sp = 0;
        c->in_header = false;
        return cs_move(c, c->x, c->y);
    }
    case 21: { /* rmoveto */
        int base = 0;
        if (!c->have_width) { base = sp > 2; c->have_width = true; }
        if (sp - base < 2) return false;
        c->x += s[sp - 2];
        c->y += s[sp - 1];
        c->sp = 0;
        c->in_header = false;
        return cs_move(c, c->x, c->y);
    }

    /* ---- lines ---- */
    case 5: /* rlineto */
        if (sp < 2 || (sp & 1)) return false;
        for (int i = 0; i < sp; i += 2)
            if (!cs_rline(c, s[i], s[i + 1])) return false;
        c->sp = 0;
        return true;
    case 6: /* hlineto */
    case 7: /* vlineto */ {
        bool horiz = op == 6;
        for (int i = 0; i < sp; i++) {
            if (!cs_rline(c, horiz ? s[i] : 0.0, horiz ? 0.0 : s[i])) return false;
            horiz = !horiz;
        }
        c->sp = 0;
        return true;
    }

    /* ---- curves ---- */
    case 8: /* rrcurveto */
        if (sp < 6 || sp % 6) return false;
        for (int i = 0; i < sp; i += 6)
            if (!cs_rcurve(c, s[i], s[i + 1], s[i + 2], s[i + 3], s[i + 4], s[i + 5])) return false;
        c->sp = 0;
        return true;
    case 24: /* rcurveline */
        if (sp < 8 || (sp - 2) % 6) return false;
        for (int i = 0; i < sp - 2; i += 6)
            if (!cs_rcurve(c, s[i], s[i + 1], s[i + 2], s[i + 3], s[i + 4], s[i + 5])) return false;
        if (!cs_rline(c, s[sp - 2], s[sp - 1])) return false;
        c->sp = 0;
        return true;
    case 25: /* rlinecurve */
        if (sp < 8 || (sp - 6) % 2) return false;
        for (int i = 0; i < sp - 6; i += 2)
            if (!cs_rline(c, s[i], s[i + 1])) return false;
        if (!cs_rcurve(c, s[sp - 6], s[sp - 5], s[sp - 4], s[sp - 3], s[sp - 2], s[sp - 1])) return false;
        c->sp = 0;
        return true;
    case 26: /* vvcurveto */
    case 27: /* hhcurveto */ {
        if (sp < 4) return false;
        int i = 0;
        double first = 0.0;
        if (sp & 1) { first = s[0]; i = 1; }
        if ((sp - i) < 4 || (sp - i) % 4) return false;
        bool horiz = op == 27;
        for (; i < sp; i += 4) {
            if (horiz) {
                if (!cs_rcurve(c, s[i], first, s[i + 1], s[i + 2], s[i + 3], 0.0)) return false;
            } else {
                if (!cs_rcurve(c, first, s[i], s[i + 1], s[i + 2], 0.0, s[i + 3])) return false;
            }
            first = 0.0;
        }
        c->sp = 0;
        return true;
    }
    case 30: /* vhcurveto */
    case 31: /* hvcurveto */ {
        if (sp < 4) return false;
        bool horiz = op == 31;
        int i = 0;
        while (i + 4 <= sp) {
            bool last = (sp - i < 8);
            double extra = (last && sp - i == 5) ? s[i + 4] : 0.0;
            if (last && sp - i != 4 && sp - i != 5) return false;
            if (horiz) {
                if (!cs_rcurve(c, s[i], 0.0, s[i + 1], s[i + 2], extra, s[i + 3])) return false;
            } else {
                if (!cs_rcurve(c, 0.0, s[i], s[i + 1], s[i + 2], s[i + 3], extra)) return false;
            }
            horiz = !horiz;
            i += 4;
            if (last) i = sp;
        }
        if (i != sp) return false;
        c->sp = 0;
        return true;
    }

    /* ---- subroutines ---- */
    case 10:
        return cs_call(c, false);
    case 29:
        return cs_call(c, true);
    case 11: /* return */
        if (c->depth <= 0) return false;
        c->depth--;
        c->ip = c->ret_ip[c->depth];
        c->end = c->ret_end[c->depth];
        return true;

    /* ---- endchar ---- */
    case 14: {
        int base = 0;
        if (!c->have_width) { base = (sp == 1 || sp == 5); c->have_width = true; }
        int n = sp - base;
        double adx = 0.0, ady = 0.0;
        int bchar = 0, achar = 0;
        if (n == 4) {
            adx = s[base + 0];
            ady = s[base + 1];
            bchar = (int)s[base + 2];
            achar = (int)s[base + 3];
        }
        c->sp = 0;
        if (n == 4 && c->seac_depth == 0) {
            /* Adobe StandardEncoding code -> CFF Standard String name for seac */
            static const char *const std_enc[256] = {
                NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,
                NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,
                "space","exclam","quotedbl","numbersign","dollar","percent","ampersand","quoteright",
                "parenleft","parenright","asterisk","plus","comma","hyphen","period","slash",
                "zero","one","two","three","four","five","six","seven",
                "eight","nine","colon","semicolon","less","equal","greater","question",
                "at","A","B","C","D","E","F","G","H","I","J","K","L","M","N","O",
                "P","Q","R","S","T","U","V","W","X","Y","Z","bracketleft","backslash","bracketright","asciicircum","underscore",
                "quoteleft","a","b","c","d","e","f","g","h","i","j","k","l","m","n","o",
                "p","q","r","s","t","u","v","w","x","y","z","braceleft","bar","braceright","asciitilde",NULL,
                NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,
                NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,
                NULL,"exclamdown","cent","sterling","fraction","yen","florin","section",
                "currency","quotesingle","quotedblleft","guillemotleft","guilsinglleft","guilsinglright","fi","fl",
                NULL,"endash","dagger","daggerdbl","periodcentered",NULL,"paragraph","bullet",
                "quotesinglbase","quotedblbase","quotedblright","guillemotright","ellipsis","perthousand",NULL,"questiondown",
                NULL,"grave","acute","circumflex","tilde","macron","breve","dotaccent",
                "dieresis",NULL,"ring","cedilla",NULL,"hungarumlaut","ogonek","caron",
                "emdash",NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,
                NULL,"AE",NULL,"ordfeminine",NULL,NULL,NULL,NULL,"Lslash","Oslash","OE","ordmasculine",NULL,NULL,NULL,NULL,
                NULL,"ae",NULL,NULL,NULL,"dotlessi",NULL,NULL,"lslash","oslash","oe","germandbls",NULL,NULL,NULL,NULL
            };
            cs_close(c);
            int codes[2] = { bchar, achar };
            double oxs[2] = { 0.0, adx };
            double oys[2] = { 0.0, ady };
            for (int k = 0; k < 2; k++) {
                int code = codes[k];
                if (code < 0 || code > 255 || !std_enc[code]) continue;
                int g = bp_cff_named_gid(c->font, std_enc[code]);
                if (g <= 0) continue;
                const uint8_t *gcs = NULL;
                size_t gcslen = 0;
                if (!cff_index_get(&c->font->charstrings, (uint32_t)g, &gcs, &gcslen)) continue;
                cff_cs sub;
                memset(&sub, 0, sizeof sub);
                sub.font = c->font;
                sub.path = c->path;
                sub.fd = c->fd;
                sub.ip = gcs;
                sub.end = gcs + gcslen;
                sub.off_x = oxs[k];
                sub.off_y = oys[k];
                sub.seac_depth = 1;
                sub.flat = c->flat;
                sub.in_header = true;
                sub.rng = c->rng;
                (void)cs_run(&sub);
            }
            cs_close(c);
            c->done = true;
            return true;
        }
        if (n != 0) return false;
        cs_close(c);
        c->done = true;
        return true;
    }

    /* ---- escaped operators ---- */
    case 12: {
        if (c->ip >= c->end) return false;
        unsigned e = *c->ip++;
        switch (e) {
        case 0: /* dotsection (deprecated) */
            c->sp = 0;
            return true;
        case 3: /* and */
            if (sp < 2) return false;
            c->sp = sp - 2;
            return cs_push(c, (s[sp - 2] != 0.0 && s[sp - 1] != 0.0) ? 1.0 : 0.0);
        case 4: /* or */
            if (sp < 2) return false;
            c->sp = sp - 2;
            return cs_push(c, (s[sp - 2] != 0.0 || s[sp - 1] != 0.0) ? 1.0 : 0.0);
        case 5: /* not */
            if (sp < 1) return false;
            c->sp = sp - 1;
            return cs_push(c, s[sp - 1] == 0.0 ? 1.0 : 0.0);
        case 9: /* abs */
            if (sp < 1) return false;
            s[sp - 1] = fabs(s[sp - 1]);
            return true;
        case 10: /* add */
            if (sp < 2) return false;
            c->sp = sp - 2;
            return cs_push(c, s[sp - 2] + s[sp - 1]);
        case 11: /* sub */
            if (sp < 2) return false;
            c->sp = sp - 2;
            return cs_push(c, s[sp - 2] - s[sp - 1]);
        case 12: /* div */
            if (sp < 2) return false;
            c->sp = sp - 2;
            return cs_push(c, s[sp - 1] != 0.0 ? s[sp - 2] / s[sp - 1] : 0.0);
        case 14: /* neg */
            if (sp < 1) return false;
            s[sp - 1] = -s[sp - 1];
            return true;
        case 15: /* eq */
            if (sp < 2) return false;
            c->sp = sp - 2;
            return cs_push(c, s[sp - 2] == s[sp - 1] ? 1.0 : 0.0);
        case 18: /* drop */
            if (sp < 1) return false;
            c->sp = sp - 1;
            return true;
        case 20: { /* put: value index put */
            if (sp < 2) return false;
            double idx = s[sp - 1];
            c->sp = sp - 2;
            if (idx >= 0.0 && idx < (double)CFF_MAX_TRANS)
                c->trans[(int)idx] = s[sp - 2];
            return true;
        }
        case 21: { /* get: index get */
            if (sp < 1) return false;
            double idx = s[sp - 1];
            c->sp = sp - 1;
            double v = 0.0;
            if (idx >= 0.0 && idx < (double)CFF_MAX_TRANS) v = c->trans[(int)idx];
            return cs_push(c, v);
        }
        case 22: { /* ifelse: v1 v2 s1 s2 ifelse */
            if (sp < 4) return false;
            double r = s[sp - 4] <= s[sp - 3] ? s[sp - 2] : s[sp - 1];
            c->sp = sp - 4;
            return cs_push(c, r);
        }
        case 23: /* random: (0, 1] */
            c->rng = c->rng * 1664525u + 1013904223u;
            return cs_push(c, (double)((c->rng >> 8) + 1u) / 16777217.0);
        case 24: /* mul */
            if (sp < 2) return false;
            c->sp = sp - 2;
            return cs_push(c, s[sp - 2] * s[sp - 1]);
        case 26: /* sqrt */
            if (sp < 1) return false;
            s[sp - 1] = s[sp - 1] > 0.0 ? sqrt(s[sp - 1]) : 0.0;
            return true;
        case 27: /* dup */
            if (sp < 1) return false;
            return cs_push(c, s[sp - 1]);
        case 28: /* exch */
            if (sp < 2) return false;
            { double tmp = s[sp - 2]; s[sp - 2] = s[sp - 1]; s[sp - 1] = tmp; }
            return true;
        case 29: { /* index: i index */
            if (sp < 1) return false;
            double iv = s[sp - 1];
            c->sp = sp - 1;
            if (c->sp < 1) return false;
            long i = (iv >= 0.0 && iv < (double)CFF_MAX_STACK) ? (long)iv : 0;
            if (i >= c->sp) i = c->sp - 1;
            return cs_push(c, c->stack[c->sp - 1 - i]);
        }
        case 30: { /* roll: N J roll */
            if (sp < 2) return false;
            double jv = s[sp - 1], nv = s[sp - 2];
            c->sp = sp - 2;
            if (nv >= 1.0 && nv <= (double)(sp - 2) && nv == floor(nv)) {
                int n = (int)nv;
                long j = (jv >= -1000000.0 && jv <= 1000000.0) ? (long)jv : 0;
                long shift = ((j % n) + n) % n;
                if (shift) {
                    double tmp[CFF_MAX_STACK];
                    int base = c->sp - n;
                    for (int i = 0; i < n; i++) tmp[(int)((i + shift) % n)] = c->stack[base + i];
                    for (int i = 0; i < n; i++) c->stack[base + i] = tmp[i];
                }
            }
            return true;
        }
        case 34: /* hflex: dx1 dx2 dy2 dx3 dx4 dx5 dx6 */
            if (sp != 7) return false;
            if (!cs_rcurve(c, s[0], 0.0, s[1], s[2], s[3], 0.0) ||
                !cs_rcurve(c, s[4], 0.0, s[5], -s[2], s[6], 0.0)) return false;
            c->sp = 0;
            return true;
        case 35: /* flex: dx1 dy1 .. dx6 dy6 fd */
            if (sp != 13) return false;
            if (!cs_rcurve(c, s[0], s[1], s[2], s[3], s[4], s[5]) ||
                !cs_rcurve(c, s[6], s[7], s[8], s[9], s[10], s[11])) return false;
            c->sp = 0;
            return true;
        case 36: /* hflex1: dx1 dy1 dx2 dy2 dx3 dx4 dx5 dy5 dx6 */
            if (sp != 9) return false;
            if (!cs_rcurve(c, s[0], s[1], s[2], s[3], s[4], 0.0) ||
                !cs_rcurve(c, s[5], 0.0, s[6], s[7], s[8], -(s[1] + s[3] + s[7]))) return false;
            c->sp = 0;
            return true;
        case 37: { /* flex1: dx1 dy1 .. dx5 dy5 d6 */
            if (sp != 11) return false;
            double dx = s[0] + s[2] + s[4] + s[6] + s[8];
            double dy = s[1] + s[3] + s[5] + s[7] + s[9];
            double dx6, dy6;
            if (fabs(dx) > fabs(dy)) { dx6 = s[10]; dy6 = -dy; }
            else { dx6 = -dx; dy6 = s[10]; }
            if (!cs_rcurve(c, s[0], s[1], s[2], s[3], s[4], s[5]) ||
                !cs_rcurve(c, s[6], s[7], s[8], s[9], dx6, dy6)) return false;
            c->sp = 0;
            return true;
        }
        default:
            return false; /* reserved escaped operator */
        }
    }
    default:
        return false; /* reserved single-byte operator */
    }
}

/* Reads one charstring operand (28/32..255) at c->ip. */
static bool cs_num(cff_cs *c, double *out) {
    const uint8_t *p = c->ip, *e = c->end;
    if (p >= e) return false;
    uint8_t b0 = *p;
    if (b0 >= 32 && b0 <= 246) {
        *out = (double)((int)b0 - 139);
        c->ip = p + 1;
        return true;
    }
    if (b0 >= 247 && b0 <= 250) {
        if (e - p < 2) return false;
        *out = (double)(((int)b0 - 247) * 256 + (int)p[1] + 108);
        c->ip = p + 2;
        return true;
    }
    if (b0 >= 251 && b0 <= 254) {
        if (e - p < 2) return false;
        *out = (double)(-((int)b0 - 251) * 256 - (int)p[1] - 108);
        c->ip = p + 2;
        return true;
    }
    if (b0 == 28) {
        if (e - p < 3) return false;
        *out = (double)(int16_t)(((unsigned)p[1] << 8) | p[2]);
        c->ip = p + 3;
        return true;
    }
    if (b0 == 255) {
        if (e - p < 5) return false;
        *out = (double)(int32_t)cff_be32(p + 1) / 65536.0;
        c->ip = p + 5;
        return true;
    }
    return false;
}

static bool cs_run(cff_cs *c) {
    while (!c->done) {
        if (c->ip >= c->end) {
            if (c->depth > 0) return false; /* subroutine fell off its end */
            return true; /* tolerate a missing endchar: close the contour */
        }
        if (++c->steps > CFF_MAX_STEPS) return false;
        uint8_t b0 = *c->ip;
        if (b0 == 28 || b0 >= 32) {
            double v;
            if (!cs_num(c, &v) || !cs_push(c, v)) return false;
            continue;
        }
        c->ip++;
        if (!cs_op(c, b0)) return false;
    }
    return true;
}

/* ==========================================================================
 * Open and outline
 * ========================================================================== */

bp_cff *bp_cff_open(const uint8_t *data, size_t len) {
    if (!data || len < 4) return NULL;
    const uint8_t *cff = data, *cmap = NULL;
    size_t cff_len = len, cmap_len = 0;
    bool otf = false;
    if (!memcmp(data, "OTTO", 4)) {
        if (!cff_sfnt_cff(data, len, &cff, &cff_len, &cmap, &cmap_len)) return NULL;
        otf = true;
    }
    if (cff_len < 4 || cff[0] != 1) return NULL; /* CFF 1 only; CFF2 falls back */
    unsigned hdr = cff[2];
    if (hdr < 4 || hdr > cff_len || cff[3] < 1 || cff[3] > 4) return NULL;

    bp_cff *f = (bp_cff *)calloc(1, sizeof *f);
    if (!f) return NULL;
    f->data = cff;
    f->len = cff_len;
    f->otf = otf;

    cff_index name_ix, top_ix;
    size_t pos = hdr;
    cff_top t;
    if (!cff_index_parse(&name_ix, cff, cff_len, &pos) ||
        !cff_index_parse(&top_ix, cff, cff_len, &pos) ||
        !cff_index_parse(&f->strings, cff, cff_len, &pos) ||
        !cff_index_parse(&f->gsubrs, cff, cff_len, &pos)) goto fail;
    if (name_ix.count == 0 || top_ix.count == 0) goto fail;
    {
        const uint8_t *top;
        size_t top_len;
        if (!cff_index_get(&top_ix, 0, &top, &top_len)) goto fail;
        if (!cff_parse_top(top, top_len, &t)) goto fail;
    }
    f->cid = t.has_ros;

    /* FontMatrix and units per em (1000 / fm[0] when that is a clean integer). */
    if (t.has_matrix) {
        for (int i = 0; i < 6; i++) {
            if (!isfinite(t.matrix[i])) goto fail;
            f->fm[i] = t.matrix[i];
        }
    } else {
        f->fm[0] = 0.001;
        f->fm[3] = 0.001;
    }
    f->upem = 1000.0;
    if (f->fm[0] > 0.0) {
        double u = floor(1.0 / f->fm[0] + 0.5);
        if (u >= 16.0 && u <= 16384.0 && fabs(f->fm[0] * u - 1.0) < 1e-3) f->upem = u;
    }

    {
        size_t cs_off;
        if (!cff_val_off(t.charstrings, cff_len, &cs_off)) goto fail;
        pos = cs_off;
        if (!cff_index_parse(&f->charstrings, cff, cff_len, &pos)) goto fail;
    }
    if (f->charstrings.count == 0) goto fail;
    f->nglyphs = f->charstrings.count;

    if (!cff_load_charset(f, t.has_charset, t.has_charset ? t.charset : 0.0)) goto fail;

    if (f->cid) {
        size_t fda_off, fds_off;
        if (!t.has_fdarray || !t.has_fdselect) goto fail;
        if (!cff_val_off(t.fdarray, cff_len, &fda_off) ||
            !cff_val_off(t.fdselect, cff_len, &fds_off)) goto fail;
        if (!cff_load_fdarray(f, fda_off)) goto fail;
        if (!cff_load_fdselect(f, fds_off)) goto fail;
        f->cid_map = (cff_pair *)malloc((size_t)f->nglyphs * sizeof *f->cid_map);
        if (!f->cid_map) goto fail;
        for (unsigned g = 0; g < f->nglyphs; g++) {
            f->cid_map[g].key = f->gid_sid[g];
            f->cid_map[g].gid = (uint16_t)g;
        }
        qsort(f->cid_map, f->nglyphs, sizeof *f->cid_map, cff_pair_cmp);
        f->cid_n = f->nglyphs;
    } else {
        if (t.has_private) {
            size_t po, ps;
            if (!cff_val_off(t.priv_size, cff_len, &ps) ||
                !cff_val_off(t.priv_off, cff_len, &po) || ps > cff_len - po) goto fail;
            cff_private_load(f, po, ps, &f->base_fd);
        }
        if (!otf) cff_load_encoding(f, t.has_encoding, t.has_encoding ? t.encoding : 0.0);
    }

    if (otf) cff_parse_cmap(f, cmap, cmap_len);
    bp_path_init(&f->scratch);
    return f;

fail:
    bp_cff_close(f);
    return NULL;
}

/* Flattening tolerance, in font units, for a CFF outline drawn at `dev_scale`
 * device pixels per font unit: a quarter pixel normally, 1/32 of the em (never
 * under 0.01 px) below an 8 px em so tiny glyph curves do not collapse. */
static double cff_flat_tol(double dev_scale, double upem) {
    double tol_px = 0.25;
    double em_px = dev_scale * (upem > 0.0 ? upem : 1000.0);
    if (em_px < 8.0) {
        tol_px = em_px / 32.0;
        if (tol_px < 0.01) tol_px = 0.01;
    }
    double flat = dev_scale > 1e-9 ? tol_px / dev_scale : 0.25;
    if (flat < 1e-3) flat = 1e-3;
    return flat;
}

int bp_cff_outline(bp_cff *f, int gid, uint32_t unicode, unsigned code,
                   bp_mat em_to_dev, const bp_path **out_path, double *out_upem) {
    if (out_path) *out_path = NULL;
    if (out_upem) *out_upem = 1000.0;
    if (!f) return -1;
    if (out_upem) *out_upem = f->upem;

    uint32_t gi;
    if (gid < 0) {
        int g = bp_cff_lookup(f, unicode, code);
        if (g <= 0) return -1;
        gi = (uint32_t)g;
    } else if (f->cid) {
        uint32_t g;
        if (!bp_cff_cid_to_gid(f, (uint32_t)gid, &g)) return -1;
        gi = g;
    } else {
        if ((uint32_t)gid >= f->nglyphs) return -1;
        gi = (uint32_t)gid;
    }
    const uint8_t *cs;
    size_t cslen;
    if (!cff_index_get(&f->charstrings, gi, &cs, &cslen)) return -1;
    const cff_fd *fd;
    if (f->cid) {
        unsigned idx = f->fdsel ? f->fdsel[gi] : 0;
        if (idx >= f->nfd) return -1;
        fd = &f->fds[idx];
    } else {
        fd = &f->base_fd;
    }

    /* Same tiny-em flattening tolerance as emb_flat_tol() in bp_embedded.c. */
    bp_mat ctm = bp_mat_mul((bp_mat){1.0 / f->upem, 0.0, 0.0, 1.0 / f->upem, 0.0, 0.0}, em_to_dev);
    double dev_scale = bp_mat_scale(ctm);
    double flat = cff_flat_tol(dev_scale, f->upem);

    bp_path_reset(&f->scratch);
    cff_cs c;
    memset(&c, 0, sizeof c);
    c.font = f;
    c.path = &f->scratch;
    c.fd = fd;
    c.ip = cs;
    c.end = cs + cslen;
    c.flat = flat;
    c.in_header = true;
    c.rng = 0x9e3779b9u;
    if (!cs_run(&c)) {
        bp_path_reset(&f->scratch);
        return -1;
    }
    {
        bp_path *p = &f->scratch;
        if (p->sub_len > 0) {
            bp_subpath *last = &p->subs[p->sub_len - 1];
            if (BP_SUB_COUNT(last) <= 1) {
                /* trailing move with no drawing: FreeType reports no contour */
                p->pt_len--;
                p->sub_len--;
            } else {
                cs_close(&c);
            }
        }
    }
    if (f->scratch.sub_len == 0 || f->scratch.pt_len == 0) return 0;
    /* A single lone point (a moveto with no drawing) is blank too. */
    if (f->scratch.pt_len == 1) {
        bp_path_reset(&f->scratch);
        return 0;
    }
    if (out_path) *out_path = &f->scratch;
    return 1;
}
