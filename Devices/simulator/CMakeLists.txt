cmake_minimum_required(VERSION 3.20)

if (NOT DEFINED ENV{ESP_IDF_VERSION})

    file(GLOB_RECURSE SOURCES "Source/*.c*")
    file(GLOB_RECURSE HEADERS "Source/*.h*")

    add_library(simulator OBJECT)

    target_sources(simulator
        PRIVATE ${SOURCES}
        PUBLIC ${HEADERS}
    )

    # DeviceMain.h is included by Tactility's Main.cpp
    target_include_directories(simulator PUBLIC Source)

    target_link_libraries(simulator
        PRIVATE TactilityKernel
        PRIVATE TactilityFreeRtos
        PRIVATE lvgl
        PRIVATE app-module
        PRIVATE lvgl-module
        PRIVATE lvgl-window-manager-module
        PRIVATE sdl-module
        PRIVATE SDL2-static
    )

    target_link_libraries(simulator PRIVATE ${SDL2_LIBRARIES})

endif()
