#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ENG="$ROOT/engine"
BUILD_DIR="${BUILD_DIR:-$ENG/build}"

if [ -z "${CC:-}" ]; then
    if command -v gcc >/dev/null 2>&1; then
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

ZLIB_FLAGS=""
ZLIB_LD="-lz"
if [ "${USE_ZLIB_NG:-auto}" != "0" ]; then
    if printf '#include <zlib-ng.h>\nint main(void){return 0;}\n' | $CC -x c - -lz-ng -o /tmp/.bp_zng_check 2>/dev/null; then
        rm -f /tmp/.bp_zng_check
        ZLIB_FLAGS="-DBP_USE_ZLIB_NG"
        ZLIB_LD="-lz-ng"
    fi
fi

ARCH_FLAGS="${ARCH_FLAGS:--march=native}"
CFLAGS="-std=c11 -O3 ${ARCH_FLAGS} -ffast-math -fno-finite-math-only ${ZLIB_FLAGS} -Wall -Wextra -fPIC -I$ENG/include -I$ROOT/arena/medir/adaptadores"
LDFLAGS="${ZLIB_LD} -lm -lpthread"

mkdir -p "$BUILD_DIR"

SRCS=(bp_stream bp_par_flate bp_pdf bp_ps bp_mesh_pat bp_rast bp_render)
PIDS=()
for s in "${SRCS[@]}"; do
    $CC $CFLAGS -c "$ENG/src/${s}.c" -o "$BUILD_DIR/${s}.o" &
    PIDS+=($!)
done
for pid in "${PIDS[@]}"; do
    wait "$pid"
done

OBJS=()
for s in "${SRCS[@]}"; do
    OBJS+=("$BUILD_DIR/${s}.o")
done

$AR rcs "$BUILD_DIR/libbestpdf.a" "${OBJS[@]}"
$CC -shared "${OBJS[@]}" $LDFLAGS -o "$BUILD_DIR/libbestpdf.so"
$CC $CFLAGS "$ENG/src/bestpdf_arena.c" "$BUILD_DIR/libbestpdf.a" $LDFLAGS -o "$BUILD_DIR/bestpdf_arena"
echo "Built ($CC, $ZLIB_LD): $BUILD_DIR/libbestpdf.a, $BUILD_DIR/libbestpdf.so, $BUILD_DIR/bestpdf_arena"
