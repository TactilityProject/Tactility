#pragma once

#include "LinuxDesktop.h"

#include <sdl/sdl_host_main.h>

extern "C" {
void app_main(); // ESP-IDF's main function, implemented in the application
}

int main(int argc, char** argv) {
    linux_desktop::prepare(argc, argv);
    if (linux_desktop::getMode() == linux_desktop::Mode::Kiosk) {
        linux_desktop::runKiosk(app_main);
    }
    sdl_host_main(app_main);
    return 0;
}
