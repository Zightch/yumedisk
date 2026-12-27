cmake_minimum_required(VERSION 3.18)

project(yumedisk_img_minimal_plugin LANGUAGES C)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/../../cmake")
include(YumeDiskImgPlugin)

add_yumedisk_img_plugin(
    minimal_plugin
    FORMAT example
    SOURCES minimal_plugin.c
)
