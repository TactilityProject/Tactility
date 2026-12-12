cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/properties.cmake")

# ####################################
# Read device properties
# ####################################

# Load device.properties as a map
get_property(TACTILITY_DEVICE_ID GLOBAL PROPERTY TACTILITY_DEVICE_ID)
READ_PROPERTIES_TO_MAP(
    "${CMAKE_CURRENT_LIST_DIR}/../../Devices/${TACTILITY_DEVICE_ID}/device.properties"
    device_properties
)
# Read the theme: whether the device uses dark mode by default
GET_VALUE_FROM_MAP(device_properties "lvgl.theme" lvgl_theme)
if (NOT lvgl_theme OR lvgl_theme STREQUAL "DefaultDark")
    set(theme_dark 1)
elseif (lvgl_theme STREQUAL "DefaultLight" OR lvgl_theme STREQUAL "Mono")
    set(theme_dark 0)
else ()
    message(FATAL_ERROR "Invalid lvgl.theme: '${lvgl_theme}'. Must be 'DefaultDark', 'DefaultLight' or 'Mono'")
endif ()

# ####################################
# Create module
# ####################################

# Regular source files
file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

list(APPEND REQUIRES_LIST
    TactilityKernel
    binfont-module
    jpeg-module
    lodepng-module
    lvgl
    nanosvg
    QRCode
)

if (DEFINED ENV{ESP_IDF_VERSION})
    list(APPEND REQUIRES_LIST esp_lvgl_port)
    # required for lvgl_ppa
    if (IDF_TARGET STREQUAL "esp32p4" OR IDF_TARGET STREQUAL "esp32s31")
        list(APPEND REQUIRES_LIST esp_driver_ppa)
    endif ()
else ()
    list(APPEND REQUIRES_LIST freertos_kernel)
endif ()

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

tactility_add_module(lvgl-module
    SRCS ${SOURCE_FILES}
    INCLUDE_DIRS include/
    PRIV_INCLUDE_DIRS private/
    REQUIRES ${REQUIRES_LIST}
    # lv_mem_custom.c provides lv_mem_init/lv_malloc_core/etc, which lvgl__lvgl's own lv_init.c/
    # lv_mem.c call back into (LV_STDLIB_CUSTOM) - a reverse reference into this module that a
    # normal single-pass static link can't resolve. See module.cmake's WHOLE_ARCHIVE comment.
    WHOLE_ARCHIVE
)

tactility_get_module_name("lvgl-module" MODULE_NAME)

target_compile_definitions(${MODULE_NAME} PUBLIC
    # Ensure it loads <lvgl.h>
    "-DLV_LVGL_H_INCLUDE_SIMPLE"
    # Default theme mode: 1 for dark, 0 for light
    "-DTT_LVGL_THEME_DARK=${theme_dark}"
)

# Calls to the style setters that make LVGL render into layers go through the warnings of source/costly_styles.c.
# Apple's linker has no --wrap.
if (NOT APPLE)
    foreach (setter clip_corner transform_rotation transform_scale_x transform_scale_y)
        set(wrap_option "-Wl,--wrap=lv_obj_set_style_${setter}")
        if (DEFINED ENV{ESP_IDF_VERSION})
            target_link_options(${MODULE_NAME} INTERFACE ${wrap_option})
        else ()
            target_link_options(${MODULE_NAME} PUBLIC ${wrap_option})
        endif ()
    endforeach ()
endif ()
