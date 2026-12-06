#include <Tactility/app/launcher/FirmwareUpdateResult.h>

#include <lvgl_window_manager/dialog.h>
#include <localisation/tr.h>
#include <tactility/log.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/firmware/firmware.h>

#include <atomic>

namespace tt::app::launcher {

namespace {

constexpr auto* TAG = "FirmwareUpdateResult";

struct BootCompletedState {
    Mutex mutex {};
    bool completed = false;
    TaskEventGroup* group = nullptr;
    uint32_t bit = 0;

    BootCompletedState() { mutex_construct(&mutex); }
};

BootCompletedState& bootCompletedState() {
    static BootCompletedState state;
    return state;
}

}

void setBootCompleted() {
    auto& state = bootCompletedState();
    mutex_lock(&state.mutex);
    state.completed = true;
    if (state.group != nullptr) {
        task_event_group_signal(state.group, state.bit);
    }
    mutex_unlock(&state.mutex);
}

bool isBootCompleted() {
    auto& state = bootCompletedState();
    mutex_lock(&state.mutex);
    const bool completed = state.completed;
    mutex_unlock(&state.mutex);
    return completed;
}

void setBootCompletedListener(TaskEventGroup* group, uint32_t bit) {
    auto& state = bootCompletedState();
    mutex_lock(&state.mutex);
    state.group = group;
    state.bit = bit;
    mutex_unlock(&state.mutex);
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
    const char* message = nullptr;
    if (result == FIRMWARE_UPDATE_RESULT_SUCCEEDED) {
        message = tr("The firmware was updated successfully.");
    } else if (result == FIRMWARE_UPDATE_RESULT_FAILED) {
        message = tr("The new firmware failed to start, so the previous firmware was restored.");
    } else {
        return;
    }
    const char* const buttons[] = { tr("OK") };
    const error_t error = window_manager_alert_dialog(launcherInstanceId, tr("Firmware update"), message, buttons, 1, nullptr, nullptr);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "Failed to show the update result: %s", error_to_string(error));
    }
}

}
