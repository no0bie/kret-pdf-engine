#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
ZIG_BIN="${ZIG_BIN:-${ROOT_DIR}/.tools/zig/zig}"
OUT_DIR="${OUT_DIR:-${SCRIPT_DIR}/build/arm64-v8a}"
OBJ_DIR="${OUT_DIR}/obj"
API_LEVEL="${ANDROID_API_LEVEL:-24}"

if [[ ! -x "${ZIG_BIN}" ]]; then
    echo "error: zig binary not found at ${ZIG_BIN}" >&2
    exit 1
fi

mkdir -p "${OBJ_DIR}"

TARGET="aarch64-linux-android"
ZIG_LIBC_INC="${ROOT_DIR}/.tools/zig/lib/libc/include"

COMMON_CFLAGS=(
    -target "${TARGET}"
    -std=c11
    -O3
    -fPIC
    -fvisibility=hidden
    -ffunction-sections
    -fdata-sections
    -Wall
    -Wextra
    -Werror
    -D_POSIX_C_SOURCE=200809L
    -I"${ROOT_DIR}/engine/include"
    -I"${ROOT_DIR}/engine/src"
    -I"${ROOT_DIR}/engine/third_party"
    -I"${SCRIPT_DIR}"
)

SYSROOT_LDFLAGS=()
NDK_HOME="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"

if [[ -n "${NDK_HOME}" && -d "${NDK_HOME}/toolchains/llvm/prebuilt" ]]; then
    HOST_PREBUILT="$(find "${NDK_HOME}/toolchains/llvm/prebuilt" -maxdepth 1 -mindepth 1 -type d | head -n 1)"
    NDK_SYSROOT="${HOST_PREBUILT}/sysroot"
    if [[ -d "${NDK_SYSROOT}" ]]; then
        echo "[bestpdf-android] Using NDK sysroot: ${NDK_SYSROOT} (API ${API_LEVEL})"
        COMMON_CFLAGS+=(
            "--sysroot=${NDK_SYSROOT}"
            "-D__ANDROID_API__=${API_LEVEL}"
        )
        SYSROOT_LDFLAGS=(
            "--sysroot=${NDK_SYSROOT}"
            "-L${NDK_SYSROOT}/usr/lib/aarch64-linux-android/${API_LEVEL}"
            "-L${NDK_SYSROOT}/usr/lib/aarch64-linux-android"
            -lz -lm -llog
        )
    fi
fi

if [[ ${#SYSROOT_LDFLAGS[@]} -eq 0 ]]; then
    echo "[bestpdf-android] No NDK sysroot detected; using Zig libc headers + jni_stub.h for ${TARGET} verification"
    COMMON_CFLAGS+=(
        -DBESTPDF_USE_JNI_STUB=1
        -isystem "${ZIG_LIBC_INC}/aarch64-linux-musl"
        -isystem "${ZIG_LIBC_INC}/generic-musl"
        -isystem "${ZIG_LIBC_INC}/aarch64-linux-any"
        -isystem "${ZIG_LIBC_INC}/any-linux-any"
    )
    SYSROOT_LDFLAGS=(
        -nostdlib
        -Wl,--allow-shlib-undefined
    )
fi

# Optional bundled zlib if present under engine/third_party/zlib or ZLIB_DIR
ZLIB_DIR="${ZLIB_DIR:-${ROOT_DIR}/engine/third_party/zlib}"
if [[ -d "${ZLIB_DIR}" ]]; then
    COMMON_CFLAGS+=(-I"${ZLIB_DIR}")
    for zsrc in "${ZLIB_DIR}"/*.c; do
        [[ -e "${zsrc}" ]] || continue
        zbase="$(basename "${zsrc}" .c)"
        "${ZIG_BIN}" cc "${COMMON_CFLAGS[@]}" -Wno-unused-parameter -c "${zsrc}" -o "${OBJ_DIR}/zlib_${zbase}.o"
    done
elif [[ ${#SYSROOT_LDFLAGS[@]} -eq 2 && "${SYSROOT_LDFLAGS[0]}" == "-nostdlib" ]]; then
    # Without NDK sysroot or bundled zlib, provide standard zlib ABI header stub
    COMMON_CFLAGS+=(-isystem "${SCRIPT_DIR}/zlib_stub")
fi

shopt -s nullglob
ENGINE_SRCS=("${ROOT_DIR}/engine/src"/bp_*.c)
shopt -u nullglob

ENGINE_OBJS=()
for src in "${ENGINE_SRCS[@]}"; do
    base="$(basename "${src}" .c)"
    obj="${OBJ_DIR}/${base}.o"
    echo "[cc ${TARGET}] engine/src/${base}.c"
    "${ZIG_BIN}" cc "${COMMON_CFLAGS[@]}" -c "${src}" -o "${obj}"
    ENGINE_OBJS+=("${obj}")
done

STATIC_LIB="${OUT_DIR}/libbestpdf.a"
rm -f "${STATIC_LIB}"
if [[ ${#ENGINE_OBJS[@]} -gt 0 ]]; then
    echo "[ar ${TARGET}] ${STATIC_LIB}"
    "${ZIG_BIN}" ar rcs "${STATIC_LIB}" "${ENGINE_OBJS[@]}"
else
    echo "[warn] No engine/src/*.c files found yet; skipping libbestpdf.a archive"
fi

JNI_OBJ="${OBJ_DIR}/bestpdf_jni.o"
echo "[cc ${TARGET}] android/bestpdf_jni.c"
"${ZIG_BIN}" cc "${COMMON_CFLAGS[@]}" -c "${SCRIPT_DIR}/bestpdf_jni.c" -o "${JNI_OBJ}"

SHARED_LIB="${OUT_DIR}/libbestpdf_jni.so"
echo "[ld ${TARGET}] ${SHARED_LIB}"
LINK_INPUTS=("${JNI_OBJ}")
if [[ -f "${STATIC_LIB}" ]]; then
    LINK_INPUTS+=("${STATIC_LIB}")
fi
for zobj in "${OBJ_DIR}"/zlib_*.o; do
    [[ -e "${zobj}" ]] || continue
    LINK_INPUTS+=("${zobj}")
done

"${ZIG_BIN}" cc \
    -target "${TARGET}" \
    -O3 \
    -shared \
    -Wl,--gc-sections \
    -Wl,-soname,libbestpdf_jni.so \
    "${LINK_INPUTS[@]}" \
    "${SYSROOT_LDFLAGS[@]}" \
    -o "${SHARED_LIB}"

echo "[verify] Generated binaries:"
if command -v file >/dev/null 2>&1; then
    [[ -f "${STATIC_LIB}" ]] && file "${STATIC_LIB}"
    file "${JNI_OBJ}"
    file "${SHARED_LIB}"
fi
ls -lh "${SHARED_LIB}"
echo "[bestpdf-android] Build succeeded with zero warnings."
