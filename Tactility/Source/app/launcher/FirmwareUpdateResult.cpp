#include <Tactility/app/launcher/FirmwareUpdateResult.h>
#include <Tactility/service/firmwareupdate/FirmwareUpdate.h>

#include <app/manager.h>
#include <lvgl_window_manager/dialog.h>
#include <localisation/tr.h>
#include <tactility/log.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/firmware/firmware.h>

#include <atomic>
#include <string>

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

/** @return nullptr when the update channel kept its name */
const char* getChannelRenameMessage() {
    service::firmwareupdate::Channel channel;
    if (!service::firmwareupdate::takeChannelRename(&channel)) {
        return nullptr;
    }
    switch (channel) {
        case service::firmwareupdate::Channel::Stable:
            return tr("The update channel Main is now called Stable.");
        case service::firmwareupdate::Channel::Develop:
            return tr("The update channel Beta is now called Develop.");
        case service::firmwareupdate::Channel::Snapshot:
            return tr("The update channel Develop is now called Snapshot.");
        case service::firmwareupdate::Channel::Beta:
            return nullptr;
    }
    return nullptr;
}

/** Installed apps for another major version of the SDK (ADR 0023), e.g. after a switch of update channel */
bool hasIncompatibleApps() {
    bool found = false;
    app_manager_for_each_package([](const AppPackage* package, void* context) {
        if (!package->sdk_compatible) {
            *static_cast<bool*>(context) = true;
        }
    }, &found);
    return found;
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
    std::string message;
    if (result == FIRMWARE_UPDATE_RESULT_SUCCEEDED) {
        message = tr("The firmware was updated successfully.");
        const char* renamed = getChannelRenameMessage();
        if (renamed != nullptr) {
            message += "\n\n";
            message += renamed;
        }
        if (hasIncompatibleApps()) {
            message += "\n\n";
            message += tr("Some apps don't work with this firmware. Update them in App Hub.");
        }
    } else if (result == FIRMWARE_UPDATE_RESULT_FAILED) {
        message = tr("The new firmware failed to start, so the previous firmware was restored.");
    } else {
        return;
    }
    const char* const buttons[] = { tr("OK") };
    const error_t error = window_manager_alert_dialog(launcherInstanceId, tr("Firmware update"), message.c_str(), buttons, 1, nullptr, nullptr);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "Failed to show the update result: %s", error_to_string(error));
    }
}

}
