cmake_minimum_required(VERSION 3.20)

project(YumeDiskDiagnosticRecorderWinApi LANGUAGES CXX)

include(CTest)

if (NOT WIN32)
    message(FATAL_ERROR "yddr-winapi is Windows-only")
endif ()
if (NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "yddr-winapi only supports x64 builds")
endif ()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(
    yddr_winapi
    SHARED
    src/bridge/writer.cpp
    src/correlation/pending_table.cpp
    src/coverage/policy.cpp
    src/coverage/registry.cpp
    src/dll/dllmain.cpp
    src/domain/error.cpp
    src/domain/file_device/device_command.cpp
    src/domain/file_device/observation.cpp
    src/domain/memory_time.cpp
    src/domain/module_exception.cpp
    src/domain/native_io.cpp
    src/domain/thread_process.cpp
    src/domain/wait_sync.cpp
    src/domain/winsock.cpp
    src/hook/catalog.cpp
    src/hook/registry.cpp
    src/lifecycle/exports.cpp
    src/ring/event_ring.cpp
    src/runtime/hook_context.cpp
    src/runtime/event_aggregator.cpp
    src/runtime/observer.cpp
    src/runtime/real_apis.cpp
    src/runtime/stack_capture.cpp
)

target_include_directories(
    yddr_winapi
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(
    yddr_winapi
    PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    _WIN32_WINNT=0x0601
)

target_link_libraries(
    yddr_winapi
    PRIVATE
    psapi
    ws2_32
)

set_target_properties(
    yddr_winapi
    PROPERTIES
    OUTPUT_NAME "yddr-winapi"
)

if (MSVC)
    target_compile_options(
        yddr_winapi
        PRIVATE
        /W4
        /WX
        /permissive-
        /wd4191
    )
endif ()

if (BUILD_TESTING)
    add_library(
        yddr_winapi_module_fixture
        SHARED
        tests/module-fixture/fixture.cpp
    )
    target_compile_definitions(
        yddr_winapi_module_fixture
        PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0601
    )
    set_target_properties(
        yddr_winapi_module_fixture
        PROPERTIES
        OUTPUT_NAME "yddr-winapi-module-fixture"
    )
    add_executable(
        yddr_winapi_native_probe
        tests/native-probe/main.cpp
    )
    add_executable(
        yddr_winapi_coverage_policy_probe
        src/coverage/policy.cpp
        tests/coverage-policy-probe/main.cpp
    )
    add_executable(
        yddr_winapi_device_command_probe
        src/correlation/pending_table.cpp
        src/domain/file_device/device_command.cpp
        tests/device-command-probe/main.cpp
    )
    add_executable(
        yddr_winapi_event_aggregator_probe
        src/runtime/event_aggregator.cpp
        tests/event-aggregator-probe/main.cpp
    )
    add_executable(
        yddr_winapi_stack_capture_probe
        src/runtime/stack_capture.cpp
        tests/stack-capture-probe/main.cpp
    )
    target_include_directories(
        yddr_winapi_native_probe
        PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
    )
    target_compile_definitions(
        yddr_winapi_native_probe
        PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0601
    )
    target_include_directories(
        yddr_winapi_coverage_policy_probe
        PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_compile_definitions(
        yddr_winapi_coverage_policy_probe
        PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
        _WIN32_WINNT=0x0601
    )
    target_include_directories(
        yddr_winapi_device_command_probe
        PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_compile_definitions(
        yddr_winapi_device_command_probe
        PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0601
    )
    target_include_directories(
        yddr_winapi_event_aggregator_probe
        PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_include_directories(
        yddr_winapi_stack_capture_probe
        PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_compile_definitions(
        yddr_winapi_event_aggregator_probe
        PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0601
    )
    target_compile_definitions(
        yddr_winapi_stack_capture_probe
        PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0601
    )
    target_link_libraries(
        yddr_winapi_native_probe
        PRIVATE
        ntdll
        ws2_32
    )
    set_target_properties(
        yddr_winapi_native_probe
        PROPERTIES
        OUTPUT_NAME "yddr-winapi-native-probe"
    )
    if (MSVC)
        target_compile_options(
            yddr_winapi_module_fixture
            PRIVATE
            /W4
            /WX
            /permissive-
        )
        target_compile_options(
            yddr_winapi_native_probe
            PRIVATE
            /W4
            /WX
            /permissive-
            /wd4191
        )
        target_compile_options(
            yddr_winapi_coverage_policy_probe
            PRIVATE
            /W4
            /WX
            /permissive-
        )
        target_compile_options(
            yddr_winapi_device_command_probe
            PRIVATE
            /W4
            /WX
            /permissive-
        )
        target_compile_options(
            yddr_winapi_event_aggregator_probe
            PRIVATE
            /W4
            /WX
            /permissive-
        )
        target_compile_options(
            yddr_winapi_stack_capture_probe
            PRIVATE
            /W4
            /WX
            /permissive-
        )
    endif ()
    add_test(
        NAME yddr_winapi_coverage_policy_probe
        COMMAND yddr_winapi_coverage_policy_probe
    )
    add_test(
        NAME yddr_winapi_native_probe
        COMMAND
            yddr_winapi_native_probe
            $<TARGET_FILE:yddr_winapi>
            $<TARGET_FILE:yddr_winapi_module_fixture>
    )
    add_test(
        NAME yddr_winapi_device_command_probe
        COMMAND yddr_winapi_device_command_probe
    )
    add_test(
        NAME yddr_winapi_event_aggregator_probe
        COMMAND yddr_winapi_event_aggregator_probe
    )
    add_test(
        NAME yddr_winapi_stack_capture_probe
        COMMAND yddr_winapi_stack_capture_probe
    )
    find_program(CARGO_EXECUTABLE cargo REQUIRED)
    add_test(
        NAME yddr_winapi_rust_host_probe
        COMMAND
            ${CMAKE_COMMAND} -E env
            "YDDR_WINAPI_TEST_DLL=$<TARGET_FILE:yddr_winapi>"
            ${CARGO_EXECUTABLE} test
            --manifest-path ${CMAKE_CURRENT_SOURCE_DIR}/../../Cargo.toml
            --test winapi_native_probe
            --
            --nocapture
            --test-threads=1
    )
endif ()
