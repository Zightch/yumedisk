cmake_minimum_required(VERSION 3.20)

project(img_format LANGUAGES C)

option(IMG_FORMAT_BUILD_SHARED "Build the shared img-format library." ON)
option(IMG_FORMAT_BUILD_STATIC "Build the static img-format library." ON)

if (NOT IMG_FORMAT_BUILD_SHARED AND NOT IMG_FORMAT_BUILD_STATIC)
    message(FATAL_ERROR "At least one img-format library target must be enabled.")
endif ()

function(img_format_apply_common_settings target)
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
    IMG_FORMAT_PUBLIC_HEADERS
    include/img-format/img_api.h
    include/img-format/img_status.h
    include/img-format/img_io.h
    include/img-format/img_file.h
    include/img-format/imgfmt_raw.h
)

set(
    IMG_FORMAT_SOURCES
    src/img_io.c
    src/img_file.c
    src/raw/imgfmt_raw.c
)

function(img_format_configure_target target)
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

    img_format_apply_common_settings(${target})
endfunction()

if (IMG_FORMAT_BUILD_STATIC)
    add_library(img-format-static STATIC ${IMG_FORMAT_SOURCES} ${IMG_FORMAT_PUBLIC_HEADERS})
    set_target_properties(
        img-format-static
        PROPERTIES
        OUTPUT_NAME img-format-static
    )
    img_format_configure_target(img-format-static)
endif ()

if (IMG_FORMAT_BUILD_SHARED)
    add_library(img-format-shared SHARED ${IMG_FORMAT_SOURCES} ${IMG_FORMAT_PUBLIC_HEADERS})
    target_compile_definitions(
        img-format-shared
        PRIVATE
        IMGFMT_SHARED_BUILD
    )
    set_target_properties(
        img-format-shared
        PROPERTIES
        OUTPUT_NAME img-format
    )
    img_format_configure_target(img-format-shared)
endif ()
