# TODOs

## Higher Priority

- Notification sounds and vibration

## Medium Priority

- Remove work-around after https://github.com/espressif/esp-iot-solution/issues/854 changes are released.
- App signing. Sign app content, not just its container. It must not be possible to add/remove files either. Signing crypto must be upgradeable in the future.
- "data" and "/data": Rename to "internal"? Find and get rid of hard-coding these names?
- saveBacklightDuty() and similar settings should be bound to a device
- Build P4 firmware flasher into main OS. Support firmware updates from Software app. Offer several versions/variants of the Wi-Fi firmware.
- web installer should offer manual download links (to zip distribution package and to merged bin package)
- Track application and kernel module alloc via wrapping
- Make it possible to disable mesh and/or bluetooth functionality on devices with only 4MB flash ROM. Saves over 200kB per feature.
- Files app deletion/paste/etc should use the new progress dialog?
- Management for certificates (e.g. local/self-signed certificates)
- When Wi-Fi connects, check for app updates, create notification if there are updates. Also create this notification if the user opens app hub app, and app hub app checked for updates.
- Copy/paste buffer
- Add "Downloading Apps" step in Setup that downloads useful apps.
  It's an optional step at the end that only shows if wifi is connected.
- Try https://github.com/bootdsc/Fastwave-Eink-Driver with CL-32 e-paper.
- Build the simulator with `-fno-exceptions` to match ESP32. First make app exit() work without C++ unwinding there:
  scheduler.cpp's DeferredUnload relies on pthread_exit()'s forced unwind running its destructor.
  Without exceptions, an app that calls exit() is never unloaded and the next app start waits the full timeout.
- netutils-module: ping, wget, ifconfig, nslookup, etc.
- Make it clearer to end-users that an SD card is required to run Tactility
- stopAppFromToolbar() in lvgl/Lvgl.cpp stops the top-most app. Change it so the toolbar knows for which app id it is created, so it can rely on that.
- Consider moving certain drivers into separate modules: bt, wifi, usb, audio_codec.h/audio_stream.h
- Make a URL handler. Use it for handling local files. Match file types with apps.
  Create some kind of "intent" handler like on Android.
  The intent can have an action (e.g. view), a URL and an optional bundle.
  The manifest can provide the intent handler
- Try out speed optimizations: https://docs.espressif.com/projects/esp-faq/en/latest/software-framework/peripherals/lcd.html
  (relates to CONFIG_ESP32S3_DATA_CACHE_LINE_64B that is in use for RGB displays via the `device.properties` fix/workaround)
- Default `gamma-curve` to 0 (the panel's own default) instead of 1 in the other display driver bindings
  (st7789-i8080, st7796, st7796-i8080, st7735, ili9341, jd9853). The st7789 one already does.
  Affects devices that don't set it: check them on hardware first and set `gamma-curve = <1>;` where the old look is needed.

## Lower Priority

- Make Midi Controller work on more screen sizes.
- Auto-generate simulator profiles
- BlueTooth as radio backend for MeshCore/Meshtastic?
- Show device name clearly in on-device web server landing page (to identify tabs of multiple devices easier)
- lvgl-module has a keyboard.cpp that creates a `keyboard_group`. This group is set as the default group, so it can also work with trackball(= LVGL "encoder").
  Make a separate group that is the default group. The keyboard can then use it (or use its own).
  The basic idea is to invert the ownership: now the keyboard group is made the default group, but it's probably more logical to have the default group used by the keyboard.
- Use std::span or string_view in StringUtils https://youtu.be/FRkJCvHWdwQ?t=2754 
- Mutex: Implement give/take from ISR support (works only for non-recursive ones)
- Show a warning screen if firmware encryption or secure boot are off when saving WiFi credentials.

# App Ideas

- IR transceiver