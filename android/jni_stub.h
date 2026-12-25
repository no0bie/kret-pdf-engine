#ifndef BESTPDF_JNI_STUB_H
#define BESTPDF_JNI_STUB_H

/*
 * Minimal C11 JNI type and function-table stub for compiling and unit-testing
 * BestPDF JNI bindings outside an Android NDK sysroot (e.g. via zig cc).
 * When <jni.h> is available in the NDK, bestpdf_jni.c includes <jni.h> instead.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define JNIEXPORT __attribute__((visibility("default")))
#else
#  define JNIEXPORT
#endif
#define JNICALL

#define JNI_FALSE 0
#define JNI_TRUE  1

#define JNI_OK    0
#define JNI_ERR   (-1)
#define JNI_VERSION_1_6 0x00010006

typedef uint8_t  jboolean;
typedef int8_t   jbyte;
typedef uint16_t jchar;
typedef int16_t  jshort;
typedef int32_t  jint;
typedef int64_t  jlong;
typedef float    jfloat;
typedef double   jdouble;
typedef jint     jsize;

typedef void   *jobject;
typedef jobject jclass;
typedef jobject jstring;
typedef jobject jarray;
typedef jarray  jbooleanArray;
typedef jarray  jbyteArray;
typedef jarray  jcharArray;
typedef jarray  jshortArray;
typedef jarray  jintArray;
typedef jarray  jlongArray;
typedef jarray  jfloatArray;
typedef jarray  jdoubleArray;
typedef jarray  jobjectArray;
typedef jobject jthrowable;
typedef jobject jweak;

struct JNINativeInterface_;
typedef const struct JNINativeInterface_ *JNIEnv;

struct JNINativeInterface_ {
    void *reserved0;
    void *reserved1;
    void *reserved2;
    void *reserved3;

    jint (JNICALL *GetVersion)(JNIEnv *env);
    jclass (JNICALL *FindClass)(JNIEnv *env, const char *name);
    jint (JNICALL *ThrowNew)(JNIEnv *env, jclass clazz, const char *msg);
    void (JNICALL *DeleteLocalRef)(JNIEnv *env, jobject obj);

    jstring (JNICALL *NewStringUTF)(JNIEnv *env, const char *utf);
    jsize (JNICALL *GetStringUTFLength)(JNIEnv *env, jstring str);
    const char *(JNICALL *GetStringUTFChars)(JNIEnv *env, jstring str, jboolean *isCopy);
    void (JNICALL *ReleaseStringUTFChars)(JNIEnv *env, jstring str, const char *chars);

    jdoubleArray (JNICALL *NewDoubleArray)(JNIEnv *env, jsize len);
    void (JNICALL *SetDoubleArrayRegion)(JNIEnv *env, jdoubleArray array, jsize start,
                                         jsize len, const jdouble *buf);

    void *(JNICALL *GetDirectBufferAddress)(JNIEnv *env, jobject buf);
    jlong (JNICALL *GetDirectBufferCapacity)(JNIEnv *env, jobject buf);
};

#ifdef __cplusplus
}
#endif

#endif /* BESTPDF_JNI_STUB_H */
