#!/usr/bin/env python3

import os
import glob
import shutil
import subprocess
import sys
import importlib.util
from textwrap import dedent

_shared_spec = importlib.util.spec_from_file_location("release_sdk_shared", os.path.join("Buildscripts", "release-sdk-shared.py"))
shared = importlib.util.module_from_spec(_shared_spec)
_shared_spec.loader.exec_module(shared)

def get_driver_mappings(driver_name):
    return [
        {'src': f'Drivers/{driver_name}/include/**', 'dst': f'Drivers/{driver_name}/include/'},
        {'src': f'Drivers/{driver_name}/*.md', 'dst': f'Drivers/{driver_name}/'},
        {'src': f'build/esp-idf/{driver_name}/lib{driver_name}.a', 'dst': f'Drivers/{driver_name}/binary/lib{driver_name}.a'},
    ]

def create_module_cmakelists(module_name, requires=()):
    include_dirs = '"include"'
    lvgl = ''
    # LVGL is only available to apps that require lvgl-module
    if module_name == 'lvgl-module':
        include_dirs += ' "../../Libraries/lvgl/include"'
        lvgl = dedent('''
        add_prebuilt_library(lvgl "../../Libraries/lvgl/binary/liblvgl.a")
        target_link_libraries(${COMPONENT_LIB} INTERFACE lvgl)
        ''')
    requires_line = f"\n        REQUIRES {' '.join(requires)}" if requires else ''
    return dedent(f'''
    cmake_minimum_required(VERSION 3.20)
    idf_component_register(
        INCLUDE_DIRS {include_dirs}{requires_line}
    )
    add_prebuilt_library({module_name} "binary/lib{module_name}.a")
    ''') + lvgl

def driver_is_available(driver_name):
    """
    Some drivers only build for certain chip targets (e.g. sc2356-module is ESP32-P4 only,
    since it depends on esp_video/esp_cam_sensor/PPA which are themselves chip-restricted).
    Build output presence is the single source of truth for "does this driver support the
    current target" - no separate manifest to keep in sync with the real CMakeLists.txt
    REQUIRES/Kconfig guards.
    """
    binary_pattern = f'build/esp-idf/{driver_name}/lib{driver_name}.a'
    return bool(glob.glob(binary_pattern))

def add_driver(target_path, driver_name):
    mappings = get_driver_mappings(driver_name)
    shared.map_copy(mappings, target_path)
    cmakelists_content = create_module_cmakelists(driver_name)
    shared.write_module_cmakelists(os.path.join(target_path, f"Drivers/{driver_name}/CMakeLists.txt"), cmakelists_content)

def add_module(target_path, module_name):
    mappings = shared.get_module_mappings(module_name, f'build/esp-idf/{module_name}/lib{module_name}.a')
    shared.map_copy(mappings, target_path)
    cmakelists_content = create_module_cmakelists(module_name, shared.get_module_sdk_requires(module_name))
    shared.write_module_cmakelists(os.path.join(target_path, f"Modules/{module_name}/CMakeLists.txt"), cmakelists_content)

def get_idf_target():
    with open("sdkconfig", "r") as f:
        for line in f:
            if line.startswith("CONFIG_IDF_TARGET="):
                return line.split('=')[1].strip().strip('"')
    print("Error: CONFIG_IDF_TARGET not found in sdkconfig")
    sys.exit(1)

def add_app_sdkconfig(target_path):
    """Bundles the sdkconfig that apps must build with for this SDK's target."""
    filename = f"sdkconfig.app.{get_idf_target()}"
    src = os.path.join('Buildscripts', 'TactilitySDK', filename)
    if not os.path.isfile(src):
        print(f"Error: {src} does not exist")
        sys.exit(1)
    with open(src, "r") as f:
        content = f.read()
    # Some of these settings determine the size of structs that apps allocate, such as StaticTask_t
    with open(os.path.join('Buildscripts', 'sdkconfig-default.properties'), "r") as f:
        firmware_settings = [line for line in f if line.startswith(("CONFIG_FREERTOS_", "CONFIG_FATFS_"))]
    with open(os.path.join(target_path, filename), "w") as f:
        f.write(content.rstrip("\n") + "\n\n# Same as the firmware\n" + "".join(firmware_settings))

def main():
    if len(sys.argv) < 2:
        print("Usage: release-sdk-esp32.py [target_path]")
        print("Example: release-sdk-esp32.py release/TactilitySDK")
        sys.exit(1)

    esp_idf_version = os.environ.get("ESP_IDF_VERSION", "")
    if not esp_idf_version:
        print("Error: ESP_IDF_VERSION environment variable is not set")
        sys.exit(1)

    target_path = os.path.abspath(sys.argv[1])
    os.makedirs(target_path, exist_ok=True)

    # Mapping logic
    mappings = shared.get_common_mappings() + [
        # platform-esp32
        {'src': 'build/esp-idf/platform-esp32/libplatform-esp32.a', 'dst': 'Modules/platform-esp32/binary/'},
        {'src': 'Platforms/platform-esp32/include/**/*.h', 'dst': 'Modules/platform-esp32/include/'},
        # TactilityKernel
        {'src': 'build/esp-idf/TactilityKernel/libTactilityKernel.a', 'dst': 'Libraries/TactilityKernel/binary/'},
        # lvgl (basics)
        {'src': 'build/esp-idf/lvgl__lvgl/liblvgl__lvgl.a', 'dst': 'Libraries/lvgl/binary/liblvgl.a'},
        {'src': 'Libraries/lvgl/include/lvgl/config/lv_conf_kconfig.h', 'dst': 'Libraries/lvgl/include/lv_conf.h'},
        # elf_loader
        {'src': 'managed_components/espressif__elf_loader/*.cmake', 'dst': 'Libraries/elf_loader/'},
        {'src': 'managed_components/espressif__elf_loader/*.lf', 'dst': 'Libraries/elf_loader/'},
        {'src': 'managed_components/espressif__elf_loader/license.txt', 'dst': 'Libraries/elf_loader/'},
        # tarlet
        {'src': 'build/esp-idf/tarlet/libtarlet.a', 'dst': 'Libraries/tarlet/binary/'},
        # minmea
        {'src': 'build/esp-idf/minmea/libminmea.a', 'dst': 'Libraries/minmea/binary/'},
    ]

    shared.map_copy(mappings, target_path)

    # Modules
    module_names = shared.read_module_list(os.path.join('Buildscripts', 'release-sdk-modules.txt'))
    for module_name in module_names:
        add_module(target_path, module_name)

    # Final scripts - copied verbatim
    shared.write_version_file(target_path)
    shared.generate_tactility_sdk_cmake(target_path, 'esp32')
    shared.generate_tactility_sdk_top_cmakelists(target_path)
    add_app_sdkconfig(target_path)

    # Output ESP-IDF SDK version to file
    with open(os.path.join(target_path, "idf-version.txt"), "w") as f:
        f.write(esp_idf_version)

if __name__ == "__main__":
    main()
