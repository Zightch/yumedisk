add_library(
    mkfs-fs
    STATIC
    format.c
    formatter.c
    layout.c
    partition.c
    util.c
    fat.c
    exfat.c
    ntfs.c
    ntfs/format.c
    ntfs/plan.c
    ntfs/record.c
    ntfs/tables.c
)

target_include_directories(
    mkfs-fs
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
    mkfs-fs
    PUBLIC
    mkfs-backend
)

set_target_properties(
    mkfs-fs
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

mkfs_apply_common_settings(mkfs-fs)
