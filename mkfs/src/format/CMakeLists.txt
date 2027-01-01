add_library(
    mkfs-format
    STATIC
    format.c
)

target_include_directories(
    mkfs-format
    PUBLIC
    ${MKFS_PUBLIC_INCLUDE_DIR}
)

target_link_libraries(
    mkfs-format
    PUBLIC
    mkfs-partition
    mkfs-fs
)

set_target_properties(
    mkfs-format
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

mkfs_set_output_dirs(mkfs-format)
mkfs_apply_common_settings(mkfs-format)
