cmake_minimum_required(VERSION 3.18)

project(mkfs LANGUAGES C)

enable_testing()

option(MKFS_BUILD_TESTS "Build mkfs tests and test plugins." ON)

set(MKFS_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(MKFS_PUBLIC_INCLUDE_DIR
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../byteio/include
)

function(mkfs_apply_common_settings target)
    target_compile_features(${target} PUBLIC c_std_11)
    target_compile_definitions(
        ${target}
        PRIVATE
        _CRT_SECURE_NO_WARNINGS
        _FILE_OFFSET_BITS=64
    )

    if (MSVC)
        target_compile_options(${target} PRIVATE /utf-8 /W4)
    else ()
        target_compile_definitions(${target} PRIVATE _POSIX_C_SOURCE=200809L)
        target_compile_options(
            ${target}
            PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
    endif ()
endfunction()

function(mkfs_set_output_dirs target)
    set_target_properties(
        ${target}
        PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
        RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/Debug
        RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/Release
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_BINARY_DIR}/RelWithDebInfo
        RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${CMAKE_BINARY_DIR}/MinSizeRel
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
        LIBRARY_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/Debug
        LIBRARY_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/Release
        LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_BINARY_DIR}/RelWithDebInfo
        LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL ${CMAKE_BINARY_DIR}/MinSizeRel
        ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
        ARCHIVE_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/Debug
        ARCHIVE_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/Release
        ARCHIVE_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_BINARY_DIR}/RelWithDebInfo
        ARCHIVE_OUTPUT_DIRECTORY_MINSIZEREL ${CMAKE_BINARY_DIR}/MinSizeRel
    )
endfunction()

find_package(Threads REQUIRED)

add_subdirectory(src/common)
add_subdirectory(src/loader)
add_subdirectory(src/partition)
add_subdirectory(src/fs)
add_subdirectory(src/format)
add_subdirectory(formats/common)
add_subdirectory(formats/raw)
add_subdirectory(formats/vdi)
add_subdirectory(formats/vmdk)
add_subdirectory(formats/qcow2)
add_subdirectory(src/cmd)

if (MKFS_BUILD_TESTS)
    add_subdirectory(tests)
endif ()
