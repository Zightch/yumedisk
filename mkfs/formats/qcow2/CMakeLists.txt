set(
    SOURCES
    backing.c
    disk.c
    endian.c
    geometry.c
    header.c
    io.c
    mapping.c
    plugin.c
    refcount.c
    validate.c
)

add_library(yumedisk-img-qcow2 SHARED ${SOURCES})

if (MKFS_BUILD_TESTS)
    add_library(mkfs-qcow2-test STATIC ${SOURCES})
    target_include_directories(
        mkfs-qcow2-test
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(mkfs-qcow2-test PUBLIC mkfs-formats-common)
    set_target_properties(mkfs-qcow2-test PROPERTIES POSITION_INDEPENDENT_CODE ON)
    mkfs_apply_common_settings(mkfs-qcow2-test)
endif ()

target_include_directories(
    yumedisk-img-qcow2
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}/formats/common
)

target_link_libraries(
    yumedisk-img-qcow2
    PRIVATE
    mkfs-formats-common
)

if (MINGW)
    target_link_options(
        yumedisk-img-qcow2
        PRIVATE
        -static-libgcc
    )
endif ()

set_target_properties(
    yumedisk-img-qcow2
    PROPERTIES
    OUTPUT_NAME "yumedisk-img.qcow2"
    PREFIX ""
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden
)

mkfs_set_output_dirs(yumedisk-img-qcow2)
mkfs_apply_common_settings(yumedisk-img-qcow2)
