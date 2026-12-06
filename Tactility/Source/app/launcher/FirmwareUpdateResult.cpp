#include <Tactility/app/launcher/FirmwareUpdateResult.h>

#include <Tactility/app/alertdialog/AlertDialog.h>

#include <localisation/tr.h>
#include <tactility/firmware/firmware.h>

#include <atomic>

namespace tt::app::launcher {

namespace {
std::atomic<uint32_t> dialogId { 0 };
}

void showFirmwareUpdateResult(uint32_t launcherInstanceId) {
    const FirmwareOps* ops = nullptr;
    void* ctx = nullptr;
    if (firmware_get(FIRMWARE_ID_SYSTEM, &ops, &ctx) != ERROR_NONE || ops->take_update_result == nullptr) {
        return;
    }
    FirmwareUpdateResult result = FIRMWARE_UPDATE_RESULT_NONE;
    if (ops->take_update_result(ctx, &result) != ERROR_NONE) {
        return;
    }
    if (result == FIRMWARE_UPDATE_RESULT_SUCCEEDED) {
        dialogId = alertdialog::start(launcherInstanceId, tr("Firmware update"), tr("The firmware was updated successfully."));
    } else if (result == FIRMWARE_UPDATE_RESULT_FAILED) {
        dialogId = alertdialog::start(launcherInstanceId, tr("Firmware update"), tr("The new firmware failed to start, so the previous firmware was restored."));
    }
}

bool isFirmwareUpdateResultDialog(uint32_t launchId) {
    return launchId != 0 && launchId == dialogId;
}

}
