#pragma once

#include <tactility/error.h>

#include <string>
#include <vector>

namespace tt::app::appdetails {

/**
 * Shows the details of an app: version, compatibility and storage, with actions to clear its data and to uninstall it.
 * @param[in] appId an app, or a package without apps
 */
void start(const ::std::string& appId);

/** The installed package that an app belongs to */
struct InstalledPackage {
    ::std::string id;
    ::std::vector<::std::string> appIds;
    /** The modules of the package weren't loaded, so its apps can't start */
    bool modulesFailed = false;
};

/**
 * Finds the installed package of an app. Built-in apps have none. Doesn't touch files.
 * @param[in] appId an app, or a package without apps
 * @return true when the app belongs to an installed package
 */
bool findPackage(const ::std::string& appId, InstalledPackage& out);

/**
 * Uninstalls a package: stops its running apps, removes its files and deletes the data of its apps.
 * Does file operations and waits for apps to stop, so it must run on an app's own task or the file operations task.
 * @param[out] dataCleared false when the package was removed but the data of its apps wasn't deleted completely
 */
error_t uninstallPackage(const InstalledPackage& package, bool& dataCleared);

/**
 * Deletes the data folders of the apps. Does file operations, see uninstallPackage().
 * @return false when a folder couldn't be deleted completely
 */
bool clearData(const ::std::vector<::std::string>& appIds);

} // namespace tt::app::appdetails
