// SPDX-License-Identifier: Apache-2.0
#include <app/io.h>

#include <app/private/fd_table.h>
#include <app/private/ledger.h>
#include <app/private/signal.h>
#include <app/scheduler.h>

#include <tactility/delay.h>
#include <tactility/freertos/task.h>
#include <tactility/time.h>

#include <cerrno>

#if defined(TT_APP_IO_WRAPS_STDIO)
#ifdef ESP_PLATFORM
// Newlib's stdio (fflush()'s buffer-flush path, in particular) calls the reentrant _read_r/
// _write_r/_close_r syscall stubs directly. The plain read()/write()/close() newlib provides are
// just thin wrappers around them (esp-idf's components/newlib/src/syscalls.c: `write(fd, dst,
// size) { return _write_r(__getreent(), fd, dst, size); }`). Wrapping the _r stubs catches both;
// wrapping the plain names would only catch direct write()-style callers.
#include <reent.h>
extern "C" {
ssize_t __real__read_r(struct _reent* r, int fd, void* buffer, size_t size);
ssize_t __real__write_r(struct _reent* r, int fd, const void* buffer, size_t size);
int __real__close_r(struct _reent* r, int fd);
}
namespace {
ssize_t real_read(int fd, void* buffer, size_t size) { return __real__read_r(__getreent(), fd, buffer, size); }
ssize_t real_write(int fd, const void* buffer, size_t size) { return __real__write_r(__getreent(), fd, buffer, size); }
int real_close(int fd) { return __real__close_r(__getreent(), fd); }
} // namespace
#else
extern "C" {
ssize_t __real_read(int fd, void* buffer, size_t size);
ssize_t __real_write(int fd, const void* buffer, size_t size);
int __real_close(int fd);
}
namespace {
ssize_t real_read(int fd, void* buffer, size_t size) { return __real_read(fd, buffer, size); }
ssize_t real_write(int fd, const void* buffer, size_t size) { return __real_write(fd, buffer, size); }
int real_close(int fd) { return __real_close(fd); }
} // namespace
#endif
#else
#include <unistd.h>
namespace {
ssize_t real_read(int fd, void* buffer, size_t size) { return ::read(fd, buffer, size); }
ssize_t real_write(int fd, const void* buffer, size_t size) { return ::write(fd, buffer, size); }
int real_close(int fd) { return ::close(fd); }
} // namespace
#endif

namespace {

// Upper bound on how long a file stays retained by a task that waits for it. Has to be shorter than APP_CLEANUP_TASK_GRACE_MS.
constexpr TickType_t AWAIT_INTERVAL_TICKS = pdMS_TO_TICKS(100);

/**
 * Checked before a file is retained: the tasks of an ending app are deleted, and a file that one of them retained
 * would never be released.
 */
bool is_app_ending() {
    if (!app_is_ending()) {
        return false;
    }
    // Keeps a task that tries again from using processor time that others need. It doesn't wait here, because a task that
    // prints holds the lock of stdout, and would hold it nearly always while the task is about to be deleted.
    if (uxTaskPriorityGet(nullptr) != tskIDLE_PRIORITY) {
        vTaskPrioritySet(nullptr, tskIDLE_PRIORITY);
        // A task that holds a mutex keeps the priority of a task that waits for it
        if (uxTaskPriorityGet(nullptr) != tskIDLE_PRIORITY) {
            delay_ticks(1);
        }
    }
    errno = EINTR;
    return true;
}

// Whether the calling app instance has ICRNL set (see AppInstanceRecord::termios_iflag).
bool current_app_translates_cr() {
    AppInstanceId app_id = app_scheduler_current_app_id();
    if (app_id == 0) {
        return false;
    }
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_id);
    bool result = (iterator != ledger.instances.end()) && (iterator->second.termios_iflag & ICRNL) != 0;
    mutex_unlock(&ledger.mutex);
    return result;
}

// NULL for a caller not running as an app instance (e.g. a kernel service task). @a fd is then
// a real underlying fd, handled by the caller falling through to the real syscall.
AppFdTable* current_app_fd_table() {
    AppInstanceId app_id = app_scheduler_current_app_id();
    if (app_id == 0) {
        return nullptr;
    }
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_id);
    AppFdTable* table = (iterator != ledger.instances.end()) ? &iterator->second.fd_table : nullptr;
    mutex_unlock(&ledger.mutex);
    return table;
}

} // namespace

extern "C" {

error_t app_io_set_unused_input(size_t size) {
    const AppInstanceId app_id = app_scheduler_current_app_id();
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto child = ledger.instances.find(app_id);
    auto parent = child != ledger.instances.end() ? ledger.instances.find(child->second.parent_id) : ledger.instances.end();
    const bool found = parent != ledger.instances.end();
    if (found) {
        parent->second.unused_input_child_id = app_id;
        parent->second.unused_input = size;
    }
    mutex_unlock(&ledger.mutex);
    return found ? ERROR_NONE : ERROR_NOT_FOUND;
}

size_t app_io_get_unused_input(AppInstanceId child_id) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto parent = ledger.instances.find(app_scheduler_current_app_id());
    const bool found = parent != ledger.instances.end() && parent->second.unused_input_child_id == child_id;
    const size_t size = found ? parent->second.unused_input : 0;
    mutex_unlock(&ledger.mutex);
    return size;
}

error_t app_io_set_cr_translation(AppInstanceId app_instance_id, bool enabled) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    const bool found = iterator != ledger.instances.end();
    if (found && enabled) {
        iterator->second.termios_iflag |= ICRNL;
    } else if (found) {
        iterator->second.termios_iflag &= ~static_cast<tcflag_t>(ICRNL);
    }
    mutex_unlock(&ledger.mutex);
    return found ? ERROR_NONE : ERROR_NOT_FOUND;
}

ssize_t app_io_read(int fd, void* buffer, size_t size) {
    AppFdTable* table = current_app_fd_table();
    if (table != nullptr && app_fd_table_is_app_owned(table, fd) && is_app_ending()) {
        return -1;
    }
    AppFile file {};
    if (table != nullptr && app_fd_table_get_and_retain(table, fd, &file)) {
        ssize_t result = file.ops->read(file.object, buffer, size);
        if (file.ops->release != nullptr) {
            file.ops->release(file.object);
        }
        // Like a terminal with ICRNL: the Enter key's '\r' reads as '\n'
        if (fd == STDIN_FILENO && result > 0 && current_app_translates_cr()) {
            auto* bytes = static_cast<char*>(buffer);
            for (ssize_t i = 0; i < result; i++) {
                if (bytes[i] == '\r') {
                    bytes[i] = '\n';
                }
            }
        }
        return result;
    }
    // @a fd isn't currently bound. If this table has never touched it either, it's a real
    // underlying fd (e.g. from fopen()/open(), which app-module never intercepts; see app/io.h),
    // so fall through. Otherwise it's one of ours that's already been closed: a real EBADF, not
    // a real fd to hand to the platform (which could belong to something else entirely by now).
    if (table != nullptr && app_fd_table_is_app_owned(table, fd)) {
        errno = EBADF;
        return -1;
    }
    return real_read(fd, buffer, size);
}

ssize_t app_io_write(int fd, const void* buffer, size_t size) {
    AppFdTable* table = current_app_fd_table();
    if (table != nullptr && app_fd_table_is_app_owned(table, fd) && is_app_ending()) {
        return -1;
    }
    AppFile file {};
    if (table != nullptr && app_fd_table_get_and_retain(table, fd, &file)) {
        ssize_t result = file.ops->write(file.object, buffer, size);
        if (file.ops->release != nullptr) {
            file.ops->release(file.object);
        }
        return result;
    }
    if (table != nullptr && app_fd_table_is_app_owned(table, fd)) {
        errno = EBADF;
        return -1;
    }
    return real_write(fd, buffer, size);
}

int app_io_close(int fd) {
    AppFdTable* table = current_app_fd_table();
    if (table != nullptr) {
        error_t result = app_fd_table_close(table, fd);
        if (result == ERROR_NONE) {
            return 0;
        }
        if (app_fd_table_is_app_owned(table, fd)) {
            errno = EBADF;
            return -1;
        }
    }
    return real_close(fd);
}

error_t app_io_await(int fd, AppFileWait wait, TickType_t timeout) {
    AppFdTable* table = current_app_fd_table();
    if (table == nullptr) {
        return ERROR_NOT_FOUND;
    }
    const TickType_t start = get_ticks();
    while (!is_app_ending()) {
        AppFile file {};
        if (!app_fd_table_get_and_retain(table, fd, &file)) {
            return ERROR_NOT_FOUND;
        }
        const TickType_t remaining = timeout == portMAX_DELAY ? portMAX_DELAY : get_timeout_remaining_ticks(timeout, start);
        const bool is_last = remaining <= AWAIT_INTERVAL_TICKS;
        const error_t result = file.ops->await(file.object, wait, is_last ? remaining : AWAIT_INTERVAL_TICKS);
        if (file.ops->release != nullptr) {
            file.ops->release(file.object);
        }
        if (result != ERROR_TIMEOUT || is_last) {
            return result;
        }
    }
    return ERROR_TIMEOUT;
}

error_t app_io_poll(int fd, uint32_t* out_bits) {
    AppFdTable* table = current_app_fd_table();
    if (table == nullptr) {
        return ERROR_NOT_FOUND;
    }
    if (is_app_ending()) {
        return ERROR_INVALID_STATE;
    }
    AppFile file {};
    if (!app_fd_table_get_and_retain(table, fd, &file)) {
        return app_fd_table_is_app_owned(table, fd) ? ERROR_INVALID_STATE : ERROR_NOT_FOUND;
    }
    *out_bits = file.ops->poll(file.object);
    if (file.ops->release != nullptr) {
        file.ops->release(file.object);
    }
    return ERROR_NONE;
}

error_t app_io_ioctl(int fd, AppIoctlRequest request, void* arg) {
    AppFdTable* table = current_app_fd_table();
    if (table == nullptr) {
        return ERROR_NOT_FOUND;
    }
    if (is_app_ending()) {
        return ERROR_NOT_SUPPORTED;
    }
    AppFile file {};
    if (!app_fd_table_get_and_retain(table, fd, &file)) {
        return ERROR_NOT_FOUND;
    }
    error_t result = (file.ops->ioctl != nullptr) ? file.ops->ioctl(file.object, request, arg) : ERROR_NOT_SUPPORTED;
    if (file.ops->release != nullptr) {
        file.ops->release(file.object);
    }
    return result;
}

error_t app_io_bind_self(int fd, const AppFileOps* ops, void* object) {
    AppFdTable* table = current_app_fd_table();
    if (table == nullptr) {
        return ERROR_NOT_FOUND;
    }
    return app_fd_table_bind(table, fd, ops, object);
}

} // extern "C"
