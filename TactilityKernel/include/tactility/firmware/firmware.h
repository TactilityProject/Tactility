// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Generic firmware info & update interface.
 *
 * Used for the system firmware (FIRMWARE_ID_SYSTEM, the OS image that this device runs) and for the firmware of
 * co-processors (e.g. esp-hosted-mcu's P4+C6/C5 pairing, also reachable via WifiApi::get_firmware_ops() in
 * tactility/drivers/wifi.h). Platforms and devices make their firmware available with firmware_register().
 * A driver with no such co-processor returns ERROR_NOT_SUPPORTED from whatever function exposes this interface
 * (leaving its output params untouched) - callers must check the result before using any FirmwareOps function.
 */
struct FirmwareInfo {
    char name[32]; // human-readable target name, e.g. "esp32c6" - empty if unavailable
    uint32_t hw_id; // raw hardware/chip id, implementation-defined
    uint32_t fw_major;
    uint32_t fw_minor;
    uint32_t fw_patch;
};

/** Where an image is installed. Separate from FirmwareInfo, which keeps its layout for existing binaries. */
struct FirmwareLayout {
    /** The largest image that begin() accepts, 0 when unknown */
    size_t max_image_size;
    /**
     * Identifies the layout of the target's storage, implementation-defined (e.g. the MD5 of an ESP32 partition table as hex).
     * An image built for another layout can't be installed with these operations. Empty when unknown.
     */
    char layout_id[33];
};

/** What happened to the update that was activated before the last restart */
enum FirmwareUpdateResult {
    /** No update was activated, or its result was reported already */
    FIRMWARE_UPDATE_RESULT_NONE,
    /** The device runs the activated update */
    FIRMWARE_UPDATE_RESULT_SUCCEEDED,
    /** The activated update didn't start (or didn't keep running) and the previous firmware runs again */
    FIRMWARE_UPDATE_RESULT_FAILED
};

struct FirmwareUpdateRequest {
    size_t image_size;
    uint32_t flags;
};

struct FirmwareUpdateHandle;

struct FirmwareOps {
    /**
     * Wait for the co-processor to be ready to accept firmware info/update calls.
     * @param[in] ctx opaque context, passed to every other FirmwareOps function
     * @param[in] timeout_ms how long to wait
     * @return true if ready, false on timeout
     */
    bool (*wait_ready)(void* ctx, uint32_t timeout_ms);

    /**
     * Get the co-processor's current firmware/hardware info.
     * @return ERROR_NONE on success, or an error code (e.g. not ready)
     */
    error_t (*get_info)(void* ctx, struct FirmwareInfo* info);

    /**
     * Begin a firmware update, filling in *handle for use with write()/finish()/abort().
     * @return ERROR_NONE on success, or an error code
     */
    error_t (*begin)(void* ctx, const struct FirmwareUpdateRequest* req, struct FirmwareUpdateHandle** handle);

    /** Write a chunk of firmware image data. @return ERROR_NONE on success, or an error code */
    error_t (*write)(struct FirmwareUpdateHandle* handle, const void* data, size_t len);

    /** Finalize a successful update. @return ERROR_NONE on success, or an error code */
    error_t (*finish)(struct FirmwareUpdateHandle* handle);

    /** Abort an in-progress update (e.g. after a write() failure). */
    error_t (*abort)(struct FirmwareUpdateHandle* handle);

    /**
     * Activate the most recently finish()ed firmware, causing the co-processor to reboot into it.
     * @note Not guaranteed to be supported by every co-processor firmware version - callers should
     * check get_info()'s reported version against their own known-good threshold before calling
     * this, and fall back to treating the update as complete after finish() otherwise.
     */
    error_t (*activate)(void* ctx);

    /**
     * Get where an image is installed. Optional: NULL when the firmware doesn't know.
     * Added after the other operations, so code that was built before it never calls it.
     * @return ERROR_NONE on success, or an error code
     */
    error_t (*get_layout)(void* ctx, struct FirmwareLayout* layout);

    /**
     * Get the result of the update that was activated before the last restart, and forget it, so it's reported once.
     * A success is only reported once the update is kept, so call this after the system finished booting.
     * Optional: NULL when the firmware can't tell. Added after the other operations, so code that was built before it never calls it.
     * @return ERROR_NONE on success, or an error code
     */
    error_t (*take_update_result)(void* ctx, enum FirmwareUpdateResult* result);
};

/** The id of the firmware that the device runs: writing it updates the operating system */
#define FIRMWARE_ID_SYSTEM "system"

/**
 * Make a firmware available by id.
 * @param[in] id the id, which must stay valid until unregistered (e.g. FIRMWARE_ID_SYSTEM)
 * @param[in] ops the operations, which must stay valid until unregistered
 * @param[in] ctx passed to the operations
 * @retval ERROR_ALREADY_EXISTS a firmware with this id is registered
 * @retval ERROR_OUT_OF_MEMORY the registry could not be created
 * @warning Like the other tt::std containers, the registry aborts when it can't grow for lack of memory
 */
error_t firmware_register(const char* id, const struct FirmwareOps* ops, void* ctx);

/** @retval ERROR_NOT_FOUND no firmware with this id is registered */
error_t firmware_unregister(const char* id);

/**
 * @param[in] id the id of the firmware
 * @param[out] ops the operations
 * @param[out] ctx the context to pass to the operations
 * @retval ERROR_NOT_FOUND no firmware with this id is registered
 */
error_t firmware_get(const char* id, const struct FirmwareOps** ops, void** ctx);

/** @return true to continue, false to stop */
typedef bool (*FirmwareVisitorFn)(const char* id, const struct FirmwareOps* ops, void* ctx, void* user_data);

/**
 * Visit the registered firmwares.
 * @warning The visitor runs with the registry's lock held: it must not call any firmware_*() function, including
 * firmware_get() and firmware_for_each().
 */
void firmware_for_each(FirmwareVisitorFn visitor, void* user_data);

#ifdef __cplusplus
}
#endif
