cmake_minimum_required(VERSION 3.18)

project(yumedisk_img_minimal_plugin LANGUAGES C)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/../../cmake")
include(YumeDiskImgPlugin)

add_yumedisk_img_plugin(
    minimal_plugin
    FORMAT example
    SOURCES minimal_plugin.c ydex.c
)

enable_testing()
add_executable(check_plugin check.c)
target_compile_features(check_plugin PRIVATE c_std_11)
target_include_directories(check_plugin PRIVATE ../../include)
target_link_libraries(check_plugin PRIVATE ${CMAKE_DL_LIBS})
add_test(NAME roundtrip COMMAND check_plugin $<TARGET_FILE:minimal_plugin>)
