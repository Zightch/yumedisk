add_executable(
    yumedisk-mkfs
    main.c
    cli.c
)

target_include_directories(
    yumedisk-mkfs
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(
    yumedisk-mkfs
    PRIVATE
    mkfs-backend
    mkfs-partition
    mkfs-fs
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

set_target_properties(
    yumedisk-mkfs
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/Debug
    RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/Release
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_BINARY_DIR}/RelWithDebInfo
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${CMAKE_BINARY_DIR}/MinSizeRel
)

mkfs_apply_common_settings(yumedisk-mkfs)
