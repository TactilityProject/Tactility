#pragma once

#include <cstdint>

struct TaskEventGroup;

namespace tt::app::launcher {

/** Call once the system finished booting: the launcher then shows the result of a firmware update (see showFirmwareUpdateResult()) */
void setBootCompleted();

/** @return true once setBootCompleted() was called */
bool isBootCompleted();

/** Signals the bit of the event group when setBootCompleted() is called. A NULL group stops it. */
void setBootCompletedListener(TaskEventGroup* group, uint32_t bit);

/**
 * Shows a dialog when a firmware update was activated before this boot: it says whether the device runs the new
 * firmware or the previous one was restored. Call after the system finished booting (see isBootCompleted()),
 * once the launcher's window exists.
 * @param[in] launcherInstanceId the launcher, which receives the result of the dialog
 */
void showFirmwareUpdateResult(uint32_t launcherInstanceId);

/** @return true when the result of the dialog of showFirmwareUpdateResult() has this launch id */
bool isFirmwareUpdateResultDialog(uint32_t launchId);

}
