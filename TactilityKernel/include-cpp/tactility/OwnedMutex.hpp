// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/concurrent/mutex.h>

namespace tt {

/**
 * A kernel mutex that is constructed and destructed together with this object.
 * Lock it with MutexGuard, or pass the handle to the mutex_*() functions.
 * ESP32 apps can't have static objects with a destructor, so don't make it static there.
 */
struct OwnedMutex final {

    ::Mutex handle {};

    OwnedMutex() { mutex_construct(&handle); }
    ~OwnedMutex() { mutex_destruct(&handle); }

    OwnedMutex(const OwnedMutex&) = delete;
    OwnedMutex& operator=(const OwnedMutex&) = delete;
};

} // namespace tt
