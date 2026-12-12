// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Locks the use of libdbus for the calling task. Recursive.
 *
 * Every call into libdbus must hold this lock. libdbus guards its state with pthread mutexes, which the scheduler
 * doesn't know of: a task that is preempted while it holds one and a task of a higher priority that waits for it
 * deadlock all tasks.
 */
void posix_dbus_lock(void);

/** Unlocks posix_dbus_lock() */
void posix_dbus_unlock(void);

#ifdef __cplusplus
}

/** Holds posix_dbus_lock() for its scope */
class PosixDbusLock {
public:
    PosixDbusLock() { posix_dbus_lock(); }
    ~PosixDbusLock() { posix_dbus_unlock(); }
    PosixDbusLock(const PosixDbusLock&) = delete;
    PosixDbusLock& operator=(const PosixDbusLock&) = delete;
};
#endif
