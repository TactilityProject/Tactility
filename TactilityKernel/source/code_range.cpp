// SPDX-License-Identifier: Apache-2.0
#include <tactility/code_range_internal.h>

#include <tactility/check.h>

extern "C" {

CodeRangeLeftovers code_range_disarm(const CodeRange* range, uint32_t owner) {
    check(owner != 0);
    return { .timers = timer_disarm_range(range, owner), .subscriptions = event_disarm_range(range, owner) };
}

void code_range_release(uint32_t owner) {
    timer_release_disarmed(owner);
    event_release_disarmed(owner);
}

} // extern "C"
