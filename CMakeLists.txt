cmake_minimum_required(VERSION 3.20)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_ASM_COMPILE_OBJECT "${CMAKE_CXX_COMPILER_TARGET}")

include("Buildscripts/version.cmake")
include("Buildscripts/logo.cmake")

string(ASCII 27 Esc)
set(ColorReset "${Esc}[m")
set(Cyan "${Esc}[36m")

add_compile_definitions(TT_VERSION="${TACTILITY_VERSION}")

# tactility_add_module() macro
include("Buildscripts/module.cmake")

# Determine device identifier and project location
include("Buildscripts/device.cmake")

if (DEFINED ENV{ESP_IDF_VERSION})
    init_tactility_globals("sdkconfig")
    get_property(TACTILITY_DEVICE_PROJECT GLOBAL PROPERTY TACTILITY_DEVICE_PROJECT)
    get_property(TACTILITY_DEVICE_ID GLOBAL PROPERTY TACTILITY_DEVICE_ID)
else ()
    set(TT_POSIX_DEVICE "simulator" CACHE STRING "The device of the POSIX build: a folder in Devices/ (simulator, linux-desktop)")
    set(TACTILITY_DEVICE_PROJECT "Devices/${TT_POSIX_DEVICE}")
    set(TACTILITY_DEVICE_ID "${TT_POSIX_DEVICE}")
    set_property(GLOBAL PROPERTY TACTILITY_DEVICE_PROJECT ${TACTILITY_DEVICE_PROJECT})
    set_property(GLOBAL PROPERTY TACTILITY_DEVICE_ID ${TACTILITY_DEVICE_ID})
endif ()

if (DEFINED ENV{ESP_IDF_VERSION})
    message("Using ESP-IDF ${Cyan}v$ENV{ESP_IDF_VERSION}${ColorReset}")
    include($ENV{IDF_PATH}/tools/cmake/project.cmake)

    set(COMPONENTS Tactility)
    set(EXTRA_COMPONENT_DIRS
        # Tactility must be discovered first: its CMakeLists.txt calls init_tactility_globals(),
        # which other components' CMakeLists.txt (e.g. lvgl-module) rely on having already run to
        # read back TACTILITY_DEVICE_ID/TACTILITY_DEVICE_PROJECT via get_property().
        # ESP-IDF's requirements-discovery pass processes EXTRA_COMPONENT_DIRS in an isolated sub-process,
        # in the order listed here, so this must stay first now that Firmware no longer exists as a separate component.
        "Tactility"
        "Devices/${TACTILITY_DEVICE_PROJECT}"
        "Drivers"
        "Modules"
        "Platforms/platform-esp32"
        "TactilityKernel"
        "TactilityFreeRtos"
        "Libraries/lv_screenshot"
        "Libraries/tarlet"
        "Libraries/minmea"
        "Libraries/nanosvg"
        "Libraries/QRCode"
        "Libraries/esp32-audio-codec"
    )

    set(EXCLUDE_COMPONENTS "Simulator")

    # panic_info_t is architecture-independent (esp_private/panic_internal.h), wrap applies to every target; PanicHandler.cpp branches internally per architecture.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=esp_panic_handler" APPEND)

    # Wraps newlib's reentrant syscall stubs, not the plain read()/write()/close() newlib itself.
    # Implements as thin wrappers around them. newlib's own stdio (fflush()'s buffer-flush path in particular)
    # calls these _r stubs directly, bypassing the plain names entirely.
    # See Modules/app-esp32-module/source/stdio_wrap.cpp's own comment for the exact call chain.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_read_r" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_write_r" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_close_r" APPEND)

    # ioctl()/getcwd()/chdir() have no reentrant _r stubs either.
    # esp_libc's realpath.c and vfs_calls.c define the plain names directly (getcwd()/chdir() as stubs.
    # esp_libc has no real per-process cwd of its own - which is exactly what these wraps replace).
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=ioctl" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=getcwd" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=chdir" APPEND)

    # fstat()/isatty() go through _fstat_r. poll() and tcgetattr()/tcsetattr() are defined directly (poll.c, vfs_calls.c).
    # Wrapped so app fds report as polling-capable raw character devices.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_fstat_r" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=poll" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=tcgetattr" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=tcsetattr" APPEND)

    # Warns about files that are opened on the LVGL task. See Modules/lvgl-module/source/arch/lvgl_esp32.c.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=fopen" APPEND)

    # elf_loader's full D-cache write-back must not run concurrently with a cache operation on the other core.
    # See Modules/app-esp32-module/source/elf_cache.cpp.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=esp_elf_arch_flush" APPEND)

    # elf_loader's Xtensa relocation drops GLOB_DAT/JMP_SLOT addends. See Modules/app-esp32-module/source/elf_relocate.cpp.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=esp_elf_arch_relocate" APPEND)

    # elf_loader maps pointers one past the end of a section to 0. See Modules/app-esp32-module/source/elf_relocate.cpp.
    # TODO: Remove when issue is resolved: https://github.com/espressif/esp-iot-solution/issues/854
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=esp_elf_map_sym" APPEND)

    # Starting a netif twice asserts in lwip, and the co-processor can send the station start event more than once.
    # See Platforms/platform-esp32/source/drivers/esp32_wifi.cpp.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=esp_netif_action_start" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=esp_netif_action_stop" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=esp_netif_destroy" APPEND)

    # NimBLE pairs again when a bonded peripheral claims that it lost its keys, so another device could take its place.
    # See Platforms/platform-esp32/source/drivers/bluetooth/esp32_ble_central.cpp.
    idf_build_set_property(COMPILE_DEFINITIONS "MYNEWT_VAL_BLE_RESTART_PAIR=0" APPEND)

    # exit() from an app ends only that app (see app_scheduler_exit_current()) instead of aborting.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=exit" APPEND)

    # opendir()/readdir()/closedir() also define the plain names directly (vfs_calls.c).
    # Wrapped so opendir("/") synthesizes a listing of own registered filesystems instead of ENOENT.
    # See Modules/app-esp32-module/source/root_dir.cpp.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=opendir" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=readdir" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=closedir" APPEND)

    # mkdir() is an alias in vfs_calls.c. Wrapped so an existing mount root reports EEXIST.
    # See Modules/app-esp32-module/source/path_wrap.cpp.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=mkdir" APPEND)

    # Path-based VFS calls are aliases in vfs_calls.c. Wrapped so an app's relative path is resolved against its cwd,
    # and a NULL path fails with EFAULT instead of crashing. See Modules/app-esp32-module/source/path_wrap.cpp.
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_open_r" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_stat_r" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_link_r" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_unlink_r" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_rename_r" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=truncate" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=access" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=utime" APPEND)
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=rmdir" APPEND)

    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=lv_textarea_create" APPEND)

else ()
    message("Building for sim target")
    # eps-idf generates these from Kconfig, but posix build isn't set up with Kconfig.
    add_compile_definitions(CONFIG_TT_DEVICE_ID="${TACTILITY_DEVICE_ID}")
    if (TACTILITY_DEVICE_ID STREQUAL "simulator")
        add_compile_definitions(CONFIG_TT_DEVICE_NAME="Simulator")
        add_compile_definitions(CONFIG_TT_DEVICE_VENDOR="")
        add_compile_definitions(CONFIG_TT_DEVICE_NAME_SIMPLE="Simulator")
    else ()
        # Same naming rules as device.py
        file(STRINGS "${TACTILITY_DEVICE_PROJECT}/device.properties" device_vendor REGEX "^general\\.vendor=")
        file(STRINGS "${TACTILITY_DEVICE_PROJECT}/device.properties" device_name REGEX "^general\\.name=")
        string(REGEX REPLACE "^general\\.vendor=" "" device_vendor "${device_vendor}")
        string(REGEX REPLACE "^general\\.name=" "" device_name "${device_name}")
        if (device_vendor STREQUAL "" OR device_vendor STREQUAL device_name)
            add_compile_definitions(CONFIG_TT_DEVICE_NAME="${device_name}")
        else ()
            add_compile_definitions(CONFIG_TT_DEVICE_NAME="${device_vendor} ${device_name}")
        endif ()
        add_compile_definitions(CONFIG_TT_DEVICE_VENDOR="${device_vendor}")
        add_compile_definitions(CONFIG_TT_DEVICE_NAME_SIMPLE="${device_name}")
    endif ()
    if (TACTILITY_DEVICE_ID STREQUAL "linux-desktop")
        add_compile_definitions(CONFIG_TT_WINDOW_MODE_STACKED=1)
        add_compile_definitions(CONFIG_TT_STACKED_WINDOWS_FLOATING=1)
    endif ()
    add_compile_definitions(CONFIG_TT_AUTO_START_APP_ID="")
    # Empty for builds that run on other computers: the simulator then uses the data folder next to its executable
    set(TT_SIM_ROOT_PATH "${CMAKE_CURRENT_SOURCE_DIR}/Data/data" CACHE STRING "Root path of the user data of the simulator")
    add_compile_definitions(CONFIG_TT_ROOT_PATH="${TT_SIM_ROOT_PATH}")
    # Switch off to build the simulator with English only, like a device without CONFIG_TT_LANGUAGE_SELECTION
    option(TT_SIM_LANGUAGE_SELECTION "Build the simulator with the translations" ON)
    if (TT_SIM_LANGUAGE_SELECTION)
        add_compile_definitions(CONFIG_TT_LANGUAGE_SELECTION=1)
    endif ()

endif ()

project(Tactility)

# CMAKE_SYSTEM_PROCESSOR is set by project()
if (NOT DEFINED ENV{ESP_IDF_VERSION} AND TACTILITY_DEVICE_ID STREQUAL "linux-desktop")
    # The CDN has a build per architecture, see Buildscripts/CDN/generate-firmware-files.py
    add_compile_definitions(TT_FIRMWARE_UPDATE_ID="${TACTILITY_DEVICE_ID}-${CMAKE_SYSTEM_PROCESSOR}")
endif ()

if (DEFINED ENV{ESP_IDF_VERSION})
    # PanicHandler.cpp's RISC-V callstack walker requires s0 to stay a frame pointer, which GCC
    # does not guarantee without this flag. CONFIG_ESP_SYSTEM_USE_FRAME_POINTER does not add it
    # (it only selects which ESP-IDF backtrace-printing function gets compiled), and can't be used
    # instead: the bootloader shares this project's sdkconfig with no per-subproject override, and
    # enabling it there overflows the bootloader's fixed partition budget. Setting the flag here via
    # idf_build_set_property() only affects this project's own configure, not the bootloader's
    # separate one, so it's naturally excluded. Gated to RISC-V since Xtensa never reads s0 this way.
    # Must run after project(Tactility) above - project() initializes default build specifications
    # that would otherwise overwrite this.
    if(CONFIG_IDF_TARGET_ARCH_RISCV)
        idf_build_set_property(COMPILE_OPTIONS "-fno-omit-frame-pointer" APPEND)
    endif()

    # The locale, stream and floating point formatting code of libstdc++ takes about 200 KiB, see the script
    idf_build_get_property(TACTILITY_ELF EXECUTABLE)
    add_custom_command(TARGET ${TACTILITY_ELF} POST_BUILD
        COMMAND python "${CMAKE_SOURCE_DIR}/Buildscripts/check-libstdcxx.py" "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.map"
        VERBATIM
    )

    # Warns when the trusted root certificates (CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE_PATH) are old
    add_custom_command(TARGET ${TACTILITY_ELF} POST_BUILD
        COMMAND python "${CMAKE_SOURCE_DIR}/Buildscripts/update-ca-bundle.py" --check
        VERBATIM
    )
endif ()

# Defined as regular project for PC and component for ESP
if (NOT DEFINED ENV{ESP_IDF_VERSION})
    add_subdirectory(Tactility)
    add_subdirectory(TactilityFreeRtos)
    add_subdirectory(TactilityKernel)
    add_subdirectory(Platforms/platform-posix)
    add_subdirectory(${TACTILITY_DEVICE_PROJECT})
    add_subdirectory(Drivers/sdl-module)
    # Needs the D-Bus development files, which only the devices that use it require
    if (TACTILITY_DEVICE_ID STREQUAL "linux-desktop")
        add_subdirectory(Drivers/networkmanager-module)
        add_subdirectory(Drivers/bluez-module)
    endif ()
    add_subdirectory(Libraries/lv_screenshot)
    add_subdirectory(Libraries/QRCode)
    add_subdirectory(Libraries/tarlet)
    add_subdirectory(Libraries/minmea)
    add_subdirectory(Libraries/nanosvg)
    add_subdirectory(Modules/lvgl-module)
    add_subdirectory(Modules/audio-decoder-module)
    add_subdirectory(Modules/binfont-module)
    add_subdirectory(Modules/lodepng-module)
    add_subdirectory(Modules/nanopb-module)
    add_subdirectory(Modules/c-symbols-module)
    add_subdirectory(Modules/cpp-symbols-module)
    add_subdirectory(Modules/crypt-module)
    add_subdirectory(Modules/development-module)
    add_subdirectory(Modules/freertos-module)
    add_subdirectory(Modules/gps-module)
    add_subdirectory(Modules/graphics-module)
    add_subdirectory(Modules/http-module)
    add_subdirectory(Modules/jpeg-module)
    add_subdirectory(Modules/json-stream-module)
    add_subdirectory(Modules/localisation-module)
    add_subdirectory(Modules/miniz-module)
    add_subdirectory(Modules/location-module)
    add_subdirectory(Modules/mbedtls-module)
    add_subdirectory(Modules/mesh-module)
    add_subdirectory(Modules/mesh-meshcore-module)
    add_subdirectory(Modules/mesh-meshtastic-module)
    add_subdirectory(Modules/nfc-module)
    add_subdirectory(Modules/notification-module)
    add_subdirectory(Modules/posix-symbols-module)
    add_subdirectory(Modules/pthread-module)
    add_subdirectory(Modules/service-module)
    add_subdirectory(Modules/sound-module)
    add_subdirectory(Modules/bluetooth-module)
    add_subdirectory(Modules/wifi-module)
    add_subdirectory(Modules/app-module)
    add_subdirectory(Modules/app-hub-module)
    add_subdirectory(Modules/coreutils-module)
    add_subdirectory(Modules/app-posix-module)
    add_subdirectory(Modules/lvgl-window-manager-module)
    add_subdirectory(Drivers/gps-uart-module)
    # Built on sim so their protocol code is covered by their tests
    add_subdirectory(Drivers/pn532-module)
    add_subdirectory(Drivers/st25r3916-module)
    add_subdirectory(Drivers/mock-drivers-module)
    # Kernel-only software aggregate; built on sim so its device-lifecycle behavior
    # is covered by Drivers/audio-stream-module/tests.
    add_subdirectory(Drivers/audio-stream-module)

    # FreeRTOS
    set(FREERTOS_CONFIG_FILE_DIRECTORY ${PROJECT_SOURCE_DIR}/Platforms/platform-posix/freertos CACHE STRING "")
    set(FREERTOS_PORT GCC_POSIX CACHE STRING "")
    # FreeRTOS 11 no longer picks a heap implementation by default
    set(FREERTOS_HEAP 4 CACHE STRING "")
    add_subdirectory(Libraries/FreeRTOS-Kernel)
    target_compile_definitions(freertos_kernel PUBLIC "projCOVERAGE_TEST=0")
    # xTaskCreate() and vTaskDelete() are defined by freertos_task_hooks.c instead, see its header
    set_source_files_properties(Libraries/FreeRTOS-Kernel/tasks.c
        TARGET_DIRECTORY freertos_kernel
        PROPERTIES COMPILE_DEFINITIONS "xTaskCreate=freertos_real_xTaskCreate;vTaskDelete=freertos_real_vTaskDelete"
    )
    # vPortCancelThread() is wrapped by freertos_task_hooks.c, see its header
    set_source_files_properties(Libraries/FreeRTOS-Kernel/portable/ThirdParty/GCC/Posix/port.c
        TARGET_DIRECTORY freertos_kernel_port
        PROPERTIES COMPILE_DEFINITIONS "vPortCancelThread=freertos_real_vPortCancelThread"
    )
    target_sources(freertos_kernel PRIVATE Platforms/platform-posix/freertos/freertos_task_hooks.c)
    target_include_directories(freertos_kernel PUBLIC Platforms/platform-posix/freertos)

    # EmbedTLS
    set(ENABLE_TESTING OFF)
    set(ENABLE_PROGRAMS OFF)
    # Always optimized, as a TLS handshake takes about 100 ms without it
    set(TACTILITY_C_FLAGS "${CMAKE_C_FLAGS}")
    string(APPEND CMAKE_C_FLAGS " -O2")
    add_subdirectory(Libraries/mbedtls)
    set(CMAKE_C_FLAGS "${TACTILITY_C_FLAGS}")

    # SDL
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    add_subdirectory(Libraries/SDL) # Added as idf component for ESP and as library for other targets

    # LVGL
    set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
    set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    add_subdirectory(Libraries/lvgl) # Added as idf component for ESP and as library for other targets
    # PUBLIC: lvgl.h includes the SDL driver headers when LV_USE_PRIVATE_API is set
    target_link_libraries(lvgl PUBLIC SDL2-static)
    # lvgl calls the memory functions of lvgl-module, so the linker must scan lvgl-module again after lvgl
    target_link_libraries(lvgl INTERFACE $<LINK_ONLY:lvgl-module>)

    # Tests
    add_subdirectory(Tests)

endif ()
