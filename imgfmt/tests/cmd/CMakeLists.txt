add_executable(
    imgfmt-tests
    main.cpp
    shell.cpp
    session.cpp
    io_stdio.cpp
)

target_include_directories(
    imgfmt-tests
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../..
)

target_link_libraries(
    imgfmt-tests
    PRIVATE
    imgfmt-static
)

target_compile_features(imgfmt-tests PRIVATE cxx_std_20)
target_compile_definitions(
    imgfmt-tests
    PRIVATE
    _CRT_SECURE_NO_WARNINGS
    _FILE_OFFSET_BITS=64
)

if (MSVC)
    target_compile_options(
        imgfmt-tests
        PRIVATE
        /W4
    )
else ()
    target_compile_options(
        imgfmt-tests
        PRIVATE
        -Wall
        -Wextra
        -Wpedantic
    )
    if (MINGW)
        target_link_options(
            imgfmt-tests
            PRIVATE
            -static
            -static-libstdc++
            -static-libgcc
        )
    endif ()
endif ()

set_target_properties(
    imgfmt-tests
    PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/Debug
    RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/Release
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_BINARY_DIR}/RelWithDebInfo
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${CMAKE_BINARY_DIR}/MinSizeRel
)
