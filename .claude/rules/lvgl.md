# Architecture: LVGL

User interfaces should scale well from small displays (about 2", 170x320, and 384x168 with the shortest side) to tablet size (7" or larger, up to 1280x720). Vertical and horizontal layouts are supported (ADR 0011).
Margins and padding are set in density-independent pixels with `LV_DPX()`, not in raw pixels.

Two kernel modules cover LVGL:

- **`lvgl-module`** (`Modules/lvgl-module/`, `<lvgl/*.h>`) owns LVGL's lifecycle: init/deinit, the LVGL task loop, and `lvgl_lock()`/`lvgl_try_lock()`/`lvgl_unlock()` mutex-based locking that any task must hold before touching LVGL objects. It bridges Tactility's device model to LVGL indevs (`lvgl/devices/*.h`: `display`, `pointer`, `keyboard`, `trackball`), and provides shared fonts (`lvgl/fonts.h`: Montserrat text sizes, Material Symbols icon sets for statusbar/launcher/shared use) and a few shared widgets (`lvgl/widgets/*.h`: `toolbar`, `spinner`, `sliderbox`).
- **`lvgl-window-manager-module`** (`Modules/lvgl-window-manager-module/`, `<lvgl_window_manager/*.h>`) manages a single stacked window per app instance on top of `lvgl-module`. It also owns the root layout (statusbar, app container and page bar) with a public API in `<lvgl_window_manager/system_bars.h>`: `system_bars_configure()` takes the callbacks that Tactility provides (layout resolver, system menu, extra screen widgets), apps use `system_bars_set_main_action()` for one main action icon (hidden until set) and `system_bars_set_page_button_callbacks()` and `system_bars_set_page_buttons_visible()` for the previous and next page buttons. In stacked mode these are in the toolbar or header of the window, and the main button of the bars opens the start menu (ADR 0047). The window manager resets all of them when the window's widgets are deleted. `window_manager_start()`/`window_manager_stop()` create/tear down the root widget (plus optional chrome from a configured `WindowManagerScreenInitFn`); `window_manager_open()`/`window_manager_close()` push/pop an app's window. In single mode only the topmost window has live widgets: covering a window deletes its widget tree, and its app builds it again on its own task when it resurfaces (ADR 0046). In stacked mode (`window_manager_set_mode()`), all windows that aren't minimized are live and the topmost one has the focus (ADR 0047). So take sizes from the window and not from the display, follow changes of its size, and don't assume that a covered window is gone. Widgets that set page buttons on their own, outside of building, use `system_bars_set_widget_page_buttons()`, which finds the window that they are in.
  Building only shows already-committed state, never decides what happens next: state transitions belong in the app's own `main()` event loop, driven by real `APP_EVENT_RESULT`s.
  Widget pointers an app keeps become dangling once its window is buried. Code that uses them outside of the loop, such as timers, needs an `LV_EVENT_DELETE` callback on the root that clears them.

LVGL binds displays and input devices when they start and removes them when they stop. When the default display changes, `on_stop` and `on_start` of `LvglModuleConfig` run on another task, so never start or stop a display device while holding the LVGL lock. LVGL can run without a display.

## Windows

New apps open their window with `window_manager_open()` and build the widgets on their own task (ADR 0046). `Tactility/Source/app/notificationsettings/NotificationSettings.cpp` is an example.

- After every wake-up of the main loop, call `window_manager_begin()`. When it returns true, build the widgets if `is_new` is set, update them, and call `window_manager_end()`.
- Only use the widgets between these two calls. Don't do file operations there, as the LVGL lock is held.
- Don't block the main task for long: the window stays empty until it is built.
- Don't use the deprecated `window_manager_create()`, `window_manager_create_ext()` and `window_manager_remove()`. They only remain for existing apps.

## Lists in cards

Every list item has a divider below it, so the last one lies on the border of the card that holds the list.
Call `lvgl_list_hide_last_divider()` (`lvgl/widgets/list.h`) on the list, or on the card when the items are its direct children, after the last item was added.

## No file operations on the LVGL thread

Code that runs on the LVGL thread must not do file operations (including reading or writing settings): `create_widgets`, LVGL event callbacks, timers, and anything under the LVGL lock (ADR 0007).

- Do the file work in the app's own task and keep the results in the app's context. `create_widgets` and update functions only show what's cached.
- Callbacks signal the app's task, e.g. with an event group bit.
- The same applies to calls that block on a service, e.g. `mesh_*` calls that wait for the service thread.

## Keyboard navigation

See ADR 0010.

- Put groups of related focusable widgets (pills/chips, rows of buttons, toggle tiles) in a grid navigation container with `lvgl_grid_navigation_add()` (`lvgl/grid_navigation.h`). Only the container joins the input group: left/right moves within the group, up/down moves between its rows and leaves it from the first or last row.
- Never make checkable widgets (switches, checkable buttons) direct input group members: LVGL toggles them on arrow keys. Grid navigation forwards only Enter to them.
- Move the focus automatically to where the user is likely to go next. E.g. in a form with only selection buttons (pills), focus the Next, Submit or OK button once a selection is made.

## Toolbars

Create the toolbar of an app with `window_manager_toolbar_create()` (`lvgl_window_manager/window_manager.h`): its close button closes the app.
Change the action and the icon of that button, e.g. to go back, with `lvgl_toolbar_set_nav_action()`.

## Headers with a close button

Apps that replace the toolbar with a custom header (close button, tabs, actions) call `window_manager_set_header()` after they created it, for the maximize button, the page buttons and to move the window (ADR 0047).
They must make every group of the header reachable with the arrow keys:

- A plain button ignores left and right. Put the close button in its own container with `lvgl_grid_navigation_add()`, next to the tabs and the actions, which are grid navigation groups too. Moving past the edge of a group moves the focus to the previous or next group.
- Call `lvgl_grid_navigation_focus_without_touch(container, closeButton)` after that. Without a touchscreen the close button is selected when the app starts, as `window_manager_toolbar_create()` does, so the user doesn't have to move the focus there first.
- Cards and other content that don't take input but are taller than the display (e.g. the usage cards of System Info) must be focusable (clickable and click-focusable, in a grid navigation container), so the keys can scroll to them on small displays.
- The focus group only holds the content of the shown tab: remove the containers of hidden tabs from the group.

## Theming (LSS)

See ADR 0009. Apps use the theme's values and never hard-code properties that the theme defines, such as colors and paddings.

Surfaces are neutral tones with the hue of the primary color (ADR 0032): new surface roles use `neutral-tone($colorPrimary, @tint-neutral, if($isDark, <grey>, <grey>))`, not a fixed color or a `mix()` with the primary color. Accent roles use `palette-tone(<seed>, if($isDark, <tone>, <tone>))` with the Material 3 tones. Keep the order of the tones: cards are lighter than the background (the low container tone) in both modes.
In code, use `lv_theme_get_color_primary()` and `lv_theme_get_color_secondary()` for accents: they return these tones for the current mode. The colors of `lvgl_theme_get_settings()` are the seed colors, which don't have enough contrast for text or icons.
LSS calls C functions declared with `@function <name>: "<C prototype>";` (e.g. `neutral-tone`, `source/theme_tone.c`). They run when the theme loads.

The themes in `Modules/lvgl-module/source/themes/lv_theme_material*.c/.h` are generated: never edit them directly. They're compiled from the LVGL Style Sheets in `Modules/lvgl-module/themes/*.lss` by the LSS tool, a git submodule at `Modules/lvgl-module/lss/` (see its `README.md` for the syntax).

- Styles are defined once and attached to widget types with `apply(<widget>) { <style>: <state/part>; }` rules. Custom widget classes of `lvgl-module` (e.g. `lvgl_card_class`) are declared with `@widget <name>: <class>;`.
- Change `material.lss` and `material_mono.lss` together, then regenerate (requires `pip install lark`):

```bash
cd Modules/lvgl-module
python lss/compile.py themes/material.lss --output source/themes
python lss/compile.py themes/material_mono.lss --output source/themes
```
