cmake_minimum_required(VERSION 3.20)

project(mkfs LANGUAGES C)

function(mkfs_apply_common_settings target)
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

set(IMG_FORMAT_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(IMG_FORMAT_BUILD_STATIC ON CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../img-format ${CMAKE_CURRENT_BINARY_DIR}/img-format)

add_subdirectory(backend)
add_subdirectory(partition)
add_subdirectory(fs)
add_subdirectory(cmd)
