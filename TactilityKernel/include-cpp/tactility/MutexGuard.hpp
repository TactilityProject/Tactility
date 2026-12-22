// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/OwnedMutex.hpp>
#include <tactility/concurrent/mutex.h>

namespace tt {

/** Locks a kernel mutex for as long as this object exists. The mutex isn't recursive. */
class [[nodiscard]] MutexGuard final {

public:

    explicit MutexGuard(::Mutex& mutex) : mutex(mutex) { mutex_lock(&mutex); }
    explicit MutexGuard(OwnedMutex& mutex) : MutexGuard(mutex.handle) {}
    ~MutexGuard() { mutex_unlock(&mutex); }

    MutexGuard(const MutexGuard&) = delete;
    MutexGuard& operator=(const MutexGuard&) = delete;

private:

    ::Mutex& mutex;
};

} // namespace tt
