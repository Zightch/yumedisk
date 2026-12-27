# YumeDiskAppKernelConfig.cmake
#
# Imported target: YumeDisk::AppKernel
# Supports MSVC and MinGW hosts on Windows x64.

get_filename_component(_YUMEDISK_AK_SDK_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

if (NOT TARGET YumeDisk::AppKernel)
    if (MSVC)
        set(_YUMEDISK_AK_IMPLIB "${_YUMEDISK_AK_SDK_ROOT}/lib/msvc/x64/AppKernel.lib")
    elseif (MINGW)
        set(_YUMEDISK_AK_IMPLIB "${_YUMEDISK_AK_SDK_ROOT}/lib/mingw/x64/libAppKernel.dll.a")
    else ()
        message(FATAL_ERROR "YumeDisk AppKernel SDK supports MSVC and MinGW on Windows x64 only")
    endif ()

    set(_YUMEDISK_AK_DLL "${_YUMEDISK_AK_SDK_ROOT}/bin/x64/AppKernel.dll")
    if (NOT EXISTS "${_YUMEDISK_AK_IMPLIB}")
        message(FATAL_ERROR "YumeDisk AppKernel import library not found: ${_YUMEDISK_AK_IMPLIB}")
    endif ()
    if (NOT EXISTS "${_YUMEDISK_AK_DLL}")
        message(FATAL_ERROR "YumeDisk AppKernel runtime DLL not found: ${_YUMEDISK_AK_DLL}")
    endif ()

    add_library(YumeDisk::AppKernel SHARED IMPORTED)
    set_target_properties(
        YumeDisk::AppKernel
        PROPERTIES
        IMPORTED_IMPLIB "${_YUMEDISK_AK_IMPLIB}"
        IMPORTED_LOCATION "${_YUMEDISK_AK_DLL}"
        INTERFACE_INCLUDE_DIRECTORIES "${_YUMEDISK_AK_SDK_ROOT}/include"
    )
endif ()

set(YumeDiskAppKernel_INCLUDE_DIRS "${_YUMEDISK_AK_SDK_ROOT}/include")
set(YumeDiskAppKernel_RUNTIME_DLL "${_YUMEDISK_AK_SDK_ROOT}/bin/x64/AppKernel.dll")
set(YumeDiskAppKernel_FOUND TRUE)

unset(_YUMEDISK_AK_SDK_ROOT)
unset(_YUMEDISK_AK_IMPLIB)
unset(_YUMEDISK_AK_DLL)
