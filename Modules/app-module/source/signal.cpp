// SPDX-License-Identifier: Apache-2.0
#include <app/signal.h>

#include <app/libc.h>
#include <app/manager.h>
#include <app/private/event.h>
#include <app/private/ledger.h>
#include <app/private/scheduler.h>
#include <app/private/signal.h>
#include <app/scheduler.h>

#include <signal.h>

namespace {

// Signals whose default action is to do nothing, so they never interrupt or end an app.
// There is no job control, so the stop signals are discarded like for an orphaned process group,
// and SIGCONT never finds a stopped app.
bool is_ignored_by_default(int sig) {
    switch (sig) {
        case SIGCHLD:
        case SIGWINCH:
        case SIGURG:
        case SIGCONT:
        case SIGTSTP:
        case SIGTTIN:
        case SIGTTOU:
            return true;
        default:
            return false;
    }
}

bool is_ignored(AppLibcSignalHandler handler, int sig) {
    if (handler == SIG_IGN) {
        return true;
    }
    return handler == SIG_DFL && is_ignored_by_default(sig);
}

/**
 * @return the lowest pending signal that the calling task can deliver, or 0 for none.
 * Only the app's main task can end the app, so other tasks leave signals with a terminating default action pending.
 */
int find_deliverable_signal(const AppInstanceRecord& record, bool is_main_task) {
    uint32_t pending = record.pending_signals;
    while (pending != 0) {
        const int sig = __builtin_ctz(pending);
        const AppLibcSignalHandler handler = record.signal_handlers[sig];
        if (is_main_task || handler != SIG_DFL || is_ignored(handler, sig)) {
            return sig;
        }
        pending &= ~(1u << sig);
    }
    return 0;
}

} // namespace

extern "C" {

error_t app_signal_send(AppInstanceId app_instance_id, int sig) {
    if (sig <= 0 || sig >= APP_LIBC_SIGNAL_COUNT) {
        return ERROR_INVALID_ARGUMENT;
    }

    if (app_manager_get_state(app_instance_id) == APP_INSTANCE_STATE_STOPPED) {
        return ERROR_NOT_FOUND;
    }

    AppEvent event {};
    if (sig == SIGTERM) {
        event.type = APP_EVENT_CLOSE;
    } else {
        event.type = APP_EVENT_SIGNAL;
        event.signal.sig = sig;
    }
    // Under the lock, so an app that subscribes in the meantime finds either the event or the pending signal
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    const error_t emit_result = app_event_emit(app_instance_id, &event);
    if (emit_result != ERROR_NOT_FOUND) {
        mutex_unlock(&ledger.mutex);
        return emit_result;
    }
    auto iterator = ledger.instances.find(app_instance_id);
    if (iterator == ledger.instances.end()) {
        mutex_unlock(&ledger.mutex);
        return ERROR_NOT_FOUND;
    }
    AppInstanceRecord& record = iterator->second;
    if (is_ignored(record.signal_handlers[sig], sig)) {
        mutex_unlock(&ledger.mutex);
        return ERROR_NONE;
    }
    record.pending_signals |= 1u << sig;
    mutex_unlock(&ledger.mutex);
    return ERROR_NONE;
}

bool app_signal_take_pending(AppInstanceId app_instance_id, int sig) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    const bool pending = iterator != ledger.instances.end() && (iterator->second.pending_signals & (1u << sig)) != 0;
    if (pending) {
        iterator->second.pending_signals &= ~(1u << sig);
    }
    mutex_unlock(&ledger.mutex);
    return pending;
}

bool app_is_ending() {
    const AppInstanceId app_instance_id = app_scheduler_current_app_id();
    if (app_instance_id == 0) {
        return false;
    }
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    const bool ending = iterator != ledger.instances.end() && iterator->second.ending;
    mutex_unlock(&ledger.mutex);
    return ending;
}

bool app_signal_is_isig_set(AppInstanceId app_instance_id) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    const bool result = iterator != ledger.instances.end() && (iterator->second.termios_lflag & ISIG) != 0;
    mutex_unlock(&ledger.mutex);
    return result;
}

bool app_signal_is_pending(void) {
    const AppInstanceId app_instance_id = app_scheduler_current_app_id();
    if (app_instance_id == 0) {
        return false;
    }
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    const bool pending = iterator != ledger.instances.end() && find_deliverable_signal(iterator->second, app_scheduler_is_main_task()) != 0;
    mutex_unlock(&ledger.mutex);
    return pending;
}

void app_signal_deliver_pending(void) {
    const AppInstanceId app_instance_id = app_scheduler_current_app_id();
    if (app_instance_id == 0) {
        return;
    }
    const bool is_main_task = app_scheduler_is_main_task();
    auto& ledger = app_ledger();
    while (true) {
        mutex_lock(&ledger.mutex);
        auto iterator = ledger.instances.find(app_instance_id);
        const int sig = iterator != ledger.instances.end() ? find_deliverable_signal(iterator->second, is_main_task) : 0;
        if (sig == 0) {
            mutex_unlock(&ledger.mutex);
            return;
        }
        AppInstanceRecord& record = iterator->second;
        record.pending_signals &= ~(1u << sig);
        // Read at delivery rather than when sent, as the app may have changed it since
        const AppLibcSignalHandler handler = record.signal_handlers[sig];
        mutex_unlock(&ledger.mutex);

        if (is_ignored(handler, sig)) {
            continue;
        }
        if (handler == SIG_DFL) {
            app_scheduler_exit_current(128 + sig);
            // Only returns while the exit is blocked, so the signal is delivered later
            mutex_lock(&ledger.mutex);
            if (const auto blocked = ledger.instances.find(app_instance_id); blocked != ledger.instances.end()) {
                blocked->second.pending_signals |= 1u << sig;
            }
            mutex_unlock(&ledger.mutex);
            return;
        }
        handler(sig);
    }
}

} // extern "C"
