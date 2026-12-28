// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <Tactility/app/automatron/Session.h>
#include <Tactility/app/automatron/Tree.h>

namespace tt::app::automatron {

/*
 * Call these functions from an app task, never from the LVGL thread or while holding the LVGL lock.
 * A timeout of 0 uses the default timeout of the session. Functions that fail describe the reason in Session::lastError.
 */

error_t actionAppStart(Session* session, const char* appId, int argc, const char* const argv[]);
error_t actionAppStop(Session* session, const char* appId);
/** Waits until the app runs and no newer app with a window was started */
error_t actionWaitApp(Session* session, const char* appId, uint32_t timeoutMs);
bool actionIsAppShown(Session* session, const char* appId);
bool actionIsAppRunning(const char* appId);
bool actionIsAppInstalled(const char* appId);
/** Prints the ids of the apps of the firmware that the launcher shows */
void actionPrintBuiltInApps();
/** Stops every running app with a window except the oldest one (the launcher), and waits until they stopped */
error_t actionCloseApps(Session* session);
error_t actionWaitAppRunning(Session* session, const char* appId, bool running, uint32_t timeoutMs);

/** Finds the first object that matches. @retval ERROR_NOT_FOUND nothing matches */
error_t actionFind(Session* session, const char* selector, ObjectInfo* outInfo);
/** Finds the first match like actionFind() and compares its complete text, which @a outInfo holds truncated */
error_t actionFindText(Session* session, const char* selector, const char* expected, ObjectInfo* outInfo, bool* outEqual);
error_t actionCount(Session* session, const char* selector, size_t* outCount);
error_t actionWaitFor(Session* session, const char* selector, bool present, uint32_t timeoutMs);
/** Waits until the topmost app and the visible objects didn't change for @a quietMs */
error_t actionWaitSettled(Session* session, uint32_t quietMs, uint32_t timeoutMs);

error_t actionClick(Session* session, const char* selector);
error_t actionLongPress(Session* session, const char* selector);
error_t actionTap(Session* session, int32_t x, int32_t y);
error_t actionSwipe(Session* session, int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t durationMs);
error_t actionTypeText(Session* session, const char* text);
/** @param codepoint a character or a CodePoint of <tactility/drivers/keyboard.h> */
error_t actionKey(Session* session, uint32_t codepoint);
/** Sets the text of a textarea without focusing it */
error_t actionSetText(Session* session, const char* selector, const char* text);

/** Prints the tree below the matches of @a selector, or below the screen and top layer when nullptr */
error_t actionDump(Session* session, const char* selector);

/** Counts a check as passed or failed. A failure prints "FAIL <description>". */
void actionCheck(Session* session, bool ok, const char* description);

} // namespace tt::app::automatron
