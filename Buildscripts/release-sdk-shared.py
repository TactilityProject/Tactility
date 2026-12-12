#!/usr/bin/env python3

# Functions shared between release-sdk-esp32.py and release-sdk-posix.py. Not runnable on its
# own; loaded by those scripts via importlib (its hyphenated filename isn't a valid Python
# module name for a plain "import").

import os
import shutil
import glob
import sys

from build_version import read_build_version

def map_copy(mappings, target_base):
    """
    Helper function to map input files/directories to output files/directories.
    mappings: list of dicts with 'src' (glob pattern) and 'dst' (relative to target_base or absolute)
    'src' can be a single file or a directory (if it ends with /).
    """
    for mapping in mappings:
        src_pattern = mapping['src']
        dst_rel = mapping['dst']
        dst_path = os.path.join(target_base, dst_rel)

        # To preserve directory structure, we need to know where the wildcard starts
        # or have a way to determine the "base" of the search.
        # We'll split the pattern into a fixed base and a pattern part.

        # Simple heuristic: find the first occurrence of '*' or '?'
        wildcard_idx = -1
        for i, char in enumerate(src_pattern):
            if char in '*?':
                wildcard_idx = i
                break

        if wildcard_idx != -1:
            # Found a wildcard. The base is the directory containing it.
            pattern_base = os.path.dirname(src_pattern[:wildcard_idx])
        else:
            # No wildcard. If it's a directory, we might want to preserve its name?
            # For now, let's treat no-wildcard as no relative structure needed.
            pattern_base = None

        src_files = glob.glob(src_pattern, recursive=True)
        if not src_files:
            continue

        for src in src_files:
            if os.path.isdir(src):
                continue

            if pattern_base and src.startswith(pattern_base):
                # Calculate relative path from the base of the glob pattern
                rel_src = os.path.relpath(src, pattern_base)
                # If dst_rel ends with /, it's a target directory
                if dst_rel.endswith('/') or os.path.isdir(dst_path):
                    final_dst = os.path.join(dst_path, rel_src)
                else:
                    # If dst_rel is a file, we can't really preserve structure
                    # unless we join it. But usually it's a dir if structure is preserved.
                    final_dst = dst_path
            else:
                final_dst = dst_path if not (dst_rel.endswith('/') or os.path.isdir(dst_path)) else os.path.join(dst_path, os.path.basename(src))

            os.makedirs(os.path.dirname(final_dst), exist_ok=True)
            shutil.copy2(src, final_dst)

# Headers and licenses of libraries that a module exposes from outside its own directory
MODULE_EXTRA_MAPPINGS = {
    'json-stream-module': [
        {'src': 'Libraries/json-stream/include/json/*.h', 'dst': 'Modules/json-stream-module/include/json/'},
        {'src': 'Libraries/json-stream/LICENSE', 'dst': 'Modules/json-stream-module/LICENSE-json-stream.txt'},
    ],
    'miniz-module': [
        {'src': 'Libraries/miniz/miniz/miniz*.h', 'dst': 'Modules/miniz-module/include/'},
        {'src': 'Libraries/miniz/miniz/LICENSE', 'dst': 'Modules/miniz-module/LICENSE-miniz.txt'},
    ],
    'nanopb-module': [
        {'src': 'Libraries/nanopb/pb*.h', 'dst': 'Modules/nanopb-module/include/'},
        {'src': 'Libraries/nanopb/LICENSE.txt', 'dst': 'Modules/nanopb-module/LICENSE-nanopb.txt'},
    ],
}

# The SDK modules whose headers the public headers of a module include. An app that requires the
# module gets these too.
MODULE_SDK_REQUIRES = {
    'app-hub-module': ['app-module'],
    'binfont-module': ['graphics-module'],
    'jpeg-module': ['graphics-module'],
    'lvgl-window-manager-module': ['app-module', 'lvgl-module'],
}

def get_module_sdk_requires(module_name):
    return MODULE_SDK_REQUIRES.get(module_name, [])

def get_module_mappings(module_name, binary_path):
    """
    The headers, documentation and compiled library of a module.
    binary_path: the library that the build produced for the module
    """
    return [
        {'src': f'Modules/{module_name}/include/**', 'dst': f'Modules/{module_name}/include/'},
        {'src': f'Modules/{module_name}/*.md', 'dst': f'Modules/{module_name}/'},
        {'src': binary_path, 'dst': f'Modules/{module_name}/binary/lib{module_name}.a'},
    ] + MODULE_EXTRA_MAPPINGS.get(module_name, [])

def get_common_mappings():
    """The files of the SDK that are the same for every platform: everything but compiled libraries and platform configuration"""
    return [
        # TactilityFreeRtos
        {'src': 'TactilityFreeRtos/Include/**', 'dst': 'Libraries/TactilityFreeRtos/Include/'},
        {'src': 'TactilityFreeRtos/CMakeLists.txt', 'dst': 'Libraries/TactilityFreeRtos/'},
        {'src': 'TactilityFreeRtos/LICENSE*.*', 'dst': 'Libraries/TactilityFreeRtos/'},
        # TactilityKernel
        {'src': 'TactilityKernel/include/**', 'dst': 'Libraries/TactilityKernel/include/'},
        {'src': 'TactilityKernel/include-cpp/**', 'dst': 'Libraries/TactilityKernel/include-cpp/'},
        {'src': 'TactilityKernel/CMakeLists.txt', 'dst': 'Libraries/TactilityKernel/'},
        {'src': 'TactilityKernel/*.md', 'dst': 'Libraries/TactilityKernel/'},
        # lvgl (basics)
        {'src': 'Libraries/lvgl/lvgl.h', 'dst': 'Libraries/lvgl/include/'},
        {'src': 'Libraries/lvgl/lvgl_private.h', 'dst': 'Libraries/lvgl/include/'},
        {'src': 'Libraries/lvgl/include/**/*.h', 'dst': 'Libraries/lvgl/include/include/'},
        {'src': 'Libraries/lvgl/LICENCE*.*', 'dst': 'Libraries/lvgl/'},
        {'src': 'Libraries/lvgl/src/**/*.h', 'dst': 'Libraries/lvgl/include/src/'},
        # minitar
        {'src': 'Libraries/minitar/minitar/minitar.h', 'dst': 'Libraries/minitar/include/'},
        {'src': 'Libraries/minitar/minitar/LICENSE*', 'dst': 'Libraries/minitar/'},
        # minmea
        {'src': 'Libraries/minmea/Include/**', 'dst': 'Libraries/minmea/include/'},
        {'src': 'Libraries/minmea/CMakeLists.txt', 'dst': 'Libraries/minmea/'},
        {'src': 'Libraries/minmea/README.md', 'dst': 'Libraries/minmea/'},
        {'src': 'Libraries/minmea/LICENSE*.*', 'dst': 'Libraries/minmea/'},
        {'src': 'Libraries/minmea/COPYING', 'dst': 'Libraries/minmea/'},
    ]

def write_version_file(target_path):
    """The SDK's version.txt holds the version of the build, see Buildscripts/build_version.py"""
    with open(os.path.join(target_path, "version.txt"), "w") as f:
        f.write(read_build_version())

def write_module_cmakelists(path, content):
    with open(path, 'w') as f:
        f.write(content)

def read_module_list(path):
    """Reads a newline-separated module name list, skipping empty lines, and checks that each
    named module actually exists under Modules/ - exits the process with an error if not."""
    with open(path, 'r') as f:
        module_names = [line.strip() for line in f if line.strip()]

    for module_name in module_names:
        if not os.path.isdir(os.path.join('Modules', module_name)):
            print(f"Error: Modules/{module_name} does not exist (listed in {path})")
            sys.exit(1)

    return module_names

def generate_tactility_sdk_cmake(target_path, variant):
    """variant selects Buildscripts/TactilitySDK/TactilitySDK.{variant}.cmake (e.g. "esp32" or
    "posix") - always copied into the SDK as the platform-neutral name TactilitySDK.cmake."""
    src = os.path.join('Buildscripts', 'TactilitySDK', f'TactilitySDK.{variant}.cmake')
    shutil.copy2(src, os.path.join(target_path, 'TactilitySDK.cmake'))

def generate_tactility_sdk_top_cmakelists(target_path):
    src = os.path.join('Buildscripts', 'TactilitySDK', 'CMakeLists.txt')
    shutil.copy2(src, os.path.join(target_path, 'CMakeLists.txt'))
