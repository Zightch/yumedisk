add_library(
    mkfs-partition
    STATIC
    layout.c
    table.c
    view.c
)

target_include_directories(
    mkfs-partition
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MKFS_SOURCE_DIR}
    ${MKFS_PUBLIC_INCLUDE_DIR}
)

set_target_properties(
    mkfs-partition
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

mkfs_apply_common_settings(mkfs-partition)
