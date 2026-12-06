#pragma once

#include <cstdint>

namespace tt::app::launcher {

/**
 * Shows a dialog when a firmware update was activated before this boot: it says whether the device runs the new
 * firmware or the previous one was restored. Call after the system finished booting.
 * @param[in] launcherInstanceId the launcher, which receives the result of the dialog
 */
void showFirmwareUpdateResult(uint32_t launcherInstanceId);

/** @return true when the result of the dialog of showFirmwareUpdateResult() has this launch id */
bool isFirmwareUpdateResultDialog(uint32_t launchId);

}
