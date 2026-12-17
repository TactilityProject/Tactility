cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

tactility_add_module(sc101iot-module
    SRCS ${SOURCE_FILES}
    INCLUDE_DIRS include/
    REQUIRES TactilityKernel platform-esp32 esp_video esp_cam_sensor driver esp_driver_cam esp_driver_jpeg esp_driver_ppa esp_driver_dma esp_hal_cam esp_mm
)

# For dvp_fixes.cpp
idf_component_get_property(CAM_DRIVER_DIR esp_driver_cam COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${CAM_DRIVER_DIR}/dvp/private_include")
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=esp_cam_ctlr_dvp_dma_init"
    "-Wl,--wrap=esp_cam_ctlr_dvp_dma_reset"
    "-Wl,--wrap=esp_cam_ctlr_dvp_dma_start"
    "-Wl,--wrap=esp_cam_ctlr_dvp_dma_get_recv_size"
)
