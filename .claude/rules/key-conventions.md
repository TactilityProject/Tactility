# Key Conventions

- Shared cross-platform code uses `#ifdef ESP_PLATFORM` for ESP32-specific paths.
  Code in `Platforms/platform-esp32/` is already ESP-only and does not need guards around ESP-IDF includes.
- The `Drivers/` directory contains hardware drivers (display controllers, touch controllers, PMICs, etc.) — each is its own CMake component.
- `Modules/` contains cross-cutting modules. e.g.`lvgl-module` (LVGL task management).
- Every FAT partition of the partition table (e.g. the internal `data` partition of the `storage` layout) is flashed as an empty FAT filesystem image, made from `<build>/<partition>_image`. `Data/data/` is only the user data folder of the simulator.
- `Data/system/` is embedded in the Tactility project as generated C byte arrays (`generated_assets.h`, see `Buildscripts/generate-assets.py`).
  A device overrides a file by placing one at the same relative path in `Devices/<id>/system/` (e.g. `system/boot.png`) (ADR 0013).
- The binfont files of the default font size are generated at build time into `generated_fonts.h` (see `Buildscripts/generate-fonts.py`).
- Translations are gettext style: `tr("English text")` from `<localisation/tr.h>`, with PO files in `Translations/` that devices install as language packs (see `Translations/README.md`). Apps need no codegen (ADR 0012).
- HTTP(S) goes through the http module (`<http/client.h>`, `<http/download.h>`, `<http/server.h>`). Don't use or export platform HTTP/TLS APIs such as `esp_http_client`. Connection options are fields of `HttpClientConfig` (ADR 0019).
- By default ESP32 trusts only the root certificates in `Data/sources/certificates/cacert.pem`, curl's Mozilla extract. A connection with `HttpClientConfig.certificate_pem` trusts only that certificate instead. Update the bundle with `Buildscripts/update-ca-bundle.py`, don't edit it by hand (ADR 0020).
- Terminal cells (`vterm_cell_t`) are 4 bytes: a BMP codepoint and fg/bg indices of the 256 colour palette. Characters outside the BMP, such as emoji, are stored as U+FFFD (ADR 0022).
- Events go through channels of `<tactility/event.h>`: `event_subscribe_callback()` or `event_subscribe_queue()`, then `event_unsubscribe()`, which waits for a callback that is running. Don't hold a lock that the callback takes while unsubscribing. System events use `system_event_channel(type)`, device events `device_event_channel()` and driver events `driver_event_channel()`. Driver types have their own, with the device as source, e.g. `wifi_event_channel()` and `keyboard_event_channel()` (poll with `keyboard_poll_event()`). Drivers emit with the function of their type, e.g. `wifi_event_emit()`. Don't use the deprecated `system_event_callback_add()`, `system_event_subscribe()`, `device_listener_add()`, `driver_listener_add()`, the subscribe, unsubscribe and poll functions of driver types (e.g. `wifi_event_subscribe()`, `keyboard_subscribe()`, `button_callback_add()`) and their related functions (ADR 0039).
