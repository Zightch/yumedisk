add_library(
    mkfs-loader
    STATIC
    loader.c
    descriptor.c
    io.c
    discovery.c
    module.c
)

target_include_directories(
    mkfs-loader
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MKFS_SOURCE_DIR}
    ${MKFS_PUBLIC_INCLUDE_DIR}
)

target_link_libraries(
    mkfs-loader
    PUBLIC
    ${CMAKE_DL_LIBS}
)

set_target_properties(
    mkfs-loader
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

mkfs_apply_common_settings(mkfs-loader)
