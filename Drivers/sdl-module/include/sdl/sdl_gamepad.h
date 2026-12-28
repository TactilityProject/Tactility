// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

union SDL_Event;

/**
 * @brief Passes an SDL event to the gamepads. Called by sdl_input_pump() on the OS main thread, for every event.
 */
void sdl_gamepad_handle_event(const union SDL_Event* event);

/**
 * @brief Opens the game controller subsystem when a "tactility,sdl-gamepads" device started, and sends the rumble requests.
 * Called by sdl_input_pump() on the OS main thread, before the events are read.
 */
void sdl_gamepad_pump(void);

#ifdef __cplusplus
}
#endif
