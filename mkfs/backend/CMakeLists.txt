add_library(
    mkfs-backend
    STATIC
    io/stdio_file.c
    status.c
    file/raw/raw.c
)

target_include_directories(
    mkfs-backend
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/io
    ${CMAKE_CURRENT_SOURCE_DIR}/file
    ${CMAKE_CURRENT_SOURCE_DIR}/file/raw
)

set_target_properties(
    mkfs-backend
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

mkfs_apply_common_settings(mkfs-backend)

target_link_libraries(
    mkfs-backend
    PUBLIC
    img-format-static
)
