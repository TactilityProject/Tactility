# License: Apache License v2
"""The Flet import check and the colors of material.lss, shared by the windows of the tools."""

import importlib.util
import sys

FLET_INSTALL_HINT = f'Install it for that Python with:  {sys.executable} -m pip install "flet[desktop]>=1.0"'

try:
    import flet as ft
except ImportError as _error:
    raise SystemExit(f"Flet can't be imported by {sys.executable}: {_error}\n{FLET_INSTALL_HINT}") from None

if int(str(getattr(ft, "__version__", "0")).split(".")[0] or 0) < 1:
    raise SystemExit(f"Flet 1.0 or newer is needed, found {getattr(ft, '__version__', '?')}.\n{FLET_INSTALL_HINT}")

if importlib.util.find_spec("flet_desktop") is None:
    raise SystemExit(f"Flet's desktop client is missing for {sys.executable}.\n{FLET_INSTALL_HINT}")

# Colors of Modules/lvgl-module/themes/material.lss (seed colors #00bbff, #ee81c3, #EF6C00),
# resolved for its light and dark variants.
MATERIAL_LIGHT = ft.ColorScheme(
    primary="#00BBFF", on_primary="#FFFFFF",
    primary_container="#BFEEFF", on_primary_container="#007099",
    secondary="#EE81C3", on_secondary="#FFFFFF",
    secondary_container="#FBDFF0", on_secondary_container="#8F4D75",
    error="#EF6C00", on_error="#FFFFFF",
    surface="#F0F7FA", on_surface="#1B2225", on_surface_variant="#415056",
    outline="#6D7C82", outline_variant="#B6C5CA",
    surface_container_lowest="#F5FCFF", surface_container_low="#E9F1F3",
    surface_container="#E4ECEF", surface_container_high="#DFE6E9",
    surface_container_highest="#D9E0E3",
)
MATERIAL_DARK = ft.ColorScheme(
    primary="#73DAFF", on_primary="#005E80",
    primary_container="#0083B3", on_primary_container="#CCF1FF",
    secondary="#F6BADE", on_secondary="#774061",
    secondary_container="#A75A89", on_secondary_container="#FCE6F3",
    error="#F6AE73", on_error="#783600",
    surface="#1A1B22", on_surface="#D9E0E3", on_surface_variant="#B6C5CA",
    outline="#86959A", outline_variant="#415056",
    surface_container_lowest="#15161C", surface_container_low="#21222B",
    surface_container="#282931", surface_container_high="#33343C",
    surface_container_highest="#3E3F47",
)

APPEARANCE_MODES = {
    "System": ft.ThemeMode.SYSTEM,
    "Dark": ft.ThemeMode.DARK,
    "Light": ft.ThemeMode.LIGHT,
}


def apply_theme(page: ft.Page, mode: ft.ThemeMode) -> None:
    """Sets the material.lss themes and the appearance. The caller updates the page."""
    page.theme = ft.Theme(color_scheme=MATERIAL_LIGHT, visual_density=ft.VisualDensity.COMPACT)
    page.dark_theme = ft.Theme(color_scheme=MATERIAL_DARK, visual_density=ft.VisualDensity.COMPACT)
    set_appearance(page, mode)
    page.on_platform_brightness_change = lambda _e: (set_appearance(page, page.theme_mode), page.update())


def set_appearance(page: ft.Page, mode: ft.ThemeMode) -> None:
    """The title bar is drawn by the OS: it gets the brightness of the theme."""
    page.theme_mode = mode
    if mode == ft.ThemeMode.DARK:
        page.window.brightness = ft.Brightness.DARK
    elif mode == ft.ThemeMode.LIGHT:
        page.window.brightness = ft.Brightness.LIGHT
    else:
        page.window.brightness = page.platform_brightness or ft.Brightness.LIGHT
