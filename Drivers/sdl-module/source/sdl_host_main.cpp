// SPDX-License-Identifier: Apache-2.0
#include <sdl/sdl_bridge.h>
#include <sdl/sdl_host_main.h>

#include <tactility/posix_host.h>

extern "C" void sdl_host_main(SdlHostMainFunction function) {
    // macOS requires SDL/Cocoa window creation, event pumping and rendering to happen on the real OS main thread
    posix_host_start(function);
    sdl_bridge_run_main_loop();
}
