# Architecture Decision Records

An ADR captures one significant architectural decision: the context, the choice and its consequences.

## Rules

- One decision per file, named `NNNN-short-title.md` (zero-padded, sequential, lower-case, hyphenated).
- Start from [0000-template.md](0000-template.md).
- Accepted ADRs are not rewritten. To change a decision, add a new ADR and mark the old one `Superseded by NNNN`.
- Status is one of: `Proposed`, `Accepted`, `Rejected`, `Deprecated`, `Superseded by NNNN`.

## Index

| ADR | Title | Status |
|-----|-------|--------|
| [0001](0001-per-device-gamma-curve-for-tdeck.md) | Per-device gamma curve for T-Deck and T-Deck Plus | Accepted |
| [0002](0002-avoid-scrolling-lists-in-user-interfaces.md) | Avoid scrolling lists in user interfaces | Accepted |
| [0003](0003-prefer-dynamic-allocation-in-external-ram.md) | Prefer dynamic allocation in external RAM | Accepted |
| [0004](0004-linux-style-device-model-with-devicetree.md) | Linux-style device model with devicetree | Accepted |
| [0005](0005-c-api-for-kernel-apps-and-services.md) | C API for the kernel, apps and services | Accepted |
| [0006](0006-no-exceptions-and-restricted-libstdcxx.md) | No exceptions and a restricted libstdc++ subset | Accepted |
| [0007](0007-no-file-operations-on-the-lvgl-thread.md) | No file operations on the LVGL thread | Accepted |
| [0008](0008-rebuild-windows-on-resurface.md) | Rebuild windows when they resurface | Superseded by 0046 |
| [0009](0009-lss-generated-themes.md) | LSS-generated themes | Accepted |
| [0010](0010-keyboard-and-grid-navigation.md) | Keyboard and grid navigation for non-touch devices | Accepted |
| [0011](0011-density-independent-layout.md) | Density-independent layout | Accepted |
| [0012](0012-gettext-style-translations.md) | Gettext-style translations | Accepted |
| [0013](0013-embedded-assets-with-per-device-overrides.md) | Embedded assets with per-device overrides | Accepted |
| [0014](0014-single-cmake-macro-for-esp32-and-posix.md) | One CMake macro for ESP32 and POSIX | Accepted |
| [0015](0015-generated-sdkconfig-per-device.md) | Generated sdkconfig per device | Accepted |
| [0016](0016-spi-bus-locking-by-drivers.md) | SPI bus locking by drivers | Accepted |
| [0017](0017-file-operations-on-a-temporary-task-with-internal-stack.md) | File operations on a temporary task with a stack in internal RAM | Accepted |
| [0018](0018-mesh-backends-schedule-their-own-transmissions.md) | Mesh backends schedule their own transmissions | Accepted |
| [0019](0019-http-module-hides-platform-http-apis.md) | The http module hides platform HTTP APIs | Accepted |
| [0020](0020-trusted-root-certificates-in-the-repository.md) | Trusted root certificates in the repository | Accepted |
| [0021](0021-gps-receivers-are-configured-once.md) | GPS receivers are configured once | Accepted |
| [0022](0022-terminal-cells-hold-bmp-characters-and-256-colours.md) | Terminal cells hold BMP characters and 256 colours | Accepted |
| [0023](0023-release-channels-develop-beta-stable.md) | Release channels develop, beta and stable | Accepted |
| [0024](0024-apps-require-the-sdk-modules-they-use.md) | Apps require the SDK modules they use | Accepted |
| [0025](0025-devices-name-their-partition-layout.md) | Devices name their partition layout | Accepted |
| [0026](0026-safe-mode-after-crashes-in-external-code.md) | Safe mode after crashes in external code | Proposed |
| [0027](0027-kernel-power-api.md) | Kernel power API with power controllers | Proposed |
| [0028](0028-devicetree-includes-and-label-overrides.md) | Devicetree includes and label overrides | Proposed |
| [0029](0029-one-bit-displays-report-monochrome.md) | One-bit displays report MONOCHROME | Proposed |
| [0030](0030-firmware-optimized-for-size-with-debug-option.md) | Firmware optimized for size, with a debug option | Proposed |
| [0031](0031-ctrl-c-follows-isig.md) | Ctrl+C follows the ISIG flag of the app | Proposed |
| [0032](0032-theme-colors-are-tonal-palettes.md) | Theme colors are tonal palettes of the seed colors | Proposed |
| [0033](0033-hid-bus-with-drivers-by-compatible-string.md) | HID bus with drivers by compatible string | Proposed |
| [0034](0034-ble-peers-with-drivers-by-service.md) | BLE peers with drivers by service | Proposed |
| [0035](0035-slow-refresh-displays-get-a-full-height-draw-buffer.md) | Slow refresh displays get a full height draw buffer in external RAM | Proposed |
| [0036](0036-displays-report-area-alignment-as-capabilities.md) | Displays report area alignment as capabilities | Proposed |
| [0037](0037-usb-host-bus-with-drivers-by-compatible-string.md) | USB host bus with drivers by compatible string | Proposed |
| [0038](0038-gamepad-device-type-with-a-standard-layout.md) | Gamepad device type with a standard layout | Proposed |
| [0039](0039-one-event-mechanism-with-channels.md) | One event mechanism with channels | Proposed |
| [0040](0040-device-lifetime-and-lifecycle.md) | Device lifetime and lifecycle | Proposed |
| [0041](0041-boot-continues-when-a-device-fails.md) | The boot continues when a device fails to start | Proposed |
| [0042](0042-full-frame-displays-render-in-direct-mode.md) | Full frame displays render in direct mode | Proposed |
| [0043](0043-midi-device-type-for-ports-of-every-transport.md) | MIDI device type for the ports of every transport | Proposed |
| [0044](0044-replace-files-through-the-kernel.md) | Files are replaced through the kernel | Proposed |
| [0045](0045-apps-end-in-a-fixed-order.md) | Apps end in a fixed order that removes what they leave behind | Proposed |
| [0046](0046-apps-build-their-own-windows.md) | Apps build their own windows | Proposed |
| [0047](0047-windows-can-be-stacked.md) | Windows can be stacked | Proposed |
