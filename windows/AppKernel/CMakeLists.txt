cmake_minimum_required(VERSION 3.20)

project(AppKernel LANGUAGES C)

if (MSVC)
    add_compile_options(/source-charset:utf-8)
endif ()

add_library(
    AppKernel
    SHARED
    src/appkernel.c
    src/common/log.c
    src/common/resource.c
    src/common/status.c
    src/data/batch.c
    src/data/probe.c
    src/data/read.c
    src/data/tuning.c
    src/data/write.c
    src/data/write_event.c
    src/disk/disk.c
    src/disk/gate.c
    src/event/event.c
    src/handle/handle.c
    src/pool/queue.c
    src/protocol/control.c
    src/protocol/disk.c
    src/protocol/message.c
    src/session/session.c
)

target_compile_features(AppKernel PRIVATE c_std_11)

target_compile_definitions(
    AppKernel
    PRIVATE
    AK_BUILD_DLL
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0601
)

target_include_directories(
    AppKernel
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

set_target_properties(
    AppKernel
    PROPERTIES
    OUTPUT_NAME AppKernel
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

target_link_libraries(
    AppKernel
    PRIVATE
    setupapi
)

if (MINGW)
    set_target_properties(AppKernel PROPERTIES PREFIX "")
    target_link_options(
        AppKernel
        PRIVATE
        -static
        -static-libgcc
    )
endif ()


if (MSVC)
    target_compile_options(
        AppKernel
        PRIVATE
        /W4
        /wd4201
    )
else ()
    target_compile_options(
        AppKernel
        PRIVATE
        -Wall
        -Wextra
        -Wpedantic
    )
endif ()

option(AK_BUILD_TESTS "Build AppKernel unit tests" OFF)

if (AK_BUILD_TESTS)
    add_executable(
        AppKernelWriteEventTest
        tests/write_event_test.c
        src/disk/gate.c
        src/data/write_event.c
        src/common/resource.c
    )

    add_executable(AppKernelTuningTest tests/tuning_test.c src/data/tuning.c)
    add_executable(AppKernelHandleTest tests/handle_test.c src/handle/handle.c)
    add_executable(AppKernelBatchTest tests/batch_test.c src/protocol/message.c
        src/common/resource.c src/common/status.c)

    # Exercise the real object lifetimes without opening a control device.
    get_target_property(runtime_sources AppKernel SOURCES)
    list(REMOVE_ITEM runtime_sources src/appkernel.c src/common/resource.c src/protocol/control.c src/protocol/disk.c)
    add_executable(AppKernelRollbackTest tests/rollback_test.c src/protocol/disk.c ${runtime_sources})
    add_executable(AppKernelTeardownTest tests/teardown_test.c src/common/resource.c ${runtime_sources})
    add_executable(AppKernelQueueTest tests/queue_test.c src/pool/queue.c src/common/log.c src/common/status.c)

    # Manual integration test. Opens the installed driver and creates RAM disks.
    add_executable(AppKernelLifecycleTest tests/lifecycle_test.c)
    target_link_libraries(AppKernelLifecycleTest PRIVATE AppKernel bcrypt)
    target_compile_features(AppKernelLifecycleTest PRIVATE c_std_11)

    enable_testing()
    add_test(NAME write_event COMMAND AppKernelWriteEventTest)
    add_test(NAME tuning COMMAND AppKernelTuningTest)
    add_test(NAME handle COMMAND AppKernelHandleTest)
    add_test(NAME batch COMMAND AppKernelBatchTest)
    add_test(NAME rollback COMMAND AppKernelRollbackTest)
    add_test(NAME queue COMMAND AppKernelQueueTest)
    add_test(NAME teardown COMMAND AppKernelTeardownTest)
    set_tests_properties(write_event tuning handle batch rollback queue teardown PROPERTIES TIMEOUT 15)

    set(unit_tests AppKernelWriteEventTest AppKernelTuningTest AppKernelHandleTest AppKernelBatchTest
        AppKernelRollbackTest AppKernelQueueTest AppKernelTeardownTest)
    set_target_properties(${unit_tests} PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )

    foreach (test_target IN LISTS unit_tests)
        target_compile_definitions(${test_target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0601)
        target_include_directories(${test_target} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../shared
            ${CMAKE_CURRENT_SOURCE_DIR}/src
        )
        if (MINGW)
            target_link_options(${test_target} PRIVATE -static -static-libgcc)
        endif ()
    endforeach ()
endif ()
