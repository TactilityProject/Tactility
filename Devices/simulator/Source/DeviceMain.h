#pragma once

#include "SimulatorProfile.h"

#include <sdl/sdl_host_main.h>

#include <sys/stat.h>

extern "C" {
void app_main(); // ESP-IDF's main function, implemented in the application
}

int main(int, char** argv) {
    simulator::setProcessArguments(argv);
    // The folder for the "data" file system is not in the repository
    mkdir("data", 0755);
    sdl_host_main(app_main);
    return 0;
}
