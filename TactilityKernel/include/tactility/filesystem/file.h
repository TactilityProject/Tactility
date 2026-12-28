// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/** File operations. All paths are absolute and already resolved, see fs.h. */

/** True if @a path exists and is a regular file. */
bool file_exists(const char* path);

/**
 * @brief Reads a whole file into a caller-owned buffer.
 * @param[in] path the file to read
 * @param[out] bytes buffer to fill
 * @param[in,out] out_size in: @a bytes's capacity. out: the number of bytes read
 * @retval ERROR_NONE on success
 * @retval ERROR_NOT_FOUND the file doesn't exist
 * @retval ERROR_BUFFER_OVERFLOW the file is larger than @a out_size's incoming capacity
 * @retval ERROR_RESOURCE the file exists, but could not be opened or read completely
 */
error_t file_read_binary(const char* path, uint8_t* bytes, size_t* out_size);

/**
 * @brief Replaces the contents of a file, or creates it. A failure keeps the previous contents.
 * Some file systems can't replace a file in one step. After a reset during the replacement, @a path can be missing until
 * file_replace_recover() restores it, so call that before reading a file that this function writes.
 * @param[in] path the file to write. Its directory must exist.
 * @param[in] bytes the new contents. Can be NULL when @a size is 0.
 * @param[in] size the number of bytes to write
 * @retval ERROR_NONE on success
 * @retval ERROR_BUFFER_OVERFLOW the path is too long
 * @retval ERROR_RESOURCE an I/O error occurred
 */
error_t file_write_binary(const char* path, const void* bytes, size_t size);

/**
 * @brief Moves a completely written file over another one, with the guarantees of file_write_binary().
 * @param[in] source the file with the new contents, in the same directory as @a path. It is kept on failure.
 * @param[in] path the file to replace or create
 * @retval ERROR_NONE on success
 * @retval ERROR_BUFFER_OVERFLOW the path is too long
 * @retval ERROR_RESOURCE an I/O error occurred
 */
error_t file_replace(const char* source, const char* path);

/**
 * @brief Restores the previous contents of a file, if a reset interrupted its replacement.
 * @retval ERROR_NONE the file exists
 * @retval ERROR_NOT_FOUND the file doesn't exist, and there is nothing to restore
 * @retval ERROR_BUFFER_OVERFLOW the path is too long
 * @retval ERROR_RESOURCE an I/O error occurred, so it's unknown whether the file exists or it can't be restored
 */
error_t file_replace_recover(const char* path);

/**
 * @brief Calls file_replace_recover() for every file in a directory whose replacement was interrupted.
 * Use it before listing a directory with files that file_write_binary() or file_replace() wrote.
 */
void file_replace_recover_directory(const char* directory);

/**
 * @brief Deletes a file that file_write_binary() or file_replace() wrote, so that file_replace_recover() can't restore it.
 * @retval ERROR_NONE on success
 * @retval ERROR_NOT_FOUND @a path doesn't exist
 * @retval ERROR_BUFFER_OVERFLOW the path is too long
 * @retval ERROR_RESOURCE an I/O error occurred
 */
error_t file_replace_remove(const char* path);

/**
 * @brief Deletes a file.
 * @retval ERROR_NONE on success
 * @retval ERROR_NOT_FOUND @a path doesn't exist
 * @retval ERROR_RESOURCE an I/O error occurred
 */
error_t file_remove(const char* path);

/**
 * @brief Copies a file, streaming rather than buffering the whole thing.
 * An existing target keeps its contents until the copy is complete, so there must be space for both.
 * @param[in] overwrite when false, fails with ERROR_ALREADY_EXISTS instead of overwriting @a target
 * @retval ERROR_NONE on success
 * @retval ERROR_NOT_FOUND @a source doesn't exist
 * @retval ERROR_ALREADY_EXISTS @a target exists and @a overwrite is false
 * @retval ERROR_BUFFER_OVERFLOW the target path is too long
 * @retval ERROR_OUT_OF_MEMORY there is no memory for the copy buffer
 * @retval ERROR_RESOURCE an I/O error occurred
 */
error_t file_copy(const char* source, const char* target, bool overwrite);

/**
 * @brief Tells whether a path is a directory itself or anything below it, at any depth.
 * Differently cased names match on file systems that ignore case.
 * @param[in] path the absolute path to look at, which doesn't have to exist
 * @param[in] directory the absolute path of the directory
 */
bool path_is_inside(const char* path, const char* directory);

/**
 * @brief Renames or moves a file. Falls back to copy-then-delete when crossing mount points.
 * @param[in] overwrite when false, fails with ERROR_ALREADY_EXISTS instead of overwriting @a target
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT @a target is inside @a source
 * @retval ERROR_NOT_FOUND @a source doesn't exist
 * @retval ERROR_ALREADY_EXISTS @a target exists and @a overwrite is false
 * @retval ERROR_RESOURCE an I/O error occurred
 */
error_t file_move(const char* source, const char* target, bool overwrite);

/**
 * @brief Creates an empty file, or does nothing if it already exists.
 * @retval ERROR_NONE on success
 * @retval ERROR_RESOURCE an I/O error occurred
 */
error_t file_touch(const char* path);

#ifdef __cplusplus
}
#endif
