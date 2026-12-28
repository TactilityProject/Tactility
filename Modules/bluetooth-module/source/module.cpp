// SPDX-License-Identifier: Apache-2.0
#include <bluetooth/module.h>
#include <bluetooth/private/bluetooth_service.h>

#include <app/manager.h>
#include <app/manifest.h>
#include <service/manager.h>

#include <tactility/error.h>
#include <tactility/module.h>

extern "C" {

static error_t start() {
    error_t error = app_manager_add(&bt_command_manifest);
    if (error != ERROR_NONE) {
        return error;
    }
    error = service_manager_add(&bluetooth_service_manifest, /*auto_start=*/true);
    if (error != ERROR_NONE) {
        app_manager_remove(bt_command_manifest.id);
    }
    return error;
}

static error_t stop() {
    error_t error = service_manager_stop(bluetooth_service_manifest.id);
    if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
        return error;
    }
    error = service_manager_remove(bluetooth_service_manifest.id);
    if (error != ERROR_NONE) {
        return error;
    }
    return app_manager_remove(bt_command_manifest.id);
}

Module bluetooth_module = {
    .name = "bluetooth",
    .start = start,
    .stop = stop,
    .drivers = nullptr,
    .symbols = nullptr,
    .internal = nullptr,
};

}
