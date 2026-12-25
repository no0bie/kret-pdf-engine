#include "kret_pdf_engine.h"

#if defined(__has_include)
#  if __has_include(<jni.h>) && !defined(BESTPDF_USE_JNI_STUB)
#    include <jni.h>
#  else
#    include "jni_stub.h"
#  endif
#elif defined(BESTPDF_USE_JNI_STUB)
#  include "jni_stub.h"
#else
#  include <jni.h>
#endif

#if defined(__has_include)
#  if __has_include(<android/log.h>) && !defined(BESTPDF_USE_JNI_STUB)
#    include <android/log.h>
#    define BP_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "BestPdfJNI", __VA_ARGS__)
#  else
#    define BP_LOGE(...) ((void)0)
#  endif
#else
#  define BP_LOGE(...) ((void)0)
#endif

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==================== Handle & Numeric Helpers ==================== */

static inline bp_doc *bp_handle_to_doc(jlong handle) {
    if (handle == 0) {
        return NULL;
    }
    return (bp_doc *)(uintptr_t)(uint64_t)handle;
}

static inline jlong bp_doc_to_handle(bp_doc *doc) {
    return (jlong)(intptr_t)doc;
}

static inline double bp_safe_double(double v) {
    return isfinite(v) ? v : 0.0;
}

/* ==================== Growable JSON String Builder ==================== */

typedef struct bp_jstr {
    char *buf;
    size_t len;
    size_t cap;
    bool oom;
} bp_jstr;

static void jstr_init(bp_jstr *s, size_t initial_cap) {
    s->len = 0;
    s->cap = initial_cap ? initial_cap : 256u;
    s->buf = (char *)malloc(s->cap);
    s->oom = (s->buf == NULL);
    if (s->buf) {
        s->buf[0] = '\0';
    }
}

static void jstr_free(bp_jstr *s) {
    free(s->buf);
    s->buf = NULL;
    s->len = 0;
    s->cap = 0;
}

static bool jstr_reserve(bp_jstr *s, size_t extra) {
    if (s->oom) {
        return false;
    }
    if (extra > SIZE_MAX - s->len - 1u) {
        s->oom = true;
        return false;
    }
    size_t needed = s->len + extra + 1u;
    if (needed <= s->cap) {
        return true;
    }
    size_t new_cap = s->cap ? s->cap : 256u;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = needed;
            break;
        }
        new_cap *= 2u;
    }
    char *nb = (char *)realloc(s->buf, new_cap);
    if (!nb) {
        s->oom = true;
        return false;
    }
    s->buf = nb;
    s->cap = new_cap;
    return true;
}

static void jstr_append_raw(bp_jstr *s, const char *data, size_t n) {
    if (n == 0 || !jstr_reserve(s, n)) {
        return;
    }
    memcpy(s->buf + s->len, data, n);
    s->len += n;
    s->buf[s->len] = '\0';
}

static void jstr_append_char(bp_jstr *s, char c) {
    if (!jstr_reserve(s, 1u)) {
        return;
    }
    s->buf[s->len++] = c;
    s->buf[s->len] = '\0';
}

static void jstr_append_fmt(bp_jstr *s, const char *fmt, ...) {
    if (s->oom) {
        return;
    }
    char stack_buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n < sizeof(stack_buf)) {
        jstr_append_raw(s, stack_buf, (size_t)n);
        return;
    }
    if (!jstr_reserve(s, (size_t)n)) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(s->buf + s->len, s->cap - s->len, fmt, ap);
    va_end(ap);
    s->len += (size_t)n;
}

/* Append a UTF-8 string as a JSON string literal safe for JNI Modified UTF-8. */
static void jstr_append_json_str(bp_jstr *s, const char *src) {
    static const char hex[] = "0123456789abcdef";
    jstr_append_char(s, '"');
    if (!src) {
        jstr_append_char(s, '"');
        return;
    }

    const uint8_t *p = (const uint8_t *)src;
    while (*p && !s->oom) {
        uint8_t c = *p;
        if (c < 0x80u) {
            switch (c) {
                case '"':  jstr_append_raw(s, "\\\"", 2); break;
                case '\\': jstr_append_raw(s, "\\\\", 2); break;
                case '\b': jstr_append_raw(s, "\\b", 2); break;
                case '\f': jstr_append_raw(s, "\\f", 2); break;
                case '\n': jstr_append_raw(s, "\\n", 2); break;
                case '\r': jstr_append_raw(s, "\\r", 2); break;
                case '\t': jstr_append_raw(s, "\\t", 2); break;
                default:
                    if (c < 0x20u) {
                        char esc[6] = { '\\', 'u', '0', '0', hex[(c >> 4) & 0x0Fu], hex[c & 0x0Fu] };
                        jstr_append_raw(s, esc, 6);
                    } else {
                        jstr_append_char(s, (char)c);
                    }
                    break;
            }
            p++;
        } else if ((c & 0xE0u) == 0xC0u) {
            uint8_t c1 = p[1];
            if (c >= 0xC2u && (c1 & 0xC0u) == 0x80u) {
                jstr_append_raw(s, (const char *)p, 2);
                p += 2;
            } else {
                jstr_append_raw(s, "\\ufffd", 6);
                p++;
            }
        } else if ((c & 0xF0u) == 0xE0u) {
            uint8_t c1 = p[1];
            uint8_t c2 = (c1 ? p[2] : 0);
            bool valid = ((c1 & 0xC0u) == 0x80u) && ((c2 & 0xC0u) == 0x80u);
            if (valid && c == 0xE0u && c1 < 0xA0u) valid = false;
            if (valid && c == 0xEDu && c1 >= 0xA0u) valid = false;
            if (valid) {
                jstr_append_raw(s, (const char *)p, 3);
                p += 3;
            } else {
                jstr_append_raw(s, "\\ufffd", 6);
                p++;
            }
        } else if ((c & 0xF8u) == 0xF0u && c <= 0xF4u) {
            uint8_t c1 = p[1];
            uint8_t c2 = (c1 ? p[2] : 0);
            uint8_t c3 = (c2 ? p[3] : 0);
            bool valid = ((c1 & 0xC0u) == 0x80u) && ((c2 & 0xC0u) == 0x80u) && ((c3 & 0xC0u) == 0x80u);
            if (valid && c == 0xF0u && c1 < 0x90u) valid = false;
            if (valid && c == 0xF4u && c1 > 0x8Fu) valid = false;
            if (valid) {
                /* Emit surrogate pair so NewStringUTF never sees 4-byte UTF-8 under ART CheckJNI. */
                uint32_t cp = ((uint32_t)(c & 0x07u) << 18)
                            | ((uint32_t)(c1 & 0x3Fu) << 12)
                            | ((uint32_t)(c2 & 0x3Fu) << 6)
                            | (uint32_t)(c3 & 0x3Fu);
                uint32_t v = cp - 0x10000u;
                uint16_t hi = (uint16_t)(0xD800u + (v >> 10));
                uint16_t lo = (uint16_t)(0xDC00u + (v & 0x3FFu));
                jstr_append_fmt(s, "\\u%04x\\u%04x", (unsigned)hi, (unsigned)lo);
                p += 4;
            } else {
                jstr_append_raw(s, "\\ufffd", 6);
                p++;
            }
        } else {
            jstr_append_raw(s, "\\ufffd", 6);
            p++;
        }
    }
    jstr_append_char(s, '"');
}

static jstring jstr_finish(JNIEnv *env, bp_jstr *s) {
    if (s->oom || !s->buf) {
        jstr_free(s);
        return NULL;
    }
    jstring out = (*env)->NewStringUTF(env, s->buf);
    jstr_free(s);
    return out;
}

/* ==================== JNI Entrypoints ==================== */

JNIEXPORT jlong JNICALL
Java_com_bestpdf_engine_BestPdfEngine_nativeOpenFile(
    JNIEnv *env, jclass clazz, jstring path) {
    (void)clazz;
    if (!env || !path) {
        return 0;
    }

    const char *cpath = (*env)->GetStringUTFChars(env, path, NULL);
    if (!cpath) {
        return 0;
    }

    char err_buf[256];
    err_buf[0] = '\0';
    bp_doc *doc = bp_open_file(cpath, err_buf, sizeof(err_buf));
    if (!doc) {
        BP_LOGE("bp_open_file('%s') failed: %s", cpath, err_buf[0] ? err_buf : "unknown error");
    }

    (*env)->ReleaseStringUTFChars(env, path, cpath);
    return bp_doc_to_handle(doc);
}

JNIEXPORT void JNICALL
Java_com_bestpdf_engine_BestPdfEngine_nativeClose(
    JNIEnv *env, jclass clazz, jlong handle) {
    (void)env;
    (void)clazz;
    bp_doc *doc = bp_handle_to_doc(handle);
    if (doc) {
        bp_close(doc);
    }
}

JNIEXPORT jint JNICALL
Java_com_bestpdf_engine_BestPdfEngine_nativePageCount(
    JNIEnv *env, jclass clazz, jlong handle) {
    (void)env;
    (void)clazz;
    bp_doc *doc = bp_handle_to_doc(handle);
    if (!doc) {
        return -1;
    }
    return (jint)bp_page_count(doc);
}

JNIEXPORT jdoubleArray JNICALL
Java_com_bestpdf_engine_BestPdfEngine_nativePageBox(
    JNIEnv *env, jclass clazz, jlong handle, jint pageIdx) {
    (void)clazz;
    bp_doc *doc = bp_handle_to_doc(handle);
    if (!env || !doc || pageIdx < 0) {
        return NULL;
    }

    bp_page_box box;
    memset(&box, 0, sizeof(box));
    if (bp_page_info(doc, (int)pageIdx, &box) != 0) {
        return NULL;
    }

    jdoubleArray arr = (*env)->NewDoubleArray(env, 6);
    if (!arr) {
        return NULL;
    }

    jdouble vals[6] = {
        (jdouble)box.x0,
        (jdouble)box.y0,
        (jdouble)box.x1,
        (jdouble)box.y1,
        (jdouble)box.user_unit,
        (jdouble)box.rotate
    };
    (*env)->SetDoubleArrayRegion(env, arr, 0, 6, vals);
    return arr;
}

JNIEXPORT jint JNICALL
Java_com_bestpdf_engine_BestPdfEngine_nativeRenderTile(
    JNIEnv *env, jclass clazz,
    jlong handle, jint pageIdx, jint w, jint h,
    jboolean useViewport,
    jdouble vx0, jdouble vy0, jdouble vx1, jdouble vy1,
    jobject rgbaOut) {
    (void)clazz;
    bp_doc *doc = bp_handle_to_doc(handle);
    if (!env || !doc || pageIdx < 0 || w <= 0 || h <= 0 || !rgbaOut) {
        return -1;
    }

    uint64_t uw = (uint64_t)(uint32_t)w;
    uint64_t uh = (uint64_t)(uint32_t)h;
    if (uw > (uint64_t)SIZE_MAX / 4u / uh) {
        return -2;
    }
    uint64_t needed = uw * uh * 4u;

    void *dst = (*env)->GetDirectBufferAddress(env, rgbaOut);
    jlong cap = (*env)->GetDirectBufferCapacity(env, rgbaOut);
    if (!dst || cap < 0 || (uint64_t)cap < needed) {
        return -3;
    }

    bp_render_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.num_threads = 0;
    opts.use_viewport = (useViewport == JNI_TRUE) ? 1 : 0;
    opts.vx0 = (double)vx0;
    opts.vy0 = (double)vy0;
    opts.vx1 = (double)vx1;
    opts.vy1 = (double)vy1;
    opts.bg_rgba = 0xFFFFFFFFu;
    opts.font_dir = "/system/fonts";

    return (jint)bp_render_page(doc, (int)pageIdx, (int)w, (int)h, &opts, (uint8_t *)dst);
}

JNIEXPORT jstring JNICALL
Java_com_bestpdf_engine_BestPdfEngine_nativeExtractText(
    JNIEnv *env, jclass clazz, jlong handle, jint pageIdx) {
    (void)clazz;
    bp_doc *doc = bp_handle_to_doc(handle);
    if (!env || !doc || pageIdx < 0) {
        return NULL;
    }

    bp_text_span *spans = NULL;
    int count = 0;
    if (bp_extract_text(doc, (int)pageIdx, &spans, &count) != 0) {
        return NULL;
    }

    bp_jstr js;
    jstr_init(&js, count > 0 ? (size_t)count * 96u : 16u);
    jstr_append_char(&js, '[');
    for (int i = 0; i < count && !js.oom; i++) {
        if (i > 0) {
            jstr_append_char(&js, ',');
        }
        jstr_append_raw(&js, "{\"text\":", 8);
        jstr_append_json_str(&js, spans[i].text);
        jstr_append_fmt(&js,
                        ",\"x0\":%.6g,\"y0\":%.6g,\"x1\":%.6g,\"y1\":%.6g,\"fontSize\":%.6g}",
                        bp_safe_double(spans[i].x0),
                        bp_safe_double(spans[i].y0),
                        bp_safe_double(spans[i].x1),
                        bp_safe_double(spans[i].y1),
                        bp_safe_double(spans[i].font_size));
    }
    jstr_append_char(&js, ']');

    bp_free_text_spans(spans, count);
    return jstr_finish(env, &js);
}

JNIEXPORT jstring JNICALL
Java_com_bestpdf_engine_BestPdfEngine_nativeSearch(
    JNIEnv *env, jclass clazz, jlong handle, jstring query, jint maxHits) {
    (void)clazz;
    bp_doc *doc = bp_handle_to_doc(handle);
    if (!env || !doc || !query) {
        return NULL;
    }
    if (maxHits <= 0) {
        return (*env)->NewStringUTF(env, "[]");
    }

    const char *cquery = (*env)->GetStringUTFChars(env, query, NULL);
    if (!cquery) {
        return NULL;
    }
    if (cquery[0] == '\0') {
        (*env)->ReleaseStringUTFChars(env, query, cquery);
        return (*env)->NewStringUTF(env, "[]");
    }

    bp_search_hit *hits = NULL;
    int count = 0;
    int rc = bp_search_text(doc, cquery, &hits, &count, (int)maxHits);
    (*env)->ReleaseStringUTFChars(env, query, cquery);
    if (rc != 0) {
        return NULL;
    }

    bp_jstr js;
    jstr_init(&js, count > 0 ? (size_t)count * 160u : 16u);
    jstr_append_char(&js, '[');
    for (int i = 0; i < count && !js.oom; i++) {
        if (i > 0) {
            jstr_append_char(&js, ',');
        }
        jstr_append_fmt(&js, "{\"pageIdx\":%d,\"snippet\":", hits[i].page_idx);
        /* Guarantee NUL termination within fixed 256-byte snippet buffer. */
        char snippet_buf[256];
        memcpy(snippet_buf, hits[i].snippet, sizeof(snippet_buf));
        snippet_buf[sizeof(snippet_buf) - 1u] = '\0';
        jstr_append_json_str(&js, snippet_buf);
        jstr_append_fmt(&js,
                        ",\"x0\":%.6g,\"y0\":%.6g,\"x1\":%.6g,\"y1\":%.6g}",
                        bp_safe_double(hits[i].x0),
                        bp_safe_double(hits[i].y0),
                        bp_safe_double(hits[i].x1),
                        bp_safe_double(hits[i].y1));
    }
    jstr_append_char(&js, ']');

    bp_free_search_hits(hits);
    return jstr_finish(env, &js);
}

JNIEXPORT jstring JNICALL
Java_com_bestpdf_engine_BestPdfEngine_nativeGetOutlines(
    JNIEnv *env, jclass clazz, jlong handle, jint maxItems) {
    (void)clazz;
    bp_doc *doc = bp_handle_to_doc(handle);
    if (!env || !doc) {
        return NULL;
    }
    if (maxItems <= 0) {
        return (*env)->NewStringUTF(env, "[]");
    }

    bp_outline_item *items = NULL;
    int count = 0;
    if (bp_get_outlines(doc, &items, &count, (int)maxItems) != 0) {
        return NULL;
    }

    bp_jstr js;
    jstr_init(&js, count > 0 ? (size_t)count * 64u : 16u);
    jstr_append_char(&js, '[');
    for (int i = 0; i < count && !js.oom; i++) {
        if (i > 0) {
            jstr_append_char(&js, ',');
        }
        jstr_append_raw(&js, "{\"title\":", 9);
        jstr_append_json_str(&js, items[i].title);
        jstr_append_fmt(&js, ",\"pageIdx\":%d,\"level\":%d}",
                        items[i].page_idx, items[i].level);
    }
    jstr_append_char(&js, ']');

    bp_free_outlines(items, count);
    return jstr_finish(env, &js);
}

JNIEXPORT jstring JNICALL
Java_com_bestpdf_engine_BestPdfEngine_nativeGetAnnotations(
    JNIEnv *env, jclass clazz, jlong handle, jint pageIdx) {
    (void)clazz;
    bp_doc *doc = bp_handle_to_doc(handle);
    if (!env || !doc || pageIdx < 0) {
        return NULL;
    }

    bp_annot *annots = NULL;
    int count = 0;
    if (bp_get_annotations(doc, (int)pageIdx, &annots, &count) != 0) {
        return NULL;
    }

    bp_jstr js;
    jstr_init(&js, count > 0 ? (size_t)count * 128u : 16u);
    jstr_append_char(&js, '[');
    for (int i = 0; i < count && !js.oom; i++) {
        if (i > 0) {
            jstr_append_char(&js, ',');
        }
        jstr_append_raw(&js, "{\"subtype\":", 11);
        jstr_append_json_str(&js, annots[i].subtype);
        jstr_append_raw(&js, ",\"author\":", 10);
        jstr_append_json_str(&js, annots[i].author);
        jstr_append_raw(&js, ",\"contents\":", 12);
        jstr_append_json_str(&js, annots[i].contents);
        jstr_append_fmt(&js,
                        ",\"x0\":%.6g,\"y0\":%.6g,\"x1\":%.6g,\"y1\":%.6g,"
                        "\"color\":[%.4g,%.4g,%.4g]}",
                        bp_safe_double(annots[i].x0),
                        bp_safe_double(annots[i].y0),
                        bp_safe_double(annots[i].x1),
                        bp_safe_double(annots[i].y1),
                        bp_safe_double((double)annots[i].color[0]),
                        bp_safe_double((double)annots[i].color[1]),
                        bp_safe_double((double)annots[i].color[2]));
    }
    jstr_append_char(&js, ']');

    bp_free_annotations(annots, count);
    return jstr_finish(env, &js);
}
