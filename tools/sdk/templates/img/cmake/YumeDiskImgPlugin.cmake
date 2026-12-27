# YumeDiskImgPlugin.cmake
#
# Helper for building third-party yumedisk-mkfs image format plugins against
# the public img SDK.  Requires CMake 3.18+.
#
# Usage:
#   add_yumedisk_img_plugin(<target>
#       FORMAT <format-name>
#       SOURCES <source>...
#       [INCLUDE_DIRS <dir>...]
#       [LINK_LIBRARIES <lib>...]
#       [OUTPUT_DIR <dir>])
#
# The output file is named yumedisk-img.<format-name>.dll on Windows and
# yumedisk-img.<format-name>.so on Linux.

include_guard(GLOBAL)

function(add_yumedisk_img_plugin target)
    cmake_parse_arguments(
        ARG
        ""
        "FORMAT;OUTPUT_DIR"
        "SOURCES;INCLUDE_DIRS;LINK_LIBRARIES"
        ${ARGN}
    )

    if (NOT ARG_FORMAT)
        message(FATAL_ERROR "add_yumedisk_img_plugin(${target}): FORMAT is required")
    endif ()
    if (NOT ARG_FORMAT MATCHES "^[a-z0-9][a-z0-9_-]*$")
        message(FATAL_ERROR
            "add_yumedisk_img_plugin(${target}): invalid FORMAT '${ARG_FORMAT}'")
    endif ()
    if (NOT ARG_SOURCES)
        message(FATAL_ERROR "add_yumedisk_img_plugin(${target}): SOURCES is required")
    endif ()

    get_filename_component(
        _yumedisk_img_sdk_root
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.."
        ABSOLUTE
    )

    add_library(${target} MODULE ${ARG_SOURCES})

    target_include_directories(
        ${target}
        PRIVATE
        "${_yumedisk_img_sdk_root}/include"
        ${ARG_INCLUDE_DIRS}
    )

    if (ARG_LINK_LIBRARIES)
        target_link_libraries(${target} PRIVATE ${ARG_LINK_LIBRARIES})
    endif ()

    set_target_properties(
        ${target}
        PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        PREFIX ""
        OUTPUT_NAME "yumedisk-img.${ARG_FORMAT}"
    )

    if (ARG_OUTPUT_DIR)
        get_filename_component(_yumedisk_img_output_dir "${ARG_OUTPUT_DIR}" ABSOLUTE)
        set(_yumedisk_img_output_properties
            RUNTIME_OUTPUT_DIRECTORY "${_yumedisk_img_output_dir}"
            LIBRARY_OUTPUT_DIRECTORY "${_yumedisk_img_output_dir}"
        )
        foreach (_yumedisk_img_config DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
            list(APPEND _yumedisk_img_output_properties
                RUNTIME_OUTPUT_DIRECTORY_${_yumedisk_img_config} "${_yumedisk_img_output_dir}"
                LIBRARY_OUTPUT_DIRECTORY_${_yumedisk_img_config} "${_yumedisk_img_output_dir}"
            )
        endforeach ()
        set_target_properties(${target} PROPERTIES ${_yumedisk_img_output_properties})
        unset(_yumedisk_img_output_properties)
        unset(_yumedisk_img_output_dir)
    endif ()

    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    if (NOT WIN32)
        target_compile_definitions(
            ${target}
            PRIVATE
            _FILE_OFFSET_BITS=64
            _POSIX_C_SOURCE=200809L
        )
    endif ()

    if (MSVC)
        target_compile_options(${target} PRIVATE /utf-8 /W4)
    else ()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if (MINGW)
            target_link_options(${target} PRIVATE -static-libgcc)
        endif ()
    endif ()

    unset(_yumedisk_img_sdk_root)
endfunction()
