// SPDX-License-Identifier: GPL-3.0-or-later
#include <Tactility/TactilityConfig.h>

#if TT_FEATURE_AUTOMATRON_ENABLED

#include <Tactility/app/automatron/Actions.h>
#include <Tactility/app/automatron/Script.h>

#include <app/manifest.h>

#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

namespace tt::app::automatron {

namespace {

constexpr int EXIT_PASSED = 0;
constexpr int EXIT_CHECKS_FAILED = 1;
constexpr int EXIT_ERROR = 2;
constexpr long MAX_SCRIPT_SIZE = 256 * 1024;

void printUsage() {
    printf(
        "Usage:\n"
        "  automatron run [--keep-apps] <file>...\n"
        "                               Run script files, '*' and '?' match file names\n"
        "                               e.g. automatron run '/sdcard/tests/*.auto'\n"
        "                               Apps with a window are closed before each file,\n"
        "                               except the launcher and with --keep-apps\n"
        "  automatron -e <script>       Run the arguments as a script, commands separated by ';'\n"
        "  automatron dump [selector]   Print the widget tree\n"
        "  automatron apps              Print the ids of the built-in apps of the launcher\n"
        "  automatron close             Close the apps with a window, except the launcher\n"
        "\n"
        "Commands: start, stop, wait, sleep, timeout, click, longpress, tap, swipe,\n"
        "type, key, settext, dump, print, check, try, require. See https://docs.tactilityproject.org\n"
    );
}

bool readFile(const char* path, std::string& out) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        printf("error: can't open %s\n", path);
        return false;
    }
    bool success = fseek(file, 0, SEEK_END) == 0;
    const long size = success ? ftell(file) : -1;
    success = size >= 0 && size <= MAX_SCRIPT_SIZE && fseek(file, 0, SEEK_SET) == 0;
    if (success) {
        out.resize(static_cast<size_t>(size));
        success = fread(out.data(), 1, out.size(), file) == out.size();
    }
    fclose(file);
    if (!success) {
        printf("error: can't read %s\n", path);
    }
    return success;
}

using StringList = std::vector<std::string>;

bool matchPattern(const char* pattern, const char* name) {
    const char* starPattern = nullptr;
    const char* starName = nullptr;
    while (*name != '\0') {
        if (*pattern == '*') {
            starPattern = ++pattern;
            starName = name;
        } else if (*pattern == '?' || *pattern == *name) {
            pattern++;
            name++;
        } else if (starPattern != nullptr) {
            pattern = starPattern;
            name = ++starName;
        } else {
            return false;
        }
    }
    while (*pattern == '*') {
        pattern++;
    }
    return *pattern == '\0';
}

bool isRegularFile(const char* path) {
    struct stat info;
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

// Wildcards are only supported in the last path component
bool expandPattern(const char* pattern, StringList& files) {
    const char* slash = strrchr(pattern, '/');
    const char* namePattern = slash != nullptr ? slash + 1 : pattern;
    if (strpbrk(namePattern, "*?") == nullptr) {
        files.emplace_back(pattern);
        return true;
    }
    const std::string prefix(pattern, namePattern - pattern);
    if (strpbrk(prefix.c_str(), "*?") != nullptr) {
        printf("error: wildcards are only supported in file names: %s\n", pattern);
        return false;
    }
    const std::string directory = prefix.empty() ? "." : (prefix.size() == 1 ? prefix : prefix.substr(0, prefix.size() - 1));
    DIR* dir = opendir(directory.c_str());
    if (dir == nullptr) {
        printf("error: can't open directory %s\n", directory.c_str());
        return false;
    }
    StringList matches;
    while (const dirent* entry = readdir(dir)) {
        // Hidden files only match a pattern that starts with a dot
        if (entry->d_name[0] == '.' && namePattern[0] != '.') {
            continue;
        }
        if (matchPattern(namePattern, entry->d_name)) {
            std::string path = prefix + entry->d_name;
            if (isRegularFile(path.c_str())) {
                matches.push_back(::std::move(path));
            }
        }
    }
    closedir(dir);
    if (matches.empty()) {
        printf("error: no files match %s\n", pattern);
        return false;
    }
    ::std::sort(matches.begin(), matches.end(), [](const std::string& a, const std::string& b) {
        return strcmp(a.c_str(), b.c_str()) < 0;
    });
    for (auto& match : matches) {
        files.push_back(::std::move(match));
    }
    return true;
}

struct Result {
    uint32_t passed = 0;
    uint32_t failed = 0;
    bool error = false;
    /** The device doesn't have what the script requires */
    bool skipped = false;
};

int exitCode(const Result& result) {
    if (result.error) {
        return EXIT_ERROR;
    }
    return result.failed > 0 ? EXIT_CHECKS_FAILED : EXIT_PASSED;
}

Result run(const char* script, const char* sourceName, bool closeApps) {
    Result result;
    Session session;
    if (closeApps && actionCloseApps(&session) != ERROR_NONE) {
        printf("ERROR %s: can't close the running apps: %s\n", sourceName, session.lastError);
        result.error = true;
    } else {
        result.error = scriptRun(&session, script, sourceName) != ERROR_NONE;
    }
    result.passed = session.passed;
    result.failed = session.failed;
    result.skipped = session.skipped;
    return result;
}

/** Uses the selector as it is, so no quoting can change it */
Result dump(const char* selector) {
    Result result;
    Session session;
    if (actionDump(&session, selector) != ERROR_NONE) {
        printf("ERROR dump: %s\n", session.lastError);
        result.error = true;
    }
    return result;
}

void printChecks(const Result& result) {
    if (result.passed > 0 || result.failed > 0) {
        printf("%u passed, %u failed\n", static_cast<unsigned>(result.passed), static_cast<unsigned>(result.failed));
    }
}

// Every file runs in its own session
int runFiles(const StringList& files, bool closeApps) {
    if (files.size() == 1) {
        std::string script;
        if (!readFile(files[0].c_str(), script)) {
            return EXIT_ERROR;
        }
        const Result result = run(script.c_str(), files[0].c_str(), closeApps);
        printChecks(result);
        return exitCode(result);
    }

    Result total;
    unsigned filesPassed = 0;
    unsigned filesFailed = 0;
    unsigned filesError = 0;
    unsigned filesSkipped = 0;
    for (const auto& file : files) {
        if (sessionIsStopped()) {
            total.error = true;
            break;
        }
        printf("RUN %s\n", file.c_str());
        std::string script;
        Result result;
        if (readFile(file.c_str(), script)) {
            result = run(script.c_str(), file.c_str(), closeApps);
        } else {
            result.error = true;
        }
        total.passed += result.passed;
        total.failed += result.failed;
        total.error = total.error || result.error;
        if (result.error) {
            filesError++;
            printf("ERROR %s\n", file.c_str());
        } else if (result.failed > 0) {
            filesFailed++;
            printf("FAIL %s: %u of %u checks failed\n", file.c_str(), static_cast<unsigned>(result.failed),
                static_cast<unsigned>(result.passed + result.failed));
        } else if (result.skipped) {
            filesSkipped++;
            printf("SKIP %s\n", file.c_str());
        } else {
            filesPassed++;
            printf("PASS %s\n", file.c_str());
        }
    }
    printf("%u files: %u passed, %u failed, %u errors, %u skipped\n", filesPassed + filesFailed + filesError + filesSkipped,
        filesPassed, filesFailed, filesError, filesSkipped);
    printChecks(total);
    return exitCode(total);
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        printUsage();
        return EXIT_ERROR;
    }

    const char* command = argv[1];
    if (strcmp(command, "apps") == 0 && argc == 2) {
        actionPrintBuiltInApps();
        return EXIT_PASSED;
    }
    std::string script;
    StringList files;
    bool summary = true;
    bool closeApps = false;
    bool dumpTree = false;
    const char* dumpSelector = nullptr;
    const bool keepApps = argc >= 3 && strcmp(argv[2], "--keep-apps") == 0;

    if (strcmp(command, "run") == 0 && argc >= (keepApps ? 4 : 3)) {
        for (int i = keepApps ? 3 : 2; i < argc; i++) {
            if (!expandPattern(argv[i], files)) {
                return EXIT_ERROR;
            }
        }
    } else if (strcmp(command, "-e") == 0 && argc >= 3) {
        for (int i = 2; i < argc; i++) {
            if (i > 2) {
                script += ' ';
            }
            script += argv[i];
        }
    } else if (strcmp(command, "dump") == 0 && argc <= 3) {
        dumpTree = true;
        dumpSelector = argc == 3 ? argv[2] : nullptr;
    } else if (strcmp(command, "close") == 0 && argc == 2) {
        closeApps = true;
        summary = false;
    } else {
        printUsage();
        return EXIT_ERROR;
    }

    if (const error_t error = inputInit(); error != ERROR_NONE) {
        printf("error: can't create the input devices: %s\n", error_to_string(error));
        return EXIT_ERROR;
    }
    sessionHandleSignals();
    int result;
    if (dumpTree) {
        result = exitCode(dump(dumpSelector));
    } else if (!files.empty()) {
        result = runFiles(files, !keepApps);
    } else {
        const Result scriptResult = run(script.c_str(), closeApps ? "close" : "arguments", closeApps);
        if (summary) {
            printChecks(scriptResult);
        }
        result = exitCode(scriptResult);
    }
    // The last line, so no output of a script can come after it. Devices don't always pass on the exit code.
    printf("automatron result %s\n", result == EXIT_PASSED ? "PASS" : (result == EXIT_CHECKS_FAILED ? "FAIL" : "ERROR"));
    return result;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "automatron",
    .name = "automatron",
    .category = APP_CATEGORY_SYSTEM,
    .location = { .type = APP_LOCATION_MEMORY, .location = reinterpret_cast<void*>(main) },
    .flags = APP_MANIFEST_FLAG_HEADLESS,
    .stack = { .depth = 12288, .desired_memory_capability = 0 },
};

} // namespace tt::app::automatron

#endif
