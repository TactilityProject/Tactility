# SC101IOT DVP Camera Driver

A driver for the `SC101IOT` 1MP camera sensor by SmartSens, for the ESP32-S31. The sensor outputs 1280x720 at 25 fps. Frames are scaled to 640x360 and photos are 1280x720.

The sensor needs a 20 MHz clock. The driver expects that the camera module has its own oscillator.

`source/dvp_fixes.cpp` replaces functions of the DVP driver of ESP-IDF 6.1 at link time, because it doesn't receive frames reliably on the ESP32-S31. Review it when updating ESP-IDF: 6.2 has some of these fixes.

- ESP Video Components: https://github.com/espressif/esp-video-components
- ESP-Mosaico BSP: https://github.com/esp-mosaico/esp-mosaico-bsp

License: [Apache v2.0](LICENSE-Apache-2.0.md)
