// SPDX-License-Identifier: Apache-2.0

/**
 * @brief Generic string key-value ".properties" file.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Opaque handle - open with properties_file_open(), release with properties_file_close().
 */
typedef struct PropertiesFile PropertiesFile;

/**
 * True if the file exists. Use it instead of file_exists(), which doesn't find a file whose replacement was interrupted
 * by a reset. This function restores it first.
 */
bool properties_file_exists(const char* path);

/**
 * Open (or create) a properties file at @a path. The file is read into memory now; changes
 * made with properties_file_set() are only written back to disk by properties_file_close().
 * @param[in] path absolute or relative file path (e.g. "/data/settings.properties") - the
 * parent directory must already exist
 * @return the new instance, or NULL on allocation failure, or NULL if @a path exists but a
 * genuine error prevented opening or reading it, e.g. a permissions error (a missing file is
 * not an error - the instance starts out empty in that case)
 */
PropertiesFile* properties_file_open(const char* path);

/**
 * Writes the changes to the backing file with file_write_binary(), so a failure keeps the previous contents. Without
 * changes, nothing is written. The instance is released either way.
 * @retval ERROR_NONE the backing file was fully updated, or nothing changed
 * @retval ERROR_RESOURCE writing failed (full filesystem, I/O error, ...) - the previous
 * on-disk content, if any, is unchanged; the in-memory changes are lost along with the instance
 */
error_t properties_file_close(PropertiesFile* file);

/**
 * Releases the instance without writing anything. Changes are lost.
 */
void properties_file_discard(PropertiesFile* file);

bool properties_file_has(const PropertiesFile* file, const char* key);

/**
 * @retval ERROR_NOT_FOUND @a key is absent - @a out_value is left untouched
 * @retval ERROR_BUFFER_OVERFLOW out_value_size is too small - @a out_value is left untouched
 * @retval ERROR_NONE on success
 */
error_t properties_file_get(const PropertiesFile* file, const char* key, char* out_value, size_t out_value_size);

/** Sets the value in the in-memory cache; only persisted to the backing file by
 * properties_file_close(). The key of an entry in a section starts with the section line, e.g. "[section]key".
 * Line breaks in @a value become spaces, as every entry is one line. */
void properties_file_set(PropertiesFile* file, const char* key, const char* value);

/** Removes the key from the in-memory cache, if it is there. Only persisted to the backing file by properties_file_close(). */
void properties_file_remove(PropertiesFile* file, const char* key);

typedef void (*PropertiesFileVisitorFn)(const char* key, const char* value, void* context);

/** Invokes @a visitor for every key currently cached, in unspecified order. */
void properties_file_for_each(const PropertiesFile* file, PropertiesFileVisitorFn visitor, void* context);

#ifdef __cplusplus
}
#endif
