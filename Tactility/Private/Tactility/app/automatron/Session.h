// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <Tactility/app/automatron/Input.h>

#include <cstddef>
#include <cstdint>

namespace tt::app::automatron {

constexpr uint32_t DEFAULT_TIMEOUT_MS = 5000;
constexpr size_t LAST_ERROR_SIZE = 192;

/** The state of one script run: the default timeout, the check results and the virtual touch device */
struct Session {
    uint32_t timeoutMs = DEFAULT_TIMEOUT_MS;
    uint32_t passed = 0;
    uint32_t failed = 0;
    /** Set when the device doesn't have what the script requires, which ends the script */
    bool skipped = false;
    Input* input = nullptr;
    char lastError[LAST_ERROR_SIZE] {};

    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    ~Session() {
        if (input != nullptr) {
            inputFree(input);
        }
    }
};

/** Stores the reason of a failure in the session and returns @a error */
error_t sessionFail(Session* session, error_t error, const char* format, ...) __attribute__((format(printf, 3, 4)));

/** Lets the script stop instead of the app when it is asked to end, so the session is cleaned up */
void sessionHandleSignals();

/** @return true when the app was asked to end */
bool sessionIsStopped();

/** @return ERROR_CANCELLED when the app was asked to end */
error_t sessionCheckStopped(Session* session);

/** Waits for @a milliseconds. @return ERROR_CANCELLED when the app was asked to end, which also stops the wait */
error_t sessionDelay(Session* session, uint32_t milliseconds);

inline uint32_t sessionTimeout(const Session* session, uint32_t timeoutMs) {
    return timeoutMs != 0 ? timeoutMs : session->timeoutMs;
}

} // namespace tt::app::automatron
