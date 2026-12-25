// SPDX-License-Identifier: Apache-2.0
#include <tactility/filesystem/directory.h>
#include <tactility/filesystem/file.h>
#include <tactility/filesystem/path.h>
#include <tactility/MutexGuard.hpp>
#include <tactility/OwnedMutex.hpp>
#include <tactility/log.h>
#include <tactility/paths.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

constexpr auto* TAG = "file";

namespace {

// Distinct names, so that files of the user such as "notes.txt.old" are never touched
constexpr auto* REPLACE_NEW_SUFFIX = ".tt_new";
constexpr auto* REPLACE_OLD_SUFFIX = ".tt_old";
constexpr auto* COPY_SUFFIX = ".tt_copy";
constexpr int COPY_PATH_LIMIT = 10;

// Between two renames of a replacement the file is missing, which another task must not take for an interrupted one
tt::OwnedMutex replace_mutex;

bool append_suffix(const char* path, const char* suffix, char* out, size_t out_size) {
    // Not with snprintf(), which needs much of the stack of a small task
    const size_t path_length = strlen(path);
    const size_t suffix_length = strlen(suffix);
    if (path_length + suffix_length >= out_size) {
        return false;
    }
    memcpy(out, path, path_length);
    memcpy(out + path_length, suffix, suffix_length + 1);
    return true;
}

error_t recover_locked(const char* path) {
    struct stat info;
    if (stat(path, &info) == 0) {
        return ERROR_NONE;
    }
    if (errno != ENOENT) {
        return ERROR_RESOURCE;
    }
    char old_path[FILE_MAX_PATH_STRING_LENGTH];
    if (!append_suffix(path, REPLACE_OLD_SUFFIX, old_path, sizeof(old_path))) {
        return ERROR_BUFFER_OVERFLOW;
    }
    if (stat(old_path, &info) != 0) {
        return errno == ENOENT ? ERROR_NOT_FOUND : ERROR_RESOURCE;
    }
    if (rename(old_path, path) != 0) {
        LOG_E(TAG, "Failed to restore %s", path);
        return ERROR_RESOURCE;
    }
    LOG_W(TAG, "Restored %s after an interrupted replacement", path);
    return ERROR_NONE;
}

error_t replace_locked(const char* source, const char* path) {
    char old_path[FILE_MAX_PATH_STRING_LENGTH];
    if (!append_suffix(path, REPLACE_OLD_SUFFIX, old_path, sizeof(old_path))) {
        return ERROR_BUFFER_OVERFLOW;
    }
    // The backup can be the only copy when an earlier replacement was interrupted
    const error_t recovered = recover_locked(path);
    if (recovered != ERROR_NONE && recovered != ERROR_NOT_FOUND) {
        return recovered;
    }
    if (rename(source, path) == 0) {
        remove(old_path);
        return ERROR_NONE;
    }
    // FAT can't rename over an existing file, so that one is moved aside
    remove(old_path);
    if (rename(path, old_path) != 0) {
        LOG_E(TAG, "Failed to replace %s", path);
        return ERROR_RESOURCE;
    }
    if (rename(source, path) != 0) {
        LOG_E(TAG, "Failed to replace %s, restoring the previous file", path);
        rename(old_path, path);
        return ERROR_RESOURCE;
    }
    remove(old_path);
    return ERROR_NONE;
}

/** Creates a file next to @a target that didn't exist, so a copy never writes to a file of the user or to its own source */
error_t create_copy_file(const char* target, char* out, size_t out_size) {
    // Room for the number
    if (!append_suffix(target, COPY_SUFFIX, out, out_size - 1)) {
        return ERROR_BUFFER_OVERFLOW;
    }
    const size_t length = strlen(out);
    for (int i = 0; i < COPY_PATH_LIMIT; i++) {
        if (i > 0) {
            out[length] = static_cast<char>('0' + i);
            out[length + 1] = '\0';
        }
        const int fd = open(out, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            close(fd);
            return ERROR_NONE;
        }
        if (errno != EEXIST) {
            return ERROR_RESOURCE;
        }
    }
    return ERROR_RESOURCE;
}

// Compares paths like a case-insensitive file system does, where repeated separators mean one
bool paths_match_ignoring_case(const char* left, const char* right) {
    for (;;) {
        while (*left == '/' && left[1] == '/') {
            left++;
        }
        while (*right == '/' && right[1] == '/') {
            right++;
        }
        if (tolower(static_cast<unsigned char>(*left)) != tolower(static_cast<unsigned char>(*right))) {
            return false;
        }
        if (*left == '\0') {
            return true;
        }
        left++;
        right++;
    }
}

// Whether two paths name the same file. Without inode numbers (e.g. FATFS reports 0) a file
// system can still resolve different names to one file, such as a differently cased one.
// Then the names must match ignoring case, and the size and modification time must match.
bool is_same_file(const char* source, const char* target) {
    struct stat source_info, target_info;
    if (stat(source, &source_info) != 0 || stat(target, &target_info) != 0 || source_info.st_dev != target_info.st_dev) {
        return false;
    }
    if (source_info.st_ino != 0 || target_info.st_ino != 0) {
        return source_info.st_ino == target_info.st_ino;
    }
    return source_info.st_size == target_info.st_size &&
        source_info.st_mtime == target_info.st_mtime &&
        paths_match_ignoring_case(source, target);
}

} // namespace

extern "C" {

bool file_exists(const char* path) {
    struct stat info;
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

error_t file_read_binary(const char* path, uint8_t* bytes, size_t* out_size) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        return errno == ENOENT ? ERROR_NOT_FOUND : ERROR_RESOURCE;
    }

    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return ERROR_RESOURCE;
    }
    const long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return ERROR_RESOURCE;
    }

    if (static_cast<size_t>(size) > *out_size) {
        fclose(file);
        return ERROR_BUFFER_OVERFLOW;
    }

    const size_t read = fread(bytes, 1, static_cast<size_t>(size), file);
    const bool failed = ferror(file) != 0;
    fclose(file);

    if (failed || read != static_cast<size_t>(size)) {
        return ERROR_RESOURCE;
    }

    *out_size = read;
    return ERROR_NONE;
}

error_t file_write_binary(const char* path, const void* bytes, size_t size) {
    char new_path[FILE_MAX_PATH_STRING_LENGTH];
    if (!append_suffix(path, REPLACE_NEW_SUFFIX, new_path, sizeof(new_path))) {
        return ERROR_BUFFER_OVERFLOW;
    }
    tt::MutexGuard lock(replace_mutex);
    FILE* file = fopen(new_path, "wb");
    if (file == nullptr) {
        LOG_E(TAG, "Failed to open %s", new_path);
        return ERROR_RESOURCE;
    }
    const bool written = (size == 0 || fwrite(bytes, 1, size, file) == size) && fflush(file) == 0 && fsync(fileno(file)) == 0;
    const bool closed = fclose(file) == 0;
    if (!written || !closed) {
        LOG_E(TAG, "Failed to write %s", new_path);
        remove(new_path);
        return ERROR_RESOURCE;
    }
    const error_t error = replace_locked(new_path, path);
    if (error != ERROR_NONE) {
        remove(new_path);
    }
    return error;
}

error_t file_replace(const char* source, const char* path) {
    tt::MutexGuard lock(replace_mutex);
    return replace_locked(source, path);
}

error_t file_replace_recover(const char* path) {
    tt::MutexGuard lock(replace_mutex);
    return recover_locked(path);
}

void file_replace_recover_directory(const char* directory) {
    const size_t suffix_length = strlen(REPLACE_OLD_SUFFIX);
    // A rename while the directory is read can skip entries, so it is read again after each one
    bool restored = true;
    while (restored) {
        restored = false;
        DIR* dir = opendir(directory);
        if (dir == nullptr) {
            return;
        }
        char path[FILE_MAX_PATH_STRING_LENGTH];
        const dirent* entry;
        while (!restored && (entry = readdir(dir)) != nullptr) {
            const size_t length = strlen(entry->d_name);
            if (length <= suffix_length || strcmp(entry->d_name + length - suffix_length, REPLACE_OLD_SUFFIX) != 0) {
                continue;
            }
            const int written = snprintf(path, sizeof(path), "%s/%.*s", directory, static_cast<int>(length - suffix_length), entry->d_name);
            struct stat info;
            restored = written > 0 && static_cast<size_t>(written) < sizeof(path) && stat(path, &info) != 0;
        }
        closedir(dir);
        if (restored && file_replace_recover(path) != ERROR_NONE) {
            return;
        }
    }
}

error_t file_replace_remove(const char* path) {
    char old_path[FILE_MAX_PATH_STRING_LENGTH];
    if (!append_suffix(path, REPLACE_OLD_SUFFIX, old_path, sizeof(old_path))) {
        return ERROR_BUFFER_OVERFLOW;
    }
    tt::MutexGuard lock(replace_mutex);
    const error_t recovered = recover_locked(path);
    if (recovered != ERROR_NONE) {
        return recovered;
    }
    // The backup goes first, as a reset in between must not leave only that one
    if (remove(old_path) != 0 && errno != ENOENT) {
        return ERROR_RESOURCE;
    }
    return file_remove(path);
}

error_t file_remove(const char* path) {
    if (unlink(path) != 0) {
        return (errno == ENOENT) ? ERROR_NOT_FOUND : ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

error_t file_copy(const char* source, const char* target, bool overwrite) {
    // Reject a copy when the source and target are the same file.
    if (strcmp(source, target) == 0) {
        return ERROR_INVALID_ARGUMENT;
    }

    // Source and target are the same, but don't have the same name
    if (is_same_file(source, target)) {
        return ERROR_INVALID_ARGUMENT;
    }

    // An existing file stays in place until the copy is complete. Devices and pipes are written directly.
    struct stat target_info;
    const bool replace = overwrite && stat(target, &target_info) == 0 && S_ISREG(target_info.st_mode);
    // On the heap, because apps such as cp have small stacks
    struct Buffers {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        char chunk[512];
    };
    const std::unique_ptr<Buffers> buffers(new (std::nothrow) Buffers);
    if (buffers == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    const char* copy_path = buffers->path;
    if (!append_suffix(target, "", buffers->path, sizeof(buffers->path))) {
        return ERROR_BUFFER_OVERFLOW;
    }

    // Created exclusively when not overwriting, so a target that another task creates meanwhile is never truncated
    bool created = false;
    if (replace) {
        const error_t error = create_copy_file(target, buffers->path, sizeof(buffers->path));
        if (error != ERROR_NONE) {
            return error;
        }
        created = true;
    } else if (!overwrite) {
        FILE* probe = fopen(source, "rb");
        if (probe == nullptr) {
            return ERROR_NOT_FOUND;
        }
        fclose(probe);

        const int fd = open(target, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (fd < 0) {
            return (errno == EEXIST) ? ERROR_ALREADY_EXISTS : ERROR_RESOURCE;
        }
        close(fd);
        created = true;
    }

    // A target that this call created is removed again when the copy fails
    const auto fail = [&](error_t error) {
        if (created) {
            unlink(copy_path);
        }
        return error;
    };

    // Copies in chunks, carrying the file offset between them, since source and target can live
    // on different mounts.
    long offset = 0;
    for (;;) {
        size_t read = 0;

        {
            FILE* source_file = fopen(source, "rb");
            if (source_file == nullptr) {
                return fail(ERROR_NOT_FOUND);
            }
            if (fseek(source_file, offset, SEEK_SET) != 0) {
                fclose(source_file);
                return fail(ERROR_RESOURCE);
            }
            read = fread(buffers->chunk, 1, sizeof(buffers->chunk), source_file);
            // A read error ends the read like the end of the file does
            const bool failed = ferror(source_file) != 0;
            fclose(source_file);
            if (failed) {
                return fail(ERROR_RESOURCE);
            }
        }

        if (read == 0) {
            break;
        }

        {
            // "wb" for the first chunk so an overwrite truncates; "ab" to extend after that.
            FILE* target_file = fopen(copy_path, (offset == 0) ? "wb" : "ab");
            if (target_file == nullptr) {
                return fail(ERROR_RESOURCE);
            }
            const size_t written = fwrite(buffers->chunk, 1, read, target_file);
            // Buffered output reaches the file at close, so a failure there is a failed copy
            const int close_result = fclose(target_file);
            if (written != read || close_result != 0) {
                return fail(ERROR_RESOURCE);
            }
        }

        offset += static_cast<long>(read);

        if (read < sizeof(buffers->chunk)) {
            break;
        }
    }

    // A zero-length source never entered the write branch above, so create or truncate the target explicitly.
    if (offset == 0) {
        FILE* target_file = fopen(copy_path, "wb");
        if (target_file == nullptr) {
            return fail(ERROR_RESOURCE);
        }
        if (fclose(target_file) != 0) {
            return fail(ERROR_RESOURCE);
        }
    }

    if (replace) {
        // Not on ESP-IDF, where files have no permissions
        chmod(copy_path, target_info.st_mode & 07777);
        const error_t replaced = file_replace(copy_path, target);
        if (replaced != ERROR_NONE) {
            return fail(replaced);
        }
    }
    return ERROR_NONE;
}

bool path_is_inside(const char* path, const char* directory) {
    char ancestor[FILE_MAX_PATH_STRING_LENGTH];
    if (!directory_exists(directory) || !append_suffix(path, "", ancestor, sizeof(ancestor))) {
        return false;
    }
    while (!is_same_file(directory, ancestor)) {
        char* separator = strrchr(ancestor, '/');
        if (separator == nullptr || strcmp(ancestor, "/") == 0) {
            return false;
        }
        // The parent of "/name" is "/"
        separator[separator == ancestor ? 1 : 0] = '\0';
    }
    return true;
}

error_t file_move(const char* source, const char* target, bool overwrite) {
    // FAT doesn't reject this, and the directory can't be reached anymore afterwards
    if (path_is_inside(target, source) && !is_same_file(source, target)) {
        return ERROR_INVALID_ARGUMENT;
    }

    if (!overwrite && path_exists(target)) {
        return ERROR_ALREADY_EXISTS;
    }

    if (rename(source, target) == 0) {
        return ERROR_NONE;
    }

    // FAT can't rename over an existing file
    if (overwrite && errno == EEXIST && file_exists(source) && file_exists(target) && !is_same_file(source, target)) {
        return file_replace(source, target);
    }

    // rename() only works within a filesystem; across mounts it fails with EXDEV and the move has
    // to be done the long way.
    const error_t copied = file_copy(source, target, overwrite);
    if (copied != ERROR_NONE) {
        return copied;
    }
    return file_remove(source);
}

error_t file_touch(const char* path) {
    // "ab" creates the file when missing and leaves existing content alone.
    FILE* file = fopen(path, "ab");
    if (file == nullptr) {
        return ERROR_RESOURCE;
    }
    fclose(file);
    return ERROR_NONE;
}

} // extern "C"
