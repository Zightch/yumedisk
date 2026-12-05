cmake_minimum_required(VERSION 3.20)

project(AppKernel LANGUAGES C)

add_library(
    AppKernel
    SHARED
    src/appkernel.c
    src/common/memory.c
    src/common/status.c
    src/disk/event/event.c
    src/disk/handle/handle.c
    src/disk/lifecycle/lifecycle.c
    src/disk/read/batch/batch.c
    src/disk/read/worker/worker.c
    src/disk/state/state.c
    src/disk/worker/worker.c
    src/disk/write/slot/batch.c
    src/disk/write/slot/finalize.c
    src/disk/write/slot/stage.c
    src/disk/write/slot/tuning.c
    src/disk/write/track/track.c
    src/disk/write/worker/worker.c
    src/event/event.c
    src/protocol/control/control.c
    src/protocol/disk/disk.c
    src/protocol/message/message.c
    src/session/session.c
    src/session/session_handle.c
)

target_compile_features(AppKernel PRIVATE c_std_11)

target_compile_definitions(
    AppKernel
    PRIVATE
    AK_BUILD_DLL
    WIN32_LEAN_AND_MEAN
    NOMINMAX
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
    target_link_options(
        AppKernel
        PRIVATE
        -static
        -static-libstdc++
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
