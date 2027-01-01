cmake_minimum_required(VERSION 3.18)

project(yumedisk_appkernel_minimal LANGUAGES C)

if (NOT DEFINED YumeDiskAppKernel_DIR)
    set(YumeDiskAppKernel_DIR "${CMAKE_CURRENT_LIST_DIR}/../../cmake")
endif ()

find_package(YumeDiskAppKernel CONFIG REQUIRED)

add_executable(appkernel-minimal main.c)
target_compile_features(appkernel-minimal PRIVATE c_std_11)
target_link_libraries(appkernel-minimal PRIVATE YumeDisk::AppKernel)
add_custom_command(TARGET appkernel-minimal POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:YumeDisk::AppKernel>" "$<TARGET_FILE_DIR:appkernel-minimal>"
    VERBATIM)

if (MSVC)
    target_compile_options(appkernel-minimal PRIVATE /utf-8)
endif ()
