# DVP Fixes

Replaces functions of the DVP camera driver of ESP-IDF 6.1 at link time, because it doesn't receive frames reliably on the ESP32-S31. The drivers of DVP cameras depend on it.

Review it when updating ESP-IDF: 6.2 has some of these fixes.

License: [Apache v2.0](LICENSE-Apache-2.0.md)
