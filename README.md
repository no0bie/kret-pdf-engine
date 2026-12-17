# BestPDF

From-scratch, MIT-licensed C11 ISO 32000-2 PDF rendering engine (pure CPU, zero MuPDF/PDFium/GPU dependencies), Android `arm64-v8a` JNI library, and interactive web reader with local Smart RAG assistant.

## Highlights

- **100% From-Scratch Pure-CPU C11 Engine** (`engine/src/bp_*.c`): zero MuPDF or PDFium dependencies, portable `#ifdef __AVX2__` fast paths with ARM64/scalar fallbacks, compiles cleanly with `-Wall -Wextra -Werror`.
- **PDF Arena Benchmark (`12/12 PASS`, Seed `774099248`, `0.15 / 255` Mean MAE across all 5 mathematical references):**
  - **Desktop (AMD Ryzen 9 5950X, 16c/32t):** **3.328 s** total Open+Draw (`3.353 s` wall, **174.6 MiB** Peak RSS) -> **1.80x faster** than Quijote PR #4 on Apple M5 (`5.99 s`), **4.44x faster** than LaminaPDF on Apple M5 (`14.79 s`), and **7.69x faster** than LaminaPDF on M1 Pro (`25.60 s`).
  - **Laptop reference (AMD Ryzen 7 5800U, 8c, prior to final CPU SIMD pass):** **6.332 s** total at **101.6 MiB** Peak RSS.
  - **Choked Zero-Swap Low-Spec Docker (`0.5 CPU`, 1 core, `0 swap`):**
    - **48 MiB RAM (`potato`):** **12/12 PASS** in **46.26 s** (`fractal` 76.5 ms / 23.2 MiB, `abismo` 2.31 s / 29.8 MiB, `malla` 5.96 s / 27.0 MiB, `gigapixel` 23.3 MiB).
    - **32 MiB RAM (`extreme32`):** **9/9 PASS** in **43.50 s** (`fractal` 15.8 MiB, `gigapixel` 17.2 MiB, `malla` 27.1 MiB, `abismo` 29.8 MiB).
    - **24 MiB RAM / 0.25-0.5 CPU:** `philosophy_of_physics_sample.pdf` draws in **3.0 ms** (13.2 MiB), `manual_ingenieria_1000p.pdf` in **7.1 ms**, and `plano_arquitectura_cad.pdf` (A0 CAD blueprint) in **~55 ms** (16.7 MiB).
- **Tight Cache Budgets (Zero Gigapixel Decoding Cache):**
  - Web server tile cache: **2 MiB max** (`web/server.py`).
  - Browser bitmap cache: **24 MiB max** desktop / **12 MiB** low-RAM (`web/app.js`).
  - C engine internal caches: RGBA8 premultiplied Form XObject cache (**64 MiB** desktop / **4-8 MiB** low-RAM), `ObjStm` cache (**16 MiB** desktop / **1-2 MiB** low-RAM), decoded gigapixel image cache (**0 bytes**, always streamed directly from disk).
- **Deep Zoom (`10x` to `100,000x`):** Viewport-culled Form XObjects, vector glyph outlines for >256 px text, early-stop parallel DEFLATE giant-image upscaling (`gigapixel 82x` top: **129 ms**, bottom: **1.47-1.71 s**), `Abismo 797x` in **305 ms**, `Malla 1000x` in **126 ms**, `CAD A0 32x` in **15 ms**.
- **Android `arm64-v8a` Ready (`android/`):** C11 JNI bridge (`bestpdf_jni.c`), Kotlin + Jetpack Compose tile engine (`BestPdfEngine.kt`), NDK `CMakeLists.txt`, and `build_android_arm64.sh` (verified zero warnings on `aarch64-linux-android`).

## Desktop Arena Results (Ryzen 9 5950X, 1000 px, Seed 774099248)

| Session | Page | Open | Draw | Total | CPU | Peak RSS | MAE | Status |
|---|---:|---:|---:|---:|---:|---:|---:|:---:|
| `fractal` portada | 1 | 79 us | 29.3 ms | 29.4 ms | 135.9 ms | 54.0 MiB | - | PASS |
| `gigapixel` portada | 1 | 89 us | 1.925 s | 1.926 s | 21.183 s | 174.6 MiB | - | PASS |
| `abismo` portada | 1 | 79 us | 394.3 ms | 394.3 ms | 2.205 s | 160.0 MiB | - | PASS |
| `malla` portada | 1 | 94 us | 333.1 ms | 333.2 ms | 3.970 s | 107.6 MiB | - | PASS |
| `infinito` portada | 1 | 74.0 ms | 25.0 ms | 99.0 ms | 191.0 ms | 68.4 MiB | - | PASS |
| `babel` portada | 1 | 88 us | 13.4 ms | 13.5 ms | 109.0 ms | 43.0 MiB | 0.05 | PASS |
| `oraculo` portada | 1 | 86 us | 31.1 ms | 31.2 ms | 260.5 ms | 63.4 MiB | 0.04 | PASS |
| `guiones` portada | 1 | 90 us | 12.6 ms | 12.7 ms | 21.5 ms | 63.4 MiB | 0.00 | PASS |
| `ovillo` portada | 1 | 80 us | 83.6 ms | 83.6 ms | 579.9 ms | 63.4 MiB | 0.61 | PASS |
| `infinito` aleatoria | 982,335 | 73.6 ms | 121.4 ms | 195.0 ms | 919.1 ms | 82.6 MiB | - | PASS |
| `infinito` honda | 999,999 | 74.7 ms | 119.1 ms | 193.9 ms | 937.3 ms | 74.7 MiB | - | PASS |
| `babel` zoom ($10^{20}\times$) | 2 | 92 us | 16.2 ms | 16.3 ms | 144.4 ms | 63.4 MiB | 0.07 | PASS |
| **TOTAL (12/12)** | - | **223.1 ms** | **3.105 s** | **3.328 s** | **30.656 s** | **174.6 MiB** | **0.15** | **12/12 PASS** |

## Quick Start

### 1. Build Native Engine (`libbestpdf.a`, `libbestpdf.so`, `bestpdf_arena`)
```bash
bash engine/build.sh
```
*(Uses `zlib-ng` when installed, otherwise falls back automatically to standard `zlib`.)*

### 2. Launch the Interactive Web Reader
```bash
python3 web/server.py --host 127.0.0.1 --port 8787
# Open http://127.0.0.1:8787
```
Sample PDFs (including the 1,000-page engineering manual and A0 CAD blueprint) are included in `web/samples/`.

### 3. Run the PDF Arena Benchmark Suite
Clone `pdf-arena` into `arena/` and generate the seeded PDFs:
```bash
git clone https://github.com/devruso-php-caca/pdf-arena arena
python3 arena/generar.py todos --out arena/out
python3 bench/run_bench.py
```

### 4. Run Low-Spec Zero-Swap Docker Benchmarks & E2E UX Audit
```bash
docker build -f bench/Dockerfile.lowspec -t bestpdf-lowspec:latest .
docker run --rm -v "$PWD:/workspace" -w /workspace bestpdf-lowspec:latest \
  bash -c "BUILD_DIR=/workspace/engine/build_lowspec bash /workspace/engine/build.sh"
python3 bench/lowspec_bench.py --profile potato
python3 bench/ux_e2e_audit.py http://127.0.0.1:8787
```

### 5. Cross-Compile for Android (`arm64-v8a`)
```bash
bash android/build_android_arm64.sh
```

## Project Layout

- `engine/include/bestpdf.h`: Public MIT C11 API (open, page metadata, full/tiled viewport rendering, text extraction, full-text search, outlines, annotations).
- `engine/src/bp_pdf.c`: `mmap` + `pread` PDF parser, cgroup/RAM auto-budgeting, 8-byte packed XRef, LRU `ObjStm` cache, parallel `ObjStm` degenerate page-tree indexer.
- `engine/src/bp_stream.c` & `bp_par_flate.c`: `zlib-ng`/zlib stream filters, up to 24-thread RFC 1951 wave-based parallel DEFLATE with early-stop, AVX2 marker resolution, SIMD RGB24 downsampler, and lock-free upscaled viewport streaming.
- `engine/src/bp_ps.c`: Optimizing Type 4 PostScript compiler, symbolic DAG canonicalization, loop rolling with early-exit & Brent cycle detection, 4-lane AVX2/FMA JIT with portable fallback.
- `engine/src/bp_mesh_pat.c`: Type 2/3 shadings, parallel-DEFLATE + AVX2 8-quad culled Type 5 Gouraud meshes, precision-preserving nested Type 1 tiling patterns up to $10^{20}\times$ zoom.
- `engine/src/bp_rast.c`: Double-precision paths, Y-band parallel analytical sub-pixel polygon accumulation, analytical sub-pixel dash coverage, ISO 32000-2 blend modes, `stb_truetype` bitmap & vector glyph rendering.
- `engine/src/bp_render.c` & `bestpdf_arena.c`: Parallel speculative content-stream tokenizer/fuser + streaming double-buffered interpreter, SWAR float parsing, RGBA8 Form/Shading/SMask cache, bounded text extraction/search, and PDF Arena `comun.h` adapter.
- `android/`: JNI bindings, Kotlin Compose wrapper, CMake NDK build, `arm64-v8a` cross-compile script.
- `web/`: Python `ctypes` server (`server.py`), sample PDF generators & samples (`samples/`), and vanilla HTML/CSS/JS reader (`index.html`, `style.css`, `app.js`).
- `bench/`: Desktop Arena runner (`run_bench.py`), zero-swap Docker low-spec benchmark suite (`lowspec_bench.py`, `Dockerfile.lowspec`, `lowspec_zoom_probe.c`), and full 14-PDF + deep-zoom E2E UX audit (`ux_e2e_audit.py`).
