cmake_minimum_required(VERSION 3.22)
project(kret_pdf_engine VERSION 0.1.0 LANGUAGES C)

option(KRET_PDF_NATIVE_ARCH "Enable host CPU tuning (-mcpu=native / -march=native)" ON)
option(KRET_PDF_INSTALL "Enable install rules" ON)

find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)

add_library(kret_pdf_engine
    src/bp_font.c
    src/bp_cmap.c
    src/bp_cidmap.c
    src/bp_crypt.c
    src/bp_widths.c
    src/bp_encoding.c
    src/bp_embedded.c
    src/bp_cff.c
    src/bp_type1.c
    src/bp_jpx.c
    src/bp_fax.c
    src/bp_jbig2.c
    src/bp_docfonts.c
    src/bp_pagecache.c
    src/bp_prefetch.c
    src/bp_dlist.c
    src/bp_icc.c
    src/bp_layout.c
    src/bp_mesh_pat.c
    src/bp_par_flate.c
    src/bp_pool.c
    src/bp_pdf.c
    src/bp_ps.c
    src/bp_rast.c
    src/bp_render.c
    src/bp_save.c
    src/bp_form.c
    src/bp_sig.c
    src/bp_stream.c
)
add_library(kret_pdf_engine::kret_pdf_engine ALIAS kret_pdf_engine)

set_target_properties(kret_pdf_engine PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)

target_include_directories(kret_pdf_engine
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)

if(APPLE)
    target_compile_definitions(kret_pdf_engine PRIVATE _DARWIN_C_SOURCE)
endif()

# The public API has no __declspec(dllexport); export all symbols for a Windows
# DLL and keep the libkret_pdf_engine.dll name the web binding loads.
if(WIN32)
    set_target_properties(kret_pdf_engine PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
    get_target_property(KRET_PDF_TARGET_TYPE kret_pdf_engine TYPE)
    if(KRET_PDF_TARGET_TYPE STREQUAL "SHARED_LIBRARY")
        set_target_properties(kret_pdf_engine PROPERTIES PREFIX "lib")
    endif()
endif()

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(kret_pdf_engine PRIVATE
        -Wall
        -Wextra
        $<$<CONFIG:Release>:-O3>
        $<$<CONFIG:Release>:-ffast-math>
        $<$<CONFIG:Release>:-fno-finite-math-only>
    )
    if(KRET_PDF_NATIVE_ARCH)
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$")
            target_compile_options(kret_pdf_engine PRIVATE $<$<CONFIG:Release>:-mcpu=native>)
        else()
            target_compile_options(kret_pdf_engine PRIVATE $<$<CONFIG:Release>:-march=native>)
        endif()
    endif()
endif()

target_link_libraries(kret_pdf_engine PRIVATE ZLIB::ZLIB Threads::Threads OpenSSL::Crypto)
option(KRET_PDF_FREETYPE "Use FreeType for embedded PDF font outlines when available" ON)
if(KRET_PDF_FREETYPE)
    find_package(Freetype QUIET)
    if(Freetype_FOUND)
        target_compile_definitions(kret_pdf_engine PRIVATE BP_HAVE_FREETYPE)
        target_link_libraries(kret_pdf_engine PRIVATE Freetype::Freetype)
    else()
        target_compile_definitions(kret_pdf_engine PRIVATE BP_HAVE_STANDALONE_CFF)
    endif()
else()
    target_compile_definitions(kret_pdf_engine PRIVATE BP_HAVE_STANDALONE_CFF)
endif()

# Optional codecs and colour management. Each is used when the toggle is ON and
# the library is found; otherwise the corresponding module builds its stubs and
# the engine stays minimal. No TIFF toggle or library: the CCITT G3/G4 fax
# decoder in bp_fax.c is self contained.
option(KRET_PDF_OPENJPEG "Use OpenJPEG (libopenjp2) for JPEG 2000 / JPX images when available" ON)
if(KRET_PDF_OPENJPEG)
    find_package(OpenJPEG QUIET)
    if(TARGET OpenJPEG::OpenJPEG)
        set(KRET_PDF_OPENJPEG_LINK OpenJPEG::OpenJPEG)
    elseif(TARGET openjp2)
        # OpenJPEG's own CMake package names its imported target openjp2.
        set(KRET_PDF_OPENJPEG_LINK openjp2)
    endif()
    if(NOT KRET_PDF_OPENJPEG_LINK)
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(OPENJP2 QUIET IMPORTED_TARGET libopenjp2)
            if(OPENJP2_FOUND)
                set(KRET_PDF_OPENJPEG_LINK PkgConfig::OPENJP2)
            endif()
        endif()
    endif()
    if(KRET_PDF_OPENJPEG_LINK)
        target_compile_definitions(kret_pdf_engine PRIVATE BP_HAVE_OPENJPEG)
        target_link_libraries(kret_pdf_engine PRIVATE ${KRET_PDF_OPENJPEG_LINK})
    endif()
endif()

option(KRET_PDF_JBIG2DEC "Use jbig2dec (libjbig2dec) for JBIG2 images when available" ON)
if(KRET_PDF_JBIG2DEC)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(JBIG2DEC QUIET IMPORTED_TARGET jbig2dec)
        if(JBIG2DEC_FOUND)
            set(KRET_PDF_JBIG2DEC_LINK PkgConfig::JBIG2DEC)
        endif()
    endif()
    if(NOT KRET_PDF_JBIG2DEC_LINK)
        find_path(JBIG2DEC_INCLUDE_DIR NAMES jbig2.h)
        find_library(JBIG2DEC_LIBRARY NAMES jbig2dec)
        if(JBIG2DEC_INCLUDE_DIR AND JBIG2DEC_LIBRARY)
            set(KRET_PDF_JBIG2DEC_LINK ${JBIG2DEC_LIBRARY})
            set(KRET_PDF_JBIG2DEC_INCLUDE ${JBIG2DEC_INCLUDE_DIR})
        endif()
    endif()
    if(KRET_PDF_JBIG2DEC_LINK)
        target_compile_definitions(kret_pdf_engine PRIVATE BP_HAVE_JBIG2DEC)
        target_link_libraries(kret_pdf_engine PRIVATE ${KRET_PDF_JBIG2DEC_LINK})
        if(KRET_PDF_JBIG2DEC_INCLUDE)
            target_include_directories(kret_pdf_engine PRIVATE ${KRET_PDF_JBIG2DEC_INCLUDE})
        endif()
    endif()
endif()

option(KRET_PDF_LCMS2 "Use LittleCMS2 (lcms2) for ICCBased colour conversion when available" ON)
if(KRET_PDF_LCMS2)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LCMS2 QUIET IMPORTED_TARGET lcms2)
        if(LCMS2_FOUND)
            set(KRET_PDF_LCMS2_LINK PkgConfig::LCMS2)
        endif()
    endif()
    if(NOT KRET_PDF_LCMS2_LINK)
        find_path(LCMS2_INCLUDE_DIR NAMES lcms2.h)
        find_library(LCMS2_LIBRARY NAMES lcms2)
        if(LCMS2_INCLUDE_DIR AND LCMS2_LIBRARY)
            set(KRET_PDF_LCMS2_LINK ${LCMS2_LIBRARY})
            set(KRET_PDF_LCMS2_INCLUDE ${LCMS2_INCLUDE_DIR})
        endif()
    endif()
    if(KRET_PDF_LCMS2_LINK)
        target_compile_definitions(kret_pdf_engine PRIVATE BP_HAVE_LCMS2)
        target_link_libraries(kret_pdf_engine PRIVATE ${KRET_PDF_LCMS2_LINK})
        if(KRET_PDF_LCMS2_INCLUDE)
            target_include_directories(kret_pdf_engine PRIVATE ${KRET_PDF_LCMS2_INCLUDE})
        endif()
    endif()
endif()

option(KRET_PDF_LIBJPEG "Use libjpeg / libjpeg-turbo for fast DCT / CMYK JPEG decoding when available" ON)
if(KRET_PDF_LIBJPEG)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBJPEG QUIET IMPORTED_TARGET libjpeg)
        if(LIBJPEG_FOUND)
            set(KRET_PDF_LIBJPEG_LINK PkgConfig::LIBJPEG)
        endif()
    endif()
    if(NOT KRET_PDF_LIBJPEG_LINK)
        find_package(JPEG QUIET)
        if(JPEG_FOUND)
            set(KRET_PDF_LIBJPEG_LINK JPEG::JPEG)
        endif()
    endif()
    if(KRET_PDF_LIBJPEG_LINK)
        target_compile_definitions(kret_pdf_engine PRIVATE BP_HAVE_LIBJPEG)
        target_link_libraries(kret_pdf_engine PRIVATE ${KRET_PDF_LIBJPEG_LINK})
    endif()
endif()

if(NOT WIN32)
    target_link_libraries(kret_pdf_engine PRIVATE m)
endif()

if(KRET_PDF_INSTALL)
    include(GNUInstallDirs)
    install(TARGETS kret_pdf_engine
        EXPORT kret_pdf_engineTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
    install(FILES include/kret_pdf_engine.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(EXPORT kret_pdf_engineTargets
        NAMESPACE kret_pdf_engine::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/kret_pdf_engine
    )
endif()
