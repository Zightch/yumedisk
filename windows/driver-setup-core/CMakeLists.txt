cmake_minimum_required(VERSION 3.10)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

project(driver_setup_core)

add_library(
    driver_setup_core
    STATIC
    certificate_store/certificate_store.cpp
    common/common.cpp
    device_ops/device_ops.cpp
    package/package.cpp
    workflow/workflow.cpp
)

target_include_directories(
    driver_setup_core
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
    driver_setup_core
    PUBLIC
    crypt32
    setupapi
    newdev
    cfgmgr32
)
