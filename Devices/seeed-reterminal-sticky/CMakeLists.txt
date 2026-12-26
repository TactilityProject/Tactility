file(GLOB_RECURSE SOURCE_FILES source/*.c*)

idf_component_register(
    SRCS ${SOURCE_FILES}
    INCLUDE_DIRS "source"
    REQUIRES TactilityKernel TactilityFreeRtos platform-esp32 driver esp_driver_gpio esp_hw_support esp_system
)
