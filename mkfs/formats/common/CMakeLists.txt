add_library(
    mkfs-formats-common
    STATIC
    file_ops.c
    path_policy.c
    text_encoding.c
)

if (NOT WIN32)
    find_package(Iconv REQUIRED)
    target_link_libraries(mkfs-formats-common PUBLIC Iconv::Iconv)
endif ()

target_include_directories(
    mkfs-formats-common
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MKFS_PUBLIC_INCLUDE_DIR}
)

set_target_properties(
    mkfs-formats-common
    PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden
    POSITION_INDEPENDENT_CODE ON
)

mkfs_apply_common_settings(mkfs-formats-common)
