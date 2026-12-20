# 0038. Gamepad device type with a standard layout

- Status: Proposed
- Date: 2026-12-20

## Context

Game controllers connect over Bluetooth LE and USB, and the simulator can use the controllers of the computer. Their layouts differ: the HID report descriptors place buttons and axes differently, and vendors such as Microsoft send controls that other gamepads don't have (e.g. the capture button) or need output reports for rumble.

The HID bus (ADR 0033) lets a module add a driver for a vendor's controller, but there was no device type for that driver to create, so every app would have to know every controller driver.

Alternatives considered:

- A joystick type with numbered buttons and axes, like Linux's `joydev` and SDL's `SDL_Joystick`. Every app would need a mapping per controller.
- A gamepad type with a fixed layout only, like the W3C standard gamepad. Flight sticks and controllers with more than one D-pad, paddles or extra axes couldn't report all of their controls.
- The name `joystick` (Linux) or `game_controller` (SDL2). A joystick is also the analog stick module of a board, and `*_controller` names a bus or hardware controller in Tactility (`spi_controller`, `power_controller`).
- Polling only. Presses and releases between two reads are lost, and code that waits for input has to poll.

## Decision

The kernel has a `GAMEPAD_TYPE` device type (`tactility/drivers/gamepad.h`) for gamepads, joysticks, wheels and arcade sticks. Its layout follows SDL's game controller and the W3C standard gamepad:

- Buttons are named by position (`GAMEPAD_BUTTON_SOUTH` is A on an Xbox controller), with Back, Guide, Start, stick clicks, shoulders, the D-pad and Misc. The main D-pad is always buttons.
- Axes are the two sticks (-32768 to 32767, down positive) and the two triggers (0 to 32767). Drivers scale their values to these ranges. A digital trigger is 0 or 32767.
- Controls outside of the layout are extra buttons (from `GAMEPAD_BUTTON_EXTRA_1`), extra axes (from `GAMEPAD_AXIS_EXTRA_1`) and hats (direction bitmasks, e.g. a second D-pad). `gamepad_get_info()` tells which controls a gamepad has.

Apps read all controls with `gamepad_get_state()`. Code that waits for input subscribes with `gamepad_subscribe()` and an event group, and takes events with `gamepad_poll()`: button and hat events in order, one coalesced axes event, and an overflow event when the queue was full. Drivers report each new state with `gamepad_publish()`. The kernel compares it with the previous state, queues the events and signals the subscribers. Rumble is `gamepad_set_rumble()`, `NULL` in the API when a gamepad can't rumble.

The generic HID driver (`hid,generic`) creates a gamepad child for the Joystick, Gamepad and Multi-axis Controller applications. It maps the buttons in the order of Android and Linux (1 A, 2 B, 4 X, 5 Y, 7 and 8 shoulders, 11 Back, 12 Start, 13 Guide, 14 and 15 stick clicks), which the Xbox controllers use too. The right stick is Z and Rz, else Rx and Ry, the triggers are Brake and Accelerator or the remaining Rx and Ry, else buttons 9 and 10, and the first hat switch is the D-pad. A driver for a specific controller binds by its `hid,vvvv:pppp` compatible string, creates its own gamepad device and adds what the generic mapping can't: vendor controls and rumble.

In the simulator, `tactility,sdl-gamepads` creates a gamepad device for every controller that SDL finds.

## Consequences

- Apps and `lvgl-module` support every gamepad with one API, and code ported from SDL maps one to one.
- Standard HID gamepads work without a driver of their own. A vendor driver only fixes what differs.
- Controls that don't fit the layout are available, but apps have to look them up with `gamepad_get_info()`.
- Subscriptions don't get releases when a gamepad is removed by a driver that doesn't publish them. Drivers publish a released state before they remove the device, or consumers watch for its removal.
- Follow-up work: gamepad navigation in `lvgl-module` (D-pad as arrow keys, South as Enter, East as Escape), a driver for the Xbox controllers (Share button, rumble) and rumble in the generic driver for gamepads that use the HID PID page.
