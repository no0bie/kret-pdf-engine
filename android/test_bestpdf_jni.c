#include "kret_pdf_engine.h"
#include "jni_stub.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* JNI entrypoints from bestpdf_jni.c */
JNIEXPORT jlong JNICALL Java_com_bestpdf_engine_BestPdfEngine_nativeOpenFile(JNIEnv *env, jclass clazz, jstring path);
JNIEXPORT void JNICALL Java_com_bestpdf_engine_BestPdfEngine_nativeClose(JNIEnv *env, jclass clazz, jlong handle);
JNIEXPORT jint JNICALL Java_com_bestpdf_engine_BestPdfEngine_nativePageCount(JNIEnv *env, jclass clazz, jlong handle);
JNIEXPORT jdoubleArray JNICALL Java_com_bestpdf_engine_BestPdfEngine_nativePageBox(JNIEnv *env, jclass clazz, jlong handle, jint pageIdx);
JNIEXPORT jint JNICALL Java_com_bestpdf_engine_BestPdfEngine_nativeRenderTile(
    JNIEnv *env, jclass clazz, jlong handle, jint pageIdx, jint w, jint h,
    jboolean useViewport, jdouble vx0, jdouble vy0, jdouble vx1, jdouble vy1, jobject rgbaOut);
JNIEXPORT jstring JNICALL Java_com_bestpdf_engine_BestPdfEngine_nativeExtractText(JNIEnv *env, jclass clazz, jlong handle, jint pageIdx);
JNIEXPORT jstring JNICALL Java_com_bestpdf_engine_BestPdfEngine_nativeSearch(JNIEnv *env, jclass clazz, jlong handle, jstring query, jint maxHits);
JNIEXPORT jstring JNICALL Java_com_bestpdf_engine_BestPdfEngine_nativeGetOutlines(JNIEnv *env, jclass clazz, jlong handle, jint maxItems);
JNIEXPORT jstring JNICALL Java_com_bestpdf_engine_BestPdfEngine_nativeGetAnnotations(JNIEnv *env, jclass clazz, jlong handle, jint pageIdx);

/* ==================== Mock BestPDF Engine ==================== */

struct bp_doc {
    int pages;
    int closed;
};

static int g_active_docs = 0;
static int g_utf_allocs = 0;

const char *bp_version(void) { return KRET_PDF_ENGINE_VERSION; }

bp_doc *bp_open_file(const char *path, char *err_buf, size_t err_cap) {
    if (!path || strcmp(path, "/bad/missing.pdf") == 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "file not found");
        return NULL;
    }
    bp_doc *d = (bp_doc *)calloc(1, sizeof(bp_doc));
    assert(d != NULL);
    d->pages = 5;
    g_active_docs++;
    return d;
}

bp_doc *bp_open_memory(const uint8_t *data, size_t len, char *err_buf, size_t err_cap) {
    (void)data; (void)len; (void)err_buf; (void)err_cap;
    return NULL;
}

void bp_close(bp_doc *doc) {
    if (doc) {
        assert(!doc->closed);
        doc->closed = 1;
        g_active_docs--;
        free(doc);
    }
}

int bp_page_count(const bp_doc *doc) {
    return doc ? doc->pages : 0;
}

int bp_page_info(bp_doc *doc, int page_idx, bp_page_box *out) {
    if (!doc || page_idx < 0 || page_idx >= doc->pages || !out) return -1;
    out->x0 = 0.0;
    out->y0 = 0.0;
    out->x1 = 612.0;
    out->y1 = 792.0;
    out->user_unit = 1.0;
    out->rotate = (page_idx == 1) ? 90 : 0;
    return 0;
}

int bp_render_page(bp_doc *doc, int page_idx, int wpx, int hpx,
                   const bp_render_opts *opts, uint8_t *rgba_out) {
    if (!doc || page_idx < 0 || page_idx >= doc->pages || wpx <= 0 || hpx <= 0 || !rgba_out) {
        return -1;
    }
    assert(opts != NULL);
    assert(opts->bg_rgba == 0xFFFFFFFFu);
    uint8_t marker = opts->use_viewport ? 0xAAu : 0x55u;
    size_t total = (size_t)wpx * (size_t)hpx * 4u;
    memset(rgba_out, marker, total);
    rgba_out[0] = (uint8_t)page_idx;
    rgba_out[1] = (uint8_t)(opts->vx0 * 100.0);
    return 0;
}

static char *dup_str(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    assert(p != NULL);
    memcpy(p, s, n + 1);
    return p;
}

int bp_extract_text(bp_doc *doc, int page_idx, bp_text_span **out_spans, int *out_count) {
    if (!doc || page_idx < 0 || !out_spans || !out_count) return -1;
    if (page_idx == 4) {
        *out_spans = NULL;
        *out_count = 0;
        return 0;
    }
    *out_count = 2;
    bp_text_span *sp = (bp_text_span *)calloc(2, sizeof(bp_text_span));
    assert(sp != NULL);
    /* Includes quotes, backslash, newline, 2-byte UTF-8, 4-byte emoji, and invalid 0xFF byte */
    sp[0].text = dup_str("Hi \"PDF\"\\\n\xC3\xA9\xF0\x9F\x98\x80\xFF");
    sp[0].x0 = 0.1; sp[0].y0 = 0.2; sp[0].x1 = 0.5; sp[0].y1 = 0.25;
    sp[0].font_size = 12.5;
    sp[1].text = dup_str("NaN test\t\x01");
    sp[1].x0 = NAN; sp[1].y0 = INFINITY; sp[1].x1 = 0.9; sp[1].y1 = 0.8;
    sp[1].font_size = 10.0;
    *out_spans = sp;
    return 0;
}

void bp_free_text_spans(bp_text_span *spans, int count) {
    if (!spans) return;
    for (int i = 0; i < count; i++) free(spans[i].text);
    free(spans);
}

int bp_search_text(bp_doc *doc, const char *query, bp_search_hit **out_hits,
                   int *out_count, int max_hits) {
    if (!doc || !query || !out_hits || !out_count) return -1;
    (void)max_hits;
    *out_count = 1;
    bp_search_hit *h = (bp_search_hit *)calloc(1, sizeof(bp_search_hit));
    assert(h != NULL);
    h[0].page_idx = 2;
    memset(h[0].snippet, 'A', sizeof(h[0].snippet)); /* Deliberately un-terminated 256 bytes */
    h[0].x0 = 0.2; h[0].y0 = 0.3; h[0].x1 = 0.4; h[0].y1 = 0.35;
    *out_hits = h;
    return 0;
}

void bp_free_search_hits(bp_search_hit *hits) { free(hits); }

int bp_get_outlines(bp_doc *doc, bp_outline_item **out_items, int *out_count, int max_items) {
    if (!doc || !out_items || !out_count) return -1;
    (void)max_items;
    *out_count = 2;
    bp_outline_item *it = (bp_outline_item *)calloc(2, sizeof(bp_outline_item));
    assert(it != NULL);
    it[0].title = dup_str("Chapter 1"); it[0].page_idx = 0; it[0].level = 0;
    it[1].title = dup_str("Section 1.1"); it[1].page_idx = 1; it[1].level = 1;
    *out_items = it;
    return 0;
}

void bp_free_outlines(bp_outline_item *items, int count) {
    if (!items) return;
    for (int i = 0; i < count; i++) free(items[i].title);
    free(items);
}

int bp_get_annotations(bp_doc *doc, int page_idx, bp_annot **out_annots, int *out_count) {
    if (!doc || page_idx < 0 || !out_annots || !out_count) return -1;
    *out_count = 1;
    bp_annot *a = (bp_annot *)calloc(1, sizeof(bp_annot));
    assert(a != NULL);
    a[0].subtype = dup_str("Highlight");
    a[0].author = NULL;
    a[0].contents = dup_str("Check \"this\"");
    a[0].x0 = 0.1; a[0].y0 = 0.1; a[0].x1 = 0.3; a[0].y1 = 0.2;
    a[0].color[0] = 1.0f; a[0].color[1] = 0.9f; a[0].color[2] = 0.0f;
    *out_annots = a;
    return 0;
}

void bp_free_annotations(bp_annot *annots, int count) {
    if (!annots) return;
    for (int i = 0; i < count; i++) {
        free(annots[i].subtype);
        free(annots[i].author);
        free(annots[i].contents);
    }
    free(annots);
}

/* ==================== Mock JNI Environment ==================== */

typedef struct mock_jstring {
    char *str;
} mock_jstring;

typedef struct mock_jdouble_array {
    jsize len;
    jdouble *data;
} mock_jdouble_array;

typedef struct mock_direct_buf {
    void *ptr;
    jlong cap;
} mock_direct_buf;

static jstring JNICALL mock_NewStringUTF(JNIEnv *env, const char *utf) {
    (void)env;
    mock_jstring *s = (mock_jstring *)malloc(sizeof(mock_jstring));
    assert(s != NULL);
    s->str = dup_str(utf ? utf : "");
    return (jstring)s;
}

static const char *JNICALL mock_GetStringUTFChars(JNIEnv *env, jstring str, jboolean *isCopy) {
    (void)env;
    if (isCopy) *isCopy = JNI_FALSE;
    if (!str) return NULL;
    g_utf_allocs++;
    return ((mock_jstring *)str)->str;
}

static void JNICALL mock_ReleaseStringUTFChars(JNIEnv *env, jstring str, const char *chars) {
    (void)env; (void)str; (void)chars;
    g_utf_allocs--;
}

static jdoubleArray JNICALL mock_NewDoubleArray(JNIEnv *env, jsize len) {
    (void)env;
    mock_jdouble_array *arr = (mock_jdouble_array *)malloc(sizeof(mock_jdouble_array));
    assert(arr != NULL);
    arr->len = len;
    arr->data = (jdouble *)calloc((size_t)len, sizeof(jdouble));
    assert(arr->data != NULL);
    return (jdoubleArray)arr;
}

static void JNICALL mock_SetDoubleArrayRegion(JNIEnv *env, jdoubleArray array, jsize start,
                                              jsize len, const jdouble *buf) {
    (void)env;
    mock_jdouble_array *arr = (mock_jdouble_array *)array;
    assert(arr != NULL && start >= 0 && start + len <= arr->len);
    memcpy(arr->data + start, buf, (size_t)len * sizeof(jdouble));
}

static void *JNICALL mock_GetDirectBufferAddress(JNIEnv *env, jobject buf) {
    (void)env;
    return buf ? ((mock_direct_buf *)buf)->ptr : NULL;
}

static jlong JNICALL mock_GetDirectBufferCapacity(JNIEnv *env, jobject buf) {
    (void)env;
    return buf ? ((mock_direct_buf *)buf)->cap : -1;
}

static void free_mock_jstr(jstring js) {
    if (!js) return;
    mock_jstring *s = (mock_jstring *)js;
    free(s->str);
    free(s);
}

static const struct JNINativeInterface_ g_mock_iface = {
    .NewStringUTF = mock_NewStringUTF,
    .GetStringUTFChars = mock_GetStringUTFChars,
    .ReleaseStringUTFChars = mock_ReleaseStringUTFChars,
    .NewDoubleArray = mock_NewDoubleArray,
    .SetDoubleArrayRegion = mock_SetDoubleArrayRegion,
    .GetDirectBufferAddress = mock_GetDirectBufferAddress,
    .GetDirectBufferCapacity = mock_GetDirectBufferCapacity
};

int main(void) {
    JNIEnv env_val = &g_mock_iface;
    JNIEnv *env = &env_val;

    mock_jstring bad_path = { "/bad/missing.pdf" };
    assert(Java_com_bestpdf_engine_BestPdfEngine_nativeOpenFile(env, NULL, (jstring)&bad_path) == 0);
    assert(g_utf_allocs == 0);

    mock_jstring good_path = { "/sdcard/sample.pdf" };
    jlong h = Java_com_bestpdf_engine_BestPdfEngine_nativeOpenFile(env, NULL, (jstring)&good_path);
    assert(h != 0);
    assert(g_active_docs == 1);
    assert(g_utf_allocs == 0);

    assert(Java_com_bestpdf_engine_BestPdfEngine_nativePageCount(env, NULL, 0) == -1);
    assert(Java_com_bestpdf_engine_BestPdfEngine_nativePageCount(env, NULL, h) == 5);

    jdoubleArray box_arr = Java_com_bestpdf_engine_BestPdfEngine_nativePageBox(env, NULL, h, 1);
    assert(box_arr != NULL);
    mock_jdouble_array *marr = (mock_jdouble_array *)box_arr;
    assert(marr->len == 6);
    assert(marr->data[2] == 612.0 && marr->data[3] == 792.0 && marr->data[5] == 90.0);
    free(marr->data);
    free(marr);
    assert(Java_com_bestpdf_engine_BestPdfEngine_nativePageBox(env, NULL, h, 99) == NULL);

    /* Render tile tests */
    uint8_t pixels[64 * 64 * 4];
    mock_direct_buf small_buf = { pixels, 100 };
    mock_direct_buf full_buf = { pixels, (jlong)sizeof(pixels) };

    assert(Java_com_bestpdf_engine_BestPdfEngine_nativeRenderTile(
               env, NULL, h, 0, 64, 64, JNI_FALSE, 0.0, 0.0, 1.0, 1.0, (jobject)&small_buf) == -3);
    jint ov_rc = Java_com_bestpdf_engine_BestPdfEngine_nativeRenderTile(
        env, NULL, h, 0, 0x40000000, 4, JNI_FALSE, 0.0, 0.0, 1.0, 1.0, (jobject)&full_buf);
    assert(ov_rc == ((SIZE_MAX <= UINT32_MAX) ? -2 : -3));

    assert(Java_com_bestpdf_engine_BestPdfEngine_nativeRenderTile(
               env, NULL, h, 2, 64, 64, JNI_TRUE, 0.25, 0.25, 0.75, 0.75, (jobject)&full_buf) == 0);
    assert(pixels[0] == 2 && pixels[1] == 25 && pixels[100] == 0xAAu);

    /* Text extraction JSON + Modified UTF-8 surrogate check */
    jstring text_js = Java_com_bestpdf_engine_BestPdfEngine_nativeExtractText(env, NULL, h, 0);
    assert(text_js != NULL);
    const char *text_json = ((mock_jstring *)text_js)->str;
    assert(strstr(text_json, "\"text\":\"Hi \\\"PDF\\\"\\\\\\n\xC3\xA9\\ud83d\\ude00\\ufffd\"") != NULL);
    assert(strstr(text_json, "\"text\":\"NaN test\\t\\u0001\",\"x0\":0,\"y0\":0") != NULL);
    free_mock_jstr(text_js);

    jstring empty_text = Java_com_bestpdf_engine_BestPdfEngine_nativeExtractText(env, NULL, h, 4);
    assert(strcmp(((mock_jstring *)empty_text)->str, "[]") == 0);
    free_mock_jstr(empty_text);

    /* Search JSON + 256-byte snippet NUL safety */
    mock_jstring empty_q = { "" };
    jstring s0 = Java_com_bestpdf_engine_BestPdfEngine_nativeSearch(env, NULL, h, (jstring)&empty_q, 10);
    assert(strcmp(((mock_jstring *)s0)->str, "[]") == 0);
    free_mock_jstr(s0);

    mock_jstring q = { "PDF" };
    jstring s1 = Java_com_bestpdf_engine_BestPdfEngine_nativeSearch(env, NULL, h, (jstring)&q, 10);
    assert(s1 != NULL);
    assert(strlen(((mock_jstring *)s1)->str) < 350);
    assert(strstr(((mock_jstring *)s1)->str, "\"pageIdx\":2") != NULL);
    free_mock_jstr(s1);
    assert(g_utf_allocs == 0);

    /* Outlines JSON */
    jstring out_js = Java_com_bestpdf_engine_BestPdfEngine_nativeGetOutlines(env, NULL, h, 100);
    assert(strstr(((mock_jstring *)out_js)->str, "\"title\":\"Chapter 1\",\"pageIdx\":0,\"level\":0") != NULL);
    free_mock_jstr(out_js);

    /* Annotations JSON */
    jstring ann_js = Java_com_bestpdf_engine_BestPdfEngine_nativeGetAnnotations(env, NULL, h, 0);
    assert(strstr(((mock_jstring *)ann_js)->str, "\"subtype\":\"Highlight\",\"author\":\"\"") != NULL);
    assert(strstr(((mock_jstring *)ann_js)->str, "\"contents\":\"Check \\\"this\\\"\"") != NULL);
    free_mock_jstr(ann_js);

    /* Close */
    Java_com_bestpdf_engine_BestPdfEngine_nativeClose(env, NULL, h);
    Java_com_bestpdf_engine_BestPdfEngine_nativeClose(env, NULL, 0);
    assert(g_active_docs == 0);

    printf("test_bestpdf_jni: ALL TESTS PASSED\n");
    return 0;
}
