// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#include <string>

// Resolves an AppManifestBinding::binary filename (without extension) to its installed path
// under this fixed, predictable location, mirroring what each platform's own loader
// (app_posix_loader_service.cpp / app_esp32_loader_service.cpp) already resolves a plain
// ".so"/".elf" AppLocation::location straight through unchanged - so setting location.location
// to this exact path means neither loader needs to guess which of a package's several binaries
// an AppManifest refers to.
inline std::string app_resolve_binary_path(const std::string& install_dir, const std::string& binary) {
#ifdef ESP_PLATFORM
    return install_dir + "/bin/" CONFIG_IDF_TARGET "/" + binary + ".elf";
#else
    return install_dir + "/bin/" TACTILITY_POSIX_PLATFORM "/" + binary + ".so";
#endif
}

/** @return the file extension after the last dot in the file name, or nullptr for a plain name. */
inline const char* app_binary_file_extension(const std::string& binary) {
    const size_t slash = binary.rfind('/');
    const size_t dot = binary.rfind('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return nullptr;
    }
    return binary.c_str() + dot + 1;
}

inline bool app_binary_is_file(const std::string& binary) {
    return app_binary_file_extension(binary) != nullptr;
}

/** Resolves an extension-based app's file inside its install directory. */
inline std::string app_resolve_file_path(const std::string& install_dir, const std::string& binary) {
    return install_dir + "/" + binary;
}


