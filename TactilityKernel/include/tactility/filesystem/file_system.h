// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

struct FileSystem;

/**
 * @brief File system API.
 * 
 * Provides a set of function pointers to interact with a specific file system implementation.
 */
struct FileSystemApi {
    /**
     * @brief Mounts the file system.
     * @param[in] data file system private data
     * @return ERROR_NONE on success, or an error code
     */
    error_t (*mount)(void* data);

    /**
     * @brief Unmounts the file system.
     * @param[in] data file system private data
     * @return ERROR_NONE on success, or an error code
     */
    error_t (*unmount)(void* data);

    /**
     * @brief Checks if the file system is mounted.
     * @param[in] data file system private data
     * @return true if mounted, false otherwise
     */
    bool (*is_mounted)(void* data);

    /**
     * @brief Gets the mount path.
     * @param[in] data file system private data
     * @param[out] out_path buffer to store the path
     * @param[in] out_path_size size of the output buffer
     * @return ERROR_NONE on success, or an error code
     */
    error_t (*get_path)(void* data, char* out_path, size_t out_path_size);

    /**
     * @brief Get the total and available bytes of this file system.
     * @warning Can be NULL if not supported
     * @return ERROR_NONE on success or an error code
     */
    error_t (*get_usage)(void* data, uint64_t* out_total_bytes, uint64_t* out_free_bytes);
};

/**
 * @brief Registers a new file system.
 * Waits while another task iterates over the file systems. Must not be called from an iteration callback.
 * @param[in] name identifies this file system for file_system_find_by_name(), e.g. "data",
 * "system", "sdcard". Not copied - must outlive the FileSystem (a string literal, typically).
 * @param[in] fs_api the file system API implementation
 * @param[in] data private data for the file system
 * @return the registered FileSystem object
 */
struct FileSystem* file_system_add(const char* name, const struct FileSystemApi* fs_api, void* data);

/**
 * @brief Finds a registered file system by the name it was added with.
 * @param[in] name see file_system_add()
 * @return the FileSystem, or NULL if no registered file system has this name
 */
struct FileSystem* file_system_find_by_name(const char* name);

/**
 * @brief Gets the name a file system was registered with.
 * @param[in] fs the FileSystem object
 * @return the name passed to file_system_add() - never NULL for a valid FileSystem
 */
const char* file_system_get_name(struct FileSystem* fs);

/**
 * @brief Removes a registered file system.
 * Waits while another task iterates over the file systems. Must not be called from an iteration callback.
 * @note The file system must be unmounted before removal.
 * @param[in] fs the FileSystem object to remove
 */
void file_system_remove(struct FileSystem* fs);

/**
 * @brief Iterates over all registered file systems.
 * @param[in] callback_context context passed to the callback
 * @param[in] callback function called for each file system. Return true to continue, false to stop.
 */
void file_system_for_each(void* callback_context, bool (*callback)(struct FileSystem* fs, void* context));

/**
 * @brief Iterates over registered file systems that are currently mounted.
 * @param[in] callback_context context passed to the callback
 * @param[in] callback function called for each mounted file system. Return true to continue, false to stop.
 */
void file_system_for_each_mounted(void* callback_context, bool (*callback)(struct FileSystem* fs, void* context));

/**
 * @brief Mounts the file system.
 * @param[in] fs the FileSystem object
 * @return ERROR_NONE on success, or an error code
 */
error_t file_system_mount(struct FileSystem* fs);

/**
 * @warning Unmounting can fail (e.g. when the device is busy), so you might need to retry it.
 * @brief Unmounts the file system.
 * @param[in] fs the FileSystem object
 * @return ERROR_NONE on success, or an error code
 */
error_t file_system_unmount(struct FileSystem* fs);

/**
 * @brief Checks if the file system is mounted.
 * @param[in] fs the FileSystem object
 * @return true if mounted, false otherwise
 */
bool file_system_is_mounted(struct FileSystem* fs);

/**
 * @brief Gets the mount path.
 * @param[in] fs the FileSystem object
 * @param[out] out_path buffer to store the path
 * @param[in] out_path_size size of the output buffer
 * @return ERROR_NONE on success, or an error code
 */
error_t file_system_get_path(struct FileSystem* fs, char* out_path, size_t out_path_size);

/**
 * @brief Sets the owner device of the file system.
 * @param[in] fs the FileSystem object
 * @param[in] owner the owning device, or NULL
 */
void file_system_set_owner(struct FileSystem* fs, struct Device* owner);

/**
 * @brief Gets the owner device of the file system.
 * @param[in] fs the FileSystem object
 * @return the owning device, or NULL if not set
 */
struct Device* file_system_get_owner(struct FileSystem* fs);

/**
 * @brief Get the total and available bytes of this file system.
 * @warning Can be NULL if not supported
 * @return ERROR_NONE on success, ERROR_NOT_SUPPORTED when it's not implemented, or an error code.
 */
error_t file_system_get_usage(struct FileSystem* fs, uint64_t* out_total_bytes, uint64_t* out_free_bytes);

#ifdef __cplusplus
}
#endif
