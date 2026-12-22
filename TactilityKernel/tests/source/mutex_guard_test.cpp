#include "doctest.h"

#include <tactility/MutexGuard.hpp>
#include <tactility/OwnedMutex.hpp>

TEST_CASE("OwnedMutex should construct an unlocked mutex") {
    tt::OwnedMutex mutex;
    REQUIRE(mutex.handle.handle != nullptr);
    CHECK_EQ(mutex_is_locked(&mutex.handle), false);
}

TEST_CASE("MutexGuard should hold an OwnedMutex until the end of its scope") {
    tt::OwnedMutex mutex;
    {
        tt::MutexGuard guard(mutex);
        CHECK_EQ(mutex_is_locked(&mutex.handle), true);
    }
    CHECK_EQ(mutex_is_locked(&mutex.handle), false);
}

TEST_CASE("MutexGuard should hold a Mutex until the end of its scope") {
    Mutex mutex {};
    mutex_construct(&mutex);
    {
        tt::MutexGuard guard(mutex);
        CHECK_EQ(mutex_is_locked(&mutex), true);
    }
    CHECK_EQ(mutex_is_locked(&mutex), false);
    mutex_destruct(&mutex);
}
