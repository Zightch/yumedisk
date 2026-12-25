add_executable(
    yumedisk-mkfs
    main.c
    cli.c
)

target_include_directories(
    yumedisk-mkfs
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MKFS_SOURCE_DIR}
    ${MKFS_PUBLIC_INCLUDE_DIR}
)

target_link_libraries(
    yumedisk-mkfs
    PRIVATE
    mkfs-loader
    mkfs-partition
    mkfs-fs
)

if (MINGW)
    target_link_options(
        yumedisk-mkfs
        PRIVATE
        -static
        -static-libgcc
    )
endif ()

set_target_properties(
    yumedisk-mkfs
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

mkfs_set_output_dirs(yumedisk-mkfs)
mkfs_apply_common_settings(yumedisk-mkfs)
