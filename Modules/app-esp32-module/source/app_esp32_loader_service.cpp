// SPDX-License-Identifier: Apache-2.0
#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#include "tactility/memory.h"


#include <app/elf_check.h>
#include "code_regions.h"
#include "module_refs.h"

#include <app/loader.h>
#include <app/location.h>

#include <tactility/code_range.h>
#include <tactility/error.h>
#include <tactility/check.h>
#include <tactility/log.h>
#include <tactility/module.h>

#include <service/manager.h>

#include <esp_elf.h>
#include <esp_err.h>

#include <sys/stat.h>

#include <cstdio>
#include <new>
#include <string>

constexpr auto* TAG = "app_esp32_loader";

namespace {

/** load()-allocated state, passed back through run()/unload(). */
struct Esp32AppRuntime {
    esp_elf_t elf {};
    uint8_t* file_data = nullptr;
    ModuleRefs module_refs;
};

error_t read_file(const char* path, uint8_t** out_data, size_t* out_size) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        LOG_E(TAG, "Failed to open %s", path);
        return ERROR_NOT_FOUND;
    }

    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (size <= 0) {
        fclose(file);
        return ERROR_RESOURCE;
    }

    static constexpr MemoryPolicy policy = { .required = 0, .desired = 0, .alignment = 0};
    auto* data = static_cast<uint8_t*>(memory_alloc_with_policy(static_cast<size_t>(size), &policy));
    if (data == nullptr) {
        fclose(file);
        return ERROR_OUT_OF_MEMORY;
    }

    size_t read = fread(data, 1, static_cast<size_t>(size), file);
    fclose(file);

    if (read != static_cast<size_t>(size)) {
        memory_free(data);
        return ERROR_RESOURCE;
    }

    *out_data = data;
    *out_size = static_cast<size_t>(size);
    return ERROR_NONE;
}

size_t get_code_size(const esp_elf_t& elf) {
#if CONFIG_ELF_LOADER_BUS_ADDRESS_MIRROR
    return elf.sec[ELF_SEC_TEXT].size;
#else
    return elf.segment_size;
#endif
}

bool is_regular_file(const std::string& path) {
    struct stat path_stat {};
    return ::stat(path.c_str(), &path_stat) == 0 && S_ISREG(path_stat.st_mode);
}

// location.location can be either an app's install directory or the .elf file directly. A
// "packaged" app's install directory always holds its single binary at the fixed path
// {dir}/bin/{CONFIG_IDF_TARGET}/app.elf - a "terminal" app has no such file (its several
// binaries keep their own names), so this correctly leaves it unresolvable - terminal apps
// aren't run through AppLoaderApi (see app/install.h).
std::string resolve_elf_path(const std::string& path) {
    if (path.ends_with(".elf")) {
        return path;
    }
    std::string candidate = path + "/bin/" CONFIG_IDF_TARGET "/app.elf";
    return is_regular_file(candidate) ? candidate : "";
}

constexpr ElfRequirements EXECUTABLE_REQUIREMENTS = {
    .elf_class = ELF_CLASS_32,
    .data = ELF_DATA_2LSB,
#if CONFIG_ELF_LOADER_BUS_ADDRESS_MIRROR
    // Loaded by section rather than by program header, so a relocatable object without any (e.g. xcc700's output) loads too
    .types = ELF_TYPE_MASK(ELF_TYPE_DYN) | ELF_TYPE_MASK(ELF_TYPE_REL),
#else
    .types = ELF_TYPE_MASK(ELF_TYPE_DYN),
#endif
#if defined(__XTENSA__)
    .machine = ELF_MACHINE_XTENSA,
#elif defined(__riscv)
    .machine = ELF_MACHINE_RISCV,
#else
#error "Unsupported ESP32 architecture for ELF machine check"
#endif
};

// Validates an already-resolved binary path (see resolve_elf_path()) before it's handed to
// esp_elf_relocate(), which performs no header validation of its own: the extension check is a
// cheap string comparison, so the file is only opened as a last resort.
bool is_executable_file(const std::string& resolved_path) {
    return resolved_path.ends_with(".elf")
        && elf_check_file(resolved_path.c_str(), &EXECUTABLE_REQUIREMENTS);
}

error_t api_load(AppLocation location, AppRuntime* out_runtime) {
    if (location.type != APP_LOCATION_PATH) {
        LOG_E(TAG, "Unsupported location type");
        return ERROR_NOT_SUPPORTED;
    }

    LOG_I(TAG, "Loading %s", static_cast<const char*>(location.location));

    auto* runtime = new (std::nothrow) Esp32AppRuntime();
    if (runtime == nullptr) {
        LOG_E(TAG, "Out of memory");
        return ERROR_OUT_OF_MEMORY;
    }

    auto elf_path = resolve_elf_path(static_cast<const char*>(location.location));

    if (!is_executable_file(elf_path)) {
        LOG_E(TAG, "Not executable: %s", elf_path.c_str());
        delete runtime;
        return ERROR_NOT_ALLOWED;
    }

    size_t size = 0;
    error_t read_result = read_file(elf_path.c_str(), &runtime->file_data, &size);
    if (read_result != ERROR_NONE) {
        LOG_E(TAG, "Failed to read file");
        delete runtime;
        return read_result;
    }

    if (esp_elf_init(&runtime->elf) != ESP_OK) {
        memory_free(runtime->file_data);
        delete runtime;
        LOG_E(TAG, "Failed to init elf");
        return ERROR_RESOURCE;
    }

    module_refs_begin(&runtime->module_refs);
    const int relocate_result = esp_elf_relocate(&runtime->elf, runtime->file_data, size);
    module_refs_end();
    if (relocate_result != 0) {
        // esp_elf_relocate() already frees elf->pdata/ptext itself on a relocation failure
        module_refs_release(&runtime->module_refs);
        memory_free(runtime->file_data);
        delete runtime;
        LOG_E(TAG, "Failed to map elf. Common causes: missing symbol or out of memory.");
        return ERROR_RESOURCE;
    }

    // Relocation copied everything it needs (segments, symbol names) out of the file buffer
    memory_free(runtime->file_data);
    runtime->file_data = nullptr;

    code_regions_add(esp_elf_runtime_base(&runtime->elf), get_code_size(runtime->elf), elf_path.c_str());

    *out_runtime = runtime;
    return ERROR_NONE;
}

int32_t api_run(AppRuntime runtime_ptr, uint32_t /*app_instance_id*/, int argc, char* argv[]) {
    auto* runtime = static_cast<Esp32AppRuntime*>(runtime_ptr);
    return esp_elf_request(&runtime->elf, 0, argc, argv);
}

error_t api_get_module(AppRuntime runtime_ptr, Module** out_module) {
    auto* runtime = static_cast<Esp32AppRuntime*>(runtime_ptr);
    if (runtime->elf.entry == nullptr) {
        return ERROR_NOT_FOUND;
    }

    // A module's main() returns the Module pointer itself, so it's called through its real return type.
    // esp_elf_request() would discard that return value.
    auto* module_main = reinterpret_cast<Module* (*)(int, char**)>(reinterpret_cast<void*>(runtime->elf.entry));
    Module* module = module_main(0, nullptr);
    if (module == nullptr) {
        return ERROR_NOT_FOUND;
    }

    *out_module = module;
    return ERROR_NONE;
}

void api_unload(AppRuntime runtime_ptr) {
    auto* runtime = static_cast<Esp32AppRuntime*>(runtime_ptr);
    // The finalizers run in esp_elf_deinit(), so a crash in them is still attributed to the app
    const auto runtime_base = esp_elf_runtime_base(&runtime->elf);
    esp_elf_deinit(&runtime->elf);
    code_regions_remove(runtime_base);
    // Only after the code is gone, because it could still call into the modules before that
    module_refs_release(&runtime->module_refs);
    free(runtime->file_data);
    delete runtime;
}

bool api_is_executable(AppLocation location) {
    if (location.type != APP_LOCATION_PATH) {
        return false;
    }

    auto elf_path = resolve_elf_path(static_cast<const char*>(location.location));
    return is_executable_file(elf_path);
}

void api_get_code_range(AppRuntime runtime_ptr, CodeRange* out_range) {
    auto* runtime = static_cast<Esp32AppRuntime*>(runtime_ptr);
    const uintptr_t start = esp_elf_runtime_base(&runtime->elf);
    *out_range = { start, start + get_code_size(runtime->elf) };
}

AppLoaderApi loader_api = {
    .load = api_load,
    .run = api_run,
    .unload = api_unload,
    .is_executable = api_is_executable,
    .get_module = api_get_module,
    .get_code_range = api_get_code_range,
};

void* create_service(const ServiceManifest*) {
    return &loader_api;
}

void destroy_service(const ServiceManifest*, void*) {
}

} // namespace

ServiceManifest loader_service_manifest = {
    .id = APP_LOADER_PATH_SERVICE_ID,
    .create_service = create_service,
    .destroy_service = destroy_service,
    .on_start = nullptr,
    .on_stop = nullptr,
};
