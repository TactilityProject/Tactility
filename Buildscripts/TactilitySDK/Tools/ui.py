#!/usr/bin/env python3
"""Tactility Dev Console — a Flet desktop version of the SDK's `tt ui` dashboard.

Pick an app, choose a target, and run build / install / run / clean with live colored
output. All of the actual work is delegated to the repo's own tt.py, so SDK selection,
downloads and version checks behave exactly like the command line.
"""

from __future__ import annotations

import asyncio
import codecs
import io
import json
import os
import posixpath
import queue
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path

from _flet_theme import APPEARANCE_MODES, apply_theme, ft, set_appearance

HERE = Path(__file__).resolve().parent

# Keep console-subsystem children (PowerShell, python, taskkill, ...) from opening a console
# window when the GUI itself runs under pythonw.exe.
CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0x08000000) if os.name == "nt" else 0
CREATE_NEW_PROCESS_GROUP = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0) if os.name == "nt" else 0


def tool_python() -> str:
    """The interpreter to run tt.py with.

    When the GUI runs under pythonw.exe, sys.executable is pythonw.exe: a GUI-subsystem
    binary whose stdio doesn't work, so tt.py failed instantly and silently. Use its
    console sibling instead; the GUI itself stays windowless.
    """
    executable = Path(sys.executable)
    if os.name == "nt" and executable.name.lower() == "pythonw.exe":
        console = executable.with_name("python.exe")
        if console.is_file():
            return str(console)
    return sys.executable

ARCH_OPTIONS = {
    "All manifest platforms": "auto",
    "ESP32": "esp32",
    "ESP32-P4": "esp32p4",
    "ESP32-S3": "esp32s3",
    "ESP32-S31": "esp32s31",
    "Linux (x86_64)": "linux-x86_64",
    "Linux (arm64)": "linux-aarch64",
    "macOS (arm64)": "macos-arm64",
}
ARCH_VALUES = {value: label for label, value in ARCH_OPTIONS.items()}

ACTION_LABELS = {
    "build": "Build",
    "install": "Install",
    "run": "Run",
    "bir": "Build + Install + Run",
    "brrr": "BRRR",
    "uninstall": "Uninstall",
    "clean": "Clean",
}

# The consoles stay dark in both appearances, with the dark material.lss surface and text colors.
CONSOLE_BG = "#15161C"
CONSOLE_FG = "#D9E0E3"
CONSOLE_DIM = "#6B7280"
CONSOLE_ERROR = "#F6AE73"
CONSOLE_WARNING = "#FCC419"
CONSOLE_PALETTE = {
    "black": "#6b7280",
    "red": "#ff6b6b",
    "green": "#51cf66",
    "yellow": "#fcc419",
    "blue": "#4dabf7",
    "magenta": "#da77f2",
    "cyan": "#22b8cf",
    "white": "#e6e6ea",
    "gray": "#adb5bd",
}

ANSI_TO_NAME = {
    30: "black", 31: "red", 32: "green", 33: "yellow",
    34: "blue", 35: "magenta", 36: "cyan", 37: "white",
    90: "gray", 91: "red", 92: "green", 93: "yellow",
    94: "blue", 95: "magenta", 96: "cyan", 97: "white",
}

CSI_RE = re.compile(r"\x1b\[([0-9;?]*)([A-Za-z])")
OSC_RE = re.compile(r"\x1b\][^\x07]*\x07")


# ---------------------------------------------------------------------------
# Repo / manifests
# ---------------------------------------------------------------------------
def find_repo() -> Path | None:
    """Find the checkout root from the cwd or this file (works from Tools/ and from Apps/*)."""
    for start in (Path.cwd().resolve(), Path(__file__).resolve().parent):
        for path in (start, *start.parents):
            if (path / "tt.py").is_file() and (path / "Apps").is_dir():
                return path
    return None


def read_properties(path: Path) -> dict[str, str]:
    properties: dict[str, str] = {}
    try:
        with open(path, encoding="utf-8") as file:
            for line in file:
                stripped = line.strip()
                if not stripped or stripped.startswith("#") or "=" not in line:
                    continue
                key, _, value = line.partition("=")
                properties[key.strip()] = value.strip()
    except OSError:
        pass
    return properties


@dataclass
class AppEntry:
    folder: str
    path: Path
    name: str
    app_id: str
    version: str
    sdk: str
    platforms: list[str]


def scan_apps(repo: Path) -> list[AppEntry]:
    apps: list[AppEntry] = []
    apps_root = repo / "Apps"
    if not apps_root.is_dir():
        return apps
    for path in sorted(apps_root.iterdir(), key=lambda p: p.name.lower()):
        manifest = path / "manifest.properties"
        if not path.is_dir() or not manifest.is_file():
            continue
        props = read_properties(manifest)
        apps.append(AppEntry(
            folder=path.name,
            path=path.resolve(),
            name=props.get("app.0.name") or props.get("name") or path.name,
            app_id=props.get("id") or props.get("app.0.id") or "",
            version=props.get("version.name") or "",
            # Without target.sdk, tt chose the SDK from tactility.properties of the project
            sdk=props.get("target.sdk") or os.environ.get("TACTILITY_SDK_VERSION", ""),
            platforms=[p.strip() for p in props.get("target.platforms", "").split(",") if p.strip()],
        ))
    return apps


FALLBACK_DESCRIPTIONS = {
    "help": "List tt commands",
    "app": "Build, install, run and clean apps",
    "automatron": "Run UI tests on the device",
    "host": "Show or store the device host name",
    "icon-studio": "Create app svg icons",
    "push": "Copy a file or folder to the device",
    "pull": "Copy a file or folder from the device",
    "remote": "Run the remote viewer",
    "screenshot": "Capture the device screen",
    "shell": "Open an interactive serial shell",
    "simulator": "Run the desktop simulator",
    "ui": "Open the Textual dashboard (needs a terminal)",
    "update-sdk": "Update the installed SDK",
    "update-self": "Update tt itself",
}


def sdk_tools_directory(version: str) -> Path | None:
    if not version:
        return None
    local = os.environ.get("TACTILITY_SDK_PATH")
    base = (Path(local) if local else Path.home() / ".tactility") / "sdk"
    tools = base / version / "tools"
    return tools if tools.is_dir() else None


def discover_commands(tools: Path | None) -> list[str]:
    """Mirror tt.py's command discovery: every tools/*.py except _private ones."""
    names: list[str] = []
    if tools is not None:
        names = sorted(path.stem for path in tools.glob("*.py") if not path.stem.startswith("_"))
    if not names:
        names = list(FALLBACK_DESCRIPTIONS)
    if "help" not in names:
        names.insert(0, "help")
    return names


def command_description(tools: Path | None, name: str) -> str:
    if tools is not None:
        path = tools / f"{name}.py"
        try:
            text = path.read_text(encoding="utf-8", errors="replace")[:4000]
        except OSError:
            text = ""
        match = re.search(r'(?:^|\n)\s*"""(.+?)"""', text, re.S)
        if match:
            first = next((line.strip() for line in match.group(1).splitlines() if line.strip()), "")
            if first:
                return first
    return FALLBACK_DESCRIPTIONS.get(name, "")


def read_host(repo: Path) -> str:
    try:
        return (repo / ".tactility" / "device_host").read_text(encoding="utf-8").strip()
    except OSError:
        return ""


def write_host(repo: Path, host: str) -> None:
    path = repo / ".tactility" / "device_host"
    try:
        if host:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(host, encoding="utf-8")
        elif path.exists():
            path.unlink()
    except OSError:
        pass


def load_device_profiles(repo: Path) -> list[dict[str, str]]:
    """The saved devices (name + host) for this checkout, from .tactility/devices.json."""
    path = repo / ".tactility" / "devices.json"
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return []
    entries = data.get("devices") if isinstance(data, dict) else data
    if not isinstance(entries, list):
        return []
    profiles: list[dict[str, str]] = []
    for entry in entries:
        if not isinstance(entry, dict):
            continue
        name = str(entry.get("name", "")).strip()
        host = str(entry.get("host", "")).strip()
        if name and host:
            profiles.append({"name": name, "host": host})
    return profiles


def save_device_profiles(repo: Path, profiles: list[dict[str, str]]) -> bool:
    path = repo / ".tactility" / "devices.json"
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        temporary = path.with_suffix(".tmp")
        temporary.write_text(json.dumps({"devices": profiles}, indent=2), encoding="utf-8")
        temporary.replace(path)
        return True
    except OSError:
        return False


def _idf_environment_ready() -> bool:
    """True when the active environment can actually import idf.py's dependencies."""
    if not (os.environ.get("IDF_PATH") and os.environ.get("VIRTUAL_ENV")):
        return False
    python = shutil.which("python") or shutil.which("python3")
    if python is None:
        return False
    try:
        result = subprocess.run([python, "-c", "import esp_idf_monitor"],
                                capture_output=True, timeout=20, creationflags=CREATE_NO_WINDOW)
    except (OSError, subprocess.SubprocessError):
        return False
    return result.returncode == 0


def load_espressif_environment(export_script: str = "", force: bool = False) -> tuple[bool, str]:
    """Load ESP-IDF's environment, including its Python virtual environment.

    Windows can auto-detect the PowerShell profile. Everywhere else, point the GUI at the
    ESP-IDF export script (e.g. ~/esp/esp-idf/export.sh); it is sourced in a shell and the
    resulting environment is applied to this process, so DevConsole can be launched from a
    desktop icon instead of an already-sourced terminal.
    """
    if _idf_environment_ready() and not force:
        version = os.environ.get("IDF_VERSION", "")
        return True, f"ESP-IDF {version} ({os.environ['IDF_PATH']})".replace("  ", " ")

    cleaned = export_script.strip().strip('"').strip("'")
    script = Path(cleaned).expanduser() if cleaned else None
    if script is not None and not script.is_file():
        return False, f"ESP-IDF export script not found: {script}"

    if script is not None:
        if os.name == "nt":
            if script.suffix.lower() != ".ps1" and script.suffix.lower() not in (".bat", ".cmd"):
                return False, "On Windows, choose an export.ps1, export.bat or export.cmd"
            if script.suffix.lower() == ".ps1":
                return _load_windows_powershell(script)
            return _load_windows_batch(script)
        return _load_posix_shell(script)

    if os.name != "nt":
        return False, ("ESP-IDF is not active — point the ESP-IDF field at its export.sh "
                       "(for example ~/esp/esp-idf/export.sh) and press Apply")

    tools_directory = Path(r"C:\Espressif\tools")
    profiles = sorted(tools_directory.glob("Microsoft.v*.PowerShell_profile.ps1"))
    if not profiles:
        return False, r"ESP-IDF environment profile not found under C:\Espressif\tools"
    return _load_windows_powershell(profiles[-1])


def _apply_environment(payload: dict, source: str) -> tuple[bool, str]:
    for key, value in payload.items():
        if isinstance(value, str):
            os.environ[str(key)] = value

    venv = os.environ.get("IDF_PYTHON_ENV_PATH")
    if venv:
        os.environ["VIRTUAL_ENV"] = venv
    if venv:
        if os.name == "nt":
            scripts = str(Path(venv) / "Scripts")
        else:
            scripts = str(Path(venv) / "bin")
        if scripts not in os.environ.get("PATH", "").split(os.pathsep):
            os.environ["PATH"] = scripts + os.pathsep + os.environ.get("PATH", "")

    if not os.environ.get("IDF_PATH"):
        return False, f"{source} ran but IDF_PATH was not set"
    version = os.environ.get("IDF_VERSION", "")
    if not _idf_environment_ready():
        return False, f"{source} loaded, but its Python environment cannot import esp_idf_monitor"
    return True, f"ESP-IDF {version} loaded from {source}".replace("  ", " ")


def _load_posix_shell(script: Path) -> tuple[bool, str]:
    bash = shutil.which("bash") or "/bin/bash"
    try:
        result = subprocess.run(
            [bash, "-c", 'source "$1" >/dev/null 2>&1 && env', "bash", str(script)],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=120,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        return False, f"Failed to source {script.name}: {exc}"

    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        return False, f"Failed to source {script.name}" + (f": {detail}" if detail else "")

    payload: dict[str, str] = {}
    for line in result.stdout.splitlines():
        key, separator, value = line.partition("=")
        if not separator or not key or key.startswith(("_=", "SHLVL=", "PWD=", "OLDPWD=")):
            continue
        payload[key] = value
    return _apply_environment(payload, script.name)


def _load_windows_powershell(script: Path) -> tuple[bool, str]:
    profile_literal = str(script).replace("'", "''")
    command = (
        f". '{profile_literal}' *> $null; "
        "[System.Environment]::GetEnvironmentVariables() | ConvertTo-Json -Compress"
    )
    try:
        result = subprocess.run(
            ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", command],
            capture_output=True,
            text=True,
            timeout=120,
            creationflags=CREATE_NO_WINDOW,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        return False, f"Failed to load the ESP-IDF environment: {exc}"

    payload = None
    for line in reversed(result.stdout.splitlines()):
        stripped = line.strip()
        if stripped.startswith("{") and stripped.endswith("}"):
            try:
                payload = json.loads(stripped)
                break
            except ValueError:
                continue
    if not isinstance(payload, dict):
        return False, f"{script.name} ran but its environment could not be read"
    return _apply_environment(payload, script.name)


def _load_windows_batch(script: Path) -> tuple[bool, str]:
    try:
        result = subprocess.run(
            f'call "{script}" >nul && set',
            shell=True,
            capture_output=True,
            text=True,
            timeout=120,
            creationflags=CREATE_NO_WINDOW,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        return False, f"Failed to run {script.name}: {exc}"

    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        return False, f"Failed to run {script.name}" + (f": {detail}" if detail else "")

    payload: dict[str, str] = {}
    for line in result.stdout.splitlines():
        key, separator, value = line.partition("=")
        if not separator or not key or key.startswith("="):
            continue
        payload[key] = value
    return _apply_environment(payload, script.name)


# ---------------------------------------------------------------------------
# ANSI -> (text, tags)
# ---------------------------------------------------------------------------
def _tags(foreground: str | None, bold: bool) -> tuple[str, ...]:
    tags: list[str] = []
    if foreground:
        tags.append(f"fg_{foreground}")
    if bold:
        tags.append("bold")
    return tuple(tags)


def parse_ansi(text: str) -> list[tuple[str, tuple[str, ...]]]:
    text = OSC_RE.sub("", text)
    parts: list[tuple[str, tuple[str, ...]]] = []
    foreground: str | None = None
    bold = False
    position = 0
    for match in CSI_RE.finditer(text):
        if match.start() > position:
            parts.append((text[position:match.start()], _tags(foreground, bold)))
        if match.group(2) == "m":
            raw = match.group(1).lstrip("?")
            codes = [int(code) if code else 0 for code in raw.split(";")] if raw else [0]
            for code in codes:
                if code == 0:
                    foreground, bold = None, False
                elif code == 1:
                    bold = True
                elif code == 22:
                    bold = False
                elif code == 39:
                    foreground = None
                elif code in ANSI_TO_NAME:
                    foreground = ANSI_TO_NAME[code]
        position = match.end()
    if position < len(text):
        parts.append((text[position:], _tags(foreground, bold)))
    return parts or [("", ())]


def clean_line(raw: str) -> str:
    """Collapse the carriage-return progress tricks into the final visible line."""
    raw = raw.rstrip("\n")
    segments = [segment for segment in raw.split("\r") if segment.strip()]
    return segments[-1].rstrip() if segments else ""


TOKEN_RE = re.compile(r"\"([^\"]*)\"|'([^']*)'|(\S+)")


def split_command(text: str) -> list[str]:
    """Split a command line while keeping quoted paths together (Windows-safe)."""
    tokens: list[str] = []
    for match in TOKEN_RE.finditer(text):
        tokens.append(next(group for group in match.groups() if group is not None))
    return tokens


def shell_quote(value: str) -> str:
    """Quote a device path for the remote shell (which understands double quotes)."""
    if any(character in value for character in " \t\"'\\"):
        return '"' + value.replace('"', '\\"') + '"'
    return value


def human_size(size: int | None) -> str:
    if size is None:
        return ""
    value = float(size)
    for unit in ("B", "KB", "MB", "GB"):
        if value < 1024 or unit == "GB":
            return f"{value:.0f} {unit}" if unit == "B" else f"{value:.1f} {unit}"
        value /= 1024
    return f"{size} B"


def parse_ls_long(output: str) -> list[tuple[str, bool, int | None]]:
    """Parse the device's `ls -l`: directories end in '/', files are '<padded name> <size>'."""
    entries: list[tuple[str, bool, int | None]] = []
    for raw in output.replace("\r\n", "\n").replace("\r", "\n").splitlines():
        line = CSI_RE.sub("", raw).rstrip()
        if not line.strip():
            continue
        if line.endswith("/"):
            entries.append((line[:-1], True, None))
            continue
        name, separator, size_text = line.rpartition(" ")
        if separator and size_text.isdigit():
            entries.append((name.rstrip(), False, int(size_text)))
    return entries



def png_size(data: bytes) -> tuple[int, int] | None:
    if data[:8] == b"\x89PNG\r\n\x1a\n" and data[12:16] == b"IHDR":
        return int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")
    return None


def read_app_icon(app: AppEntry) -> str | None:
    """The app's colour icon (icon.svg next to its manifest), as SVG text."""
    try:
        return (app.path / "icon.svg").read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError):
        return None


def app_avatar(app: AppEntry, icon: str | None, size: int) -> ft.Control:
    letter = ft.CircleAvatar(content=ft.Text(app.name[:1].upper()), radius=size / 2)
    if icon is None:
        return letter
    return ft.Container(
        width=size, height=size, border_radius=size // 4, clip_behavior=ft.ClipBehavior.ANTI_ALIAS,
        content=ft.Image(src=icon, width=size, height=size, fit=ft.BoxFit.CONTAIN, error_content=letter))


def mono_font() -> str:
    if sys.platform == "darwin":
        return "Menlo"
    if os.name == "nt":
        return "Consolas"
    return "DejaVu Sans Mono"


# ---------------------------------------------------------------------------
# Console widget
# ---------------------------------------------------------------------------
def _span_style(tags: tuple[str, ...]) -> ft.TextStyle | None:
    color = None
    weight = None
    for tag in tags:
        if tag.startswith("fg_"):
            color = CONSOLE_PALETTE.get(tag[3:], color)
        elif tag == "dim":
            color = CONSOLE_DIM
        elif tag == "error":
            color = CONSOLE_ERROR
        elif tag == "warn":
            color = CONSOLE_WARNING
        elif tag == "bold":
            weight = ft.FontWeight.BOLD
    if color is None and weight is None:
        return None
    return ft.TextStyle(color=color, weight=weight)


class Console:
    MAX_LINES = 4000

    def __init__(self, family: str, size: int = 13) -> None:
        self.family = family
        self.size = size
        self.view = ft.ListView(expand=True, spacing=0, auto_scroll=True,
                                padding=ft.Padding.symmetric(horizontal=14, vertical=10))
        self.control = ft.Container(content=self.view, bgcolor=CONSOLE_BG, border_radius=12,
                                    expand=True)
        self._partial: ft.Text | None = None
        self._plain: list[str] = []

    def _new_line(self) -> ft.Text:
        text = ft.Text(spans=[], selectable=True, font_family=self.family, size=self.size,
                       color=CONSOLE_FG)
        self.view.controls.append(text)
        self._plain.append("")
        return text

    def _add(self, line: ft.Text, parts: list[tuple[str, tuple[str, ...]]]) -> None:
        for text, tags in parts:
            if text:
                line.spans.append(ft.TextSpan(text, style=_span_style(tags)))
                self._plain[-1] += text

    def _trim(self) -> None:
        if len(self.view.controls) > self.MAX_LINES:
            del self.view.controls[:1000]
            del self._plain[:1000]

    def text(self) -> str:
        return "\n".join(self._plain)

    def clear(self) -> None:
        self.view.controls.clear()
        self._plain.clear()
        self._partial = None

    def append(self, parts: list[tuple[str, tuple[str, ...]]]) -> None:
        self._partial = None
        line = self._new_line()
        self._add(line, parts)
        if not line.spans:
            line.spans.append(ft.TextSpan(" "))
        self._trim()

    def line(self, text: str, tags: tuple[str, ...] = ()) -> None:
        self.append([(text, tags)])

    def stream(self, parts: list[tuple[str, tuple[str, ...]]]) -> None:
        """Append raw output that may not end in a newline (interactive shells)."""
        for text, tags in parts:
            for index, piece in enumerate(text.split("\n")):
                if index > 0:
                    if self._partial is None:
                        self._new_line().spans.append(ft.TextSpan(" "))
                    self._partial = None
                if piece:
                    if self._partial is None:
                        self._partial = self._new_line()
                    self._add(self._partial, [(piece, tags)])
        self._trim()


# ---------------------------------------------------------------------------
# Dialogs
# ---------------------------------------------------------------------------
class DevicePathDialog:
    """Modal remote filesystem picker used by the push/pull device path fields."""

    def __init__(self, app: "DevConsole", initial: str, mode: str, on_choose) -> None:
        self.app = app
        self.mode = mode  # "file" for pull, "folder" for push
        self.on_choose = on_choose
        self.current = initial or "/sdcard"
        self.selection = ""
        self._request = 0

        self.path_field = ft.TextField(label="Path", value=self.current, dense=True, expand=True,
                                       on_submit=lambda _e: self._go())
        self.status = ft.Text("", size=12, color=ft.Colors.ON_SURFACE_VARIANT)
        self.entries = ft.ListView(spacing=0, height=340)
        actions = [ft.TextButton("Cancel", on_click=lambda _e: self._cancel())]
        if mode == "folder":
            actions.append(ft.OutlinedButton("Use this folder", on_click=lambda _e: self._use_folder()))
        actions.append(ft.FilledButton("Select", on_click=lambda _e: self._select_and_close()))
        self.dialog = ft.AlertDialog(
            title=ft.Text("Select device path"),
            content=ft.Container(width=560, content=ft.Column([
                ft.Row([
                    self.path_field,
                    ft.IconButton(ft.Icons.ARROW_FORWARD, tooltip="Go", on_click=lambda _e: self._go()),
                    ft.IconButton(ft.Icons.ARROW_UPWARD, tooltip="Up", on_click=lambda _e: self._up()),
                ]),
                self.status,
                ft.Container(content=self.entries, bgcolor=ft.Colors.SURFACE_CONTAINER_HIGH,
                             border_radius=8),
            ], tight=True, spacing=8)),
            actions=actions,
        )
        app.page.show_dialog(self.dialog)
        app.page.run_task(self._load, self.current)

    def _set_status(self, text: str, error: bool = False) -> None:
        self.status.value = text
        self.status.color = ft.Colors.ERROR if error else ft.Colors.ON_SURFACE_VARIANT

    async def _load(self, path: str) -> None:
        path = self.app._normalize_remote(path)
        self._request += 1
        request = self._request
        self.path_field.value = path
        self.current = path
        self.selection = ""
        self.entries.controls.clear()
        self._set_status("Loading…")
        self.dialog.update()

        try:
            result = await asyncio.to_thread(self.app._remote_run, f"ls -l {shell_quote(path)}",
                                             self.app._device_host_arguments())
        except (OSError, subprocess.SubprocessError) as exc:
            result = exc
        if request != self._request or not self.dialog.open:
            return
        if isinstance(result, Exception):
            self._set_status(f"Could not list {path}: {result}", error=True)
            self.dialog.update()
            return

        if result.returncode != 0:
            # A file path is a common starting point (e.g. the current pull path): list its folder.
            parent = posixpath.dirname(path.rstrip("/")) or "/"
            if parent != path:
                await self._load(parent)
                return
            self._set_status((result.stdout or "Cannot read directory").strip(), error=True)
            self.dialog.update()
            return

        entries = parse_ls_long(result.stdout)
        entries.sort(key=lambda entry: (not entry[1], entry[0].casefold()))
        if not entries:
            self.entries.controls.append(ft.ListTile(title=ft.Text("Empty directory"), dense=True,
                                                     disabled=True))
        for name, is_directory, size in entries:
            child_path = posixpath.join(path.rstrip("/") or "/", name)
            self.entries.controls.append(ft.ListTile(
                leading=ft.Icon(ft.Icons.FOLDER if is_directory else ft.Icons.INSERT_DRIVE_FILE_OUTLINED,
                                color=ft.Colors.PRIMARY if is_directory else ft.Colors.ON_SURFACE_VARIANT),
                title=ft.Text(name),
                trailing=ft.Text(human_size(size), size=12, color=ft.Colors.ON_SURFACE_VARIANT),
                dense=True,
                selected_tile_color=ft.Colors.SECONDARY_CONTAINER,
                data=child_path,
                on_click=(lambda _e, p=child_path: self.app.page.run_task(self._load, p)) if is_directory
                else (lambda e, p=child_path: self._select(p, e.control)),
            ))
        self._set_status(f"{len(entries)} entr{'y' if len(entries) == 1 else 'ies'}")
        self.dialog.update()

    def _go(self) -> None:
        self.app.page.run_task(self._load, self.path_field.value or "/")

    def _up(self) -> None:
        parent = posixpath.dirname(self.current.rstrip("/")) or "/"
        self.app.page.run_task(self._load, parent)

    def _select(self, path: str, tile: ft.ListTile) -> None:
        self.selection = path
        for control in self.entries.controls:
            if isinstance(control, ft.ListTile):
                control.selected = control is tile
        self._set_status(f"Selected: {path}")
        self.dialog.update()

    def _select_and_close(self) -> None:
        if not self.selection:
            self._set_status("Click a file first, or use this folder.", error=True)
            self.dialog.update()
            return
        self._choose(self.selection)

    def _use_folder(self) -> None:
        self._choose(self.current.rstrip("/") + "/")

    def _choose(self, path: str) -> None:
        self.app.page.pop_dialog()
        self.on_choose(path)

    def _cancel(self) -> None:
        self.app.page.pop_dialog()


class DevicesDialog:
    """Manage the saved device hosts (name + address) for this checkout."""

    def __init__(self, app: "DevConsole", profiles: list[dict[str, str]], on_change) -> None:
        self.app = app
        self.profiles = profiles
        self.on_change = on_change
        self.editing: dict[str, str] | None = None

        self.list = ft.Column(spacing=6, height=230, scroll=ft.ScrollMode.AUTO)
        self.name_entry = ft.TextField(label="Name", hint_text="e.g. Tab5", dense=True, autofocus=True,
                                       on_submit=lambda _e: self._submit())
        self.host_entry = ft.TextField(label="Host", hint_text="e.g. 192.168.1.50", dense=True,
                                       value=app._host(), on_submit=lambda _e: self._submit())
        self.status = ft.Text("", size=12, color=ft.Colors.ON_SURFACE_VARIANT)
        self.submit_button = ft.FilledButton("Add device", on_click=lambda _e: self._submit())
        self.cancel_button = ft.TextButton("Cancel", visible=False, on_click=lambda _e: self._clear_form())
        self.dialog = ft.AlertDialog(
            title=ft.Text("Devices"),
            content=ft.Container(width=480, content=ft.Column([
                ft.Text("Saved hosts for this checkout", size=12, color=ft.Colors.ON_SURFACE_VARIANT),
                self.list,
                ft.Divider(height=1),
                self.name_entry,
                self.host_entry,
                self.status,
                ft.Row([self.submit_button, self.cancel_button]),
            ], tight=True, spacing=10)),
            actions=[ft.TextButton("Close", on_click=lambda _e: self._close())],
        )
        self._refresh_list()
        app.page.show_dialog(self.dialog)

    def _refresh_list(self) -> None:
        self.list.controls.clear()
        if not self.profiles:
            self.list.controls.append(ft.Text("No devices saved yet. Add one below.",
                                              color=ft.Colors.ON_SURFACE_VARIANT))
            return
        current = self.app._host()
        for profile in self.profiles:
            suffix = "  ·  current" if profile["host"] == current else ""
            self.list.controls.append(ft.Container(
                bgcolor=ft.Colors.SURFACE_CONTAINER_HIGH,
                border_radius=8,
                padding=ft.Padding.only(left=12, right=4, top=6, bottom=6),
                content=ft.Row([
                    ft.Column([
                        ft.Text(profile["name"] + suffix, weight=ft.FontWeight.W_600),
                        ft.Text(profile["host"], size=12, color=ft.Colors.ON_SURFACE_VARIANT),
                    ], spacing=0, expand=True),
                    ft.TextButton("Use", on_click=lambda _e, item=profile: self._use(item)),
                    ft.TextButton("Edit", on_click=lambda _e, item=profile: self._edit(item)),
                    ft.TextButton("Remove", style=ft.ButtonStyle(color=ft.Colors.ERROR),
                                  on_click=lambda _e, item=profile: self._remove(item)),
                ]),
            ))

    def _status(self, text: str, error: bool = False) -> None:
        self.status.value = text
        self.status.color = ft.Colors.ERROR if error else ft.Colors.ON_SURFACE_VARIANT

    def _use(self, profile: dict[str, str]) -> None:
        self.app._set_device(profile)
        self._close()

    def _edit(self, profile: dict[str, str]) -> None:
        self.editing = profile
        self.name_entry.value = profile["name"]
        self.host_entry.value = profile["host"]
        self.submit_button.content = "Save"
        self.cancel_button.visible = True
        self._status("")
        self.dialog.update()

    def _clear_form(self, update: bool = True) -> None:
        self.editing = None
        self.name_entry.value = ""
        self.host_entry.value = self.app._host()
        self.submit_button.content = "Add device"
        self.cancel_button.visible = False
        self._status("")
        if update:
            self.dialog.update()

    def _submit(self) -> None:
        name = (self.name_entry.value or "").strip()
        host = (self.host_entry.value or "").strip()
        if not host:
            self._status("Enter a host or IP address.", error=True)
            self.dialog.update()
            return
        if not name:
            name = host
        updated = [dict(profile) for profile in self.profiles]
        if self.editing is not None:
            index = next((i for i, profile in enumerate(self.profiles)
                          if profile is self.editing), None)
            if index is None:
                self._status("That device is no longer in the list.", error=True)
                self.dialog.update()
                return
        else:
            index = None
        duplicate = next((profile for i, profile in enumerate(updated)
                          if profile["host"] == host and i != index), None)
        if duplicate is not None:
            self._status(f"That host is already saved as {duplicate['name']}.", error=True)
            self.dialog.update()
            return
        entry = {"name": name, "host": host}
        if index is None:
            updated.append(entry)
        else:
            updated[index] = entry
        if not save_device_profiles(self.app.repo, updated):
            self._status("Could not save .tactility/devices.json.", error=True)
            self.dialog.update()
            return
        self.profiles[:] = updated
        self.on_change(self.profiles)
        self._clear_form(update=False)
        self._refresh_list()
        self._status(f"Saved {name} ({host}).")
        self.dialog.update()

    def _remove(self, profile: dict[str, str]) -> None:
        self.app._confirm("Remove device", f"Remove {profile['name']} ({profile['host']})?",
                          lambda: self._remove_confirmed(profile))

    def _remove_confirmed(self, profile: dict[str, str]) -> None:
        # Keep the retained profile objects: self.editing may point at one of them.
        updated = [item for item in self.profiles if item is not profile]
        if not save_device_profiles(self.app.repo, updated):
            self._status("Could not save .tactility/devices.json.", error=True)
            self.dialog.update()
            return
        self.profiles[:] = updated
        self.on_change(self.profiles)
        if self.editing is profile:
            self._clear_form(update=False)
        self._refresh_list()
        self._status(f"Removed {profile['name']}.")
        self.dialog.update()

    def _close(self) -> None:
        self.app.page.pop_dialog()


# ---------------------------------------------------------------------------
# GUI
# ---------------------------------------------------------------------------
PAGE_BUILD, PAGE_TOOLS, PAGE_SHELL, PAGE_FILES, PAGE_SETTINGS = range(5)
APPS_SCAN_INTERVAL = 5.0  # seconds between checks of Apps/ for added, removed or renamed apps


class DevConsole:
    def __init__(self, page: ft.Page, repo: Path) -> None:
        self.page = page
        self.repo = repo
        self.tt_py = repo / "tt.py"
        self.settings_file = repo / ".tactility" / "gui.json"
        self.settings = self._load_settings()
        self.toolchain_ok, self.toolchain_message = load_espressif_environment(
            str(self.settings.get("idf_export", "")))

        self.apps = scan_apps(repo)
        self.device_profiles = load_device_profiles(repo)
        self.selected_app: AppEntry | None = None
        self._app_tiles: list[tuple[AppEntry, ft.ListTile]] = []
        self._app_icons: dict[str, str | None] = {}
        self._action_buttons: list[ft.Control] = []
        self._queue: queue.Queue = queue.Queue()
        self._process: subprocess.Popen | None = None
        self._lock = threading.Lock()
        self._running = False
        self._launchers: dict[str, subprocess.Popen] = {}
        self._launcher_chips: dict[str, ft.Chip] = {}
        self._launcher_labels: dict[str, str] = {}
        self._pending_launches: set[str] = set()
        self._closing = False
        self._closed = False
        self._current_action = ""
        self._started_at = 0.0
        self._timers: dict[str, threading.Timer] = {}
        self._screenshot_target = ""
        self._screenshot_file: Path | None = None
        self._shell_process: subprocess.Popen | None = None
        self.remote_path = "/sdcard"
        self._files_loading = False
        self._files_ready = False
        self._files_root_detected = False
        self._files_generation = 0
        self._file_rows: list[tuple[str, bool, int | None, ft.ListTile]] = []
        self._remote_selected = ""
        self._refresh_files_after_job = False
        self._uninstall_value = ""
        self._device_menu_map: dict[str, dict[str, str]] = {}
        self.mono = mono_font()

        self.file_picker = ft.FilePicker()
        self.clipboard = ft.Clipboard()

        self._setup_page()
        self._build_ui()
        self._restore_selection()
        self._welcome()
        self.page.update()
        self.page.run_task(self._poll_loop)
        self.page.run_task(self._watch_apps_loop)
        self.page.run_task(self._scroll_to_selected)

    # ---- window ----
    def _setup_page(self) -> None:
        page = self.page
        page.title = "Tactility Dev Console"
        apply_theme(page, APPEARANCE_MODES.get(str(self.settings.get("appearance")), ft.ThemeMode.DARK))
        page.padding = 0
        page.spacing = 0
        page.bgcolor = ft.Colors.SURFACE
        width, height, left, top = self._initial_geometry()
        page.window.width = width
        page.window.height = height
        if left is not None and top is not None:
            page.window.left = left
            page.window.top = top
        page.window.min_width = 1060
        page.window.min_height = 680
        page.window.prevent_close = True
        page.window.on_event = self._on_window_event
        page.on_keyboard_event = self._on_key

    def _on_key(self, event: ft.KeyboardEvent) -> None:
        if event.key == "F5":
            self._run("build")
        elif event.key == "F6":
            self._run("bir")
        elif event.key == "F9":
            self._run("clean")
        elif event.key == "Escape":
            self._stop()

    def _on_window_event(self, event: ft.WindowEvent) -> None:
        if event.type == ft.WindowEventType.CLOSE:
            self._request_close()

    # ---- layout ----
    def _build_ui(self) -> None:
        self.rail = ft.NavigationRail(
            selected_index=PAGE_BUILD,
            label_type=ft.NavigationRailLabelType.ALL,
            min_width=84,
            group_alignment=-0.9,
            bgcolor=ft.Colors.SURFACE,
            destinations=[
                ft.NavigationRailDestination(icon=ft.Icons.BUILD_OUTLINED, selected_icon=ft.Icons.BUILD,
                                             label="Build"),
                ft.NavigationRailDestination(icon=ft.Icons.HANDYMAN_OUTLINED, selected_icon=ft.Icons.HANDYMAN,
                                             label="Tools"),
                ft.NavigationRailDestination(icon=ft.Icons.TERMINAL_OUTLINED, selected_icon=ft.Icons.TERMINAL,
                                             label="Shell"),
                ft.NavigationRailDestination(icon=ft.Icons.FOLDER_OUTLINED, selected_icon=ft.Icons.FOLDER,
                                             label="Files"),
                ft.NavigationRailDestination(icon=ft.Icons.SETTINGS_OUTLINED, selected_icon=ft.Icons.SETTINGS,
                                             label="Settings"),
            ],
            trailing=ft.Container(
                padding=ft.Padding.only(top=20),
                content=ft.Column([
                    ft.IconButton(ft.Icons.DEVICES_OUTLINED, tooltip="Manage devices",
                                  on_click=lambda _e: self._manage_devices()),
                    ft.Text("Devices", size=12, color=ft.Colors.ON_SURFACE_VARIANT),
                ], spacing=0, horizontal_alignment=ft.CrossAxisAlignment.CENTER),
            ),
            on_change=lambda e: self._show_page(e.control.selected_index),
        )

        self.apps_panel = self._build_apps_panel()
        self.page_views = [
            self._build_build_page(),
            self._build_tools_page(),
            self._build_shell_page(),
            self._build_files_page(),
            self._build_settings_page(),
        ]
        for index, view in enumerate(self.page_views):
            view.visible = index == PAGE_BUILD

        self.status_label = ft.Text("Idle", size=13, color=ft.Colors.ON_SURFACE_VARIANT, expand=True,
                                    no_wrap=True, overflow=ft.TextOverflow.ELLIPSIS)
        self.progress = ft.ProgressBar(width=220, value=None, visible=False, border_radius=2,
                                       bgcolor=ft.Colors.SURFACE_CONTAINER_HIGHEST)
        self.stop_button = ft.OutlinedButton(
            "Stop", icon=ft.Icons.STOP, disabled=True, tooltip="Esc",
            style=ft.ButtonStyle(
                color={ft.ControlState.DISABLED: ft.Colors.OUTLINE, ft.ControlState.DEFAULT: ft.Colors.ERROR},
                side={ft.ControlState.DISABLED: ft.BorderSide(1, ft.Colors.OUTLINE_VARIANT),
                      ft.ControlState.DEFAULT: ft.BorderSide(1, ft.Colors.ERROR)}),
            on_click=lambda _e: self._stop())
        status_row = ft.Row([self.status_label, self.progress, self.stop_button], spacing=14,
                            vertical_alignment=ft.CrossAxisAlignment.CENTER)

        main = ft.Container(
            expand=True,
            margin=ft.Margin.all(8),
            padding=ft.Padding.only(left=20, right=20, top=16, bottom=12),
            bgcolor=ft.Colors.SURFACE_CONTAINER_LOW,
            border_radius=16,
            content=ft.Column([*self.page_views, status_row], expand=True, spacing=12),
        )
        self.page.add(ft.Row([self.rail, self.apps_panel, main], expand=True, spacing=0,
                             vertical_alignment=ft.CrossAxisAlignment.STRETCH))

    def _build_apps_panel(self) -> ft.Container:
        self.apps_count = ft.Text("", size=12, color=ft.Colors.ON_SURFACE_VARIANT)
        self.search = ft.TextField(hint_text="Filter apps", prefix_icon=ft.Icons.SEARCH, dense=True,
                                   filled=True,
                                   border=ft.OutlineInputBorder(border_radius=24,
                                                                side=ft.BorderSide(width=0)),
                                   on_change=lambda _e: self._apply_filter())
        self.app_list = ft.ListView(expand=True, spacing=2)
        return ft.Container(
            width=290,
            margin=ft.Margin.only(top=8, bottom=8),
            padding=ft.Padding.symmetric(horizontal=10, vertical=14),
            bgcolor=ft.Colors.SURFACE_CONTAINER_LOW,
            border_radius=16,
            content=ft.Column([
                ft.Column([ft.Text("Apps", size=20, weight=ft.FontWeight.W_500), self.apps_count],
                          spacing=0),
                self.search,
                self.app_list,
            ], expand=True, spacing=10),
        )

    def _build_build_page(self) -> ft.Column:
        self.title_label = ft.Text("—", size=26, weight=ft.FontWeight.W_500)
        self.subtitle_label = ft.Text("", size=13, color=ft.Colors.ON_SURFACE_VARIANT)
        self.platform_badges = ft.Row(spacing=6, wrap=True)
        self.hint_label = ft.Text("F5 build · F6 run · F9 clean · Esc stop", size=12,
                                  color=ft.Colors.ON_SURFACE_VARIANT)
        actions = ft.Row([
            self._action_button(ft.FilledButton, "Build", ft.Icons.BUILD, "build", "Build (F5)"),
            self._action_button(ft.FilledTonalButton, "Run", ft.Icons.PLAY_ARROW, "bir",
                                "Build, install and run (F6)"),
            self._action_button(ft.OutlinedButton, "Uninstall", None, "uninstall", "Uninstall from the device"),
            self._action_button(ft.TextButton, "Clean", None, "clean", "Clean (F9)"),
        ], spacing=8)
        self.title_icon = ft.Container(visible=False)
        header = ft.Row([
            self.title_icon,
            ft.Column([
                self.title_label,
                ft.Row([self.subtitle_label, self.platform_badges], spacing=10, wrap=True),
                self.hint_label,
            ], spacing=4, expand=True),
            actions,
        ], vertical_alignment=ft.CrossAxisAlignment.START)

        self.arch_menu = ft.Dropdown(
            label="Target", width=250, dense=True,
            options=[ft.DropdownOption(key=label, text=label) for label in ARCH_OPTIONS],
            value="All manifest platforms",
            on_select=lambda _e: self._save_later())
        self.device_menu = ft.Dropdown(label="Device", width=190, dense=True,
                                       options=[ft.DropdownOption(key="(custom)")], value="(custom)",
                                       on_select=self._device_selected)
        self.host_entry = ft.TextField(label="Host", value=read_host(self.repo), hint_text="host or IP",
                                       dense=True, expand=True, on_change=self._host_typed,
                                       on_blur=self._save_host, on_submit=self._save_host)
        self.skip_chip = self._option_chip("Skip compiler steps", "skip_build", False)
        self.verbose_chip = self._option_chip("Verbose output", "verbose", False)
        self.no_ccache_chip = self._option_chip("Disable ccache", "no_ccache", True)

        launchers = []
        # tt simulator has no native Windows build; it works under WSL/Linux/macOS.
        if not sys.platform.startswith("win"):
            launchers.append(self._launcher_chip("Simulator", "simulator", ft.Icons.DESKTOP_WINDOWS_OUTLINED,
                                                 self._launch_simulator))
        launchers.append(self._launcher_chip("Remote", "remote", ft.Icons.CAST, self._launch_remote))
        launchers.append(self._launcher_chip("Icon Studio", "icon-studio", ft.Icons.AUTO_AWESOME,
                                             self._launch_icon_studio))

        settings_card = ft.Container(
            bgcolor=ft.Colors.SURFACE_CONTAINER,
            border_radius=12,
            padding=16,
            content=ft.Column([
                ft.Row([
                    self.arch_menu,
                    self.device_menu,
                    self.host_entry,
                    ft.IconButton(ft.Icons.EDIT_OUTLINED, tooltip="Manage devices",
                                  on_click=lambda _e: self._manage_devices()),
                ], spacing=12, vertical_alignment=ft.CrossAxisAlignment.CENTER),
                ft.Row([
                    self.skip_chip, self.verbose_chip, self.no_ccache_chip,
                    ft.Container(width=24),
                    ft.Row(launchers, spacing=8, tight=True),
                ], spacing=8, wrap=True, run_spacing=8),
            ], spacing=14),
        )

        self.pipeline_console = Console(self.mono)
        self.system_console = Console(self.mono)
        self.command_box = ft.Dropdown(width=170, dense=True, options=[ft.DropdownOption(key="app")],
                                       value="app", enable_filter=True, on_select=self._command_changed)
        self.command_args = ft.TextField(hint_text="arguments", dense=True, expand=True,
                                         text_style=ft.TextStyle(font_family=self.mono),
                                         on_submit=lambda _e: self._execute_command_bar())
        self.command_run = ft.FilledTonalButton("Run", on_click=lambda _e: self._execute_command_bar())
        self.command_description = ft.Text("", size=12, color=ft.Colors.ON_SURFACE_VARIANT)
        pipeline_view = ft.Column([
            self.pipeline_console.control,
            ft.Row([
                ft.Text("tt", font_family=self.mono, weight=ft.FontWeight.BOLD,
                        color=ft.Colors.ON_SURFACE_VARIANT),
                self.command_box,
                self.command_args,
                self.command_run,
            ], spacing=8, vertical_alignment=ft.CrossAxisAlignment.CENTER),
            self.command_description,
        ], expand=True, spacing=8)

        self.console_tabs = ft.Tabs(
            length=2, selected_index=0, expand=True,
            content=ft.Column([
                ft.Row([
                    ft.Container(width=260, content=ft.TabBar(
                        tabs=[ft.Tab(label="Pipeline"), ft.Tab(label="System")], divider_height=0)),
                    ft.Container(expand=True),
                    ft.IconButton(ft.Icons.CONTENT_COPY, tooltip="Copy output", on_click=self._copy_console),
                    ft.IconButton(ft.Icons.CLEAR_ALL, tooltip="Clear output",
                                  on_click=lambda _e: self._clear_console()),
                ]),
                ft.TabBarView(controls=[pipeline_view, self.system_console.control], expand=True),
            ], expand=True, spacing=8),
        )
        return ft.Column([header, settings_card, self.console_tabs], expand=True, spacing=16)

    def _action_button(self, kind, text: str, icon, action: str, tooltip: str) -> ft.Control:
        button = kind(text, icon=icon, tooltip=tooltip, on_click=lambda _e: self._run(action))
        self._action_buttons.append(button)
        return button

    def _option_chip(self, text: str, key: str, default: bool) -> ft.Chip:
        return ft.Chip(label=text, selected=bool(self.settings.get(key, default)), show_checkmark=True,
                       on_select=lambda _e: self._save_later())

    def _launcher_chip(self, text: str, key: str, icon, command) -> ft.Chip:
        chip = ft.Chip(label=ft.Text(text), leading=ft.Icon(icon, size=18),
                       on_click=lambda _e: command())
        self._launcher_chips[key] = chip
        self._launcher_labels[key] = text
        return chip

    def _launcher_state(self, key: str, running: bool) -> None:
        # A chip shared by per host tools stays enabled, because each host has its own process
        chip = self._launcher_chips.get(key)
        if chip is None:
            return
        label = self._launcher_labels.get(key, key)
        chip.disabled = running
        chip.label.value = f"{label}…" if running else label

    @staticmethod
    def _card(title: str, *controls: ft.Control) -> ft.Container:
        return ft.Container(
            bgcolor=ft.Colors.SURFACE_CONTAINER,
            border_radius=12,
            padding=16,
            content=ft.Column([ft.Text(title, size=16, weight=ft.FontWeight.W_600), *controls], spacing=10),
        )

    @staticmethod
    def _field_row(label: str, field: ft.Control, *buttons: ft.Control) -> ft.Row:
        return ft.Row([
            ft.Text(label, width=96, color=ft.Colors.ON_SURFACE_VARIANT),
            field,
            *buttons,
        ], spacing=8, vertical_alignment=ft.CrossAxisAlignment.CENTER)

    @staticmethod
    def _hint(text: str) -> ft.Text:
        return ft.Text(text, size=12, color=ft.Colors.ON_SURFACE_VARIANT)

    def _build_tools_page(self) -> ft.Column:
        self.push_local = ft.TextField(hint_text="file on this computer", dense=True, expand=True)
        self.push_remote = ft.TextField(hint_text="absolute path, e.g. /sdcard/file.zip", dense=True,
                                        expand=True)
        self.pull_remote = ft.TextField(hint_text="absolute path on the device", dense=True, expand=True)
        self.pull_local = ft.TextField(hint_text="file or folder on this computer", dense=True, expand=True)
        files = self._card(
            "Device files",
            self._field_row("Local", self.push_local,
                            ft.OutlinedButton("Browse", on_click=self._browse_push)),
            self._field_row("Device", self.push_remote,
                            ft.OutlinedButton("Browse", on_click=lambda _e: self._browse_remote_push()),
                            ft.FilledTonalButton("Push", icon=ft.Icons.UPLOAD, on_click=lambda _e: self._push())),
            ft.Divider(height=1),
            self._field_row("Device", self.pull_remote,
                            ft.OutlinedButton("Browse", on_click=lambda _e: self._browse_remote_pull()),
                            ft.FilledTonalButton("Pull", icon=ft.Icons.DOWNLOAD, on_click=lambda _e: self._pull())),
            self._field_row("Local", self.pull_local,
                            ft.OutlinedButton("Browse", on_click=self._browse_pull)),
        )

        self.screenshot_path = ft.TextField(value=self._default_screenshot_path(), dense=True, expand=True)
        self.screenshot_preview = ft.Container(
            height=200, bgcolor=CONSOLE_BG, border_radius=8, alignment=ft.Alignment.CENTER,
            content=ft.Text("No screenshot yet", color=CONSOLE_DIM))
        self.screenshot_info = self._hint("")
        self.screenshot_open = ft.OutlinedButton("Open", icon=ft.Icons.OPEN_IN_NEW, disabled=True,
                                                 on_click=lambda _e: self._open_screenshot())
        shot = self._card(
            "Screenshot",
            self._field_row("Save to", self.screenshot_path,
                            ft.OutlinedButton("Browse", on_click=self._browse_screenshot),
                            ft.FilledTonalButton("Capture", icon=ft.Icons.PHOTO_CAMERA_OUTLINED,
                                                 on_click=lambda _e: self._capture())),
            self.screenshot_preview,
            ft.Row([ft.Container(self.screenshot_info, expand=True), self.screenshot_open]),
        )

        self.install_file = ft.TextField(hint_text="path to .app file", dense=True, expand=True)
        self.uninstall_app = ft.Dropdown(
            hint_text="app folder or name", dense=True, expand=True, editable=True, enable_filter=True,
            options=[ft.DropdownOption(key=entry.folder) for entry in self.apps],
            on_select=self._uninstall_selected, on_text_change=self._uninstall_typed)
        apps = self._card(
            "Apps",
            self._field_row("Install .app", self.install_file,
                            ft.OutlinedButton("Browse", on_click=self._browse_install_file),
                            ft.FilledTonalButton("Install", on_click=lambda _e: self._install_app_file())),
            self._field_row("Uninstall", self.uninstall_app,
                            ft.OutlinedButton("Browse", on_click=self._browse_uninstall_app),
                            ft.FilledTonalButton("Uninstall", on_click=lambda _e: self._uninstall_app_path())),
            self._hint("Install uses tt app install; uninstall uses tt app uninstall with the app's "
                       "project folder or name."),
        )

        maintenance = self._card(
            "Maintenance",
            ft.Row([
                ft.OutlinedButton("Update SDK", icon=ft.Icons.SYSTEM_UPDATE_ALT,
                                  on_click=lambda _e: self._update_sdk()),
                ft.OutlinedButton("Update tt", icon=ft.Icons.SYSTEM_UPDATE_ALT,
                                  on_click=lambda _e: self._update_tt()),
            ], spacing=8),
            self._hint("Download the latest build of the installed SDK, or update tt and its tools."),
        )
        return ft.Column([
            ft.Text("Tools", size=26, weight=ft.FontWeight.W_500),
            files, shot, apps, maintenance,
        ], expand=True, spacing=14, scroll=ft.ScrollMode.AUTO)

    def _build_shell_page(self) -> ft.Column:
        self.shell_status = ft.Text("Disconnected", size=13, color=ft.Colors.ON_SURFACE_VARIANT, expand=True)
        self.shell_connect = ft.FilledButton("Connect", icon=ft.Icons.LINK,
                                             on_click=lambda _e: self._start_shell())
        self.shell_disconnect = ft.OutlinedButton("Disconnect", disabled=True,
                                                  on_click=lambda _e: self._stop_shell())
        self.shell_interrupt = ft.OutlinedButton("Ctrl+C", disabled=True,
                                                 on_click=lambda _e: self._send_shell_bytes(b"\x03"))
        self.shell_console = Console(self.mono)
        self.shell_input = ft.TextField(hint_text="type a command and press Enter", dense=True, expand=True,
                                        disabled=True, text_style=ft.TextStyle(font_family=self.mono),
                                        on_submit=self._send_shell)
        self.shell_send = ft.FilledTonalButton("Send", icon=ft.Icons.SEND, disabled=True,
                                               on_click=self._send_shell)
        return ft.Column([
            ft.Row([
                ft.Text("Device shell", size=26, weight=ft.FontWeight.W_500),
                self.shell_status,
                ft.TextButton("Clear", on_click=lambda _e: self.shell_console.clear()),
                self.shell_interrupt,
                self.shell_disconnect,
                self.shell_connect,
            ], spacing=12, vertical_alignment=ft.CrossAxisAlignment.CENTER),
            self.shell_console.control,
            self._hint("First connection: compare the fingerprint above with the Development app on the "
                       "device, type y and press Enter, then accept the client on the device."),
            ft.Row([
                ft.Text(">", font_family=self.mono, weight=ft.FontWeight.BOLD,
                        color=ft.Colors.ON_SURFACE_VARIANT),
                self.shell_input,
                self.shell_send,
            ], spacing=8, vertical_alignment=ft.CrossAxisAlignment.CENTER),
        ], expand=True, spacing=12)

    def _build_files_page(self) -> ft.Column:
        self.files_status = ft.Text("Not loaded", size=13, color=ft.Colors.ON_SURFACE_VARIANT, expand=True)
        self.files_path = ft.TextField(label="Path", value=self.remote_path, dense=True, expand=True,
                                       text_style=ft.TextStyle(font_family=self.mono),
                                       on_submit=lambda _e: self._files_go(self.files_path.value or "/"))
        self.files_list = ft.ListView(expand=True, spacing=0, padding=ft.Padding.symmetric(vertical=6))
        self.files_selection = self._hint("Select a file to download")
        self.files_download = ft.FilledButton("Download", icon=ft.Icons.DOWNLOAD, disabled=True,
                                              on_click=self._files_download)
        return ft.Column([
            ft.Row([
                ft.Text("Device files", size=26, weight=ft.FontWeight.W_500),
                self.files_status,
                ft.IconButton(ft.Icons.ARROW_UPWARD, tooltip="Up", on_click=lambda _e: self._files_up()),
                ft.IconButton(ft.Icons.REFRESH, tooltip="Refresh", on_click=lambda _e: self._files_open()),
            ], spacing=12, vertical_alignment=ft.CrossAxisAlignment.CENTER),
            ft.Row([
                self.files_path,
                ft.FilledTonalButton("Go", on_click=lambda _e: self._files_go(self.files_path.value or "/")),
            ], spacing=8, vertical_alignment=ft.CrossAxisAlignment.CENTER),
            ft.Container(content=self.files_list, bgcolor=ft.Colors.SURFACE_CONTAINER, border_radius=12,
                         expand=True),
            ft.Row([
                ft.Container(self.files_selection, expand=True),
                ft.OutlinedButton("Upload", icon=ft.Icons.UPLOAD, on_click=self._files_upload),
                self.files_download,
            ], spacing=8, vertical_alignment=ft.CrossAxisAlignment.CENTER),
        ], expand=True, spacing=12)

    def _build_settings_page(self) -> ft.Column:
        self.idf_entry = ft.TextField(
            label="ESP-IDF export script", value=str(self.settings.get("idf_export", "")),
            hint_text="optional: path to export.sh / export.ps1 (saved)", dense=True, expand=True,
            on_change=self._idf_typed, on_blur=self._save_idf_setting, on_submit=self._apply_idf_export)
        self.idf_apply = ft.FilledTonalButton("Apply", on_click=self._apply_idf_export)
        self.toolchain_label = ft.Text("", size=13)
        self._show_toolchain()
        self.appearance_menu = ft.Dropdown(
            label="Appearance", width=200, dense=True,
            options=[ft.DropdownOption(key=name) for name in APPEARANCE_MODES],
            value=str(self.settings.get("appearance", "Dark")),
            on_select=self._appearance_changed)
        return ft.Column([
            ft.Text("Settings", size=26, weight=ft.FontWeight.W_500),
            self._card(
                "ESP-IDF",
                ft.Row([self.idf_entry, ft.OutlinedButton("Browse", on_click=self._browse_idf_export),
                        self.idf_apply], spacing=8, vertical_alignment=ft.CrossAxisAlignment.CENTER),
                self.toolchain_label,
            ),
            self._card("Appearance", self.appearance_menu),
        ], expand=True, spacing=14, scroll=ft.ScrollMode.AUTO)

    def _show_toolchain(self) -> None:
        self.toolchain_label.value = self.toolchain_message
        self.toolchain_label.color = ft.Colors.PRIMARY if self.toolchain_ok else ft.Colors.ERROR

    def _show_page(self, index: int) -> None:
        self.rail.selected_index = index
        for position, view in enumerate(self.page_views):
            view.visible = position == index
        self.apps_panel.visible = index == PAGE_BUILD
        if index == PAGE_FILES:
            self._files_open()
        self.page.update()

    # ---- threading helpers ----
    def _post(self, function, *args) -> None:
        """Run a function on the UI loop."""
        self._queue.put(("call", function, args))

    def _debounce(self, name: str, delay: float, function) -> None:
        timer = self._timers.pop(name, None)
        if timer is not None:
            timer.cancel()
        timer = threading.Timer(delay, self._post, args=(function,))
        timer.daemon = True
        self._timers[name] = timer
        timer.start()

    def _cancel_debounce(self, name: str) -> None:
        timer = self._timers.pop(name, None)
        if timer is not None:
            timer.cancel()

    def _host(self) -> str:
        return (self.host_entry.value or "").strip()

    # ---- tools page actions ----
    def _device_host_arguments(self) -> list[str]:
        host = self._host()
        return ["--host", host] if host else []

    def _device_labels(self) -> list[str]:
        counts: dict[str, int] = {}
        for profile in self.device_profiles:
            counts[profile["name"]] = counts.get(profile["name"], 0) + 1
        labels: list[str] = []
        seen: set[str] = set()
        for profile in self.device_profiles:
            label = (profile["name"] if counts[profile["name"]] == 1
                     else f"{profile['name']} ({profile['host']})")
            base = label
            suffix = 2
            while label in seen:
                label = f"{base} #{suffix}"
                suffix += 1
            seen.add(label)
            labels.append(label)
        return labels

    def _refresh_device_menu(self) -> None:
        labels = self._device_labels()
        self._device_menu_map = dict(zip(labels, self.device_profiles))
        self.device_menu.options = [ft.DropdownOption(key=label) for label in ["(custom)", *labels]]
        self._sync_device_menu()

    def _sync_device_menu(self) -> None:
        host = self._host()
        for label, profile in self._device_menu_map.items():
            if profile["host"] == host:
                self.device_menu.value = label
                return
        self.device_menu.value = "(custom)"

    def _device_selected(self, event) -> None:
        profile = self._device_menu_map.get(event.control.value)
        if profile is None:
            return
        self.host_entry.value = profile["host"]
        self._save_host()

    def _set_device(self, profile: dict[str, str]) -> None:
        self.host_entry.value = profile["host"]
        self._save_host()

    def _manage_devices(self) -> None:
        DevicesDialog(self, self.device_profiles, self._devices_changed)

    def _devices_changed(self, profiles: list[dict[str, str]]) -> None:
        self.device_profiles = profiles
        self._refresh_device_menu()
        self.page.update()

    async def _pick_file(self, title: str, extensions: list[str] | None = None) -> str:
        files = await self.file_picker.pick_files(
            dialog_title=title,
            file_type=ft.FilePickerFileType.CUSTOM if extensions else ft.FilePickerFileType.ANY,
            allowed_extensions=extensions)
        return files[0].path if files and files[0].path else ""

    async def _browse_push(self, _event=None) -> None:
        path = await self._pick_file("File to push")
        if not path:
            return
        self.push_local.value = path
        if not (self.push_remote.value or "").strip():
            self.push_remote.value = f"/sdcard/{Path(path).name}"
        self.page.update()

    def _push(self) -> None:
        local = (self.push_local.value or "").strip()
        remote = (self.push_remote.value or "").strip()
        if not local or not remote:
            self._warn("Push", "Choose a local file and a device path.")
            return
        command = [tool_python(), str(self.tt_py), "push", local, remote,
                   *self._device_host_arguments()]
        self._start_job(command, f"Push {Path(local).name}", str(self.repo))

    async def _browse_pull(self, _event=None) -> None:
        path = await self.file_picker.get_directory_path(dialog_title="Save pulled file in")
        if not path:
            return
        self.pull_local.value = path
        self.page.update()

    def _pull(self) -> None:
        remote = (self.pull_remote.value or "").strip()
        if not remote:
            self._warn("Pull", "Enter the path on the device.")
            return
        local = (self.pull_local.value or "").strip() or "."
        command = [tool_python(), str(self.tt_py), "pull", remote, local,
                   *self._device_host_arguments()]
        destination = self.repo / local
        if destination.is_dir():
            destination /= posixpath.basename(remote)
        self._start_job_replacing(destination, command, f"Pull {Path(remote).name}")

    def _browse_remote_push(self) -> None:
        if not self._host():
            self._warn("Device host", "Enter the device host first.")
            return
        initial = (self.push_remote.value or "").strip() or "/sdcard"
        DevicePathDialog(self, initial, "folder", self._set_push_remote)

    def _set_push_remote(self, path: str) -> None:
        self.push_remote.value = path
        self.page.update()

    def _browse_remote_pull(self) -> None:
        if not self._host():
            self._warn("Device host", "Enter the device host first.")
            return
        initial = (self.pull_remote.value or "").strip() or "/sdcard"
        DevicePathDialog(self, initial, "file", self._set_pull_remote)

    def _set_pull_remote(self, path: str) -> None:
        self.pull_remote.value = path
        self.page.update()

    async def _browse_install_file(self, _event=None) -> None:
        path = await self._pick_file("Install .app file", ["app"])
        if not path:
            return
        self.install_file.value = path
        self.page.update()

    def _install_app_file(self) -> None:
        path = (self.install_file.value or "").strip()
        if not path:
            self._warn("Install app", "Choose an .app file first.")
            return
        if not Path(path).is_file():
            self._warn("Install app", f"File not found: {path}")
            return
        if not self._host():
            self._warn("Device host", "Enter the device host first.")
            return
        command = [tool_python(), str(self.tt_py), "app", "install", path,
                   *self._device_host_arguments()]
        if self.verbose_chip.selected:
            command.append("--verbose")
        self._start_job(command, f"Install {Path(path).name}", str(self.repo))

    def _uninstall_selected(self, event) -> None:
        self._uninstall_value = event.control.value or ""

    def _uninstall_typed(self, event) -> None:
        self._uninstall_value = event.data if isinstance(event.data, str) else ""

    async def _browse_uninstall_app(self, _event=None) -> None:
        path = await self.file_picker.get_directory_path(
            dialog_title="Select app project folder", initial_directory=str(self.repo / "Apps"))
        if not path:
            return
        self._uninstall_value = path
        self.uninstall_app.value = None
        self.uninstall_app.text = path
        self.page.update()

    def _resolve_app_path(self, value: str) -> Path | None:
        value = value.strip()
        if not value:
            return None
        candidate = Path(value).expanduser()
        if candidate.is_dir() and (candidate / "manifest.properties").is_file():
            return candidate.resolve()
        folded = value.casefold()
        for entry in self.apps:
            if folded in (entry.folder.casefold(), entry.app_id.casefold(), entry.name.casefold()):
                return entry.path
        candidate = self.repo / "Apps" / value
        if candidate.is_dir() and (candidate / "manifest.properties").is_file():
            return candidate.resolve()
        return None

    def _uninstall_app_path(self) -> None:
        path = self._resolve_app_path(self._uninstall_value)
        if path is None:
            self._warn(
                "Uninstall app",
                "Enter a local app folder or name (for example Calculator), or browse to its project folder.",
            )
            return
        if not self._host():
            self._warn("Device host", "Enter the device host first.")
            return
        command = [tool_python(), str(self.tt_py), "app", "uninstall", "--path", str(path),
                   *self._device_host_arguments()]
        if self.verbose_chip.selected:
            command.append("--verbose")
        self._start_job(command, f"Uninstall {path.name}", str(self.repo))

    def _default_screenshot_path(self) -> str:
        relative = Path(".tactility") / "screenshots"
        try:
            (self.repo / relative).mkdir(parents=True, exist_ok=True)
        except OSError:
            pass
        name = datetime.now().strftime("screenshot-%Y-%m-%d-%H%M%S.png")
        return str(relative / name)

    async def _browse_screenshot(self, _event=None) -> None:
        # A save dialog creates the file empty, so only the folder is picked
        folder = await self.file_picker.get_directory_path(dialog_title="Save screenshot in")
        if not folder:
            return
        name = Path((self.screenshot_path.value or "").strip() or "screenshot.png").name
        if not name.lower().endswith(".png"):
            name += ".png"
        self.screenshot_path.value = str(Path(folder) / name)
        self.page.update()

    def _capture(self) -> None:
        path = (self.screenshot_path.value or "").strip() or self._default_screenshot_path()
        self._screenshot_target = path
        command = [tool_python(), str(self.tt_py), "screenshot", path,
                   *self._device_host_arguments()]
        self._start_job_replacing(self.repo / path, command, "Screenshot")

    def _launch_icon_studio(self) -> None:
        self._launch_tool("icon-studio", "Icon Studio",
                          [tool_python(), str(self.tt_py), "icon-studio"])

    def _launch_remote(self) -> None:
        host = self._host()
        if not host:
            self._warn("Device host", "Enter the device host first.")
            return
        appearance = str(self.settings.get("appearance", "Dark")).lower()
        if appearance not in ("dark", "light", "system"):
            appearance = "system"
        # One remote per host: change the host field and launch again for another device.
        profile = next((item for item in self.device_profiles if item["host"] == host), None)
        label = f"Remote {profile['name']}" if profile else f"Remote {host}"
        self._launch_tool(f"remote:{host}", label,
                          [tool_python(), str(self.tt_py), "remote", "--host", host,
                           "--appearance", appearance, "--title", label])

    def _launch_tool(self, key: str, label: str, command: list[str]) -> None:
        """Start a long-lived GUI tool without occupying the pipeline job slot."""
        self._launcher_labels.setdefault(key, label)
        with self._lock:
            if self._closing:
                return
            process = self._launchers.get(key)
            if key in self._pending_launches or (process is not None and process.poll() is None):
                already_running = True
            else:
                self._pending_launches.add(key)
                already_running = False
        if already_running:
            self._system(f"{label} is already running", "warn")
            self.page.update()
            return
        self._launcher_state(key, True)
        self._system(f"Launching {label}…", "info")
        self.page.update()
        threading.Thread(target=self._launcher_worker, args=(key, label, command),
                         daemon=True).start()

    def _launcher_worker(self, key: str, label: str, command: list[str]) -> None:
        with self._lock:
            if self._closing:
                self._pending_launches.discard(key)
                return
        environment = dict(os.environ)
        environment["PYTHONUNBUFFERED"] = "1"
        environment["PYTHONIOENCODING"] = "utf-8"
        popen_kwargs: dict = {
            "cwd": str(self.repo),
            "env": environment,
            "stdin": subprocess.DEVNULL,
            "stdout": subprocess.PIPE,
            "stderr": subprocess.STDOUT,
            "bufsize": 0,
        }
        if os.name == "nt":
            popen_kwargs["creationflags"] = CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW
        else:
            popen_kwargs["start_new_session"] = True

        try:
            process = subprocess.Popen(command, **popen_kwargs)
        except OSError as exc:
            with self._lock:
                self._pending_launches.discard(key)
            self._queue.put(("launcher_error", key, label, str(exc)))
            return

        with self._lock:
            self._pending_launches.discard(key)
            if self._closing:
                stop_after_start = True
            else:
                self._launchers[key] = process
                stop_after_start = False
        if stop_after_start:
            try:
                if process.stdout is not None:
                    process.stdout.close()
            except (OSError, ValueError):
                pass
            self._terminate(process, label.lower())
            return
        self._queue.put(("launcher_started", key, label))

        stdout = io.TextIOWrapper(process.stdout, encoding="utf-8", errors="replace", newline="\n")
        try:
            for raw in stdout:
                text = clean_line(raw)
                if text:
                    self._queue.put(("launcher_line", label, parse_ansi(text)))
        except Exception as exc:  # noqa: BLE001 - never leave the button stuck
            self._queue.put(("launcher_line", label, parse_ansi(f"Could not read output: {exc}")))
        finally:
            try:
                stdout.close()
            except (OSError, ValueError):
                pass
            code = process.wait()
            with self._lock:
                if self._launchers.get(key) is process:
                    del self._launchers[key]
            self._queue.put(("launcher_done", key, label, code))

    def _show_screenshot(self, path: Path) -> None:
        self._screenshot_file = path
        self.screenshot_open.disabled = False
        try:
            data = path.read_bytes()
        except OSError as exc:
            self.screenshot_preview.content = ft.Text("Preview unavailable", color=CONSOLE_DIM)
            self.screenshot_info.value = f"Captured {path} (preview unavailable: {exc})"
            return
        self.screenshot_preview.content = ft.Image(src=data, fit=ft.BoxFit.CONTAIN, height=200)
        size = png_size(data)
        self.screenshot_info.value = f"{path}  ·  {size[0]}x{size[1]}" if size else str(path)

    def _open_screenshot(self) -> None:
        path = self._screenshot_file
        if path is None or not Path(path).exists():
            return
        try:
            if os.name == "nt":
                os.startfile(str(path))
            elif sys.platform == "darwin":
                subprocess.Popen(["open", str(path)])
            else:
                subprocess.Popen(["xdg-open", str(path)])
        except OSError as exc:
            self._error("Open screenshot", str(exc))

    def _launch_simulator(self) -> None:
        self._launch_tool("simulator", "Simulator",
                          [tool_python(), str(self.tt_py), "simulator"])

    def _update_sdk(self) -> None:
        self._confirm("Update SDK", "Download the latest build of the installed SDK?",
                      lambda: self._start_job([tool_python(), str(self.tt_py), "update-sdk"],
                                              "Update SDK", str(self.repo)))

    def _update_tt(self) -> None:
        self._confirm("Update tt", "Update tt.py and its tools?",
                      lambda: self._start_job([tool_python(), str(self.tt_py), "update-self"],
                                              "Update tt", str(self.repo)))

    # ---- embedded shell ----
    def _start_shell(self) -> None:
        if self._shell_process is not None:
            return
        command = [tool_python(), str(self.tt_py), "shell", *self._device_host_arguments()]
        environment = dict(os.environ)
        environment["PYTHONUNBUFFERED"] = "1"
        environment["PYTHONIOENCODING"] = "utf-8"
        popen_kwargs: dict = {
            "cwd": str(self.repo),
            "env": environment,
            "stdin": subprocess.PIPE,
            "stdout": subprocess.PIPE,
            "stderr": subprocess.STDOUT,
            "bufsize": 0,
        }
        if os.name == "nt":
            popen_kwargs["creationflags"] = CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW
        else:
            popen_kwargs["start_new_session"] = True
        try:
            process = subprocess.Popen(command, **popen_kwargs)
        except OSError as exc:
            self._error("Shell", f"Could not start the shell: {exc}")
            return

        with self._lock:
            self._shell_process = process
        self.shell_console.clear()
        self.shell_console.stream([(f"$ {' '.join(command)}\n", ("dim",))])
        self.shell_status.value = "Connecting…"
        self.shell_connect.disabled = True
        self.shell_disconnect.disabled = False
        self.shell_interrupt.disabled = False
        self.shell_input.disabled = False
        self.shell_send.disabled = False
        self._show_page(PAGE_SHELL)
        self.page.run_task(self.shell_input.focus)
        threading.Thread(target=self._read_shell, args=(process,), daemon=True).start()

    def _read_shell(self, process: subprocess.Popen) -> None:
        decoder = codecs.getincrementaldecoder("utf-8")("replace")
        pending = ""
        waiting_for_accept = False
        connected = False
        while True:
            try:
                chunk = os.read(process.stdout.fileno(), 4096)
            except (OSError, ValueError):
                break
            if not chunk:
                break
            text = decoder.decode(chunk)
            if not text:
                continue
            text = text.replace("\r\n", "\n").replace("\r", "")
            data = pending + text
            incomplete = re.search(r"\x1b(\[[0-9;?]*)?$", data)
            if incomplete:
                pending = data[incomplete.start():]
                data = data[:incomplete.start()]
            else:
                pending = ""
            if data:
                # Emit text before a clear-screen escape, then clear, then the rest.
                while True:
                    positions = [pos for pos in (data.find("\x1b[2J"), data.find("\x1b[3J"))
                                 if pos >= 0]
                    if not positions:
                        break
                    first = min(positions)
                    before = data[:first]
                    if before:
                        self._queue.put(("shell", parse_ansi(before)))
                    self._queue.put(("shell_clear",))
                    data = data[first + 4:]
                plain = CSI_RE.sub("", data)
                accept_marker = "Waiting for the device to accept the connection..."
                handshake_markers = (
                    "The authenticity of", "Device fingerprint:", "Client fingerprint:",
                    "(y/N)", "Continue connecting?", "Accept the new fingerprint",
                )
                if accept_marker in plain:
                    waiting_for_accept = True
                    after = plain.split(accept_marker, 1)[1]
                    if after.strip():
                        connected = True
                        self._queue.put(("shell_status", "Connected"))
                    else:
                        self._queue.put(("shell_status", "Accept the connection on the device"))
                elif waiting_for_accept and not connected:
                    connected = True
                    self._queue.put(("shell_status", "Connected"))
                elif "(y/N)" in plain or "Continue connecting?" in plain or "Accept the new fingerprint" in plain:
                    self._queue.put(("shell_status", "Check the fingerprint above, then type y and press Enter"))
                elif "Device fingerprint:" in plain:
                    self._queue.put(("shell_status", "Compare the fingerprint with the device"))
                elif not connected and not any(marker in plain for marker in handshake_markers):
                    connected = True
                    self._queue.put(("shell_status", "Connected"))
                if data:
                    self._queue.put(("shell", parse_ansi(data)))
        if pending:
            self._queue.put(("shell", parse_ansi(pending)))
        try:
            code = process.wait()
        except OSError:
            code = -1
        with self._lock:
            if self._shell_process is process:
                self._shell_process = None
        self._queue.put(("shell_exit", code))

    def _write_shell(self, process: subprocess.Popen, data: bytes) -> None:
        try:
            process.stdin.write(data)
            process.stdin.flush()
        except (OSError, ValueError) as exc:
            self._system(f"Shell input failed: {exc}", "error")

    async def _send_shell(self, _event=None) -> None:
        process = self._shell_process
        if process is None or process.stdin is None:
            return
        text = self.shell_input.value or ""
        self.shell_input.value = ""
        self.shell_input.update()
        self._write_shell(process, (text + "\n").encode("utf-8"))
        await self.shell_input.focus()

    def _send_shell_bytes(self, data: bytes) -> None:
        process = self._shell_process
        if process is not None and process.stdin is not None:
            self._write_shell(process, data)

    def _stop_shell(self) -> None:
        process = self._shell_process
        if process is None:
            return
        self.shell_status.value = "Disconnecting…"
        self._terminate(process, "shell")

    def _shell_finished(self, code: int) -> None:
        self.shell_console.stream([(f"\n[shell closed (exit {code})]\n", ("dim",))])
        self.shell_status.value = f"Disconnected (exit {code})"
        self.shell_connect.disabled = False
        self.shell_disconnect.disabled = True
        self.shell_interrupt.disabled = True
        self.shell_input.disabled = True
        self.shell_send.disabled = True

    def _terminate(self, process: subprocess.Popen, label: str) -> None:
        try:
            if os.name == "nt":
                subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)],
                               capture_output=True, check=False, creationflags=CREATE_NO_WINDOW)
            else:
                os.killpg(os.getpgid(process.pid), signal.SIGTERM)
        except (OSError, ProcessLookupError) as exc:
            self._system(f"Could not stop the {label}: {exc}", "error")

    # ---- device files ----
    @staticmethod
    def _user_data_root(cwd: str) -> str:
        """The shell starts in <userData>/tactility; expose the user-data root above it."""
        cwd = cwd.rstrip("/") or "/"
        if posixpath.basename(cwd) == "tactility":
            return posixpath.dirname(cwd) or "/"
        return cwd

    def _files_open(self) -> None:
        if self._files_loading:
            return
        if not self._files_root_detected:
            self._files_detect_root()
        else:
            self._files_go(self.remote_path)

    def _files_detect_root(self) -> None:
        self._files_generation += 1
        generation = self._files_generation
        self._files_loading = True
        self._files_ready = False
        self._clear_files_list()
        self.files_status.value = "Finding device storage…"
        self._files_message("Finding device storage…")
        self.page.update()
        host_arguments = self._device_host_arguments()
        threading.Thread(target=self._files_pwd_worker, args=(host_arguments, generation),
                         daemon=True).start()

    def _remote_run(self, command_text: str, host_arguments: list[str]):
        command = [tool_python(), str(self.tt_py), "shell", *host_arguments, command_text]
        environment = dict(os.environ)
        environment["PYTHONUNBUFFERED"] = "1"
        environment["PYTHONIOENCODING"] = "utf-8"
        return subprocess.run(
            command,
            cwd=str(self.repo),
            env=environment,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
            creationflags=CREATE_NO_WINDOW,
        )

    @staticmethod
    def _files_is_trust_error(output: str) -> bool:
        return ("Continue connecting?" in output or "not a known device" in output
                or "run 'tt shell' in a terminal" in output)

    def _files_trust_message(self) -> None:
        self.files_status.value = "Device not trusted"
        self._files_message(
            "Trust the device first: open the Shell page, compare the fingerprint, type y "
            "and press Enter, then accept the client on the device.",
            error=True,
        )

    def _files_pwd_worker(self, host_arguments: list[str], generation: int) -> None:
        try:
            result = self._remote_run("pwd", host_arguments)
        except (OSError, subprocess.SubprocessError) as exc:
            self._queue.put(("files_error", str(exc), generation))
            return
        self._queue.put(("files_pwd", result.returncode, result.stdout, generation))

    def _files_pwd_loaded(self, code: int, output: str, generation: int) -> None:
        if generation != self._files_generation:
            return
        self._files_loading = False
        self._clear_files_list()
        if self._files_is_trust_error(output):
            self._files_trust_message()
            return
        cwd = ""
        for line in output.replace("\r\n", "\n").replace("\r", "\n").splitlines():
            cleaned = CSI_RE.sub("", line).strip()
            if cleaned:
                cwd = cleaned
        if code != 0 or not cwd.startswith("/"):
            self.files_status.value = "Could not find the device storage"
            self._files_message(
                "Could not detect the device storage path. Enter /sdcard or /data in the "
                "path box and press Go.",
                error=True,
            )
            return
        root = self._user_data_root(cwd)
        self.remote_path = root
        self._files_root_detected = True
        self.files_path.value = root
        self._files_go(root)

    @staticmethod
    def _normalize_remote(path: str) -> str:
        path = path.strip()
        if not path:
            return "/"
        if not path.startswith("/"):
            path = "/" + path
        normalized = posixpath.normpath(path)
        return normalized if normalized.startswith("/") else "/" + normalized

    def _files_go(self, path: str) -> None:
        if self._files_loading:
            return
        self._files_generation += 1
        generation = self._files_generation
        normalized = self._normalize_remote(path)
        self.remote_path = normalized
        self._files_root_detected = True
        self.files_path.value = normalized
        self._files_loading = True
        self._files_ready = False
        self.files_status.value = f"Loading {normalized}…"
        self._clear_files_list()
        self._files_message("Loading…")
        self.page.update()
        host_arguments = self._device_host_arguments()
        threading.Thread(target=self._files_worker, args=(normalized, host_arguments, generation),
                         daemon=True).start()

    def _files_worker(self, path: str, host_arguments: list[str], generation: int) -> None:
        try:
            result = self._remote_run(f"ls -l {shell_quote(path)}", host_arguments)
        except (OSError, subprocess.SubprocessError) as exc:
            self._queue.put(("files_error", str(exc), generation))
            return
        self._queue.put(("files", path, result.returncode, result.stdout, generation))

    def _files_loaded(self, path: str, code: int, output: str, generation: int) -> None:
        if generation != self._files_generation:
            return
        self._files_loading = False
        self._clear_files_list()
        if self._files_is_trust_error(output):
            self._files_trust_message()
            return
        if code != 0 or "cannot read" in output:
            self.files_status.value = "Could not list the directory"
            first = next((CSI_RE.sub("", line).strip() for line in output.splitlines()
                          if line.strip()), "unknown error")
            self._files_message(first, error=True)
            return

        entries = parse_ls_long(output)
        entries.sort(key=lambda entry: (not entry[1], entry[0].lower()))
        self._files_ready = True
        count = len(entries)
        self.files_status.value = f"{count} item{'s' if count != 1 else ''}"
        if not entries:
            self._files_message("(empty directory)")
            return
        for name, is_dir, size in entries:
            tile = ft.ListTile(
                leading=ft.Icon(ft.Icons.FOLDER if is_dir else ft.Icons.INSERT_DRIVE_FILE_OUTLINED,
                                color=ft.Colors.PRIMARY if is_dir else ft.Colors.ON_SURFACE_VARIANT),
                title=ft.Text(name, weight=ft.FontWeight.W_600 if is_dir else None),
                trailing=ft.Text(human_size(size), size=12, color=ft.Colors.ON_SURFACE_VARIANT),
                dense=True,
                selected_tile_color=ft.Colors.SECONDARY_CONTAINER,
                selected_color=ft.Colors.ON_SECONDARY_CONTAINER,
                on_click=lambda _e, n=name, d=is_dir, s=size: self._files_click(n, d, s),
            )
            self.files_list.controls.append(tile)
            self._file_rows.append((name, is_dir, size, tile))

    def _files_failed(self, message: str, generation: int) -> None:
        if generation != self._files_generation:
            return
        self._files_loading = False
        self._clear_files_list()
        self.files_status.value = "Could not list the directory"
        self._files_message(message, error=True)

    def _files_reset(self) -> None:
        """Drop everything that belongs to the previous device."""
        self._files_generation += 1
        self._files_loading = False
        self._files_ready = False
        self._files_root_detected = False
        self.remote_path = "/sdcard"
        self._clear_files_list()
        self.files_path.value = "/sdcard"
        self.files_status.value = "Device changed"
        self._files_message("Device changed. Open Files to browse the new device.")

    def _clear_files_list(self) -> None:
        self.files_list.controls.clear()
        self._file_rows = []
        self._remote_selected = ""
        self.files_download.disabled = True
        self.files_selection.value = "Select a file to download"

    def _files_message(self, text: str, error: bool = False) -> None:
        self.files_list.controls.append(ft.Container(
            padding=ft.Padding.symmetric(horizontal=16, vertical=10),
            content=ft.Text(text, color=ft.Colors.ERROR if error else ft.Colors.ON_SURFACE_VARIANT)))

    def _files_click(self, name: str, is_dir: bool, size: int | None) -> None:
        if is_dir:
            self._files_go(posixpath.join(self.remote_path, name))
            return
        self._remote_selected = name
        self.files_selection.value = f"{name}  ·  {human_size(size)}"
        self.files_download.disabled = False
        for row_name, row_is_dir, _size, tile in self._file_rows:
            tile.selected = not row_is_dir and row_name == self._remote_selected
        self.page.update()

    def _files_up(self) -> None:
        parent = posixpath.dirname(self.remote_path) or "/"
        self._files_go(parent)

    async def _files_download(self, _event=None) -> None:
        if not self._remote_selected:
            return
        if self._running:
            self._system("Another job is already running", "warn")
            self.page.update()
            return
        name = self._remote_selected
        folder = await self.file_picker.get_directory_path(dialog_title="Save file from device in")
        if not folder:
            return
        remote = posixpath.join(self.remote_path, name)
        destination = Path(folder) / name
        command = [tool_python(), str(self.tt_py), "pull", remote, str(destination),
                   *self._device_host_arguments()]
        self._start_job_replacing(destination, command, f"Download {name}", switch_tab=False)

    async def _files_upload(self, _event=None) -> None:
        local = await self._pick_file("Upload file to device")
        if not local:
            return
        name = Path(local).name
        remote = posixpath.join(self.remote_path, name)
        command = [tool_python(), str(self.tt_py), "push", local, remote,
                   *self._device_host_arguments()]
        self._start_job(command, f"Upload {name}", str(self.repo),
                        switch_tab=False, refresh_files=True)

    # ---- apps ----
    def _reload_apps(self) -> None:
        current = self.selected_app.folder if self.selected_app else ""
        self.apps = scan_apps(self.repo)
        self.uninstall_app.options = [ft.DropdownOption(key=entry.folder) for entry in self.apps]
        self._rebuild_app_list(current)
        self._refresh_commands()
        self._system(f"Scanned {len(self.apps)} app{'s' if len(self.apps) != 1 else ''}")
        self.page.update()

    def _rebuild_app_list(self, selected_folder: str = "") -> None:
        self.app_list.controls.clear()
        self._app_tiles = []
        self._app_icons = {app.folder: read_app_icon(app) for app in self.apps}
        for app in self.apps:
            platforms = ", ".join(app.platforms) if app.platforms else "all platforms"
            details = f"v{app.version} · {platforms}" if app.version else platforms
            tile = ft.ListTile(
                key=ft.ScrollKey(f"app-{app.folder}"),
                leading=app_avatar(app, self._app_icons[app.folder], 34),
                title=ft.Text(app.name, no_wrap=True, overflow=ft.TextOverflow.ELLIPSIS),
                subtitle=ft.Text(details, size=12, no_wrap=True, overflow=ft.TextOverflow.ELLIPSIS),
                dense=True,
                shape=ft.StadiumBorder(),
                selected_tile_color=ft.Colors.SECONDARY_CONTAINER,
                selected_color=ft.Colors.ON_SECONDARY_CONTAINER,
                on_click=lambda _e, a=app: self._select_app(a),
            )
            self.app_list.controls.append(tile)
            self._app_tiles.append((app, tile))
        count = len(self.apps)
        self.apps_count.value = f"{self.repo.name} · {count} app{'s' if count != 1 else ''}"

        folder = selected_folder or self.settings.get("app", "")
        match = next((app for app in self.apps if app.folder == folder), None)
        if match is None and self.apps:
            match = self.apps[0]
        self.selected_app = match
        self._apply_filter(update=False)
        self._update_header()

    def _apply_filter(self, update: bool = True) -> None:
        needle = (self.search.value or "").strip().lower()
        for app, tile in self._app_tiles:
            tile.visible = needle in app.name.lower() or needle in app.folder.lower()
        self._style_apps()
        if update:
            self.page.update()

    def _style_apps(self) -> None:
        for app, tile in self._app_tiles:
            tile.selected = bool(self.selected_app and app.folder == self.selected_app.folder)

    def _select_app(self, app: AppEntry) -> None:
        self.selected_app = app
        self.settings["app"] = app.folder
        self._style_apps()
        self._update_header()
        self._save_later()
        self._refresh_commands()
        self._system(f"Selected {app.name} ({app.folder})")
        self.page.update()

    def _update_header(self) -> None:
        app = self.selected_app
        self.platform_badges.controls.clear()
        if app is None:
            self.title_icon.content = None
            self.title_icon.visible = False
            self.title_label.value = "—"
            self.subtitle_label.value = "No apps found"
            return
        self.title_icon.content = app_avatar(app, self._app_icons.get(app.folder), 56)
        self.title_icon.visible = True
        self.title_label.value = app.name
        details = [app.app_id] if app.app_id else []
        if app.version:
            details.append(f"v{app.version}")
        if app.sdk:
            details.append(f"SDK {app.sdk}")
        self.subtitle_label.value = "  ·  ".join(details)
        for platform in app.platforms:
            self.platform_badges.controls.append(ft.Container(
                padding=ft.Padding.symmetric(horizontal=8, vertical=2),
                border_radius=6,
                bgcolor=ft.Colors.PRIMARY_CONTAINER,
                content=ft.Text(platform, size=12, color=ft.Colors.ON_PRIMARY_CONTAINER),
            ))

    async def _scroll_to_selected(self) -> None:
        await asyncio.sleep(0.3)
        if self.selected_app is None:
            return
        try:
            await self.app_list.scroll_to(scroll_key=f"app-{self.selected_app.folder}")
        except Exception:  # noqa: BLE001 - scrolling is cosmetic
            pass

    def _restore_selection(self) -> None:
        architecture = self.settings.get("arch", "auto")
        self.arch_menu.value = ARCH_VALUES.get(architecture, "All manifest platforms")
        self._refresh_device_menu()
        self._rebuild_app_list()
        self._refresh_commands()

    # ---- system log ----
    def _system(self, text: str, kind: str = "info") -> None:
        tags = {
            "info": ("dim",),
            "ok": ("fg_green",),
            "error": ("error",),
            "warn": ("warn",),
            "action": ("bold",),
        }.get(kind, ())
        stamp = datetime.now().strftime("%H:%M:%S")
        self.system_console.append([(f"[{stamp}] ", ("dim",)), (text, tags)])

    def _welcome(self) -> None:
        self.system_console.line("Tactility Dev Console", ("bold",))
        self.system_console.line(f"repo: {self.repo}")
        self.system_console.line(f"tool: {self.tt_py}")
        if self._host():
            self.system_console.line(f"device host: {self._host()}", ("dim",))
        self._system(self.toolchain_message, "ok" if self.toolchain_ok else "warn")
        self.system_console.line("")
        if not self.apps:
            self._system("No Apps/*/manifest.properties found", "warn")

    async def _copy_console(self, _event=None) -> None:
        console = self.pipeline_console if self.console_tabs.selected_index == 0 else self.system_console
        await self.clipboard.set(console.text())

    def _clear_console(self) -> None:
        console = self.pipeline_console if self.console_tabs.selected_index == 0 else self.system_console
        console.clear()
        self.page.update()

    # ---- actions ----
    def _run(self, action: str) -> None:
        app = self.selected_app
        if app is None:
            self._system("No app selected", "warn")
            self.page.update()
            return
        if action in ("install", "run", "uninstall", "bir", "brrr") and not self._host():
            self._warn("Device host", "Enter the device host first.")
            return
        command = self._build_command(action, app)
        self._start_job(command, ACTION_LABELS.get(action, action), str(app.path))

    def _run_command(self, text: str) -> None:
        tokens = split_command(text)
        if tokens and tokens[0] == "tt":
            tokens = tokens[1:]
        if not tokens:
            self._system("Type a tt command, e.g. help, host, push file, screenshot", "warn")
            self.page.update()
            return
        command = [tool_python(), str(self.tt_py), *tokens]
        label = f"tt {' '.join(tokens)}"
        if len(label) > 72:
            label = label[:69] + "…"
        self._start_job(command, label, self._command_cwd(tokens[0]))

    def _command_cwd(self, command: str) -> str:
        if command == "app" and self.selected_app is not None:
            return str(self.selected_app.path)
        return str(self.repo)

    def _start_job_replacing(self, destination: Path, command: list[str], label: str, **options) -> None:
        """Start a job that writes destination, after the user confirmed replacing an existing file."""
        if not destination.exists():
            self._start_job(command, label, str(self.repo), **options)
            return
        self._confirm("Replace file", f"{destination} already exists. Replace it?",
                      lambda: self._start_job(command, label, str(self.repo), **options))

    def _start_job(self, command: list[str], label: str, cwd: str,
                   switch_tab: bool = True, refresh_files: bool = False) -> None:
        if self._running:
            self._system("Another job is already running", "warn")
            self.page.update()
            return
        self._current_action = label
        self._started_at = time.time()
        self._running = True
        self._refresh_files_after_job = refresh_files

        if switch_tab:
            self.console_tabs.selected_index = 0
            self._show_page(PAGE_BUILD)
        self.pipeline_console.clear()
        self._system(label, "action")
        self._system(f"$ {' '.join(command)}", "info")
        self.status_label.value = label
        self.progress.visible = True
        self._set_busy(True)
        self.page.update()

        thread = threading.Thread(target=self._worker, args=(command, self._started_at, cwd),
                                  daemon=True)
        thread.start()

    def _execute_command_bar(self) -> None:
        name = (self.command_box.value or "").strip()
        if not name:
            return
        arguments = (self.command_args.value or "").strip()
        self._run_command(name if not arguments else f"{name} {arguments}")

    def _command_tools(self) -> Path | None:
        version = self.selected_app.sdk if self.selected_app is not None else ""
        if not version:
            version = next((app.sdk for app in self.apps if app.sdk), "")
        return sdk_tools_directory(version)

    def _refresh_commands(self) -> None:
        names = discover_commands(self._command_tools())
        current = (self.command_box.value or "").strip() or self.settings.get("command", "app")
        self.command_box.options = [ft.DropdownOption(key=name) for name in names]
        self.command_box.value = current if current in names else ("app" if "app" in names else names[0])
        self._update_command_description()

    def _update_command_description(self) -> None:
        name = (self.command_box.value or "").strip()
        detail = command_description(self._command_tools(), name)
        if name == "app":
            detail = (detail or "Build, install, run and clean apps") + \
                     "  ·  or use the buttons above, e.g. build --path Apps/Foo"
        self.command_description.value = detail

    def _command_changed(self, _event=None) -> None:
        self._update_command_description()
        self._save_later()
        self.page.update()

    def _build_command(self, action: str, app: AppEntry) -> list[str]:
        selection = ARCH_OPTIONS.get(self.arch_menu.value or "", "auto")
        # No --architecture means "every platform listed in the manifest" to app.py.
        architecture_arguments = [] if selection == "auto" else ["--architecture", selection]

        command = [tool_python(), str(self.tt_py), "app", action, "--path", str(app.path)]
        if self.verbose_chip.selected:
            command.append("--verbose")
        if self.no_ccache_chip.selected:
            command.append("--no-ccache")

        host = self._host()
        host_arguments = ["--host", host] if host else []

        if action == "build":
            command += architecture_arguments
            if self.skip_chip.selected:
                command.append("--skip-build")
        elif action in ("install", "run", "uninstall"):
            command += host_arguments
        elif action in ("bir", "brrr"):
            command += host_arguments + architecture_arguments
        return command

    def _worker(self, command: list[str], started: float, cwd: str) -> None:
        environment = dict(os.environ)
        environment["PYTHONUNBUFFERED"] = "1"
        environment["PYTHONIOENCODING"] = "utf-8"
        popen_kwargs: dict = {
            "cwd": cwd,
            "env": environment,
            "stdin": subprocess.DEVNULL,
            "stdout": subprocess.PIPE,
            "stderr": subprocess.STDOUT,
            "bufsize": 0,
        }
        if os.name == "nt":
            popen_kwargs["creationflags"] = CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW
        else:
            popen_kwargs["start_new_session"] = True

        try:
            process = subprocess.Popen(command, **popen_kwargs)
        except OSError as exc:
            self._queue.put(("start_error", str(exc)))
            return

        with self._lock:
            self._process = process

        # newline="" keeps the carriage returns in progress output, so clean_line() can
        # collapse "⌛ working\r✅ done" into just "✅ done", like a terminal does.
        stdout = io.TextIOWrapper(process.stdout, encoding="utf-8", errors="replace", newline="\n")
        try:
            for raw in stdout:
                text = clean_line(raw)
                self._queue.put(("line", parse_ansi(text)))
        except Exception as exc:  # noqa: BLE001 - never leave the UI stuck in "running"
            self._queue.put(("line", parse_ansi(f"Could not read process output: {exc}")))
        finally:
            try:
                stdout.close()
            except (OSError, ValueError):
                pass
            code = process.wait()
            with self._lock:
                self._process = None
            self._queue.put(("done", code, time.time() - started))

    def _stop(self) -> None:
        with self._lock:
            process = self._process
        if not self._running or process is None:
            return
        self._system("Stopping…", "warn")
        self.page.update()
        self._terminate(process, "job")

    def _apps_signature(self) -> tuple[str, ...]:
        """The app folders of Apps/, to notice folders that were added, removed or renamed."""
        try:
            return tuple(sorted(path.name for path in (self.repo / "Apps").iterdir()
                                if (path / "manifest.properties").is_file()))
        except OSError:
            return ()

    async def _watch_apps_loop(self) -> None:
        signature = tuple(sorted(app.folder for app in self.apps))
        while not self._closed:
            await asyncio.sleep(APPS_SCAN_INTERVAL)
            current = await asyncio.to_thread(self._apps_signature)
            if current != signature and not self._closed:
                signature = current
                self._reload_apps()

    async def _poll_loop(self) -> None:
        while not self._closed:
            if self._drain_queue():
                try:
                    self.page.update()
                except Exception:  # noqa: BLE001 - the window is going away
                    return
            await asyncio.sleep(0.06)

    def _drain_queue(self) -> bool:
        handled = False
        try:
            while True:
                message = self._queue.get_nowait()
                handled = True
                kind = message[0]
                if kind == "call":
                    message[1](*message[2])
                elif kind == "line":
                    self.pipeline_console.append(message[1])
                elif kind == "done":
                    self._finish(message[1], message[2])
                elif kind == "start_error":
                    self._finish(None, time.time() - self._started_at, message[1])
                elif kind == "launcher_started":
                    key, label = message[1], message[2]
                    self._launcher_state(key, True)
                    self._system(f"{label} started", "ok")
                elif kind == "launcher_line":
                    label, parts = message[1], message[2]
                    self.system_console.append([(f"{label}: ", ("dim",)), *parts])
                elif kind == "launcher_done":
                    key, label, code = message[1], message[2], message[3]
                    self._launcher_state(key, False)
                    if code == 0:
                        self._system(f"{label} closed", "ok")
                    else:
                        self._system(f"{label} exited with code {code}", "error")
                elif kind == "launcher_error":
                    key, label, error = message[1], message[2], message[3]
                    self._launcher_state(key, False)
                    self._system(f"Could not launch {label}: {error}", "error")
                elif kind == "shell":
                    self.shell_console.stream(message[1])
                elif kind == "shell_clear":
                    self.shell_console.clear()
                elif kind == "shell_status":
                    self.shell_status.value = message[1]
                elif kind == "shell_exit":
                    self._shell_finished(message[1])
                elif kind == "files":
                    self._files_loaded(message[1], message[2], message[3], message[4])
                elif kind == "files_pwd":
                    self._files_pwd_loaded(message[1], message[2], message[3])
                elif kind == "files_error":
                    self._files_failed(message[1], message[2])
        except queue.Empty:
            pass
        return handled

    def _finish(self, code: int | None, elapsed: float, error: str | None = None) -> None:
        self._running = False
        self.progress.visible = False
        self._set_busy(False)

        label = self._current_action or "Job"
        if error is not None:
            self.status_label.value = f"{label} failed to start"
            self._system(f"{label} failed to start: {error}", "error")
        elif code == 0:
            self.status_label.value = f"{label} finished in {elapsed:.1f}s"
            self._system(f"{label} finished successfully in {elapsed:.1f}s", "ok")
        else:
            suffix = f" (exit {code})" if code is not None else ""
            self.status_label.value = f"{label} failed{suffix} in {elapsed:.1f}s"
            self._system(f"{label} failed{suffix} in {elapsed:.1f}s", "error")

        if self._current_action == "Screenshot" and code == 0 and self._screenshot_target:
            target = Path(self._screenshot_target)
            if not target.is_absolute():
                target = self.repo / target
            self._screenshot_target = ""
            if target.exists():
                self._show_page(PAGE_TOOLS)
                self._show_screenshot(target)
                self.screenshot_path.value = self._default_screenshot_path()

        if self._refresh_files_after_job:
            refresh = self._refresh_files_after_job
            self._refresh_files_after_job = False
            if refresh and code == 0:
                self._files_go(self.remote_path)

    def _set_busy(self, busy: bool) -> None:
        for button in self._action_buttons:
            button.disabled = busy
        self.command_box.disabled = busy
        self.command_args.disabled = busy
        self.command_run.disabled = busy
        self.stop_button.disabled = not busy

    # ---- dialogs ----
    def _message(self, title: str, message: str, icon, color) -> None:
        self.page.show_dialog(ft.AlertDialog(
            icon=ft.Icon(icon, color=color),
            title=ft.Text(title),
            content=ft.Text(message),
            actions=[ft.TextButton("OK", on_click=lambda _e: self.page.pop_dialog())],
        ))

    def _warn(self, title: str, message: str) -> None:
        self._message(title, message, ft.Icons.WARNING_AMBER_ROUNDED, CONSOLE_WARNING)

    def _error(self, title: str, message: str) -> None:
        self._message(title, message, ft.Icons.ERROR_OUTLINE, ft.Colors.ERROR)

    def _confirm(self, title: str, message: str, on_yes) -> None:
        def answer(yes: bool) -> None:
            self.page.pop_dialog()
            if yes:
                on_yes()

        self.page.show_dialog(ft.AlertDialog(
            modal=True,
            icon=ft.Icon(ft.Icons.HELP_OUTLINE, color=ft.Colors.PRIMARY),
            title=ft.Text(title),
            content=ft.Text(message),
            actions=[
                ft.TextButton("No", on_click=lambda _e: answer(False)),
                ft.FilledButton("Yes", on_click=lambda _e: answer(True)),
            ],
        ))

    # ---- host ----
    def _save_host(self, _event=None) -> None:
        self._cancel_debounce("host")
        self._sync_device_menu()
        host = self._host()
        path = self.repo / ".tactility" / "device_host"
        try:
            current = path.read_text(encoding="utf-8")
        except OSError:
            current = None
        if (current or "").strip() != host:
            self._files_reset()
        if host:
            if current == host:
                self.page.update()
                return
        elif current is None:
            self.page.update()
            return
        write_host(self.repo, host)
        if host:
            self._system(f"Device host set to {host}", "ok")
        else:
            self._system("Device host cleared", "info")
        self.page.update()

    def _host_typed(self, _event=None) -> None:
        """Saves the host shortly after typing stops."""
        self._debounce("host", 0.9, self._save_host)

    def _idf_typed(self, _event=None) -> None:
        """Saves the ESP-IDF script path shortly after typing stops (Apply still loads it)."""
        self._debounce("idf", 0.9, self._save_idf_setting)

    def _save_idf_setting(self, _event=None) -> None:
        self._cancel_debounce("idf")
        path = (self.idf_entry.value or "").strip()
        if path == self.settings.get("idf_export", ""):
            return
        self.settings["idf_export"] = path
        self._save_settings()

    async def _browse_idf_export(self, _event=None) -> None:
        path = await self._pick_file("ESP-IDF export script", ["sh", "ps1", "bat", "cmd"])
        if not path:
            return
        self.idf_entry.value = path
        self.page.update()
        self.page.run_thread(self._apply_idf_export)

    def _apply_idf_export(self, _event=None) -> None:
        self._cancel_debounce("idf")
        path = (self.idf_entry.value or "").strip()
        self.settings["idf_export"] = path
        self._save_settings()
        self.idf_apply.disabled = True
        self.toolchain_label.value = "Loading the ESP-IDF environment…"
        self.toolchain_label.color = ft.Colors.ON_SURFACE_VARIANT
        self.page.update()
        try:
            ok, message = load_espressif_environment(path, force=bool(path))
        finally:
            self.idf_apply.disabled = False
        self.toolchain_ok = ok
        self.toolchain_message = message
        self._show_toolchain()
        self._system(message, "ok" if ok else "error")
        self.page.update()
        if not ok:
            self._error("ESP-IDF environment", message)

    # ---- settings / close ----
    def _load_settings(self) -> dict:
        defaults = {
            "app": "",
            "arch": "auto",
            "skip_build": False,
            "verbose": False,
            "no_ccache": True,
            "command": "app",
            "idf_export": "",
            "appearance": "Dark",
            "geometry": "",
        }
        try:
            data = json.loads(self.settings_file.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return defaults
        if isinstance(data, dict):
            defaults.update({key: data[key] for key in defaults if key in data})
        return defaults

    def _initial_geometry(self) -> tuple[int, int, int | None, int | None]:
        saved = str(self.settings.get("geometry") or "")
        match = re.match(r"^(\d+)x(\d+)\+(-?\d+)\+(-?\d+)$", saved)
        if match and int(match.group(1)) >= 900 and int(match.group(2)) >= 600:
            return int(match.group(1)), int(match.group(2)), int(match.group(3)), int(match.group(4))
        return 1280, 820, None, None

    def _current_geometry(self) -> str:
        window = self.page.window
        try:
            width, height = int(window.width or 0), int(window.height or 0)
            left, top = int(window.left or 0), int(window.top or 0)
        except (TypeError, ValueError):
            return str(self.settings.get("geometry") or "")
        if width >= 900 and height >= 600:
            return f"{width}x{height}+{left}+{top}"
        return str(self.settings.get("geometry") or "")

    def _save_later(self) -> None:
        self._debounce("settings", 0.4, self._save_settings)

    def _save_settings(self, *_args) -> None:
        self._cancel_debounce("settings")
        self.settings.update({
            "app": self.selected_app.folder if self.selected_app else "",
            "arch": ARCH_OPTIONS.get(self.arch_menu.value or "", "auto"),
            "skip_build": bool(self.skip_chip.selected),
            "verbose": bool(self.verbose_chip.selected),
            "no_ccache": bool(self.no_ccache_chip.selected),
            "command": (self.command_box.value or "").strip() or "app",
            "idf_export": (self.idf_entry.value or "").strip(),
            "appearance": self.appearance_menu.value or "Dark",
            "geometry": self._current_geometry(),
        })
        try:
            self.settings_file.parent.mkdir(parents=True, exist_ok=True)
            temporary = self.settings_file.with_suffix(".tmp")
            temporary.write_text(json.dumps(self.settings, indent=2), encoding="utf-8")
            temporary.replace(self.settings_file)
        except OSError:
            pass

    def _appearance_changed(self, event) -> None:
        set_appearance(self.page, APPEARANCE_MODES.get(event.control.value, ft.ThemeMode.DARK))
        self._save_settings()
        self.page.update()

    def _request_close(self) -> None:
        if self._running:
            self._confirm("Job running", "Stop the running job and exit?",
                          lambda: self.page.run_thread(self._close_after_job))
            return
        self._close_tools()

    def _close_after_job(self) -> None:
        self._stop()
        deadline = time.time() + 3.0
        while self._running and time.time() < deadline:
            time.sleep(0.05)
        self._close_tools()

    def _running_launchers(self) -> list[tuple[str, subprocess.Popen]]:
        return [(key, process) for key, process in self._launchers.items()
                if process is not None and process.poll() is None]

    def _close_tools(self) -> None:
        with self._lock:
            running_launchers = self._running_launchers()
            pending_launches = set(self._pending_launches)
        if running_launchers or pending_launches:
            names = sorted(
                {self._launcher_labels.get(key, key) for key, _process in running_launchers}
                | {self._launcher_labels.get(key, key) for key in pending_launches}
            )
            self._confirm("Tools running", f"Close {', '.join(names)} and exit?",
                          lambda: self.page.run_thread(self._close_tools_confirmed))
            return
        self._close_final()

    def _close_tools_confirmed(self) -> None:
        with self._lock:
            self._closing = True
            # A pending worker may have registered its process while the
            # confirmation dialog was open; stop the current list, not the
            # snapshot taken before the prompt.
            running_launchers = self._running_launchers()
        for key, process in running_launchers:
            self._terminate(process, self._launcher_labels.get(key, key).lower())
        # Give a worker that is between the pending check and Popen time to
        # notice the close; it terminates its own process if it started one.
        deadline = time.time() + 1.0
        while time.time() < deadline:
            with self._lock:
                if not self._pending_launches:
                    break
            time.sleep(0.05)
        self._close_final()

    def _close_final(self) -> None:
        for timer in self._timers.values():
            timer.cancel()
        self._save_idf_setting()
        self._save_host()
        self._save_settings()
        self._stop_shell()
        self._closed = True
        self.page.run_task(self._destroy_window)

    async def _destroy_window(self) -> None:
        try:
            await self.page.window.destroy()
        except RuntimeError:  # The session closes before destroy() gets its reply.
            pass


def main() -> int:
    repo = find_repo()
    message = "Run this from a TactilityApps checkout (tt.py and Apps/ were not found)."
    if repo is None:
        print(message, file=sys.stderr)

    def start(page: ft.Page) -> None:
        if repo is None:
            page.title = "Tactility Dev Console"
            page.add(ft.Text(message))
            return
        DevConsole(page, repo)

    ft.run(start)
    return 0 if repo is not None else 1


if __name__ == "__main__":
    raise SystemExit(main())
