cmake_minimum_required(VERSION 3.22.1)

project(bestpdf_jni LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Supported Android ABIs: arm64-v8a, armeabi-v7a, x86_64
if(DEFINED ANDROID_ABI)
    if(NOT ANDROID_ABI MATCHES "^(arm64-v8a|armeabi-v7a|x86_64)$")
        message(WARNING "Untested ANDROID_ABI='${ANDROID_ABI}'; recommended: arm64-v8a, armeabi-v7a, x86_64")
    endif()
endif()

get_filename_component(BESTPDF_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

file(GLOB BESTPDF_ENGINE_SOURCES CONFIGURE_DEPENDS
    "${BESTPDF_ROOT}/engine/src/bp_*.c"
)

if(NOT BESTPDF_ENGINE_SOURCES)
    message(FATAL_ERROR "No BestPDF engine C sources found in ${BESTPDF_ROOT}/engine/src")
endif()

set(BESTPDF_COMMON_CFLAGS
    -O3
    -flto
    -Wall
    -Wextra
    -fvisibility=hidden
    -ffunction-sections
    -fdata-sections
    -D_POSIX_C_SOURCE=200809L
)

if(ANDROID_ABI STREQUAL "arm64-v8a")
    list(APPEND BESTPDF_COMMON_CFLAGS -march=armv8-a)
elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
    list(APPEND BESTPDF_COMMON_CFLAGS -mfpu=neon)
elseif(ANDROID_ABI STREQUAL "x86_64")
    list(APPEND BESTPDF_COMMON_CFLAGS -msse4.2)
endif()

set(BESTPDF_COMMON_LDFLAGS
    -flto
    -Wl,--gc-sections
    -Wl,--exclude-libs,ALL
)

add_library(bestpdf STATIC ${BESTPDF_ENGINE_SOURCES})
target_include_directories(bestpdf
    PUBLIC
        "${BESTPDF_ROOT}/engine/include"
    PRIVATE
        "${BESTPDF_ROOT}/engine/src"
        "${BESTPDF_ROOT}/engine/third_party"
)
target_compile_options(bestpdf PRIVATE ${BESTPDF_COMMON_CFLAGS})

add_library(bestpdf_jni SHARED
    "${CMAKE_CURRENT_SOURCE_DIR}/bestpdf_jni.c"
)
target_include_directories(bestpdf_jni
    PRIVATE
        "${BESTPDF_ROOT}/engine/include"
        "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_compile_options(bestpdf_jni PRIVATE ${BESTPDF_COMMON_CFLAGS})
target_link_options(bestpdf_jni PRIVATE ${BESTPDF_COMMON_LDFLAGS})

find_library(Z_LIB z)
find_library(LOG_LIB log)

if(NOT Z_LIB)
    set(Z_LIB z)
endif()
if(NOT LOG_LIB)
    set(LOG_LIB log)
endif()

target_link_libraries(bestpdf_jni
    PRIVATE
        bestpdf
        ${Z_LIB}
        m
        ${LOG_LIB}
)
