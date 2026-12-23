/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_font.h"
#include "bp_cmap.h"
#include "bp_cidmap.h"
#include "bp_encoding.h"
#include "bp_widths.h"
#include "bp_embedded.h"
#include "bp_docfonts.h"

/* Arena-local so independent renders never share a mutable font face.
 *
 * Character code -> CID:
 *   simple font       1 byte, CID is the byte; /Encoding + /Widths
 *   Identity-H/-V     2 bytes big-endian, CID == code (-V selects vertical)
 *   custom CMap       non-Identity /Encoding stream or named CMap; bp_cidmap
 *                     decodes 1..4 bytes, and WMode 1 selects vertical
 * Glyph selection: CIDFontType0 uses gid = CID (the CFF program owns the
 * mapping); CIDFontType2 uses /CIDToGIDMap when it is a stream and the CID
 * itself when the map is Identity or absent; simple fonts pass gid < 0 so the
 * embedded face resolves Unicode, raw code, then the symbolic range. */
#define BP_FONT_EXT_CACHE 256
typedef struct bp_font_ext_slot {
    double width;   /* raw /Widths value, or -1 for the half-em fallback */
    uint32_t cps[4];
    uint8_t ncp;
    uint8_t valid;
} bp_font_ext_slot;

struct bp_pdf_font {
    bp_pdf_font *next;
    bp_font_ext_slot *ext_cache; /* extraction-only simple-code memo, lazy */
    bp_val *dict;
    bp_val *cidfont;   /* descendant CIDFont dict, or dict for simple fonts */
    bp_widths *widths;
    bp_cmap *unicode;  /* /ToUnicode, NULL when absent or unreadable */
    bp_cidmap *cidmap; /* custom /Encoding CMap; NULL for simple and Identity */
    bp_cmap *cid_unicode; /* system <Registry>-<Ordering>-UCS2 map for a declared
                           * non-Identity CID collection other than Adobe-GB1,
                           * NULL when none */
    bool cid_collection; /* /CIDSystemInfo names a non-Identity collection: a raw
                          * CID is not its Unicode scalar */
    bool cid_gb1;      /* Adobe-GB1: resolve CIDs with the embedded standard
                        * Adobe-GB1-UCS2 table, never with a system CMap */
    uint32_t encoding[256];
    const char *glyph_names[256]; /* per-code PDF glyph name from /Differences or the
                                   * embedded built-in encoding, NULL when unnamed */
    bool cid;
    bool cid_type0;    /* CIDFontType0: glyph index is the CID */
    bool has_encoding; /* simple font explicitly declares /Encoding */
    bool is_sysfont;   /* face is a non-embedded system substitute font */
    bool is_type1;     /* simple /Subtype /Type1 font */
    bool is_symbolic;  /* FontDescriptor /Flags bit 2 (Symbolic) is set */
    bool cid_japan1;   /* Adobe-Japan1 collection */
    bool identity_v;   /* /Encoding /Identity-V: native two-byte identity, vertical */
    bool face_loaded;  /* embedded program lookup already attempted */
    uint8_t *gids;
    size_t gids_len;
    /* Decoded embedded program. An indirect FontFile stream is served by the
     * document cache (bp_docfonts.h) and this font holds one cache reference
     * for as long as its face may read the bytes; a direct stream, which is
     * not a cacheable font-program object, is decoded here instead. */
    bp_font_program *program;
    uint8_t *owned_program;
    bp_embedded *face;
    /* Stable lookup key for dict copies parsed from the same PDF object. The
     * document parser allocates a fresh value tree each time it resolves an
     * indirect font reference, so pointer equality alone lets repeated
     * resource lookups fill the arena list with duplicates. The key is an
     * exact structural fingerprint of the value tree (names, strings, numbers,
     * indirect reference object/gen numbers and direct streams), never an
     * address; key_ok is false when the bounded walk gave up, in which case
     * this entry only matches by pointer. */
    uint64_t key_hash;
    bool key_ok;
};

/* Vertical writing is selected by the font's CMap (WMode 1): Identity-V on
 * the native identity path, or a named vertical CMap / custom CMap stream with
 * /WMode 1 through bp_cidmap_vertical(). Identity-H and simple fonts keep the
 * native horizontal path. */
bool bp_font_vertical(const bp_pdf_font *f) {
    if (!f || !f->cid) return false;
    return f->identity_v || (f->cidmap && bp_cidmap_vertical(f->cidmap));
}

void bp_pdf_fonts_free(bp_pdf_font *f) {
    for (; f; f = f->next) {
        if (f->face) bp_embedded_close(f->face);
        if (f->cidmap) bp_cidmap_free(f->cidmap);
        if (f->unicode) bp_cmap_free(f->unicode);
        if (f->cid_unicode) bp_cmap_free(f->cid_unicode);
        if (f->widths) bp_widths_free(f->widths);
        /* The face reads the program bytes, so close it before dropping the
         * cache reference that keeps them alive. */
        if (f->program) bp_font_program_release(f->program);
        free(f->owned_program);
        free(f->gids);
        free(f->ext_cache);
    }
}

static bool named(bp_val *v, const char *name) {
    return v && v->type == BP_VAL_NAME && !strcmp(v->u.str.s, name);
}

/* Bounded structural fingerprint used to recognise the same font object after
 * the parser has copied it into a new arena allocation. Both the hash walk and
 * the equality walk stop at a fixed node budget and depth, so an adversarial
 * value tree cannot turn the 128-entry arena lookup into unbounded work; when
 * the budget runs out the incoming dict simply is not deduplicated. */
#define BP_FONT_KEY_HASH_SEED 1469598103934665603ull
#define BP_FONT_KEY_NODE_BUDGET 1024
#define BP_FONT_KEY_MAX_DEPTH 16

typedef struct {
    uint64_t hash;
    int nodes;
    bool ok;
} bp_font_key;

static inline uint64_t font_key_mix(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ull;
    return h ^ (h >> 29);
}

static uint64_t font_key_bytes(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    while (n >= 8) {
        uint64_t w;
        memcpy(&w, b, sizeof(w));
        h = font_key_mix(h, w);
        b += 8;
        n -= 8;
    }
    while (n > 0) {
        h = font_key_mix(h, *b++);
        n--;
    }
    return h;
}

static void font_key_hash_val(bp_val *v, int depth, bp_font_key *k) {
    if (!k->ok) return;
    if (depth > BP_FONT_KEY_MAX_DEPTH || ++k->nodes > BP_FONT_KEY_NODE_BUDGET) {
        k->ok = false;
        return;
    }
    if (!v) {
        k->hash = font_key_mix(k->hash, 0xffffffffffffffffull);
        return;
    }
    k->hash = font_key_mix(k->hash, (uint64_t)v->type);
    switch (v->type) {
    case BP_VAL_NULL:
        break;
    case BP_VAL_BOOL:
        k->hash = font_key_mix(k->hash, (uint64_t)(uint32_t)v->u.b);
        break;
    case BP_VAL_INT:
        k->hash = font_key_mix(k->hash, (uint64_t)v->u.i);
        break;
    case BP_VAL_REAL: {
        uint64_t bits = 0;
        memcpy(&bits, &v->u.r, sizeof(bits));
        k->hash = font_key_mix(k->hash, bits);
        break;
    }
    case BP_VAL_NAME:
    case BP_VAL_STR:
        k->hash = font_key_mix(k->hash, (uint64_t)v->u.str.len);
        k->hash = font_key_bytes(k->hash, v->u.str.s, v->u.str.len);
        break;
    case BP_VAL_REF:
        k->hash = font_key_mix(k->hash, (uint64_t)(uint32_t)v->u.ref.num);
        k->hash = font_key_mix(k->hash, (uint64_t)(uint32_t)v->u.ref.gen);
        break;
    case BP_VAL_ARRAY:
        k->hash = font_key_mix(k->hash, (uint64_t)v->u.arr.len);
        for (int i = 0; i < v->u.arr.len; i++)
            font_key_hash_val(v->u.arr.items[i], depth + 1, k);
        break;
    case BP_VAL_DICT:
        k->hash = font_key_mix(k->hash, (uint64_t)v->u.dict.len);
        for (int i = 0; i < v->u.dict.len; i++) {
            const char *key = v->u.dict.kvs[i].key;
            size_t kn = key ? strlen(key) : 0;
            k->hash = font_key_mix(k->hash, (uint64_t)kn);
            k->hash = font_key_bytes(k->hash, key, kn);
            font_key_hash_val(v->u.dict.kvs[i].val, depth + 1, k);
        }
        break;
    case BP_VAL_STREAM:
        k->hash = font_key_mix(k->hash, (uint64_t)v->u.stream.obj_num);
        k->hash = font_key_mix(k->hash, (uint64_t)v->u.stream.data_off);
        k->hash = font_key_mix(k->hash, (uint64_t)v->u.stream.data_len);
        font_key_hash_val(v->u.stream.dict, depth + 1, k);
        break;
    }
}

static bool font_key_equal_val(bp_val *a, bp_val *b, int depth, int *nodes) {
    if (!a || !b) return a == b;
    if (depth > BP_FONT_KEY_MAX_DEPTH || ++*nodes > BP_FONT_KEY_NODE_BUDGET) return false;
    if (a->type != b->type) return false;
    switch (a->type) {
    case BP_VAL_NULL:
        return true;
    case BP_VAL_BOOL:
        return (a->u.b != 0) == (b->u.b != 0);
    case BP_VAL_INT:
        return a->u.i == b->u.i;
    case BP_VAL_REAL: {
        uint64_t ab = 0, bb = 0;
        memcpy(&ab, &a->u.r, sizeof(ab));
        memcpy(&bb, &b->u.r, sizeof(bb));
        return ab == bb;
    }
    case BP_VAL_NAME:
    case BP_VAL_STR:
        return a->u.str.len == b->u.str.len &&
               (a->u.str.len == 0 || memcmp(a->u.str.s, b->u.str.s, a->u.str.len) == 0);
    case BP_VAL_REF:
        return a->u.ref.num == b->u.ref.num && a->u.ref.gen == b->u.ref.gen;
    case BP_VAL_ARRAY:
        if (a->u.arr.len != b->u.arr.len) return false;
        for (int i = 0; i < a->u.arr.len; i++)
            if (!font_key_equal_val(a->u.arr.items[i], b->u.arr.items[i], depth + 1, nodes))
                return false;
        return true;
    case BP_VAL_DICT:
        if (a->u.dict.len != b->u.dict.len) return false;
        for (int i = 0; i < a->u.dict.len; i++) {
            const char *ka = a->u.dict.kvs[i].key, *kb = b->u.dict.kvs[i].key;
            if (!ka || !kb) {
                if (ka != kb) return false;
            } else if (strcmp(ka, kb) != 0) {
                return false;
            }
            if (!font_key_equal_val(a->u.dict.kvs[i].val, b->u.dict.kvs[i].val,
                                    depth + 1, nodes))
                return false;
        }
        return true;
    case BP_VAL_STREAM:
        return a->u.stream.obj_num == b->u.stream.obj_num &&
               a->u.stream.data_off == b->u.stream.data_off &&
               a->u.stream.data_len == b->u.stream.data_len &&
               font_key_equal_val(a->u.stream.dict, b->u.stream.dict, depth + 1, nodes);
    }
    return false;
}

static bool font_key_same(const bp_pdf_font *f, bp_val *dict, const bp_font_key *k) {
    if (!f || !k->ok || !f->key_ok || f->key_hash != k->hash) return false;
    int nodes = 0;
    return font_key_equal_val(f->dict, dict, 0, &nodes);
}

/* Opens the embedded font program (or TrueType fallback face) on first
 * drawing use. Extraction never reaches here, so text search does not decode
 * or keep font files. Each stream
 * is capped before decoding and the decoded size is checked again: font
 * programs at most BP_DOCFONTS_MAX_PROGRAM_BYTES (32 MiB), a CIDToGIDMap at
 * most 128 KiB. The program itself comes from the document-level decoded
 * program cache when the stream is an indirect font-program object, so a
 * second arena, page or render reuses the decoded bytes without holding a
 * shared face; this font keeps one program reference until it is freed. */
/* Static process-wide cache of Standard-14 / URW Base-35 system font files
 * for non-embedded simple fonts (FreeType builds only). Loaded once on demand. */
#ifdef BP_HAVE_FREETYPE
enum { BP_SYSFONT_SLOTS = 25 };
static pthread_mutex_t g_sysfont_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool tried;
    uint8_t *data;
    size_t len;
    int face_index;
} g_sysfont_cache[BP_SYSFONT_SLOTS];

static const struct { const char *name; int face_index; } k_sysfont_files[BP_SYSFONT_SLOTS][3] = {
    {{"NimbusRoman-Regular.otf", 0},         {"LiberationSerif-Regular.ttf", 0},     {"Times.ttc", 0}},             /* 0: Times-Roman */
    {{"NimbusRoman-Bold.otf", 0},            {"LiberationSerif-Bold.ttf", 0},        {"Times.ttc", 1}},             /* 1: Times-Bold */
    {{"NimbusRoman-Italic.otf", 0},          {"LiberationSerif-Italic.ttf", 0},      {"Times.ttc", 2}},             /* 2: Times-Italic */
    {{"NimbusRoman-BoldItalic.otf", 0},      {"LiberationSerif-BoldItalic.ttf", 0},  {"Times.ttc", 3}},             /* 3: Times-BoldItalic */
    {{"NimbusSans-Regular.otf", 0},          {"LiberationSans-Regular.ttf", 0},      {"Helvetica.ttc", 0}},         /* 4: Helvetica */
    {{"NimbusSans-Bold.otf", 0},             {"LiberationSans-Bold.ttf", 0},         {"Helvetica.ttc", 1}},         /* 5: Helvetica-Bold */
    {{"NimbusSans-Italic.otf", 0},           {"LiberationSans-Italic.ttf", 0},       {"Helvetica.ttc", 2}},         /* 6: Helvetica-Oblique */
    {{"NimbusSans-BoldItalic.otf", 0},       {"LiberationSans-BoldItalic.ttf", 0},   {"Helvetica.ttc", 3}},         /* 7: Helvetica-BoldOblique */
    {{"NimbusSansNarrow-Regular.otf", 0},    {"Arial Narrow.ttf", 0},                {"LiberationSans-Regular.ttf", 0}}, /* 8: ArialNarrow */
    {{"NimbusSansNarrow-Bold.otf", 0},       {"Arial Narrow Bold.ttf", 0},           {"LiberationSans-Bold.ttf", 0}},    /* 9: ArialNarrow-Bold */
    {{"NimbusMonoPS-Regular.otf", 0},        {"LiberationMono-Regular.ttf", 0},      {"Courier.ttc", 0}},           /* 10: Courier */
    {{"NimbusMonoPS-Bold.otf", 0},           {"LiberationMono-Bold.ttf", 0},         {"Courier.ttc", 1}},           /* 11: Courier-Bold */
    {{"NimbusMonoPS-Italic.otf", 0},         {"LiberationMono-Italic.ttf", 0},       {"Courier.ttc", 2}},           /* 12: Courier-Oblique */
    {{"NimbusMonoPS-BoldItalic.otf", 0},     {"LiberationMono-BoldItalic.ttf", 0},   {"Courier.ttc", 3}},           /* 13: Courier-BoldOblique */
    {{"D050000L.otf", 0},                    {"ZapfDingbats.ttf", 0},                {NULL, 0}},                    /* 14: ZapfDingbats */
    {{"Impact.ttf", 0},                      {"NimbusSansNarrow-Bold.otf", 0},       {"LiberationSans-Bold.ttf", 0}}, /* 15: Impact */
    {{"Times New Roman.ttf", 0},             {"LiberationSerif-Regular.ttf", 0},     {"NimbusRoman-Regular.otf", 0}}, /* 16: TimesNewRoman */
    {{"Times New Roman Bold.ttf", 0},        {"LiberationSerif-Bold.ttf", 0},        {"NimbusRoman-Bold.otf", 0}},    /* 17: TimesNewRoman-Bold */
    {{"Times New Roman Italic.ttf", 0},      {"LiberationSerif-Italic.ttf", 0},      {"NimbusRoman-Italic.otf", 0}},  /* 18: TimesNewRoman-Italic */
    {{"Times New Roman Bold Italic.ttf", 0}, {"LiberationSerif-BoldItalic.ttf", 0},  {"NimbusRoman-BoldItalic.otf", 0}}, /* 19: TimesNewRoman-BoldItalic */
    {{"Arial.ttf", 0},                       {"LiberationSans-Regular.ttf", 0},      {"NimbusSans-Regular.otf", 0}},  /* 20: Arial */
    {{"Arial Bold.ttf", 0},                  {"LiberationSans-Bold.ttf", 0},         {"NimbusSans-Bold.otf", 0}},     /* 21: Arial-Bold */
    {{"Arial Italic.ttf", 0},                {"LiberationSans-Italic.ttf", 0},       {"NimbusSans-Italic.otf", 0}},   /* 22: Arial-Italic */
    {{"Arial Bold Italic.ttf", 0},           {"LiberationSans-BoldItalic.ttf", 0},   {"NimbusSans-BoldItalic.otf", 0}}, /* 23: Arial-BoldItalic */
    {{"Hiragino Sans GB.ttc", 0},            {"NotoSansCJK-Regular.ttc", 0},         {"DroidSansFallbackFull.ttf", 0}} /* 24: CJK fallback */
};

static int sysfont_slot_for_name(const char *bf) {
    if (!bf || !bf[0]) return -1;
    /* Skip subset prefix like ABCDEF+ */
    const char *plus = strchr(bf, '+');
    if (plus && plus - bf == 6) bf = plus + 1;
    bool bold = (strstr(bf, "Bold") != NULL || strstr(bf, "bold") != NULL ||
                 strstr(bf, "Heavy") != NULL || strstr(bf, "Black") != NULL);
    bool ital = (strstr(bf, "Italic") != NULL || strstr(bf, "Oblique") != NULL ||
                 strstr(bf, "Slant") != NULL);
    if (strstr(bf, "ZapfDingbats") || strstr(bf, "Dingbats")) return 14;
    if (strstr(bf, "Impact")) return 15;
    if (strstr(bf, "Symbol")) return -1; /* keep Symbol on encoding/fallback */
    if (strstr(bf, "Courier") || strstr(bf, "Mono") || strstr(bf, "Consolas")) {
        return 10 + (bold ? 1 : 0) + (ital ? 2 : 0);
    }
    if (strstr(bf, "Narrow") || strstr(bf, "Condensed") || strstr(bf, "Cn")) {
        return bold ? 9 : 8;
    }
    if (strstr(bf, "TimesNewRoman") || strstr(bf, "Times New Roman")) {
        return 16 + (bold ? 1 : 0) + (ital ? 2 : 0);
    }
    if (strstr(bf, "Arial")) {
        return 20 + (bold ? 1 : 0) + (ital ? 2 : 0);
    }
    if (strstr(bf, "Times") || strstr(bf, "Serif") || strstr(bf, "Roman") ||
        strstr(bf, "Georgia") || strstr(bf, "Garamond") || strstr(bf, "Palatino")) {
        return (bold ? 1 : 0) + (ital ? 2 : 0);
    }
    if (strstr(bf, "Helvetica") || strstr(bf, "Sans") ||
        strstr(bf, "Verdana") || strstr(bf, "Calibri") || strstr(bf, "Tahoma")) {
        return 4 + (bold ? 1 : 0) + (ital ? 2 : 0);
    }
    if (strstr(bf, "KozMin") || strstr(bf, "KozGo") || strstr(bf, "Heisei") ||
        strstr(bf, "Ryumin") || strstr(bf, "GothicBBB") || strstr(bf, "Mincho") ||
        strstr(bf, "MS-Gothic") || strstr(bf, "HiraMin") || strstr(bf, "HiraKaku")) {
        return 24;
    }
    return -1;
}

static const uint8_t *sysfont_load_bytes(int slot, size_t *out_len, int *out_face_idx) {
    if (slot < 0 || slot >= BP_SYSFONT_SLOTS) return NULL;
    pthread_mutex_lock(&g_sysfont_mu);
    if (!g_sysfont_cache[slot].tried) {
        g_sysfont_cache[slot].tried = true;
        static const char * const dirs[] = {
            "/usr/share/fonts/gsfonts",
            "/usr/share/fonts/opentype/urw-base35",
            "/usr/share/fonts/urw-base35",
            "/usr/share/fonts/liberation",
            "/usr/share/fonts/truetype/liberation",
            "/usr/share/fonts/truetype/liberation2",
            "/usr/share/fonts/TTF",
            "/System/Library/Fonts/Supplemental",
            "/System/Library/Fonts",
            "/Library/Fonts"
        };
        for (int k = 0; k < 3 && !g_sysfont_cache[slot].data; k++) {
            const char *fn = k_sysfont_files[slot][k].name;
            int fidx = k_sysfont_files[slot][k].face_index;
            if (!fn) continue;
            for (size_t di = 0; di < sizeof(dirs) / sizeof(dirs[0]); di++) {
                char path[512];
                snprintf(path, sizeof(path), "%s/%s", dirs[di], fn);
                FILE *fp = fopen(path, "rb");
                if (!fp) continue;
                if (fseek(fp, 0, SEEK_END) == 0) {
                    long sz = ftell(fp);
                    if (sz > 0 && sz <= 16 * 1024 * 1024) {
                        rewind(fp);
                        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
                        if (buf) {
                            if (fread(buf, 1, (size_t)sz, fp) == (size_t)sz) {
                                g_sysfont_cache[slot].data = buf;
                                g_sysfont_cache[slot].len = (size_t)sz;
                                g_sysfont_cache[slot].face_index = fidx;
                            } else {
                                free(buf);
                            }
                        }
                    }
                }
                fclose(fp);
                if (g_sysfont_cache[slot].data) break;
            }
        }
    }
    const uint8_t *d = g_sysfont_cache[slot].data;
    *out_len = g_sysfont_cache[slot].len;
    if (out_face_idx) *out_face_idx = g_sysfont_cache[slot].face_index;
    pthread_mutex_unlock(&g_sysfont_mu);
    return d;
}
#endif

static void font_load_face(bp_doc *doc, bp_arena *arena, bp_pdf_font *f) {
    if (f->face_loaded) return;
    f->face_loaded = true;
    bp_val *fd = bp_dict_get_resolved(doc, arena, f->cidfont, "FontDescriptor");
    bp_val *file = NULL;
    if (fd && fd->type == BP_VAL_DICT) {
        if (f->cid && f->cid_type0) {
            /* CIDFontType0 outlines live in FontFile3 (CIDFontType0C or OpenType CFF),
             * though some producers store them under FontFile or FontFile2. */
            file = bp_dict_get_resolved(doc, arena, fd, "FontFile3");
            if (!file) file = bp_dict_get_resolved(doc, arena, fd, "FontFile");
            if (!file) file = bp_dict_get_resolved(doc, arena, fd, "FontFile2");
        } else {
            file = bp_dict_get_resolved(doc, arena, fd, "FontFile2");
            if (!file) file = bp_dict_get_resolved(doc, arena, fd, "FontFile3");
            if (!file && !f->cid) file = bp_dict_get_resolved(doc, arena, fd, "FontFile");
        }
    }
    if (!file || file->type != BP_VAL_STREAM || file->u.stream.data_len > BP_DOCFONTS_MAX_PROGRAM_BYTES) {
#ifdef BP_HAVE_FREETYPE
        {
            bp_val *bf = bp_dict_get_resolved(doc, arena, f->cid ? f->cidfont : f->dict, "BaseFont");
            if ((!bf || bf->type != BP_VAL_NAME) && f->cid) {
                bf = bp_dict_get_resolved(doc, arena, f->dict, "BaseFont");
            }
            if (bf && bf->type == BP_VAL_NAME) {
                int slot = sysfont_slot_for_name(bf->u.str.s);
                size_t slen = 0;
                int fidx = 0;
                const uint8_t *sdata = sysfont_load_bytes(slot, &slen, &fidx);
                if (sdata && slen > 0) {
                    f->face = bp_embedded_open_index(sdata, slen, fidx);
                    if (f->face) f->is_sysfont = true;
                }
            }
        }
#endif
        return;
    }
    if (f->cid) {
        bp_val *map = bp_dict_get_resolved(doc, arena, f->cidfont, "CIDToGIDMap");
        if (map && !named(map, "Identity")) {
            f->gids = bp_decode_stream(doc, arena, map, &f->gids_len);
            if (!f->gids || f->gids_len > 131072) return;
        }
    }
    const uint8_t *bytes = NULL;
    size_t n = 0;
    /* The cache owns indirect stream objects only and returns one reference
     * that is kept here; a direct stream value is not a font-program object
     * and is decoded locally. */
    if (file->u.stream.obj_num > 0) {
        f->program = bp_docfonts_program_acquire(doc, arena, file, NULL);
        if (f->program) bytes = bp_font_program_data(f->program, &n);
    } else {
        f->owned_program = bp_decode_stream(doc, arena, file, &n);
        bytes = f->owned_program;
    }
    if (bytes && n && n <= BP_DOCFONTS_MAX_PROGRAM_BYTES) f->face = bp_embedded_open(bytes, n);
    if (!f->face) {
        if (f->program) bp_font_program_release(f->program);
        f->program = NULL;
        free(f->owned_program);
        f->owned_program = NULL;
    }
}

static bp_pdf_font *pdf_font_get_impl(bp_doc *doc, bp_arena *arena, bp_val *dict, bool render, bool allow_plain_helv) {
    if (!dict || dict->type != BP_VAL_DICT) return NULL;
    /* The 128-entry walk bound stays: genuinely distinct fonts past it still
     * fall through to the generic path, while copies of an already cached
     * value tree resolve to that entry and never grow the list. */
    bp_font_key key = {BP_FONT_KEY_HASH_SEED, 0, true};
    bool have_key = false;
    bp_pdf_font *key_match = NULL;
    int count = 0;
    for (bp_pdf_font *it = arena->pdf_fonts; it; it = it->next) {
        if (it->dict == dict) {
            /* A font cached by extraction has no embedded face yet. */
            if (render) font_load_face(doc, arena, it);
            return it;
        }
        /* The overwhelmingly common repeat /Tf names the same arena dict
         * already cached by pointer; fingerprint the tree only when no
         * pointer match exists, so a copied dict can still deduplicate. */
        if (!have_key) {
            font_key_hash_val(dict, 0, &key);
            have_key = true;
        }
        if (font_key_same(it, dict, &key)) {
            key_match = it;
            break;
        }
        if (++count >= 128) return NULL;
    }
    /* The first font in an empty arena never entered the loop: fingerprint it
     * here so its stored key is real and later copies can deduplicate. */
    if (!have_key) font_key_hash_val(dict, 0, &key);
    /* Type 3 fonts paint content streams, not glyph programs; the renderer
     * interprets them itself. */
    if (named(bp_dict_get_resolved(doc, arena, dict, "Subtype"), "Type3")) return NULL;
    bp_val *desc = bp_dict_get_resolved(doc, arena, dict, "DescendantFonts");
    bool cid = desc && desc->type == BP_VAL_ARRAY && desc->u.arr.len > 0;
    bp_val *font = cid ? bp_resolve(doc, arena, desc->u.arr.items[0]) : dict;
    if (!font || font->type != BP_VAL_DICT) return NULL;
    /* Keep the fast stbtt bitmap path for plain filled /Helvetica labels;
     * stroked/clipped/pattern text calls bp_pdf_font_get_outline() instead. */
    if (render && !allow_plain_helv && !cid && !bp_dict_get(dict, "Widths") &&
        !bp_dict_get(dict, "Encoding") && !bp_dict_get(dict, "FontDescriptor") &&
        !bp_dict_get(dict, "ToUnicode") && named(bp_dict_get(dict, "BaseFont"), "Helvetica"))
        return NULL;
    if (key_match) {
        if (render) font_load_face(doc, arena, key_match);
        return key_match;
    }

    bp_cidmap *cidmap = NULL;
    bool identity_v = false;
    if (cid) {
        bp_val *enc = bp_dict_get_resolved(doc, arena, dict, "Encoding");
        if (named(enc, "Identity-H")) {
            /* Two-byte codes, CID == code; no map object needed. */
        } else if (named(enc, "Identity-V")) {
            /* Same identity mapping, vertical writing. Kept on the native
             * path so extraction keeps the CID-derived Unicode fallback. */
            identity_v = true;
        } else if (enc && (enc->type == BP_VAL_STREAM || enc->type == BP_VAL_NAME)) {
            /* Custom CMap stream, or a named CMap that bp_cidmap knows (a
             * predefined CJK CMap). If it cannot be decoded the font is left
             * to the generic fallback path. */
            cidmap = bp_cidmap_create(doc, arena, enc);
            if (!cidmap) return NULL;
        } else {
            /* Missing Encoding: not a composite font we can decode. */
            return NULL;
        }
    }

    bp_pdf_font *f = bp_arena_alloc(arena, sizeof(*f));
    if (!f) { bp_cidmap_free(cidmap); return NULL; }
    memset(f, 0, sizeof(*f));
    f->dict = dict;
    f->key_hash = key.hash;
    f->key_ok = key.ok;
    f->cidfont = font;
    f->cidmap = cidmap;
    f->next = arena->pdf_fonts;
    arena->pdf_fonts = f;
    f->cid = cid;
    f->identity_v = identity_v;
    if (cid) f->cid_type0 = named(bp_dict_get_resolved(doc, arena, font, "Subtype"), "CIDFontType0");
    else {
        f->is_type1 = named(bp_dict_get_resolved(doc, arena, font, "Subtype"), "Type1");
        f->has_encoding = (bp_dict_get(font, "Encoding") != NULL);
        bp_val *fd_s = bp_dict_get_resolved(doc, arena, font, "FontDescriptor");
        if (fd_s && fd_s->type == BP_VAL_DICT) {
            int64_t fl = bp_val_int(bp_dict_get_resolved(doc, arena, fd_s, "Flags"), 0);
            f->is_symbolic = (fl & 4) != 0;
        }
        bp_encoding_init(doc, arena, font, f->encoding, f->glyph_names);
    }
    f->widths = bp_widths_create(doc, arena, font, cid);
    size_t n = 0;
    bp_val *tu = bp_dict_get_resolved(doc, arena, dict, "ToUnicode");
    uint8_t *buf = bp_decode_stream(doc, arena, tu, &n);
    if (buf && n && n <= 4194304) f->unicode = bp_cmap_parse(buf, n);
    free(buf);
    /* A composite font's CIDs belong to the character collection named by its
     * /CIDSystemInfo. For a registered Adobe collection a CID is not a Unicode
     * scalar, so it is resolved with the collection's standard
     * "<Registry>-<Ordering>-UCS2" map rather than invented from the CID
     * number. Adobe-GB1 uses the copy embedded in the engine (the standard
     * Adobe-GB1-UCS2 resource, no system CMap needed); other collections load
     * their map from the system when installed. Ordering (Identity) keeps the
     * historical raw CID fallback. If no map exists the extraction fallback
     * emits U+FFFD, not the CID as if it were Unicode. */
    if (cid) {
        bp_val *si = bp_dict_get_resolved(doc, arena, font, "CIDSystemInfo");
        bp_val *reg = si && si->type == BP_VAL_DICT
            ? bp_dict_get_resolved(doc, arena, si, "Registry") : NULL;
        bp_val *ord = si && si->type == BP_VAL_DICT
            ? bp_dict_get_resolved(doc, arena, si, "Ordering") : NULL;
        bool have_reg = reg && (reg->type == BP_VAL_STR || reg->type == BP_VAL_NAME);
        bool have_ord = ord && (ord->type == BP_VAL_STR || ord->type == BP_VAL_NAME);
        if (have_reg && have_ord && !(ord->u.str.len == 8 &&
                                      !memcmp(ord->u.str.s, "Identity", 8))) {
            f->cid_collection = true;
            if (bp_cidmap_is_gb1(reg->u.str.s, reg->u.str.len, ord->u.str.s, ord->u.str.len))
                f->cid_gb1 = true;
            else {
                if (reg->u.str.len == 5 && !memcmp(reg->u.str.s, "Adobe", 5) &&
                    ord->u.str.len == 6 && !memcmp(ord->u.str.s, "Japan1", 6))
                    f->cid_japan1 = true;
                f->cid_unicode = bp_cidmap_collection_unicode(reg->u.str.s, reg->u.str.len,
                                                              ord->u.str.s, ord->u.str.len);
            }
        }
    }
    if (render) font_load_face(doc, arena, f);
    return f;
}

bp_pdf_font *bp_pdf_font_get(bp_doc *doc, bp_arena *arena, bp_val *dict, bool render) {
    return pdf_font_get_impl(doc, arena, dict, render, false);
}

bp_pdf_font *bp_pdf_font_get_outline(bp_doc *doc, bp_arena *arena, bp_val *dict) {
    return pdf_font_get_impl(doc, arena, dict, true, true);
}

static size_t utf8(uint32_t c, uint8_t out[4]) {
    if (c < 128) { out[0] = (uint8_t)c; return 1; }
    size_t n = c < 2048 ? 2 : c < 65536 ? 3 : 4;
    for (size_t i = n - 1; i; i--) { out[i] = 128 | (c & 63); c >>= 6; }
    out[0] = (uint8_t)((n == 2 ? 192 : n == 3 ? 224 : 240) | c);
    return n;
}

/* One Unicode scalar: zero, surrogates and out-of-range values become U+FFFD. */
static inline uint32_t font_scalar(uint32_t cp) {
    if (!cp || cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfff)) return 0xfffdu;
    return cp;
}

/* Extraction additionally turns Unicode noncharacters into U+FFFD. */
static inline uint32_t font_text_scalar(uint32_t cp) {
    if ((cp & 0xfffeu) == 0xfffeu || (cp >= 0xfdd0u && cp <= 0xfdefu)) return 0xfffdu;
    return font_scalar(cp);
}

/* Fallback Unicode when ToUnicode has no mapping for a code.
 * Simple fonts use their encoding table (base encoding plus Differences glyph
 * names). Identity-H composite fonts have CID == code, so the CID is used when
 * it is a printable scalar: an unmapped control code, noncharacter or
 * surrogate is a placeholder, not text. A custom CMap's character codes are
 * an encoding of their own and its CIDs are glyph selectors, so without
 * ToUnicode there is no Unicode to recover and U+FFFD is emitted per code. */
static inline uint32_t font_fallback_cp(const bp_pdf_font *f, uint32_t code, unsigned cid) {
    uint32_t cp = 0;
    if (!f->cid) {
        if (code < 256) cp = f->encoding[code];
    } else if (!f->cidmap) {
        if (cid >= 0x20 && cid <= 0x10ffff && !(cid >= 0x7f && cid < 0xa0) &&
            (cid & 0xfffeu) != 0xfffe)
            cp = cid;
    }
    return font_scalar(cp);
}

/* Extraction fallback Unicode sequence when ToUnicode has no mapping for a code.
 * Simple fonts use their encoding table (base encoding plus Differences glyph
 * names); ligature values U+FB00..U+FB06 from a glyph name or from
 * MacRomanEncoding expand to their letters, as text tools read them. A simple
 * font that explicitly names single-byte code 32 `.notdef` still uses that
 * code as a word space: subset encodings such as `/Differences [32 /.notdef]`
 * with `/BaseEncoding /WinAnsiEncoding` are found on real datasheets, where
 * code 32 advances the space width but names no glyph. Only this explicit
 * `.notdef` name at code 32 is treated as a space; unnamed or other unknown
 * codes stay U+FFFD, and a ToUnicode mapping for 32 always wins because this
 * fallback runs only when ToUnicode has no mapping. Identity-H composite fonts
 * have CID == code, so the CID is used when it is a printable scalar: an
 * unmapped control code, noncharacter or surrogate is a placeholder, not text.
 * A custom CMap's character codes are an encoding of their own and its CIDs are
 * glyph selectors, so without ToUnicode there is no Unicode to recover and
 * U+FFFD is emitted per code. The same holds for an Identity CID font whose
 * /CIDSystemInfo declares a non-Identity collection (Adobe-GB1, ...): the
 * collection's standard UCS2 map is tried first (font_cid_unicode_seq),
 * embedded for Adobe-GB1 and loaded from the system for other collections;
 * when no map covers the CID the CID number is not emitted as Unicode.
 * Returns 1, or 2 or 3 for a ligature. */
static size_t font_fallback_seq(const bp_pdf_font *f, uint32_t code, unsigned cid,
                                uint32_t out[4]) {
    uint32_t raw = 0;
    if (!f->cid) {
        if (code < 256) raw = f->encoding[code];
        if (!raw && code == 32 && f->glyph_names[32] &&
            !strcmp(f->glyph_names[32], ".notdef")) {
            out[0] = 32;
            return 1;
        }
    } else if (!f->cidmap && !f->cid_collection) {
        if (cid >= 0x20 && cid <= 0x10ffff && !(cid >= 0x7f && cid < 0xa0) &&
            (cid & 0xfffeu) != 0xfffe)
            raw = cid;
    }
    if (!f->cid && raw >= 0xfb00u && raw <= 0xfb06u) {
        static const char *const lig[] = {"ff", "fi", "fl", "ffi", "ffl", "st", "st"};
        const char *letters = lig[raw - 0xfb00u];
        size_t n = 0;
        for (; letters[n]; n++) out[n] = (uint32_t)(uint8_t)letters[n];
        return n;
    }
    out[0] = font_text_scalar(raw);
    return 1;
}

/* ToUnicode sequence for text extraction. Every font matches the code read at
 * its own byte width first. Only a simple font also accepts its one-byte code
 * written with leading zero padding in the CMap (<0042> for 0x42); composite
 * fonts never do, so distinct codes of different byte widths stay distinct.
 * The drawing path keeps using bp_cmap_lookup and the single fallback scalar,
 * so glyph selection is unchanged. */
static size_t font_unicode_seq(const bp_pdf_font *f, uint32_t code, size_t step,
                               uint32_t *out, size_t cap) {
    if (!f->unicode) return 0;
    size_t n = bp_cmap_sequence(f->unicode, code, (int)step, out, cap);
    if (!n && !f->cid) n = bp_cmap_sequence_padded(f->unicode, code, out, cap);
    return n;
}

/* Extraction-only fallback: the declared CID collection's standard Unicode
 * map, keyed by the 2-byte CID. Adobe-GB1 reads the embedded standard
 * resource; another collection reads its system CMap. This runs only when
 * ToUnicode has no mapping for the code. Returns 0 when the font has no
 * collection map or the CID is outside it (the caller then emits U+FFFD). */
static size_t font_cid_unicode_seq(const bp_pdf_font *f, unsigned cid,
                                   uint32_t *out, size_t cap) {
    if (f->cid_gb1) return bp_cidmap_gb1_unicode(cid, out, cap);
    if (!f->cid_unicode) return 0;
    return bp_cmap_sequence(f->cid_unicode, cid, 2, out, cap);
}

/* Advance width for `cid` in text space, with the historical half-em guess for
 * simple fonts that declare neither Widths nor MissingWidth. */
static inline double font_dx(const bp_pdf_font *f, unsigned cid, double size) {
    double width = f->widths ? bp_widths_get(f->widths, cid) : -1;
    return width < 0 ? size * 0.5 : width * size / 1000.0;
}

/* Text-space displacement after one character code in the writing direction:
 * the glyph width w0 plus Tc and Tw in horizontal writing, or the vertical
 * displacement w1y (negative advances downward) plus Tc and Tw in vertical
 * writing. Word spacing applies only to a single-byte code 32. */
static inline double font_step(const bp_pdf_font *f, unsigned cid, double size, double tc,
                               double tw, bool space, bool vertical) {
    double spacing = tc + (space ? tw : 0);
    if (!vertical) return font_dx(f, cid, size) + spacing;
    double w1y = -1000, vx = 0, vy = 880;
    bp_widths_vertical(f->widths, cid, &w1y, &vx, &vy);
    return w1y * size / 1000.0 + spacing;
}

/* Drawing path: one glyph per character code, drawn with the embedded face
 * when there is one and with the collection font otherwise. Multi-character
 * ToUnicode destinations are irrelevant here, so only the first scalar is
 * decoded. In vertical writing each glyph is translated by the negative
 * position vector -v from the pen and the pen moves along y by w1y. */
/* Appends src, transformed by m, to dst. Winding and closure are preserved so
 * TrueType/CFF counters keep cutting holes when glyphs are combined in one path
 * (text clipping, overlapping glyphs stroked as a single path). */
static void font_path_append(bp_path *dst, const bp_path *src, bp_mat m) {
    if (!dst || !src || src->sub_len <= 0) return;
    for (int si = 0; si < src->sub_len; si++) {
        const bp_subpath *sub = &src->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt <= 0) continue;
        const bp_pt *pts = &src->pts[sub->start];
        double x, y;
        bp_mat_apply(m, pts[0].x, pts[0].y, &x, &y);
        bp_path_move(dst, x, y);
        for (int i = 1; i < cnt; i++) {
            bp_mat_apply(m, pts[i].x, pts[i].y, &x, &y);
            bp_path_line(dst, x, y);
        }
        if (BP_SUB_CLOSED(sub)) bp_path_close(dst);
    }
}

static void font_paint_run(bp_pdf_font *f, const uint8_t *bytes, size_t len,
                           double size, double tc, double tw, bp_font_paint *p,
                           double *advance) {
    const bool simple = !f->cid, custom = f->cidmap != NULL;
    const bool vertical = bp_font_vertical(f);
    const float *rgb = p->rgb;
    const bool outline_mode = p->outline != NULL;
    bool outline_ok = true;
    double x = 0, y = 0; /* pen within the run; only x or only y moves */
    size_t i = 0;
    while (i < len) {
        uint32_t code, cid;
        size_t step;
        if (simple) {
            code = bytes[i];
            cid = code;
            step = 1;
        } else if (!custom) {
            if (i + 2 > len) break; /* trailing odd byte of a 2-byte code */
            code = ((uint32_t)bytes[i] << 8) | bytes[i + 1];
            cid = code;
            step = 2;
        } else {
            unsigned id = 0;
            int n = bp_cidmap_next(f->cidmap, bytes + i, len - i, &code, &id);
            if (n <= 0) { i++; continue; } /* byte not in any codespace: resync */
            cid = id;
            step = (size_t)n;
        }
        i += step;

        /* For simple fonts with an explicit /Encoding, or non-embedded Standard-14
         * fonts (whose built-in encoding is populated in f->encoding), glyph rendering
         * follows the font encoding (ISO 32000-1 9.6.6), never /ToUnicode. */
        uint32_t cp = 0;
        bool t1_std = (f->is_type1 && f->face && !f->has_encoding && !f->is_sysfont &&
                       !bp_embedded_has_custom_cmap(f->face));
        bool tt_sym_raw = (!f->cid && !f->is_type1 && f->face && !f->is_sysfont &&
                           !f->has_encoding && f->is_symbolic && !f->unicode);
        if (!f->cid && (f->has_encoding || !f->face || f->is_sysfont) && code < 256 && f->encoding[code]) {
            cp = font_scalar(f->encoding[code]);
        } else if (t1_std && code < 256) {
            cp = f->encoding[code] ? font_scalar(f->encoding[code]) : 0;
        } else if (tt_sym_raw) {
            /* ISO 32000-1 9.6.6.4: embedded symbolic TrueType without /Encoding
             * maps raw byte codes directly through (3,0)/(1,0), never StandardEncoding. */
            cp = 0;
        } else {
            cp = f->unicode ? bp_cmap_lookup(f->unicode, code, (int)step) : 0;
            if (!cp && f->cid && f->cid_collection) {
                uint32_t cseq[BP_CMAP_MAX_SCALARS];
                if (font_cid_unicode_seq(f, cid, cseq, BP_CMAP_MAX_SCALARS) > 0)
                    cp = cseq[0];
                else if (f->cid_japan1) {
                    if (cid >= 1 && cid <= 95) cp = 0x20u + (cid - 1u);
                    else if (cid >= 771 && cid <= 780) cp = 0xFF10u + (cid - 771u);
                    else if (cid >= 781 && cid <= 806) cp = 0xFF21u + (cid - 781u);
                    else if (cid >= 807 && cid <= 832) cp = 0xFF41u + (cid - 807u);
                    else if (cid >= 842 && cid <= 924) cp = 0x3041u + (cid - 842u);
                    else if (cid >= 925 && cid <= 1010) cp = 0x30A1u + (cid - 925u);
                }
            }
            cp = cp ? font_scalar(cp) : font_fallback_cp(f, code, cid);
        }
        /* Horizontal writing: the glyph origin is the pen (x, 0). Vertical
         * writing: the pen (0, y) is the glyph's vertical origin and its
         * horizontal origin is translated by the negative position vector -v,
         * that is (-vx, -vy) em/1000 from the pen. v and w1y come from
         * /W2 and /DW2 (defaults vx = w0/2, vy = 880, w1y = -1000). */
        double width = -1, w1y = -1000;
        bp_mat pen_m;
        if (!vertical) {
            width = f->widths ? bp_widths_get(f->widths, cid) : -1;
            pen_m = (bp_mat){1, 0, 0, 1, x, 0};
        } else {
            double vx = 0, vy = 880;
            bp_widths_vertical(f->widths, cid, &w1y, &vx, &vy);
            pen_m = (bp_mat){1, 0, 0, 1, x - vx * size / 1000.0,
                                         y - vy * size / 1000.0};
        }
        bp_mat origin = bp_mat_mul(pen_m, p->matrix);
        /* Glyph selection. gid < 0 hands a simple-font code to the embedded
         * face, which owns the Unicode / raw-code / symbolic mapping.
         * CIDFontType0 passes the CID itself: its CFF program maps CIDs.
         * CIDFontType2 uses CIDToGIDMap when present, Identity (gid = CID)
         * otherwise. */
        int gid;
        if (!f->cid) {
            gid = -1;
            /* Prefer the glyph the PDF names for this code (/Differences or the
             * embedded built-in encoding): subset fonts such as MBKDJC+InterleafMathBT
             * and ECBIHM+InterleafSymbols name glyphs (C0043, C0071) that neither
             * Unicode nor a raw code reaches.  gid < 0 keeps the embedded Unicode /
             * raw / symbolic lookup for every unnamed code. */
            if (f->face && code < 256 && f->glyph_names[code]) {
                int named = bp_embedded_named_gid(f->face, f->glyph_names[code]);
                if (named > 0) gid = named;
            } else if (t1_std && code < 256 && !f->encoding[code]) {
                /* Unencoded code in a StandardEncoding Type1 font maps to .notdef (gid 0),
                 * never to a coincidental Latin-1 entry in the face's Unicode cmap. */
                gid = 0;
            }
        } else if (f->is_sysfont) {
            gid = -1;
        } else if (f->gids) {
            size_t at = (size_t)cid * 2;
            gid = at + 1 < f->gids_len ? (int)(((unsigned)f->gids[at] << 8) | f->gids[at + 1]) : 0;
        } else if (f->cid_type0) gid = cid <= 0x7fffffffu ? (int)cid : 0x7fffffff;
        else gid = cid <= 0x7fffffffu ? (int)cid : 0x7fffffff;

        bool drawn = false;
        double fallback = 0;
        if (outline_mode) {
            /* Outline collection (stroke / clip text rendering modes): glyph
             * em coordinates go to user space through font size, the pen and
             * the text matrix with Th and rise, without the CTM. The same
             * matrix with the CTM only selects the flattening tolerance. */
            if (!f->face) { outline_ok = false; break; }
            bp_mat origin_user = bp_mat_mul(pen_m, p->text_to_user);
            bp_mat glyph_em_user = bp_mat_mul((bp_mat){size, 0, 0, size, 0, 0}, origin_user);
            bp_mat em_to_dev = bp_mat_mul(glyph_em_user, p->ctm);
            const bp_path *ol = NULL;
            double upem = 1000.0;
            int r = bp_embedded_outline(f->face, gid, cp, code, em_to_dev, &ol, &upem);
            if (r < 0 || (r > 0 && (!ol || upem <= 0.0))) { outline_ok = false; break; }
            if (r > 0 && ol->sub_len > 0) {
                bp_mat m = bp_mat_mul((bp_mat){1.0 / upem, 0, 0, 1.0 / upem, 0, 0}, glyph_em_user);
                font_path_append(p->outline, ol, m);
            }
        } else {
            drawn = f->face && (p->alpha <= 0 ||
                bp_embedded_draw(f->face, gid, cp, code,
                    bp_mat_mul((bp_mat){size, 0, 0, size, 0, 0}, origin), rgb[0], rgb[1], rgb[2],
                    p->alpha, p->blend, p->clip, p->surface));
            if (!drawn) {
                /* UTF-8 is only encoded when the collection font is needed. */
                uint8_t buf[4];
                size_t n = utf8(cp, buf);
                bp_rast_draw_text(p->cache, p->base, buf, n, origin, size, rgb[0], rgb[1], rgb[2],
                                  p->alpha, p->blend, p->clip, p->surface, &fallback, !f->face);
            }
        }
        double spacing = tc + (step == 1 && code == 32 ? tw : 0);
        if (!vertical) {
            double eff_w = width;
            if (eff_w < 0.0 && f->face) {
                double fadv = 0.0;
                if (bp_embedded_advance(f->face, gid, cp, code, &fadv)) eff_w = fadv;
            }
            double dx = eff_w < 0 ? size * 0.5 : eff_w * size / 1000.0;
            if (!drawn && eff_w < 0 && fallback > 0) dx = fallback;
            x += dx + spacing;
        } else {
            y += w1y * size / 1000.0 + spacing;
        }
    }
    if (outline_mode) p->outline_ok = outline_ok;
    /* Displacement along the writing direction: x horizontally, y vertically
     * (negative when the text advances downward, as w1y defaults to -1000). */
    *advance = vertical ? y : x;
}

/* Extraction path: no painting, no embedded face, no UTF-8 for drawn glyphs.
 * Every Unicode scalar of the code's ToUnicode destination is emitted, so a
 * ligature mapping such as <00660069> extracts as "fi", not just "f". Once
 * the output buffer cannot hold another scalar, writing stops (the returned
 * count stays a prefix of the text) while advances are still accumulated. */
static size_t font_extract_run(bp_pdf_font *f, const uint8_t *bytes, size_t len,
                               double size, double tc, double tw, char *text, size_t capacity,
                               double *advance, bool *text_truncated) {
    const bool simple = !f->cid, custom = f->cidmap != NULL;
    const bool vertical = bp_font_vertical(f);
    if (simple && !f->ext_cache) {
        f->ext_cache = (bp_font_ext_slot *)calloc(BP_FONT_EXT_CACHE, sizeof(*f->ext_cache));
    }
    const bool use_cache = simple && f->ext_cache != NULL;
    double advance_y = 0;
    size_t used = 0, i = 0;
    bool full = text == NULL;
    bool cut = false;
    while (i < len) {
        uint32_t code, cid;
        size_t step;
        if (simple) {
            code = bytes[i];
            cid = code;
            step = 1;
        } else if (!custom) {
            if (i + 2 > len) break;
            code = ((uint32_t)bytes[i] << 8) | bytes[i + 1];
            cid = code;
            step = 2;
        } else {
            unsigned id = 0;
            int n = bp_cidmap_next(f->cidmap, bytes + i, len - i, &code, &id);
            if (n <= 0) { i++; continue; }
            cid = id;
            step = (size_t)n;
        }
        i += step;

        /* A ToUnicode destination may be a whole sequence (up to
         * BP_CMAP_MAX_SCALARS scalars), so the buffer covers the maximum. */
        uint32_t cps[BP_CMAP_MAX_SCALARS];
        const uint32_t *seq = cps;
        size_t ncp = 0;
        if (use_cache) {
            /* Simple fonts are one byte per code and never vertical, so the
             * ToUnicode/fallback text and /Widths value depend on the byte
             * alone. Real pages repeat a few dozen codes thousands of times. */
            bp_font_ext_slot *sl = &f->ext_cache[code];
            if (!sl->valid) {
                size_t tn = font_unicode_seq(f, code, 1, cps, BP_CMAP_MAX_SCALARS);
                if (!tn) tn = font_fallback_seq(f, code, cid, cps);
                ncp = tn;
                double width = f->widths ? bp_widths_get(f->widths, cid) : -1;
                sl->width = width;
                if (tn <= 4) {
                    memcpy(sl->cps, cps, tn * sizeof(uint32_t));
                    sl->ncp = (uint8_t)tn;
                    sl->valid = 1;
                }
            } else {
                seq = sl->cps;
                ncp = sl->ncp;
            }
            advance_y += font_step(f, cid, size, tc, tw, code == 32, vertical);
        } else {
            ncp = font_unicode_seq(f, code, step, cps, BP_CMAP_MAX_SCALARS);
            if (!ncp) ncp = font_cid_unicode_seq(f, cid, cps, BP_CMAP_MAX_SCALARS);
            if (!ncp) ncp = font_fallback_seq(f, code, cid, cps);
            advance_y += font_step(f, cid, size, tc, tw, step == 1 && code == 32, vertical);
        }
        if (!full) {
            for (size_t k = 0; k < ncp; k++) {
                uint8_t buf[4];
                size_t n = utf8(font_text_scalar(seq[k]), buf);
                if (n > capacity - used) { full = true; cut = true; break; }
                memcpy(text + used, buf, n);
                used += n;
            }
        }
    }
    *advance = advance_y;
    if (text_truncated) *text_truncated = cut;
    return used;
}

size_t bp_font_run_text(bp_pdf_font *f, const uint8_t *bytes, size_t len,
                        double size, double tc, double tw, char *text, size_t capacity,
                        double *advance, bool *text_truncated) {
    double local_advance = 0;
    if (!advance) advance = &local_advance;
    if (text_truncated) *text_truncated = false;
    if (!f || !bytes || len == 0) { *advance = 0; return 0; }
    return font_extract_run(f, bytes, len, size, tc, tw, text, capacity, advance,
                            text_truncated);
}

size_t bp_font_run(bp_pdf_font *f, const uint8_t *bytes, size_t len,
                   double size, double tc, double tw, bp_font_paint *p,
                   char *text, size_t capacity, double *advance) {
    double local_advance = 0;
    if (!advance) advance = &local_advance;
    if (!f || !bytes || len == 0) { *advance = 0; return 0; }
    if (p) {
        font_paint_run(f, bytes, len, size, tc, tw, p, advance);
        return 0;
    }
    return bp_font_run_text(f, bytes, len, size, tc, tw, text, capacity, advance, NULL);
}

/* Per-code decoding for the glyph walk. A code is read exactly as the
 * painting and extraction paths read it; `consumed` counts bytes stepped
 * over, including 1 skipped resync byte for an invalid custom-CMap code or
 * trailing identity byte (valid == false, no glyph). */
static size_t font_next_code(const bp_pdf_font *f, const uint8_t *bytes, size_t len,
                             size_t at, uint32_t *code, uint32_t *cid, bool *valid) {
    const bool simple = !f->cid, custom = f->cidmap != NULL;
    *valid = false;
    if (at >= len) return 0;
    if (simple) {
        *code = bytes[at];
        *cid = *code;
        *valid = true;
        return 1;
    }
    if (!custom) {
        if (at + 2 > len) return 0; /* trailing odd byte of a 2-byte code */
        *code = ((uint32_t)bytes[at] << 8) | bytes[at + 1];
        *cid = *code;
        *valid = true;
        return 2;
    }
    unsigned id = 0;
    int n = bp_cidmap_next(f->cidmap, bytes + at, len - at, code, &id);
    if (n <= 0) return 1; /* byte not in any codespace: resync by one byte */
    *cid = id;
    *valid = true;
    return (size_t)n;
}

bool bp_font_walk_glyphs(const bp_pdf_font *f, const uint8_t *bytes, size_t len,
                         double size, double tc, double tw,
                         bp_font_glyph_fn emit, void *ctx, double *advance_out) {
    if (advance_out) *advance_out = 0;
    if (!f || !bytes || len == 0 || !emit) return true;
    const bool vertical = bp_font_vertical(f);
    double total = 0;
    size_t i = 0;
    while (i < len) {
        uint32_t code = 0, cid = 0;
        bool valid = false;
        size_t step = font_next_code(f, bytes, len, i, &code, &cid, &valid);
        i += step;
        if (!valid) {
            if (step == 0) break;
            continue;
        }
        /* A ToUnicode destination may expand one code to a whole sequence
         * (ligature, compatibility decomposition); emit all of it as one
         * cluster. The buffer holds the maximum, four UTF-8 bytes each. */
        uint32_t cps[BP_CMAP_MAX_SCALARS];
        size_t ncp = font_unicode_seq(f, code, step, cps, BP_CMAP_MAX_SCALARS);
        if (!ncp) ncp = font_cid_unicode_seq(f, cid, cps, BP_CMAP_MAX_SCALARS);
        if (!ncp) ncp = font_fallback_seq(f, code, cid, cps);
        uint8_t cluster[BP_CMAP_MAX_SCALARS * 4u];
        size_t clen = 0;
        for (size_t k = 0; k < ncp; k++) {
            uint8_t buf[4];
            size_t n = utf8(font_text_scalar(cps[k]), buf);
            memcpy(cluster + clen, buf, n);
            clen += n;
        }
        double adv = font_step(f, cid, size, tc, tw, step == 1 && code == 32, vertical);
        if (!emit(ctx, (const char *)cluster, clen, (uint32_t)ncp, code, adv)) {
            if (advance_out) *advance_out = total;
            return false;
        }
        total += adv;
    }
    if (advance_out) *advance_out = total;
    return true;
}
