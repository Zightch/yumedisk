cmake_minimum_required(VERSION 3.20)

project(imgfmt LANGUAGES C CXX)

option(IMGFMT_BUILD_SHARED "Build the shared imgfmt library." ON)
option(IMGFMT_BUILD_STATIC "Build the static imgfmt library." ON)
option(IMGFMT_BUILD_TESTS "Build the imgfmt interactive test shell." ON)

if (NOT IMGFMT_BUILD_SHARED AND NOT IMGFMT_BUILD_STATIC)
    message(FATAL_ERROR "At least one imgfmt library target must be enabled.")
endif ()
if (IMGFMT_BUILD_TESTS AND NOT IMGFMT_BUILD_STATIC)
    message(FATAL_ERROR "imgfmt-tests currently requires IMGFMT_BUILD_STATIC=ON.")
endif ()

function(imgfmt_apply_common_settings target)
    target_compile_features(${target} PUBLIC c_std_11)
    target_compile_definitions(
        ${target}
        PRIVATE
        _CRT_SECURE_NO_WARNINGS
        _FILE_OFFSET_BITS=64
    )

    if (MSVC)
        target_compile_options(
            ${target}
            PRIVATE
            /W4
        )
    else ()
        target_compile_options(
            ${target}
            PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
    endif ()
endfunction()

set(
    IMGFMT_PUBLIC_HEADERS
    include/img/img_api.h
    include/img/img_status.h
    include/img/img_io.h
    include/img/img_file.h
    include/img/img_format.h
    include/img/img_open.h
    include/imgfmt/imgfmt_vdi.h
)

set(
    IMGFMT_SOURCES
    src/img/img_io.c
    src/img/img_file.c
    src/img/img_open.c
    src/raw/imgfmt_raw.c
    src/vdi/imgfmt_vdi_compact.c
    src/vdi/imgfmt_vdi_open.c
    src/vdi/imgfmt_vdi_header.c
    src/vdi/imgfmt_vdi_io.c
    src/vdi/imgfmt_vdi_layout.c
    src/vdi/imgfmt_vdi_probe.c
    src/vdi/imgfmt_vdi_repair.c
)

function(imgfmt_configure_target target)
    target_include_directories(
        ${target}
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )

    set_target_properties(
        ${target}
        PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )

    imgfmt_apply_common_settings(${target})
endfunction()

if (IMGFMT_BUILD_STATIC)
    add_library(imgfmt-static STATIC ${IMGFMT_SOURCES} ${IMGFMT_PUBLIC_HEADERS})
    set_target_properties(
        imgfmt-static
        PROPERTIES
        OUTPUT_NAME imgfmt-static
    )
    imgfmt_configure_target(imgfmt-static)
endif ()

if (IMGFMT_BUILD_SHARED)
    add_library(imgfmt-shared SHARED ${IMGFMT_SOURCES} ${IMGFMT_PUBLIC_HEADERS})
    target_compile_definitions(
        imgfmt-shared
        PRIVATE
        IMGFMT_SHARED_BUILD
    )
    set_target_properties(
        imgfmt-shared
        PROPERTIES
        OUTPUT_NAME imgfmt
    )
    imgfmt_configure_target(imgfmt-shared)
endif ()

if (IMGFMT_BUILD_TESTS)
    add_subdirectory(tests/cmd)
endif ()
