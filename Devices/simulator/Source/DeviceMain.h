#pragma once

#include "SimulatorProfile.h"

#include <sdl/sdl_host_main.h>
#include <tactility/log.h>
#include <tactility/paths.h>

#include <climits>
#include <cstdlib>
#include <libgen.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
void app_main(); // ESP-IDF's main function, implemented in the application
}

/** Builds without a root path keep the user data in the data folder next to the executable */
static void useDataFolderNextToExecutable(const char* argv0) {
    char executable[PATH_MAX];
    if (realpath(argv0, executable) == nullptr || chdir(dirname(executable)) != 0) {
        LOG_E("Simulator", "Failed to find the folder of the executable, using the working directory");
    }
    mkdir("data", 0755);
    // Must stay valid while the process runs
    static char root_path[PATH_MAX];
    if (realpath("data", root_path) != nullptr) {
        paths_set_root_path_override(root_path);
    } else {
        LOG_E("Simulator", "Failed to resolve the data folder");
    }
}

int main(int, char** argv) {
    simulator::setProcessArguments(argv);
    if (CONFIG_TT_ROOT_PATH[0] == '\0') {
        useDataFolderNextToExecutable(argv[0]);
    }
    // The folder for the "data" file system is not in the repository
    mkdir("data", 0755);
    sdl_host_main(app_main);
    return 0;
}
