# Architecture: Build System

The `tactility_add_module()` CMake macro (in `Buildscripts/module.cmake`) wraps ESP-IDF's `idf_component_register` on ESP32 and standard `add_library` on POSIX, allowing the same source to build for both targets (ADR 0014).

`device.py` reads `Devices/<id>/device.properties` and generates the `sdkconfig` file with all necessary ESP-IDF config (target chip, flash size, SPIRAM, LVGL fonts, Bluetooth, USB, etc.) (ADR 0015). `hardware.usbDeviceModeEnabled` enables the USB device classes HID, MIDI and mass storage together (ADR 0028).

The partition table is `partitions-<flash size>mb-<layout>.csv`, with the layout from `hardware.partitionLayout` (`storage`, or `app` when absent), never derived from `storage.path`. OTA follows from the table (`ota_0` present). Enabled `espressif,esp32-flash-fatfs` devicetree nodes and the FAT partitions of the table must match, the devicetree compiler checks this (ADR 0025).

Apps built with the SDK get only the kernel and `app-module` by default. They list every other module (including `lvgl-module`) in the `REQUIRES` of `tactility_component_register()`. When the public headers of an SDK module start to include another module's headers, add that dependency to `MODULE_SDK_REQUIRES` in `Buildscripts/release-sdk-shared.py` (ADR 0024).
