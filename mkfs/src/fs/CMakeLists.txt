add_library(
    mkfs-fs
    STATIC
    formatter.c
    fat.c
    exfat.c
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
    ${MKFS_PUBLIC_INCLUDE_DIR}
)

target_link_libraries(
    mkfs-fs
    PUBLIC
    mkfs-common
)

set_target_properties(
    mkfs-fs
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

mkfs_set_output_dirs(mkfs-fs)
mkfs_apply_common_settings(mkfs-fs)
