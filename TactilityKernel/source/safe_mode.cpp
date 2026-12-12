// SPDX-License-Identifier: Apache-2.0
#include <tactility/safe_mode.h>

#include <atomic>

namespace {

std::atomic<bool> safeModeActive { false };

} // namespace

extern "C" {

void safe_mode_set_active(bool active) {
    safeModeActive = active;
}

bool safe_mode_is_active(void) {
    return safeModeActive.load();
}

}
