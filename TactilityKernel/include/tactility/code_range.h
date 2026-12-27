// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Removes what loaded code registered with the kernel, before that code is unloaded: timers, event subscriptions and threads.
 * They are found by the address of their callback, or of the code that called event_subscribe_queue().
 */

/** The addresses of loaded code. Empty when `start` equals `end`. */
struct CodeRange {
    uintptr_t start;
    uintptr_t end;
};

struct CodeRangeLeftovers {
    size_t timers;
    size_t subscriptions;
};

static inline bool code_range_contains(const struct CodeRange* range, const void* address) {
    return (uintptr_t)address >= range->start && (uintptr_t)address < range->end;
}

/**
 * Makes the queue subscriptions of the range stop signalling their event group, which can be on the stack of a function
 * that returned. The subscriptions can still be polled. Call it before anything that takes time.
 */
void code_range_detach_event_groups(const struct CodeRange* range);

/**
 * Waits until the threads whose main function is in the range have ended, and deletes the ones that didn't end in time.
 * A thread that holds a mutex gets another second to release it. A deleted thread is in the stopped state.
 * @param[in] grace_ms how long the threads get to end by themselves
 * @return the number of threads that were deleted
 */
size_t code_range_end_threads(const struct CodeRange* range, uint32_t grace_ms);

/**
 * Stops the timers and event subscriptions of the range, and waits for their callbacks. Their memory stays valid until
 * code_range_release(), so destructors that run while the code is unloaded can still free them.
 * Call it when no task runs code of the range anymore, without holding a lock that one of the callbacks takes.
 * @param[in] owner identifies the timers and subscriptions for code_range_release(), not 0
 */
struct CodeRangeLeftovers code_range_disarm(const struct CodeRange* range, uint32_t owner);

/** Frees what code_range_disarm() stopped for @a owner. Call it after the code was unloaded. */
void code_range_release(uint32_t owner);

#ifdef __cplusplus
}
#endif
