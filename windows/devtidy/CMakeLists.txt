cmake_minimum_required(VERSION 3.10)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

project(devtidy)

add_subdirectory(
    ${CMAKE_CURRENT_SOURCE_DIR}/../driver-setup-core
    ${CMAKE_CURRENT_BINARY_DIR}/driver-setup-core
)

add_executable(
    devtidy
    main.cpp
)

target_link_libraries(
    devtidy
    PRIVATE
    driver_setup_core
)

if (MINGW)
    target_compile_options(
        devtidy
        PRIVATE
        -municode
    )
    target_link_options(
        devtidy
        PRIVATE
        -municode
        -static
        -static-libgcc
        -static-libstdc++
    )
endif()
