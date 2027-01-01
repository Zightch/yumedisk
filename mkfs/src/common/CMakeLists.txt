add_library(
    mkfs-common
    STATIC
    status.c
    util.c
)

target_include_directories(
    mkfs-common
    PUBLIC
    ${MKFS_SOURCE_DIR}/src/common
    ${MKFS_PUBLIC_INCLUDE_DIR}
)

set_target_properties(
    mkfs-common
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

mkfs_set_output_dirs(mkfs-common)
mkfs_apply_common_settings(mkfs-common)
