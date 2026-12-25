add_library(
    yumedisk-img-raw
    SHARED
    raw.c
)

target_include_directories(
    yumedisk-img-raw
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}/formats/common
)

target_link_libraries(
    yumedisk-img-raw
    PRIVATE
    mkfs-formats-common
)

if (MINGW)
    target_link_options(
        yumedisk-img-raw
        PRIVATE
        -static-libgcc
    )
endif ()

set_target_properties(
    yumedisk-img-raw
    PROPERTIES
    OUTPUT_NAME "yumedisk-img.raw"
    PREFIX ""
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden
)

mkfs_set_output_dirs(yumedisk-img-raw)
mkfs_apply_common_settings(yumedisk-img-raw)
