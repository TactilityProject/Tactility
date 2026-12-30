#pragma once

#include <Tactility/settings/LauncherSettings.h>

/** What the launcher does for the start menu and the settings. Call these with the LVGL lock held. */
namespace tt::app::launcher {

/** Opens an app on another task. Ignored while another app is being opened. */
void startAppFromMenu(const char* appId);

/** Shows a dialog to change whether the app is a favourite, to show its details or to uninstall it */
void showAppActions(const char* appId, const char* name);

/** Loads the icons and the names of the apps again when the theme or the language changed since they were loaded */
void refreshAppIcons();

/** Changes the background behind the windows in stacked mode. The launcher draws it on its own task. */
void setBackground(settings::launcher::Background background);

}
