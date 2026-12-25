/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
/* Tests for src/bp_cidmap.c: custom CMap streams (codespaces, cidchar,
 * cidrange, notdefchar/range, WMode, /UseCMap and usecmap), built-in and
 * system predefined CMaps, and invalid/truncated/oversized inputs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/bp_cidmap.h"

#define CHECK(cond)                                                                              \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
            exit(1);                                                                             \
        }                                                                                        \
    } while (0)

static void doc_set(bp_doc *doc, const void *data, size_t len) {
    memset(doc, 0, sizeof(*doc));
    doc->data = (const uint8_t *)data;
    doc->data_len = len;
    doc->fd = -1;
}

static bp_val make_name_val(const char *s) {
    bp_val v;
    memset(&v, 0, sizeof(v));
    v.type = BP_VAL_NAME;
    v.u.str.s = s;
    v.u.str.len = strlen(s);
    return v;
}

static bp_val make_stream_val(const uint8_t *data, size_t len, bp_val *dict) {
    bp_val v;
    memset(&v, 0, sizeof(v));
    v.type = BP_VAL_STREAM;
    v.u.stream.dict = dict;
    v.u.stream.data_off = 0;
    v.u.stream.data_len = len;
    (void)data;
    return v;
}

static bp_val make_dict_val(bp_dict_kv *kvs, int len) {
    bp_val v;
    memset(&v, 0, sizeof(v));
    v.type = BP_VAL_DICT;
    v.u.dict.kvs = kvs;
    v.u.dict.len = len;
    v.u.dict.cap = len;
    return v;
}

static bp_cidmap *make_name_map(const char *name) {
    bp_val v = make_name_val(name);
    return bp_cidmap_create(NULL, NULL, &v);
}

/* Build a custom CMap stream whose text is also the backing document bytes. */
static bp_cidmap *make_stream_map(bp_doc *doc, bp_arena *arena, const char *text, bp_val *dict) {
    size_t len = strlen(text);
    doc_set(doc, text, len);
    bp_val stm = make_stream_val((const uint8_t *)text, len, dict);
    return bp_cidmap_create(doc, arena, &stm);
}

static void expect_char(const bp_cidmap *m, const uint8_t *bytes, size_t len, int want_consumed,
                        uint32_t want_code, unsigned want_cid) {
    uint32_t code = 0xDEADBEEFu;
    unsigned cid = 0xDEADBEEFu;
    int n = bp_cidmap_next(m, bytes, len, &code, &cid);
    if (n != want_consumed) {
        fprintf(stderr, "FAIL decode: consumed %d, want %d\n", n, want_consumed);
        exit(1);
    }
    if (n == 0) {
        if (code != 0 || cid != 0) {
            fprintf(stderr, "FAIL decode: outputs not cleared on failure (code=0x%X cid=%u)\n",
                    code, cid);
            exit(1);
        }
    } else if (code != want_code || cid != want_cid) {
        fprintf(stderr, "FAIL decode: got code=0x%X cid=%u, want code=0x%X cid=%u\n", code, cid,
                want_code, want_cid);
        exit(1);
    }
}

static void expect1(const bp_cidmap *m, uint8_t b0, int want_consumed, uint32_t want_code,
                    unsigned want_cid) {
    uint8_t b[1] = {b0};
    expect_char(m, b, 1, want_consumed, want_code, want_cid);
}

static void expect2(const bp_cidmap *m, uint8_t b0, uint8_t b1, int want_consumed,
                    uint32_t want_code, unsigned want_cid) {
    uint8_t b[2] = {b0, b1};
    expect_char(m, b, 2, want_consumed, want_code, want_cid);
}

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

/* --------------------------------------------------------------- API edges */

static void test_api_edges(void) {
    bp_doc doc;
    bp_arena arena;
    bp_arena_init(&arena, 0);

    CHECK(bp_cidmap_create(NULL, NULL, NULL) == NULL);
    CHECK(!bp_cidmap_vertical(NULL));
    bp_cidmap_free(NULL);

    uint8_t b[2] = {0x00, 0x41};
    uint32_t code = 1;
    unsigned cid = 1;
    CHECK(bp_cidmap_next(NULL, b, sizeof(b), &code, &cid) == 0);
    CHECK(code == 0 && cid == 0);
    CHECK(bp_cidmap_next(NULL, NULL, 0, NULL, NULL) == 0);

    bp_val v = make_name_val("Identity-H");
    bp_cidmap *sanity = bp_cidmap_create(NULL, NULL, &v);
    CHECK(sanity != NULL); /* sanity: name form is accepted */
    bp_cidmap_free(sanity);
    v.type = BP_VAL_INT;
    v.u.i = 7;
    CHECK(bp_cidmap_create(NULL, NULL, &v) == NULL);
    v.type = BP_VAL_ARRAY;
    v.u.arr.items = NULL;
    v.u.arr.len = v.u.arr.cap = 0;
    CHECK(bp_cidmap_create(NULL, NULL, &v) == NULL);

    /* A stream needs a document to decode; missing doc/arena is refused. */
    static const char text[] = "1 begincidchar <0041> 1 endcidchar";
    bp_val stm = make_stream_val((const uint8_t *)text, sizeof(text) - 1, NULL);
    CHECK(bp_cidmap_create(NULL, NULL, &stm) == NULL);
    doc_set(&doc, text, sizeof(text) - 1);
    CHECK(bp_cidmap_create(&doc, NULL, &stm) == NULL);

    /* Indirect encoding without a document cannot be resolved. */
    bp_val ref;
    memset(&ref, 0, sizeof(ref));
    ref.type = BP_VAL_REF;
    ref.u.ref.num = 1;
    CHECK(bp_cidmap_create(NULL, NULL, &ref) == NULL);

    /* Path-like, empty, oversized and unknown predefined names are refused. */
    CHECK(make_name_map("../etc/passwd") == NULL);
    CHECK(make_name_map("/etc/passwd") == NULL);
    CHECK(make_name_map("..") == NULL);
    CHECK(make_name_map(".") == NULL);
    CHECK(make_name_map("") == NULL);
    CHECK(make_name_map("NoSuchCMap-XYZ-123") == NULL);
    char longname[200];
    memset(longname, 'A', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    CHECK(make_name_map(longname) == NULL);
    char quoted[160];
    quoted[0] = '"';
    memset(quoted + 1, 'B', 150);
    quoted[151] = '"';
    quoted[152] = '\0';
    CHECK(make_name_map(quoted) == NULL);

    /* Empty custom CMap stream has neither codespaces nor mappings. */
    doc_set(&doc, "", 0);
    bp_val empty = make_stream_val((const uint8_t *)"", 0, NULL);
    CHECK(bp_cidmap_create(&doc, &arena, &empty) == NULL);

    bp_arena_free(&arena);
}

/* ---------------------------------------------------------- Identity-H/V */

static void test_identity(void) {
    bp_cidmap *m = make_name_map("Identity-H");
    CHECK(m != NULL);
    CHECK(!bp_cidmap_vertical(m));
    uint8_t s[] = {0x00, 0x41, 0xFF, 0xFF, 0x12};
    expect_char(m, s, sizeof(s), 2, 0x0041, 0x41);
    expect_char(m, s + 2, 3, 2, 0xFFFF, 0xFFFF);
    expect_char(m, s + 4, 1, 0, 0, 0); /* one byte left: incomplete 2-byte code */
    expect_char(m, s, 1, 0, 0, 0);
    expect_char(m, s, 0, 0, 0, 0);
    expect_char(m, s + 2, 0, 0, 0, 0);
    expect2(m, 0x00, 0x00, 2, 0x0000, 0);
    expect2(m, 0x81, 0x40, 2, 0x8140, 0x8140);

    uint8_t one[2] = {0x12, 0x34};
    CHECK(bp_cidmap_next(m, one, 2, NULL, NULL) == 2);
    CHECK(bp_cidmap_next(m, NULL, 2, NULL, NULL) == 0);
    expect_char(m, one, 2, 2, 0x1234, 0x1234);

    bp_cidmap *v = make_name_map("Identity-V");
    CHECK(v != NULL);
    CHECK(bp_cidmap_vertical(v));
    expect_char(v, one, 2, 2, 0x1234, 0x1234);
    expect_char(v, one, 1, 0, 0, 0);
    bp_cidmap_free(v);

    /* The H map is still intact after the V lookups. */
    expect_char(m, one, 2, 2, 0x1234, 0x1234);
    bp_cidmap_free(m);
}

/* ----------------------------------------------------------- custom CMaps */

static const char CUSTOM_BASIC[] =
    "% fake begincidchar <41> 123 endcidchar inside a comment\n"
    "begincmap\n"
    "12 dict begin\n"
    "/CMapName /Custom-Basic def\n"
    "/WMode 0 def\n"
    "2 begincodespacerange\n"
    "<00> <7F>\n"
    "<8140> <9FFC>\n"
    "endcodespacerange\n"
    "1 beginnotdefrange\n"
    "<00> <1F> 99\n"
    "endnotdefrange\n"
    "3 begincidchar\n"
    "<41> 10\n"
    "<8140> 500\n"
    "<9FFC> 501\n"
    "endcidchar\n"
    "4 begincidrange\n"
    "<20> <22> 100\n"
    "<8150> <8152> 600\n"
    "<40> <42> 700\n"
    "<41> <41> 799\n"
    "endcidrange\n"
    "1 begincidchar\n"
    "<42> 777\n"
    "endcidchar\n"
    "endcmap\n"
    "CMapName currentdict /CMap defineresource pop\n"
    "end\n"
    "end\n";

static void test_custom_basic(void) {
    bp_doc doc;
    bp_arena arena;
    bp_arena_init(&arena, 0);
    bp_cidmap *m = make_stream_map(&doc, &arena, CUSTOM_BASIC, NULL);
    CHECK(m != NULL);
    CHECK(!bp_cidmap_vertical(m));

    /* cidchar, overridden by a later cidrange, then overriding by cidchar. */
    expect1(m, 0x41, 1, 0x41, 799);
    expect1(m, 0x40, 1, 0x40, 700);
    expect1(m, 0x42, 1, 0x42, 777);
    expect1(m, 0x20, 1, 0x20, 100);
    expect1(m, 0x22, 1, 0x22, 102);

    /* notdefrange fallback (sequential CIDs from its start), and an
     * unmapped code inside a codespace -> CID 0. */
    expect1(m, 0x00, 1, 0x00, 99);
    expect1(m, 0x05, 1, 0x05, 104);
    expect1(m, 0x1F, 1, 0x1F, 130);
    expect1(m, 0x7F, 1, 0x7F, 0);

    /* Two-byte codes, cidrange vs cidchar. */
    expect2(m, 0x81, 0x40, 2, 0x8140, 500);
    expect2(m, 0x81, 0x50, 2, 0x8150, 600);
    expect2(m, 0x81, 0x52, 2, 0x8152, 602);
    expect2(m, 0x81, 0x53, 2, 0x8153, 0);
    expect2(m, 0x9F, 0xFC, 2, 0x9FFC, 501);
    expect2(m, 0x9F, 0xFB, 2, 0x9FFB, 0);

    /* Invalid leading bytes and truncated multi-byte codes. */
    expect1(m, 0x80, 0, 0, 0);
    expect1(m, 0x81, 0, 0, 0); /* incomplete: 0x81 only starts a 2-byte code */
    expect2(m, 0x81, 0x3F, 0, 0, 0);
    expect2(m, 0x9F, 0xFD, 0, 0, 0);

    /* A short code followed by more bytes consumes only its own length. */
    uint8_t mixed[] = {0x41, 0x00, 0x81, 0x40, 0x9F, 0xFC, 0x20};
    static const uint32_t want_codes[] = {0x41, 0x00, 0x8140, 0x9FFC, 0x20};
    static const unsigned want_cids[] = {799, 99, 500, 501, 100};
    size_t off = 0;
    int count = 0;
    while (off < sizeof(mixed)) {
        uint32_t code = 0;
        unsigned cid = 0;
        int n = bp_cidmap_next(m, mixed + off, sizeof(mixed) - off, &code, &cid);
        CHECK(n > 0);
        CHECK(count < 5);
        CHECK(code == want_codes[count] && cid == want_cids[count]);
        off += (size_t)n;
        count++;
    }
    CHECK(off == sizeof(mixed) && count == 5);

    bp_cidmap_free(m);
    bp_arena_free(&arena);
}

static void test_vertical_flag(void) {
    bp_doc doc;
    bp_arena arena;
    bp_arena_init(&arena, 0);
    static const char vtext[] =
        "/WMode 1 def\n"
        "1 begincodespacerange <00> <FF> endcodespacerange\n"
        "1 begincidchar <41> 7 endcidchar\n";
    bp_cidmap *m = make_stream_map(&doc, &arena, vtext, NULL);
    CHECK(m != NULL);
    CHECK(bp_cidmap_vertical(m));
    expect1(m, 0x41, 1, 0x41, 7);
    bp_cidmap_free(m);

    static const char htext[] =
        "/WMode 0 def\n"
        "1 begincodespacerange <00> <FF> endcodespacerange\n"
        "1 begincidchar <41> 7 endcidchar\n";
    m = make_stream_map(&doc, &arena, htext, NULL);
    CHECK(m != NULL);
    CHECK(!bp_cidmap_vertical(m));
    bp_cidmap_free(m);

    /* No WMode at all defaults to horizontal. */
    static const char plain[] =
        "1 begincodespacerange <00> <FF> endcodespacerange\n"
        "1 begincidchar <41> 7 endcidchar\n";
    m = make_stream_map(&doc, &arena, plain, NULL);
    CHECK(m != NULL);
    CHECK(!bp_cidmap_vertical(m));
    bp_cidmap_free(m);

    bp_arena_free(&arena);
}

/* Codespace derivation when the custom CMap omits begincodespacerange. */
static void test_derived_codespace(void) {
    bp_doc doc;
    bp_arena arena;
    bp_arena_init(&arena, 0);
    static const char text[] = "1 begincidchar <0041> 7 endcidchar\n";
    bp_cidmap *m = make_stream_map(&doc, &arena, text, NULL);
    CHECK(m != NULL);
    CHECK(!bp_cidmap_vertical(m));
    expect2(m, 0x00, 0x41, 2, 0x0041, 7);
    expect1(m, 0x41, 0, 0, 0); /* only a 2-byte codespace was derived */
    expect2(m, 0x00, 0x42, 2, 0x0042, 0);
    bp_cidmap_free(m);
    bp_arena_free(&arena);
}

/* Garbage, wrong types, huge counts, malformed hex, unterminated blocks. */
static void test_parsing_tolerance(void) {
    bp_doc doc;
    bp_arena arena;
    bp_arena_init(&arena, 0);

    static const char junk[] =
        "% comment with begincidchar <41> 1 endcidchar\n"
        "junk << >> [ ] { } (nested (string) \\))\n"
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\n"
        "begincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (Test) /Supplement 0 >> def\n"
        "/CMapName /Test-Custom def\n"
        "/WMode 0 def\n"
        "1 begincodespacerange\n"
        "<0000> <FFFF>\n"
        "endcodespacerange\n"
        "100000000 begincidchar\n"
        "<0041> 66\n"
        "<4142> 77\n"
        "<0043> 999999999999999999999999999999999\n"
        "<0044> -1\n"
        "<0045> 0\n"
        "endcidchar\n"
        "2 begincidrange\n"
        "<0050> <0040> 5\n"
        "<0060> <0062> 50\n"
        "<0061> <0063> 6\n"
        "endcidrange\n"
        "1 beginbfrange\n"
        "<0041> <0042> [<0043> <0044>]\n"
        "endbfrange\n"
        "1 beginbfchar\n"
        "<0041> <0042>\n"
        "endbfchar\n"
        "endcmap\n"
        "CMapName currentdict /CMap defineresource pop\n"
        "end\n"
        "end\n";
    bp_cidmap *m = make_stream_map(&doc, &arena, junk, NULL);
    CHECK(m != NULL);
    CHECK(!bp_cidmap_vertical(m));
    expect2(m, 0x00, 0x41, 2, 0x0041, 66);
    expect2(m, 0x41, 0x42, 2, 0x4142, 77);
    expect2(m, 0x00, 0x43, 2, 0x0043, 0); /* bad CID ignored, code stays valid */
    expect2(m, 0x00, 0x44, 2, 0x0044, 0); /* negative CID ignored */
    expect2(m, 0x00, 0x45, 2, 0x0045, 0); /* explicit mapping to CID 0 */
    expect2(m, 0x00, 0x60, 2, 0x0060, 50);
    expect2(m, 0x00, 0x61, 2, 0x0061, 6);
    expect2(m, 0x00, 0x62, 2, 0x0062, 7);
    expect2(m, 0x00, 0x63, 2, 0x0063, 8);
    bp_cidmap_free(m);

    /* Unterminated cidchar block at EOF: parsed mappings survive, no hang. */
    static const char cut[] =
        "begincodespacerange <0000> <FFFF> endcodespacerange\n"
        "5 begincidchar <0041> 88 <0042>";
    m = make_stream_map(&doc, &arena, cut, NULL);
    CHECK(m != NULL);
    expect2(m, 0x00, 0x41, 2, 0x0041, 88);
    expect2(m, 0x00, 0x42, 2, 0x0042, 0);
    bp_cidmap_free(m);

    /* Oversized hex code, then an unterminated hex string swallowing EOF. */
    static const char badhex[] =
        "1 begincodespacerange <00> <FF> endcodespacerange\n"
        "2 begincidchar <41> 5 <1234567890> 9 <0042";
    m = make_stream_map(&doc, &arena, badhex, NULL);
    CHECK(m != NULL);
    expect1(m, 0x41, 1, 0x41, 5);
    bp_cidmap_free(m);

    /* Mismatched cidrange endpoint lengths are rejected as a whole. */
    static const char badrange[] =
        "1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
        "1 begincidrange <0000> <FFFFFFFF> 3 endcidrange\n";
    m = make_stream_map(&doc, &arena, badrange, NULL);
    CHECK(m != NULL);
    expect2(m, 0x00, 0x00, 2, 0x0000, 0);
    expect2(m, 0x7F, 0xFF, 2, 0x7FFF, 0);
    bp_cidmap_free(m);

    bp_arena_free(&arena);
}

/* -------------------------------------------------------------- UseCMap */

static void test_usecmap_dict(void) {
    bp_doc doc;
    bp_arena arena;
    bp_arena_init(&arena, 0);

    /* Stream dictionary /UseCMap as a predefined name; child overrides two
     * codes and its WMode 1 overrides the base's WMode 0. */
    static const char text[] =
        "/WMode 1 def\n"
        "2 begincidchar\n"
        "<0041> 1234\n"
        "<0042> 1235\n"
        "endcidchar\n";
    bp_val um = make_name_val("Identity-H");
    bp_dict_kv kv = {"UseCMap", &um};
    bp_val dict = make_dict_val(&kv, 1);
    bp_cidmap *m = make_stream_map(&doc, &arena, text, &dict);
    CHECK(m != NULL);
    CHECK(bp_cidmap_vertical(m));
    expect2(m, 0x00, 0x41, 2, 0x0041, 1234);
    expect2(m, 0x00, 0x42, 2, 0x0042, 1235);
    expect2(m, 0x00, 0x40, 2, 0x0040, 0x40); /* inherited identity mapping */
    expect2(m, 0xFF, 0xFF, 2, 0xFFFF, 0xFFFF);
    expect1(m, 0x00, 0, 0, 0); /* inherited 2-byte codespace: incomplete */
    bp_cidmap_free(m);

    /* /UseCMap Identity-V without WMode in the child stays vertical. */
    static const char text2[] = "1 begincidchar <0041> 9 endcidchar\n";
    um = make_name_val("Identity-V");
    kv.val = &um;
    dict = make_dict_val(&kv, 1);
    m = make_stream_map(&doc, &arena, text2, &dict);
    CHECK(m != NULL);
    CHECK(bp_cidmap_vertical(m));
    expect2(m, 0x00, 0x41, 2, 0x0041, 9);
    expect2(m, 0x00, 0x42, 2, 0x0042, 66);
    bp_cidmap_free(m);

    /* Unknown or path-like /UseCMap names fail creation. */
    static const char oktext[] = "1 begincidchar <0041> 1 endcidchar\n";
    const char *badnames[] = {"NoSuchCMap-XYZ", "../etc/passwd", "/etc/passwd", "..", ""};
    for (size_t i = 0; i < sizeof(badnames) / sizeof(badnames[0]); i++) {
        um = make_name_val(badnames[i]);
        kv.val = &um;
        dict = make_dict_val(&kv, 1);
        m = make_stream_map(&doc, &arena, oktext, &dict);
        CHECK(m == NULL);
    }

    /* Non-name/non-stream /UseCMap entry is ignored: own content still parses. */
    static const char own[] =
        "1 begincodespacerange <00> <FF> endcodespacerange\n"
        "1 begincidchar <41> 4 endcidchar\n";
    bp_val nullv;
    memset(&nullv, 0, sizeof(nullv));
    nullv.type = BP_VAL_NULL;
    kv.val = &nullv;
    dict = make_dict_val(&kv, 1);
    m = make_stream_map(&doc, &arena, own, &dict);
    CHECK(m != NULL);
    expect1(m, 0x41, 1, 0x41, 4);
    bp_cidmap_free(m);

    bp_arena_free(&arena);
}

static void test_usecmap_program(void) {
    bp_doc doc;
    bp_arena arena;
    bp_arena_init(&arena, 0);

    /* In-program /Name usecmap (with a comment between name and operator). */
    static const char text[] =
        "% inherit Identity-H\n"
        "/Identity-H % base\n"
        "usecmap\n"
        "/WMode 1 def\n"
        "1 begincidchar\n"
        "<0041> 55\n"
        "endcidchar\n";
    bp_cidmap *m = make_stream_map(&doc, &arena, text, NULL);
    CHECK(m != NULL);
    CHECK(bp_cidmap_vertical(m));
    expect2(m, 0x00, 0x41, 2, 0x0041, 55);
    expect2(m, 0x00, 0x42, 2, 0x0042, 66);
    expect2(m, 0x12, 0x34, 2, 0x1234, 0x1234);
    bp_cidmap_free(m);

    /* Base vertical, child sets WMode 0 afterwards. */
    static const char text2[] =
        "/Identity-V usecmap\n"
        "/WMode 0 def\n"
        "1 begincidchar <0041> 88 endcidchar\n";
    m = make_stream_map(&doc, &arena, text2, NULL);
    CHECK(m != NULL);
    CHECK(!bp_cidmap_vertical(m));
    expect2(m, 0x00, 0x41, 2, 0x0041, 88);
    expect2(m, 0x00, 0x42, 2, 0x0042, 66);
    bp_cidmap_free(m);

    /* Child WMode applies after the base when it comes later. */
    static const char text3[] =
        "/WMode 0 def\n"
        "/Identity-V usecmap\n"
        "/WMode 1 def\n"
        "1 begincidchar <0041> 89 endcidchar\n";
    m = make_stream_map(&doc, &arena, text3, NULL);
    CHECK(m != NULL);
    CHECK(bp_cidmap_vertical(m));
    expect2(m, 0x00, 0x41, 2, 0x0041, 89);
    bp_cidmap_free(m);

    /* Unknown base named by /Name usecmap fails creation. */
    static const char bad[] =
        "/NoSuchCMap-XYZ usecmap\n"
        "1 begincidchar <0041> 1 endcidchar\n";
    m = make_stream_map(&doc, &arena, bad, NULL);
    CHECK(m == NULL);

    bp_arena_free(&arena);
}

static void test_usecmap_stream(void) {
    bp_doc doc;
    bp_arena arena;
    bp_arena_init(&arena, 0);

    /* outer stream --/UseCMap--> inner stream; inner itself inherits Identity-H. */
    static const char outer[] =
        "/WMode 0 def\n"
        "1 begincidchar <0042> 200 endcidchar\n";
    static const char inner[] =
        "/Identity-H usecmap\n"
        "/WMode 1 def\n"
        "2 begincidchar <0041> 100 <0043> 103 endcidchar\n";
    size_t olen = strlen(outer), ilen = strlen(inner);
    char combined[512];
    CHECK(olen + ilen <= sizeof(combined));
    memcpy(combined, outer, olen);
    memcpy(combined + olen, inner, ilen);
    doc_set(&doc, combined, olen + ilen);

    bp_val inner_stm = make_stream_val(NULL, 0, NULL);
    inner_stm.u.stream.data_off = olen;
    inner_stm.u.stream.data_len = ilen;
    bp_dict_kv kv = {"UseCMap", &inner_stm};
    bp_val dict = make_dict_val(&kv, 1);
    bp_val outer_stm = make_stream_val(NULL, 0, &dict);
    outer_stm.u.stream.data_off = 0;
    outer_stm.u.stream.data_len = olen;

    bp_cidmap *m = bp_cidmap_create(&doc, &arena, &outer_stm);
    CHECK(m != NULL);
    CHECK(!bp_cidmap_vertical(m)); /* outer WMode 0 overrides inner/base */
    expect2(m, 0x00, 0x41, 2, 0x0041, 100);
    expect2(m, 0x00, 0x42, 2, 0x0042, 200);
    expect2(m, 0x00, 0x43, 2, 0x0043, 103);
    expect2(m, 0x00, 0x44, 2, 0x0044, 68);
    bp_cidmap_free(m);

    /* A stream whose /UseCMap points at itself must fail, not recurse forever. */
    static const char cyclic[] = "1 begincidchar <0041> 5 endcidchar\n";
    doc_set(&doc, cyclic, sizeof(cyclic) - 1);
    bp_val cyc = make_stream_val((const uint8_t *)cyclic, sizeof(cyclic) - 1, NULL);
    bp_dict_kv ckv = {"UseCMap", &cyc};
    bp_val cdict = make_dict_val(&ckv, 1);
    cyc.u.stream.dict = &cdict;
    CHECK(bp_cidmap_create(&doc, &arena, &cyc) == NULL);

    bp_arena_free(&arena);
}

/* -------------------------------------------------------- size bounds */

static void test_size_bounds(void) {
    bp_doc doc;
    bp_arena arena;
    bp_arena_init(&arena, 0);

    /* One byte over the 8 MiB per-stream limit is refused. */
    size_t huge = 8u * 1024u * 1024u + 1u;
    uint8_t *buf = (uint8_t *)malloc(huge);
    CHECK(buf != NULL);
    memset(buf, ' ', huge);
    doc_set(&doc, buf, huge);
    bp_val stm = make_stream_val(buf, huge, NULL);
    CHECK(bp_cidmap_create(&doc, &arena, &stm) == NULL);
    free(buf);

    /* Truncated stream decoding: the raw stream length is past doc->data_len. */
    static const char small[] = "1 begincidchar <0041> 1 endcidchar\n";
    doc_set(&doc, small, sizeof(small) - 1);
    bp_val badstm = make_stream_val((const uint8_t *)small, sizeof(small) - 1, NULL);
    badstm.u.stream.data_off = 4;
    badstm.u.stream.data_len = sizeof(small) - 1;
    CHECK(bp_cidmap_create(&doc, &arena, &badstm) == NULL);

    bp_arena_free(&arena);
}

/* --------------------------------------------------- system predefined data */

static void test_predefined_system(void) {
    const char *jp1 = "/usr/share/poppler/cMap/Adobe-Japan1/";
    char path[256];
    snprintf(path, sizeof(path), "%s90ms-RKSJ-H", jp1);
    if (!file_exists(path)) {
        printf("  skip system predefined CMap tests (no poppler-data at %s)\n", jp1);
        return;
    }

    /* 90ms-RKSJ-H: mixed 1/2-byte codespaces, cidrange, notdefrange. */
    bp_cidmap *h = make_name_map("90ms-RKSJ-H");
    CHECK(h != NULL);
    CHECK(!bp_cidmap_vertical(h));
    expect1(h, 0x20, 1, 0x20, 231);
    expect2(h, 0x81, 0x41, 2, 0x8141, 634);
    expect2(h, 0x9F, 0xFC, 2, 0x9FFC, 5499);
    expect2(h, 0xE0, 0x40, 2, 0xE040, 5500);
    expect1(h, 0x05, 1, 0x05, 236); /* notdefrange <00><1F> 231: 231 + 5 */
    expect1(h, 0x80, 1, 0x80, 0);   /* top of <00><80>, unmapped */
    expect1(h, 0xA0, 1, 0xA0, 326); /* cidrange <A0><DF> 326 */
    expect1(h, 0x81, 0, 0, 0);      /* truncated 2-byte code */
    expect2(h, 0x81, 0x30, 0, 0, 0); /* byte 2 below <8140><9FFC> */
    expect2(h, 0x9F, 0xFD, 0, 0, 0); /* byte 2 above <8140><9FFC> */
    bp_cidmap_free(h);

    /* 90ms-RKSJ-V: inherits 90ms-RKSJ-H through "/90ms-RKSJ-H usecmap",
     * then overrides the vertical punctuation codes and WMode. */
    bp_cidmap *v = make_name_map("90ms-RKSJ-V");
    CHECK(v != NULL);
    CHECK(bp_cidmap_vertical(v));
    expect2(v, 0x81, 0x41, 2, 0x8141, 7887); /* V override */
    expect2(v, 0x81, 0x42, 2, 0x8142, 7888);
    expect2(v, 0xE0, 0x40, 2, 0xE040, 5500); /* inherited from H */
    expect1(v, 0x20, 1, 0x20, 231);           /* inherited from H */
    expect1(v, 0x05, 1, 0x05, 236);           /* inherited notdefrange */
    expect2(v, 0x81, 0x30, 0, 0, 0);          /* inherited codespace rejection */
    bp_cidmap_free(v);

    /* UniJIS-UTF8-H: 1 to 4-byte codespaces derived from UTF-8 byte ranges. */
    snprintf(path, sizeof(path), "%sUniJIS-UTF8-H", jp1);
    if (file_exists(path)) {
        bp_cidmap *u = make_name_map("UniJIS-UTF8-H");
        CHECK(u != NULL);
        CHECK(!bp_cidmap_vertical(u));
        expect1(u, 0x5C, 1, 0x5C, 97);
        expect2(u, 0xC2, 0xA0, 2, 0xC2A0, 1);
        uint8_t a = 'A';
        uint32_t code = 0;
        unsigned cid = 0;
        CHECK(bp_cidmap_next(u, &a, 1, &code, &cid) == 1);
        CHECK(code == 0x41);
        expect1(u, 0xC2, 0, 0, 0); /* incomplete 2-byte code */
        expect2(u, 0xC2, 0x20, 0, 0, 0); /* second byte outside <C080><DFBF> */
        bp_cidmap_free(u);
    }

    /* UniJIS-UCS2-H: plain 16-bit Unicode codespace with "." cidrange lookups. */
    snprintf(path, sizeof(path), "%sUniJIS-UCS2-H", jp1);
    if (file_exists(path)) {
        bp_cidmap *u = make_name_map("UniJIS-UCS2-H");
        CHECK(u != NULL);
        CHECK(!bp_cidmap_vertical(u));
        expect2(u, 0x00, 0x20, 2, 0x0020, 1);
        expect2(u, 0x30, 0x42, 2, 0x3042, 843); /* <3041><3093> 842 + 1 */
        bp_cidmap_free(u);
    }
}

/* Standard CID-collection Unicode maps, selected by /CIDSystemInfo, are an
 * independent mapping, not a table of hand-picked glyphs. Adobe-GB1 uses the
 * embedded Adobe-GB1-UCS2 resource (CMapVersion 9.000): these CIDs are read
 * straight from that standard CMap and cover its ASCII run, symbols, CJK
 * ideographs, supplementary scalars, variation sequences, the last CID and
 * the unknown CID just past it. No system CMap is involved: the GB1 test
 * passes with every system CMap directory hidden. Identity has no map, bad or
 * inexact names never match, the system loader refuses GB1 (so a system copy
 * cannot shadow the embedded resource), and an unknown collection returns
 * NULL so the caller emits U+FFFD. */
static void test_collection_unicode(void) {
    CHECK(bp_cidmap_is_gb1("Adobe", 5, "GB1", 3));
    CHECK(!bp_cidmap_is_gb1("Adobe", 5, "GB1x", 4));
    CHECK(!bp_cidmap_is_gb1("Adobe", 5, "gb1", 3));
    CHECK(!bp_cidmap_is_gb1("Adobe", 6, "GB1", 3));
    CHECK(!bp_cidmap_is_gb1("XAdobe", 6, "GB1", 3));
    CHECK(!bp_cidmap_is_gb1("Adobe", 5, "Identity", 8));
    CHECK(!bp_cidmap_is_gb1("", 0, "GB1", 3));
    CHECK(!bp_cidmap_is_gb1("Adobe", 5, "", 0));
    CHECK(!bp_cidmap_is_gb1("Adobe", 5, "GB1/../x", 8));
    CHECK(!bp_cidmap_is_gb1(NULL, 5, "GB1", 3));

    CHECK(bp_cidmap_collection_unicode("Adobe", 5, "Identity", 8) == NULL);
    CHECK(bp_cidmap_collection_unicode("", 0, "GB1", 3) == NULL);
    CHECK(bp_cidmap_collection_unicode("Adobe", 5, "", 0) == NULL);
    CHECK(bp_cidmap_collection_unicode("../etc", 6, "GB1", 3) == NULL);
    CHECK(bp_cidmap_collection_unicode("Adobe", 5, "GB1/../x", 8) == NULL);
    CHECK(bp_cidmap_collection_unicode("Adobe", 5, "NoSuchCollection", 16) == NULL);
    CHECK(bp_cidmap_collection_unicode("Adobe", 5, "GB1", 3) == NULL);

    static const struct { unsigned cid; uint32_t a, b; size_t n; } gb1[] = {
        {0x0000, 0xFFFD, 0, 1}, /* the resource maps CID 0 to U+FFFD */
        {0x0001, 0x0020, 0, 1}, /* start of the <0001><005F> -> U+0020 run */
        {0x005F, 0x007E, 0, 1}, /* end of that run */
        {0x0063, 0x00B7, 0, 1}, /* MIDDLE DOT, from a single CID */
        {0x0064, 0x02C9, 0, 1}, /* MODIFIER LETTER MACRON */
        {0x0069, 0x2014, 0, 1}, /* EM DASH */
        {0x07FF, 0x9B42, 0, 1}, /* CJK ideograph */
        {0x1000, 0x708E, 0, 1}, /* CJK ideograph, inside a long run */
        {0x26B6, 0x2013, 0, 1}, /* EN DASH (the blind18 datasheet cells) */
        {0x2C4E, 0x57B7, 0, 1}, /* end of a bfrange */
        {0x2C4F, 0x57B9, 0, 1}, /* following single mapping */
        {0x560F, 0x90CE, 0xFE00, 2}, /* ideograph + variation selector */
        {0x5610, 0x55C0, 0xFE00, 2},
        {0x5616, 0x793C, 0xFE00, 2},
        {0x5618, 0x8612, 0xFE00, 2},
        {0x5620, 0x20087, 0, 1}, /* supplementary scalar from a surrogate pair */
        {0x565F, 0x241FE, 0, 1}, /* last supplementary mapping */
        {0x764B, 0xA4C6, 0, 1}, /* last CID in the resource */
    };
    for (size_t i = 0; i < sizeof gb1 / sizeof gb1[0]; i++) {
        uint32_t out[4] = {0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF};
        size_t n = bp_cidmap_gb1_unicode(gb1[i].cid, out, 4);
        CHECK(n == gb1[i].n);
        CHECK(out[0] == gb1[i].a);
        if (n == 2) CHECK(out[1] == gb1[i].b);
        else CHECK(out[1] == 0xDEADBEEF);
    }
    uint32_t out[4] = {0xDEADBEEF, 0xDEADBEEF, 0, 0};
    CHECK(bp_cidmap_gb1_unicode(0x560F, out, 1) == 1); /* prefix when cap is short */
    CHECK(out[0] == 0x90CE && out[1] == 0xDEADBEEF);
    CHECK(bp_cidmap_gb1_unicode(0x26B6, out, 0) == 0);
    CHECK(bp_cidmap_gb1_unicode(0x26B6, NULL, 4) == 0);
    /* Outside the resource: unknown, never silently mapped to the CID value. */
    out[0] = 0xDEADBEEF;
    CHECK(bp_cidmap_gb1_unicode(0x764C, out, 4) == 0);
    CHECK(bp_cidmap_gb1_unicode(0xFFFF, out, 4) == 0);
    CHECK(bp_cidmap_gb1_unicode(0x10000, out, 4) == 0);
    CHECK(out[0] == 0xDEADBEEF);
}

int main(void) {
    printf("bp_cidmap tests\n");
    test_api_edges();
    test_identity();
    test_custom_basic();
    test_vertical_flag();
    test_derived_codespace();
    test_parsing_tolerance();
    test_usecmap_dict();
    test_usecmap_program();
    test_usecmap_stream();
    test_size_bounds();
    test_predefined_system();
    test_collection_unicode();
    printf("all bp_cidmap tests passed\n");
    return 0;
}
