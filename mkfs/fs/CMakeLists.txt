add_library(
    mkfs-fs
    STATIC
    ../util.c
    formatter.c
    fat.c
    exfat.c
    ntfs.c
    ntfs/format.c
    ntfs/plan.c
    ntfs/record.c
    ntfs/tables.c
    ntfs/bitmap.c
    ntfs/boot.c
    ntfs/extents.c
    ntfs/index.c
    ntfs/logfile.c
    ntfs/mft.c
)

target_include_directories(
    mkfs-fs
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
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
