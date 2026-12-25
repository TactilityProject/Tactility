// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/file.h>
#include <app/instance.h>

#include <stddef.h>
#include <sys/types.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/** Fixed size of an app instance's fd table. FD allocation uses the lowest unused index >= 3. */
#define APP_MAX_FDS 16

/**
 * FD-table dispatch for read()/write()/close(). Falls through to the real syscall for a fd not
 * bound by the calling task's own app instance.
 */
ssize_t app_io_read(int fd, void* buffer, size_t size);
ssize_t app_io_write(int fd, const void* buffer, size_t size);
int app_io_close(int fd);

/**
 * FD-table dispatch for AppFileOps::await(): blocks until @a fd is ready or @a timeout elapses.
 * @retval ERROR_NOT_FOUND @a fd isn't bound in the calling task's own app instance fd table
 * @retval ERROR_TIMEOUT @a timeout elapsed, or the app is ending
 * @retval ERROR_NONE the condition is true
 */
error_t app_io_await(int fd, AppFileWait wait, TickType_t timeout);

/**
 * FD-table dispatch for AppFileOps::poll(): reports readiness without blocking.
 * @param[out] out_bits APP_FILE_READABLE and/or APP_FILE_WRITABLE
 * @retval ERROR_NOT_FOUND @a fd isn't an app fd of the calling task's own app instance
 * @retval ERROR_INVALID_STATE @a fd is an app fd that was already closed
 * @retval ERROR_NONE on success
 */
error_t app_io_poll(int fd, uint32_t* out_bits);

/**
 * FD-table dispatch for AppFileOps::ioctl().
 * @retval ERROR_NOT_FOUND @a fd isn't bound in the calling task's own app instance fd table
 * @retval ERROR_NOT_SUPPORTED the object bound at @a fd has no ioctl() implementation
 */
error_t app_io_ioctl(int fd, AppIoctlRequest request, void* arg);

/**
 * Installs a custom AppFileOps at @a fd in the calling task's own app instance fd table.
 * @warning Must be called from the app instance's own task.
 * @retval ERROR_NOT_FOUND the calling task isn't a running app instance
 * @retval ERROR_OUT_OF_RANGE @a fd is outside [0, APP_MAX_FDS)
 * @retval ERROR_NONE on success
 */
error_t app_io_bind_self(int fd, const struct AppFileOps* ops, void* object);

/**
 * Sets whether the stdin of an app instance reads '\r' as '\n', like the ICRNL flag of tcsetattr(). It's on by default,
 * for the Enter key of a terminal. A program that runs an app with other data as its stdin (e.g. a file) turns it off.
 * @retval ERROR_NOT_FOUND no such app instance
 * @retval ERROR_NONE on success
 */
error_t app_io_set_cr_translation(AppInstanceId app_instance_id, bool enabled);

/**
 * Reports how many of the last bytes that the calling app instance read from its stdin weren't used, e.g. because it
 * read ahead for the programs that it runs. The program that runs the instance can then pass them on to another one.
 * @retval ERROR_NOT_FOUND the calling task isn't an app instance with a running parent
 * @retval ERROR_NONE on success
 */
error_t app_io_set_unused_input(size_t size);

/**
 * Call this from the parent once the result of the child arrived, and before it starts another one.
 * @return the size that the child reported with app_io_set_unused_input(), or 0
 */
size_t app_io_get_unused_input(AppInstanceId child_id);

#ifdef __cplusplus
}
#endif
