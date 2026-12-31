#include <Tactility/app/appdetails/AppDetails.h>
#include <Tactility/app/dialog/Dialog.h>
#include <Tactility/app/launcher/Favourites.h>
#include <Tactility/i18n/AppNames.h>
#include <Tactility/i18n/Localisation.h>
#include <Tactility/app/launcher/LauncherMode.h>

#include <generated_assets.h>

#include <app/paths.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/package_manifest.h>

#include <localisation/tr.h>
#include <lvgl/fonts.h>
#include <lvgl/icons/shared.h>
#include <lvgl/svg.h>
#include <lvgl/theme.h>
#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/file_ops.h>
#include <tactility/filesystem/file.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/memory.h>

#include <algorithm>
#include <cstring>
#include <strings.h>
#include <sys/stat.h>
#include <new>
#include <string>

namespace tt::app::launcher {

namespace {

constexpr auto* TAG = "Launcher";

const Favourites favourites;

struct SaveFavouritesJob {
    std::vector<std::string> ids;
};

// File operation: runs on the file operations task, which frees the job
void saveFavourites(void* context) {
    auto* job = static_cast<SaveFavouritesJob*>(context);
    if (!favourites.save(job->ids)) {
        LOG_E(TAG, "Failed to save favourites");
    }
    delete job;
}

struct BuiltInIconAsset {
    const char* id;
    const uint8_t* colour;
    size_t colourSize;
    const uint8_t* mono;
    size_t monoSize;
};

#define BUILT_IN_ICON(id, name) { id, asset_app_icon_##name##_svg, asset_app_icon_##name##_svg_SIZE, asset_app_icon_##name##_mono_svg, asset_app_icon_##name##_mono_svg_SIZE }

const BuiltInIconAsset BUILT_IN_ICONS[] = {
    BUILT_IN_ICON("tactility.apphub", tactility_apphub),
    BUILT_IN_ICON("tactility.files", tactility_files),
    BUILT_IN_ICON("tactility.i2cscanner", tactility_i2cscanner),
    BUILT_IN_ICON("tactility.mesh", tactility_mesh),
    BUILT_IN_ICON("tactility.meshconversation", tactility_meshconversation),
    BUILT_IN_ICON("tactility.notes", tactility_notes),
    BUILT_IN_ICON("tactility.settings", tactility_settings),
    BUILT_IN_ICON("tactility.systeminfo", tactility_systeminfo),
    BUILT_IN_ICON("tactility.terminal", tactility_terminal),
};

const BuiltInIconAsset DEFAULT_ICON = BUILT_IN_ICON("", default);

constexpr auto* PACKAGE_ICON_FILE = "icon.svg";
constexpr auto* PACKAGE_ICON_MONO_FILE = "icon_mono.svg";

// What was found for one icon file, to detect that it was added, removed or changed
struct IconFileStamp {
    bool exists = false;
    time_t modified = 0;

    bool operator==(const IconFileStamp&) const = default;
};

struct PackageIcon {
    std::string packageId;
    std::vector<std::string> appIds;
    IconFileStamp colourFile;
    IconFileStamp monoFile;
    lv_draw_buf_t* image;
    // Mono icons are painted in the theme's icon colour
    bool recolor;
    // The theme the variant was picked for
    bool forMono;
    // Greyed, for packages that need an update
    bool grey = false;
};

// Written by loadPackageIcons(), read when collecting items on the LVGL thread
struct PackageIcons {
    Mutex mutex;
    std::vector<PackageIcon> icons;
    // The icons of built-in apps and the one for apps without an icon
    std::vector<PackageIcon> builtIn;
    PackageIcon defaultIcon {};
    // The default icon of apps that need an update
    PackageIcon defaultIconGrey {};
    bool builtInLoaded = false;
    bool builtInForMono = false;
    // The size in pixels of all icons
    uint32_t size = 0;
    // Replaced images may still be shown by tiles, so they are freed when the grid has deleted its tiles, see releaseRetiredAppIcons()
    std::vector<lv_draw_buf_t*> retired;

    PackageIcons() { mutex_construct(&mutex); }
};

PackageIcons& packageIcons() {
    static PackageIcons* instance = newObject<PackageIcons>();
    check(instance != nullptr);
    return *instance;
}

const lv_image_dsc_t* toImageDsc(const lv_draw_buf_t* image) {
    return reinterpret_cast<const lv_image_dsc_t*>(image);
}

const lv_image_dsc_t* packageIcon(const char* appId, bool* recolor) {
    auto& state = packageIcons();
    const lv_image_dsc_t* image = nullptr;
    mutex_lock(&state.mutex);
    for (const auto& icon : state.icons) {
        if (::std::ranges::find(icon.appIds, appId) != icon.appIds.end()) {
            image = toImageDsc(icon.image);
            *recolor = icon.recolor;
            break;
        }
    }
    mutex_unlock(&state.mutex);
    return image;
}

// Image of a built-in app, or the default one
const lv_image_dsc_t* builtInIcon(const char* appId, bool grey, bool* recolor) {
    auto& state = packageIcons();
    const lv_image_dsc_t* image = nullptr;
    mutex_lock(&state.mutex);
    const PackageIcon* found = grey ? &state.defaultIconGrey : &state.defaultIcon;
    for (const auto& icon : state.builtIn) {
        if (icon.packageId == appId) {
            found = &icon;
            break;
        }
    }
    image = toImageDsc(found->image);
    *recolor = found->recolor;
    mutex_unlock(&state.mutex);
    return image;
}

bool isShown(const ::AppManifest& manifest) {
    if (manifest.category != APP_CATEGORY_USER && manifest.category != APP_CATEGORY_SYSTEM) {
        return false;
    }
    if ((manifest.flags & APP_MANIFEST_FLAG_HEADLESS) != 0) {
        return false;
    }
    if ((manifest.flags & APP_MANIFEST_FLAG_HIDDEN) != 0) {
        return false;
    }

    return true;
}

void collectManifest(const ::AppManifest* manifest, void* context) {
    auto* manifests = static_cast<std::vector<::AppManifest>*>(context);
    manifests->push_back(*manifest);
}

struct IncompatibleAppIds {
    // Apps this device can't run (wrong device, too little RAM)
    std::vector<std::string> hidden;
    // Apps built for another SDK version, which an update can fix (ADR 0023), and apps whose modules weren't loaded
    std::vector<std::string> outdated;
};

void collectIncompatibleAppIds(const AppPackage* package, void* context) {
    if (package->compatible && !package->modules_failed) {
        return;
    }
    auto* ids = static_cast<IncompatibleAppIds*>(context);
    auto& target = package->runnable ? ids->outdated : ids->hidden;
    for (size_t i = 0; i < package->app_id_count; i++) {
        target.emplace_back(package->app_ids[i]);
    }
}

bool contains(const std::vector<std::string>& ids, const char* id) {
    return ::std::ranges::find(ids, std::string(id)) != ids.end();
}

std::vector<TileGridItem> collectItems() {
    const std::vector<std::string> favouriteIds = favourites.ids();

    std::vector<::AppManifest> collected;
    app_manager_for_each_manifest(collectManifest, &collected);
    IncompatibleAppIds incompatibleIds;
    app_manager_for_each_package(collectIncompatibleAppIds, &incompatibleIds);
    ::std::erase_if(collected, [&](const ::AppManifest& manifest) {
        return !isShown(manifest) || contains(incompatibleIds.hidden, manifest.id);
    });

    const bool svgIconsEnabled = areSvgIconsEnabled();
    std::vector<TileGridItem> items;
    items.reserve(collected.size());
    for (const auto& manifest : collected) {
        const bool outdated = contains(incompatibleIds.outdated, manifest.id);
        bool recolor = false;
        const lv_image_dsc_t* image = nullptr;
        if (svgIconsEnabled) {
            image = packageIcon(manifest.id, &recolor);
            if (image == nullptr) {
                image = builtInIcon(manifest.id, outdated, &recolor);
            }
        }
        // The glyph is shown when the SVG icons are disabled or the image failed to load
        items.push_back({ manifest.id, i18n::getAppName(manifest), LVGL_ICON_SHARED_DEPLOYED_CODE, Favourites::contains(favouriteIds, manifest.id), image, recolor, outdated });
    }
    ::std::ranges::sort(items, [](const TileGridItem& a, const TileGridItem& b) {
        if (a.highlighted != b.highlighted) {
            return a.highlighted;
        }
        const int nameOrder = strcasecmp(a.name.c_str(), b.name.c_str());
        if (nameOrder != 0) {
            return nameOrder < 0;
        }
        return a.id < b.id;
    });
    return items;
}


/** @return false when nothing changed */
bool toggleFavourite(const char* appId) {
    auto* job = new (::std::nothrow) SaveFavouritesJob();
    if (job == nullptr) {
        LOG_E(TAG, "Failed to queue saving favourites");
        return false;
    }
    if (!favourites.toggle(appId, job->ids)) {
        // The favourites are still being loaded, so toggling would overwrite the file with an incomplete list
        LOG_W(TAG, "Favourites aren't loaded yet");
        delete job;
        return false;
    }
    if (file_ops_queue(saveFavourites, job, nullptr) != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue saving favourites");
        delete job;
    }
    return true;
}

void toggleFavourite(lv_obj_t* grid, const char* appId, bool keepSelection) {
    if (toggleFavourite(appId)) {
        lvgl_tile_grid_request_repopulate(grid, keepSelection);
    }
}

enum class QuickAction {
    Favourite,
    Details,
    Uninstall
};

/** The app that the quick actions are for. The result functions of the dialogs free it. */
struct QuickActionsJob {
    LauncherHost host;
    ::std::string appId;
    ::std::string name;
    bool hasPackage = false;
    appdetails::InstalledPackage package = {};
    ::std::vector<QuickAction> actions = {};
};

// File operation: removes files and waits for the apps of the package to stop
void uninstallPackage(void* context) {
    auto* job = static_cast<QuickActionsJob*>(context);
    bool dataCleared = true;
    const error_t error = appdetails::uninstallPackage(job->package, dataCleared);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to uninstall %s: %s", job->package.id.c_str(), error_to_string(error));
        dialog::alert(job->host.appInstanceId, job->name, tr("The app couldn't be uninstalled."));
    } else if (!dataCleared) {
        dialog::alert(job->host.appInstanceId, job->name, tr("The app was uninstalled, but some of its data couldn't be deleted."));
    }
    delete job;
}

// Runs on the dialog's task
void onUninstallConfirmed(int32_t buttonIndex, void* userData) {
    auto* job = static_cast<QuickActionsJob*>(userData);
    if (buttonIndex != 1 || file_ops_queue(uninstallPackage, job, nullptr) != ERROR_NONE) {
        delete job;
    }
}

// Runs on the dialog's task
void onQuickActionSelected(int32_t itemIndex, void* userData) {
    auto* job = static_cast<QuickActionsJob*>(userData);
    if (itemIndex < 0 || static_cast<size_t>(itemIndex) >= job->actions.size()) {
        delete job;
        return;
    }
    switch (job->actions[static_cast<size_t>(itemIndex)]) {
        case QuickAction::Favourite:
            if (toggleFavourite(job->appId.c_str())) {
                job->host.requestRepopulate(job->host.context, true);
            }
            break;
        case QuickAction::Details:
            appdetails::start(job->appId);
            break;
        case QuickAction::Uninstall: {
            const auto message = i18n::format(tr("Uninstall {}? Its data is deleted too."), { job->name });
            if (dialog::alert(job->host.appInstanceId, tr("Uninstall"), message, { tr("Cancel"), tr("Uninstall") }, onUninstallConfirmed, job) == ERROR_NONE) {
                return;
            }
            break;
        }
    }
    delete job;
}

void onLongPressed(const LauncherHost& host, const LvglTileGridItem& item) {
    auto* job = new (::std::nothrow) QuickActionsJob { host, item.id, item.name };
    if (job == nullptr) {
        return;
    }
    job->hasPackage = appdetails::findPackage(job->appId, job->package);

    const bool favourite = Favourites::contains(favourites.ids(), item.id);
    ::std::vector<::std::string> labels { favourite ? tr("Remove from favourites") : tr("Add to favourites"), tr("App info") };
    ::std::vector<const char*> icons { LVGL_ICON_SHARED_PUSH_PIN, LVGL_ICON_SHARED_INFO };
    job->actions = { QuickAction::Favourite, QuickAction::Details };
    if (job->hasPackage) {
        labels.emplace_back(tr("Uninstall"));
        icons.push_back(LVGL_ICON_SHARED_DELETE);
        job->actions.push_back(QuickAction::Uninstall);
    }
    if (dialog::selection(host.appInstanceId, job->name, labels, icons, onQuickActionSelected, job) != ERROR_NONE) {
        delete job;
    }
}

struct AppInfoJob {
    ::std::string appId;
};

// Starting an app can wait for locks, so it runs on the file operations task, which frees the job
void startAppInfo(void* context) {
    auto* job = static_cast<AppInfoJob*>(context);
    appdetails::start(job->appId);
    delete job;
}

void showAppInfo(const char* appId) {
    auto* job = new (::std::nothrow) AppInfoJob { appId };
    if (job == nullptr || file_ops_queue(startAppInfo, job, nullptr) != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue showing the info of %s", appId);
        delete job;
    }
}

// Keyboards that can't report a held key open the quick actions with a key
void onKey(const LauncherHost& host, lv_obj_t* grid, const LvglTileGridItem& item, uint32_t key) {
    if (key == 'f' || key == 'F') {
        toggleFavourite(grid, item.id, true);
    } else if (key == 'm' || key == 'M') {
        onLongPressed(host, item);
    } else if (key == 'i' || key == 'I') {
        showAppInfo(item.id);
    }
}

// Parsing an SVG file can take over 5 kB of stack
constexpr size_t RASTERIZER_STACK_SIZE = 8192;

struct RasterizerJob {
    void (*work)(void* context);
    void* context;
};

int32_t rasterizerMain(void* context) {
    const auto* job = static_cast<const RasterizerJob*>(context);
    job->work(job->context);
    return 0;
}

} // namespace

bool runOnRasterizerTask(void (*work)(void* context), void* context) {
    RasterizerJob job { work, context };
    auto* thread = thread_alloc_full("rasterizer", RASTERIZER_STACK_SIZE, rasterizerMain, &job, tskNO_AFFINITY);
    if (thread == nullptr) {
        LOG_E(TAG, "Failed to allocate the rasterizer task");
        return false;
    }
    thread_set_stack_external(thread, true);
    const bool started = thread_start(thread) == ERROR_NONE;
    if (started) {
        thread_join(thread, portMAX_DELAY, 1);
    } else {
        LOG_E(TAG, "Failed to start the rasterizer task");
    }
    thread_free(thread);
    return started;
}

const lv_image_dsc_t* defaultAppIcon(bool* recolor) {
    auto& state = packageIcons();
    mutex_lock(&state.mutex);
    const lv_image_dsc_t* image = toImageDsc(state.defaultIcon.image);
    *recolor = state.defaultIcon.recolor;
    mutex_unlock(&state.mutex);
    return image;
}

void releaseRetiredAppIcons() {
    auto& state = packageIcons();
    mutex_lock(&state.mutex);
    for (auto* image : state.retired) {
        lv_draw_buf_destroy(image);
    }
    state.retired.clear();
    mutex_unlock(&state.mutex);
}

bool areAppIconsCurrent() {
    if (!areSvgIconsEnabled()) return true;
    auto& state = packageIcons();
    mutex_lock(&state.mutex);
    const bool current = state.builtInLoaded && state.builtInForMono == lvgl_theme_is_mono() && state.size == getTileIconSize();
    mutex_unlock(&state.mutex);
    return current;
}

void loadFavourites(void*) {
    favourites.load();
}

namespace {

struct PackageApps {
    std::string packageId;
    std::vector<std::string> appIds;
    bool outdated;
};

void collectPackageApps(const AppPackage* package, void* context) {
    auto* packages = static_cast<std::vector<PackageApps>*>(context);
    PackageApps entry { package->package.id, {}, !package->sdk_compatible || package->modules_failed };
    for (size_t i = 0; i < package->app_id_count; i++) {
        entry.appIds.emplace_back(package->app_ids[i]);
    }
    packages->push_back(::std::move(entry));
}

// Icons are square, the corner radius is the one of a 96 px icon with a 22 px radius
void roundIconCorners(lv_draw_buf_t* image, uint32_t size) {
    lvgl_svg_round_corners(image, size * 22 / 96);
}

PackageIcon rasterizeBuiltIn(const BuiltInIconAsset& asset, uint32_t size, bool preferMono) {
    bool mono = false;
    auto* image = lvgl_svg_rasterize_variants(
        reinterpret_cast<const char*>(asset.colour), asset.colourSize,
        reinterpret_cast<const char*>(asset.mono), asset.monoSize,
        preferMono, size, &mono
    );
    if (image == nullptr) {
        LOG_W(TAG, "Failed to rasterize the icon of %s", asset.id);
    } else if (!mono) {
        roundIconCorners(image, size);
    }
    return { asset.id, {}, {}, {}, image, mono, preferMono };
}

// Replaces the built-in icons, which is needed on the first load and when the theme changed
void loadBuiltInIcons(PackageIcons& state, uint32_t size, bool preferMono) {
    std::vector<PackageIcon> icons;
    for (const auto& asset : BUILT_IN_ICONS) {
        auto icon = rasterizeBuiltIn(asset, size, preferMono);
        if (icon.image != nullptr) {
            icons.push_back(::std::move(icon));
        }
    }
    auto defaultIcon = rasterizeBuiltIn(DEFAULT_ICON, size, preferMono);
    auto defaultIconGrey = rasterizeBuiltIn(DEFAULT_ICON, size, preferMono);
    if (defaultIconGrey.image != nullptr && !defaultIconGrey.recolor) {
        lvgl_svg_desaturate(defaultIconGrey.image);
    }
    defaultIconGrey.grey = true;

    mutex_lock(&state.mutex);
    for (const auto& icon : state.builtIn) {
        state.retired.push_back(icon.image);
    }
    if (state.defaultIcon.image != nullptr) {
        state.retired.push_back(state.defaultIcon.image);
    }
    if (state.defaultIconGrey.image != nullptr) {
        state.retired.push_back(state.defaultIconGrey.image);
    }
    state.builtIn = ::std::move(icons);
    state.defaultIcon = ::std::move(defaultIcon);
    state.defaultIconGrey = ::std::move(defaultIconGrey);
    state.builtInLoaded = true;
    state.builtInForMono = preferMono;
    mutex_unlock(&state.mutex);
}

// An icon whose files were read and that must be rasterized
struct PendingIcon {
    PackageIcon icon;
    std::vector<uint8_t> colour;
    std::vector<uint8_t> mono;
};

struct RasterizeWork {
    PackageIcons& state;
    uint32_t size;
    bool preferMono;
    bool builtIn;
    std::vector<PendingIcon> pending;
};

// The result is empty when the file can't be read
std::vector<uint8_t> readIconFile(const std::string& path, size_t size) {
    std::vector<uint8_t> data(size);
    if (size == 0 || file_read_binary(path.c_str(), data.data(), &size) != ERROR_NONE) {
        size = 0;
    }
    data.resize(size);
    return data;
}

const char* svgData(const std::vector<uint8_t>& data) {
    return data.empty() ? nullptr : reinterpret_cast<const char*>(data.data());
}

// Runs on the rasterizer task, which must not do file operations
void rasterizeIcons(void* context) {
    auto& work = *static_cast<RasterizeWork*>(context);
    if (work.builtIn) {
        loadBuiltInIcons(work.state, work.size, work.preferMono);
    }
    for (auto& [icon, colour, mono] : work.pending) {
        icon.image = lvgl_svg_rasterize_variants(
            svgData(colour), colour.size(),
            svgData(mono), mono.size(),
            work.preferMono, work.size, &icon.recolor
        );
        if (icon.image != nullptr && !icon.recolor) {
            roundIconCorners(icon.image, work.size);
            if (icon.grey) {
                lvgl_svg_desaturate(icon.image);
            }
        }
    }
}

} // namespace

void loadPackageIcons(void*) {
    // The names change with the packages too
    i18n::loadAppNames();

    if (!areSvgIconsEnabled()) return;

    auto& state = packageIcons();

    const auto size = getTileIconSize();
    const bool preferMono = lvgl_theme_is_mono();
    const bool sizeChanged = state.size != size;
    RasterizeWork work { state, size, preferMono, !state.builtInLoaded || state.builtInForMono != preferMono || sizeChanged, {} };

    std::vector<PackageApps> packages;
    app_manager_for_each_package(collectPackageApps, &packages);

    // Only this task changes the icons, so reading them here needs no lock
    std::vector<PackageIcon> loaded;
    std::vector<bool> reused(state.icons.size(), false);
    for (auto& package : packages) {
        // The apps of a package share its directory, which depends on where the package was registered
        if (package.appIds.empty()) continue;
        char install_path[256];
        if (app_paths_get_install_directory(package.appIds.front().c_str(), install_path, sizeof(install_path)) != ERROR_NONE) continue;

        // Either variant can be missing: the other one is used instead
        const std::string colour_path = std::string(install_path) + "/" + PACKAGE_ICON_FILE;
        const std::string mono_path = std::string(install_path) + "/" + PACKAGE_ICON_MONO_FILE;
        struct stat colour_stat;
        struct stat mono_stat;
        const bool has_colour = stat(colour_path.c_str(), &colour_stat) == 0;
        const bool has_mono = stat(mono_path.c_str(), &mono_stat) == 0;
        if (!has_colour && !has_mono) continue;
        const IconFileStamp colour_file { has_colour, has_colour ? colour_stat.st_mtime : 0 };
        const IconFileStamp mono_file { has_mono, has_mono ? mono_stat.st_mtime : 0 };

        // An unchanged icon keeps its image
        bool found = false;
        for (size_t i = 0; !sizeChanged && i < state.icons.size(); i++) {
            const auto& existing = state.icons[i];
            if (existing.packageId == package.packageId && existing.colourFile == colour_file && existing.monoFile == mono_file && existing.forMono == preferMono && existing.grey == package.outdated && existing.appIds == package.appIds) {
                loaded.push_back(existing);
                reused[i] = true;
                found = true;
                break;
            }
        }
        if (found) continue;

        // One rasterized image per package, shared by its apps
        work.pending.push_back({
            { package.packageId, ::std::move(package.appIds), colour_file, mono_file, nullptr, false, preferMono, package.outdated },
            has_colour ? readIconFile(colour_path, colour_stat.st_size) : std::vector<uint8_t> {},
            has_mono ? readIconFile(mono_path, mono_stat.st_size) : std::vector<uint8_t> {}
        });
    }

    if (work.builtIn || !work.pending.empty()) {
        runOnRasterizerTask(rasterizeIcons, &work);
    }
    for (auto& pending : work.pending) {
        if (pending.icon.image == nullptr) {
            LOG_W(TAG, "Failed to load the icon of %s", pending.icon.packageId.c_str());
            continue;
        }
        loaded.push_back(::std::move(pending.icon));
    }

    mutex_lock(&state.mutex);
    for (size_t i = 0; i < state.icons.size(); i++) {
        if (!reused[i]) {
            state.retired.push_back(state.icons[i].image);
        }
    }
    state.icons = ::std::move(loaded);
    state.size = size;
    mutex_unlock(&state.mutex);
}

lv_draw_buf_t* rasterizeAppIcon(const char* appId, uint32_t size, bool* recolor) {
    const bool preferMono = lvgl_theme_is_mono();
    char installPath[256];
    if (app_paths_get_install_directory(appId, installPath, sizeof(installPath)) == ERROR_NONE) {
        const std::string colourPath = std::string(installPath) + "/" + PACKAGE_ICON_FILE;
        const std::string monoPath = std::string(installPath) + "/" + PACKAGE_ICON_MONO_FILE;
        struct stat fileStat;
        const bool hasColour = stat(colourPath.c_str(), &fileStat) == 0;
        const bool hasMono = stat(monoPath.c_str(), &fileStat) == 0;
        if (hasColour || hasMono) {
            bool mono = false;
            lv_draw_buf_t* image = lvgl_svg_rasterize_file_variants(hasColour ? colourPath.c_str() : nullptr, hasMono ? monoPath.c_str() : nullptr, preferMono, size, &mono);
            if (image != nullptr) {
                if (!mono) roundIconCorners(image, size);
                *recolor = mono;
                return image;
            }
        }
    }

    const BuiltInIconAsset* asset = &DEFAULT_ICON;
    for (const auto& builtIn : BUILT_IN_ICONS) {
        if (strcmp(builtIn.id, appId) == 0) {
            asset = &builtIn;
            break;
        }
    }
    auto icon = rasterizeBuiltIn(*asset, size, preferMono);
    *recolor = icon.recolor;
    return icon.image;
}

namespace {

/** Averages the pixels of the source that each pixel of the target covers, weighted by their opacity */
void scaleIcon(const lv_image_dsc_t* source, lv_draw_buf_t* target, uint32_t size) {
    for (uint32_t y = 0; y < size; y++) {
        auto* targetRow = reinterpret_cast<lv_color32_t*>(target->data + y * target->header.stride);
        const uint32_t top = y * source->header.h / size;
        const uint32_t bottom = ::std::max<uint32_t>((y + 1) * source->header.h / size, top + 1);
        for (uint32_t x = 0; x < size; x++) {
            const uint32_t left = x * source->header.w / size;
            const uint32_t right = ::std::max<uint32_t>((x + 1) * source->header.w / size, left + 1);
            uint32_t red = 0, green = 0, blue = 0, alpha = 0;
            for (uint32_t sourceY = top; sourceY < bottom; sourceY++) {
                const auto* sourceRow = reinterpret_cast<const lv_color32_t*>(source->data + sourceY * source->header.stride);
                for (uint32_t sourceX = left; sourceX < right; sourceX++) {
                    const lv_color32_t pixel = sourceRow[sourceX];
                    red += pixel.red * pixel.alpha;
                    green += pixel.green * pixel.alpha;
                    blue += pixel.blue * pixel.alpha;
                    alpha += pixel.alpha;
                }
            }
            const uint32_t count = (bottom - top) * (right - left);
            const uint32_t divisor = ::std::max<uint32_t>(alpha, 1);
            targetRow[x] = {
                .blue = static_cast<uint8_t>(blue / divisor),
                .green = static_cast<uint8_t>(green / divisor),
                .red = static_cast<uint8_t>(red / divisor),
                .alpha = static_cast<uint8_t>(alpha / count),
            };
        }
    }
}

} // namespace

lv_draw_buf_t* copyAppIcon(const char* appId, uint32_t size, bool* recolor) {
    const lv_image_dsc_t* source = packageIcon(appId, recolor);
    if (source == nullptr) {
        source = findSettingsIcon(appId);
        *recolor = true;
    }
    if (source == nullptr) {
        source = builtInIcon(appId, false, recolor);
    }
    if (source == nullptr || source->header.cf != LV_COLOR_FORMAT_ARGB8888) {
        return nullptr;
    }
    lv_draw_buf_t* target = lv_draw_buf_create(size, size, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    if (target != nullptr) {
        scaleIcon(source, target, size);
    }
    return target;
}

const LauncherMode APPS_MODE = {
    .buttonIcon = LVGL_ICON_SHARED_APPS,
    .tileStyle = LVGL_TILE_GRID_STYLE_TILE,
    .iconColor = LVGL_TILE_GRID_ICON_COLOR_PRIMARY,
    .collect = collectItems,
    .onLongPressed = onLongPressed,
    .onKey = onKey
};

}
