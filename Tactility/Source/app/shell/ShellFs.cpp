#include <Tactility/app/shell/ShellFs.h>

#include <app/dir.h>
#include <app/paths.h>

#include <tactility/filesystem/fs.h>
#include <tactility/filesystem/path.h>
#include <tactility/paths.h>

#include <sys/stat.h>

#include <cstdio>
#include <cstring>

constexpr auto* TAG = "ShellFs";

constexpr auto* APP_ID = "tactility.shell";

namespace ShellFs {

bool appDataPath(char* buf, size_t* size) {
    if (app_paths_get_user_data_directory(APP_ID, buf, *size) != ERROR_NONE) {
        return false;
    }
    // The directory is not guaranteed to exist yet; creating it here keeps callers simple.
    mkdir(buf, 0755);
    return true;
}

void init() {
    char dataPath[FILE_MAX_PATH_STRING_LENGTH];
    if (paths_get_data_path(dataPath, sizeof(dataPath)) == ERROR_NONE && app_dir_set_cwd(dataPath) == ERROR_NONE) {
        return;
    }
    app_dir_set_cwd("/");
}

void cwd(char* out, size_t outSize) {
    // The shell's cwd lives in app-module (app/dir.h), inherited by every app instance the shell
    // starts (coreutils included), so `cd` here is what keeps `pwd` and e.g. bare `ls` agreeing.
    if (app_dir_get_cwd(out, outSize) != ERROR_NONE) {
        snprintf(out, outSize, "/");
    }
}

bool resolvePath(const char* path, char* out, size_t outSize) {
    char current[FILE_MAX_PATH_STRING_LENGTH];
    cwd(current, sizeof(current));

    if (path == nullptr || path[0] == '\0') {
        snprintf(out, outSize, "%s", current);
        return true;
    }

    int written;
    if (path[0] == '/') {
        written = snprintf(out, outSize, "%s", path);
    } else if (strcmp(current, "/") == 0) {
        written = snprintf(out, outSize, "/%s", path);
    } else {
        written = snprintf(out, outSize, "%s/%s", current, path);
    }

    if (written < 0 || static_cast<size_t>(written) >= outSize) {
        return false;
    }

    path_normalize(out);

    // Trailing slashes confuse stat() on some filesystems; drop all but a lone root.
    size_t length = strlen(out);
    while (length > 1 && out[length - 1] == '/') {
        out[--length] = '\0';
    }
    return true;
}

bool changeDirectory(const char* path) {
    char resolved[FILE_MAX_PATH_STRING_LENGTH];
    if (!resolvePath(path, resolved, sizeof(resolved))) {
        return false;
    }
    return app_dir_set_cwd(resolved) == ERROR_NONE;
}

} // namespace ShellFs
