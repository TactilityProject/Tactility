# 0047. Windows can be stacked

- Status: Proposed
- Date: 2026-12-30

## Context

The window manager keeps a stack of windows, but only the topmost one has live widgets (ADR 0046). On large displays and on the desktop, users want to see several apps at once, and to move, resize, minimize and maximize their windows.

ADR 0046 keeps one window live to save memory. In a simulator build with the profiles of three boards, the widgets of a built-in app used 4 to 36 KB of LVGL memory, without the buffers of the app itself. Boards that are large enough to show several windows have PSRAM, so memory isn't what limits this. Drawing speed on hardware is the limit, see the consequences.

`window_manager_begin()` tells an app whether its window is live and whether it must be built. Nothing in it says that only one window can be live, so apps that use `window_manager_open()` need no changes for this.

Alternatives considered:

- A second window manager module for stacked windows. Focus, dialogs, the overlay, the system bars and the end of apps would have to work with both.
- Tiled windows only. Apps get narrow areas that most of them aren't designed for, and it doesn't give the user control over the size.
- Keeping covered windows live in single mode too, so they reappear faster. That costs small devices the memory that ADR 0046 saves.

## Decision

- The window manager has two modes. In single mode only the topmost window is live, as in ADR 0046. In stacked mode, every window that isn't minimized is live. This replaces the rule of ADR 0046 that only the topmost window has live widgets. The rest of ADR 0046 stays.
- The state of a window belongs to its record: its widgets, geometry, focus group, page bar state, and whether it is normal, maximized or minimized. The order of the records is the Z order.
- The topmost window has the focus: it gets the keys, and the page bar shows its buttons. Pressing anywhere in a window raises it, except in the window of the launcher and other hidden system apps without a toolbar: those stay behind the other windows, like a desktop.
- The display decides the default mode. Displays of 4 inch and larger are stacked, and up to 5.5 inch their windows start maximized, as a part of such a display is small for an app. Smaller displays only have single mode, and so do displays with a slow refresh, with a shortest side below 480 pixels, or on devices without PSRAM. When the size isn't known, as in the simulator, single mode is the default and the user can choose. `TT_WINDOW_MODE` and `TT_STACKED_WINDOWS` in `Tactility/Kconfig` override this per board. The choice of the user overrides the defaults.
- A window with a toolbar or header starts at a part of the size of the area, moved a bit for each window, or maximized when that is the default or the choice of the user. Other windows, such as games, start maximized, so they get their full size before they are built. The launcher and other hidden system apps without a header always fill the area.
- Minimizing a window deletes its widgets. The app gets the same events as for a window that is covered in single mode, and builds the window again when it is restored. This also works in single mode. There is always a window that is not minimized.
- The window manager provides the controls. The toolbar of `window_manager_toolbar_create()` gets a maximize button next to the close button in stacked mode, and drags the window, also by the buttons in it, as those can take all of its width. The close button and the title stay its first two children, as existing apps use them by their index, so the layout ignores the maximize button and it is placed in the margin of the close button. An app with a header of its own calls `window_manager_set_header()`, which adds the same button and makes the header drag the window. Otherwise the window gets a title bar, which isn't in its focus group, as the app doesn't know it.
- In stacked mode, the root widget that an app gets is a child of the widget of its window, next to the title bar. So the children of the root are only those of the app.
- The edges of a window resize it. They are pressed just outside of the window, so they don't take room from the app. While an edge is dragged only an outline follows it: that redraws little, and the app gets one change of its size.
- Raising, moving and resizing run under the LVGL lock only, as they start in LVGL events. They never take the lifecycle mutex, which is locked before the LVGL lock. Minimizing and restoring change which windows are live, so they run on another task.
- The main action and the page buttons of a window are in its toolbar, header or title bar in stacked mode, as buttons in a shared bar don't tell which of the visible windows they act on. Apps set them with the same functions of `system_bars.h` in both modes. The page bar only shows those of a window without any header, and those of dialogs.
- In stacked mode the main button of the system bars always opens the start menu, and the split layout becomes a taskbar at the bottom (`SYSTEM_BARS_LAYOUT_BOTTOM`), so there is one bar instead of two. The side layout has all of that in its strip already. Neither has a statusbar at the top, so a swipe down from the top edge opens the system menu. On a window that can be moved, only the upper half of that zone does, and the rest of its toolbar moves it. The launcher only shows a background, as the start menu has its apps.
- The backgrounds are SVG files in shades of grey (`Data/system/background/`), whose shades are replaced by mixes of the primary color and a dark tone of it. So one file follows every theme. They keep their aspect ratio and are cut off evenly to fill the area. The launcher draws them into an RGB565 image in external RAM on a task of its own, only when the area, the primary color or the choice changes. The mono theme has no background. The image is behind the root layout and has the size of the display, so it also shows through the semi-transparent system bar.
- The start menu groups apps by `AppManifest.menu_category`, an 8 bit number that is `APP_MENU_CATEGORY_OTHER` by default. It is a number and not an enum, so apps can use categories that older firmware doesn't know. `AppManifest.category` keeps deciding what is an app and what is a setting. The settings are in an app of their own, as they are too many for the menu.
- The system bar shows the active apps in both modes. Tapping the icon of the topmost window minimizes it, so windows have no minimize button.
- A dialog raises the window of its app and stays above all windows.

## Consequences

- Apps that use the deprecated `window_manager_create()` work in stacked mode, but build their widgets on the task that restores them.
- Apps must take their size from their window and not from the display.
- "The topmost app" means the app that has the focus. Other apps can be visible too.
- An app can't assume that its window is hidden when another app opens one.
- More of the display is redrawn while a window is dragged. The new area of the window and the strips that it leaves are redrawn separately, so LVGL skips what the window covers. On an M5Stack Tab5 (720x1280) this lowered the time of a frame from 118 to 34 ms in portrait, and from 117 to 53 ms in landscape. On a Guition JC1060P470 (1024x600) it went from 45 to 15 ms in landscape, and from 58 to 22 ms in portrait. `windows=stacked` in `settings/launcher.properties` enables the mode on devices whose Appearance settings don't offer it. The speed on the ESP32-S3 and ESP32-S31 isn't measured yet.
- Apps that stop LVGL to use the display themselves still take the whole display. All windows that aren't minimized are built again afterwards.
