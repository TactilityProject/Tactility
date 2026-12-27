// SPDX-License-Identifier: Apache-2.0
#include <app/private/manifest_set.h>

#include <tactility/Memory.hpp>
#include <tactility/MutexGuard.hpp>
#include <tactility/OwnedMutex.hpp>

#include <tactility/check.h>
#include <tactility/std/string.hpp>

#include <functional>
#include <set>

namespace {

// The strings of a set don't move when others are added
using PathSet = std::set<tt::std::string, std::less<>, tt::OptExternalAllocator<tt::std::string>>;

tt::OwnedMutex paths_mutex;

PathSet& paths() {
    static PathSet* instance = tt::newObject<PathSet>();
    check(instance != nullptr);
    return *instance;
}

} // namespace

const char* app_manifest_intern_path(const std::string& path) {
    const tt::MutexGuard lock(paths_mutex);
    return paths().emplace(path.c_str()).first->c_str();
}
