#define _POSIX_C_SOURCE 200809L
#include "bestpdf.h"
#include "../src/bp_internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib-ng.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

typedef struct mem_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
} mem_buf;

static void mb_append(mem_buf *b, const void *src, size_t n) {
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 4096;
        while (nc < b->len + n) nc *= 2;
        b->data = (uint8_t *)realloc(b->data, nc);
        CHECK(b->data != NULL);
        b->cap = nc;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void mb_append_str(mem_buf *b, const char *s) {
    mb_append(b, s, strlen(s));
}

static uint8_t *flate_compress_buf(const uint8_t *in, size_t in_len, size_t *out_len) {
    size_t bound = (size_t)zng_compressBound((uLong)in_len) + 64;
    uint8_t *out = (uint8_t *)malloc(bound);
    CHECK(out != NULL);
    zng_stream zs = {0};
    CHECK(zng_deflateInit(&zs, 6) == Z_OK);
    zs.next_in = (Bytef *)(uintptr_t)in;
    zs.avail_in = (uInt)in_len;
    zs.next_out = out;
    zs.avail_out = (uInt)bound;
    CHECK(zng_deflate(&zs, Z_FINISH) == Z_STREAM_END);
    *out_len = bound - (size_t)zs.avail_out;
    zng_deflateEnd(&zs);
    return out;
}

/* Build an in-memory PDF with an ObjStm + XRef stream and deep page tree (25 levels, 1/2/4 kids,
 * inherited MediaBox/Rotate overrides, hex-escaped /Page, and tricky decoy dicts). */
static void test_deep_tree_objstm_and_edge_cases(void) {
    /* Object numbering:
     * 1: Catalog
     * 2: Root /Pages (MediaBox [0 0 500 500], Rotate 90, 2 kids: page 3 and subtree 4)
     * 3: Leaf /Page (plain /Type /Page at start)
     * 4..27: 24-level chain of /Pages nodes, each with 2 kids: a leaf /Page and next /Pages
     *        except node 15 has Rotate 180 override + 4 kids (3 pages + next /Pages)
     *        node 27 has 1 kid (final leaf /Page)
     * Leaf pages: 3, 28..50 (23 chain leaves) + 51,52 (extra at node 15) + 53 (at node 27) = 27 pages
     * Decoys in same ObjStm (54..58) with /Subtype /Type /Page, /DR /Type /Page, string, nested dict, hex name
     * 59: ObjStm holding objects 2..58 (all except Catalog 1 and XRef 60)
     * 60: XRef stream
     */
    const int n_stm_objs = 57; /* objs 2..58 */
    int obj_ids[64];
    size_t obj_offs[64];
    mem_buf body = {0};
    mem_buf hdr = {0};

    int next_leaf = 28;
    /* Obj 2: root /Pages */
    obj_ids[0] = 2; obj_offs[0] = body.len;
    mb_append_str(&body, "<< /Type /Pages /MediaBox [0 0 500 500] /Rotate 90 /Kids [3 0 R 4 0 R] /Count 27 >>\n");

    /* Obj 3: leaf page 0 (/Type /Page first) */
    obj_ids[1] = 3; obj_offs[1] = body.len;
    mb_append_str(&body, "<< /Type /Page /Parent 2 0 R >>\n");

    /* Objs 4..27: chain of 24 /Pages nodes */
    int leaf_for_node[64];
    memset(leaf_for_node, 0, sizeof(leaf_for_node));
    for (int n = 4; n <= 27; n++) {
        obj_ids[n - 2] = n;
        obj_offs[n - 2] = body.len;
        char tmp[256];
        if (n < 27) {
            int l1 = next_leaf++;
            leaf_for_node[n] = l1;
            if (n == 15) {
                int l2 = next_leaf++;
                int l3 = next_leaf++;
                int rem = 27 - (n - 3) + 2;
                snprintf(tmp, sizeof(tmp),
                         "<< /Parent %d 0 R /Type /Pages /Rotate 180 /MediaBox [0 0 300 400] /Kids [%d 0 R %d 0 R %d 0 R %d 0 R] /Count %d >>\n",
                         n - 1, l1, l2, l3, n + 1, rem);
            } else {
                int rem = (n < 15) ? (27 - (n - 3)) : (27 - (n - 3) - 2);
                snprintf(tmp, sizeof(tmp),
                         "<< /Parent %d 0 R /Kids [%d 0 R %d 0 R] /Count %d /Type /Pages >>\n",
                         n - 1, l1, n + 1, rem);
            }
        } else {
            int l1 = next_leaf++;
            leaf_for_node[n] = l1;
            snprintf(tmp, sizeof(tmp),
                     "<< /Type /Pages /Parent 26 0 R /Kids [%d 0 R] /Count 1 >>\n", l1);
        }
        mb_append_str(&body, tmp);
    }

    /* Leaf pages 28..53 (26 pages) */
    for (int p = 28; p <= 53; p++) {
        obj_ids[p - 2] = p;
        obj_offs[p - 2] = body.len;
        char tmp[256];
        if (p == 28) {
            /* Hex-escaped /#50age name */
            snprintf(tmp, sizeof(tmp), "<< /Parent 4 0 R /Type /#50age >>\n");
        } else if (p == 29) {
            /* /Type /Page at END after MediaBox + Parent ref */
            snprintf(tmp, sizeof(tmp), "<< /Parent 5 0 R /MediaBox [0 0 200 200] /Type /Page >>\n");
        } else if (p == 51 || p == 52) {
            snprintf(tmp, sizeof(tmp), "<< /Parent 15 0 R /Type /Page >>\n");
        } else {
            snprintf(tmp, sizeof(tmp), "<< /Parent 4 0 R /Type /Page >>\n");
        }
        mb_append_str(&body, tmp);
    }

    /* Decoy objects 54..58: must NOT be treated as /Page or /Pages */
    obj_ids[52] = 54; obj_offs[52] = body.len;
    mb_append_str(&body, "<< /Subtype /Type /Page >>\n");
    obj_ids[53] = 55; obj_offs[53] = body.len;
    mb_append_str(&body, "<< /DR /Type /Page >>\n");
    obj_ids[54] = 56; obj_offs[54] = body.len;
    mb_append_str(&body, "<< /Title (hello /Type /Page) >>\n");
    obj_ids[55] = 57; obj_offs[55] = body.len;
    mb_append_str(&body, "<< /Sub << /Type /Page >> >>\n");
    obj_ids[56] = 58; obj_offs[56] = body.len;
    mb_append_str(&body, "<< /Type /Catalog /Pages 2 0 R >>\n");

    for (int i = 0; i < n_stm_objs; i++) {
        char pair[64];
        snprintf(pair, sizeof(pair), "%d %zu ", obj_ids[i], obj_offs[i]);
        mb_append_str(&hdr, pair);
    }
    size_t first_off = hdr.len;
    mem_buf stm_plain = {0};
    mb_append(&stm_plain, hdr.data, hdr.len);
    mb_append(&stm_plain, body.data, body.len);

    size_t stm_comp_len = 0;
    uint8_t *stm_comp = flate_compress_buf(stm_plain.data, stm_plain.len, &stm_comp_len);

    mem_buf pdf = {0};
    mb_append_str(&pdf, "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n");

    size_t off_1 = pdf.len;
    mb_append_str(&pdf, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");

    size_t off_59 = pdf.len;
    char objstm_hdr[256];
    snprintf(objstm_hdr, sizeof(objstm_hdr),
             "59 0 obj\n<< /Type /ObjStm /N %d /First %zu /Filter /FlateDecode /Length %zu >>\nstream\n",
             n_stm_objs, first_off, stm_comp_len);
    mb_append_str(&pdf, objstm_hdr);
    mb_append(&pdf, stm_comp, stm_comp_len);
    mb_append_str(&pdf, "\nendstream\nendobj\n");

    /* Build XRef stream 60 for objs 0..60 (W [1 4 2]) */
    const int n_xref = 61;
    uint8_t *xref_raw = (uint8_t *)calloc((size_t)n_xref, 7);
    CHECK(xref_raw != NULL);
    /* obj 0: free */
    xref_raw[0] = 0; xref_raw[5] = 0xFF; xref_raw[6] = 0xFF;
    /* obj 1: type 1 off_1 */
    xref_raw[7 + 0] = 1;
    xref_raw[7 + 1] = (uint8_t)(off_1 >> 24);
    xref_raw[7 + 2] = (uint8_t)(off_1 >> 16);
    xref_raw[7 + 3] = (uint8_t)(off_1 >> 8);
    xref_raw[7 + 4] = (uint8_t)(off_1);
    /* objs 2..58: type 2 in stm 59, idx 0..56 */
    for (int o = 2; o <= 58; o++) {
        uint8_t *e = xref_raw + o * 7;
        uint16_t idx = (uint16_t)(o - 2);
        e[0] = 2;
        e[4] = 59;
        e[5] = (uint8_t)(idx >> 8);
        e[6] = (uint8_t)(idx);
    }
    /* obj 59: type 1 off_59 */
    xref_raw[59 * 7 + 0] = 1;
    xref_raw[59 * 7 + 1] = (uint8_t)(off_59 >> 24);
    xref_raw[59 * 7 + 2] = (uint8_t)(off_59 >> 16);
    xref_raw[59 * 7 + 3] = (uint8_t)(off_59 >> 8);
    xref_raw[59 * 7 + 4] = (uint8_t)(off_59);

    size_t off_60 = pdf.len;
    xref_raw[60 * 7 + 0] = 1;
    xref_raw[60 * 7 + 1] = (uint8_t)(off_60 >> 24);
    xref_raw[60 * 7 + 2] = (uint8_t)(off_60 >> 16);
    xref_raw[60 * 7 + 3] = (uint8_t)(off_60 >> 8);
    xref_raw[60 * 7 + 4] = (uint8_t)(off_60);

    size_t xcomp_len = 0;
    uint8_t *xcomp = flate_compress_buf(xref_raw, (size_t)n_xref * 7u, &xcomp_len);
    char xhdr[256];
    snprintf(xhdr, sizeof(xhdr),
             "60 0 obj\n<< /Type /XRef /Size %d /W [1 4 2] /Root 1 0 R /Filter /FlateDecode /Length %zu >>\nstream\n",
             n_xref, xcomp_len);
    mb_append_str(&pdf, xhdr);
    mb_append(&pdf, xcomp, xcomp_len);
    mb_append_str(&pdf, "\nendstream\nendobj\nstartxref\n");
    char tail[64];
    snprintf(tail, sizeof(tail), "%zu\n%%%%EOF\n", off_60);
    mb_append_str(&pdf, tail);

    char err[256] = {0};
    bp_doc *doc = bp_open_memory(pdf.data, pdf.len, err, sizeof(err));
    CHECK(doc != NULL);
    CHECK(bp_page_count(doc) == 27);

    /* Resolve page 26 (index 26, deep at level 25 -> triggers bp_build_page_tree_index) */
    bp_page_box box;
    CHECK(bp_page_info(doc, 26, &box) == 0);
    CHECK(doc->tree_idx.built == true);
    CHECK(doc->tree_idx.count == 27);
    /* Page 26 is under node 15 which overrode MediaBox to [0 0 300 400] and Rotate to 180 */
    CHECK(fabs(box.x1 - 300.0) < 1e-6 && fabs(box.y1 - 400.0) < 1e-6);
    CHECK(box.rotate == 180);

    /* Page 0 (obj 3) inherits root MediaBox [0 0 500 500] and Rotate 90 */
    CHECK(bp_page_info(doc, 0, &box) == 0);
    CHECK(fabs(box.x1 - 500.0) < 1e-6 && fabs(box.y1 - 500.0) < 1e-6);
    CHECK(box.rotate == 90);

    /* Page 1 (obj 28, hex-escaped /#50age) */
    CHECK(bp_page_info(doc, 1, &box) == 0);
    CHECK(doc->tree_idx.page_objs[1] == 28);
    CHECK(box.rotate == 90);

    /* Page 2 (obj 29, own MediaBox [0 0 200 200], /Type /Page at end) */
    CHECK(bp_page_info(doc, 2, &box) == 0);
    CHECK(doc->tree_idx.page_objs[2] == 29);
    CHECK(fabs(box.x1 - 200.0) < 1e-6 && fabs(box.y1 - 200.0) < 1e-6);

    /* Verify decoys 54..57 were NOT included in page_objs */
    for (int i = 0; i < doc->tree_idx.count; i++) {
        CHECK(doc->tree_idx.page_objs[i] >= 3 && doc->tree_idx.page_objs[i] <= 53);
    }

    bp_close(doc);
    free(xcomp);
    free(xref_raw);
    free(stm_comp);
    free(stm_plain.data);
    free(hdr.data);
    free(body.data);
    free(pdf.data);
    printf("PASS: test_deep_tree_objstm_and_edge_cases\n");
}

static void test_infinito_smoke(void) {
    const char *path = "arena/out/singularidad_infinito.pdf";
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("SKIP: test_infinito_smoke (file not found)\n");
        return;
    }
    fclose(f);

    char err[256] = {0};
    bp_doc *doc = bp_open_file(path, err, sizeof(err));
    CHECK(doc != NULL);
    CHECK(bp_page_count(doc) == 1000000);

    bp_page_box b0, b982335, b999999;
    CHECK(bp_page_info(doc, 0, &b0) == 0);
    CHECK(bp_page_info(doc, 982334, &b982335) == 0);
    CHECK(bp_page_info(doc, 999998, &b999999) == 0);
    CHECK(doc->tree_idx.built == true);
    CHECK(doc->tree_idx.count == 1000000);
    CHECK(fabs(b0.x1 - 612.0) < 1e-6 && fabs(b0.y1 - 792.0) < 1e-6);
    CHECK(fabs(b982335.x1 - 612.0) < 1e-6 && fabs(b982335.y1 - 792.0) < 1e-6);
    CHECK(fabs(b999999.x1 - 595.0) < 1e-6 && fabs(b999999.y1 - 842.0) < 1e-6 && (b999999.rotate == 90 || b999999.rotate == 270));

    bp_close(doc);
    printf("PASS: test_infinito_smoke\n");
}

int main(void) {
    test_deep_tree_objstm_and_edge_cases();
    test_infinito_smoke();
    return 0;
}
