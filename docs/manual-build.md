# Manual build and static linking

`kret-pdf-engine` builds with either Make or CMake (3.22+) from the same sources and the same set of compile-time toggles. This page covers the toggles, a build without any optional library, and how to link a program against the static archive `libkret_pdf_engine.a`.

## Dependencies

Always required:

- A C11 compiler and toolchain (`make` + `ar`, or CMake 3.22+)
- `zlib` (`-lz`), `libm` (`-lm`), `pthreads` (`-lpthread`)
- OpenSSL 3.0 or newer, `libcrypto` (`-lcrypto`): required, not optional. Standard security handler password decryption uses OpenSSL's EVP ciphers (AES-128-CBC from the default provider; RC4-128 from the legacy provider, loaded privately by the engine) and EVP MD5. The cipher implementations are never hand-rolled.
- `pkg-config` (optional: only used to auto-detect the optional libraries and to print their link flags)

Optional, each enabled only when both its toggle is on and the library is found:

| Feature | Toggle (Make / CMake) | Macro | pkg-config package | Link flag |
| --- | --- | --- | --- | --- |
| Embedded PDF font outlines (FreeType) | `FREETYPE` / `KRET_PDF_FREETYPE` | `BP_HAVE_FREETYPE` | `freetype2` | `-lfreetype` |
| JPEG 2000 / JPX images (OpenJPEG `libopenjp2`) | `OPENJPEG` / `KRET_PDF_OPENJPEG` | `BP_HAVE_OPENJPEG` | `libopenjp2` | `-lopenjp2` |
| JBIG2 images (jbig2dec) | `JBIG2DEC` / `KRET_PDF_JBIG2DEC` | `BP_HAVE_JBIG2DEC` | `jbig2dec` | `-ljbig2dec` |
| ICCBased image colour conversion (LittleCMS2) | `LCMS2` / `KRET_PDF_LCMS2` | `BP_HAVE_LCMS2` | `lcms2` | `-llcms2` |

### Encrypted PDFs and OpenSSL

Opening an encrypted PDF is authorized-only: the caller supplies the password (or the empty password for documents that use one), and the engine validates it against the Standard security handler's `/U` and `/O` entries. There is no password recovery, guessing, bypass or fallback to a different document. Supported are the Standard security handler revision 2 with 40-bit RC4 (`/V 1 /R 2`, five-byte file key, `/Length` ignored as the spec defines it only for V 2 and 3), revision 3 with 128-bit RC4 (`/V 2`) and revision 4 with 128-bit RC4 or AES (`/V 4` with `/CFM /V2` or `/AESV2`), including `/EncryptMetadata false` for revision 4. AES-256 revisions 5 and 6, public-key handlers and other handlers are reported as unsupported.

With a user password, `/P` bit 5 (copy or extract text and graphics) or bit 2 (enable all permissions) is required by `bp_extract_text*`, `bp_extract_char_quads` and the search entry points; when both are clear those calls return an error/negative status and yield no text or hits. Page rendering and an owner-password session are not limited by the copy bit. Revisions 3 and 4 use the same rule.

The implementation is entirely in memory: file-backed documents are mapped read-only and decrypted on load into library-managed buffers; caller memory is never modified; no plaintext temporary file is written. Decrypted object strings are stored in the arena that holds the loaded object, and a decrypted stream exists only in the transient decode buffer that becomes the decoded stream returned to (and freed by) the caller. A private OpenSSL library context, created once per process, loads the default and legacy providers, so encryption support does not require a system-wide legacy-provider configuration and does not change the process-wide OpenSSL provider state.

`libcrypto` is therefore an unconditional dependency of both the static and shared builds. `find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)` supplies it to CMake, and the installed export records `OpenSSL::Crypto` for consumers.

There is no TIFF library dependency or toggle: the CCITT G3/G4 fax decoder in `src/bp_fax.c` is self-contained, so TIFF images need no external package.

The modules `src/bp_cidmap.c`, `src/bp_jpx.c`, `src/bp_fax.c`, `src/bp_jbig2.c`, `src/bp_layout.c`, `src/bp_docfonts.c`, `src/bp_pagecache.c` and `src/bp_icc.c` are always compiled. When an optional library is not found or its toggle is off, the matching module compiles its built-in fallback (stub) path and the engine still builds; only the feature provided by that library is unavailable.

`src/bp_docfonts.c` needs no toggle or external library: the per-document cache of decoded embedded-font programs it provides is created lazily on first use, bounded by default according to the document memory budget (8, 16 or 32 MiB total, 64 entries), trimmed by `bp_trim_caches()` and freed by `bp_close()`.

## Building with Make

```sh
make -j
```

This produces the static archive `build/libkret_pdf_engine.a` and the shared library `build/libkret_pdf_engine.so` (Linux) or `build/libkret_pdf_engine.dylib` (macOS). `make static` and `make shared` build only one of the two.

Toggles are ordinary make variables. Each defaults to `1` when `pkg-config` can see the library, and `0` otherwise:

```sh
# All optional libraries as auto-detected by pkg-config
make -j

# Minimal build: zlib, libm, pthreads and OpenSSL libcrypto only
make OPENJPEG=0 JBIG2DEC=0 FREETYPE=0 LCMS2=0 -j

# Force a library on, or off, regardless of pkg-config
make OPENJPEG=1 JBIG2DEC=0 -j
```

When pkg-config is not available on the target system, force the toggle on and supply the flags yourself:

```sh
make OPENJPEG=1 \
  OPENJPEG_CFLAGS=-I/usr/local/include/openjpeg-2.5 \
  OPENJPEG_LIBS="-L/usr/local/lib -lopenjp2" \
  JBIG2DEC=0 FREETYPE=0 LCMS2=0 -j
```

`OPENJPEG_CFLAGS`/`OPENJPEG_LIBS`, `JBIG2DEC_CFLAGS`/`JBIG2DEC_LIBS` and `LCMS2_CFLAGS`/`LCMS2_LIBS` default to `pkg-config --cflags` / `pkg-config --libs` of the package. `CFLAGS`, `LDFLAGS`, `LDLIBS` and `BUILD_DIR` can be overridden as before.

Object files are not rebuilt when a toggle changes: run `make clean` after switching any `FREETYPE`, `OPENJPEG`, `JBIG2DEC` or `LCMS2` value.

## Building with CMake

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

Without `-DBUILD_SHARED_LIBS=ON` the target `kret_pdf_engine` is the static archive `build/libkret_pdf_engine.a`; with `-DBUILD_SHARED_LIBS=ON` it is the shared library. The target is usable in-tree as `kret_pdf_engine::kret_pdf_engine` (via `add_subdirectory` or `FetchContent`).

CMake options:

- `KRET_PDF_FREETYPE` (default `ON`): use FreeType when `find_package(Freetype)` succeeds.
- `KRET_PDF_OPENJPEG` (default `ON`): use `libopenjp2` when `find_package(OpenJPEG)` or pkg-config `libopenjp2` succeeds.
- `KRET_PDF_JBIG2DEC` (default `ON`): use `libjbig2dec` when pkg-config `jbig2dec` succeeds, falling back to `find_path(jbig2.h)` / `find_library(jbig2dec)`.
- `KRET_PDF_LCMS2` (default `ON`): use LittleCMS2 when pkg-config `lcms2` succeeds, falling back to `find_path(lcms2.h)` / `find_library(lcms2)`.
- `KRET_PDF_NATIVE_ARCH` (default `ON`): host CPU tuning (`-mcpu=native` / `-march=native`) in Release builds.
- `KRET_PDF_INSTALL` (default `ON`): install rules and the exported target set.

Each optional toggle is `ON` by default, but the library is only linked if it is actually found; an option set to `OFF` never links or defines that library.

```sh
# Minimal static build
cmake -B build-min -DCMAKE_BUILD_TYPE=Release \
  -DKRET_PDF_FREETYPE=OFF -DKRET_PDF_OPENJPEG=OFF \
  -DKRET_PDF_JBIG2DEC=OFF -DKRET_PDF_LCMS2=OFF
cmake --build build-min --parallel

# Shared build with defaults
cmake -B build-shared -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON
cmake --build build-shared --parallel
```

After changing an option on the command line, re-run the `cmake -B ...` configure command before building.

## Static linking with the C compiler

The static archive does not pull its dependencies in: apart from the vendored header-only code compiled into its objects (`third_party/stb_image.h`, `stb_truetype.h`), zlib, libm, pthreads, OpenSSL `libcrypto` and any enabled optional library must be supplied on the link line. On Unix linkers the archive must come before the libraries it depends on:

```sh
cc app.c -Iinclude build/libkret_pdf_engine.a -lz -lm -lpthread -lcrypto -o app
```

That is the complete line for a minimal build (`OPENJPEG=0 JBIG2DEC=0 FREETYPE=0 LCMS2=0`, or the CMake minimal build above). The engine's public header `include/kret_pdf_engine.h` does not include any optional library header, so callers never need those `-I` flags; the OpenJPEG, FreeType, jbig2dec and LittleCMS2 headers are only needed while compiling the engine's own objects.

### Adding the optional libraries

If the archive was built with optional libraries enabled, add the link flags of each one that was linked. Ask pkg-config for them, or use the table above:

```sh
cc app.c -Iinclude build/libkret_pdf_engine.a \
  $(pkg-config --libs freetype2 libopenjp2 jbig2dec lcms2) \
  -lz -lm -lpthread -lcrypto -o app
```

Drop from that list any library that was not linked (toggle off, or not installed at build time). If you supplied custom flags through `OPENJPEG_LIBS`, `JBIG2DEC_LIBS` or `LCMS2_LIBS`, or built against libraries in a non-standard prefix, use the same `-L`/`-l` flags at the application link step and add the runtime library search path (`-Wl,-rpath,/path/to/lib`) for shared versions of those libraries.

On macOS the pthreads flag is not needed (`-lz`, `-lm` and `-lcrypto` resolve from the SDK or a Homebrew OpenSSL prefix), so the minimal line is:

```sh
cc app.c -Iinclude build/libkret_pdf_engine.a -lz -lm -lcrypto -o app
```

### Linking static third-party libraries

If the optional libraries themselves are static archives (for example a static OpenJPEG or jbig2dec, or a cross-build sysroot), their own transitive dependencies must be listed after them. `pkg-config --static --libs` prints that closure:

```sh
cc app.c -Iinclude build/libkret_pdf_engine.a \
  $(pkg-config --static --libs libopenjp2 jbig2dec freetype2 lcms2) \
  -lz -lm -lpthread -lcrypto -o app
```

CMake's `FindPkgConfig` module does not use the static closure, so when the third-party libraries are static archives link the application with the explicit compiler command above (or add the closure printed by `pkg-config --static --libs` to your target's link libraries).

### Platform notes

- Linux/glibc: `-lpthread` is a no-op on glibc 2.34 and newer but required on older ones. For a fully static executable add `-static` before the libraries; FreeType, jbig2dec and LittleCMS2 then also need their closures from `pkg-config --static --libs`.
- macOS: use `build/libkret_pdf_engine.a`; there is no separate `-lpthread`, and `-lz`/`-lm` come from the SDK.
- Windows (MinGW/MSYS2): pthreads is provided by the toolchain's `libwinpthread` package; pass the toolchain's equivalent of `-lpthread` and the zlib package's link flag.

## Linking through an installed CMake package

`cmake --install build --prefix /some/prefix` installs `libkret_pdf_engine.a` (or the shared library), `include/kret_pdf_engine.h` and the exported target set under `lib/cmake/kret_pdf_engine/`. The export carries the target's dependencies as link-only requirements, so a consumer project includes the targets file after finding the same packages:

```cmake
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)
# Add the packages the installed archive was built with, for example:
#   find_package(Freetype REQUIRED)
#   find_package(OpenJPEG REQUIRED)
#   find_package(PkgConfig REQUIRED)
#   pkg_check_modules(JBIG2DEC REQUIRED IMPORTED_TARGET jbig2dec)
#   pkg_check_modules(LCMS2 REQUIRED IMPORTED_TARGET lcms2)
include(/some/prefix/lib/cmake/kret_pdf_engine/kret_pdf_engineTargets.cmake)
add_executable(my_app main.c)
target_link_libraries(my_app PRIVATE kret_pdf_engine::kret_pdf_engine)
```

`OpenSSL::Crypto` and `Threads::Threads` are always recorded. The static archive's optional dependencies are recorded as the CMake targets that were found when the engine was configured (`Freetype::Freetype`, and for OpenJPEG `OpenJPEG::OpenJPEG`, `openjp2` or `PkgConfig::OPENJP2` depending on how it was found, `PkgConfig::JBIG2DEC` for jbig2dec, and `PkgConfig::LCMS2` for LittleCMS2), which is why the consumer calls the matching `find_package` for each of them first. For jbig2dec or LittleCMS2 found only through the `find_path`/`find_library` fallback the export records the plain library path or name instead. When the same project adds the engine through `add_subdirectory` or `FetchContent`, all dependencies are wired into the consuming target automatically with the `KRET_PDF_*` options above.
