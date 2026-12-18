cmake_minimum_required(VERSION 3.22)
project(kret_pdf_engine VERSION 0.1.0 LANGUAGES C)

option(KRET_PDF_NATIVE_ARCH "Enable host CPU tuning (-mcpu=native / -march=native)" ON)
option(KRET_PDF_INSTALL "Enable install rules" ON)

find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

add_library(kret_pdf_engine
    src/bp_font.c
    src/bp_cmap.c
    src/bp_widths.c
    src/bp_encoding.c
    src/bp_embedded.c
    src/bp_mesh_pat.c
    src/bp_par_flate.c
    src/bp_pdf.c
    src/bp_ps.c
    src/bp_rast.c
    src/bp_render.c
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

target_link_libraries(kret_pdf_engine PRIVATE ZLIB::ZLIB Threads::Threads)
option(KRET_PDF_FREETYPE "Use FreeType for embedded PDF font outlines when available" ON)
if(KRET_PDF_FREETYPE)
    find_package(Freetype QUIET)
    if(Freetype_FOUND)
        target_compile_definitions(kret_pdf_engine PRIVATE BP_HAVE_FREETYPE)
        target_link_libraries(kret_pdf_engine PRIVATE Freetype::Freetype)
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
