cmake_minimum_required(VERSION 3.20)

project(AppKernel LANGUAGES C)

add_library(
    AppKernel
    SHARED
    src/appkernel.c
    src/common/log.c
    src/common/memory.c
    src/common/status.c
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
        src/data/write_event.c
        src/common/memory.c
    )

    target_compile_features(AppKernelWriteEventTest PRIVATE c_std_11)

    target_compile_definitions(
        AppKernelWriteEventTest
        PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0601
    )

    target_include_directories(
        AppKernelWriteEventTest
        PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../shared
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )

    set_target_properties(
        AppKernelWriteEventTest
        PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )

    if (MINGW)
        target_link_options(
            AppKernelWriteEventTest
            PRIVATE
            -static
            -static-libgcc
        )
    endif ()
endif ()
