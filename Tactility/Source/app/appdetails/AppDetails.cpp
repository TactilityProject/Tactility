#define L10N_APP "appdetails"
#include <Tactility/i18n/AppDomain.h>

#include <Tactility/app/appdetails/AppDetails.h>
#include <Tactility/app/apphub/AppHubIcon.h>
#include <Tactility/app/dialog/Dialog.h>
#include <Tactility/app/launcher/LauncherMode.h>
#include <Tactility/app/TileGrid.h>
#include <Tactility/file/File.h>
#include <Tactility/i18n/AppNames.h>
#include <Tactility/i18n/Localisation.h>

#include <app/event.h>
#include <app/install.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/package_manifest.h>
#include <app/paths.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/window_manager.h>

#include <notification/notification.h>

#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/lvgl.h>
#include <lvgl/theme.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/focus_container.h>
#include <lvgl/widgets/icon_button.h>
#include <lvgl/widgets/text_button.h>

#include <tactility/check.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/std/vector.hpp>

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace tt::app::appdetails {

constexpr auto* TAG = "AppDetails";

extern const ::AppManifest manifest;

bool findPackage(const ::std::string& appId, InstalledPackage& out) {
    struct Search {
        const ::std::string& appId;
        InstalledPackage& out;
        bool found;
    } search { appId, out, false };
    app_manager_for_each_package([](const AppPackage* package, void* context) {
        auto* search = static_cast<Search*>(context);
        if (search->found) return;
        if (package->app_id_count == 0 && search->appId == package->package.id) {
            search->found = true;
            search->out = { package->package.id, {}, package->modules_failed };
            return;
        }
        for (size_t i = 0; i < package->app_id_count; i++) {
            if (search->appId == package->app_ids[i]) {
                search->found = true;
                search->out.id = package->package.id;
                search->out.appIds.assign(package->app_ids, package->app_ids + package->app_id_count);
                search->out.modulesFailed = package->modules_failed;
                return;
            }
        }
    }, &search);
    return search.found;
}

bool clearData(const ::std::vector<::std::string>& appIds) {
    bool cleared = true;
    for (const auto& appId : appIds) {
        char path[256];
        if (app_paths_get_user_data_directory(appId.c_str(), path, sizeof(path)) != ERROR_NONE) {
            cleared = false;
            continue;
        }
        struct stat info {};
        if (stat(path, &info) == 0 && !file::deleteRecursively(path)) {
            LOG_E(TAG, "Failed to delete %s", path);
            cleared = false;
        }
    }
    return cleared;
}

error_t uninstallPackage(const InstalledPackage& package, bool& dataCleared) {
    dataCleared = true;
    const error_t error = app_uninstall(package.id.c_str());
    if (error == ERROR_NONE && !clearData(package.appIds)) {
        LOG_W(TAG, "The data of %s wasn't deleted completely", package.id.c_str());
        dataCleared = false;
    }
    return error;
}

namespace {

/** The size of a file, or of a folder with everything in it */
uint64_t getSize(const ::std::string& path) {
    struct stat info {};
    if (stat(path.c_str(), &info) != 0) {
        return 0;
    }
    if (!S_ISDIR(info.st_mode)) {
        return static_cast<uint64_t>(info.st_size);
    }
    uint64_t size = 0;
    DIR* dir = opendir(path.c_str());
    if (dir == nullptr) {
        return 0;
    }
    while (const dirent* entry = readdir(dir)) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        size += getSize(path + "/" + entry->d_name);
    }
    closedir(dir);
    return size;
}

::std::string formatSize(uint64_t bytes) {
    char text[32];
    if (bytes >= 1024ULL * 1024ULL) {
        snprintf(text, sizeof(text), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        snprintf(text, sizeof(text), "%.1f kB", static_cast<double>(bytes) / 1024.0);
    } else {
        snprintf(text, sizeof(text), "%" PRIu64 " bytes", bytes);
    }
    return text;
}

/** A name and a value, and whether the value means that the app can't run */
struct Row {
    ::std::string name;
    ::std::string value;
    bool problem = false;
};

enum class Action {
    None,
    Open,
    ClearData,
    Uninstall,
    Notifications
};

/** What the screen shows, read on the app's task */
struct State {
    ::std::string name;
    ::std::string version;
    bool builtIn = true;
    InstalledPackage package;
    bool compatible = true;
    /** Only the SDK version doesn't match, which an update of the app fixes */
    bool needsUpdate = false;
    ::std::vector<Row> storage;
    ::std::vector<Row> compatibility;
    ::std::vector<Row> about;
    uint64_t dataSize = 0;
    /** The app, or a service with the same id, sent a notification, so the user can turn them off */
    bool hasNotifications = false;
    bool notificationsEnabled = true;
};

bool hasApps(const State& state) {
    return state.builtIn || !state.package.appIds.empty();
}

struct Context {
    AppInstanceId appInstanceId = 0;
    ::std::string appId;
    TaskEventGroup* eventGroup = nullptr;
    uint32_t actionBit = 0;
    ::std::atomic<Action> requestedAction { Action::None };

    // Written by the app's task and the widgets with the LVGL lock held
    State state;
    lv_draw_buf_t* icon = nullptr;
    bool iconRecolor = false;
    bool busy = false;

    WindowId window = 0;
};

bool isIconShown() {
    return areSvgIconsEnabled();
}

uint32_t getIconSize() {
    return lvgl_get_shared_icon_large_font_height() * 3 / 2;
}

/** A copy of the manifest with only the requirement that @a keep selects, to tell which requirement fails */
bool isRequirementMet(const PackageManifest& package, int keep) {
    PackageManifest copy = package;
    if (keep != 0) copy.target_platforms[0] = '\0';
    if (keep != 1) copy.target_sdk[0] = '\0';
    if (keep != 2) copy.requires_device_id[0] = '\0';
    if (keep != 3) copy.requires_ram = 0;
    return app_package_manifest_is_compatible(&copy);
}

::std::string listOrAll(const char* list) {
    if (list[0] == '\0' || strcmp(list, "all") == 0) {
        return tr("All");
    }
    ::std::string text = list;
    for (size_t pos = 0; (pos = text.find(',', pos)) != ::std::string::npos; pos += 2) {
        text.replace(pos, 1, ", ");
    }
    return text;
}

/** Why the modules of a package weren't loaded */
::std::string getModulesFailedReason(const ::std::string& packageId, const PackageManifest& package) {
    if (package.target_sdk[0] == '\0') {
        return tr("Not loaded: built for an unknown SDK version");
    }
    if (!app_package_manifest_is_sdk_compatible(package.target_sdk)) {
        return tr("Not loaded: built for another SDK version");
    }
    struct Search {
        const ::std::string& packageId;
        ::std::string reason;
    } search { packageId, {} };
    app_module_for_each_failure([](const AppModuleFailure* failure, void* context) {
        auto* search = static_cast<Search*>(context);
        if (search->reason.empty() && search->packageId == failure->package_id) {
            search->reason = i18n::format(tr("{} failed to load: {}"), { failure->binary, error_to_string(failure->error) });
        }
    }, &search);
    return search.reason.empty() ? tr("Not loaded") : search.reason;
}

void addPackageDetails(State& state, const char* installPath) {
    const ::std::string manifestPath = ::std::string(installPath) + "/manifest.properties";
    auto* package = newObject<PackageManifest>();
    tt::std::vector<AppManifestBinding> bindings(PACKAGE_MANIFEST_MAX_APP_MANIFESTS);
    if (package == nullptr || app_package_manifest_parse(manifestPath.c_str(), package, bindings.data(), bindings.size()) != ERROR_NONE) {
        LOG_W(TAG, "Can't read %s", manifestPath.c_str());
        if (package != nullptr) deleteObject(package);
        state.compatibility.push_back({ tr("Status"), tr("Unknown"), false });
        return;
    }

    state.version = i18n::format(tr("Version {}"), { package->version_name });
    state.compatible = app_package_manifest_is_compatible(package);
    if (!state.compatible) {
        PackageManifest withoutSdk = *package;
        withoutSdk.target_sdk[0] = '\0';
        state.needsUpdate = app_package_manifest_is_compatible(&withoutSdk);
    }
    state.compatibility.push_back({ tr("Built for SDK"), package->target_sdk[0] == '\0' ? tr("Unknown") : package->target_sdk, !isRequirementMet(*package, 1) });
    if (package->requires_device_id[0] != '\0') {
        state.compatibility.push_back({ tr("Devices"), listOrAll(package->requires_device_id), !isRequirementMet(*package, 2) });
    }
    if (package->requires_ram > 0) {
        state.compatibility.push_back({ tr("Memory"), i18n::format(tr("{} MB or more"), { ::std::to_string(package->requires_ram) }), !isRequirementMet(*package, 3) });
    }
    if (state.package.modulesFailed) {
        state.compatibility.push_back({ tr("Modules"), getModulesFailedReason(state.package.id, *package), true });
    }

    state.about.push_back({ tr("Version code"), ::std::to_string(package->version_code), false });
    deleteObject(package);
}

/** Reads everything the screen shows. Does file operations, so it runs on the app's task. */
/** Finds the notification senders with the id of the app: the app itself, and a service of the same name */
void loadNotifications(State& state, const ::std::string& appId) {
    tt::std::vector<NotificationSource> sources(NOTIFICATION_SOURCE_LIMIT);
    size_t count = 0;
    if (notification_get_sources(sources.data(), sources.size(), &count) != ERROR_NONE) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        if (appId == sources[i].id) {
            // Shown as enabled only when every sender with this id is
            state.notificationsEnabled = state.hasNotifications ? state.notificationsEnabled && sources[i].enabled : sources[i].enabled;
            state.hasNotifications = true;
        }
    }
}

void applyNotifications(const ::std::string& appId, bool enabled) {
    for (const auto type : { NOTIFICATION_SOURCE_APP, NOTIFICATION_SOURCE_SERVICE }) {
        const error_t error = notification_set_source_enabled(type, appId.c_str(), enabled);
        if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
            LOG_E(TAG, "Failed to change the notifications of %s: %s", appId.c_str(), error_to_string(error));
        }
    }
}

State loadState(const ::std::string& appId) {
    State state;
    loadNotifications(state, appId);
    ::AppManifest appManifest {};
    if (app_manager_find_manifest(appId.c_str(), &appManifest) == ERROR_NONE) {
        state.name = i18n::getAppName(appManifest);
    } else {
        state.name = appId;
    }

    state.builtIn = !findPackage(appId, state.package);
    char dataPath[256];
    if (app_paths_get_user_data_directory(appId.c_str(), dataPath, sizeof(dataPath)) == ERROR_NONE) {
        state.dataSize = getSize(dataPath);
    }

    char installPath[256];
    bool hasInstallPath = !state.builtIn && app_paths_get_install_directory(appId.c_str(), installPath, sizeof(installPath)) == ERROR_NONE;
    if (!hasApps(state)) {
        struct stat info {};
        hasInstallPath = app_get_install_path(appId.c_str(), installPath, sizeof(installPath)) == ERROR_NONE && stat(installPath, &info) == 0;
    }
    if (state.builtIn) {
        state.version = i18n::format(tr("Part of Tactility {}"), { TT_VERSION });
        state.storage.push_back({ tr("Data"), formatSize(state.dataSize), false });
    } else {
        const uint64_t appSize = hasInstallPath ? getSize(installPath) : 0;
        state.storage.push_back({ tr("App"), formatSize(appSize), false });
        state.storage.push_back({ tr("Data"), formatSize(state.dataSize), false });
        state.storage.push_back({ tr("Total"), formatSize(appSize + state.dataSize), false });
        if (hasInstallPath) {
            addPackageDetails(state, installPath);
        }
    }

    if (hasApps(state)) {
        state.about.insert(state.about.begin(), { tr("App ID"), appId, false });
    }
    if (!state.builtIn) {
        state.about.push_back({ tr("Package"), state.package.id, false });
        if (state.package.appIds.size() > 1) {
            state.about.push_back({ tr("Apps in package"), ::std::to_string(state.package.appIds.size()), false });
        }
        if (hasInstallPath) {
            state.about.push_back({ tr("Location"), installPath, false });
        }
    }
    return state;
}

void requestAction(Context* ctx, Action action) {
    ctx->requestedAction = action;
    task_event_group_signal(ctx->eventGroup, ctx->actionBit);
}

void onClosePressed(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    app_event_emit_close(ctx->appInstanceId);
}

void onOpenPressed(lv_event_t* e) {
    requestAction(static_cast<Context*>(lv_event_get_user_data(e)), Action::Open);
}

// Runs on the dialog's task
void onClearDataConfirmed(int32_t buttonIndex, void* userData) {
    if (buttonIndex == 1) {
        requestAction(static_cast<Context*>(userData), Action::ClearData);
    }
}

void onClearDataPressed(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    dialog::alert(ctx->appInstanceId, tr("Clear data"), tr("The settings and files of this app are deleted."), { tr("Cancel"), tr("Clear") }, onClearDataConfirmed, ctx);
}

// Runs on the dialog's task
void onUninstallConfirmed(int32_t buttonIndex, void* userData) {
    if (buttonIndex == 1) {
        requestAction(static_cast<Context*>(userData), Action::Uninstall);
    }
}

void onNotificationsChanged(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    ctx->state.notificationsEnabled = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    requestAction(ctx, Action::Notifications);
}

void onUninstallPressed(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    const auto message = i18n::format(tr("Uninstall {}? Its data is deleted too."), { ctx->state.name });
    dialog::alert(ctx->appInstanceId, tr("Uninstall"), message, { tr("Cancel"), tr("Uninstall") }, onUninstallConfirmed, ctx);
}

lv_obj_t* createLabel(lv_obj_t* parent, const char* text, LvglFontSize size) {
    auto* label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, lvgl_get_text_font(size), LV_STATE_DEFAULT);
    return label;
}

lv_obj_t* createColumn(lv_obj_t* parent) {
    auto* column = lv_obj_create(parent);
    lv_obj_remove_style_all(column);
    lv_obj_set_size(column, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(column, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_clickable(column, false);
    return column;
}

/** A title above a card, and the card with a name and value per row */
lv_obj_t* createSection(lv_obj_t* parent, const char* title, const ::std::vector<Row>& rows) {
    auto* titleLabel = lv_label_create(parent);
    lv_label_set_text(titleLabel, title);

    auto* card = lvgl_card_create(parent);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, lvgl_theme_lerp(LV_DPX(2), LV_DPX(6), lvgl_theme_get_spacing()), LV_STATE_DEFAULT);
    lv_obj_set_clickable(card, false);
    lv_obj_set_scrollable(card, false);

    for (const auto& row : rows) {
        auto* line = lv_obj_create(card);
        lv_obj_remove_style_all(line);
        lv_obj_set_size(line, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(line, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(line, LV_DPX(8), LV_STATE_DEFAULT);
        lv_obj_set_clickable(line, false);

        auto* name = createLabel(line, row.name.c_str(), FONT_SIZE_DEFAULT);
        lv_obj_set_style_text_opa(name, LV_OPA_70, LV_STATE_DEFAULT);
        auto* value = createLabel(line, row.value.c_str(), FONT_SIZE_DEFAULT);
        lv_obj_set_flex_grow(value, 1);
        lv_label_set_long_mode(value, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_RIGHT, LV_STATE_DEFAULT);
        if (row.problem) {
            lv_obj_set_style_text_color(value, lv_palette_main(LV_PALETTE_RED), LV_STATE_DEFAULT);
        }
    }
    return card;
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    const auto& state = ctx->state;
    const auto spacing = lvgl_theme_lerp(LV_DPX(2), LV_DPX(8), lvgl_theme_get_spacing());

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    // The close button, the app's icon, name and version, and the actions
    auto* header = lv_obj_create(parent);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(header, spacing, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_column(header, spacing, LV_STATE_DEFAULT);

    auto* closeButton = lvgl_icon_button_create(header);
    lv_obj_add_event_cb(closeButton, onClosePressed, LV_EVENT_SHORT_CLICKED, ctx);
    auto* closeIcon = lv_label_create(closeButton);
    lv_obj_set_style_text_font(closeIcon, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_label_set_text(closeIcon, LVGL_ICON_SHARED_CLOSE);

    if (ctx->icon != nullptr) {
        auto* image = lv_image_create(header);
        lv_obj_set_size(image, getIconSize(), getIconSize());
        apphub::setIcon(image, ctx->icon, ctx->iconRecolor);
    }

    auto* texts = createColumn(header);
    lv_obj_set_width(texts, 0);
    lv_obj_set_flex_grow(texts, 1);
    auto* name = createLabel(texts, state.name.c_str(), FONT_SIZE_LARGE);
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(name, LV_PCT(100), lv_font_get_line_height(lvgl_get_text_font(FONT_SIZE_LARGE)));
    auto* version = createLabel(texts, state.version.c_str(), FONT_SIZE_SMALL);
    lv_obj_set_width(version, LV_PCT(100));
    lv_label_set_long_mode(version, LV_LABEL_LONG_MODE_WRAP);

    lvgl_grid_navigation_add(header);
    lvgl_grid_navigation_focus_without_touch(header, closeButton);

    // A focus container is focusable, so the keys can scroll the details
    auto* content = lvgl_focus_container_create(parent);
    lv_obj_set_width(content, LV_PCT(100));
    lv_obj_set_flex_grow(content, 1);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollable(content, true);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    const auto ringSpace = lvgl_theme_lerp(LV_DPX(3), LV_DPX(8), lvgl_theme_get_size());
    lv_obj_set_style_margin_all(content, ringSpace, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(content, spacing, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_row(content, spacing, LV_STATE_DEFAULT);

    // The actions, in their own grid navigation group
    auto* actions = lv_obj_create(content);
    lv_obj_remove_style_all(actions);
    lv_obj_set_size(actions, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(actions, spacing, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_row(actions, spacing, LV_STATE_DEFAULT);

    if (hasApps(state) && (state.compatible || state.needsUpdate) && !state.package.modulesFailed) {
        auto* open = lvgl_icon_button_create_variant(actions, LVGL_ICON_BUTTON_FILLED);
        lv_obj_add_event_cb(open, onOpenPressed, LV_EVENT_SHORT_CLICKED, ctx);
        lv_label_set_text(lv_label_create(open), tr("Open"));
    }
    if (hasApps(state)) {
        auto* clearButton = lvgl_text_button_create(actions);
        lv_obj_add_event_cb(clearButton, onClearDataPressed, LV_EVENT_SHORT_CLICKED, ctx);
        lv_label_set_text(lv_label_create(clearButton), tr("Clear data"));
        if (state.dataSize == 0 || ctx->busy) {
            lv_obj_add_state(clearButton, LV_STATE_DISABLED);
        }
    }
    if (!state.builtIn) {
        auto* uninstall = lvgl_text_button_create(actions);
        lv_obj_add_event_cb(uninstall, onUninstallPressed, LV_EVENT_SHORT_CLICKED, ctx);
        lv_label_set_text(lv_label_create(uninstall), tr("Uninstall"));
        if (ctx->busy) {
            lv_obj_add_state(uninstall, LV_STATE_DISABLED);
        }
    }
    lvgl_grid_navigation_add(actions);

    const char* warningText = nullptr;
    if (!state.compatible) {
        warningText = state.needsUpdate ? tr("This app needs an update to work with this firmware. Update it in App Hub.") : tr("Not compatible with this device");
    } else if (state.package.modulesFailed) {
        warningText = tr("The modules of this app weren't loaded, so it can't start.");
    }
    if (warningText != nullptr) {
        auto* warning = createLabel(content, warningText, FONT_SIZE_DEFAULT);
        lv_obj_set_width(warning, LV_PCT(100));
        lv_label_set_long_mode(warning, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_color(warning, lv_palette_main(LV_PALETTE_RED), LV_STATE_DEFAULT);
    }

    if (state.hasNotifications) {
        auto* card = lvgl_card_create(content);
        lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_clickable(card, false);
        lv_obj_set_scrollable(card, false);
        auto* row = lv_obj_create(card);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        auto* label = createLabel(row, tr("Notifications"), FONT_SIZE_DEFAULT);
        lv_obj_set_flex_grow(label, 1);
        auto* toggle = lv_switch_create(row);
        lv_obj_set_state(toggle, LV_STATE_CHECKED, state.notificationsEnabled);
        lv_obj_add_event_cb(toggle, onNotificationsChanged, LV_EVENT_VALUE_CHANGED, ctx);
        // The arrow keys would toggle a switch that is in the input group itself
        lvgl_grid_navigation_add(row);
    }

    createSection(content, tr("Storage"), state.storage);
    if (!state.compatibility.empty()) {
        createSection(content, tr("Compatibility"), state.compatibility);
    }
    createSection(content, tr("About"), state.about);
}

/** Changes the state and builds the widgets again, as the rows and actions change with it */
template<typename Change>
void changeState(Context* ctx, Change change) {
    // Without a window no widget uses the state
    WindowContent content {};
    const bool shown = window_manager_begin(ctx->window, &content);
    change();
    if (shown) {
        lv_obj_clean(content.root);
        createWidgets(content.root, ctx);
        window_manager_end(ctx->window);
    }
}

void refresh(Context* ctx) {
    State state = loadState(ctx->appId);
    changeState(ctx, [&] {
        ctx->state = ::std::move(state);
        ctx->busy = false;
    });
}

void setBusy(Context* ctx, bool busy) {
    changeState(ctx, [&] { ctx->busy = busy; });
}

int32_t appMain(int argc, char* argv[]) {
    if (argc < 1) {
        LOG_E(TAG, "No app to show");
        return 1;
    }

    auto* ctx = newObject<Context>();
    check(ctx != nullptr);
    ctx->appInstanceId = app_scheduler_current_app_id();
    ctx->appId = argv[0];
    ctx->state = loadState(ctx->appId);
    if (isIconShown()) {
        ctx->icon = launcher::rasterizeAppIcon(ctx->appId.c_str(), getIconSize(), &ctx->iconRecolor);
    }

    TaskEventGroup eventGroup {};
    task_event_group_construct(&eventGroup);
    ctx->eventGroup = &eventGroup;
    check(task_event_group_claim_bit(&eventGroup, &ctx->actionBit) == ERROR_NONE);
    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &eventGroup) == ERROR_NONE);

    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(ctx->appInstanceId, &eventGroup, &ctx->window, nullptr) != ERROR_NONE;
    while (!shouldClose) {
        task_event_group_wait_any(&eventGroup, nullptr, portMAX_DELAY);

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                shouldClose = true;
            }
        }
        if (shouldClose) break;

        WindowContent content {};
        const bool shown = window_manager_begin(ctx->window, &content);
        if (shown) {
            if (content.is_new) {
                createWidgets(content.root, ctx);
            }
            window_manager_end(ctx->window);
        }

        // These take long, so they wait until the window is back after its confirmation dialog
        const auto requested = ctx->requestedAction.load();
        if (!shown && (requested == Action::ClearData || requested == Action::Uninstall)) continue;

        switch (ctx->requestedAction.exchange(Action::None)) {
            case Action::Open: {
                AppStartContext startContext;
                uint32_t instanceId = 0;
                if (app_start_context_from_id(ctx->appId.c_str(), &startContext) == ERROR_NONE) {
                    app_start_with_context(&startContext, &instanceId);
                }
                break;
            }
            case Action::ClearData: {
                setBusy(ctx, true);
                if (!clearData({ ctx->appId })) {
                    dialog::alert(ctx->appInstanceId, tr("Clear data"), tr("Some data couldn't be deleted."));
                }
                refresh(ctx);
                break;
            }
            case Action::Uninstall: {
                setBusy(ctx, true);
                bool dataCleared = true;
                const error_t error = uninstallPackage(ctx->state.package, dataCleared);
                if (error == ERROR_NONE && dataCleared) {
                    shouldClose = true;
                } else if (error == ERROR_NONE) {
                    // The screen closes once the message is read
                    const auto onRead = [](int32_t, void* userData) { app_event_emit_close(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(userData))); };
                    dialog::alert(ctx->appInstanceId, tr("Uninstall"), tr("The app was uninstalled, but some of its data couldn't be deleted."), { tr("OK") }, onRead, reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->appInstanceId)));
                } else {
                    LOG_E(TAG, "Failed to uninstall %s: %s", ctx->state.package.id.c_str(), error_to_string(error));
                    dialog::alert(ctx->appInstanceId, tr("Uninstall"), error == ERROR_RESOURCE_BUSY ? tr("The app is still in use. Close it and try again.") : tr("The app couldn't be uninstalled."));
                    setBusy(ctx, false);
                }
                break;
            }
            case Action::Notifications: {
                lvgl_lock();
                const bool enabled = ctx->state.notificationsEnabled;
                lvgl_unlock();
                applyNotifications(ctx->appId, enabled);
                break;
            }
            case Action::None:
                break;
        }
    }

    window_manager_close(ctx->window);
    if (ctx->icon != nullptr) {
        lv_draw_buf_destroy(ctx->icon);
    }
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_release_bit(&eventGroup, ctx->actionBit);
    task_event_group_destruct(&eventGroup);
    deleteObject(ctx);
    return 0;
}

} // namespace

void start(const ::std::string& appId) {
    const char* argv[] = { appId.c_str() };
    uint32_t instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_context_set_arguments_ext(&context, 1, argv);
    app_start_context_set_parent(&context, 0);
    app_start_with_context(&context, &instanceId);
}

extern const ::AppManifest manifest = {
    .id = "tactility.appdetails",
    .name = "App info",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = {}
};

} // namespace tt::app::appdetails
