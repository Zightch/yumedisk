enable_language(CXX)
find_package(Threads REQUIRED)

set(MKFS_TEST_OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR})
set(MKFS_TEST_PLUGIN_DIR ${CMAKE_CURRENT_BINARY_DIR}/plugins)

function(mkfs_set_test_output target dir)
    set_target_properties(
        ${target}
        PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${dir}
        RUNTIME_OUTPUT_DIRECTORY_DEBUG ${dir}
        RUNTIME_OUTPUT_DIRECTORY_RELEASE ${dir}
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${dir}
        RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${dir}
        LIBRARY_OUTPUT_DIRECTORY ${dir}
        LIBRARY_OUTPUT_DIRECTORY_DEBUG ${dir}
        LIBRARY_OUTPUT_DIRECTORY_RELEASE ${dir}
        LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO ${dir}
        LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL ${dir}
    )
endfunction()

function(mkfs_apply_test_settings target)
    target_compile_definitions(
        ${target}
        PRIVATE
        _CRT_SECURE_NO_WARNINGS
        _FILE_OFFSET_BITS=64
    )
    set_target_properties(
        ${target}
        PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    if (MSVC)
        target_compile_options(${target} PRIVATE /utf-8 /W4)
    else ()
        target_compile_definitions(${target} PRIVATE _POSIX_C_SOURCE=200809L)
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif ()
    if (MINGW)
        target_link_options(
            ${target}
            PRIVATE
            -static
            -static-libstdc++
            -static-libgcc
        )
    endif ()
endfunction()

add_library(
    mkfs-raw-test
    STATIC
    ../formats/raw/raw.c
)
target_include_directories(
    mkfs-raw-test
    PUBLIC
    ${MKFS_SOURCE_DIR}/formats/raw
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}/formats/common
)
target_link_libraries(mkfs-raw-test PUBLIC mkfs-formats-common)
set_target_properties(mkfs-raw-test PROPERTIES POSITION_INDEPENDENT_CODE ON)
mkfs_apply_common_settings(mkfs-raw-test)

function(mkfs_add_test_plugin_c target source output_name)
    add_library(${target} SHARED ${source})
    target_include_directories(${target} PRIVATE ${MKFS_PUBLIC_INCLUDE_DIR})
    set_target_properties(
        ${target}
        PROPERTIES
        OUTPUT_NAME ${output_name}
        PREFIX ""
        C_VISIBILITY_PRESET hidden
    )
    mkfs_set_test_output(${target} ${MKFS_TEST_PLUGIN_DIR})
    if (MINGW)
        target_link_options(${target} PRIVATE -static-libgcc)
    endif ()
    mkfs_apply_common_settings(${target})
endfunction()

mkfs_add_test_plugin_c(yumedisk-img-mock plugins/mock_c.c "yumedisk-img.mock")
mkfs_add_test_plugin_c(yumedisk-img-noext plugins/mock_c.c "yumedisk-img.noext")
target_compile_definitions(yumedisk-img-noext PRIVATE MOCK_NO_EXTENSIONS)
mkfs_add_test_plugin_c(yumedisk-img-segmented plugins/segmented.c "yumedisk-img.segmented")
mkfs_add_test_plugin_c(yumedisk-img-badabi plugins/badabi.c "yumedisk-img.badabi")
mkfs_add_test_plugin_c(yumedisk-img-badsize plugins/badsize.c "yumedisk-img.badsize")
mkfs_add_test_plugin_c(yumedisk-img-badentry plugins/badentry.c "yumedisk-img.badentry")
mkfs_add_test_plugin_c(yumedisk-img-badext plugins/badext.c "yumedisk-img.badext")

add_library(yumedisk-img-mockcpp SHARED plugins/mock_cpp.cpp)
target_include_directories(yumedisk-img-mockcpp PRIVATE ${MKFS_PUBLIC_INCLUDE_DIR})
set_target_properties(
    yumedisk-img-mockcpp
    PROPERTIES
    OUTPUT_NAME "yumedisk-img.mockcpp"
    PREFIX ""
    C_VISIBILITY_PRESET hidden
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_definitions(yumedisk-img-mockcpp PRIVATE _CRT_SECURE_NO_WARNINGS _FILE_OFFSET_BITS=64)
if (MSVC)
    target_compile_options(yumedisk-img-mockcpp PRIVATE /utf-8 /W4)
else ()
    target_compile_options(yumedisk-img-mockcpp PRIVATE -Wall -Wextra -Wpedantic)
endif ()
if (MINGW)
    target_link_options(yumedisk-img-mockcpp PRIVATE -static -static-libgcc -static-libstdc++)
endif ()
mkfs_set_test_output(yumedisk-img-mockcpp ${MKFS_TEST_PLUGIN_DIR})

add_executable(mkfs-raw-tests raw_tests.cpp)
target_include_directories(mkfs-raw-tests PRIVATE ${MKFS_PUBLIC_INCLUDE_DIR})
target_link_libraries(mkfs-raw-tests PRIVATE mkfs-raw-test Threads::Threads)
mkfs_apply_test_settings(mkfs-raw-tests)
mkfs_set_test_output(mkfs-raw-tests ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-vdi-tests vdi_tests.cpp journal_tests.cpp)
target_include_directories(
    mkfs-vdi-tests
    PRIVATE
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}/formats/vdi
    ${MKFS_SOURCE_DIR}/formats/common
)
target_link_libraries(mkfs-vdi-tests PRIVATE mkfs-vdi-test Threads::Threads)
mkfs_apply_test_settings(mkfs-vdi-tests)
mkfs_set_test_output(mkfs-vdi-tests ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-vmdk-tests vmdk_tests.cpp)
target_include_directories(
    mkfs-vmdk-tests
    PRIVATE
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}/formats/vmdk
    ${MKFS_SOURCE_DIR}/formats/common
)
target_link_libraries(mkfs-vmdk-tests PRIVATE mkfs-vmdk-test Threads::Threads)
mkfs_apply_test_settings(mkfs-vmdk-tests)
mkfs_set_test_output(mkfs-vmdk-tests ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-qcow2-tests qcow2_tests.cpp)
target_include_directories(
    mkfs-qcow2-tests
    PRIVATE
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}/formats/qcow2
    ${MKFS_SOURCE_DIR}/formats/common
)
target_link_libraries(mkfs-qcow2-tests PRIVATE mkfs-qcow2-test Threads::Threads)
mkfs_apply_test_settings(mkfs-qcow2-tests)
mkfs_set_test_output(mkfs-qcow2-tests ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-partition-tests partition_tests.cpp)
target_include_directories(mkfs-partition-tests PRIVATE ${MKFS_PUBLIC_INCLUDE_DIR} ${MKFS_SOURCE_DIR}/src/common)
target_link_libraries(mkfs-partition-tests PRIVATE mkfs-partition)
mkfs_apply_test_settings(mkfs-partition-tests)
mkfs_set_test_output(mkfs-partition-tests ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-fs-tests fs_tests.cpp)
target_include_directories(mkfs-fs-tests PRIVATE ${MKFS_PUBLIC_INCLUDE_DIR} ${MKFS_SOURCE_DIR}/src/common)
target_link_libraries(mkfs-fs-tests PRIVATE mkfs-fs mkfs-partition)
mkfs_apply_test_settings(mkfs-fs-tests)
mkfs_set_test_output(mkfs-fs-tests ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-format-tests format_tests.cpp)
target_include_directories(mkfs-format-tests PRIVATE ${MKFS_PUBLIC_INCLUDE_DIR} ${MKFS_SOURCE_DIR}/src/common)
target_link_libraries(mkfs-format-tests PRIVATE mkfs-format)
mkfs_apply_test_settings(mkfs-format-tests)
mkfs_set_test_output(mkfs-format-tests ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-format-provider-test format_provider_test.c)
target_include_directories(
    mkfs-format-provider-test
    PRIVATE
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}/../byteio/tests
)
target_link_libraries(mkfs-format-provider-test PRIVATE mkfs-format ${CMAKE_DL_LIBS})
mkfs_apply_common_settings(mkfs-format-provider-test)
mkfs_set_test_output(mkfs-format-provider-test ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-minimal-format-example ../examples/minimal-format/main.c)
target_include_directories(mkfs-minimal-format-example PRIVATE ${MKFS_PUBLIC_INCLUDE_DIR})
target_link_libraries(mkfs-minimal-format-example PRIVATE mkfs-format)
mkfs_apply_test_settings(mkfs-minimal-format-example)
mkfs_set_test_output(mkfs-minimal-format-example ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-loader-tests loader_tests.cpp)
target_include_directories(
    mkfs-loader-tests
    PRIVATE
    ${MKFS_PUBLIC_INCLUDE_DIR}
    ${MKFS_SOURCE_DIR}
    ${MKFS_SOURCE_DIR}/src
    ${MKFS_SOURCE_DIR}/src/loader
)
target_link_libraries(mkfs-loader-tests PRIVATE mkfs-loader Threads::Threads)
target_compile_definitions(
    mkfs-loader-tests
    PRIVATE
    "MKFS_TEST_PLUGIN_RAW=\"$<TARGET_FILE:yumedisk-img-raw>\""
    "MKFS_TEST_PLUGIN_VDI=\"$<TARGET_FILE:yumedisk-img-vdi>\""
    "MKFS_TEST_PLUGIN_VMDK=\"$<TARGET_FILE:yumedisk-img-vmdk>\""
    "MKFS_TEST_PLUGIN_QCOW2=\"$<TARGET_FILE:yumedisk-img-qcow2>\""
    "MKFS_TEST_PLUGIN_MOCK=\"$<TARGET_FILE:yumedisk-img-mock>\""
    "MKFS_TEST_PLUGIN_NOEXT=\"$<TARGET_FILE:yumedisk-img-noext>\""
    "MKFS_TEST_PLUGIN_MOCKCPP=\"$<TARGET_FILE:yumedisk-img-mockcpp>\""
    "MKFS_TEST_PLUGIN_SEGMENTED=\"$<TARGET_FILE:yumedisk-img-segmented>\""
    "MKFS_TEST_PLUGIN_BADABI=\"$<TARGET_FILE:yumedisk-img-badabi>\""
    "MKFS_TEST_PLUGIN_BADSIZE=\"$<TARGET_FILE:yumedisk-img-badsize>\""
    "MKFS_TEST_PLUGIN_BADENTRY=\"$<TARGET_FILE:yumedisk-img-badentry>\""
    "MKFS_TEST_PLUGIN_BADEXT=\"$<TARGET_FILE:yumedisk-img-badext>\""
)
add_dependencies(
    mkfs-loader-tests
    yumedisk-img-raw
    yumedisk-img-vdi
    yumedisk-img-vmdk
    yumedisk-img-qcow2
    yumedisk-img-mock
    yumedisk-img-noext
    yumedisk-img-mockcpp
    yumedisk-img-segmented
    yumedisk-img-badabi
    yumedisk-img-badsize
    yumedisk-img-badentry
    yumedisk-img-badext
)
mkfs_apply_test_settings(mkfs-loader-tests)
mkfs_set_test_output(mkfs-loader-tests ${MKFS_TEST_OUTPUT_DIR})

add_executable(mkfs-cli-tests cli_tests.cpp)
target_include_directories(mkfs-cli-tests PRIVATE ${MKFS_PUBLIC_INCLUDE_DIR})
target_compile_definitions(
    mkfs-cli-tests
    PRIVATE
    "MKFS_TEST_MKFS_EXE=\"$<TARGET_FILE:yumedisk-mkfs>\""
    "MKFS_TEST_PLUGIN_RAW=\"$<TARGET_FILE:yumedisk-img-raw>\""
    "MKFS_TEST_PLUGIN_VDI=\"$<TARGET_FILE:yumedisk-img-vdi>\""
    "MKFS_TEST_PLUGIN_VMDK=\"$<TARGET_FILE:yumedisk-img-vmdk>\""
    "MKFS_TEST_PLUGIN_QCOW2=\"$<TARGET_FILE:yumedisk-img-qcow2>\""
    "MKFS_TEST_PLUGIN_MOCK=\"$<TARGET_FILE:yumedisk-img-mock>\""
    "MKFS_TEST_PLUGIN_NOEXT=\"$<TARGET_FILE:yumedisk-img-noext>\""
    "MKFS_TEST_PLUGIN_MOCKCPP=\"$<TARGET_FILE:yumedisk-img-mockcpp>\""
    "MKFS_TEST_PLUGIN_BADABI=\"$<TARGET_FILE:yumedisk-img-badabi>\""
    "MKFS_TEST_PLUGIN_BADSIZE=\"$<TARGET_FILE:yumedisk-img-badsize>\""
    "MKFS_TEST_PLUGIN_BADENTRY=\"$<TARGET_FILE:yumedisk-img-badentry>\""
    "MKFS_TEST_PLUGIN_BADEXT=\"$<TARGET_FILE:yumedisk-img-badext>\""
)
add_dependencies(
    mkfs-cli-tests
    yumedisk-mkfs
    yumedisk-img-raw
    yumedisk-img-vdi
    yumedisk-img-vmdk
    yumedisk-img-qcow2
    yumedisk-img-mock
    yumedisk-img-noext
    yumedisk-img-mockcpp
    yumedisk-img-badabi
    yumedisk-img-badsize
    yumedisk-img-badentry
    yumedisk-img-badext
)
mkfs_apply_test_settings(mkfs-cli-tests)
mkfs_set_test_output(mkfs-cli-tests ${MKFS_TEST_OUTPUT_DIR})


function(mkfs_add_boundary_test name format lib)
    add_executable(${name} boundary_tests.cpp)
    target_include_directories(
        ${name}
        PRIVATE
        ${MKFS_PUBLIC_INCLUDE_DIR}
        ${MKFS_SOURCE_DIR}/formats/vdi
        ${MKFS_SOURCE_DIR}/formats/vmdk
        ${MKFS_SOURCE_DIR}/formats/qcow2
        ${MKFS_SOURCE_DIR}/formats/common
    )
    target_compile_definitions(${name} PRIVATE ${format})
    target_link_libraries(${name} PRIVATE ${lib} Threads::Threads)
    mkfs_apply_test_settings(${name})
    mkfs_set_test_output(${name} ${MKFS_TEST_OUTPUT_DIR})
endfunction()
mkfs_add_boundary_test(mkfs-boundary-vdi BOUNDARY_VDI mkfs-vdi-test)
mkfs_add_boundary_test(mkfs-boundary-vmdk BOUNDARY_VMDK mkfs-vmdk-test)
mkfs_add_boundary_test(mkfs-boundary-qcow2 BOUNDARY_QCOW2 mkfs-qcow2-test)

add_test(NAME mkfs-raw-tests COMMAND mkfs-raw-tests)
add_test(NAME mkfs-vdi-tests COMMAND mkfs-vdi-tests)
add_test(NAME mkfs-vmdk-tests COMMAND mkfs-vmdk-tests)
add_test(NAME mkfs-qcow2-tests COMMAND mkfs-qcow2-tests)
add_test(NAME mkfs-partition-tests COMMAND mkfs-partition-tests)
add_test(NAME mkfs-fs-tests COMMAND mkfs-fs-tests)
add_test(NAME mkfs-format-tests COMMAND mkfs-format-tests)
add_test(NAME mkfs-minimal-format-example COMMAND mkfs-minimal-format-example)
add_test(NAME mkfs-loader-tests COMMAND mkfs-loader-tests)
add_test(NAME mkfs-cli-tests COMMAND mkfs-cli-tests)
