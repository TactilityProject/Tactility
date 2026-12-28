// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/instance.h>
#include <app/libc.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/package_manifest.h>
#include <app/private/fd_table.h>

#include <tactility/Allocator.hpp>
#include <tactility/code_range.h>
#include <tactility/std/string.hpp>

#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/recursive_mutex.h>
#include <tactility/freertos/freertos.h>
#include <tactility/freertos/semphr.h>
#include <tactility/freertos/task.h>

#include <stdint.h>
#include <termios.h>
#include <string>
#include <unordered_map>
#include <vector>

/**
 * A dedicated completion signal(1) for one app instance, given by app_instance_finish().
 * It exists as long as the ledger entry, and longer while an app_scheduler_stop() waits for it.
 * The refcount is protected by app_ledger().mutex. Whoever releases the last reference deletes it.
 *
 * (1) Not the task's shared default FreeRTOS notification, which app_event.cpp's
 * AppEventSubscription also uses - an unrelated event delivered to the same task could
 * otherwise unblock a waiter early.
 */
struct AppCompletionSignal {
    SemaphoreHandle_t semaphore;
    /** Starts at 1, owned by the ledger entry */
    int refcount = 1;
};

/** An app instance's environment, as "NAME=VALUE" strings. OptExternalAllocator since it's
 * unbounded (apps can add entries at runtime via app_env_*()), shared by AppInstanceRecord::env
 * and app_env_apply()/env_internal.h. */
using AppEnv = std::vector<std::string, tt::OptExternalAllocator<std::string>>;

/** A registered/running app instance, as tracked internally by app-module. */
struct AppInstanceRecord {
    uint32_t id;
    /** Empty for a manifest-less app_execute() instance. Not a pointer into the ledger:
     * an external app's manifest can be freed while this instance keeps running. */
    std::string manifestId;
    AppInstanceState state;
    /** Task currently running AppLoaderApi::run() for this instance; NULL when not running. */
    TaskHandle_t task;

    /** 0 for a top-level launch. Non-zero for a modal child: The instance that receives its
     * APP_EVENT_RESULT (see app_start_for_result()). */
    uint32_t parent_id = 0;

    /** The app returned or exited, and what it left behind is being removed. Blocking stream operations of its tasks return EINTR. */
    bool ending = false;

    /** The code that is unloaded when the instance ends, empty for an app that is part of the firmware */
    struct CodeRange code {};

    /** Set before the record is added to the ledger, never reassigned. */
    AppCompletionSignal* completion = nullptr;

    /** Constructed before insertion into AppLedger::instances, torn down on task exit. */
    AppFdTable fd_table {};

    /** "NAME=VALUE" strings, seeded from AppStartContext::environment, mutable via app_env_*()
     * (app/env.h). */
    AppEnv env {};

    /** Inherited from the parent instance, like `env`. Mutable via app_dir_set_cwd() (app/dir.h).
     * Always absolute. */
    std::string cwd = "/";

    /** Handlers registered via signal() (app/libc.h), indexed by signal number. Null means SIG_DFL. */
    AppLibcSignalHandler signal_handlers[APP_LIBC_SIGNAL_COUNT] {};

    /** Signals sent via app_signal_send() but not yet delivered, one bit per signal number (app/signal.h). */
    uint32_t pending_signals = 0;

    /** Terminal input flags set via tcsetattr() (app/libc.h). ICRNL is applied when reading stdin. */
    tcflag_t termios_iflag = ICRNL;

    /** Terminal local flags set via tcsetattr(). With ISIG, the shell sends Ctrl+C to the app as SIGINT. */
    tcflag_t termios_lflag = ISIG;

    /**
     * What the last child that called app_io_set_unused_input() (app/io.h) reported.
     * Kept by the parent, because the record of a child can be gone once its result arrives.
     */
    AppInstanceId unused_input_child_id = 0;
    size_t unused_input = 0;
};

/** A registered installed package - see app_manager_add_package() (app/manager.h). */
struct AppPackageRecord {
    struct PackageSummary package;
    /** The result of app_package_manifest_is_compatible() when the package was registered. */
    bool compatible;
    /** The result of app_package_manifest_is_sdk_compatible() when the package was registered. */
    bool sdk_compatible;
    /** Compatible apart from target_sdk when the package was registered: its apps can be started. */
    bool runnable;
    /** The modules of the package failed to load, so its apps can't start until an update replaces it. */
    bool modules_failed;
    /** The package is being removed, so its apps can't start. */
    bool starts_blocked = false;
    // OptExternalAllocator: matches AppLedger::packages, not on the app start/stop hot path.
    std::vector<std::string, tt::OptExternalAllocator<std::string>> app_ids;
};

struct AppPackageListener {
    AppPackageListenerFn function;
    void* context;
};

/** An app that opens files with certain extensions, see app_manager_set_file_extensions() */
struct AppFileHandler {
    AppId app_id;
    /** Comma-separated, without dots, e.g. "txt,md" */
    tt::std::string extensions;
};

struct AppLedger {
    std::unordered_map<std::string, const AppManifest*> manifests;
    std::unordered_map<std::string, AppPackageRecord, std::hash<std::string>, std::equal_to<std::string>, tt::OptExternalAllocator<std::pair<const std::string, AppPackageRecord>>> packages;
    std::unordered_map<uint32_t, AppInstanceRecord, std::hash<uint32_t>, std::equal_to<uint32_t>, tt::OptExternalAllocator<std::pair<const uint32_t, AppInstanceRecord>>> instances;
    std::vector<AppPackageListener, tt::OptExternalAllocator<AppPackageListener>> package_listeners;
    std::vector<AppFileHandler, tt::OptExternalAllocator<AppFileHandler>> file_handlers;
    uint32_t next_instance_id = 1;
    Mutex mutex {};
    // Held while the package listeners are called (not mutex, which the listeners must not be called under),
    // so removing a listener waits for a notification that is running. Recursive: a listener can remove itself.
    RecursiveMutex listener_dispatch_mutex {};

    AppLedger() {
        mutex_construct(&mutex);
        recursive_mutex_construct(&listener_dispatch_mutex);
    }
    ~AppLedger() {
        recursive_mutex_destruct(&listener_dispatch_mutex);
        mutex_destruct(&mutex);
    }
};

inline AppLedger& app_ledger() {
    static AppLedger ledger;
    return ledger;
}
