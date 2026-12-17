#define _POSIX_C_SOURCE 199309L
#include "bestpdf.h"
#include "../src/bp_internal.h"

#ifdef BP_USE_ZLIB_NG
#include <zlib-ng.h>
#else
#include <zlib.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* ==================== Minimal Mock Implementations of External Dependencies ==================== */
/* Only needed for standalone unit testing bp_stream.c before linking bp_pdf.c / bp_rast.c */

bp_val *bp_load_obj(bp_doc *doc, bp_arena *arena, int obj_num) {
    (void)doc; (void)arena; (void)obj_num;
    return NULL;
}

bp_val *bp_resolve(bp_doc *doc, bp_arena *arena, bp_val *v) {
    (void)doc; (void)arena;
    return v;
}

bp_val *bp_dict_get_resolved(bp_doc *doc, bp_arena *arena, const bp_val *d, const char *key) {
    (void)doc; (void)arena;
    return bp_dict_get(d, key);
}

void bp_composite_pixel(bp_surface *surf, int idx, float sr, float sg, float sb, float sa, bp_blend_mode bm) {
    (void)bm;
    if (idx < 0 || idx >= surf->w * surf->h) return;
    float *dst = surf->rgba + (size_t)idx * 4u;
    float da = dst[3];
    float out_a = sa + da * (1.0f - sa);
    if (out_a <= 1e-7f) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0.0f;
        return;
    }
    if (surf->premul) {
        dst[0] = sr * sa + dst[0] * (1.0f - sa);
        dst[1] = sg * sa + dst[1] * (1.0f - sa);
        dst[2] = sb * sa + dst[2] * (1.0f - sa);
        dst[3] = out_a;
    } else {
        dst[0] = (sr * sa + dst[0] * da * (1.0f - sa)) / out_a;
        dst[1] = (sg * sa + dst[1] * da * (1.0f - sa)) / out_a;
        dst[2] = (sb * sa + dst[2] * da * (1.0f - sa)) / out_a;
        dst[3] = out_a;
    }
}

/* ==================== Arena PDF Value Builders ==================== */

static bp_val *mk_int(bp_arena *a, int64_t v) {
    bp_val *p = (bp_val *)bp_arena_alloc(a, sizeof(bp_val));
    memset(p, 0, sizeof(*p));
    p->type = BP_VAL_INT;
    p->u.i = v;
    return p;
}

static bp_val *mk_bool(bp_arena *a, int b) {
    bp_val *p = (bp_val *)bp_arena_alloc(a, sizeof(bp_val));
    memset(p, 0, sizeof(*p));
    p->type = BP_VAL_BOOL;
    p->u.b = b;
    return p;
}

static bp_val *mk_name(bp_arena *a, const char *s) {
    bp_val *p = (bp_val *)bp_arena_alloc(a, sizeof(bp_val));
    memset(p, 0, sizeof(*p));
    p->type = BP_VAL_NAME;
    p->u.str.s = bp_arena_strdup(a, s, strlen(s));
    p->u.str.len = strlen(s);
    return p;
}

static bp_val *mk_str(bp_arena *a, const uint8_t *s, size_t len) {
    bp_val *p = (bp_val *)bp_arena_alloc(a, sizeof(bp_val));
    memset(p, 0, sizeof(*p));
    p->type = BP_VAL_STR;
    char *copy = (char *)bp_arena_alloc(a, len + 1);
    memcpy(copy, s, len);
    copy[len] = '\0';
    p->u.str.s = copy;
    p->u.str.len = len;
    return p;
}

static bp_val *mk_arr(bp_arena *a, int cap) {
    bp_val *p = (bp_val *)bp_arena_alloc(a, sizeof(bp_val));
    memset(p, 0, sizeof(*p));
    p->type = BP_VAL_ARRAY;
    p->u.arr.items = (bp_val **)bp_arena_alloc(a, (size_t)cap * sizeof(bp_val *));
    p->u.arr.cap = cap;
    p->u.arr.len = 0;
    return p;
}

static void arr_push(bp_val *arr, bp_val *item) {
    CHECK(arr->u.arr.len < arr->u.arr.cap);
    arr->u.arr.items[arr->u.arr.len++] = item;
}

static bp_val *mk_dict(bp_arena *a, int cap) {
    bp_val *p = (bp_val *)bp_arena_alloc(a, sizeof(bp_val));
    memset(p, 0, sizeof(*p));
    p->type = BP_VAL_DICT;
    p->u.dict.kvs = (bp_dict_kv *)bp_arena_alloc(a, (size_t)cap * sizeof(bp_dict_kv));
    p->u.dict.cap = cap;
    p->u.dict.len = 0;
    return p;
}

static void dict_put(bp_arena *a, bp_val *d, const char *key, bp_val *val) {
    CHECK(d->u.dict.len < d->u.dict.cap);
    d->u.dict.kvs[d->u.dict.len].key = bp_arena_strdup(a, key, strlen(key));
    d->u.dict.kvs[d->u.dict.len].val = val;
    d->u.dict.len++;
}

static bp_val *mk_stream(bp_arena *a, bp_val *dict, size_t off, size_t len) {
    bp_val *p = (bp_val *)bp_arena_alloc(a, sizeof(bp_val));
    memset(p, 0, sizeof(*p));
    p->type = BP_VAL_STREAM;
    p->u.stream.dict = dict;
    p->u.stream.data_off = off;
    p->u.stream.data_len = len;
    return p;
}

/* ==================== Compression Helper for Tests ==================== */

static uint8_t *zlib_compress_buf(const uint8_t *src, size_t len, int window_bits, size_t *out_len) {
#ifdef BP_USE_ZLIB_NG
    zng_stream zs;
    memset(&zs, 0, sizeof(zs));
    int rc = (window_bits == 0) ? zng_deflateInit(&zs, 6)
                                : zng_deflateInit2(&zs, 6, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
    CHECK(rc == Z_OK);
#else
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    int rc = (window_bits == 0) ? deflateInit(&zs, 6)
                                : deflateInit2(&zs, 6, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
    CHECK(rc == Z_OK);
#endif
    size_t cap = len + len / 100 + 256;
    uint8_t *dst = (uint8_t *)malloc(cap);
    CHECK(dst != NULL);
    zs.next_in = (Bytef *)(uintptr_t)src;
    zs.avail_in = (uint32_t)len;
    zs.next_out = dst;
    zs.avail_out = (uint32_t)cap;
#ifdef BP_USE_ZLIB_NG
    rc = zng_deflate(&zs, Z_FINISH);
    CHECK(rc == Z_STREAM_END);
    *out_len = zs.total_out;
    zng_deflateEnd(&zs);
#else
    rc = deflate(&zs, Z_FINISH);
    CHECK(rc == Z_STREAM_END);
    *out_len = zs.total_out;
    deflateEnd(&zs);
#endif
    return dst;
}

/* ==================== Unit Tests ==================== */

static void test_flate_decompress(void) {
    printf("Testing bp_flate_decompress...\n");
    const char *msg = "BestPDF flate test payload! BestPDF flate test payload! 1234567890";
    size_t msg_len = strlen(msg);

    /* 1. Standard zlib stream */
    size_t clen = 0;
    uint8_t *comp = zlib_compress_buf((const uint8_t *)msg, msg_len, 0, &clen);
    uint8_t *out = NULL;
    size_t olen = 0;
    CHECK(bp_flate_decompress(comp, clen, &out, &olen) == 0);
    CHECK(olen == msg_len);
    CHECK(memcmp(out, msg, msg_len) == 0);
    free(out);
    free(comp);

    /* 2. Raw deflate (-15) fallback */
    comp = zlib_compress_buf((const uint8_t *)msg, msg_len, -15, &clen);
    CHECK(bp_flate_decompress(comp, clen, &out, &olen) == 0);
    CHECK(olen == msg_len);
    CHECK(memcmp(out, msg, msg_len) == 0);
    free(out);
    free(comp);

    /* 3. Large dynamic growth (256 KB) */
    size_t big_len = 256 * 1024;
    uint8_t *big = (uint8_t *)malloc(big_len);
    for (size_t i = 0; i < big_len; i++) big[i] = (uint8_t)(i * 31 + (i >> 8));
    comp = zlib_compress_buf(big, big_len, 0, &clen);
    CHECK(bp_flate_decompress(comp, clen, &out, &olen) == 0);
    CHECK(olen == big_len);
    CHECK(memcmp(out, big, big_len) == 0);
    free(out);
    free(comp);
    free(big);

    /* 4. Empty input */
    CHECK(bp_flate_decompress((const uint8_t *)"", 0, &out, &olen) == 0);
    CHECK(olen == 0);
    free(out);
    printf("  PASS\n");
}

static void test_decode_filters(void) {
    printf("Testing bp_decode_stream filters & predictors...\n");
    bp_arena arena;
    bp_arena_init(&arena, 16384);
    bp_doc doc;
    memset(&doc, 0, sizeof(doc));

    /* 1. Unfiltered stream returns malloc copy */
    {
        const char *raw = "Hello unfiltered";
        doc.data = (const uint8_t *)raw;
        doc.data_len = strlen(raw);
        bp_val *d = mk_dict(&arena, 4);
        bp_val *s = mk_stream(&arena, d, 0, doc.data_len);
        size_t olen = 0;
        uint8_t *out = bp_decode_stream(&doc, &arena, s, &olen);
        CHECK(out != NULL && olen == doc.data_len);
        CHECK(memcmp(out, raw, olen) == 0);
        free(out);
    }

    /* 2. ASCIIHexDecode (odd nibbles + whitespace) */
    {
        const char *hex = "48 65 6C 6c 6F 5>";
        doc.data = (const uint8_t *)hex;
        doc.data_len = strlen(hex);
        bp_val *d = mk_dict(&arena, 4);
        dict_put(&arena, d, "Filter", mk_name(&arena, "AHx"));
        bp_val *s = mk_stream(&arena, d, 0, doc.data_len);
        size_t olen = 0;
        uint8_t *out = bp_decode_stream(&doc, &arena, s, &olen);
        CHECK(out != NULL && olen == 6);
        CHECK(memcmp(out, "Hello\x50", 6) == 0);
        free(out);
    }

    /* 3. ASCII85Decode (with 'z', partial tuple, and ~>) */
    {
        /* "Man " -> 9jqo^ , 4 zero bytes -> z , "A" (0x41) -> 5l (0x41 padding 3*84: 0x41000000 / 85^4 ...) */
        const char *a85 = "9jqo^ z 5l~>";
        doc.data = (const uint8_t *)a85;
        doc.data_len = strlen(a85);
        bp_val *d = mk_dict(&arena, 4);
        dict_put(&arena, d, "Filter", mk_name(&arena, "ASCII85Decode"));
        bp_val *s = mk_stream(&arena, d, 0, doc.data_len);
        size_t olen = 0;
        uint8_t *out = bp_decode_stream(&doc, &arena, s, &olen);
        CHECK(out != NULL && olen == 9);
        CHECK(memcmp(out, "Man \x00\x00\x00\x00\x41", 9) == 0);
        free(out);
    }

    /* 4. RunLengthDecode */
    {
        const uint8_t rl[] = { 2, 'A', 'B', 'C', 253, 'X', 128 };
        doc.data = rl;
        doc.data_len = sizeof(rl);
        bp_val *d = mk_dict(&arena, 4);
        dict_put(&arena, d, "Filter", mk_name(&arena, "RL"));
        bp_val *s = mk_stream(&arena, d, 0, doc.data_len);
        size_t olen = 0;
        uint8_t *out = bp_decode_stream(&doc, &arena, s, &olen);
        CHECK(out != NULL && olen == 7);
        CHECK(memcmp(out, "ABCXXXX", 7) == 0);
        free(out);
    }

    /* 5. LZWDecode (EarlyChange=1) */
    {
        /* Encode "ABABABA" in 9-bit MSB LZW:
         * 256 (clear), 'A'(65), 'B'(66), 258("AB"), 260("ABA"? wait: 258="AB", 259="BA", 260="ABA")
         * Let's send: 256, 65('A'), 66('B'), 258("AB"), 258("AB"), 257(EOD) -> "ABABAB"
         * Codes (9 bits each):
         * 256 = 100000000
         *  65 = 001000001
         *  66 = 001000010
         * 258 = 100000010
         * 258 = 100000010
         * 257 = 100000001
         * Bitstream: 10000000 00010000 01001000 01010000 00101000 00010100 00000100
         * Bytes:     0x80,    0x10,    0x48,    0x50,    0x28,    0x14,    0x04
         */
        const uint8_t lzw[] = { 0x80, 0x10, 0x48, 0x50, 0x28, 0x14, 0x04 };
        doc.data = lzw;
        doc.data_len = sizeof(lzw);
        bp_val *d = mk_dict(&arena, 4);
        dict_put(&arena, d, "Filter", mk_name(&arena, "LZWDecode"));
        bp_val *s = mk_stream(&arena, d, 0, doc.data_len);
        size_t olen = 0;
        uint8_t *out = bp_decode_stream(&doc, &arena, s, &olen);
        CHECK(out != NULL && olen == 6);
        CHECK(memcmp(out, "ABABAB", 6) == 0);
        free(out);
    }

    /* 6. FlateDecode + PNG Predictor (None=0, Sub=1, Up=2, Avg=3, Paeth=4) */
    {
        /* 5 rows, 3 columns, 1 color, 8 bpc (bpp=1, row_bytes=3) */
        const uint8_t expected[5 * 3] = {
            10, 20, 30,
            15, 25, 35,
            25, 40, 50,
            30, 50, 60,
            35, 55, 70
        };
        uint8_t png_filtered[5 * 4];
        /* Row 0: filter 0 (None) */
        png_filtered[0] = 0; png_filtered[1] = 10; png_filtered[2] = 20; png_filtered[3] = 30;
        /* Row 1: filter 1 (Sub): 15, 25-15=10, 35-25=10 */
        png_filtered[4] = 1; png_filtered[5] = 15; png_filtered[6] = 10; png_filtered[7] = 10;
        /* Row 2: filter 2 (Up): 25-15=10, 40-25=15, 50-35=15 */
        png_filtered[8] = 2; png_filtered[9] = 10; png_filtered[10] = 15; png_filtered[11] = 15;
        /* Row 3: filter 3 (Avg): prev=[25,40,50], target=[30,50,60]
         * col0: a=0, b=25 -> avg=12 -> 30-12=18
         * col1: a=30, b=40 -> avg=35 -> 50-35=15
         * col2: a=50, b=50 -> avg=50 -> 60-50=10 */
        png_filtered[12] = 3; png_filtered[13] = 18; png_filtered[14] = 15; png_filtered[15] = 10;
        /* Row 4: filter 4 (Paeth): prev=[30,50,60], target=[35,55,70]
         * col0: a=0, b=30, c=0 -> paeth=30 -> 35-30=5
         * col1: a=35, b=50, c=30 -> p=55, pa=20, pb=5, pc=25 -> b=50 -> 55-50=5
         * col2: a=55, b=60, c=50 -> p=65, pa=10, pb=5, pc=15 -> b=60 -> 70-60=10 */
        png_filtered[16] = 4; png_filtered[17] = 5; png_filtered[18] = 5; png_filtered[19] = 10;

        size_t clen = 0;
        uint8_t *comp = zlib_compress_buf(png_filtered, sizeof(png_filtered), 0, &clen);
        doc.data = comp;
        doc.data_len = clen;

        bp_val *dp = mk_dict(&arena, 4);
        dict_put(&arena, dp, "Predictor", mk_int(&arena, 15));
        dict_put(&arena, dp, "Columns", mk_int(&arena, 3));
        dict_put(&arena, dp, "Colors", mk_int(&arena, 1));
        dict_put(&arena, dp, "BitsPerComponent", mk_int(&arena, 8));

        bp_val *d = mk_dict(&arena, 4);
        dict_put(&arena, d, "Filter", mk_name(&arena, "FlateDecode"));
        dict_put(&arena, d, "DecodeParms", dp);
        bp_val *s = mk_stream(&arena, d, 0, clen);

        size_t olen = 0;
        uint8_t *out = bp_decode_stream(&doc, &arena, s, &olen);
        CHECK(out != NULL && olen == sizeof(expected));
        CHECK(memcmp(out, expected, sizeof(expected)) == 0);
        free(out);
        free(comp);
    }

    /* 7. TIFF Predictor 2 (bpc=8, Colors=3) */
    {
        /* 2 pixels x 3 colors = [10,20,30, 15,25,35] -> TIFF encoded: [10,20,30, 5,5,5] */
        const uint8_t tiff_enc[6] = { 10, 20, 30, 5, 5, 5 };
        size_t clen = 0;
        uint8_t *comp = zlib_compress_buf(tiff_enc, sizeof(tiff_enc), 0, &clen);
        doc.data = comp;
        doc.data_len = clen;

        bp_val *dp = mk_dict(&arena, 4);
        dict_put(&arena, dp, "Predictor", mk_int(&arena, 2));
        dict_put(&arena, dp, "Columns", mk_int(&arena, 2));
        dict_put(&arena, dp, "Colors", mk_int(&arena, 3));
        dict_put(&arena, dp, "BitsPerComponent", mk_int(&arena, 8));

        bp_val *d = mk_dict(&arena, 4);
        dict_put(&arena, d, "Filter", mk_name(&arena, "Fl"));
        dict_put(&arena, d, "DecodeParms", dp);
        bp_val *s = mk_stream(&arena, d, 0, clen);

        size_t olen = 0;
        uint8_t *out = bp_decode_stream(&doc, &arena, s, &olen);
        CHECK(out != NULL && olen == 6);
        const uint8_t expected[6] = { 10, 20, 30, 15, 25, 35 };
        CHECK(memcmp(out, expected, 6) == 0);
        free(out);
        free(comp);
    }

    /* 8. Chained Filter Array: [/ASCIIHexDecode /DCTDecode] */
    {
        const char *hex_jpg = "FFD8FFE000104A46494600>";
        doc.data = (const uint8_t *)hex_jpg;
        doc.data_len = strlen(hex_jpg);
        bp_val *farr = mk_arr(&arena, 2);
        arr_push(farr, mk_name(&arena, "ASCIIHexDecode"));
        arr_push(farr, mk_name(&arena, "DCTDecode"));
        bp_val *d = mk_dict(&arena, 4);
        dict_put(&arena, d, "Filter", farr);
        bp_val *s = mk_stream(&arena, d, 0, doc.data_len);
        size_t olen = 0;
        uint8_t *out = bp_decode_stream(&doc, &arena, s, &olen);
        CHECK(out != NULL && olen == 11);
        CHECK(out[0] == 0xFF && out[1] == 0xD8 && out[2] == 0xFF && out[3] == 0xE0);
        free(out);
    }

    bp_arena_free(&arena);
    printf("  PASS\n");
}

static void test_normal_images(void) {
    printf("Testing normal bp_render_image_xobject (RGB, Gray 1/4bpc, CMYK, Indexed, Mask)...\n");
    bp_arena arena;
    bp_arena_init(&arena, 16384);
    bp_doc doc;
    memset(&doc, 0, sizeof(doc));

    float rgba[20 * 20 * 4];
    bp_surface surf = { .w = 20, .h = 20, .rgba = rgba, .premul = false };

    /* 1. 2x2 Indexed 2bpc image mapped to 20x20 */
    {
        memset(rgba, 0, sizeof(rgba));
        /* Palette: 0=Red, 1=Green, 2=Blue, 3=White */
        const uint8_t pal[12] = { 255,0,0, 0,255,0, 0,0,255, 255,255,255 };
        /* Row 0 (top): idx 0, 1 -> (00)(01)0000 = 0x10
         * Row 1 (bot): idx 2, 3 -> (10)(11)0000 = 0xB0 */
        const uint8_t img_bytes[2] = { 0x10, 0xB0 };
        doc.data = img_bytes;
        doc.data_len = 2;

        bp_val *cs = mk_arr(&arena, 4);
        arr_push(cs, mk_name(&arena, "Indexed"));
        arr_push(cs, mk_name(&arena, "DeviceRGB"));
        arr_push(cs, mk_int(&arena, 3));
        arr_push(cs, mk_str(&arena, pal, 12));

        bp_val *d = mk_dict(&arena, 6);
        dict_put(&arena, d, "Width", mk_int(&arena, 2));
        dict_put(&arena, d, "Height", mk_int(&arena, 2));
        dict_put(&arena, d, "BitsPerComponent", mk_int(&arena, 2));
        dict_put(&arena, d, "ColorSpace", cs);
        bp_val *stm = mk_stream(&arena, d, 0, 2);

        /* Top-down surf: unit square y=1 -> sy=0, y=0 -> sy=20 */
        bp_mat ctm = { 20.0, 0.0, 0.0, -20.0, 0.0, 20.0 };
        CHECK(bp_render_image_xobject(&doc, &arena, stm, ctm, 1.0f, BP_BM_NORMAL, &surf, 1) == 0);

        /* Top-left (2,2) -> Red */
        CHECK(rgba[(2 * 20 + 2) * 4 + 0] > 0.99f && rgba[(2 * 20 + 2) * 4 + 1] < 0.01f);
        /* Top-right (17,2) -> Green */
        CHECK(rgba[(2 * 20 + 17) * 4 + 1] > 0.99f && rgba[(2 * 20 + 17) * 4 + 0] < 0.01f);
        /* Bot-left (2,17) -> Blue */
        CHECK(rgba[(17 * 20 + 2) * 4 + 2] > 0.99f && rgba[(17 * 20 + 2) * 4 + 0] < 0.01f);
        /* Bot-right (17,17) -> White */
        CHECK(rgba[(17 * 20 + 17) * 4 + 0] > 0.99f && rgba[(17 * 20 + 17) * 4 + 2] > 0.99f);
    }

    /* 2. DeviceCMYK 8bpc with pure Cyan (255, 0, 0, 0) */
    {
        memset(rgba, 0, sizeof(rgba));
        const uint8_t cmyk[4] = { 255, 0, 0, 0 };
        doc.data = cmyk;
        doc.data_len = 4;
        bp_val *d = mk_dict(&arena, 6);
        dict_put(&arena, d, "Width", mk_int(&arena, 1));
        dict_put(&arena, d, "Height", mk_int(&arena, 1));
        dict_put(&arena, d, "BitsPerComponent", mk_int(&arena, 8));
        dict_put(&arena, d, "ColorSpace", mk_name(&arena, "DeviceCMYK"));
        bp_val *stm = mk_stream(&arena, d, 0, 4);

        bp_mat ctm = { 20.0, 0.0, 0.0, -20.0, 0.0, 20.0 };
        CHECK(bp_render_image_xobject(&doc, &arena, stm, ctm, 1.0f, BP_BM_NORMAL, &surf, 1) == 0);
        CHECK(rgba[0] < 0.01f && rgba[1] > 0.99f && rgba[2] > 0.99f);
    }

    /* 3. ImageMask 1bpc (0 = paint, 1 = transparent) */
    {
        for (int i = 0; i < 20 * 20 * 4; i++) rgba[i] = 1.0f; /* white background */
        /* 2x1 mask: left=0 (paint black), right=1 (transparent -> stays white) -> 0x40 */
        const uint8_t mask_data[1] = { 0x40 };
        doc.data = mask_data;
        doc.data_len = 1;
        bp_val *d = mk_dict(&arena, 6);
        dict_put(&arena, d, "Width", mk_int(&arena, 2));
        dict_put(&arena, d, "Height", mk_int(&arena, 1));
        dict_put(&arena, d, "ImageMask", mk_bool(&arena, 1));
        bp_val *stm = mk_stream(&arena, d, 0, 1);

        bp_mat ctm = { 20.0, 0.0, 0.0, -20.0, 0.0, 20.0 };
        CHECK(bp_render_image_xobject(&doc, &arena, stm, ctm, 1.0f, BP_BM_NORMAL, &surf, 1) == 0);
        /* Left half painted black, right half white */
        CHECK(rgba[(10 * 20 + 2) * 4 + 0] < 0.01f);
        CHECK(rgba[(10 * 20 + 17) * 4 + 0] > 0.99f);
    }

    /* 4. DCTDecode JPEG (2x2 red JPEG decoded via stb_image) */
    {
        static const uint8_t red_jpeg[] = {
            0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01,
            0x00, 0x01, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43, 0x00, 0x02, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02,
            0x01, 0x01, 0x01, 0x02, 0x02, 0x02, 0x02, 0x02, 0x04, 0x03, 0x02, 0x02, 0x02, 0x02, 0x05, 0x04,
            0x04, 0x03, 0x04, 0x06, 0x05, 0x06, 0x06, 0x06, 0x05, 0x06, 0x06, 0x06, 0x07, 0x09, 0x08, 0x06,
            0x07, 0x09, 0x07, 0x06, 0x06, 0x08, 0x0B, 0x08, 0x09, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x06, 0x08,
            0x0B, 0x0C, 0x0B, 0x0A, 0x0C, 0x09, 0x0A, 0x0A, 0x0A, 0xFF, 0xDB, 0x00, 0x43, 0x01, 0x02, 0x02,
            0x02, 0x02, 0x02, 0x02, 0x05, 0x03, 0x03, 0x05, 0x0A, 0x07, 0x06, 0x07, 0x0A, 0x0A, 0x0A, 0x0A,
            0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A,
            0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A,
            0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0xFF, 0xC0,
            0x00, 0x11, 0x08, 0x00, 0x02, 0x00, 0x02, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
            0x01, 0xFF, 0xC4, 0x00, 0x1F, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
            0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05,
            0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7D, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
            0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23,
            0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17,
            0x18, 0x19, 0x1A, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A,
            0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A,
            0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A,
            0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
            0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7,
            0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5,
            0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1,
            0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFF, 0xC4, 0x00, 0x1F, 0x01, 0x00, 0x03,
            0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
            0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x11, 0x00,
            0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00,
            0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13,
            0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0, 0x15,
            0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19, 0x1A, 0x26, 0x27,
            0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
            0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
            0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
            0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6,
            0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4,
            0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE2,
            0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9,
            0xFA, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00, 0xF8,
            0xBE, 0x8A, 0x28, 0xAF, 0xE5, 0x33, 0xFD, 0xFC, 0x3F, 0xFF, 0xD9
        };
        memset(rgba, 0, sizeof(rgba));
        doc.data = red_jpeg;
        doc.data_len = sizeof(red_jpeg);
        bp_val *d = mk_dict(&arena, 6);
        dict_put(&arena, d, "Width", mk_int(&arena, 2));
        dict_put(&arena, d, "Height", mk_int(&arena, 2));
        dict_put(&arena, d, "BitsPerComponent", mk_int(&arena, 8));
        dict_put(&arena, d, "ColorSpace", mk_name(&arena, "DeviceRGB"));
        dict_put(&arena, d, "Filter", mk_name(&arena, "DCTDecode"));
        bp_val *stm = mk_stream(&arena, d, 0, sizeof(red_jpeg));

        bp_mat ctm = { 20.0, 0.0, 0.0, -20.0, 0.0, 20.0 };
        CHECK(bp_render_image_xobject(&doc, &arena, stm, ctm, 1.0f, BP_BM_NORMAL, &surf, 1) == 0);
        CHECK(rgba[(10 * 20 + 10) * 4 + 0] > 0.90f &&
              rgba[(10 * 20 + 10) * 4 + 1] < 0.10f &&
              rgba[(10 * 20 + 10) * 4 + 2] < 0.10f);
    }

    bp_arena_free(&arena);
    printf("  PASS\n");
}

static void test_giant_streaming_image(void) {
    /* 46341 x 46341 x 3 = 6,442,464,843 bytes (> 2^31 pixels and 6.4 GB uncompressed!)
     * Stream-compress a 46341 x 46341 x 3 RGB image with PNG Sub predictor (or Flate)
     * in quadrants:
     *   top-left:     Red   (255, 0, 0)
     *   top-right:    Green (0, 255, 0)
     *   bottom-left:  Blue  (0, 0, 255)
     *   bottom-right: Yellow(255, 255, 0)
     * Compresses to ~5 MB in memory, then renders onto 200x200 surface via streaming 2-thread fast path!
     */
    const int64_t W = 46341;
    const int64_t H = 46341;
    printf("Testing GIANT STREAMING 46341x46341x3 (6.44 GB uncompressed, >2^31 pixels)...\n");

    size_t row_bytes = (size_t)W * 3u;
    size_t raw_stride = 1u + row_bytes;
    uint8_t *row_top = (uint8_t *)malloc(raw_stride);
    uint8_t *row_bot = (uint8_t *)malloc(raw_stride);
    CHECK(row_top && row_bot);

    /* Construct PNG Sub-filtered rows (filter=1) for maximum compression */
    /* Top row: [0..W/2) = Red (255,0,0), [W/2..W) = Green (0,255,0) */
    row_top[0] = 1; /* PNG Sub */
    for (int64_t x = 0; x < W; x++) {
        uint8_t r = (x < W / 2) ? 255 : 0;
        uint8_t g = (x < W / 2) ? 0 : 255;
        uint8_t b = 0;
        uint8_t pr = (x == 0) ? 0 : ((x - 1 < W / 2) ? 255 : 0);
        uint8_t pg = (x == 0) ? 0 : ((x - 1 < W / 2) ? 0 : 255);
        uint8_t pb = 0;
        row_top[1 + x * 3 + 0] = (uint8_t)(r - pr);
        row_top[1 + x * 3 + 1] = (uint8_t)(g - pg);
        row_top[1 + x * 3 + 2] = (uint8_t)(b - pb);
    }

    /* Bottom row: [0..W/2) = Blue (0,0,255), [W/2..W) = Yellow (255,255,0) */
    row_bot[0] = 1; /* PNG Sub */
    for (int64_t x = 0; x < W; x++) {
        uint8_t r = (x < W / 2) ? 0 : 255;
        uint8_t g = (x < W / 2) ? 0 : 255;
        uint8_t b = (x < W / 2) ? 255 : 0;
        uint8_t pr = (x == 0) ? 0 : ((x - 1 < W / 2) ? 0 : 255);
        uint8_t pg = (x == 0) ? 0 : ((x - 1 < W / 2) ? 0 : 255);
        uint8_t pb = (x == 0) ? 0 : ((x - 1 < W / 2) ? 255 : 0);
        row_bot[1 + x * 3 + 0] = (uint8_t)(r - pr);
        row_bot[1 + x * 3 + 1] = (uint8_t)(g - pg);
        row_bot[1 + x * 3 + 2] = (uint8_t)(b - pb);
    }

    /* Stream-compress all 46341 rows */
#ifdef BP_USE_ZLIB_NG
    zng_stream zs;
    memset(&zs, 0, sizeof(zs));
    CHECK(zng_deflateInit(&zs, 1) == Z_OK);
#else
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    CHECK(deflateInit(&zs, 1) == Z_OK);
#endif
    size_t comp_cap = 16 * 1024 * 1024;
    uint8_t *comp = (uint8_t *)malloc(comp_cap);
    CHECK(comp != NULL);
    size_t comp_len = 0;

    for (int64_t r = 0; r < H; r++) {
        const uint8_t *src_row = (r < H / 2) ? row_top : row_bot;
        zs.next_in = (Bytef *)(uintptr_t)src_row;
        zs.avail_in = (uint32_t)raw_stride;
        int flush = (r == H - 1) ? Z_FINISH : Z_NO_FLUSH;
        for (;;) {
            if (comp_len == comp_cap) {
                comp_cap *= 2;
                comp = (uint8_t *)realloc(comp, comp_cap);
                CHECK(comp != NULL);
            }
            size_t avail = comp_cap - comp_len;
            uint32_t chunk = avail > 0x40000000u ? 0x40000000u : (uint32_t)avail;
            zs.next_out = comp + comp_len;
            zs.avail_out = chunk;
#ifdef BP_USE_ZLIB_NG
            int rc = zng_deflate(&zs, flush);
#else
            int rc = deflate(&zs, flush);
#endif
            comp_len += (size_t)(chunk - zs.avail_out);
            if (rc == Z_STREAM_END) break;
            CHECK(rc == Z_OK || rc == Z_BUF_ERROR);
            if (zs.avail_in == 0 && flush == Z_NO_FLUSH && zs.avail_out > 0) break;
        }
    }
#ifdef BP_USE_ZLIB_NG
    zng_deflateEnd(&zs);
#else
    deflateEnd(&zs);
#endif
    free(row_top);
    free(row_bot);
    printf("  Compressed 6.44 GB image to %.2f MB\n", comp_len / (1024.0 * 1024.0));

    bp_arena arena;
    bp_arena_init(&arena, 16384);
    bp_doc doc;
    memset(&doc, 0, sizeof(doc));
    doc.data = comp;
    doc.data_len = comp_len;

    bp_val *dp = mk_dict(&arena, 4);
    dict_put(&arena, dp, "Predictor", mk_int(&arena, 15));
    dict_put(&arena, dp, "Columns", mk_int(&arena, W));
    dict_put(&arena, dp, "Colors", mk_int(&arena, 3));
    dict_put(&arena, dp, "BitsPerComponent", mk_int(&arena, 8));

    bp_val *d = mk_dict(&arena, 8);
    dict_put(&arena, d, "Width", mk_int(&arena, W));
    dict_put(&arena, d, "Height", mk_int(&arena, H));
    dict_put(&arena, d, "BitsPerComponent", mk_int(&arena, 8));
    dict_put(&arena, d, "ColorSpace", mk_name(&arena, "DeviceRGB"));
    dict_put(&arena, d, "Filter", mk_name(&arena, "FlateDecode"));
    dict_put(&arena, d, "DecodeParms", dp);
    bp_val *stm = mk_stream(&arena, d, 0, comp_len);

    int sw = 200, sh = 200;
    float *rgba = (float *)calloc((size_t)sw * (size_t)sh * 4u, sizeof(float));
    bp_surface surf = { .w = sw, .h = sh, .rgba = rgba, .premul = false };

    /* 1. Axis-aligned CTM */
    bp_mat ctm = { (double)sw, 0.0, 0.0, -(double)sh, 0.0, (double)sh };
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK(bp_render_image_xobject(&doc, &arena, stm, ctm, 1.0f, BP_BM_NORMAL, &surf, 4) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    printf("  Rendered 6.44 GB image in %.3f s!\n", elapsed);

    /* Verify quadrants:
     * (25, 25) -> Top-Left -> Red (1, 0, 0)
     * (175, 25) -> Top-Right -> Green (0, 1, 0)
     * (25, 175) -> Bot-Left -> Blue (0, 0, 1)
     * (175, 175) -> Bot-Right -> Yellow (1, 1, 0) */
    float *tl = rgba + (25 * sw + 25) * 4;
    float *tr = rgba + (25 * sw + 175) * 4;
    float *bl = rgba + (175 * sw + 25) * 4;
    float *br = rgba + (175 * sw + 175) * 4;
    CHECK(tl[0] > 0.99f && tl[1] < 0.01f && tl[2] < 0.01f && tl[3] > 0.99f);
    CHECK(tr[0] < 0.01f && tr[1] > 0.99f && tr[2] < 0.01f && tr[3] > 0.99f);
    CHECK(bl[0] < 0.01f && bl[1] < 0.01f && bl[2] > 0.99f && bl[3] > 0.99f);
    CHECK(br[0] > 0.99f && br[1] > 0.99f && br[2] < 0.01f && br[3] > 0.99f);

    /* 2. Test 90-degree rotated CTM on giant streaming path:
     * (0,0) -> (0,0) [Blue -> top-left]
     * (1,0) -> (0,200) [Yellow -> bot-left]
     * (0,1) -> (200,0) [Red -> top-right]
     * (1,1) -> (200,200) [Green -> bot-right] */
    memset(rgba, 0, (size_t)sw * (size_t)sh * 4u * sizeof(float));
    bp_mat ctm90 = { 0.0, (double)sh, (double)sw, 0.0, 0.0, 0.0 };
    CHECK(bp_render_image_xobject(&doc, &arena, stm, ctm90, 1.0f, BP_BM_NORMAL, &surf, 4) == 0);
    CHECK(tl[0] < 0.01f && tl[1] < 0.01f && tl[2] > 0.99f); /* Blue */
    CHECK(bl[0] > 0.99f && bl[1] > 0.99f && bl[2] < 0.01f); /* Yellow */
    CHECK(tr[0] > 0.99f && tr[1] < 0.01f && tr[2] < 0.01f); /* Red */
    CHECK(br[0] < 0.01f && br[1] > 0.99f && br[2] < 0.01f); /* Green */

    free(rgba);
    free(comp);
    bp_arena_free(&arena);
    printf("  PASS\n");
}

int main(void) {
    test_flate_decompress();
    test_decode_filters();
    test_normal_images();
    test_giant_streaming_image();
    printf("ALL bp_stream TESTS PASSED!\n");
    return 0;
}
