cmake_minimum_required(VERSION 3.20)

project(YumeDiskWindowsApiDiagnostic LANGUAGES CXX)

enable_testing()

if (NOT WIN32)
    message(FATAL_ERROR "This diagnostic package is Windows-only")
endif ()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The injected DLL must not depend on a VC runtime next to the target executable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(
    yumedisk_winapi_diagnostic
    SHARED
    src/winapi_diagnostic.cpp
    src/diagnostic_event.h
)

target_compile_definitions(
    yumedisk_winapi_diagnostic
    PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)

target_include_directories(
    yumedisk_winapi_diagnostic
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(
    yumedisk_winapi_diagnostic
    PRIVATE
    dbghelp
    psapi
    ws2_32
)

add_executable(
    yumedisk_diagnostic_launcher
    src/launcher.cpp
)

add_executable(
    yumedisk_nt_pending_probe
    tests/nt-pending-probe/main.cpp
)

target_compile_definitions(
    yumedisk_diagnostic_launcher
    PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)

target_link_libraries(
    yumedisk_diagnostic_launcher
    PRIVATE
    shell32
)

target_compile_definitions(
    yumedisk_nt_pending_probe
    PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)

target_link_libraries(
    yumedisk_nt_pending_probe
    PRIVATE
    ntdll
)

set_target_properties(
    yumedisk_winapi_diagnostic
    PROPERTIES
    OUTPUT_NAME "yumedisk-winapi-diagnostic"
)

set_target_properties(
    yumedisk_diagnostic_launcher
    PROPERTIES
    OUTPUT_NAME "yumedisk-diagnostic-launcher"
)

set_target_properties(
    yumedisk_nt_pending_probe
    PROPERTIES
    OUTPUT_NAME "yumedisk-nt-pending-probe"
)

add_test(
    NAME yumedisk_nt_pending_probe
    COMMAND yumedisk_nt_pending_probe
)

add_test(
    NAME yumedisk_diagnostic_nt_pending
    COMMAND
        ${CMAKE_COMMAND}
        -DLAUNCHER=$<TARGET_FILE:yumedisk_diagnostic_launcher>
        -DDIAGNOSTIC_DLL=$<TARGET_FILE:yumedisk_winapi_diagnostic>
        -DPROBE=$<TARGET_FILE:yumedisk_nt_pending_probe>
        -DLOG_ROOT=${CMAKE_CURRENT_BINARY_DIR}/test-output
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/verify-diagnostic.cmake
)

if (MSVC)
    target_compile_options(yumedisk_winapi_diagnostic PRIVATE /W4 /EHsc)
    target_compile_options(yumedisk_diagnostic_launcher PRIVATE /W4 /EHsc)
    target_compile_options(yumedisk_nt_pending_probe PRIVATE /W4 /EHsc)
endif ()
