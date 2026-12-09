// SPDX-License-Identifier: Apache-2.0

#include <service/paths.h>
#include <tactility/paths.h>

#include <cstdio>
#include <cstring>

extern "C" {

error_t service_paths_get_user_data_directory(const char* service_id, char* out_path, size_t out_path_size) {
    error_t error = paths_get_data_path(out_path, out_path_size);
    if (error != ERROR_NONE) {
        return error;
    }
    size_t length = std::strlen(out_path);
    int written = std::snprintf(out_path + length, out_path_size - length, "/service/%s", service_id);
    if (written < 0 || (size_t)written >= out_path_size - length) {
        return ERROR_BUFFER_OVERFLOW;
    }
    return ERROR_NONE;
}

error_t service_paths_get_user_data_path(const char* service_id, const char* child_path, char* out_path, size_t out_path_size) {
    char directory[FILE_MAX_PATH_STRING_LENGTH];
    error_t error = service_paths_get_user_data_directory(service_id, directory, sizeof(directory));
    if (error != ERROR_NONE) {
        return error;
    }
    int written = std::snprintf(out_path, out_path_size, "%s/%s", directory, child_path);
    if (written < 0 || (size_t)written >= out_path_size) {
        return ERROR_BUFFER_OVERFLOW;
    }
    return ERROR_NONE;
}

error_t service_paths_get_assets_directory(const char* service_id, char* out_path, size_t out_path_size) {
    char directory[FILE_MAX_PATH_STRING_LENGTH];
    error_t error = service_paths_get_user_data_directory(service_id, directory, sizeof(directory));
    if (error != ERROR_NONE) {
        return error;
    }
    int written = std::snprintf(out_path, out_path_size, "%s/assets", directory);
    if (written < 0 || (size_t)written >= out_path_size) {
        return ERROR_BUFFER_OVERFLOW;
    }
    return ERROR_NONE;
}

error_t service_paths_get_assets_path(const char* service_id, const char* child_path, char* out_path, size_t out_path_size) {
    char directory[FILE_MAX_PATH_STRING_LENGTH];
    error_t error = service_paths_get_assets_directory(service_id, directory, sizeof(directory));
    if (error != ERROR_NONE) {
        return error;
    }
    int written = std::snprintf(out_path, out_path_size, "%s/%s", directory, child_path);
    if (written < 0 || (size_t)written >= out_path_size) {
        return ERROR_BUFFER_OVERFLOW;
    }
    return ERROR_NONE;
}

} // extern "C"
