#!/usr/bin/env python3

import os
import sys
import importlib.util
from textwrap import dedent

_shared_spec = importlib.util.spec_from_file_location("release_sdk_shared", os.path.join("Buildscripts", "release-sdk-shared.py"))
shared = importlib.util.module_from_spec(_shared_spec)
_shared_spec.loader.exec_module(shared)

def create_module_cmakelists(module_name, requires=()):
    # Headers only: apps resolve the symbols of a module against the Tactility process that loads them
    content = dedent(f'''
    cmake_minimum_required(VERSION 3.20)
    add_library({module_name} INTERFACE)
    target_include_directories({module_name} INTERFACE "${{CMAKE_CURRENT_LIST_DIR}}/include")
    ''')
    if requires:
        content += f"target_link_libraries({module_name} INTERFACE {' '.join(requires)})\n"
    # LVGL is only available to apps that require lvgl-module
    if module_name == 'lvgl-module':
        content += dedent('''
        target_include_directories(lvgl-module INTERFACE "${CMAKE_CURRENT_LIST_DIR}/../../Libraries/lvgl/include")
        target_compile_definitions(lvgl-module INTERFACE LV_LVGL_H_INCLUDE_SIMPLE)
        ''')
    return content

def add_module(target_path, module_name, build_path):
    mappings = shared.get_module_mappings(module_name, f'{build_path}/Modules/{module_name}/lib{module_name}.a')
    shared.map_copy(mappings, target_path)
    cmakelists_content = create_module_cmakelists(module_name, shared.get_module_sdk_requires(module_name))
    shared.write_module_cmakelists(os.path.join(target_path, f"Modules/{module_name}/CMakeLists.txt"), cmakelists_content)

def main():
    if len(sys.argv) < 2:
        print("Usage: release-sdk-posix.py [target_path] [build_path] [toolchain_path]")
        print("Example: release-sdk-posix.py release/TactilitySDK")
        print("Example: release-sdk-posix.py release/TactilitySDK build-sdk-linux-aarch64 Buildscripts/linux")
        print("  build_path: the POSIX build to package, buildsim by default")
        print("  toolchain_path: the container recipe of a cross build, which tt uses to build apps")
        sys.exit(1)

    esp_idf_version = os.environ.get("ESP_IDF_VERSION", "")
    if esp_idf_version:
        print("Error: ESP_IDF_VERSION environment variable is set - this script packages the POSIX/simulator build, run it outside an ESP-IDF environment")
        sys.exit(1)

    target_path = os.path.abspath(sys.argv[1])
    build_path = sys.argv[2] if len(sys.argv) > 2 else "buildsim"
    toolchain_path = sys.argv[3] if len(sys.argv) > 3 else None
    os.makedirs(target_path, exist_ok=True)

    # Mapping logic
    mappings = shared.get_common_mappings() + [
        # TactilityKernel
        {'src': f'{build_path}/TactilityKernel/libTactilityKernel.a', 'dst': 'Libraries/TactilityKernel/binary/'},
        # FreeRTOS-Kernel - TactilityKernel's public headers (tactility/freertos/*.h) include the
        # real FreeRTOS.h/task.h/etc directly, unlike ESP32 where ESP-IDF's own "freertos"
        # component and Kconfig-generated FreeRTOSConfig.h are already part of every project.
        {'src': 'Libraries/FreeRTOS-Kernel/include/**', 'dst': 'Libraries/FreeRTOS-Kernel/include/'},
        {'src': 'Libraries/FreeRTOS-Kernel/portable/ThirdParty/GCC/Posix/*.h', 'dst': 'Libraries/FreeRTOS-Kernel/portable/ThirdParty/GCC/Posix/'},
        {'src': 'Libraries/FreeRTOS-Kernel/portable/ThirdParty/GCC/Posix/utils/*.h', 'dst': 'Libraries/FreeRTOS-Kernel/portable/ThirdParty/GCC/Posix/utils/'},
        {'src': 'Libraries/FreeRTOS-Kernel/LICENSE*.*', 'dst': 'Libraries/FreeRTOS-Kernel/'},
        {'src': 'Platforms/platform-posix/freertos/FreeRTOSConfig.h', 'dst': 'Libraries/FreeRTOS-Kernel/include/'},
        # lvgl (basics)
        {'src': f'{build_path}/Libraries/lvgl/lib/liblvgl.a', 'dst': 'Libraries/lvgl/binary/liblvgl.a'},
        {'src': 'lv_conf.h', 'dst': 'Libraries/lvgl/include/'},
        # minitar
        {'src': f'{build_path}/Libraries/minitar/libminitar.a', 'dst': 'Libraries/minitar/binary/'},
        # minmea
        {'src': f'{build_path}/Libraries/minmea/libminmea.a', 'dst': 'Libraries/minmea/binary/'},
    ]

    shared.map_copy(mappings, target_path)

    # Modules
    module_names = shared.read_module_list(os.path.join('Buildscripts', 'release-sdk-modules.txt'))
    for module_name in module_names:
        add_module(target_path, module_name, build_path)

    if toolchain_path is not None:
        shared.map_copy([{'src': f'{toolchain_path}/*', 'dst': 'Toolchain/'}], target_path)

    # Final scripts - copied verbatim
    shared.write_version_file(target_path)
    shared.generate_tactility_sdk_cmake(target_path, 'posix')
    shared.generate_tactility_sdk_top_cmakelists(target_path)

if __name__ == "__main__":
    main()
