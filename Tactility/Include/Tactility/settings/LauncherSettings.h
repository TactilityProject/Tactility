#pragma once

#include <cstdint>

namespace tt::settings::launcher {

/** How the statusbar and the app's navigation bar are placed on screen */
enum class SystemBarsLayout {
    /** The statusbar on top and the navigation bar at the bottom */
    Split,
    /** A single strip on the left side of the screen */
    Side
};

enum class SystemBarsMode {
    /** Side for wide landscape screens, Split otherwise */
    Auto,
    /** The layouts that the user picked for portrait and landscape */
    Custom
};

/** The side of the screen that the system bars align to */
enum class SystemBarsAlignment {
    /** The strip is on the left in the side layout, and the buttons are at the left in the split layout */
    Left,
    /** The strip is on the right in the side layout, and the buttons are mirrored at the right in the split layout */
    Right
};

/** The system bars layouts that the device allows in an orientation */
enum class SystemBarsCapability {
    /** The layout follows the settings */
    Any,
    Split,
    Side
};

struct SystemBarsCapabilities {
    /** Used for portrait (including square) screens */
    SystemBarsCapability portrait;
    SystemBarsCapability landscape;
};

/** The drawing on the desktop, behind the windows. It has the primary colour of the theme. */
enum class Background {
    None,
    Swell,
    Dunes,
    Ripples,
    TideLines,
    Current
};

constexpr uint8_t BACKGROUND_COUNT = 6;

struct LauncherSettings {
    SystemBarsMode systemBarsMode;
    /** Used for portrait (including square) screens in SystemBarsMode::Custom */
    SystemBarsLayout portraitLayout;
    /** Used for landscape screens in SystemBarsMode::Custom */
    SystemBarsLayout landscapeLayout;
    SystemBarsAlignment alignment;
    /** Shows all windows that aren't minimized, instead of only the topmost one */
    bool stackedWindows = false;
    /** Shown with stackedWindows */
    Background background = Background::Swell;

    bool operator==(const LauncherSettings&) const = default;
};

bool load(LauncherSettings& settings);

LauncherSettings loadOrGetDefault();

LauncherSettings getDefault();

bool save(const LauncherSettings& settings);

/** @return the system bars layouts that this device's configuration allows */
SystemBarsCapabilities getSystemBarsCapabilities();

/**
 * @return the system bars layout for a screen of the given size in its current orientation.
 * A capability other than Any for that orientation decides the layout, instead of the settings.
 */
SystemBarsLayout resolveSystemBarsLayout(const LauncherSettings& settings, const SystemBarsCapabilities& capabilities, int32_t width, int32_t height);

} // namespace tt::settings::launcher
