/* SPDX-License-Identifier: AGPL-3.0-only */
/* Unit tests for src/bp_font.c: the decoder shared by painting and text
 * extraction, fallback Unicode, multi-character ToUnicode extraction, custom
 * CID CMaps, CIDFontType0 FontFile3 glyph selection by CID, and vertical
 * writing (/WMode 1, /W2, /DW2 and the position vector).
 *
 * Build against the engine library (from the repository root):
 *   cc -std=c11 -O2 -Iinclude -Isrc -Ithird_party tests/font.c \
 *      build/libkret_pdf_engine.a -lz -lm -lpthread -o .tmp/font_test
 *   .tmp/font_test [path/to/cff.otf]
 * The vertical drawing check needs a CFF OpenType font (the first existing
 * of CFF_OTF, /usr/share/fonts/gsfonts/NimbusSans-Regular.otf,
 * /usr/share/fonts/opentype/urw-base35/NimbusSans-Regular.otf, ...); when
 * none is found that part prints SKIP and the other checks still run.
 * Exit status is 0 only when every executed check passes. */
#define _POSIX_C_SOURCE 200809L

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bp_font.h"
#include "bp_widths.h"
#include "bp_cidmap.h"
#include "bp_encoding.h"
#include "bp_embedded.h"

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
        if (!(cond)) { FAILF("%s", #cond); return; }                                     \
    } while (0)

#define CHECK_STR(got, want)                                                             \
    do {                                                                                 \
        g_checks++;                                                                      \
        if (strcmp((got), (want)) != 0) {                                                \
            FAILF("got \"%s\", expected \"%s\"", (got), (want));                         \
            return;                                                                      \
        }                                                                                \
    } while (0)

#define CHECK_NEAR(got, want)                                                            \
    do {                                                                                 \
        g_checks++;                                                                      \
        double g_ = (got), w_ = (want);                                                  \
        if (fabs(g_ - w_) > 1e-9) {                                                      \
            FAILF("%s = %.6f, expected %.6f", #got, g_, w_);                             \
            return;                                                                      \
        }                                                                                \
    } while (0)

/* ==================== in-memory PDF builder ==================== */

typedef struct {
    uint8_t *p;
    size_t n, cap;
} buf;

static void bput(buf *b, const void *d, size_t n) {
    if (b->n + n > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 1024;
        while (c < b->n + n) c *= 2;
        uint8_t *np = realloc(b->p, c);
        if (!np) { perror("realloc"); exit(2); }
        b->p = np;
        b->cap = c;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}

static void bstr(buf *b, const char *s) { bput(b, s, strlen(s)); }

static void bfmt(buf *b, const char *fmt, ...) {
    char t[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof t) { fprintf(stderr, "test format too long\n"); exit(2); }
    bput(b, t, (size_t)n);
}

typedef struct {
    buf o[16];
    int n;
} pdf_t;

static int obj(pdf_t *p) {
    if (p->n >= 15) { fprintf(stderr, "too many objects\n"); exit(2); }
    memset(&p->o[p->n], 0, sizeof p->o[p->n]);
    return ++p->n;
}

static buf *objp(pdf_t *p, int num) { return &p->o[num - 1]; }

static void put_stream(pdf_t *p, int num, const void *data, size_t len) {
    buf *b = objp(p, num);
    bfmt(b, "<< /Length %zu >>\nstream\n", len);
    bput(b, data, len);
    bstr(b, "\nendstream");
}

/* Emits the PDF. The caller keeps the returned buffer alive while the doc is
 * open and frees it with free(). */
static buf emit_pdf(pdf_t *p) {
    buf out = {0};
    bstr(&out, "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n");
    size_t off[16] = {0};
    for (int i = 1; i <= p->n; i++) {
        off[i] = out.n;
        bfmt(&out, "%d 0 obj\n", i);
        bput(&out, objp(p, i)->p, objp(p, i)->n);
        bstr(&out, "\nendobj\n");
    }
    size_t xref = out.n;
    bfmt(&out, "xref\n0 %d\n0000000000 65535 f \n", p->n + 1);
    for (int i = 1; i <= p->n; i++) bfmt(&out, "%010zu 00000 n \n", off[i]);
    bfmt(&out, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", p->n + 1, xref);
    return out;
}

static void pdf_free(pdf_t *p) {
    for (int i = 0; i < 16; i++) free(p->o[i].p);
    memset(p, 0, sizeof *p);
}

#define CONTENT_TEXT "BT /F1 12 Tf 10 20 Td (x) Tj ET\n"

/* Simple Type1 font PDF: objects 1 catalog, 2 pages, 3 page, 4 font,
 * 5 ToUnicode stream (bf or null), 6 content. */
static void simple_pdf(pdf_t *p, const char *encoding_entry, const char *bf, const uint8_t *content,
                       size_t clen) {
    obj(p); obj(p); obj(p); obj(p); int tu = obj(p); int cont = obj(p);
    bstr(objp(p, 1), "<< /Type /Catalog /Pages 2 0 R >>");
    bstr(objp(p, 2), "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    bstr(objp(p, 3), "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] "
                     "/Resources << /Font << /F1 4 0 R >> >> /Contents 6 0 R >>");
    bfmt(objp(p, 4), "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica %s%s >>", encoding_entry,
         bf ? " /ToUnicode 5 0 R" : "");
    if (bf) put_stream(p, tu, bf, strlen(bf));
    else bstr(objp(p, tu), "null");
    put_stream(p, cont, content, clen);
}

/* Embedded simple Type1 font PDF without /ToUnicode: 1 catalog, 2 pages,
 * 3 page, 4 font, 5 FontDescriptor, 6 font program, 7 content.  The program
 * key is /FontFile (Type 1 PFA/PFB) or /FontFile3 (Type1C). */
static void embedded_pdf(pdf_t *p, const char *prog_key, const char *bf, const char *encoding_entry,
                         const uint8_t *prog, size_t plen, const uint8_t *content, size_t clen) {
    obj(p); obj(p); obj(p); obj(p); obj(p); int file = obj(p); int cont = obj(p);
    bstr(objp(p, 1), "<< /Type /Catalog /Pages 2 0 R >>");
    bstr(objp(p, 2), "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    bstr(objp(p, 3), "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] "
                     "/Resources << /Font << /F1 4 0 R >> >> /Contents 7 0 R >>");
    bfmt(objp(p, 4), "<< /Type /Font /Subtype /Type1 /BaseFont /%s /FontDescriptor 5 0 R %s>>",
         bf, encoding_entry ? encoding_entry : "");
    bfmt(objp(p, 5),
         "<< /Type /FontDescriptor /FontName /%s /Flags 4 /FontBBox [-500 -500 1500 1500] "
         "/ItalicAngle 0 /Ascent 900 /Descent -300 /CapHeight 700 /StemV 80 /%s 6 0 R >>",
         bf, prog_key);
    buf *f = objp(p, file);
    bfmt(f, "<< /Length %zu%s >>\nstream\n", plen,
         !strcmp(prog_key, "FontFile3") ? " /Subtype /Type1C" : "");
    bput(f, prog, plen);
    bstr(f, "\nendstream");
    put_stream(p, cont, content, clen);
}

/* Composite font PDF: 1 catalog, 2 pages, 3 page, 4 Type0 font, 5 descendant
 * CIDFont, 6 descriptor, 7 embedded program (prog_key or null), 8 custom CMap
 * stream (cmap or null), 9 ToUnicode stream (bf or null), 10 content. */
static void cid_pdf(pdf_t *p, const char *subtype, const char *enc_entry, const char *cid_extra,
                    const uint8_t *prog, size_t prog_len, const char *prog_key, const char *bf,
                    const uint8_t *cmap, size_t cmap_len, const uint8_t *content, size_t clen) {
    obj(p); obj(p); obj(p); obj(p); obj(p); obj(p); int file = obj(p); int cm = obj(p);
    int tu = obj(p); int cont = obj(p);
    bstr(objp(p, 1), "<< /Type /Catalog /Pages 2 0 R >>");
    bstr(objp(p, 2), "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    bstr(objp(p, 3), "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] "
                     "/Resources << /Font << /F1 4 0 R >> >> /Contents 10 0 R >>");
    buf *d = objp(p, 6);
    bstr(d, "<< /Type /FontDescriptor /FontName /Test /Flags 32 /FontBBox [-500 -500 1500 1500] "
            "/ItalicAngle 0 /Ascent 900 /Descent -300 /CapHeight 700 /StemV 80");
    if (prog && prog_len && prog_key && file == 7) {
        bfmt(d, " /%s 7 0 R", prog_key);
        put_stream(p, file, prog, prog_len);
    } else {
        bstr(objp(p, file), "null");
    }
    bstr(d, " >>");
    bfmt(objp(p, 5),
         "<< /Type /Font /Subtype /%s /BaseFont /Test "
         "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
         "/FontDescriptor 6 0 R /DW 1000%s >>",
         subtype, cid_extra ? cid_extra : "");
    bfmt(objp(p, 4), "<< /Type /Font /Subtype /Type0 /BaseFont /Test %s /DescendantFonts [5 0 R]%s >>",
         enc_entry, bf ? " /ToUnicode 9 0 R" : "");
    if (cmap && cmap_len) put_stream(p, cm, cmap, cmap_len);
    else bstr(objp(p, cm), "null");
    if (bf) put_stream(p, tu, bf, strlen(bf));
    else bstr(objp(p, tu), "null");
    put_stream(p, cont, content, clen);
}

/* Type0 CIDFontType0 PDF with the given /CIDSystemInfo Registry and
 * Ordering, Identity-H, no embedded program and optional ToUnicode. */
static void cid_collection_pdf(pdf_t *p, const char *registry, const char *ordering,
                               const char *bf, const uint8_t *content, size_t clen) {
    obj(p); obj(p); obj(p); obj(p); obj(p); obj(p); int tu = obj(p); int cont = obj(p);
    bstr(objp(p, 1), "<< /Type /Catalog /Pages 2 0 R >>");
    bstr(objp(p, 2), "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    bstr(objp(p, 3), "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] "
                     "/Resources << /Font << /F1 4 0 R >> >> /Contents 8 0 R >>");
    bfmt(objp(p, 4), "<< /Type /Font /Subtype /Type0 /BaseFont /Test /Encoding /Identity-H "
                     "/DescendantFonts [5 0 R]%s >>", bf ? " /ToUnicode 7 0 R" : "");
    bfmt(objp(p, 5),
         "<< /Type /Font /Subtype /CIDFontType0 /BaseFont /Test "
         "/CIDSystemInfo << /Registry (%s) /Ordering (%s) /Supplement 5 >> "
         "/FontDescriptor 6 0 R /DW 1000 >>",
         registry, ordering);
    bstr(objp(p, 6), "<< /Type /FontDescriptor /FontName /Test /Flags 32 "
                     "/FontBBox [-500 -500 1500 1500] /ItalicAngle 0 /Ascent 900 "
                     "/Descent -300 /CapHeight 700 /StemV 80 >>");
    if (bf) put_stream(p, tu, bf, strlen(bf));
    else bstr(objp(p, tu), "null");
    put_stream(p, cont, content, clen);
}

/* ==================== document / font / canvas helpers ==================== */

typedef struct {
    bp_doc *doc;
    bp_arena arena;
    bp_val *f1;
} opened;

static int open_font(opened *o, const buf *pdf) {
    memset(o, 0, sizeof *o);
    char err[256] = {0};
    o->doc = bp_open_memory(pdf->p, pdf->n, err, sizeof err);
    if (!o->doc) { FAILF("bp_open_memory: %s", err); return -1; }
    bp_arena_init(&o->arena, 0);
    bp_page_resolved page;
    if (bp_resolve_page(o->doc, &o->arena, 0, &page) != 0) {
        FAILF("bp_resolve_page failed");
        return -1;
    }
    bp_val *fonts = bp_dict_get_resolved(o->doc, &o->arena, page.resources, "Font");
    o->f1 = bp_dict_get_resolved(o->doc, &o->arena, fonts, "F1");
    if (!o->f1) { FAILF("no /F1 font in page resources"); return -1; }
    return 0;
}

static void close_font(opened *o) {
    bp_arena_free(&o->arena);
    if (o->doc) bp_close(o->doc);
    o->doc = NULL;
}

/* Runs the extraction path. Returns the byte count written, or (size_t)-1 if
 * the font could not be read. */
static size_t extract(opened *o, const uint8_t *bytes, size_t len, double size, double tc,
                      double tw, char *out, size_t cap, double *adv) {
    bp_pdf_font *f = bp_pdf_font_get(o->doc, &o->arena, o->f1, false);
    if (!f) return (size_t)-1;
    return bp_font_run(f, bytes, len, size, tc, tw, NULL, out, cap, adv);
}

typedef struct {
    bp_surface s;
    float *px;
    int w, h;
} canvas;

static canvas *canvas_new(int w, int h) {
    canvas *c = calloc(1, sizeof *c);
    if (!c) exit(2);
    c->px = calloc((size_t)w * (size_t)h * 4, sizeof(float));
    if (!c->px) exit(2);
    c->w = w;
    c->h = h;
    c->s.w = w;
    c->s.h = h;
    c->s.rgba = c->px;
    return c;
}

static void canvas_free(canvas *c) {
    if (!c) return;
    free(c->px);
    free(c);
}

/* Ink bbox of a transparent-start canvas: pixels whose alpha is not zero.
 * Returns the number of inked pixels. */
static int canvas_ink(const canvas *c, int *x0, int *y0, int *x1, int *y1) {
    int xmin = c->w, ymin = c->h, xmax = -1, ymax = -1, n = 0;
    for (int y = 0; y < c->h; y++)
        for (int x = 0; x < c->w; x++)
            if (c->px[((size_t)y * (size_t)c->w + (size_t)x) * 4 + 3] > 0.01f) {
                n++;
                if (x < xmin) xmin = x;
                if (x > xmax) xmax = x;
                if (y < ymin) ymin = y;
                if (y > ymax) ymax = y;
            }
    *x0 = xmin; *y0 = ymin; *x1 = xmax; *y1 = ymax;
    return n;
}

/* ==================== tests ==================== */

static const char SIMPLE_BF[] =
    "/CIDInit /ProcSet findresource begin\n"
    "12 dict begin\n"
    "begincmap\n"
    "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
    "/CMapName /FontTest-UCS def\n"
    "/CMapType 2 def\n"
    "1 begincodespacerange\n"
    "<00> <FF>\n"
    "endcodespacerange\n"
    "7 beginbfchar\n"
    "<01> <00660069>\n"
    "<02> <004100420043004400450046>\n"
    "<03> <D83DDE00>\n"
    "<04> <D800>\n"
    "<05> <0000>\n"
    "<06> <00410043>\n"
    "<07> <DC00>\n"
    "endbfchar\n"
    "1 beginbfrange\n"
    "<10> <12> <00660069>\n"
    "endbfrange\n"
    "endcmap\n"
    "CMapName currentdict /CMap defineresource pop\n"
    "end\n"
    "end\n";

/* Simple font, no ToUnicode: Unicode comes from /Encoding and /Differences. */
static void test_simple_fallback(void) {
    static const uint8_t content[] = CONTENT_TEXT;
    {
        pdf_t p = {0};
        simple_pdf(&p, "/Encoding /WinAnsiEncoding", NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            bp_pdf_font *f = bp_pdf_font_get(o.doc, &o.arena, o.f1, false);
            CHECK(f && !bp_font_vertical(f));
            static const uint8_t bytes[] = {0x63, 0x61, 0x66, 0xE9, 0x20, 0x80, 0x01};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == 12);
            /* WinAnsi: eacute, Euro; the undefined control code is U+FFFD. */
            CHECK_STR(out, "caf\xC3\xA9 \xE2\x82\xAC\xEF\xBF\xBD");
            /* No /Widths: the half-em guess (6 per code at size 12). */
            CHECK_NEAR(adv, 7 * 6.0);
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    {
        pdf_t p = {0};
        simple_pdf(&p,
                   "/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding "
                   "/Differences [1 /fi /Euro /Aacute] >>",
                   NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x01, 0x02, 0x03, 0x41};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == 8);
            CHECK_STR(out, "fi\xE2\x82\xAC\xC3\x81" "A");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    {
        /* Ligature glyph names become all of their letters, not U+FB00..FB04:
         * both the AGL names (/fi, /ffi) and the TeX-style names (/f_i). */
        pdf_t p = {0};
        simple_pdf(&p,
                   "/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding "
                   "/Differences [1 /fi /fl /ff /ffi /ffl /f_i /f_f_i] >>",
                   NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x41};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == strlen("fiflffffifl" "fifffi" "A"));
            CHECK_STR(out, "fi" "fl" "ff" "ffi" "ffl" "fi" "ffi" "A");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    {
        /* MacRomanEncoding's fi/fl bytes hold U+FB01/U+FB02; without
         * ToUnicode they extract as the two letters, as viewers do. */
        pdf_t p = {0};
        simple_pdf(&p, "/Encoding /MacRomanEncoding", NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0xDE, 0xDF, 0x83};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK_STR(out, "fifl\xC3\x89");
            CHECK(n == strlen(out));
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
}

/* Real simple-font subsets sometimes write `/Differences [32 /.notdef]` over
 * WinAnsiEncoding: code 32 still advances the space width, but the encoding
 * names no glyph. Extraction treats exactly that explicit `.notdef` at code 32
 * as a space, while ToUnicode mappings keep precedence, other unknown codes
 * stay U+FFFD, and `.notdef` at any other code is not turned into text. */
static void test_notdef_space_fallback(void) {
    static const uint8_t content[] = CONTENT_TEXT;
    static const char notdef32[] =
        "/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding "
        "/Differences [32 /.notdef] >>";
    static const char unknown32[] =
        "/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding "
        "/Differences [32 /C0123 160 /.notdef] >>";
    static const char tu_space[] =
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\n"
        "begincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /FontTest-NotdefSpace def\n"
        "/CMapType 2 def\n"
        "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
        "1 beginbfchar\n<20> <0058>\nendbfchar\n"
        "endcmap\n"
        "CMapName currentdict /CMap defineresource pop\n"
        "end\n"
        "end\n";
    static const char tu_other[] =
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\n"
        "begincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /FontTest-NotdefSpaceOther def\n"
        "/CMapType 2 def\n"
        "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
        "1 beginbfchar\n<41> <0059>\nendbfchar\n"
        "endcmap\n"
        "CMapName currentdict /CMap defineresource pop\n"
        "end\n"
        "end\n";
    {
        /* Code 32 becomes a space; the undefined control code and WinAnsi's
         * Euro are otherwise unchanged. */
        pdf_t p = {0};
        simple_pdf(&p, notdef32, NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x41, 0x20, 0x42, 0x01, 0x80};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == strlen("A B\xEF\xBF\xBD\xE2\x82\xAC"));
            CHECK_STR(out, "A B\xEF\xBF\xBD\xE2\x82\xAC");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    {
        /* An unknown code 32 name remains U+FFFD, and `.notdef` at code 160 is
         * not a space: only code 32 has the word-space meaning. */
        pdf_t p = {0};
        simple_pdf(&p, unknown32, NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x20, 0xA0};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == 6);
            CHECK_STR(out, "\xEF\xBF\xBD\xEF\xBF\xBD");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    {
        /* ToUnicode mapping for code 32 wins over the `.notdef` fallback. */
        pdf_t p = {0};
        simple_pdf(&p, notdef32, tu_space, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x41, 0x20, 0x42};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == 3);
            CHECK_STR(out, "AXB");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    {
        /* A ToUnicode CMap that maps other codes leaves 32 to the fallback. */
        pdf_t p = {0};
        simple_pdf(&p, notdef32, tu_other, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x41, 0x20, 0x42};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == 3);
            CHECK_STR(out, "Y B");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
}

static const char VALUE_BF[] =
    "/CIDInit /ProcSet findresource begin\n"
    "12 dict begin\n"
    "begincmap\n"
    "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n"
    "20 beginbfchar\n"
    "<41> <0058>\n"
    "<0042> <0059>\n"
    "<00000043> <005A>\n"
    "<44> <0056>\n"
    "<0044> <0057>\n"
    "<0045> <0055>\n"
    "<0045> <0054>\n"
    "<0046> <0053>\n"
    "<0146> <0072>\n"
    "<0047> <FFFF>\n"
    "<0048> <FDD0>\n"
    "<0049> <D83DDE00>\n"
    "<014A> <0071>\n"
    "<4B> <FB02>\n"
    "<004C> <00660069>\n"
    "<004D> <0051>\n"
    "<4D> <0052>\n"
    "<00004D> <0053>\n"
    "<004E> <0054>\n"
    "<0000004E> <0055>\n"
    "endbfchar\n"
    "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";

/* A simple font reads one-byte codes. Its ToUnicode keys match at that width
 * first; a key padded with leading zero bytes (<0042>, <00000043>) is a
 * fallback only when no exact key exists, so <44> beats a later <0044>. A key
 * whose high byte is nonzero (<0146>) is a different code. Noncharacters and
 * lone surrogates in destinations become U+FFFD; a ToUnicode mapping to a
 * ligature scalar is kept as written, while an unmapped /fi glyph name (or
 * MacRoman fi/fl) expands to its letters for extraction only. */
static void test_cmap_values_and_ligatures(void) {
    pdf_t p = {0};
    simple_pdf(&p, "/Encoding /WinAnsiEncoding", VALUE_BF, NULL, 0);
    buf pdf = emit_pdf(&p);
    opened o;
    if (open_font(&o, &pdf) == 0) {
        char out[128] = {0};
        double adv = 0;
        static const uint8_t bytes[] = {0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
                                        0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E};
        size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
        CHECK_STR(out, "XYZVTS" "\xEF\xBF\xBD\xEF\xBF\xBD" "\xF0\x9F\x98\x80" "J"
                       "\xEF\xAC\x82" "fi" "RU");
        CHECK(n == strlen(out));
        close_font(&o);
    }
    free(pdf.p);
    pdf_free(&p);
}

static const char CID_WIDTH_BF[] =
    "/CIDInit /ProcSet findresource begin\n"
    "12 dict begin\n"
    "begincmap\n"
    "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n"
    "6 beginbfchar\n"
    "<0041> <0058>\n"
    "<42> <0059>\n"
    "<00000043> <005A>\n"
    "<0045> <00660069>\n"
    "<0046> <0051>\n"
    "<46> <0052>\n"
    "endbfchar\n"
    "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";

static const char ONE_BYTE_CMAP[] =
    "/CIDInit /ProcSet findresource begin\n"
    "12 dict begin\n"
    "begincmap\n"
    "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> def\n"
    "/CMapName /FontTest-1 def\n"
    "/CMapType 1 def\n"
    "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
    "2 begincidchar\n<41> 1\n<42> 2\nendcidchar\n"
    "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";

static const char ONE_BYTE_BF[] =
    "/CIDInit /ProcSet findresource begin\n"
    "12 dict begin\n"
    "begincmap\n"
    "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
    "2 beginbfchar\n"
    "<0041> <0058>\n"
    "<42> <0059>\n"
    "endbfchar\n"
    "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";

/* Composite fonts read codes at the width their encoding gives them. A
 * ToUnicode key of another width is a different code and must neither match
 * nor override it, even for a one-byte custom CMap; only simple fonts get the
 * padded-key fallback. Exact multi-scalar destinations still expand. */
static void test_cid_widths_not_conflated(void) {
    static const uint8_t content[] = CONTENT_TEXT;
    {
        /* Custom one-byte CMap: the two-byte <0041> key must not match code
         * 0x41 (no fallback Unicode for a custom CMap, so U+FFFD), while the
         * one-byte <42> key matches code 0x42. */
        pdf_t p = {0};
        cid_pdf(&p, "CIDFontType2", "/Encoding 8 0 R", "/DW 500", NULL, 0, NULL,
                ONE_BYTE_BF, (const uint8_t *)ONE_BYTE_CMAP, strlen(ONE_BYTE_CMAP),
                content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        int ok = open_font(&o, &pdf) == 0;
        CHECK(ok);
        if (ok) {
            char out[32] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x41, 0x42};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK_STR(out, "\xEF\xBF\xBDY");
            CHECK(n == strlen(out));
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    {
        /* Identity-H: only two-byte keys are exact. The one-byte <42> and the
         * four-byte <00000043>/<00000046> entries must not apply to 0x0042,
         * 0x0043 and 0x0046; those fall back to CID 0x42 'B', 0x43 'C', while
         * 0x0046 keeps its exact two-byte key "Q" (not the later <46> "R"). */
        pdf_t p = {0};
        cid_pdf(&p, "CIDFontType2", "/Encoding /Identity-H", "/DW 500", NULL, 0, NULL,
                CID_WIDTH_BF, NULL, 0, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        int ok = open_font(&o, &pdf) == 0;
        CHECK(ok);
        if (ok) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x00, 0x41, 0x00, 0x42, 0x00, 0x43,
                                            0x00, 0x44, 0x00, 0x45, 0x00, 0x46};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK_STR(out, "XBCDfiQ");
            CHECK(n == strlen(out));
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
}

/* Extraction expands a ligature's letters, but painting still selects the
 * ligature glyph named by the encoding (and the ToUnicode drawing lookup stays
 * exact), so the advance is the ligature's rather than a single letter's. */
static void test_ligature_paint(void) {
    static const uint8_t content[] = CONTENT_TEXT;
    static const struct {
        const char *enc;
        unsigned char code;
    } cases[] = {
        {"/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding "
         "/Differences [1 /fi] >>", 0x01},
        {"/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding "
         "/Differences [1 /ffi] >>", 0x01},
        {"/Encoding /MacRomanEncoding", 0xDE},
        {"/Encoding /MacRomanEncoding", 0xDF},
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        pdf_t p = {0};
        simple_pdf(&p, cases[c].enc, NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        int ok = open_font(&o, &pdf) == 0;
        CHECK(ok);
        if (ok) {
            bp_font_cache *cache = bp_font_cache_create(NULL);
            CHECK(cache != NULL);
            canvas *cv = canvas_new(240, 120);
            static const float black[3] = {0, 0, 0};
            bp_mat m = {1, 0, 0, -1, 20, 100};
            double padv = 0;
            bp_pdf_font *f = bp_pdf_font_get(o.doc, &o.arena, o.f1, true);
            CHECK(f != NULL);
            bp_font_paint pp = {cache, NULL, m, black, 1.0f, BP_BM_NORMAL, NULL, &cv->s, NULL, {0,0,0,0,0,0}, {0,0,0,0,0,0}, false};
            CHECK(bp_font_run(f, &cases[c].code, 1, 24.0, 0.0, 0.0, &pp, NULL, 0, &padv) == 0);
            /* No /Widths: the collection face advances these ligatures by more
             * than half an em (12, 18, 12, 12 at 24 pt; a single letter 'f'
             * measures about 6.67). */
            CHECK(padv > 11.0);
            int x0, y0, x1, y1;
            CHECK(canvas_ink(cv, &x0, &y0, &x1, &y1) > 0);
            canvas_free(cv);
            bp_font_cache_destroy(cache);
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
}

/* Embedded Type 1 / Type 1C built-in encodings, and TeX glyph names from
 * /Differences.  With no /Encoding and no /ToUnicode the encoding in the font
 * program decides the text; a Symbol BaseFont is not guessed.  Unknown names
 * stay U+FFFD (mapsto is deliberately not in either glyph table). */
static void test_simple_builtin_encoding(void) {
    static const char t1_prog[] =
        "%!PS-AdobeFont-1.0: CMSY10 003.002\n"
        "/Encoding 256 array\n"
        "0 1 255 {1 index exch /.notdef put} for\n"
        "dup 66 /degree put\n"
        "dup 13 /circlecopyrt put\n"
        "readonly def\n"
        "currentdict end\n"
        "currentfile eexec\n"
        "0123456789abcdef\n";
    static const uint8_t cff[] = {
        0x01, 0x00, 0x04, 0x01, 0x00, 0x01, 0x01, 0x01, 0x05, 0x54, 0x65, 0x73, 0x74, 0x00, 0x01,
        0x01, 0x01, 0x0d, 0x1c, 0x00, 0x48, 0x0f, 0x1c, 0x00, 0x51, 0x10, 0x1c, 0x00, 0x3a, 0x11,
        0x00, 0x02, 0x01, 0x01, 0x0d, 0x15, 0x63, 0x69, 0x72, 0x63, 0x6c, 0x65, 0x63, 0x6f, 0x70,
        0x79, 0x72, 0x74, 0x65, 0x70, 0x73, 0x69, 0x6c, 0x6f, 0x6e, 0x31, 0x00, 0x00, 0x00, 0x05,
        0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0e, 0x0e, 0x0e, 0x0e, 0x0e, 0x00, 0x00, 0x22,
        0x01, 0x87, 0x01, 0x88, 0x00, 0xa1, 0x00, 0x04, 0x41, 0x0d, 0x14, 0x42};
    static const uint8_t content[] = CONTENT_TEXT;
    static const uint8_t text_bytes[] = {0x42, 0x0D};
    /* PFA and PFB wrappers of the same program. */
    for (int pfb = 0; pfb < 2; pfb++) {
        uint8_t wrapped[sizeof t1_prog + 12];
        const uint8_t *prog = (const uint8_t *)t1_prog;
        size_t plen = sizeof t1_prog - 1;
        if (pfb) {
            size_t n = plen;
            wrapped[0] = 0x80; wrapped[1] = 0x01;
            wrapped[2] = (uint8_t)n; wrapped[3] = (uint8_t)(n >> 8);
            wrapped[4] = (uint8_t)(n >> 16); wrapped[5] = (uint8_t)(n >> 24);
            memcpy(wrapped + 6, t1_prog, n);
            wrapped[6 + n] = 0x80; wrapped[7 + n] = 0x03;
            prog = wrapped;
            plen = n + 8;
        }
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile", "ABCDEF+Symbol", NULL, prog, plen, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            size_t n = extract(&o, text_bytes, sizeof text_bytes, 12.0, 0.0, 0.0, out,
                               sizeof out - 1, &adv);
            /* Code 66 is /degree in the program, not Symbol's Beta; 13 is
             * circlecopyrt, which StandardEncoding leaves undefined. */
            CHECK(n == 5);
            CHECK_STR(out, "\xC2\xB0\xE2\x97\x8B");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    /* Type1C with a custom charset and encoding: 65 A, 13 circlecopyrt,
     * 20 epsilon1, 66 degree.  Again the BaseFont says Symbol. */
    {
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile3", "ABCDEF+Symbol", NULL, cff, sizeof cff, content,
                     sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x41, 0x0D, 0x14, 0x42};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == 8);
            CHECK_STR(out, "A\xE2\x97\x8B\xCF\xB5\xC2\xB0");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    /* /Differences may name TeX glyphs directly; a known CMEX10 name maps
     * to its base character and an unverified name is U+FFFD. */
    {
        pdf_t p = {0};
        simple_pdf(&p,
                   "/Encoding << /Type /Encoding "
                   "/Differences [1 /circlecopyrt /epsilon1 /A /mapsto "
                   "/summationdisplay /parenleftbigg /tildewide] >>",
                   NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            static const uint8_t bytes[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
            size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == 15);
            CHECK_STR(out, "\xE2\x97\x8B\xCF\xB5" "A" "\xEF\xBF\xBD"
                          "\xE2\x88\x91(" "\xCB\x9C");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
}

/* Corpus-verified TeX glyph names: CMEX10 size variants map to their base
 * character through tex_names[], as do the other TeX names absent from the
 * Adobe Glyph List.  Names with no verified mapping stay unknown. */
static void test_tex_glyph_names(void) {
    static const struct { const char *name; uint32_t cp; } expected[] = {
        {"arrowhookleft", 8618},
        {"bracehtipdownleft", 65079},
        {"bracehtipdownright", 65079},
        {"bracehtipupleft", 65080},
        {"bracehtipupright", 65080},
        {"braceleftBig", 123},
        {"braceleftBigg", 123},
        {"braceleftbig", 123},
        {"braceleftbigg", 123},
        {"bracerightBig", 125},
        {"bracerightBigg", 125},
        {"bracerightbig", 125},
        {"bracketleftBig", 91},
        {"bracketleftBigg", 91},
        {"bracketleftbig", 91},
        {"bracketleftbigg", 91},
        {"bracketrightBig", 93},
        {"bracketrightBigg", 93},
        {"bracketrightbig", 93},
        {"bracketrightbigg", 93},
        {"ceilingleftBig", 8968},
        {"ceilingleftbig", 8968},
        {"ceilingrightBig", 8969},
        {"ceilingrightbig", 8969},
        {"circleR", 174},
        {"circledot", 8857},
        {"floorleftBig", 8970},
        {"floorleftbig", 8970},
        {"floorleftbigg", 8970},
        {"floorrightBig", 8971},
        {"floorrightbig", 8971},
        {"floorrightbigg", 8971},
        {"hatwide", 770},
        {"integraldisplay", 8747},
        {"integraltext", 8747},
        {"parenleftBig", 40},
        {"parenleftBigg", 40},
        {"parenleftbig", 40},
        {"parenleftbigg", 40},
        {"parenrightBig", 41},
        {"parenrightBigg", 41},
        {"parenrightbig", 41},
        {"parenrightbigg", 41},
        {"productdisplay", 8719},
        {"producttext", 8719},
        {"radicalBig", 8730},
        {"radicalBigg", 8730},
        {"radicalbig", 8730},
        {"radicalbigg", 8730},
        {"radicalbt", 8730},
        {"radicaltp", 8730},
        {"radicalvertex", 8730},
        {"star", 8902},
        {"summationdisplay", 8721},
        {"summationtext", 8721},
        {"tildewide", 732},
        {"triangleright", 9655},
        {"uniondisplay", 8899},
        {"vector", 8407},
        {"vextendsingle", 8739},
    };
    for (size_t i = 0; i < sizeof expected / sizeof expected[0]; i++) {
        uint32_t got = bp_encoding_glyph_unicode(expected[i].name);
        g_checks++;
        if (got != expected[i].cp) {
            FAILF("%s -> U+%04X, expected U+%04X", expected[i].name, got, expected[i].cp);
            return;
        }
    }
    /* Subset, icon, dingbat-name and unverified TeX names are not guessed. */
    CHECK(bp_encoding_glyph_unicode("mapsto") == 0);
    CHECK(bp_encoding_glyph_unicode("T_h") == 0);
    CHECK(bp_encoding_glyph_unicode("suppress") == 0);
    CHECK(bp_encoding_glyph_unicode("C0043") == 0);
    CHECK(bp_encoding_glyph_unicode("c45") == 0);
    CHECK(bp_encoding_glyph_unicode("char31") == 0);
    CHECK(bp_encoding_glyph_unicode("a8") == 0);
    CHECK(bp_encoding_glyph_unicode("a50") == 0);
    CHECK(bp_encoding_glyph_unicode("info-circle") == 0);
    CHECK(bp_encoding_glyph_unicode("slashbig") == 0);
    CHECK(bp_encoding_glyph_unicode("summationdisplay") == 0x2211);
    CHECK(bp_encoding_glyph_unicode("parenleftBigg") == '(');
    CHECK(bp_encoding_glyph_unicode("hatwide") == 0x0302);
    CHECK(bp_encoding_glyph_unicode("circleR") == 0x00AE);
}

/* Simple font with a multi-character ToUnicode: extraction follows the whole
 * destination sequence, and the output buffer is never overrun. */
static void test_simple_multi(void) {
    static const uint8_t content[] = CONTENT_TEXT;
    pdf_t p = {0};
    simple_pdf(&p, "/Encoding /WinAnsiEncoding", SIMPLE_BF, content, sizeof content - 1);
    buf pdf = emit_pdf(&p);
    opened o;
    if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
    /* 01 -> "fi", 02 -> "ABCDEF", 03 -> U+1F600, 04 -> lone high surrogate,
     * 05 -> U+0000, 06 -> "AC", 07 -> lone low surrogate, 10..12 -> fi/fj/fk
     * from the bfrange, 41 -> 'A' from the encoding, 08 -> unmapped. */
    static const uint8_t bytes[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                    0x10, 0x11, 0x12, 0x41, 0x08};
    char out[128] = {0};
    double adv = 0;
    size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
    CHECK(n != (size_t)-1);
    CHECK_STR(out, "fi" "ABCDEF" "\xF0\x9F\x98\x80" "\xEF\xBF\xBD\xEF\xBF\xBD" "AC"
                   "\xEF\xBF\xBD" "fifjfk" "A" "\xEF\xBF\xBD");
    CHECK(n == strlen(out));
    CHECK_NEAR(adv, 12 * 6.0);

    /* Capacity 5: exactly the first five bytes of the sequence, and the
     * advance still covers every code in the run. */
    char small[8];
    memset(small, 'Z', sizeof small);
    double adv2 = 0;
    size_t n2 = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, small, 5, &adv2);
    CHECK(n2 == 5);
    CHECK(!memcmp(small, "fiABC", 5));
    CHECK(small[5] == 'Z'); /* no write past capacity */
    CHECK_NEAR(adv2, 12 * 6.0);

    /* Capacity 1 holds only the first byte of the first scalar: the result
     * stays a byte prefix of the full text and the buffer is not overrun. */
    char tiny[2] = {'Z', 'Z'};
    double adv3 = 0;
    size_t n3 = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, tiny, 1, &adv3);
    CHECK(n3 == 1);
    CHECK(tiny[0] == 'f');
    CHECK(tiny[1] == 'Z');
    CHECK_NEAR(adv3, 12 * 6.0);

    /* NULL buffer measures only: nothing written, advance still exact. */
    double adv4 = 0;
    size_t n4 = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, NULL, 0, &adv4);
    CHECK(n4 == 0);
    CHECK_NEAR(adv4, 12 * 6.0);

    /* Drawing and extraction use the same decoder: a paint run reports the
     * same horizontal advance, and its first glyph is the first scalar 'f'. */
    bp_font_cache *cache = bp_font_cache_create(NULL);
    CHECK(cache != NULL);
    canvas *cv = canvas_new(240, 120);
    static const float black[3] = {0, 0, 0};
    bp_mat m = {1, 0, 0, -1, 20, 100};
    double padv = 0;
    bp_pdf_font *f = bp_pdf_font_get(o.doc, &o.arena, o.f1, true);
    CHECK(f != NULL);
    bp_font_paint pp = {cache, NULL, m, black, 1.0f, BP_BM_NORMAL, NULL, &cv->s, NULL, {0,0,0,0,0,0}, {0,0,0,0,0,0}, false};
    CHECK(bp_font_run(f, bytes, 1, 24.0, 0.0, 0.0, &pp, NULL, 0, &padv) == 0);
    /* One code at size 24. The simple font declares no /Widths, so the drawing
     * path takes the advance measured from the collection fallback face for
     * the first scalar 'f' (positive, under one em); extraction alone would
     * report the half-em guess 12. */
    CHECK(padv > 0.0 && padv < 24.0);
    int x0, y0, x1, y1;
    CHECK(canvas_ink(cv, &x0, &y0, &x1, &y1) > 0);
    canvas_free(cv);
    bp_font_cache_destroy(cache);
    close_font(&o);
    free(pdf.p);
    pdf_free(&p);
}

/* Identity-H without ToUnicode: CID == code, only printable scalars are text. */
static void test_identity_fallback(void) {
    static const uint8_t content[] = CONTENT_TEXT;
    pdf_t p = {0};
    cid_pdf(&p, "CIDFontType2", "/Encoding /Identity-H", "/DW 500", NULL, 0, NULL, NULL, NULL, 0,
            content, sizeof content - 1);
    buf pdf = emit_pdf(&p);
    opened o;
    if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
    bp_pdf_font *f = bp_pdf_font_get(o.doc, &o.arena, o.f1, false);
    CHECK(f && !bp_font_vertical(f));
    /* CIDs: 0041 'A', 00E9 'eacute', then 0000, 0009, 007F, D800, FFFF, D83D
     * which have no printable scalar; the trailing odd byte is ignored. */
    static const uint8_t bytes[] = {0x00, 0x41, 0x00, 0xE9, 0x00, 0x00, 0x00, 0x09, 0x00, 0x7F,
                                    0xD8, 0x00, 0xFF, 0xFF, 0xD8, 0x3D, 0x41};
    char out[96] = {0};
    double adv = 0;
    size_t n = extract(&o, bytes, sizeof bytes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
    CHECK(n == 21); /* 1 + 2 + 6 * 3 bytes of UTF-8 */
    CHECK_STR(out, "A\xC3\xA9\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");
    /* Eight complete codes at /DW 500, size 12; the odd byte adds nothing. */
    CHECK_NEAR(adv, 8 * 6.0);
    close_font(&o);
    free(pdf.p);
    pdf_free(&p);
}

/* Font-layer CID collection resolution and the unrelated-font negative case.
 *
 * FandolSong in the Espressif datasheets is Identity-H, has no ToUnicode and
 * declares /CIDSystemInfo << /Registry (Adobe) /Ordering (GB1) >>.  The engine
 * carries the standard Adobe-GB1-UCS2 resource itself, so no system CMap is
 * needed: its CID 0x26B6 is U+2013 EN DASH, CID 0x1000 is U+708E, CID 0x5620
 * is the supplementary scalar U+20087, CID 0x560F is U+90CE followed by
 * U+FE00, and CIDs past the resource (0x764C) abstain with U+FFFD.  ToUnicode
 * still wins for a GB1 font, including for a CID the resource does not know.
 * An unrelated font (here a simple Type1 with its own ToUnicode) that maps a
 * glyph to the real symbol U+26B6 keeps U+26B6 byte for byte.  A declared
 * collection with no map at all abstains with U+FFFD, never the raw CID. */
static void test_cid_collection_and_real_u26b6(void) {
    static const uint8_t content[] = CONTENT_TEXT;
    /* Identity-H codes = Adobe-GB1 CIDs, no ToUnicode.  Each entry is one
     * 2-byte CID: space, MIDDLE DOT, EN DASH, U+708E, U+20087, U+90CE+FE00,
     * then the unknown CID 0x764C. */
    static const uint8_t gb1_bytes[] = {
        0x00, 0x01, 0x00, 0x63, 0x26, 0xB6, 0x10, 0x00,
        0x56, 0x20, 0x56, 0x0F, 0x76, 0x4C,
    };
    static const char gb1_expected[] =
        " \xC2\xB7\xE2\x80\x93\xE7\x82\x8E\xF0\xA0\x82\x87\xE9\x83\x8E\xEF\xB8\x80\xEF\xBF\xBD";
    {
        pdf_t p = {0};
        cid_collection_pdf(&p, "Adobe", "GB1", NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        CHECK(open_font(&o, &pdf) == 0);
        char out[64] = {0};
        double adv = 0;
        size_t n = extract(&o, gb1_bytes, sizeof gb1_bytes, 12.0, 0.0, 0.0,
                           out, sizeof out - 1, &adv);
        CHECK(n == sizeof gb1_expected - 1);
        CHECK_STR(out, gb1_expected);
        /* An unknown CID alone is U+FFFD, never 0x764C written as text; the
         * resource's own CID 0 (U+FFFD) is also a placeholder, not NUL. */
        static const uint8_t unknown[] = {0x76, 0x4C};
        static const uint8_t zero[] = {0x00, 0x00};
        static const uint8_t none[] = {0xFF, 0xFF};
        const uint8_t *one[] = {unknown, zero, none};
        for (size_t i = 0; i < 3; i++) {
            memset(out, 0, sizeof out);
            n = extract(&o, one[i], 2, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
            CHECK(n == 3);
            CHECK_STR(out, "\xEF\xBF\xBD");
        }
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }
    /* ToUnicode precedes the collection map: CID 0x26B6 becomes '-' and the
     * unknown CID 0x764C becomes 'X', instead of EN DASH and U+FFFD. */
    {
        static const char bf[] =
            "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
            "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
            "/CMapName /GB1-Override-UCS def\n/CMapType 2 def\n"
            "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n"
            "2 beginbfchar\n<26B6> <002D>\n<764C> <0058>\nendbfchar\nendcmap\n"
            "CMapName currentdict /CMap defineresource pop\nend\nend\n";
        static const uint8_t codes[] = {0x26, 0xB6, 0x76, 0x4C};
        pdf_t p = {0};
        cid_collection_pdf(&p, "Adobe", "GB1", bf, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        CHECK(open_font(&o, &pdf) == 0);
        char out[64] = {0};
        double adv = 0;
        size_t n = extract(&o, codes, sizeof codes, 12.0, 0.0, 0.0,
                           out, sizeof out - 1, &adv);
        CHECK(n == 2);
        CHECK_STR(out, "-X");
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }
    /* Declared collection with no matching CMap file: refuse, never raw CID. */
    {
        static const uint8_t one_cid[] = {0x26, 0xB6};
        pdf_t p = {0};
        cid_collection_pdf(&p, "Adobe", "NoSuchCollection", NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[64] = {0};
            double adv = 0;
            size_t n = extract(&o, one_cid, sizeof one_cid, 12.0, 0.0, 0.0,
                               out, sizeof out - 1, &adv);
            CHECK(n == 3);
            CHECK_STR(out, "\xEF\xBF\xBD");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    /* Unrelated font with a real U+26B6 glyph: code 01 -> U+26B6, 02 -> '0',
     * 03 -> '.', 04 -> '3', 05 -> ' ', 06 -> 'V', 07..10 -> "12.5". */
    {
        static const char bf[] =
            "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
            "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
            "/CMapName /Unrelated-UCS def\n/CMapType 2 def\n"
            "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
            "10 beginbfchar\n<01> <26B6>\n<02> <0030>\n<03> <002E>\n<04> <0033>\n"
            "<05> <0020>\n<06> <0056>\n<07> <0031>\n<08> <0032>\n<09> <002E>\n"
            "<0A> <0035>\nendbfchar\nendcmap\n"
            "CMapName currentdict /CMap defineresource pop\nend\nend\n";
        static const uint8_t sym_and_number[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x07,
                                                 0x08, 0x09, 0x0A, 0x05, 0x06};
        pdf_t p = {0};
        simple_pdf(&p, "", bf, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            char out[96] = {0};
            double adv = 0;
            size_t n = extract(&o, sym_and_number, sizeof sym_and_number, 12.0, 0.0, 0.0,
                               out, sizeof out - 1, &adv);
            CHECK(n == 13); /* U+26B6 (3 bytes) + "0.3 12.5 V" (10 bytes) */
            /* U+26B6 stays U+26B6 (E2 9A B6), then "0.3 12.5 V" unchanged. */
            CHECK_STR(out, "\xE2\x9A\xB6" "0.3 12.5 V");
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
}

static const char VERTICAL_CMAP[] =
    "/CIDInit /ProcSet findresource begin\n"
    "12 dict begin\n"
    "begincmap\n"
    "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> def\n"
    "/CMapName /FontTest-V def\n"
    "/CMapType 1 def\n"
    "/WMode 1 def\n"
    "1 begincodespacerange\n"
    "<00> <FF>\n"
    "endcodespacerange\n"
    "4 begincidchar\n"
    "<01> 5\n"
    "<02> 6\n"
    "<03> 7\n"
    "<20> 8\n"
    "endcidchar\n"
    "endcmap\n"
    "CMapName currentdict /CMap defineresource pop\n"
    "end\n"
    "end\n";

static const char VERTICAL_BF[] =
    "/CIDInit /ProcSet findresource begin\n"
    "12 dict begin\n"
    "begincmap\n"
    "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
    "/CMapName /FontTest-UCS def\n"
    "/CMapType 2 def\n"
    "1 begincodespacerange\n"
    "<00> <FF>\n"
    "endcodespacerange\n"
    "4 beginbfchar\n"
    "<01> <00660069>\n"
    "<02> <00E9>\n"
    "<03> <03A9>\n"
    "<20> <0020>\n"
    "endbfchar\n"
    "endcmap\n"
    "CMapName currentdict /CMap defineresource pop\n"
    "end\n"
    "end\n";

/* Vertical writing: CMap WMode 1 selects the vertical path. The advance is
 * the y displacement from /W2 and /DW2 (default -1000) plus Tc and Tw, and
 * the extraction text is unchanged. */
static void test_vertical_extract(void) {
    static const uint8_t content[] = CONTENT_TEXT;
    pdf_t p = {0};
    cid_pdf(&p, "CIDFontType2", "/Encoding 8 0 R",
            "/DW 1000 /DW2 [880 -1000] /W2 [5 [-800 400 900] 6 [-900 300 850]]",
            NULL, 0, NULL, VERTICAL_BF, (const uint8_t *)VERTICAL_CMAP, strlen(VERTICAL_CMAP),
            content, sizeof content - 1);
    buf pdf = emit_pdf(&p);
    opened o;
    if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
    bp_pdf_font *f = bp_pdf_font_get(o.doc, &o.arena, o.f1, false);
    CHECK(f && bp_font_vertical(f));
    {
        bp_val *darr = bp_dict_get_resolved(o.doc, &o.arena, o.f1, "DescendantFonts");
        bp_val *cf = darr && darr->type == BP_VAL_ARRAY && darr->u.arr.len > 0
                         ? bp_resolve(o.doc, &o.arena, darr->u.arr.items[0]) : NULL;
        bp_widths *wv = cf ? bp_widths_create(o.doc, &o.arena, cf, true) : NULL;
        double a1 = 0, a2 = 0, a3 = 0;
        if (wv) bp_widths_vertical(wv, 5, &a1, &a2, &a3);
        CHECK(wv && a1 == -800.0 && a2 == 400.0 && a3 == 900.0);
        if (wv) bp_widths_vertical(wv, 8, &a1, &a2, &a3);
        CHECK(wv && a1 == -1000.0 && a2 == 500.0 && a3 == 880.0);
        /* The custom CMap maps the codes to CIDs 5, 6, 8, 7 in that order. */
        bp_val *enc = bp_dict_get_resolved(o.doc, &o.arena, o.f1, "Encoding");
        bp_cidmap *m = bp_cidmap_create(o.doc, &o.arena, enc);
        CHECK(m != NULL && bp_cidmap_vertical(m));
        if (m) {
            static const uint8_t in[] = {0x01, 0x02, 0x20, 0x03};
            static const unsigned want[] = {5, 6, 8, 7};
            for (size_t k = 0; k < 4; k++) {
                uint32_t mc = 0;
                unsigned mid = 0;
                int used = bp_cidmap_next(m, in + k, 1, &mc, &mid);
                if (used != 1 || mc != in[k] || mid != want[k])
                    FAILF("cidmap code %02X: used %d code %u cid %u", in[k], used, mc, mid);
                g_checks++;
            }
        }
    }
    /* 01 -> CID 5 (w1y -800, v 400,900), 02 -> CID 6 (-900, 300,850),
     * 20 -> CID 8 (DW2 defaults: w1y -1000, vx = DW/2 = 500, vy 880),
     * 03 -> CID 7 (same defaults). */
    static const uint8_t bytes[] = {0x01, 0x02, 0x20, 0x03};
    char out[64] = {0};
    double adv = 0;
    size_t n = extract(&o, bytes, sizeof bytes, 1000.0, 10.0, 100.0, out, sizeof out - 1, &adv);
    CHECK(n == 7); /* "fi" 2 + eacute 2 + space 1 + Omega 2 */
    CHECK_STR(out, "fi\xC3\xA9 \xCE\xA9");
    /* Per code at size 1000: w1y + 10 (Tc), plus Tw 100 on the 1-byte space:
     * (-800+10) + (-900+10) + (-1000+10+100) + (-1000+10) = -3560. */
    CHECK_NEAR(adv, -3560.0);
    /* At size 200 the w1y terms scale, Tc and Tw do not:
     * (-160+10) + (-180+10) + (-200+10+100) + (-200+10) = -600. */
    char out2[64] = {0};
    double adv2 = 0;
    size_t n2 = extract(&o, bytes, sizeof bytes, 200.0, 10.0, 100.0, out2, sizeof out2 - 1, &adv2);
    CHECK(n2 == n);
    CHECK_STR(out2, "fi\xC3\xA9 \xCE\xA9");
    CHECK_NEAR(adv2, -600.0);
    /* Identity-V: native identity mapping, vertical by definition, and the
     * CID-derived Unicode fallback still recovers printable characters. */
    close_font(&o);
    free(pdf.p);
    pdf_free(&p);

    pdf_t q = {0};
    cid_pdf(&q, "CIDFontType2", "/Encoding /Identity-V", "/DW 500", NULL, 0, NULL, NULL, NULL, 0,
            content, sizeof content - 1);
    buf qpdf = emit_pdf(&q);
    opened qo;
    if (open_font(&qo, &qpdf) == 0) {
        bp_pdf_font *qf = bp_pdf_font_get(qo.doc, &qo.arena, qo.f1, false);
        CHECK(qf && bp_font_vertical(qf));
        char qout[32] = {0};
        double qadv = 0;
        static const uint8_t qb[] = {0x00, 0x41, 0x00, 0x42};
        size_t qn = extract(&qo, qb, sizeof qb, 12.0, 0.0, 0.0, qout, sizeof qout - 1, &qadv);
        CHECK(qn == 2);
        CHECK_STR(qout, "AB");
        CHECK_NEAR(qadv, 2 * (-1000.0 * 12.0 / 1000.0));
        close_font(&qo);
    }
    free(qpdf.p);
    pdf_free(&q);
}

/* -------------------- embedded CFF font helpers -------------------- */

static unsigned be16(const uint8_t *p) { return ((unsigned)p[0] << 8) | p[1]; }
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Glyph index for `cp` in a TrueType/OpenType face (cmap formats 12 and 4). */
static uint32_t sfnt_gid(const uint8_t *d, size_t len, uint32_t cp) {
    if (len < 12) return 0;
    unsigned nt = be16(d + 4);
    if (12u + 16u * nt > len) return 0;
    const uint8_t *cm = NULL;
    for (unsigned i = 0; i < nt; i++) {
        const uint8_t *rec = d + 12 + 16 * i;
        if (!memcmp(rec, "cmap", 4)) {
            uint32_t off = be32(rec + 8);
            if (off + 4 <= len) cm = d + off;
            break;
        }
    }
    if (!cm) return 0;
    unsigned nsub = be16(cm + 2);
    for (int pass = 0; pass < 2; pass++) {
        for (unsigned i = 0; i < nsub; i++) {
            const uint8_t *rec = cm + 4 + 8 * i;
            if ((size_t)(rec - d) + 8 > len) break;
            const uint8_t *sub = cm + be32(rec + 4);
            if ((size_t)(sub - d) + 16 > len) continue;
            unsigned fmt = be16(sub);
            if (pass == 0 && fmt == 12) {
                uint32_t ng = be32(sub + 12);
                if ((size_t)(sub - d) + 16 + (size_t)ng * 12 > len) continue;
                for (uint32_t g = 0; g < ng; g++) {
                    const uint8_t *grp = sub + 16 + (size_t)g * 12;
                    uint32_t s = be32(grp), e = be32(grp + 4), gid = be32(grp + 8);
                    if (cp >= s && cp <= e) return gid + (cp - s);
                }
            }
            if (pass == 1 && fmt == 4) {
                unsigned seg = be16(sub + 6) / 2;
                const uint8_t *ends = sub + 14;
                const uint8_t *starts = ends + 2 * seg + 2;
                const uint8_t *deltas = starts + 2 * seg;
                const uint8_t *ranges = deltas + 2 * seg;
                if ((size_t)(ranges - d) + 2 * seg + 2 > len) continue;
                for (unsigned s = 0; s < seg; s++) {
                    unsigned e = be16(ends + 2 * s), st = be16(starts + 2 * s);
                    if (cp < st || cp > e) continue;
                    int delta = (int16_t)be16(deltas + 2 * s);
                    unsigned ro = be16(ranges + 2 * s);
                    if (!ro) return (uint32_t)((int)cp + delta) & 0xFFFFu;
                    const uint8_t *gp = ranges + 2 * s + ro + 2 * (cp - st);
                    if ((size_t)(gp - d) + 2 > len) return 0;
                    unsigned g = be16(gp);
                    return g ? (uint32_t)((int)g + delta) & 0xFFFFu : 0;
                }
            }
        }
    }
    return 0;
}

static uint8_t *read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n <= 0 || n > (64 << 20)) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *d = malloc((size_t)n);
    if (!d) { fclose(f); return NULL; }
    if (fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); fclose(f); return NULL; }
    fclose(f);
    *len = (size_t)n;
    return d;
}

static const char *find_otf(int argc, char **argv) {
    static const char *cands[] = {
        "/usr/share/fonts/gsfonts/NimbusSans-Regular.otf",
        "/usr/share/fonts/opentype/urw-base35/NimbusSans-Regular.otf",
        "/usr/share/fonts/type1/urw-base35/NimbusSans-Regular.otf",
        "/usr/share/fonts/opentype/urw-base35/NimbusSans-Regular.otf",
        "/usr/share/fonts/urw-base35/NimbusSans-Regular.otf",
    };
    const char *e = getenv("CFF_OTF");
    if (argc > 1 && argv[1] && *argv[1]) e = argv[1];
    if (e && *e) {
        FILE *f = fopen(e, "rb");
        if (f) { fclose(f); return e; }
    }
    for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++) {
        FILE *f = fopen(cands[i], "rb");
        if (f) { fclose(f); return cands[i]; }
    }
    return NULL;
}

/* Vertical paint: CIDFontType0 with FontFile3, a custom WMode 1 CMap that maps
 * code 0x01 to the CID of 'W'. The pixel buffer must be identical to painting
 * the same glyph horizontally with the pen moved to the glyph's horizontal
 * origin, that is the vertical pen translated by -v (vx = 150 and vy = 870
 * from the /W2 entry for this CID, w1y = -1000 from /DW2; at size 100 the
 * translation is (-15, -87)). It must differ from painting CID 1, which is
 * what using the character code or a wrong mapping would select. */
static void test_vertical_paint(int argc, char **argv) {
    const char *path = find_otf(argc, argv);
    if (!path) { printf("SKIP vertical paint: no CFF OpenType font found\n"); return; }
    size_t flen = 0;
    uint8_t *font = read_all(path, &flen);
    if (!font) { printf("SKIP vertical paint: cannot read %s\n", path); return; }
    uint32_t gid = sfnt_gid(font, flen, 'W');
    if (gid == 0 || gid > 65000 || gid == 1) {
        printf("SKIP vertical paint: no usable 'W' glyph in %s\n", path);
        free(font);
        return;
    }
    static const uint8_t content[] = CONTENT_TEXT;
    static const float black[3] = {0, 0, 0};
    enum { W = 300, H = 260 };

    /* A: vertical, custom CMap WMode 1, CID = gid. */
    char vcmap[768];
    snprintf(vcmap, sizeof vcmap,
             "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
             "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> def\n"
             "/CMapName /FontTest-V def\n/CMapType 1 def\n/WMode 1 def\n"
             "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
             "1 begincidchar\n<01> %u\nendcidchar\n"
             "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n",
             gid);
    canvas *va = NULL, *hb = NULL, *hc = NULL;
    bp_font_cache *cache = bp_font_cache_create(NULL);
    if (!cache) { free(font); return; }
    {
        pdf_t p = {0};
        char vextra[160];
        snprintf(vextra, sizeof vextra, "/DW 1000 /DW2 [870 -1000] /W2 [%u [-1000 150 870]]", gid);
        cid_pdf(&p, "CIDFontType0", "/Encoding 8 0 R", vextra,
                font, flen, "FontFile3", NULL, (const uint8_t *)vcmap, strlen(vcmap), content,
                sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            bp_pdf_font *f = bp_pdf_font_get(o.doc, &o.arena, o.f1, true);
            CHECK(f && bp_font_vertical(f));
            va = canvas_new(W, H);
            bp_mat m = {1, 0, 0, -1, 120, 80};
            bp_font_paint pp = {cache, NULL, m, black, 1.0f, BP_BM_NORMAL, NULL, &va->s, NULL, {0,0,0,0,0,0}, {0,0,0,0,0,0}, false};
            double adv = 0;
            static const uint8_t code[] = {0x01};
            CHECK(bp_font_run(f, code, 1, 100.0, 0.0, 0.0, &pp, NULL, 0, &adv) == 0);
            CHECK_NEAR(adv, -100.0); /* DW2 w1y -1000 at size 100 */
            int x0, y0, x1, y1;
            int ink = canvas_ink(va, &x0, &y0, &x1, &y1);
            CHECK(ink > 100);
            CHECK(x0 >= 0 && y0 >= 0 && x1 < W && y1 < H);
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    /* B: horizontal reference, CID == gid, pen already at the glyph's
     * horizontal origin: text origin (120, 80) translated by (-15, -87) in
     * text space lands at device (105, 167) under the y-flipped matrix. */
    {
        pdf_t p = {0};
        cid_pdf(&p, "CIDFontType0", "/Encoding /Identity-H", "/DW 1000", font, flen, "FontFile3",
                NULL, NULL, 0, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            bp_pdf_font *f = bp_pdf_font_get(o.doc, &o.arena, o.f1, true);
            CHECK(f && !bp_font_vertical(f));
            hb = canvas_new(W, H);
            bp_mat m = {1, 0, 0, -1, 105, 167};
            bp_font_paint pp = {cache, NULL, m, black, 1.0f, BP_BM_NORMAL, NULL, &hb->s, NULL, {0,0,0,0,0,0}, {0,0,0,0,0,0}, false};
            double adv = 0;
            uint8_t code[2] = {(uint8_t)(gid >> 8), (uint8_t)(gid & 0xFF)};
            CHECK(bp_font_run(f, code, 2, 100.0, 0.0, 0.0, &pp, NULL, 0, &adv) == 0);
            CHECK_NEAR(adv, 100.0);
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    /* C: horizontal with CID 1 (wrong glyph), same pen. */
    {
        pdf_t p = {0};
        cid_pdf(&p, "CIDFontType0", "/Encoding /Identity-H", "/DW 1000", font, flen, "FontFile3",
                NULL, NULL, 0, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) == 0) {
            bp_pdf_font *f = bp_pdf_font_get(o.doc, &o.arena, o.f1, true);
            hc = canvas_new(W, H);
            if (f) {
                bp_mat m = {1, 0, 0, -1, 105, 167};
                bp_font_paint pp = {cache, NULL, m, black, 1.0f, BP_BM_NORMAL, NULL, &hc->s, NULL, {0,0,0,0,0,0}, {0,0,0,0,0,0}, false};
                double adv = 0;
                static const uint8_t code[2] = {0x00, 0x01};
                (void)bp_font_run(f, code, 2, 100.0, 0.0, 0.0, &pp, NULL, 0, &adv);
            }
            close_font(&o);
        }
        free(pdf.p);
        pdf_free(&p);
    }
    if (va && hb) {
        size_t bytes = (size_t)W * H * 4 * sizeof(float);
        CHECK(!memcmp(va->px, hb->px, bytes));
    }
    if (va && hc) {
        size_t bytes = (size_t)W * H * 4 * sizeof(float);
        CHECK(memcmp(va->px, hc->px, bytes) != 0);
    }
    canvas_free(va);
    canvas_free(hb);
    canvas_free(hc);
    bp_font_cache_destroy(cache);
    free(font);
}

/* Glyph names: bp_encoding_init() exposes the /Differences and embedded
 * built-in encoding names per code, bp_embedded_named_gid() resolves a name
 * in a name-keyed face, and an embedded simple font selects glyphs by that
 * name (including non-AGL subset names such as C0043) before Unicode/raw code
 * lookup.  The Adobe Custom charmap of a font whose own encoding maps a code
 * the Unicode charmap does not cover is also reachable. */
/* Type1C fixture shared by the glyph-name tests: custom CFF encoding names
 * code 13 circlecopyrt, 20 epsilon1, 65 A and 66 degree. */
static const uint8_t named_cff[] = {
    0x01, 0x00, 0x04, 0x01, 0x00, 0x01, 0x01, 0x01, 0x05, 0x54, 0x65, 0x73, 0x74, 0x00, 0x01,
    0x01, 0x01, 0x0d, 0x1c, 0x00, 0x48, 0x0f, 0x1c, 0x00, 0x51, 0x10, 0x1c, 0x00, 0x3a, 0x11,
    0x00, 0x02, 0x01, 0x01, 0x0d, 0x15, 0x63, 0x69, 0x72, 0x63, 0x6c, 0x65, 0x63, 0x6f, 0x70,
    0x79, 0x72, 0x74, 0x65, 0x70, 0x73, 0x69, 0x6c, 0x6f, 0x6e, 0x31, 0x00, 0x00, 0x00, 0x05,
    0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0e, 0x0e, 0x0e, 0x0e, 0x0e, 0x00, 0x00, 0x22,
    0x01, 0x87, 0x01, 0x88, 0x00, 0xa1, 0x00, 0x04, 0x41, 0x0d, 0x14, 0x42};

/* Decimal glyph-index names: subset Type1C charsets and the /Differences that
 * select them name glyphs gNN (Microchip MCP2515 p80: g47, g72, g68, g71;
 * MCP2515 p80 and ATmega328P use this).  The number is unrelated to Unicode
 * on its own, so it is read as a code point only when the font's whole
 * /Differences array is a consistent, plausible decimal-name encoding, the
 * way the reference reader (Poppler) tests a font before reading numeric
 * names.  Positive: such a font reads gNN as the scalar with that number
 * after real names miss,
 * real names (/degree), a base encoding (WinAnsiEncoding or the CFF built-in
 * charset) and /ToUnicode keep priority, and extraction writes the UTF-8.
 * Negative: a lone gNN, a mixed /Differences, a sequence start above 5, a
 * non-decimal or out-of-range name, a run of small glyph ids, and gNN names
 * in an embedded built-in encoding without /Differences are all left alone. */
static void test_glyph_index_names(void) {
    static const uint8_t content_nine[] =
        "BT /F1 12 Tf 10 20 Td (\001\002\003\004\005\006\007\010\011) Tj ET\n";
    static const uint8_t content_two[] = "BT /F1 12 Tf 10 20 Td (\001\002) Tj ET\n";
    static const uint8_t content_base[] = "BT /F1 12 Tf 10 20 Td (\001\066\002) Tj ET\n";
    static const uint8_t content_four[] = "BT /F1 12 Tf 10 20 Td (\001\002\003\004) Tj ET\n";
    static const uint8_t content_names[] = "BT /F1 12 Tf 10 20 Td (\101\102\103\104) Tj ET\n";
    static const char tu[] =
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\nbegincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /Test-UCS def\n/CMapType 2 def\n"
        "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
        "1 beginbfchar\n<01> <0058>\nendbfchar\n"
        "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";

    /* A decimal name on its own is never guessed by the name lookup: the
     * real-name tables still answer, and gNN, gNN.alt and C0043 stay 0. */
    CHECK(bp_encoding_glyph_unicode("g47") == 0);
    CHECK(bp_encoding_glyph_unicode("g72") == 0);
    CHECK(bp_encoding_glyph_unicode("g177") == 0);
    CHECK(bp_encoding_glyph_unicode("g65") == 0);
    CHECK(bp_encoding_glyph_unicode("g0") == 0);
    CHECK(bp_encoding_glyph_unicode("g3.alt") == 0);
    CHECK(bp_encoding_glyph_unicode("g") == 'g');       /* one letter, not gNN */
    CHECK(bp_encoding_glyph_unicode("A") == 'A');        /* AGL */
    CHECK(bp_encoding_glyph_unicode("uni0042") == 'B');  /* uniXXXX */
    CHECK(bp_encoding_glyph_unicode("u1F600") == 0x1F600);
    CHECK(bp_encoding_glyph_unicode("fi") == 0xFB01);
    CHECK(bp_encoding_glyph_unicode("degree") == 0xB0);
    CHECK(bp_encoding_glyph_unicode("C0043") == 0);

    /* Font-wide decimal encoding (the MCP2515 p80 shape): every /Differences
     * entry is a decimal name and the sequence starts at code 1, with 7 of 9
     * values printable (>= two thirds).  gNN maps to U+00NN after the real
     * tables miss; codes outside /Differences keep the CFF charset value. */
    {
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile3", "ABCDEF+Test",
                     "/Encoding << /Type /Encoding /Differences "
                     "[1 /g65 /g47 /g177 /g128 /g66 /g72 /g68 /g71 /g0] >>",
                     named_cff, sizeof named_cff, content_nine, sizeof content_nine - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        const char *names[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, names);
        CHECK(names[2] && !strcmp(names[2], "g47"));
        CHECK(names[9] && !strcmp(names[9], "g0"));
        CHECK(enc[1] == 'A' && enc[2] == 0x2F && enc[3] == 0xB1 && enc[4] == 0x80);
        CHECK(enc[5] == 'B' && enc[6] == 'H' && enc[7] == 'D' && enc[8] == 'G');
        CHECK(enc[9] == 0);            /* g0: no scalar, stays unknown */
        CHECK(enc[65] == 'A');         /* CFF charset A, not overridden */
        CHECK(enc[66] == 0xB0);        /* CFF charset degree, not overridden */
        char out[64];
        double adv = 0;
        const uint8_t codes[] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
        size_t n = extract(&o, codes, sizeof codes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
        CHECK(n == 13);
        CHECK(!memcmp(out, "A/\xC2\xB1\xC2\x80" "BHDG\xEF\xBF\xBD", 13));
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }

    /* /ToUnicode beats the encoding for the code it names (code 1 -> 'X'),
     * and the decimal encoding still supplies a code /ToUnicode omits
     * (code 2 -> '/').  Without /ToUnicode code 1 decodes as 'A'. */
    {
        pdf_t p = {0};
        simple_pdf(&p,
                   "/Encoding << /Type /Encoding /Differences [1 /g65 /g47 /g177 /g66 /g72] >>",
                   tu, content_two, sizeof content_two - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, NULL);
        CHECK(enc[1] == 'A' && enc[2] == 0x2F && enc[3] == 0xB1);
        char out[16];
        double adv = 0;
        const uint8_t codes[] = {1, 2};
        size_t n = extract(&o, codes, 2, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
        CHECK(n == 2 && out[0] == 'X' && out[1] == '/');
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }
    {
        pdf_t p = {0};
        simple_pdf(&p,
                   "/Encoding << /Type /Encoding /Differences [1 /g65 /g47 /g177 /g66 /g72] >>",
                   NULL, content_two, sizeof content_two - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        char out[16];
        double adv = 0;
        const uint8_t codes[] = {1, 2};
        size_t n = extract(&o, codes, 2, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
        CHECK(n == 2 && out[0] == 'A' && out[1] == '/');
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }

    /* Explicit /BaseEncoding: decimal names override only the codes they
     * name; code 66 stays WinAnsi 'B' (not the CFF charset 'degree'), and
     * WinAnsi code 65 = 'A' is untouched. */
    {
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile3", "ABCDEF+Test",
                     "/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding /Differences "
                     "[1 /g65 /g47 /g177 /g66 /g72] >>",
                     named_cff, sizeof named_cff, content_base, sizeof content_base - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, NULL);
        CHECK(enc[1] == 'A' && enc[2] == 0x2F && enc[3] == 0xB1);
        CHECK(enc[65] == 'A' && enc[66] == 'B');
        char out[32];
        double adv = 0;
        const uint8_t codes[] = {1, 66, 2};
        size_t n = extract(&o, codes, 3, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
        CHECK(n == 3 && !memcmp(out, "AB/", 3));
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }

    /* Negative: gNN mixed with a real name (/degree) is not a decimal-name
     * font.  The real name still maps through the AGL, the gNN names stay
     * unknown, and extraction writes U+FFFD for them. */
    {
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile3", "ABCDEF+Test",
                     "/Encoding << /Type /Encoding /Differences "
                     "[1 /g65 /degree /g47 /g177] >>",
                     named_cff, sizeof named_cff, content_four, sizeof content_four - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        const char *names[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, names);
        CHECK(names[1] && !strcmp(names[1], "g65"));
        CHECK(names[2] && !strcmp(names[2], "degree"));
        CHECK(enc[1] == 0 && enc[2] == 0xB0 && enc[3] == 0 && enc[4] == 0);
        char out[32];
        double adv = 0;
        const uint8_t codes[] = {1, 2, 3, 4};
        size_t n = extract(&o, codes, sizeof codes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
        CHECK(n == 11);
        CHECK(!memcmp(out, "\xEF\xBF\xBD\xC2\xB0\xEF\xBF\xBD\xEF\xBF\xBD", 11));
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }

    /* Negative: a decimal-name /Differences whose sequence starts above
     * code 5 is not trusted (the reader's numeric-name test rejects it). */
    {
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile3", "ABCDEF+Test",
                     "/Encoding << /Type /Encoding /Differences "
                     "[7 /g65 /g47 /g177 /g72 /g68 /g71 /g66] >>",
                     named_cff, sizeof named_cff, content_four, sizeof content_four - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        const char *names[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, names);
        CHECK(names[7] && !strcmp(names[7], "g65"));
        for (int c = 7; c <= 13; c++) CHECK(enc[c] == 0);
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }

    /* Negative: a run of small glyph ids (g0, g1, g2, ...) is not a text
     * repertoire; fewer than two thirds printable values also fails. */
    {
        pdf_t p = {0};
        simple_pdf(&p,
                   "/Encoding << /Type /Encoding /Differences "
                   "[1 /g1 /g2 /g3 /g4 /g5 /g6 /g7 /g8] >>",
                   NULL, content_four, sizeof content_four - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, NULL);
        for (int c = 1; c <= 8; c++) CHECK(enc[c] == 0);
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }
    {
        pdf_t p = {0};
        simple_pdf(&p,
                   "/Encoding << /Type /Encoding /Differences "
                   "[1 /g1 /g5 /g12 /g29 /g65 /g66] >>",
                   NULL, content_four, sizeof content_four - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, NULL);
        for (int c = 1; c <= 6; c++) CHECK(enc[c] == 0);
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }

    /* Negative: one malformed, variant-suffixed, out-of-range or negative
     * name anywhere in /Differences removes the font-wide evidence, so the
     * well-formed gNN names beside it are not guessed either. */
    {
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile3", "ABCDEF+Test",
                     "/Encoding << /Type /Encoding /Differences "
                     "[1 /g65.alt /g47 /g177 /g66 /g72] >>",
                     named_cff, sizeof named_cff, content_four, sizeof content_four - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, NULL);
        CHECK(enc[1] == 0 && enc[2] == 0 && enc[3] == 0 && enc[4] == 0 && enc[5] == 0);
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }
    {
        static const char *const bad[] = {
            "/Encoding << /Type /Encoding /Differences [1 /g1114112 /g65 /g47 /g177 /g66] >>",
            "/Encoding << /Type /Encoding /Differences [1 /g-1 /g65 /g47 /g177 /g66] >>",
            "/Encoding << /Type /Encoding /Differences [1 /g65x /g47 /g177 /g66 /g72] >>",
            "/Encoding << /Type /Encoding /Differences [1 /gA /g47 /g177 /g66 /g72] >>",
        };
        for (size_t b = 0; b < sizeof bad / sizeof bad[0]; b++) {
            pdf_t p = {0};
            simple_pdf(&p, bad[b], NULL, content_four, sizeof content_four - 1);
            buf pdf = emit_pdf(&p);
            opened o;
            if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
            uint32_t enc[256];
            bp_encoding_init(o.doc, &o.arena, o.f1, enc, NULL);
            CHECK(enc[1] == 0 && enc[2] == 0 && enc[3] == 0 && enc[4] == 0 && enc[5] == 0);
            close_font(&o);
            free(pdf.p);
            pdf_free(&p);
        }
    }

    /* Negative: gNN names in the embedded Type 1 built-in encoding, with no
     * /Encoding and so no /Differences, are not a decimal-name font; they
     * stay unknown (U+FFFD) rather than becoming code points 65, 47, 177. */
    {
        static const char t1_g_prog[] =
            "%!PS-AdobeFont-1.0: Test 001.000\n"
            "/Encoding 256 array\n"
            "0 1 255 {1 index exch /.notdef put} for\n"
            "dup 65 /g65 put\n"
            "dup 66 /g47 put\n"
            "dup 67 /g177 put\n"
            "dup 68 /g66 put\n"
            "readonly def\n"
            "currentdict end\n"
            "currentfile eexec\n"
            "0123456789abcdef\n";
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile", "ABCDEF+Test", NULL, (const uint8_t *)t1_g_prog,
                     sizeof t1_g_prog - 1, content_names, sizeof content_names - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        const char *names[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, names);
        CHECK(names[65] && !strcmp(names[65], "g65"));
        CHECK(names[66] && !strcmp(names[66], "g47"));
        CHECK(names[67] && !strcmp(names[67], "g177"));
        CHECK(names[68] && !strcmp(names[68], "g66"));
        CHECK(enc[65] == 0 && enc[66] == 0 && enc[67] == 0 && enc[68] == 0);
        char out[32];
        double adv = 0;
        const uint8_t codes[] = {65, 66, 67, 68};
        size_t n = extract(&o, codes, sizeof codes, 12.0, 0.0, 0.0, out, sizeof out - 1, &adv);
        CHECK(n == 12);
        CHECK(!memcmp(out, "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD", 12));
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }
}

static void test_named_glyphs(void) {
    static const uint8_t content[] = CONTENT_TEXT;
    static const char t1_prog[] =
        "%!PS-AdobeFont-1.0: Test 001.000\n"
        "/Encoding 256 array\n"
        "0 1 255 {1 index exch /.notdef put} for\n"
        "dup 66 /C0043 put\n"
        "dup 67 /A put\n"
        "readonly def\n"
        "currentdict end\n"
        "currentfile eexec\n"
        "0123456789abcdef\n";
    const bp_mat em = {0.01, 0, 0, -0.01, 0, 10};

    /* /Differences names reach the caller; codes without a name stay NULL and
     * the Unicode array is unchanged whether or not names are requested. */
    {
        pdf_t p = {0};
        simple_pdf(&p,
                   "/Encoding << /Type /Encoding /Differences [1 /C0043 /A /fi] >>",
                   NULL, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256], enc2[256];
        const char *names[256];
        memset(names, 0x5A, sizeof names);
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, names);
        CHECK(names[1] && !strcmp(names[1], "C0043"));
        CHECK(names[2] && !strcmp(names[2], "A"));
        CHECK(names[3] && !strcmp(names[3], "fi"));
        CHECK(names[0] == NULL && names[4] == NULL && names[255] == NULL);
        CHECK(enc[0] == 0 && enc[2] == 'A');
        CHECK(enc[3] == 0xFB01u); /* glyph("fi") still maps through the AGL */
        bp_encoding_init(o.doc, &o.arena, o.f1, enc2, NULL);
        CHECK(!memcmp(enc, enc2, sizeof enc));
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }

    /* Embedded Type 1 built-in encoding: names come from the font program. */
    {
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile", "ABCDEF+Test", NULL, (const uint8_t *)t1_prog,
                     sizeof t1_prog - 1, content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        const char *names[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, names);
        CHECK(names[66] && !strcmp(names[66], "C0043"));
        CHECK(names[67] && !strcmp(names[67], "A"));
        CHECK(names[65] == NULL);
        CHECK(enc[67] == 'A');
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }

    /* Embedded Type1C built-in encoding: names from the CFF charset. */
    {
        pdf_t p = {0};
        embedded_pdf(&p, "FontFile3", "ABCDEF+Symbol", NULL, named_cff, sizeof named_cff, content,
                     sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        uint32_t enc[256];
        const char *names[256];
        bp_encoding_init(o.doc, &o.arena, o.f1, enc, names);
        CHECK(names[65] && !strcmp(names[65], "A"));
        CHECK(names[13] && !strcmp(names[13], "circlecopyrt"));
        CHECK(names[20] && !strcmp(names[20], "epsilon1"));
        CHECK(names[66] && !strcmp(names[66], "degree"));
        CHECK(names[1] == NULL);
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }

    /* bp_embedded_named_gid: name-keyed CFF names resolve, missing/empty/NULL
     * names and NULL faces return 0, and the Adobe Custom charmap reaches a
     * code (13 = circlecopyrt) the Unicode charmap does not cover. */
    {
        bp_embedded *f = bp_embedded_open(named_cff, sizeof named_cff);
        if (!f) { FAILF("bp_embedded_open(cff) failed"); return; }
        CHECK(!bp_embedded_is_cid_keyed(f));
        int g = bp_embedded_named_gid(f, "circlecopyrt");
        CHECK(g > 0);
        CHECK(bp_embedded_named_gid(f, "epsilon1") > 0);
        CHECK(bp_embedded_named_gid(f, "C0043") == 0);
        CHECK(bp_embedded_named_gid(f, "") == 0);
        CHECK(bp_embedded_named_gid(f, NULL) == 0);
        CHECK(bp_embedded_named_gid(NULL, "A") == 0);
        const bp_path *ol = NULL;
        double upem = 0.0;
        CHECK(bp_embedded_outline(f, g, 0, 0, em, &ol, &upem) == 0);
        CHECK(bp_embedded_outline(f, -1, 0, 13, em, &ol, &upem) == 0);
        bp_embedded_close(f);
    }

    /* End to end: an embedded Type1C font whose /Differences names a non-AGL
     * subset glyph (C0043zzzzzzz) is drawn from that glyph (outline_ok true)
     * instead of falling back; the same CFF answers raw code 13 through its
     * Adobe Custom encoding under the new name too. */
    {
        uint8_t alt[sizeof named_cff];
        memcpy(alt, named_cff, sizeof alt);
        int renamed = 0;
        for (size_t i = 0; i + 12 <= sizeof alt; i++)
            if (!memcmp(alt + i, "circlecopyrt", 12)) {
                memcpy(alt + i, "C0043zzzzzzz", 12);
                renamed = 1;
            }
        CHECK(renamed);
        bp_embedded *ef = bp_embedded_open(alt, sizeof alt);
        CHECK(ef != NULL);
        int eg = bp_embedded_named_gid(ef, "C0043zzzzzzz");
        CHECK(eg > 0);
        CHECK(bp_embedded_named_gid(ef, "circlecopyrt") == 0);
        const bp_path *ol = NULL;
        double upem = 0.0;
        CHECK(bp_embedded_outline(ef, -1, 0, 13, em, &ol, &upem) == 0);
        bp_embedded_close(ef);

        pdf_t p = {0};
        embedded_pdf(&p, "FontFile3", "ABCDEF+Test",
                     "/Encoding << /Differences [1 /C0043zzzzzzz] >>", alt, sizeof alt,
                     content, sizeof content - 1);
        buf pdf = emit_pdf(&p);
        opened o;
        if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
        bp_pdf_font *f = bp_pdf_font_get(o.doc, &o.arena, o.f1, true);
        CHECK(f != NULL);
        bp_font_cache *cache = bp_font_cache_create(NULL);
        CHECK(cache != NULL);
        canvas *cv = canvas_new(120, 120);
        static const float black[3] = {0, 0, 0};
        bp_path path;
        bp_path_init(&path);
        bp_font_paint pp;
        memset(&pp, 0, sizeof pp);
        pp.cache = cache;
        pp.rgb = black;
        pp.alpha = 1.0f;
        pp.blend = BP_BM_NORMAL;
        pp.surface = &cv->s;
        pp.outline = &path;
        pp.text_to_user = (bp_mat){1, 0, 0, 1, 0, 0};
        pp.ctm = (bp_mat){1, 0, 0, -1, 20, 100};
        pp.matrix = pp.ctm;
        double padv = 0;
        static const uint8_t code[] = {0x01};
        CHECK(bp_font_run(f, code, 1, 24.0, 0.0, 0.0, &pp, NULL, 0, &padv) == 0);
        CHECK(pp.outline_ok); /* selected by glyph name, not the fallback face */
        bp_path_free(&path);
        canvas_free(cv);
        bp_font_cache_destroy(cache);
        close_font(&o);
        free(pdf.p);
        pdf_free(&p);
    }
}

/* The first font ever cached in an arena must carry a real structural key, not
 * the empty seed: a second copy of the same font object must deduplicate. */
static void test_first_font_dedup(void) {
    pdf_t p = {0};
    simple_pdf(&p, "", NULL, (const uint8_t *)CONTENT_TEXT, strlen(CONTENT_TEXT));
    buf pdf = emit_pdf(&p);
    opened o;
    if (open_font(&o, &pdf) != 0) { free(pdf.p); pdf_free(&p); return; }
    bp_pdf_font *first = bp_pdf_font_get(o.doc, &o.arena, o.f1, false);
    CHECK(first != NULL);
    bp_page_resolved page2;
    if (bp_resolve_page(o.doc, &o.arena, 0, &page2) != 0) {
        FAILF("second bp_resolve_page failed");
        close_font(&o); free(pdf.p); pdf_free(&p);
        return;
    }
    bp_val *fonts2 = bp_dict_get_resolved(o.doc, &o.arena, page2.resources, "Font");
    bp_val *f1_copy = bp_dict_get_resolved(o.doc, &o.arena, fonts2, "F1");
    CHECK(f1_copy != NULL);
    CHECK(f1_copy != o.f1);
    bp_pdf_font *second = bp_pdf_font_get(o.doc, &o.arena, f1_copy, false);
    CHECK(second == first);
    close_font(&o);
    free(pdf.p);
    pdf_free(&p);
}

int main(int argc, char **argv) {
    test_first_font_dedup();
    test_simple_fallback();
    test_notdef_space_fallback();
    test_simple_builtin_encoding();
    test_tex_glyph_names();
    test_glyph_index_names();
    test_simple_multi();
    test_cmap_values_and_ligatures();
    test_cid_widths_not_conflated();
    test_ligature_paint();
    test_identity_fallback();
    test_cid_collection_and_real_u26b6();
    test_vertical_extract();
    test_vertical_paint(argc, argv);
    test_named_glyphs();
    if (g_fail) {
        fprintf(stderr, "font tests: %d failure(s) out of %zu checks\n", g_fail, g_checks);
        return 1;
    }
    printf("OK: font tests passed (%zu checks)\n", g_checks);
    return 0;
}
