#pragma once

#include <tactility/error.h>

namespace linux_desktop {

/**
 * Makes the executable updatable as the system firmware (FIRMWARE_ID_SYSTEM): an update replaces it, and runs after a restart.
 * @retval ERROR_NOT_SUPPORTED the folder of the executable isn't writable
 */
error_t systemFirmwareRegister();

void systemFirmwareUnregister();

} // namespace linux_desktop
