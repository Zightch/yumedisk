function(imgfmt_configure_test_executable target)
    target_include_directories(
        ${target}
        PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../..
    )

    target_link_libraries(
        ${target}
        PRIVATE
        imgfmt-static
    )

    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(
        ${target}
        PRIVATE
        _CRT_SECURE_NO_WARNINGS
        _FILE_OFFSET_BITS=64
    )

    if (MSVC)
        target_compile_options(
            ${target}
            PRIVATE
            /W4
        )
    else ()
        target_compile_options(
            ${target}
            PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
        if (MINGW)
            target_link_options(
                ${target}
                PRIVATE
                -static
                -static-libstdc++
                -static-libgcc
            )
        endif ()
    endif ()

    set_target_properties(
        ${target}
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
endfunction()

add_executable(
    imgfmt-tests
    main.cpp
    shell.cpp
    session.cpp
    io_stdio.cpp
)
imgfmt_configure_test_executable(imgfmt-tests)

add_executable(
    imgfmt-journal-tests
    journal_recovery_tests.cpp
    session.cpp
    io_stdio.cpp
)
imgfmt_configure_test_executable(imgfmt-journal-tests)
