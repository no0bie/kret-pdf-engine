/* SPDX-License-Identifier: AGPL-3.0-only */
/* Tests and measurements for the ToUnicode CMap reader in src/bp_cmap.c.
 *
 * Build and run (from the repository root):
 *   cc -std=c11 -O2 -Isrc tests/cmap_sequences.c src/bp_cmap.c -o .tmp/cmap_sequences
 *   .tmp/cmap_sequences            # full tests and measurements
 *   .tmp/cmap_sequences --quick    # fewer benchmark iterations and fuzz cases
 */
#define _POSIX_C_SOURCE 200809L

#include "../src/bp_cmap.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#endif

static int g_fail = 0;
static size_t g_checks = 0;

#define FAILF(...)                                                                       \
    do {                                                                                 \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                             \
        fprintf(stderr, __VA_ARGS__);                                                    \
        fputc('\n', stderr);                                                             \
        g_fail++;                                                                        \
    } while (0)

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        g_checks++;                                                                      \
        if (!(cond)) FAILF("%s", #cond);                                                 \
    } while (0)

#define CHECK_U(got, want)                                                               \
    do {                                                                                 \
        uint64_t _g = (uint64_t)(got), _w = (uint64_t)(want);                            \
        g_checks++;                                                                      \
        if (_g != _w) {                                                                  \
            FAILF("%s = %llu (0x%llX), want %llu (0x%llX)", #got,                        \
                  (unsigned long long)_g, (unsigned long long)_g,                        \
                  (unsigned long long)_w, (unsigned long long)_w);                       \
        }                                                                                \
    } while (0)

static void section(const char *name) {
    printf("== %s\n", name);
}

static double ns_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* ----------------------------------------------------------- string buffer -- */

typedef struct {
    char *s;
    size_t n, cap;
} sbuf;

static void sb_reserve(sbuf *b, size_t extra) {
    size_t need = b->n + extra + 1;
    if (need <= b->cap) return;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < need) {
        if (nc > (size_t)1 << 40) { fprintf(stderr, "test buffer too large\n"); exit(2); }
        nc *= 2;
    }
    char *p = realloc(b->s, nc);
    if (!p) { fprintf(stderr, "out of memory in test buffer\n"); exit(2); }
    b->s = p;
    b->cap = nc;
}

static void sb_add(sbuf *b, const char *s, size_t n) {
    sb_reserve(b, n);
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = '\0';
}

static void sb_puts(sbuf *b, const char *s) { sb_add(b, s, strlen(s)); }

static void sb_printf(sbuf *b, const char *fmt, ...) {
    char tmp[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) { fprintf(stderr, "test format too long\n"); exit(2); }
    sb_add(b, tmp, (size_t)n);
}

static void sb_free(sbuf *b) {
    free(b->s);
    b->s = NULL;
    b->n = b->cap = 0;
}

static bp_cmap *parse_text(const char *s) {
    return bp_cmap_parse((const uint8_t *)s, strlen(s));
}

static bp_cmap *parse_buf(const sbuf *b) {
    return bp_cmap_parse((const uint8_t *)b->s, b->n);
}

/* ----------------------------------------------------------- expectations -- */

static void expect_seq_(const bp_cmap *m, uint32_t code, int nbytes,
                        const uint32_t *want, size_t n, int line) {
    g_checks++;
    if (!m) {
        fprintf(stderr, "FAIL line %d: NULL map for code 0x%X nb %d\n", line, code, nbytes);
        g_fail++;
        return;
    }
    uint32_t want_first = n ? want[0] : 0;
    uint32_t first = bp_cmap_lookup(m, code, nbytes);
    if (first != want_first) {
        fprintf(stderr, "FAIL line %d: lookup(0x%X, %d) = U+%04X, want U+%04X\n", line, code,
                nbytes, first, want_first);
        g_fail++;
    }

    uint32_t buf[BP_CMAP_MAX_SCALARS + 8];
    for (size_t i = 0; i < sizeof buf / sizeof buf[0]; i++) buf[i] = 0xA5A5A5A5u;
    size_t got = bp_cmap_sequence(m, code, nbytes, buf, BP_CMAP_MAX_SCALARS + 8);
    if (got != n) {
        fprintf(stderr, "FAIL line %d: sequence(0x%X, %d) wrote %zu scalars, want %zu\n", line,
                code, nbytes, got, n);
        g_fail++;
        return;
    }
    if (n && memcmp(buf, want, n * sizeof *want) != 0) {
        size_t k = 0;
        while (k < n && buf[k] == want[k]) k++;
        fprintf(stderr, "FAIL line %d: sequence(0x%X, %d) scalar %zu = U+%04X, want U+%04X\n",
                line, code, nbytes, k, buf[k], want[k]);
        g_fail++;
    }
    if (buf[n] != 0xA5A5A5A5u) {
        fprintf(stderr, "FAIL line %d: sequence(0x%X, %d) wrote past %zu scalars\n", line, code,
                nbytes, n);
        g_fail++;
    }
    if (n == 0) return;

    /* Check that a short output buffer receives an exact prefix and is never
     * written past its capacity. */
    size_t tries[4] = {1, 2, 3, n - 1};
    for (size_t k = 0; k < 4; k++) {
        size_t cap = tries[k];
        if (cap == 0 || cap >= n) continue;
        int dup = 0;
        for (size_t j = 0; j < k; j++)
            if (tries[j] == cap) dup = 1;
        if (dup) continue;
        for (size_t i = 0; i < sizeof buf / sizeof buf[0]; i++) buf[i] = 0xA5A5A5A5u;
        got = bp_cmap_sequence(m, code, nbytes, buf, cap);
        if (got != cap) {
            fprintf(stderr, "FAIL line %d: sequence cap %zu wrote %zu, want %zu\n", line, cap,
                    got, cap);
            g_fail++;
            continue;
        }
        if (memcmp(buf, want, cap * sizeof *want) != 0) {
            fprintf(stderr, "FAIL line %d: sequence cap %zu wrote wrong prefix\n", line, cap);
            g_fail++;
        }
        if (buf[cap] != 0xA5A5A5A5u) {
            fprintf(stderr, "FAIL line %d: sequence cap %zu wrote past cap\n", line, cap);
            g_fail++;
        }
    }
}

#define EXPECT_SEQ(map, code, nb, ...)                                                   \
    do {                                                                                 \
        const uint32_t _want[] = {__VA_ARGS__};                                          \
        expect_seq_((map), (code), (nb), _want, sizeof _want / sizeof _want[0], __LINE__); \
    } while (0)

#define EXPECT_ABSENT(map, code, nb) expect_seq_((map), (code), (nb), NULL, 0, __LINE__)

/* ------------------------------------------------------- arguments/syntax -- */

static void test_args_and_malformed(void) {
    section("arguments, invalid and truncated input");
    CHECK(bp_cmap_parse(NULL, 0) == NULL);
    CHECK(bp_cmap_parse(NULL, 10) == NULL);
    CHECK(bp_cmap_parse((const uint8_t *)"hello", 0) == NULL);
    CHECK(parse_text("hello world\n") == NULL);
    CHECK(parse_text("beginbfchar endbfchar\n") == NULL);
    CHECK(parse_text("beginbfchar <> <0041> endbfchar\n") == NULL);
    CHECK(parse_text("beginbfchar <0041> <> endbfchar\n") == NULL);
    CHECK(parse_text("beginbfrange <01> <03> endbfrange\n") == NULL);
    bp_cmap_free(NULL);

    const char *bad[] = {
        "beginbfchar <01>",
        "beginbfchar <01> <",
        "beginbfchar <01> <0041",
        "beginbfchar <01> (unterminated",
        "beginbfchar <01> <0041> <02>",
        "beginbfrange <01> <03> [<0041>",
        "beginbfrange <01> <03> [",
        "beginbfrange <01> <03>",
        "beginbfrange [ ] <01> <02> <0041> endbfrange",
        "<01> <0041>",
        "beginbfchar <01> <0041> endbfchar <02> <0042>",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        bp_cmap *m = parse_text(bad[i]);
        uint32_t out[4];
        if (m) {
            (void)bp_cmap_lookup(m, 1, 1);
            (void)bp_cmap_sequence(m, 1, 1, out, 4);
            bp_cmap_free(m);
        }
    }

    const char *cm =
        "beginbfchar\n"
        "<01> <0041>\n"
        "<0100> <0042>\n"
        "<010000> <0043>\n"
        "<01000000> <0044>\n"
        "endbfchar\n";
    bp_cmap *m = parse_text(cm);
    CHECK(m != NULL);
    if (m) {
        EXPECT_SEQ(m, 0x01u, 1, 0x41u);
        EXPECT_SEQ(m, 0x0100u, 2, 0x42u);
        EXPECT_SEQ(m, 0x010000u, 3, 0x43u);
        EXPECT_SEQ(m, 0x01000000u, 4, 0x44u);
        /* Code values outside the domain of nbytes must not alias or index
         * past the direct tables. */
        EXPECT_ABSENT(m, 0x100u, 1);
        EXPECT_ABSENT(m, 0x10000u, 2);
        EXPECT_ABSENT(m, 0x1000000u, 3);
        EXPECT_ABSENT(m, 0x0101u, 2);
        EXPECT_ABSENT(m, 0x02u, 1);

        uint32_t out[4] = {7, 7, 7, 7};
        CHECK(bp_cmap_lookup(NULL, 0x01, 1) == 0);
        CHECK(bp_cmap_sequence(NULL, 0x01, 1, out, 4) == 0);
        CHECK(bp_cmap_lookup(m, 0x01, 0) == 0);
        CHECK(bp_cmap_lookup(m, 0x01, 5) == 0);
        CHECK(bp_cmap_lookup(m, 0x01, -1) == 0);
        CHECK(bp_cmap_sequence(m, 0x01, 0, out, 4) == 0);
        CHECK(bp_cmap_sequence(m, 0x01, 5, out, 4) == 0);
        CHECK(bp_cmap_sequence(m, 0x01, -1, out, 4) == 0);
        CHECK(bp_cmap_sequence(m, 0x01, 1, NULL, 4) == 0);
        CHECK(bp_cmap_sequence(m, 0x01, 1, out, 0) == 0);
        CHECK(bp_cmap_sequence(m, 0x02, 1, out, 4) == 0);
        CHECK(out[1] == 7 && out[2] == 7 && out[3] == 7);
        bp_cmap_free(m);
    }
}

static void test_syntax(void) {
    section("CMap syntax: comments, literals, odd hex, multiple blocks");
    sbuf b = {0};
    sb_puts(&b,
            "% beginbfchar <01> <9999>\n"
            "/CIDInit /ProcSet findresource begin\n"
            "12 dict begin\nbegincmap\n"
            "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
            "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n"
            "7 beginbfchar\n"
            "% comment between entries <0001> <9999>\n"
            "<0001> <0041> % trailing comment\n"
            "(AB) (CD)\n"
            "<0003> (A\\101BC)\n"
            "<0020> <4>\n"
            "<0005> (\\351)\n"
            "<0006> (A(B)C)\n"
            "<0007> <d83dde00>\n"
            "endbfchar\n"
            "beginbfrange\n"
            "<0010> <0011> [<0061> (BC)]\n"
            "endbfrange\n"
            "endcmap\n"
            "CMapName currentdict /CMap defineresource pop\nend\nend\n");
    bp_cmap *m = parse_buf(&b);
    CHECK(m != NULL);
    if (m) {
        EXPECT_SEQ(m, 0x0001u, 2, 0x41u);
        EXPECT_ABSENT(m, 0x01u, 1); /* keyword inside comment */
        EXPECT_SEQ(m, 0x4142u, 2, 0x4344u);
        EXPECT_SEQ(m, 0x0003u, 2, 0x4141u, 0x4243u);
        EXPECT_SEQ(m, 0x0020u, 2, 0x40u);
        EXPECT_SEQ(m, 0x0005u, 2, 0xE9u);
        EXPECT_SEQ(m, 0x0006u, 2, 0x41u, 0x2842u, 0x2943u);
        EXPECT_SEQ(m, 0x0007u, 2, 0x1F600u);
        EXPECT_SEQ(m, 0x0010u, 2, 0x61u);
        EXPECT_SEQ(m, 0x0011u, 2, 0x4243u);
        bp_cmap_free(m);
    }
    sb_free(&b);
}

/* ------------------------------------------------------------- bfchar ----- */

static void test_bfchar_sequences(void) {
    section("bfchar: ligatures, surrogate pairs, mixed sequences");
    sbuf b = {0};
    sb_puts(&b,
            "12 beginbfchar\n"
            "<41> <0041>\n"
            "<01> <006600660069>\n"
            "<02> <D83DDE00>\n"
            "<03> <0041D83DDE000042>\n"
            "<04> <D83DDE00D83DDE01>\n"
            "<05> <D83DDE0000410042>\n"
            "<06> <0041D83D>\n"
            "<07> <D83D0041>\n"
            "<08> <DE00>\n"
            "<09> <D83DD83DDE00>\n"
            "<0A> <00410042004300440045004600470048>\n"
            "<0B> <414243>\n"
            "endbfchar\n");
    bp_cmap *m = parse_buf(&b);
    CHECK(m != NULL);
    if (m) {
        EXPECT_SEQ(m, 0x41u, 1, 0x41u);
        EXPECT_SEQ(m, 0x01u, 1, 0x66u, 0x66u, 0x69u);
        EXPECT_SEQ(m, 0x02u, 1, 0x1F600u);
        EXPECT_SEQ(m, 0x03u, 1, 0x41u, 0x1F600u, 0x42u);
        EXPECT_SEQ(m, 0x04u, 1, 0x1F600u, 0x1F601u);
        EXPECT_SEQ(m, 0x05u, 1, 0x1F600u, 0x41u, 0x42u);
        EXPECT_SEQ(m, 0x06u, 1, 0x41u, 0xFFFDu);
        EXPECT_SEQ(m, 0x07u, 1, 0xFFFDu, 0x41u);
        EXPECT_SEQ(m, 0x08u, 1, 0xFFFDu);
        EXPECT_SEQ(m, 0x09u, 1, 0xFFFDu, 0x1F600u);
        EXPECT_SEQ(m, 0x0Au, 1, 0x41u, 0x42u, 0x43u, 0x44u, 0x45u, 0x46u, 0x47u, 0x48u);
        EXPECT_SEQ(m, 0x0Bu, 1, 0x41u, 0x4243u);
        EXPECT_ABSENT(m, 0x00u, 1);
        EXPECT_ABSENT(m, 0x0Cu, 1);
        EXPECT_ABSENT(m, 0x41u, 2); /* 1-byte source does not match 2-byte lookup */
        bp_cmap_free(m);
    }
    sb_free(&b);
}

static void test_destination_limits(void) {
    section("destination length limit: 512 bytes accepted, longer rejected");
    sbuf b = {0};
    sb_reserve(&b, 8192);
    char hex[4 * 256 + 1];
    sb_puts(&b, "beginbfchar\n<10> <");
    for (unsigned i = 0; i < 256; i++) {
        unsigned v = 0x41u + (i % 26u);
        snprintf(hex + 4 * i, 5, "%04X", v);
        sb_add(&b, hex + 4 * i, 4);
    }
    sb_puts(&b, ">\n<11> <");
    for (unsigned i = 0; i < 257; i++) sb_puts(&b, "0041");
    sb_puts(&b, ">\n<12> <0042>\nendbfchar\n");

    bp_cmap *m = parse_buf(&b);
    CHECK(m != NULL);
    if (m) {
        uint32_t want[256];
        for (unsigned i = 0; i < 256; i++) want[i] = 0x41u + (i % 26u);
        expect_seq_(m, 0x10u, 1, want, 256, __LINE__);
        CHECK(bp_cmap_lookup(m, 0x10u, 1) == 0x41u);
        EXPECT_ABSENT(m, 0x11u, 1);
        EXPECT_SEQ(m, 0x12u, 1, 0x42u);
        bp_cmap_free(m);
    }
    sb_free(&b);
}

static void test_padded_lookup(void) {
    section("simple-font padded key fallback, exact width first");
    sbuf b = {0};
    sb_puts(&b,
            "beginbfchar\n"
            "<41> <0058>\n"          /* exact one-byte key */
            "<0042> <0059>\n"        /* padded to two bytes only */
            "<00000043> <005A>\n"    /* padded to four bytes only */
            "<44> <0056>\n"          /* exact key, earlier ... */
            "<0044> <0057>\n"        /* ... later padded key must not win */
            "<0045> <0055>\n"        /* padded key, earlier ... */
            "<45> <0054>\n"          /* ... later exact key wins */
            "<0046> <0053>\n"        /* padded key for 0x46 */
            "<0146> <0052>\n"        /* two-byte code 0x146 is not padding */
            "<0047> <00660069>\n"    /* padded multi-scalar destination */
            "<0048> <0041>\n"        /* padded two-byte, earlier ... */
            "<00000048> <0042>\n"    /* ... padded four-byte, later wins */
            "<0049> <0043>\n"        /* padded two-byte, earlier ... */
            "<000049> <0044>\n"      /* ... padded three-byte, later wins */
            "<4A> <0051>\n"          /* exact key, earlier ... */
            "<004A> <0052>\n"        /* ... later padded key must not win */
            "<014B> <0050>\n"        /* two-byte code 0x14B is not padding for 0x4B */
            "endbfchar\n"
            "beginbfrange\n"
            "<0100> <0102> <0061>\n"         /* exact two-byte range */
            "<00000101> <00000101> <0078>\n" /* exact four-byte override */
            "endbfrange\n");
    bp_cmap *m = parse_buf(&b);
    CHECK(m != NULL);
    if (m) {
        uint32_t out[8];
        /* A padded key is used only when no exact one-byte key exists. */
        CHECK(bp_cmap_sequence_padded(m, 0x41u, out, 8) == 1 && out[0] == 0x58u);
        CHECK(bp_cmap_sequence_padded(m, 0x42u, out, 8) == 1 && out[0] == 0x59u);
        CHECK(bp_cmap_sequence_padded(m, 0x43u, out, 8) == 1 && out[0] == 0x5Au);
        /* An exact key beats a padded key whatever the statement order. */
        CHECK(bp_cmap_sequence_padded(m, 0x44u, out, 8) == 1 && out[0] == 0x56u);
        CHECK(bp_cmap_sequence_padded(m, 0x45u, out, 8) == 1 && out[0] == 0x54u);
        CHECK(bp_cmap_sequence_padded(m, 0x4Au, out, 8) == 1 && out[0] == 0x51u);
        /* With no exact key, the later of two padded widths wins. */
        CHECK(bp_cmap_sequence_padded(m, 0x48u, out, 8) == 1 && out[0] == 0x42u);
        CHECK(bp_cmap_sequence_padded(m, 0x49u, out, 8) == 1 && out[0] == 0x44u);
        /* A padded key wins for the simple code, while the code with a nonzero
         * high byte is a separate mapping and never padding for it. */
        CHECK(bp_cmap_sequence_padded(m, 0x46u, out, 8) == 1 && out[0] == 0x53u);
        EXPECT_SEQ(m, 0x146u, 2, 0x52u);
        CHECK(bp_cmap_sequence_padded(m, 0x4Bu, out, 8) == 0);
        EXPECT_ABSENT(m, 0x4Bu, 2);
        EXPECT_SEQ(m, 0x14Bu, 2, 0x50u);
        CHECK(bp_cmap_sequence_padded(m, 0x146u, out, 8) == 0);
        /* A padded destination keeps its whole extraction sequence. */
        out[0] = out[1] = 0xA5A5A5A5u;
        CHECK(bp_cmap_sequence_padded(m, 0x47u, out, 1) == 1 && out[0] == 0x66u &&
              out[1] == 0xA5A5A5A5u);
        CHECK(bp_cmap_sequence_padded(m, 0x47u, out, 8) == 2 && out[0] == 0x66u &&
              out[1] == 0x69u);
        /* Codes of other byte widths stay distinct: the four-byte range entry
         * for 0x00000101 does not replace the two-byte mapping of 0x0101. */
        EXPECT_SEQ(m, 0x100u, 2, 0x61u);
        EXPECT_SEQ(m, 0x101u, 2, 0x62u);
        EXPECT_SEQ(m, 0x102u, 2, 0x63u);
        EXPECT_SEQ(m, 0x101u, 4, 0x78u);
        EXPECT_ABSENT(m, 0x101u, 1);
        CHECK(bp_cmap_sequence_padded(m, 0x100u, out, 8) == 0);
        CHECK(bp_cmap_sequence_padded(m, 0x101u, out, 8) == 0);
        CHECK(bp_cmap_sequence_padded(m, 0x102u, out, 8) == 0);
        /* Unmapped codes and invalid arguments. */
        CHECK(bp_cmap_sequence_padded(m, 0x50u, out, 8) == 0);
        CHECK(bp_cmap_sequence_padded(m, 0x41u, NULL, 8) == 0);
        CHECK(bp_cmap_sequence_padded(m, 0x41u, out, 0) == 0);
        CHECK(bp_cmap_sequence_padded(NULL, 0x41u, out, 8) == 0);
        /* The byte-length-exact API keeps its own semantics. */
        EXPECT_ABSENT(m, 0x42u, 1);
        EXPECT_ABSENT(m, 0x42u, 3);
        EXPECT_ABSENT(m, 0x41u, 2);
        EXPECT_SEQ(m, 0x42u, 2, 0x59u);
        EXPECT_SEQ(m, 0x43u, 4, 0x5Au);
        EXPECT_SEQ(m, 0x44u, 1, 0x56u);
        bp_cmap_free(m);
    }
    sb_free(&b);
}

/* ------------------------------------------------------------ bfrange ----- */

static void test_bfrange(void) {
    section("bfrange: increment, surrogate range, spanning pages, overrides");
    sbuf b = {0};
    sb_puts(&b,
            "9 beginbfrange\n"
            "<01> <03> <0041>\n"
            "<0100> <0102> <0061>\n"
            "<0200> <0202> <D83DDE00>\n"
            "<0300> <0301> <00410042>\n"
            "<0400> <0401> <0041FFFF>\n"
            "<05> <03> <0058>\n"
            "<0001> <02> <0059>\n"
            "<010000> <010002> <0031>\n"
            "<00000010> <00000012> <0061>\n"
            "endbfrange\n");
    bp_cmap *m = parse_buf(&b);
    CHECK(m != NULL);
    if (m) {
        EXPECT_SEQ(m, 0x01u, 1, 0x41u);
        EXPECT_SEQ(m, 0x02u, 1, 0x42u);
        EXPECT_SEQ(m, 0x03u, 1, 0x43u);
        EXPECT_ABSENT(m, 0x00u, 1);
        EXPECT_ABSENT(m, 0x04u, 1);
        EXPECT_ABSENT(m, 0x05u, 1);
        EXPECT_SEQ(m, 0x0100u, 2, 0x61u);
        EXPECT_SEQ(m, 0x0101u, 2, 0x62u);
        EXPECT_SEQ(m, 0x0102u, 2, 0x63u);
        EXPECT_ABSENT(m, 0x00FFu, 2);
        EXPECT_SEQ(m, 0x0200u, 2, 0x1F600u);
        EXPECT_SEQ(m, 0x0201u, 2, 0x1F601u);
        EXPECT_SEQ(m, 0x0202u, 2, 0x1F602u);
        EXPECT_SEQ(m, 0x0300u, 2, 0x41u, 0x42u);
        EXPECT_SEQ(m, 0x0301u, 2, 0x41u, 0x43u);
        EXPECT_SEQ(m, 0x0400u, 2, 0x41u, 0xFFFFu);
        EXPECT_SEQ(m, 0x0401u, 2, 0x42u, 0x0000u);
        EXPECT_ABSENT(m, 0x0001u, 2);
        EXPECT_ABSENT(m, 0x0002u, 2);
        EXPECT_SEQ(m, 0x00010000u, 3, 0x31u);
        EXPECT_SEQ(m, 0x00010001u, 3, 0x32u);
        EXPECT_SEQ(m, 0x00010002u, 3, 0x33u);
        EXPECT_ABSENT(m, 0x00010003u, 3);
        EXPECT_SEQ(m, 0x00000010u, 4, 0x61u);
        EXPECT_SEQ(m, 0x00000011u, 4, 0x62u);
        EXPECT_SEQ(m, 0x00000012u, 4, 0x63u);
        EXPECT_ABSENT(m, 0x00000013u, 4);
        bp_cmap_free(m);
    }
    sb_free(&b);

    /* Range crossing a 2-byte page boundary (and spanning entries in the page
     * sweep). */
    const char *cross =
        "beginbfrange\n<00F0> <0110> <0061>\nendbfrange\n";
    m = parse_text(cross);
    CHECK(m != NULL);
    if (m) {
        for (uint32_t c = 0x00F0u; c <= 0x0110u; c += 0x0Fu)
            EXPECT_SEQ(m, c, 2, (0x61u + (c - 0x00F0u)) & 0xFFFFu);
        EXPECT_SEQ(m, 0x00F0u, 2, 0x61u);
        EXPECT_SEQ(m, 0x00FFu, 2, 0x70u);
        EXPECT_SEQ(m, 0x0100u, 2, 0x71u);
        EXPECT_SEQ(m, 0x0110u, 2, 0x81u);
        EXPECT_ABSENT(m, 0x00EFu, 2);
        EXPECT_ABSENT(m, 0x0111u, 2);
        bp_cmap_free(m);
    }

    /* A single statement covering all 4-byte codes must never be expanded. */
    const char *wide =
        "beginbfrange\n<00000000> <FFFFFFFF> <0041>\nendbfrange\n";
    double t0 = ns_now();
    m = parse_text(wide);
    double t1 = ns_now();
    CHECK(m != NULL);
    printf("   full 4-byte range parse: %.1f us\n", (t1 - t0) / 1000.0);
    if (m) {
        const uint32_t codes[] = {0u, 1u, 0x41u, 0xFFFFu, 0x12345678u, 0xFFFFFFFEu, 0xFFFFFFFFu};
        for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
            uint32_t c = codes[i];
            EXPECT_SEQ(m, c, 4, (0x41u + c) & 0xFFFFu);
        }
        EXPECT_ABSENT(m, 0x41u, 3);
        EXPECT_ABSENT(m, 0x0041u, 2);
        EXPECT_ABSENT(m, 0x41u, 1);
        bp_cmap_free(m);
    }

    /* 1-byte range covering all 256 codes. */
    const char *one = "beginbfrange\n<00> <FF> <0041>\nendbfrange\n";
    m = parse_text(one);
    CHECK(m != NULL);
    if (m) {
        size_t bad = 0;
        for (uint32_t c = 0; c < 256; c++) {
            uint32_t v = 0;
            size_t got = bp_cmap_sequence(m, c, 1, &v, 1);
            if (got != 1 || v != ((0x41u + c) & 0xFFFFu)) bad++;
            if (bp_cmap_lookup(m, c, 1) != ((0x41u + c) & 0xFFFFu)) bad++;
        }
        CHECK(bad == 0);
        bp_cmap_free(m);
    }

    /* Full 2-byte range exercises every page directory entry. A single-unit
     * destination that lands on a surrogate value decodes to U+FFFD. */
    const char *two = "beginbfrange\n<0000> <FFFF> <0041>\nendbfrange\n";
    m = parse_text(two);
    CHECK(m != NULL);
    if (m) {
        size_t bad = 0;
        for (uint32_t p = 0; p < 256; p++) {
            uint32_t c0 = p << 8, c1 = c0 | 0xFFu;
            uint32_t u0 = (0x41u + c0) & 0xFFFFu, u1 = (0x41u + c1) & 0xFFFFu;
            if (u0 >= 0xD800u && u0 <= 0xDFFFu) u0 = 0xFFFDu;
            if (u1 >= 0xD800u && u1 <= 0xDFFFu) u1 = 0xFFFDu;
            if (bp_cmap_lookup(m, c0, 2) != u0) bad++;
            if (bp_cmap_lookup(m, c1, 2) != u1) bad++;
        }
        CHECK(bad == 0);
        bp_cmap_free(m);
    }
}

/* ------------------------------------------------------ bfrange arrays ---- */

static void test_bfrange_arrays(void) {
    section("bfrange arrays: sequences, short/long/mismatched arrays");
    sbuf b = {0};
    sb_puts(&b,
            "beginbfrange\n"
            "<0010> <0015> [<0061> <006200630064> <D83DDE00> <D83DDE0000410042> <0041D83D> <0065>]\n"
            "<0020> <0023> [<0041> <0042>]\n"
            "<0030> <0031> [<0041> <0042> <0043> <0044>]\n"
            "<0001> <02> [<0058> <0059>]\n"
            "<0040> <0042> [<0041> (BC) <D83DDE00>]\n"
            "<0050> <0051> [<0041> <0042> <0043>]\n"
            "<0055> <0053> [<0041> <0042>]\n"
            "<0060> <0062> [<0061> <0062> <0063>]\n"
            "endbfrange\n");
    bp_cmap *m = parse_buf(&b);
    CHECK(m != NULL);
    if (m) {
        EXPECT_SEQ(m, 0x0010u, 2, 0x61u);
        EXPECT_SEQ(m, 0x0011u, 2, 0x62u, 0x63u, 0x64u);
        EXPECT_SEQ(m, 0x0012u, 2, 0x1F600u);
        EXPECT_SEQ(m, 0x0013u, 2, 0x1F600u, 0x41u, 0x42u);
        EXPECT_SEQ(m, 0x0014u, 2, 0x41u, 0xFFFDu);
        EXPECT_SEQ(m, 0x0015u, 2, 0x65u);
        EXPECT_ABSENT(m, 0x000Fu, 2);
        EXPECT_ABSENT(m, 0x0016u, 2);

        EXPECT_SEQ(m, 0x0020u, 2, 0x41u);
        EXPECT_SEQ(m, 0x0021u, 2, 0x42u);
        EXPECT_ABSENT(m, 0x0022u, 2);
        EXPECT_ABSENT(m, 0x0023u, 2);

        EXPECT_SEQ(m, 0x0030u, 2, 0x41u);
        EXPECT_SEQ(m, 0x0031u, 2, 0x42u);
        EXPECT_ABSENT(m, 0x0032u, 2);
        EXPECT_ABSENT(m, 0x0033u, 2);
        EXPECT_ABSENT(m, 0x0034u, 2);

        EXPECT_ABSENT(m, 0x0001u, 2);
        EXPECT_ABSENT(m, 0x0002u, 2);

        EXPECT_SEQ(m, 0x0040u, 2, 0x41u);
        EXPECT_SEQ(m, 0x0041u, 2, 0x4243u);
        EXPECT_SEQ(m, 0x0042u, 2, 0x1F600u);
        EXPECT_ABSENT(m, 0x0043u, 2);

        EXPECT_SEQ(m, 0x0050u, 2, 0x41u);
        EXPECT_SEQ(m, 0x0051u, 2, 0x42u);
        EXPECT_ABSENT(m, 0x0052u, 2);
        EXPECT_ABSENT(m, 0x0053u, 2);
        EXPECT_ABSENT(m, 0x0054u, 2);
        EXPECT_ABSENT(m, 0x0055u, 2);

        EXPECT_SEQ(m, 0x0060u, 2, 0x61u);
        EXPECT_SEQ(m, 0x0061u, 2, 0x62u);
        EXPECT_SEQ(m, 0x0062u, 2, 0x63u);
        bp_cmap_free(m);
    }
    sb_free(&b);
}

/* ------------------------------------------------- overrides / nbytes ----- */

static void test_overrides_and_nbytes(void) {
    section("later statements override, split-range delta, source lengths");
    sbuf b = {0};
    sb_puts(&b,
            "beginbfrange\n"
            "<0100> <0104> <0061>\n"
            "<0120> <0124> [<0041> <0042> <0043> <0044> <0045>]\n"
            "endbfrange\n"
            "beginbfchar\n"
            "<0102> <0058>\n"
            "<0123> <006600660069>\n"
            "<41> <0056>\n"
            "<0041> <0057>\n"
            "<000041> <005A>\n"
            "<00000041> <0059>\n"
            "endbfchar\n"
            "beginbfrange\n"
            "<0100> <0100> <0051>\n"
            "<0101> <0101> <0052>\n"
            "<0123> <0123> <0066>\n"
            "<0041> <0042> <0041>\n"
            "endbfrange\n");
    bp_cmap *m = parse_buf(&b);
    CHECK(m != NULL);
    if (m) {
        EXPECT_SEQ(m, 0x0100u, 2, 0x51u);
        EXPECT_SEQ(m, 0x0101u, 2, 0x52u);
        EXPECT_SEQ(m, 0x0102u, 2, 0x58u);
        EXPECT_SEQ(m, 0x0103u, 2, 0x64u);
        EXPECT_SEQ(m, 0x0104u, 2, 0x65u);
        EXPECT_ABSENT(m, 0x00FFu, 2);
        EXPECT_ABSENT(m, 0x0105u, 2);
        EXPECT_SEQ(m, 0x0120u, 2, 0x41u);
        EXPECT_SEQ(m, 0x0121u, 2, 0x42u);
        EXPECT_SEQ(m, 0x0122u, 2, 0x43u);
        EXPECT_SEQ(m, 0x0123u, 2, 0x66u);
        EXPECT_SEQ(m, 0x0124u, 2, 0x45u);
        EXPECT_ABSENT(m, 0x011Fu, 2);
        EXPECT_ABSENT(m, 0x0125u, 2);

        EXPECT_SEQ(m, 0x41u, 1, 0x56u);
        EXPECT_SEQ(m, 0x0041u, 2, 0x41u);
        EXPECT_SEQ(m, 0x0042u, 2, 0x42u);
        EXPECT_ABSENT(m, 0x0043u, 2);
        EXPECT_SEQ(m, 0x000041u, 3, 0x5Au);
        EXPECT_SEQ(m, 0x00000041u, 4, 0x59u);
        bp_cmap_free(m);
    }
    sb_free(&b);
}

/* ---------------------------------------------------------- index scans --- */

static void test_index_scans(void) {
    section("index coverage: sparse/dense 1- and 2-byte maps, 3/4-byte hash");

    /* Sparse 1-byte map with points, ranges, ligature and surrogate pair. */
    {
        const char *cm =
            "beginbfchar\n"
            "<05> <0041>\n"
            "<80> <D83DDE00>\n"
            "<FF> <006600660069>\n"
            "endbfchar\n"
            "beginbfrange\n"
            "<10> <12> <0061>\n"
            "<40> <40> <0042>\n"
            "endbfrange\n";
        bp_cmap *m = parse_text(cm);
        CHECK(m != NULL);
        if (m) {
            size_t bad = 0;
            for (uint32_t c = 0; c < 256; c++) {
                uint32_t v = 0;
                size_t got = bp_cmap_sequence(m, c, 1, &v, 1);
                uint32_t first = bp_cmap_lookup(m, c, 1);
                if (c == 0x05u) { if (first != 0x41u || got != 1 || v != 0x41u) bad++; }
                else if (c == 0x80u) { if (first != 0x1F600u || got != 1 || v != 0x1F600u) bad++; }
                else if (c == 0xFFu) { if (first != 0x66u || got != 1 || v != 0x66u) bad++; }
                else if (c >= 0x10u && c <= 0x12u) { if (first != (0x61u + c - 0x10u) || got != 1) bad++; }
                else if (c == 0x40u) { if (first != 0x42u || got != 1) bad++; }
                else { if (first != 0 || got != 0) bad++; }
            }
            CHECK(bad == 0);
            EXPECT_SEQ(m, 0xFFu, 1, 0x66u, 0x66u, 0x69u);
            bp_cmap_free(m);
        }
    }

    /* 2-byte map where page p has p % 12 points: empty, sparse and dense pages
     * all coexist. Full scan checks direct tables and in-page binary search. */
    {
        sbuf b = {0};
        sb_reserve(&b, 40000);
        sb_puts(&b, "beginbfchar\n");
        uint8_t present[65536];
        uint32_t expect[65536];
        memset(present, 0, sizeof present);
        for (uint32_t p = 0; p < 256; p++) {
            uint32_t cnt = p % 12u;
            for (uint32_t i = 0; i < cnt; i++) {
                uint32_t code = (p << 8) | ((i * 23u + p) & 0xFFu);
                uint32_t val = 0x20u + (code % 0xD000u);
                sb_printf(&b, "<%04X> <%04X>\n", (unsigned)code, (unsigned)val);
                present[code] = 1;
                expect[code] = val;
            }
        }
        sb_puts(&b, "endbfchar\n");
        bp_cmap *m = parse_buf(&b);
        CHECK(m != NULL);
        if (m) {
            size_t bad = 0;
            for (uint32_t c = 0; c < 65536; c++) {
                uint32_t first = bp_cmap_lookup(m, c, 2);
                uint32_t seqv = 0;
                size_t got = bp_cmap_sequence(m, c, 2, &seqv, 1);
                if (present[c]) {
                    if (first != expect[c] || got != 1 || seqv != expect[c]) bad++;
                } else {
                    if (first != 0 || got != 0) bad++;
                }
            }
            CHECK(bad == 0);
            bp_cmap_free(m);
        }
        sb_free(&b);
    }

    /* 3- and 4-byte maps: 4096 point entries each plus ranges and numeric
     * collisions between source lengths. */
    {
        sbuf b = {0};
        sb_reserve(&b, 300000);
        sb_puts(&b, "beginbfchar\n");
        for (uint32_t i = 0; i < 4096; i++) {
            uint32_t code = i;
            uint32_t val = 0x0100u + i;
            sb_printf(&b, "<%06X> <%04X>\n", (unsigned)code, (unsigned)val);
        }
        for (uint32_t i = 0; i < 4096; i++) {
            uint32_t code = 0x00010000u + i;
            uint32_t val = 0x2000u + i;
            sb_printf(&b, "<%08X> <%04X>\n", (unsigned)code, (unsigned)val);
        }
        /* Same numeric code in both 3- and 4-byte source lengths. */
        sb_puts(&b, "<0000002A> <3001>\n");     /* 4-byte code 0x2A */
        sb_puts(&b, "<010005> <3002>\n");       /* 3-byte code 0x10005 */
        sb_puts(&b, "endbfchar\nbeginbfrange\n"
                    "<00F000> <00F003> <0061>\n"       /* 3-byte range */
                    "<00200000> <00200010> <0061>\n"   /* 4-byte range */
                    "endbfrange\n");
        bp_cmap *m = parse_buf(&b);
        CHECK(m != NULL);
        if (m) {
            size_t bad = 0;
            for (uint32_t i = 0; i < 4096; i++) {
                uint32_t v = 0;
                size_t got = bp_cmap_sequence(m, i, 3, &v, 1);
                if (got != 1 || v != 0x0100u + i || bp_cmap_lookup(m, i, 3) != 0x0100u + i) bad++;
                uint32_t code4 = 0x00010000u + i;
                got = bp_cmap_sequence(m, code4, 4, &v, 1);
                if (got != 1 || v != 0x2000u + i || bp_cmap_lookup(m, code4, 4) != 0x2000u + i)
                    bad++;
            }
            CHECK(bad == 0);
            /* Numeric code 0x2A is both a 3-byte entry (i=42) and a 4-byte entry. */
            EXPECT_SEQ(m, 0x00002Au, 3, 0x0100u + 42u);
            EXPECT_SEQ(m, 0x00002Au, 4, 0x3001u);
            /* Numeric code 0x10005 is both a 4-byte entry (i=5) and 3-byte entry. */
            EXPECT_SEQ(m, 0x00010005u, 4, 0x2005u);
            EXPECT_SEQ(m, 0x00010005u, 3, 0x3002u);
            for (uint32_t c = 0x00F000u; c <= 0x00F003u; c++)
                EXPECT_SEQ(m, c, 3, (0x61u + (c - 0x00F000u)) & 0xFFFFu);
            for (uint32_t c = 0x00200000u; c <= 0x00200010u; c++)
                EXPECT_SEQ(m, c, 4, (0x61u + (c - 0x00200000u)) & 0xFFFFu);
            EXPECT_ABSENT(m, 0x00F004u, 3);
            EXPECT_ABSENT(m, 0x00F002u, 4);
            EXPECT_ABSENT(m, 0x00200011u, 4);
            EXPECT_ABSENT(m, 0x00200005u, 3);
            EXPECT_ABSENT(m, 0x123456u, 3);
            EXPECT_ABSENT(m, 0x12345678u, 4);
            bp_cmap_free(m);
        }
        sb_free(&b);
    }
}

/* ------------------------------------------------------- bounded work ------ */

static void test_bounded_work(int quick) {
    section("bounded work and memory");
    (void)quick;

    /* 512-byte destination hex (256 UTF-16 units), used by the pool cap case. */
    sbuf b = {0};
    char dsthex[1025];
    for (unsigned i = 0; i < 256; i++) memcpy(dsthex + 4 * i, "0041", 4);
    dsthex[1024] = '\0';

    /* Oversized string token: ignored, parsing continues. */
    sb_puts(&b, "beginbfchar\n<01> <");
    char fours[1001];
    memset(fours, '4', 1000);
    fours[1000] = '\0';
    for (int i = 0; i < 200; i++) sb_add(&b, fours, 1000);
    sb_puts(&b, ">\n<02> <0042>\nendbfchar\n");
    double t0 = ns_now();
    bp_cmap *m = parse_buf(&b);
    double t1 = ns_now();
    CHECK(m != NULL);
    if (m) {
        EXPECT_ABSENT(m, 0x01u, 1);
        EXPECT_SEQ(m, 0x02u, 1, 0x42u);
        bp_cmap_free(m);
    }
    printf("   200 KB oversized destination token: parse %.2f ms, input %zu bytes\n",
           (t1 - t0) / 1e6, b.n);
    sb_free(&b);

    /* 131072 statement cap on a large bfrange array. */
    memset(&b, 0, sizeof b);
    sb_reserve(&b, 140000u * 7u + 128u);
    sb_puts(&b, "beginbfrange\n<00000000> <0002FFFF> [\n");
    for (unsigned i = 0; i < 140000; i++) sb_puts(&b, "<0041>\n");
    sb_puts(&b, "]\nendbfrange\n");
    t0 = ns_now();
    m = parse_buf(&b);
    t1 = ns_now();
    CHECK(m != NULL);
    if (m) {
        EXPECT_SEQ(m, 0u, 4, 0x41u);
        EXPECT_SEQ(m, 131071u, 4, 0x41u);
        EXPECT_ABSENT(m, 131072u, 4);
        EXPECT_ABSENT(m, 139999u, 4);
        bp_cmap_free(m);
    }
    printf("   140000-element bfrange array: parse %.2f ms, input %zu bytes\n",
           (t1 - t0) / 1e6, b.n);
    sb_free(&b);

    /* Array elements beyond hi are scanned but never stored. */
    memset(&b, 0, sizeof b);
    sb_reserve(&b, 50000u * 7u + 128u);
    sb_puts(&b, "beginbfrange\n<00000010> <00000011> [\n");
    for (unsigned i = 0; i < 50000; i++) sb_puts(&b, "<0041>\n");
    sb_puts(&b, "]\nendbfrange\n");
    t0 = ns_now();
    m = parse_buf(&b);
    t1 = ns_now();
    CHECK(m != NULL);
    if (m) {
        EXPECT_SEQ(m, 0x10u, 4, 0x41u);
        EXPECT_SEQ(m, 0x11u, 4, 0x41u);
        EXPECT_ABSENT(m, 0x12u, 4);
        EXPECT_ABSENT(m, 0x51u, 4);
        bp_cmap_free(m);
    }
    printf("   50000 array elements past hi: parse %.2f ms, input %zu bytes\n",
           (t1 - t0) / 1e6, b.n);
    sb_free(&b);

    /* Total destination pool cap: 4096 entries of 256 units fill 1048576
     * units exactly; the next entry stops collection. */
    memset(&b, 0, sizeof b);
    sb_reserve(&b, 4097u * 1060u + 64u);
    sb_puts(&b, "beginbfchar\n");
    for (unsigned i = 0; i < 4097; i++) {
        sb_printf(&b, "<%04X> <", i);
        sb_add(&b, dsthex, 1024);
        sb_puts(&b, ">\n");
    }
    sb_puts(&b, "endbfchar\n");
    t0 = ns_now();
    m = parse_buf(&b);
    t1 = ns_now();
    CHECK(m != NULL);
    if (m) {
        uint32_t out[256];
        for (unsigned code = 0; code <= 4095; code += 4095) {
            size_t got = bp_cmap_sequence(m, code, 2, out, 256);
            CHECK(got == 256);
            CHECK(out[0] == 0x41u);
            CHECK(out[255] == 0x41u);
            CHECK(bp_cmap_lookup(m, code, 2) == 0x41u);
        }
        uint32_t small[8];
        CHECK(bp_cmap_sequence(m, 0u, 2, small, 8) == 8);
        CHECK(bp_cmap_sequence(m, 4095u, 2, out, 255) == 255);
        EXPECT_ABSENT(m, 4096u, 2);
        bp_cmap_free(m);
    }
    printf("   destination pool cap (4.3 MB input): parse %.2f ms, input %zu bytes\n",
           (t1 - t0) / 1e6, b.n);
    sb_free(&b);

    /* Deep literal nesting is iterative and overflow is drained. */
    {
        const size_t depth = 50000;
        char *nest = malloc(2 * depth + 4);
        CHECK(nest != NULL);
        if (nest) {
            size_t p = 0;
            nest[p++] = '(';
            for (size_t i = 0; i < depth; i++) nest[p++] = '(';
            nest[p++] = 'A';
            for (size_t i = 0; i < depth; i++) nest[p++] = ')';
            nest[p++] = ')';
            sbuf nb = {0};
            sb_puts(&nb, "beginbfchar\n<01> ");
            sb_add(&nb, nest, p);
            sb_puts(&nb, "\nendbfchar\n");
            double a = ns_now();
            bp_cmap *deep = parse_buf(&nb);
            double c = ns_now();
            CHECK(deep == NULL);
            printf("   50000-deep nested literal: rejected in %.2f ms\n", (c - a) / 1e6);
            bp_cmap_free(deep);
            sb_free(&nb);
            free(nest);
        }
    }
}

static void test_prefixes_and_fuzz(int quick) {
    section("truncated prefixes and deterministic fuzz");
    const char *sample =
        "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n"
        "4 beginbfchar\n<01> <0041>\n<02> <006600660069>\n<0003> <D83DDE00>\n(AB) (CD)\nendbfchar\n"
        "2 beginbfrange\n<0010> <0012> <0061>\n<0020> <0021> [<0041> <0062>]\nendbfrange\n";
    size_t slen = strlen(sample);
    for (size_t len = 1; len <= slen; len++) {
        bp_cmap *m = bp_cmap_parse((const uint8_t *)sample, len);
        if (m) {
            uint32_t out[8];
            (void)bp_cmap_lookup(m, 0x01u, 1);
            (void)bp_cmap_lookup(m, 0x0010u, 2);
            (void)bp_cmap_sequence(m, 0x02u, 1, out, 8);
            (void)bp_cmap_sequence(m, 0x0020u, 2, out, 8);
        }
        bp_cmap_free(m);
    }
    CHECK(1);

    const char alpha[] = "0123456789ABCDEFabcdef<>[]()/% \n\r\t\\{}";
    const size_t alen = sizeof alpha - 1;
    uint32_t rng = 0xC0FFEE01u;
    int iters = quick ? 300 : 1500;
    char buf[300];
    for (int it = 0; it < iters; it++) {
        rng = rng * 1664525u + 1013904223u;
        size_t len = rng % sizeof buf;
        for (size_t i = 0; i < len; i++) {
            rng = rng * 1664525u + 1013904223u;
            if ((rng & 3u) != 0) buf[i] = alpha[(rng >> 8) % alen];
            else buf[i] = (char)(rng >> 16);
        }
        bp_cmap *m = bp_cmap_parse((const uint8_t *)buf, len);
        if (m) {
            uint32_t out[8];
            for (int k = 0; k < 3; k++) {
                rng = rng * 1664525u + 1013904223u;
                int nb = 1 + (int)((rng >> 4) % 4u);
                (void)bp_cmap_lookup(m, rng, nb);
                (void)bp_cmap_sequence(m, rng >> 3, nb, out, 8);
            }
        }
        bp_cmap_free(m);
    }

    /* Mutate the valid sample: byte replacements and truncations. */
    char mut[512];
    int miters = quick ? 200 : 800;
    for (int it = 0; it < miters; it++) {
        uint32_t r = (uint32_t)it * 2654435761u + 17u;
        memcpy(mut, sample, slen);
        size_t len = slen;
        if ((it & 3) == 0) {
            r = r * 1664525u + 1013904223u;
            len = (r >> 8) % slen;
            if (len == 0) len = 1;
        }
        int flips = 1 + (int)(r % 7u);
        for (int f = 0; f < flips && len > 0; f++) {
            r = r * 1664525u + 1013904223u;
            size_t pos = (r >> 8) % len;
            mut[pos] = ((r & 1u) != 0) ? alpha[(r >> 12) % alen] : (char)(r >> 20);
        }
        bp_cmap *m = bp_cmap_parse((const uint8_t *)mut, len);
        if (m) {
            uint32_t out[8];
            (void)bp_cmap_lookup(m, 0x01u, 1);
            (void)bp_cmap_lookup(m, 0x0020u, 2);
            (void)bp_cmap_sequence(m, 0x02u, 1, out, 8);
        }
        bp_cmap_free(m);
    }
    CHECK(1);
}

/* ---------------------------------------------------------- benchmarks ---- */

typedef struct {
    uint32_t code;
    uint32_t value;
} bp_ref;

static int ref_cmp(const void *pa, const void *pb) {
    const bp_ref *a = pa, *b = pb;
    return a->code < b->code ? -1 : a->code > b->code ? 1 : 0;
}

/* Binary search over sorted point entries, like the pre-index implementation
 * (but without the nbytes grouping, which the benchmark maps do not need). */
static uint32_t __attribute__((noinline)) ref_lookup(const bp_ref *refs, size_t n, uint32_t code) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (refs[mid].code <= code) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return 0;
    const bp_ref *r = &refs[lo - 1];
    return r->code == code ? r->value : 0;
}

static uint32_t dense_val(uint32_t c) {
    return c < 0xD800u ? c : c - 0xD800u;
}

static void bench_dense_2byte(int quick) {
    sbuf b = {0};
    sb_reserve(&b, 65536u * 14u + 64u);
    sb_puts(&b, "65536 beginbfchar\n");
    for (uint32_t c = 0; c < 65536; c++)
        sb_printf(&b, "<%04X> <%04X>\n", (unsigned)c, (unsigned)dense_val(c));
    sb_puts(&b, "endbfchar\n");

    double t0 = ns_now();
    bp_cmap *m = parse_buf(&b);
    double t1 = ns_now();
    CHECK(m != NULL);
    if (!m) { sb_free(&b); return; }

    size_t bad = 0;
    for (uint32_t c = 0; c < 65536; c++) {
        uint32_t v = 0;
        size_t got = bp_cmap_sequence(m, c, 2, &v, 1);
        if (got != 1 || v != dense_val(c) || bp_cmap_lookup(m, c, 2) != dense_val(c)) bad++;
    }
    CHECK(bad == 0);
    printf("   parse dense 2-byte map (65536 bfchar, %zu bytes): %.2f ms\n",
           b.n, (t1 - t0) / 1e6);
    sb_free(&b);

    bp_ref *refs = malloc(65536u * sizeof *refs);
    CHECK(refs != NULL);
    if (refs) {
        for (uint32_t c = 0; c < 65536; c++) { refs[c].code = c; refs[c].value = dense_val(c); }
        size_t iters = quick ? 200000 : 2000000;
        volatile uint32_t sink_new = 0, sink_old = 0;
        uint32_t s;
        double a = ns_now();
        s = 0x12345678u;
        for (size_t i = 0; i < iters; i++) {
            s = s * 1664525u + 1013904223u;
            sink_new += bp_cmap_lookup(m, (s >> 16) & 0xFFFFu, 2);
        }
        double c = ns_now();
        s = 0x12345678u;
        for (size_t i = 0; i < iters; i++) {
            s = s * 1664525u + 1013904223u;
            sink_old += ref_lookup(refs, 65536, (s >> 16) & 0xFFFFu);
        }
        double d = ns_now();
        CHECK(sink_new == sink_old);
        double nn = (c - a) / (double)iters, no = (d - c) / (double)iters;
        printf("   dense 2-byte lookup: indexed %.2f ns (%.1f M/s), binary %.2f ns, speedup %.1fx\n",
               nn, 1000.0 / nn, no, no / nn);
        free(refs);
    }
    bp_cmap_free(m);
}

static void bench_dense_1byte(int quick) {
    sbuf b = {0};
    sb_puts(&b, "256 beginbfchar\n");
    for (uint32_t c = 0; c < 256; c++)
        sb_printf(&b, "<%02X> <%04X>\n", (unsigned)c, (unsigned)(0x100u + c));
    sb_puts(&b, "endbfchar\n");
    bp_cmap *m = parse_buf(&b);
    CHECK(m != NULL);
    if (!m) { sb_free(&b); return; }
    sb_free(&b);

    size_t bad = 0;
    for (uint32_t c = 0; c < 256; c++) {
        uint32_t v = 0;
        size_t got = bp_cmap_sequence(m, c, 1, &v, 1);
        if (got != 1 || v != 0x100u + c || bp_cmap_lookup(m, c, 1) != 0x100u + c) bad++;
    }
    CHECK(bad == 0);

    bp_ref refs[256];
    for (uint32_t c = 0; c < 256; c++) { refs[c].code = c; refs[c].value = 0x100u + c; }
    size_t iters = quick ? 200000 : 2000000;
    volatile uint32_t sink_new = 0, sink_old = 0;
    uint32_t s = 0x9E3779B9u;
    double a = ns_now();
    for (size_t i = 0; i < iters; i++) {
        s = s * 1664525u + 1013904223u;
        sink_new += bp_cmap_lookup(m, (s >> 16) & 0xFFu, 1);
    }
    double c = ns_now();
    s = 0x9E3779B9u;
    for (size_t i = 0; i < iters; i++) {
        s = s * 1664525u + 1013904223u;
        sink_old += ref_lookup(refs, 256, (s >> 16) & 0xFFu);
    }
    double d = ns_now();
    CHECK(sink_new == sink_old);
    double nn = (c - a) / (double)iters, no = (d - c) / (double)iters;
    printf("   dense 1-byte lookup: indexed %.2f ns (%.1f M/s), binary %.2f ns, speedup %.1fx\n",
           nn, 1000.0 / nn, no, no / nn);
    bp_cmap_free(m);
}

static void bench_sparse_2byte(int quick) {
    const size_t nrefs = 4096;
    bp_ref *refs = malloc(nrefs * sizeof *refs);
    uint32_t *expect = malloc(65536u * sizeof *expect);
    uint8_t *present = calloc(65536u, 1);
    CHECK(refs && expect && present);
    if (!refs || !expect || !present) {
        free(refs); free(expect); free(present);
        return;
    }
    sbuf b = {0};
    sb_reserve(&b, nrefs * 14u + 64u);
    sb_puts(&b, "4096 beginbfchar\n");
    for (size_t i = 0; i < nrefs; i++) {
        uint32_t code = ((uint32_t)i * 40503u + 17u) & 0xFFFFu;
        uint32_t val = 0x2000u + (uint32_t)i;
        sb_printf(&b, "<%04X> <%04X>\n", (unsigned)code, (unsigned)val);
        refs[i].code = code;
        refs[i].value = val;
        expect[code] = val;
        present[code] = 1;
    }
    sb_puts(&b, "endbfchar\n");
    double t0 = ns_now();
    bp_cmap *m = parse_buf(&b);
    double t1 = ns_now();
    CHECK(m != NULL);
    if (!m) { sb_free(&b); free(refs); free(expect); free(present); return; }
    qsort(refs, nrefs, sizeof *refs, ref_cmp);

    size_t bad = 0;
    for (uint32_t c = 0; c < 65536; c++) {
        uint32_t first = bp_cmap_lookup(m, c, 2);
        uint32_t v = 0;
        size_t got = bp_cmap_sequence(m, c, 2, &v, 1);
        if (present[c]) {
            if (first != expect[c] || got != 1 || v != expect[c]) bad++;
        } else if (first != 0 || got != 0) {
            bad++;
        }
    }
    CHECK(bad == 0);
    printf("   parse sparse 2-byte map (4096 bfchar, %zu bytes): %.2f ms\n",
           b.n, (t1 - t0) / 1e6);
    sb_free(&b);
    free(expect);
    free(present);

    size_t iters = quick ? 200000 : 2000000;
    volatile uint32_t sink_new = 0, sink_old = 0;
    uint32_t s = 0xDEADBEEFu;
    double a = ns_now();
    for (size_t i = 0; i < iters; i++) {
        s = s * 1664525u + 1013904223u;
        uint32_t code = (i & 1u) ? refs[(s >> 8) & (nrefs - 1)].code : ((s >> 16) & 0xFFFFu);
        sink_new += bp_cmap_lookup(m, code, 2);
    }
    double c = ns_now();
    s = 0xDEADBEEFu;
    for (size_t i = 0; i < iters; i++) {
        s = s * 1664525u + 1013904223u;
        uint32_t code = (i & 1u) ? refs[(s >> 8) & (nrefs - 1)].code : ((s >> 16) & 0xFFFFu);
        sink_old += ref_lookup(refs, nrefs, code);
    }
    double d = ns_now();
    CHECK(sink_new == sink_old);
    double nn = (c - a) / (double)iters, no = (d - c) / (double)iters;
    printf("   sparse 2-byte lookup (50%% present): indexed %.2f ns (%.1f M/s), binary %.2f ns, speedup %.1fx\n",
           nn, 1000.0 / nn, no, no / nn);
    free(refs);
    bp_cmap_free(m);
}

static void bench_ligature_sequence(int quick) {
    const size_t nrefs = 4096;
    bp_ref *refs = malloc(nrefs * sizeof *refs);
    CHECK(refs != NULL);
    if (!refs) return;
    sbuf b = {0};
    sb_reserve(&b, nrefs * 32u + 64u);
    sb_puts(&b, "4096 beginbfchar\n");
    for (size_t i = 0; i < nrefs; i++) {
        uint32_t code = ((uint32_t)i * 40503u + 17u) & 0xFFFFu;
        sb_printf(&b, "<%04X> <006600660069>\n", (unsigned)code);
        refs[i].code = code;
        refs[i].value = 0x66u;
    }
    sb_puts(&b, "endbfchar\n");
    double t0 = ns_now();
    bp_cmap *m = parse_buf(&b);
    double t1 = ns_now();
    CHECK(m != NULL);
    if (!m) { sb_free(&b); free(refs); return; }
    qsort(refs, nrefs, sizeof *refs, ref_cmp);
    sb_free(&b);

    size_t bad = 0;
    for (size_t i = 0; i < nrefs; i++) {
        uint32_t code = ((uint32_t)i * 40503u + 17u) & 0xFFFFu;
        uint32_t out[8] = {0};
        size_t got = bp_cmap_sequence(m, code, 2, out, 8);
        if (got != 3 || out[0] != 0x66u || out[1] != 0x66u || out[2] != 0x69u) bad++;
        if (bp_cmap_lookup(m, code, 2) != 0x66u) bad++;
    }
    CHECK(bad == 0);
    printf("   parse ligature map (4096 bfchar, 3-scalar destinations): %.2f ms\n",
           (t1 - t0) / 1e6);

    size_t iters = quick ? 200000 : 1000000;
    volatile uint64_t sink_seq = 0, sink_lkp = 0;
    uint32_t s = 0x5EED1234u;
    double a = ns_now();
    uint32_t out[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (size_t i = 0; i < iters; i++) {
        s = s * 1664525u + 1013904223u;
        uint32_t code = (i & 1u) ? refs[(s >> 8) & (nrefs - 1)].code : ((s >> 16) & 0xFFFFu);
        size_t got = bp_cmap_sequence(m, code, 2, out, 8);
        sink_seq += (uint64_t)got + ((uint64_t)out[0] << 16) + ((uint64_t)out[1] << 32) +
                    ((uint64_t)out[2] << 48);
    }
    double c = ns_now();
    s = 0x5EED1234u;
    for (size_t i = 0; i < iters; i++) {
        s = s * 1664525u + 1013904223u;
        uint32_t code = (i & 1u) ? refs[(s >> 8) & (nrefs - 1)].code : ((s >> 16) & 0xFFFFu);
        sink_lkp += bp_cmap_lookup(m, code, 2);
    }
    double d = ns_now();
    double ns_seq = (c - a) / (double)iters, ns_lkp = (d - c) / (double)iters;
    printf("   ligature sequence (3 scalars): sequence %.2f ns (%.1f M/s), lookup %.2f ns\n",
           ns_seq, 1000.0 / ns_seq, ns_lkp);
    CHECK(sink_seq != 0 && sink_lkp != 0);
    free(refs);
    bp_cmap_free(m);
}

static void benchmarks(int quick) {
    section("measurements (lookup and parse; approximate wall clock)");
    bench_dense_2byte(quick);
    bench_dense_1byte(quick);
    bench_sparse_2byte(quick);
    bench_ligature_sequence(quick);
}

#if defined(__unix__) || defined(__APPLE__)
static long peak_rss(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return -1;
    return ru.ru_maxrss;
}
#endif

int main(int argc, char **argv) {
    int quick = argc > 1 && strcmp(argv[1], "--quick") == 0;
    printf("bp_cmap tests: caps = 131072 statements, 1048576 dst units, 512-byte tokens, "
           "%u scalars/mapping\n", BP_CMAP_MAX_SCALARS);

    test_args_and_malformed();
    test_syntax();
    test_bfchar_sequences();
    test_destination_limits();
    test_bfrange();
    test_bfrange_arrays();
    test_overrides_and_nbytes();
    test_padded_lookup();
    test_index_scans();
    test_bounded_work(quick);
    test_prefixes_and_fuzz(quick);
    benchmarks(quick);

#if defined(__unix__) || defined(__APPLE__)
    long rss = peak_rss();
    if (rss > 0) {
#if defined(__linux__)
        printf("peak RSS: %ld KiB\n", rss);
#else
        printf("peak RSS: %ld bytes\n", rss);
#endif
    }
#endif

    printf("%s: %zu checks, %d failure%s\n", g_fail ? "FAILED" : "PASSED", g_checks, g_fail,
           g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
