set(VMDK_SOURCES
    compact.c
    create.c
    descriptor.c
    discard.c
    disk.c
    extent.c
    host.c
    open.c
    parent.c
    repair.c
    resize.c
    sparse.c
)
add_library(yumedisk-img-vmdk SHARED ${VMDK_SOURCES})
if (WIN32)
    target_link_libraries(yumedisk-img-vmdk PRIVATE bcrypt)
endif ()
if (MKFS_BUILD_TESTS)
    add_library(mkfs-vmdk-test STATIC ${VMDK_SOURCES})
    target_include_directories(mkfs-vmdk-test PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(mkfs-vmdk-test PUBLIC mkfs-formats-common)
    if (WIN32)
        target_link_libraries(mkfs-vmdk-test PUBLIC bcrypt)
    endif ()
    set_target_properties(mkfs-vmdk-test PROPERTIES POSITION_INDEPENDENT_CODE ON)
    mkfs_apply_common_settings(mkfs-vmdk-test)
endif ()

target_include_directories(
    yumedisk-img-vmdk
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}/formats/common
)

target_link_libraries(
    yumedisk-img-vmdk
    PRIVATE
    mkfs-formats-common
)

if (MINGW)
    target_link_options(
        yumedisk-img-vmdk
        PRIVATE
        -static-libgcc
    )
endif ()

set_target_properties(
    yumedisk-img-vmdk
    PROPERTIES
    OUTPUT_NAME "yumedisk-img.vmdk"
    PREFIX ""
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden
)

mkfs_set_output_dirs(yumedisk-img-vmdk)
mkfs_apply_common_settings(yumedisk-img-vmdk)
