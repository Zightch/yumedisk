set(VDI_SOURCES
    compact.c
    header.c
    host.c
    io.c
    journal/record.c
    journal/layout.c
    journal/transaction.c
    journal/recovery.c
    layout.c
    open.c
    parent.c
    repair.c
    resize.c
)
add_library(yumedisk-img-vdi SHARED ${VDI_SOURCES})
if (WIN32)
    target_link_libraries(yumedisk-img-vdi PRIVATE bcrypt)
endif ()
if (MKFS_BUILD_TESTS)
    add_library(mkfs-vdi-test STATIC ${VDI_SOURCES})
    target_include_directories(mkfs-vdi-test PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(mkfs-vdi-test PUBLIC mkfs-formats-common)
    if (WIN32)
        target_link_libraries(mkfs-vdi-test PUBLIC bcrypt)
    endif ()
    set_target_properties(mkfs-vdi-test PROPERTIES POSITION_INDEPENDENT_CODE ON)
    mkfs_apply_common_settings(mkfs-vdi-test)
endif ()

target_include_directories(
    yumedisk-img-vdi
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}/formats/common
)

target_link_libraries(
    yumedisk-img-vdi
    PRIVATE
    mkfs-formats-common
)

if (MINGW)
    target_link_options(
        yumedisk-img-vdi
        PRIVATE
        -static-libgcc
    )
endif ()

set_target_properties(
    yumedisk-img-vdi
    PROPERTIES
    OUTPUT_NAME "yumedisk-img.vdi"
    PREFIX ""
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden
)

mkfs_set_output_dirs(yumedisk-img-vdi)
mkfs_apply_common_settings(yumedisk-img-vdi)
