#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ENG="$ROOT/engine"
BUILD_DIR="${BUILD_DIR:-$ENG/build}"

IS_WIN=0
IS_MAC=0
case "$(uname -s 2>/dev/null || echo unknown)" in
    MINGW*|MSYS*|CYGWIN*) IS_WIN=1 ;;
    Darwin) IS_MAC=1 ;;
esac

if [ -z "${CC:-}" ]; then
    if [ "$IS_WIN" = "1" ] && [ -x "/c/msys64/mingw64/bin/gcc.exe" ]; then
        export PATH="/c/msys64/mingw64/bin:$PATH"
        CC="/c/msys64/mingw64/bin/gcc.exe"
        AR="${AR:-/c/msys64/mingw64/bin/ar.exe}"
    elif [ "$IS_MAC" = "1" ] && command -v clang >/dev/null 2>&1; then
        CC="clang"
        AR="${AR:-ar}"
    elif command -v gcc >/dev/null 2>&1; then
        CC="gcc"
        AR="${AR:-ar}"
    elif command -v clang >/dev/null 2>&1; then
        CC="clang"
        AR="${AR:-ar}"
    else
        CC="$ROOT/.tools/zig/zig cc"
        AR="${AR:-$ROOT/.tools/zig/zig ar}"
    fi
else
    AR="${AR:-ar}"
fi

mkdir -p "$BUILD_DIR"

ZLIB_FLAGS=""
ZLIB_LD="-lz"
if [ "${USE_ZLIB_NG:-auto}" != "0" ]; then
    if printf '#include <zlib-ng.h>\nint main(void){return 0;}\n' | "$CC" -x c - -lz-ng -o "$BUILD_DIR/.bp_zng_check" 2>/dev/null; then
        rm -f "$BUILD_DIR/.bp_zng_check" "$BUILD_DIR/.bp_zng_check.exe"
        ZLIB_FLAGS="-DBP_USE_ZLIB_NG"
        ZLIB_LD="-lz-ng"
    fi
fi

if [ -z "${ARCH_FLAGS:-}" ]; then
    if [ "$IS_MAC" = "1" ] && [ "$(uname -m)" = "arm64" ]; then
        ARCH_FLAGS="-mcpu=native"
    else
        ARCH_FLAGS="-march=native"
    fi
fi
if [ "$IS_WIN" = "1" ]; then
    CFLAGS="-std=c11 -O3 ${ARCH_FLAGS} -ffast-math -fno-finite-math-only ${ZLIB_FLAGS} -Wall -Wextra -I$ENG/include -I$ROOT/arena/medir/adaptadores"
    LDFLAGS="-static-libgcc -Wl,-Bstatic ${ZLIB_LD} -lpthread -Wl,-Bdynamic -lm"
elif [ "$IS_MAC" = "1" ]; then
    CFLAGS="-std=c11 -O3 ${ARCH_FLAGS} -ffast-math -fno-finite-math-only -D_DARWIN_C_SOURCE ${ZLIB_FLAGS} -Wall -Wextra -fPIC -I$ENG/include -I$ROOT/arena/medir/adaptadores"
    LDFLAGS="${ZLIB_LD} -lm -lpthread"
else
    CFLAGS="-std=c11 -O3 ${ARCH_FLAGS} -ffast-math -fno-finite-math-only ${ZLIB_FLAGS} -Wall -Wextra -fPIC -I$ENG/include -I$ROOT/arena/medir/adaptadores"
    LDFLAGS="${ZLIB_LD} -lm -lpthread"
fi

SRCS=(bp_stream bp_par_flate bp_pdf bp_ps bp_mesh_pat bp_rast bp_render)
PIDS=()
for s in "${SRCS[@]}"; do
    "$CC" $CFLAGS -c "$ENG/src/${s}.c" -o "$BUILD_DIR/${s}.o" &
    PIDS+=($!)
done
for pid in "${PIDS[@]}"; do
    wait "$pid"
done

OBJS=()
for s in "${SRCS[@]}"; do
    OBJS+=("$BUILD_DIR/${s}.o")
done

"$AR" rcs "$BUILD_DIR/libbestpdf.a" "${OBJS[@]}"
if [ "$IS_WIN" = "1" ]; then
    "$CC" -shared "${OBJS[@]}" $LDFLAGS -o "$BUILD_DIR/libbestpdf.dll"
    "$CC" $CFLAGS "$ENG/src/bestpdf_arena.c" "$BUILD_DIR/libbestpdf.a" $LDFLAGS -o "$BUILD_DIR/bestpdf_arena.exe"
    echo "Built ($CC, $ZLIB_LD): $BUILD_DIR/libbestpdf.a, $BUILD_DIR/libbestpdf.dll, $BUILD_DIR/bestpdf_arena.exe"
elif [ "$IS_MAC" = "1" ]; then
    "$CC" -dynamiclib "${OBJS[@]}" $LDFLAGS -o "$BUILD_DIR/libbestpdf.dylib"
    "$CC" $CFLAGS "$ENG/src/bestpdf_arena.c" "$BUILD_DIR/libbestpdf.a" $LDFLAGS -o "$BUILD_DIR/bestpdf_arena"
    echo "Built ($CC, $ZLIB_LD): $BUILD_DIR/libbestpdf.a, $BUILD_DIR/libbestpdf.dylib, $BUILD_DIR/bestpdf_arena"
else
    "$CC" -shared "${OBJS[@]}" $LDFLAGS -o "$BUILD_DIR/libbestpdf.so"
    "$CC" $CFLAGS "$ENG/src/bestpdf_arena.c" "$BUILD_DIR/libbestpdf.a" $LDFLAGS -o "$BUILD_DIR/bestpdf_arena"
    echo "Built ($CC, $ZLIB_LD): $BUILD_DIR/libbestpdf.a, $BUILD_DIR/libbestpdf.so, $BUILD_DIR/bestpdf_arena"
fi
