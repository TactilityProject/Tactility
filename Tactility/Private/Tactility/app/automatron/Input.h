// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <tactility/error.h>

#include <cstdint>

namespace tt::app::automatron {

/** Virtual touch and keyboard devices that LVGL reads like real ones */
struct Input;

/** Registers the drivers and allocates the input of the keyboard on the first call */
error_t inputInit();

/**
 * The input that holds the keyboard, after inputInit(). It's never freed, because some apps only look for keyboards when they start.
 * The touch device of a session goes away with the session.
 */
Input* inputKeyboard();

Input* inputAlloc();
/**
 * Removes the devices that were created and frees @a input. When a device is still in use,
 * @a input is kept and freed on a later call.
 */
void inputFree(Input* input);

/** Creates the touch device on first use. A touch device changes how apps handle focus, so it only exists when needed. */
error_t inputEnsureTouch(Input* input);
error_t inputEnsureKeyboard(Input* input);

/** @a x and @a y are coordinates of the unrotated display */
void inputTouchSet(Input* input, bool pressed, int32_t x, int32_t y);
/** @return false when the queue is full */
bool inputKeyQueue(Input* input, uint32_t codepoint, bool pressed);
/** Drops the queued keys. A key that was read as pressed gets a release, so it doesn't stay down. */
void inputKeysClear(Input* input);
bool inputKeysPending(Input* input);

} // namespace tt::app::automatron
