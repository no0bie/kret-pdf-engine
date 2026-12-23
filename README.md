# kret-pdf-engine

From-scratch C11 ISO 32000-2 PDF rendering engine. Pure CPU, zero MuPDF, PDFium, or GPU dependencies (links only `zlib`, `libm`, and `pthreads`).

## Architecture

- `include/kret_pdf_engine.h`: Public C11 API (open from file or memory, page geometry, full-page and tiled viewport RGBA rendering, text extraction, search, outlines, annotations).
- `src/bp_pdf.c`: `mmap` + `pread` PDF parser, compact 8-byte XRef table, parallel `/Type /XRef` stream decoding, LRU `/ObjStm` cache, and parallel page-tree indexing for arbitrarily deep page trees.
- `src/bp_par_flate.c`: General RFC 1951 multi-threaded single-stream DEFLATE decompressor (12-bit Kraft block search, dynamic work stealing, SIMD literal resolution).
- `src/bp_stream.c`: Streaming PDF filters (`/FlateDecode`, `/ASCII85Decode`, `/ASCIIHexDecode`, `/RunLengthDecode`, PNG/TIFF predictors) and bounded-memory box-filtered giant image downsampling.
- `src/bp_ps.c`: PostScript Type 4 calculator compiler with structural loop recognition and native SIMD JIT (ARM64 NEON 2-lane and x86_64 AVX2 4-lane) with interpreter fallback.
- `src/bp_mesh_pat.c`: Streaming Type 5 Gouraud triangle meshes with parallel tile binning and double-precision recursive tiling pattern evaluation (`/PatternType 1`).
- `src/bp_rast.c`: Analytical coverage rasterizer, subpixel stroke and dash integration, transparency groups, and blend modes.
- `src/bp_render.c`: Chunked streaming content interpreter, projected-size Form XObject cache, and hierarchical bounding-box culling.

## Building

### With CMake (3.22+)
```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```
Links as the CMake target `kret_pdf_engine::kret_pdf_engine` (`FetchContent` or `find_package`).

### With Make
```sh
make -j
```
Produces `build/libkret_pdf_engine.a` and `build/libkret_pdf_engine.dylib` (macOS) or `build/libkret_pdf_engine.so` (Linux).

## C API Example

```c
#include "kret_pdf_engine.h"
#include <stdlib.h>

bp_doc *doc = bp_open_file("input.pdf", NULL, 0);
int pages = bp_page_count(doc);

bp_page_box box;
bp_page_info(doc, 0, &box);

int w = 1000, h = 1000;
uint8_t *rgba = malloc((size_t)w * (size_t)h * 4);
bp_render_opts opts = {0};
opts.bg_rgba = 0xFFFFFFFFu;
bp_render_page(doc, 0, w, h, &opts, rgba);

free(rgba);
bp_close(doc);
```

## Environment Variables

- `KRET_PDF_THREADS`: override worker thread count (default: auto-detected CPU count).
- `KRET_PDF_MEM_MB`: override memory budget in MiB (default: auto-detected from cgroup/system RAM).

## Third-Party Code

See [third_party/README.md](third_party/README.md).

## License

Copyright (c) 2026 no0bie.

`kret-pdf-engine` is licensed under the **GNU Affero General Public License v3.0 (AGPL-3.0)**. See [LICENSE](LICENSE) for the full terms.

If you want to use `kret-pdf-engine` in closed-source or proprietary software without AGPL-3.0 obligations, contact the maintainers for a commercial license.

