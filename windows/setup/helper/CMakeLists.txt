cmake_minimum_required(VERSION 3.10)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

project(setup_helper)

add_subdirectory(
    ${CMAKE_CURRENT_SOURCE_DIR}/../../driver-setup-core
    ${CMAKE_CURRENT_BINARY_DIR}/driver-setup-core
)

add_executable(
    setup-helper
    driver_version.cpp
    main.cpp
    product.cpp
)

target_include_directories(
    setup-helper
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../shared
)

target_link_libraries(
    setup-helper
    PRIVATE
    driver_setup_core
    advapi32
    shell32
)

if (MINGW)
    target_compile_options(
        setup-helper
        PRIVATE
        -municode
    )
    target_link_options(
        setup-helper
        PRIVATE
        -municode
        -static
        -static-libgcc
        -static-libstdc++
    )
endif()
