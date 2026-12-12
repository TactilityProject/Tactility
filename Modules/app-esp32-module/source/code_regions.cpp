// SPDX-License-Identifier: Apache-2.0
#include "code_regions.h"

#include <app_esp32/code_regions.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/memory.h>

#include <sdkconfig.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>
#include <string_view>

namespace {

constexpr size_t MAX_REGIONS = 16;
constexpr size_t NAME_SIZE = 32;

struct CodeRegion {
    /** 0 when the slot is free */
    std::atomic<uintptr_t> start { 0 };
    size_t size = 0;
    char name[NAME_SIZE] = {};
};

struct CodeRegions {
    Mutex mutex {};
    CodeRegion regions[MAX_REGIONS];
};

// In internal RAM, because the panic handler reads it, also when the cache is disabled
std::atomic<CodeRegions*> instance { nullptr };

/** The package id for a binary at {install dir}/bin/{target}/{file}, the file name otherwise */
std::string_view get_name(std::string_view path) {
    const auto separator = path.find_last_of('/');
    if (separator == std::string_view::npos) {
        return path;
    }
    const auto file_name = path.substr(separator + 1);
    const auto directory = path.substr(0, separator);
    constexpr std::string_view binary_directory = "/bin/" CONFIG_IDF_TARGET;
    if (!directory.ends_with(binary_directory)) {
        return file_name;
    }
    const auto install_directory = directory.substr(0, directory.size() - binary_directory.size());
    const auto package_separator = install_directory.find_last_of('/');
    const auto package_id = package_separator == std::string_view::npos ? install_directory : install_directory.substr(package_separator + 1);
    return package_id.empty() ? file_name : package_id;
}

} // namespace

error_t code_regions_construct() {
    static constexpr MemoryPolicy policy = { .required = MEMORY_CAPABILITY_INTERNAL, .desired = 0, .alignment = alignof(CodeRegions) };
    void* memory = memory_alloc_with_policy(sizeof(CodeRegions), &policy);
    if (memory == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    auto* regions = new (memory) CodeRegions();
    mutex_construct(&regions->mutex);
    if (regions->mutex.handle == nullptr) {
        regions->~CodeRegions();
        memory_free(memory);
        return ERROR_OUT_OF_MEMORY;
    }
    instance = regions;
    return ERROR_NONE;
}

void code_regions_destruct() {
    auto* regions = instance.exchange(nullptr);
    if (regions == nullptr) {
        return;
    }
    mutex_destruct(&regions->mutex);
    regions->~CodeRegions();
    memory_free(regions);
}

void code_regions_add(uintptr_t start, size_t size, const char* binary_path) {
    auto* regions = instance.load();
    if (regions == nullptr || start == 0 || size == 0) {
        return;
    }
    const auto name = get_name(binary_path);
    mutex_lock(&regions->mutex);
    for (auto& region : regions->regions) {
        if (region.start.load(std::memory_order_relaxed) == 0) {
            region.size = size;
            const size_t length = std::min(name.size(), NAME_SIZE - 1);
            memcpy(region.name, name.data(), length);
            region.name[length] = '\0';
            region.start.store(start, std::memory_order_release);
            break;
        }
    }
    mutex_unlock(&regions->mutex);
}

void code_regions_remove(uintptr_t start) {
    auto* regions = instance.load();
    if (regions == nullptr || start == 0) {
        return;
    }
    mutex_lock(&regions->mutex);
    for (auto& region : regions->regions) {
        if (region.start.load(std::memory_order_relaxed) == start) {
            region.start.store(0, std::memory_order_release);
            break;
        }
    }
    mutex_unlock(&regions->mutex);
}

extern "C" bool app_esp32_find_code_region(uintptr_t address, char* out_name, size_t name_size, uintptr_t* out_offset) {
    auto* regions = instance.load();
    if (regions == nullptr) {
        return false;
    }
    for (auto& region : regions->regions) {
        const uintptr_t start = region.start.load(std::memory_order_acquire);
        if (start != 0 && address >= start && address - start < region.size) {
            if (name_size > 0) {
                strncpy(out_name, region.name, name_size - 1);
                out_name[name_size - 1] = '\0';
            }
            *out_offset = address - start;
            return true;
        }
    }
    return false;
}
