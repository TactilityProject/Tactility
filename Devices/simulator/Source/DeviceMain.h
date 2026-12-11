#pragma once

#include "SimulatorProfile.h"

#include <sdl/sdl_host_main.h>
#include <tactility/log.h>
#include <tactility/paths.h>

#include <climits>
#include <cstdlib>
#include <string>
#include <libgen.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
void app_main(); // ESP-IDF's main function, implemented in the application
}

/** Builds without a root path keep the user data in the data folder next to the executable */
static bool useDataFolderNextToExecutable() {
    std::string executable = simulator::getExecutablePath();
    if (executable.empty() || chdir(dirname(executable.data())) != 0) {
        LOG_E("Simulator", "Failed to find the folder of the executable, using the working directory");
    }
    mkdir("data", 0755);
    // Must stay valid while the process runs
    static char root_path[PATH_MAX];
    if (realpath("data", root_path) == nullptr) {
        LOG_E("Simulator", "Failed to resolve the data folder");
        return false;
    }
    paths_set_root_path_override(root_path);
    char data_path[FILE_MAX_PATH_STRING_LENGTH];
    if (paths_get_data_path(data_path, sizeof(data_path)) != ERROR_NONE) {
        LOG_E("Simulator", "The path of the data folder is too long: %s", root_path);
        return false;
    }
    return true;
}

int main(int, char** argv) {
    simulator::setProcessArguments(argv);
    if (CONFIG_TT_ROOT_PATH[0] == '\0' && !useDataFolderNextToExecutable()) {
        return 1;
    }
    // The folder for the "data" file system is not in the repository
    mkdir("data", 0755);
    sdl_host_main(app_main);
    return 0;
}
