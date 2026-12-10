// SPDX-License-Identifier: Apache-2.0
#include <tactility/system_time.h>

#include <tactility/log.h>
#include <tactility/system_event.h>

#include <atomic>

namespace {

constexpr auto* TAG = "SystemTime";

std::atomic<SystemTimeSetFunction> setFunction { nullptr };
std::atomic<bool> synced { false };

} // namespace

extern "C" {

void system_time_set_function(SystemTimeSetFunction function) {
    setFunction = function;
}

error_t system_time_set(int64_t unix_time_ms) {
    const SystemTimeSetFunction function = setFunction.load();
    if (function == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    const error_t error = function(unix_time_ms);
    if (error != ERROR_NONE) {
        return error;
    }
    synced = true;
    // The clock is set, so a failed notification doesn't fail the call
    const error_t emit_error = system_event_emit(KERNEL_EVENT_TIME_CHANGED, nullptr, 0);
    if (emit_error != ERROR_NONE) {
        LOG_E(TAG, "Failed to notify the time change: %s", error_to_string(emit_error));
    }
    return ERROR_NONE;
}

bool system_time_is_synced(void) {
    return synced.load() || setFunction.load() == nullptr;
}

}
