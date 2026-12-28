cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

tactility_add_module(lvgl-window-manager-module
    SRCS ${SOURCE_FILES}
    INCLUDE_DIRS include/
    # toolbar_private.h
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../lvgl-module/private"
    REQUIRES TactilityKernel lvgl-module app-module localisation-module
)
