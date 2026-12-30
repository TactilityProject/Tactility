// SPDX-License-Identifier: Apache-2.0
#include <app_hub/app_hub.h>
#include <app_hub/app_hub_service.h>

#include <app/manifest.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/std/vector.hpp>
#include <tactility/time.h>

#include <cstdio>
#include <cstring>
#include <memory>

constexpr TickType_t OPERATION_TIMEOUT = pdMS_TO_TICKS(180000);
constexpr size_t DESCRIPTION_MAX_SIZE = 2048;

static void print_usage() {
    printf(
        "usage: apphub <command>\n"
        "  list\n"
        "  refresh\n"
        "  search [query]\n"
        "  updates\n"
        "  info <id>\n"
        "  install <id>|all\n"
        "  update\n"
        "  remove <id>\n"
        "  repo [list]\n"
        "  repo add <url> --yes\n"
        "  repo remove <url>\n"
        "  repo enable <url>\n"
        "  repo disable <url>\n"
    );
}

static int report_error(const char* action, error_t error) {
    if (error == ERROR_RESOURCE_BUSY) {
        printf("apphub: %s failed: the app is still in use, or a conflicting operation is pending\n", action);
    } else {
        printf("apphub: %s failed: %s\n", action, error_to_string(error));
    }
    return 1;
}

/**
 * Queues an operation and waits for its result.
 * The subscription is made before queueing, so the operation can't finish unnoticed.
 * It times out after OPERATION_TIMEOUT without events of the operation, so a long update of many apps doesn't.
 * @param[in] finished_type the event that ends the operation and carries its result
 * @param[in] on_event called for the other events of the operation (optional)
 */
static error_t run_and_wait(
    const char* id,
    error_t (*operation)(const char* id, uint32_t* operation_id),
    AppHubEventType finished_type,
    void (*on_event)(const AppHubEvent& event) = nullptr
) {
    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    AppHubEventSubscription subscription {};
    error_t error = app_hub_event_subscribe(&subscription, &event_group);
    if (error != ERROR_NONE) {
        task_event_group_destruct(&event_group);
        return error;
    }

    uint32_t operation_id = 0;
    error = operation(id, &operation_id);
    if (error == ERROR_NONE) {
        error = ERROR_TIMEOUT;
        TickType_t start = get_ticks();
        TickType_t elapsed = 0;
        bool finished = false;
        while (!finished && elapsed < OPERATION_TIMEOUT) {
            if (app_hub_event_await(&subscription, OPERATION_TIMEOUT - elapsed) == ERROR_NONE) {
                AppHubEvent event {};
                while (!finished && app_hub_event_poll(&subscription, &event) == ERROR_NONE) {
                    if (event.operation_id != operation_id) {
                        continue;
                    }
                    start = get_ticks();
                    if (event.type == finished_type) {
                        error = event.result;
                        finished = true;
                    } else if (on_event != nullptr) {
                        on_event(event);
                    }
                }
            }
            elapsed = get_ticks() - start;
        }
    }

    app_hub_event_unsubscribe(&subscription);
    task_event_group_destruct(&event_group);
    return error;
}

static error_t refresh(const char* /*id*/, uint32_t* operation_id) {
    return app_hub_refresh(operation_id);
}

/** Collects the apps first, as printing can block while app_hub_search() holds the service's lock */
static tt::std::vector<AppHubApp> search(const char* query) {
    tt::std::vector<AppHubApp> apps;
    app_hub_search(query, [](const AppHubApp* app, void* context) {
        static_cast<tt::std::vector<AppHubApp>*>(context)->push_back(*app);
        return true;
    }, &apps);
    return apps;
}

static void print_app(const AppHubApp& app) {
    const char marker = app.update_available ? '^' : (app.installed ? '*' : ' ');
    // The catalog only has the version code. The version name is known for installed apps.
    char version[24];
    if (app.installed) {
        snprintf(version, sizeof(version), "%s", app.installed_version_name);
    } else {
        snprintf(version, sizeof(version), "#%llu", static_cast<unsigned long long>(app.version_code));
    }
    printf("%c %-32s %-24s %s\n", marker, app.id, app.name, version);
}

static void print_refresh_errors() {
    app_hub_repository_for_each([](const AppHubRepository* repository, void*) {
        if (repository->enabled && repository->refresh_error != ERROR_NONE) {
            printf("apphub: can't refresh %s: %s\n", repository->url, error_to_string(repository->refresh_error));
        }
        return true;
    }, nullptr);
}

static int command_refresh() {
    printf("Downloading the catalog...\n");
    const error_t error = run_and_wait(nullptr, refresh, APP_HUB_EVENT_REFRESHED);
    if (error != ERROR_NONE) {
        print_refresh_errors();
        return report_error("refresh", error);
    }
    printf("Catalog updated\n");
    return 0;
}

enum class SearchFilter {
    All,
    Installed,
    Updates
};

static int command_search(int argc, char* argv[], SearchFilter filter) {
    if (argc > 3 || (filter != SearchFilter::All && argc > 2)) {
        print_usage();
        return 1;
    }

    const auto apps = search(argc == 3 ? argv[2] : nullptr);
    size_t count = 0;
    for (const auto& app : apps) {
        if ((filter == SearchFilter::Installed && !app.installed) || (filter == SearchFilter::Updates && !app.update_available)) {
            continue;
        }
        print_app(app);
        count++;
    }
    if (count == 0) {
        switch (filter) {
            case SearchFilter::All:
                printf("No apps found. Run 'apphub refresh' to download the catalog.\n");
                break;
            case SearchFilter::Installed:
                printf("No apps installed\n");
                break;
            case SearchFilter::Updates:
                printf("No updates available\n");
                break;
        }
    } else if (filter != SearchFilter::Updates) {
        printf("(* = installed, ^ = update available)\n");
    }
    return 0;
}

static int command_info(int argc, char* argv[]) {
    if (argc != 3) {
        printf("usage: apphub info <id>\n");
        return 1;
    }

    AppHubApp app {};
    if (app_hub_get_app(argv[2], &app) != ERROR_NONE) {
        printf("apphub: unknown app: %s\n", argv[2]);
        return 1;
    }

    printf("id: %s\n", app.id);
    printf("name: %s\n", app.name);
    if (app.installed) {
        printf("installed: %s%s\n", app.installed_version_name, app.update_available ? " (update available)" : "");
    } else {
        printf("installed: no\n");
    }

    auto description = std::make_unique<char[]>(DESCRIPTION_MAX_SIZE);
    AppHubAppDetails details {};
    if (app.in_catalog && app_hub_get_details(app.id, description.get(), DESCRIPTION_MAX_SIZE, &details, nullptr) == ERROR_NONE) {
        printf("version: %s\n", details.version_name);
        if (!details.compatible) {
            printf("compatible: no\n");
        }
        if (description[0] != '\0') {
            printf("\n%s\n", description.get());
        }
    }
    return 0;
}

/** Installs an app that isn't installed, or updates an installed one */
static error_t install_app(const AppHubApp& app) {
    const char* id = app.id;
    printf(app.installed ? "Updating %s...\n" : "Installing %s...\n", id);
    const error_t error = run_and_wait(id, app_hub_install, APP_HUB_EVENT_INSTALLED);
    if (error == ERROR_NOT_SUPPORTED) {
        printf("apphub: %s is not compatible with this device\n", id);
    } else if (error != ERROR_NONE) {
        report_error(app.installed ? "update" : "install", error);
    } else {
        printf(app.installed ? "Updated %s\n" : "Installed %s\n", id);
    }
    return error;
}

/** Installs the catalog apps that aren't installed, and updates the installed ones that have a newer version */
static int command_install_all() {
    size_t count = 0;
    size_t failed = 0;
    size_t incompatible = 0;
    for (const auto& app : search(nullptr)) {
        if (!app.in_catalog || (app.installed && !app.update_available)) {
            continue;
        }
        count++;
        const error_t error = install_app(app);
        if (error == ERROR_NOT_SUPPORTED) {
            incompatible++;
        } else if (error != ERROR_NONE) {
            failed++;
        }
    }
    if (failed > 0) {
        printf("apphub: %zu of %zu apps failed to install\n", failed, count);
        return 1;
    }
    if (incompatible > 0) {
        printf("Skipped %zu apps that are not compatible with this device. The others are installed and up to date.\n", incompatible);
    } else {
        printf("All apps are installed and up to date\n");
    }
    return 0;
}

static int command_install(int argc, char* argv[]) {
    if (argc != 3) {
        printf("usage: apphub install <id>|all\n");
        return 1;
    }
    if (strcmp(argv[2], "all") == 0) {
        return command_install_all();
    }

    AppHubApp app {};
    if (app_hub_get_app(argv[2], &app) != ERROR_NONE || !app.in_catalog) {
        printf("apphub: %s is not in the catalog\n", argv[2]);
        return 1;
    }
    if (app.installed && !app.update_available) {
        printf("%s is up to date\n", app.id);
        return 0;
    }
    return install_app(app) == ERROR_NONE ? 0 : 1;
}

static error_t update_all(const char* /*id*/, uint32_t* operation_id) {
    return app_hub_update_all(operation_id);
}

static void print_update_progress(const AppHubEvent& event) {
    if (event.type == APP_HUB_EVENT_INSTALLING) {
        printf("Updating %s...\n", event.app_id);
    } else if (event.type == APP_HUB_EVENT_INSTALLED) {
        if (event.result == ERROR_NONE) {
            printf("Updated %s\n", event.app_id);
        } else {
            printf("apphub: update of %s failed: %s\n", event.app_id, error_to_string(event.result));
        }
    }
}

static int command_update(int argc) {
    if (argc != 2) {
        printf("usage: apphub update\n");
        return 1;
    }

    // Counted first, as the update reports nothing when there are no updates
    size_t count = 0;
    for (const auto& app : search(nullptr)) {
        if (app.update_available) {
            count++;
        }
    }
    if (count == 0) {
        printf("No updates available\n");
        return 0;
    }

    const error_t error = run_and_wait(nullptr, update_all, APP_HUB_EVENT_UPDATED, print_update_progress);
    if (error == ERROR_RESOURCE_BUSY || error == ERROR_TIMEOUT) {
        return report_error("update", error);
    } else if (error != ERROR_NONE) {
        printf("apphub: some apps failed to update\n");
        return 1;
    }
    printf("All apps are up to date\n");
    return 0;
}

static int command_remove(int argc, char* argv[]) {
    if (argc != 3) {
        printf("usage: apphub remove <id>\n");
        return 1;
    }

    printf("Removing %s...\n", argv[2]);
    const error_t error = run_and_wait(argv[2], app_hub_remove, APP_HUB_EVENT_REMOVED);
    if (error == ERROR_NOT_FOUND) {
        printf("apphub: %s is not installed\n", argv[2]);
        return 1;
    } else if (error != ERROR_NONE) {
        return report_error("remove", error);
    }
    printf("Removed %s\n", argv[2]);
    return 0;
}

static int command_repo_list() {
    app_hub_repository_for_each([](const AppHubRepository* repository, void*) {
        printf("%c %s%s\n", repository->enabled ? '*' : ' ', repository->url, repository->official ? " (official)" : "");
        return true;
    }, nullptr);
    printf("(* = enabled)\n");
    print_refresh_errors();
    return 0;
}

static int command_repo(int argc, char* argv[]) {
    if (argc == 2 || (argc == 3 && strcmp(argv[2], "list") == 0)) {
        return command_repo_list();
    }
    const bool adding = argc >= 3 && strcmp(argv[2], "add") == 0;
    if (adding ? (argc != 4 && argc != 5) : argc != 4) {
        print_usage();
        return 1;
    }

    const char* action = argv[2];
    const char* url = argv[3];
    error_t error;
    if (adding) {
        if (argc != 5 || strcmp(argv[4], "--yes") != 0) {
            printf(
                "WARNING: apps from a third party repository are not checked by the Tactility project.\n"
                "They can contain harmful software that steals your data or damages your device.\n"
                "Only add repositories that you trust.\n"
                "To add it anyway, run: apphub repo add %s --yes\n",
                url
            );
            return 1;
        }
        error = app_hub_repository_add(url);
    } else if (strcmp(action, "remove") == 0) {
        error = app_hub_repository_remove(url);
    } else if (strcmp(action, "enable") == 0) {
        error = app_hub_repository_set_enabled(url, true);
    } else if (strcmp(action, "disable") == 0) {
        error = app_hub_repository_set_enabled(url, false);
    } else {
        print_usage();
        return 1;
    }

    switch (error) {
        case ERROR_NONE:
            printf("Done. The catalog is being refreshed.\n");
            return 0;
        case ERROR_INVALID_ARGUMENT:
            printf("apphub: the URL must start with https://\n");
            return 1;
        case ERROR_ALREADY_EXISTS:
            printf("apphub: that repository is in the list already\n");
            return 1;
        case ERROR_OUT_OF_RANGE:
            printf("apphub: there can be at most %d repositories\n", APP_HUB_REPOSITORY_MAX_COUNT);
            return 1;
        case ERROR_NOT_FOUND:
            printf("apphub: unknown repository: %s\n", url);
            return 1;
        case ERROR_NOT_ALLOWED:
            printf("apphub: the official repository can be disabled, but not removed\n");
            return 1;
        default:
            return report_error(action, error);
    }
}

static int32_t app_hub_command_main(int argc, char* argv[]) {
    if (argc < 2 || strcmp(argv[1], "help") == 0) {
        print_usage();
        return 0;
    }

    const char* command = argv[1];
    if (strcmp(command, "list") == 0) {
        return command_search(argc, argv, SearchFilter::Installed);
    } else if (strcmp(command, "refresh") == 0) {
        return command_refresh();
    } else if (strcmp(command, "search") == 0) {
        return command_search(argc, argv, SearchFilter::All);
    } else if (strcmp(command, "updates") == 0) {
        return command_search(argc, argv, SearchFilter::Updates);
    } else if (strcmp(command, "info") == 0) {
        return command_info(argc, argv);
    } else if (strcmp(command, "install") == 0) {
        return command_install(argc, argv);
    } else if (strcmp(command, "update") == 0) {
        return command_update(argc);
    } else if (strcmp(command, "remove") == 0) {
        return command_remove(argc, argv);
    } else if (strcmp(command, "repo") == 0) {
        return command_repo(argc, argv);
    }

    printf("apphub: unknown command: %s\n", command);
    print_usage();
    return 1;
}

extern "C" {

const AppManifest app_hub_command_manifest = {
    .id = "apphub",
    .name = "apphub",
    .category = APP_CATEGORY_SYSTEM,
    .location = { .type = APP_LOCATION_MEMORY, .location = reinterpret_cast<void*>(app_hub_command_main) },
    .flags = APP_MANIFEST_FLAG_HEADLESS,
    .stack = { .depth = 5120, .desired_memory_capability = 0 },
};

}
