# Third-Party Components

This directory contains single-header libraries vendored into `kret-pdf-engine`:

- **`stb_image.h`** by Sean Barrett: dual-licensed under Public Domain (Unlicense) or MIT. Used for JPEG/PNG image decoding.
- **`stb_truetype.h`** by Sean Barrett: dual-licensed under Public Domain (Unlicense) or MIT. Used for TrueType glyph outline extraction and rasterization.

At link time, `kret-pdf-engine` also links against the system `zlib` library (zlib license), `libm`, and `pthreads`.
