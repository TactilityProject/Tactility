// SPDX-License-Identifier: Apache-2.0
#include <tactility/system_restart.h>

#include <atomic>

namespace {

std::atomic<SystemRestartFunction> restartFunction { nullptr };

} // namespace

extern "C" {

void system_restart_set_function(SystemRestartFunction function) {
    restartFunction = function;
}

bool system_restart_is_supported(void) {
    return restartFunction.load() != nullptr;
}

error_t system_restart(void) {
    const SystemRestartFunction function = restartFunction.load();
    if (function == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    function();
    return ERROR_NONE;
}

}
