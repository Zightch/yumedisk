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
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(
    mkfs-partition
    PUBLIC
    mkfs-backend
)

set_target_properties(
    mkfs-partition
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

mkfs_apply_common_settings(mkfs-partition)
