cmake_minimum_required(VERSION 3.20)

project(yumedisk_mkfs LANGUAGES C)

add_executable(
    yumedisk-mkfs
    src/main.c
    src/cli.c
    src/io.c
    src/util.c
    src/layout.c
    src/partition.c
    src/backend.c
    src/fs_fat.c
    src/fs_exfat.c
    src/fs_ntfs.c
)

target_compile_features(yumedisk-mkfs PRIVATE c_std_11)

target_include_directories(
    yumedisk-mkfs
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(
    yumedisk-mkfs
    PRIVATE
    _CRT_SECURE_NO_WARNINGS
    _FILE_OFFSET_BITS=64
)

set_target_properties(
    yumedisk-mkfs
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

if (MINGW)
    target_link_options(
        yumedisk-mkfs
        PRIVATE
        -static
        -static-libstdc++
        -static-libgcc
    )
endif ()

if (MSVC)
    target_compile_options(
        yumedisk-mkfs
        PRIVATE
        /W4
    )
else ()
    target_compile_options(
        yumedisk-mkfs
        PRIVATE
        -Wall
        -Wextra
        -Wpedantic
    )
endif ()
