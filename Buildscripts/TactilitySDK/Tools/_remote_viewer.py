# License: Apache License v2
"""The protocol client and the window of "tt remote". Imported by remote.py."""

import asyncio
import datetime
import math
import time
import os
import queue
import socket
import struct
import threading
import zlib

import shell

FORMAT_BGR565 = 1
FORMAT_BGR565_SWAPPED = 2
FORMAT_RGB565 = 3
FORMAT_RGB565_SWAPPED = 4
FORMAT_RGB888 = 5
FORMAT_GRAYSCALE8 = 6

RECT_FLAG_DEFLATE = 1
INPUT_KEYBOARD = 1
INPUT_TOUCH = 2

# The device supports 5 fingers. The viewer simulates 2 with a modifier key while dragging
TOUCH_POINTS_MAX = 5
# Distance in device pixels between the fingers of a two finger drag
TWO_FINGER_SPACING = 48
TOUCH_MARK_RADIUS = 9
CONTROL_KEYS = ("Control Left", "Control Right")
SHIFT_KEYS = ("Shift Left", "Shift Right")
ALT_KEYS = ("Alt Left", "Alt Right")

DEFAULT_INPUTS = INPUT_KEYBOARD | INPUT_TOUCH

ZOOM_STEP_PERCENT = 25
ZOOM_MIN_PERCENT = 25
ZOOM_MAX_PERCENT = 400

# Bounds the wait for socket input, and with it the latency of input sent to the device
IO_POLL_SECONDS = 0.02
# Caps the events handled in one poll, so input and redraws stay responsive
MAX_EVENTS_PER_POLL = 64
POLL_SECONDS = 0.01
# The shortest time between two redraws
REDRAW_SECONDS = 0.033
# Space around the image and the width of the toolbar, in logical pixels
WINDOW_MARGIN = 8
TOOLBAR_WIDTH = 56
# The smallest area for the image, so the toolbar fits. A smaller display is centered in it
MIN_AREA_WIDTH = 120
MIN_AREA_HEIGHT = 360
# How often the image follows the size of a window that the user resizes
RESIZE_INTERVAL_MS = 16
# Size changes this soon after the viewer resized the window are its own
OWN_RESIZE_SECONDS = 0.5

# Key labels of Flutter's logical keys
CODEPOINTS = {
    "Enter": 10, "Numpad Enter": 10, "Escape": 0x1B, "Backspace": 8, "Delete": 0x7F, "Tab": 9,
    "Arrow Left": 0x2190, "Arrow Up": 0x2191, "Arrow Right": 0x2192, "Arrow Down": 0x2193,
    "Home": 0x21F1, "End": 0x21F2, "Space": 32,
}
# The characters that Shift gives on a US layout. Key events carry no character, only the key
SHIFTED = dict(zip("1234567890-=[]\\;',./`", "!@#$%^&*()_+{}|:\"<>?~"))


def _scale_table(bits):
    maximum = (1 << bits) - 1
    return bytes((value * 255 // maximum) if value <= maximum else 0 for value in range(256))


def _table(function):
    return bytes(function(value) & 0xFF for value in range(256))


_FIVE_BIT = _scale_table(5)
_SIX_BIT = _scale_table(6)
_LOW_5 = _table(lambda v: _FIVE_BIT[v & 0x1F])
_HIGH_5 = _table(lambda v: _FIVE_BIT[v >> 3])
# The green bits are split over both bytes: the top 3 are in the low bits of the high byte, the bottom 3 in the top of the low byte
_GREEN_FROM_HIGH = _table(lambda v: (v & 0x07) << 3)
_GREEN_FROM_LOW = _table(lambda v: v >> 5)
_INVERT = bytes(255 - value for value in range(256))


def decode_pixels(color_format, width, height, data):
    """Converts a rectangle in the display's pixel format to RGB bytes. @return None for an unknown format or a wrong amount of data"""
    if color_format == FORMAT_RGB888:
        bytes_per_pixel = 3
    elif color_format == FORMAT_GRAYSCALE8:
        bytes_per_pixel = 1
    elif color_format in (FORMAT_RGB565, FORMAT_RGB565_SWAPPED, FORMAT_BGR565, FORMAT_BGR565_SWAPPED):
        bytes_per_pixel = 2
    else:
        return None
    if len(data) != width * height * bytes_per_pixel:
        return None

    if color_format == FORMAT_RGB888:
        return bytes(data)
    data = bytes(data)
    if color_format == FORMAT_GRAYSCALE8:
        planes = (data, data, data)
    else:
        if color_format in (FORMAT_RGB565_SWAPPED, FORMAT_BGR565_SWAPPED):
            low, high = data[1::2], data[0::2]
        else:
            low, high = data[0::2], data[1::2]
        upper = high.translate(_HIGH_5)
        lower = low.translate(_LOW_5)
        # The sum of both halves is the 6 bit green value, which then gets scaled to 8 bits
        green = bytes(a | b for a, b in zip(high.translate(_GREEN_FROM_HIGH), low.translate(_GREEN_FROM_LOW)))
        green = green.translate(_SIX_BIT)
        planes = (lower, green, upper) if color_format in (FORMAT_BGR565, FORMAT_BGR565_SWAPPED) else (upper, green, lower)
    pixels = bytearray(width * height * 3)
    for channel, plane in enumerate(planes):
        pixels[channel::3] = plane
    return bytes(pixels)


def rotate_pixels(pixels, width, height, turns):
    """Turns RGB bytes clockwise by quarter turns. @return (pixels, width, height)"""
    turns &= 3
    if turns == 0:
        return pixels, width, height
    rotated = bytearray(len(pixels))
    if turns == 2:
        for channel in range(3):
            rotated[channel::3] = pixels[channel::3][::-1]
        return rotated, width, height
    row = height * 3
    for x in range(width):
        # A clockwise turn makes column x row x, read from the bottom. A counterclockwise turn reads column width - 1 - x from the top
        column = x if turns == 1 else width - 1 - x
        for channel in range(3):
            values = pixels[column * 3 + channel::width * 3]
            rotated[x * row + channel:(x + 1) * row:3] = values[::-1] if turns == 1 else values
    return rotated, height, width


def encode_png(pixels, width, height, level=1):
    """@return the RGB bytes as a PNG file"""
    stride = width * 3
    raw = b"".join(b"\x00" + bytes(pixels[y * stride:(y + 1) * stride]) for y in range(height))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(raw, level)) + chunk(b"IEND", b"")


ORIENTATION_ROTATION_MASK = 0x03
ORIENTATION_SOFTWARE = 0x04
ORIENTATION_MASK = ORIENTATION_ROTATION_MASK | ORIENTATION_SOFTWARE


def undo_quarter_turns(x, y, width, height, turns):
    """Converts a point of an image that was rotated clockwise by quarter turns to the point of the image before.
    @param width, height: the size of the rotated image
    @return (x, y, width, height) of the image before the turns"""
    for _ in range(turns & 3):
        x, y, width, height = y, width - 1 - x, height, width
    return x, y, width, height


def key_codepoint(key, shift):
    """@return the codepoint of a key label of a key event, or 0 when the key has none"""
    if key in CODEPOINTS:
        return CODEPOINTS[key]
    if key.startswith("Numpad ") and len(key) == 8:
        key = key[-1]
    if len(key) != 1 or ord(key) < 32 or ord(key) == 0x7F:
        return 0
    if key.isalpha():
        return ord(key.upper() if shift else key.lower())
    return ord(SHIFTED.get(key, key) if shift else key)


class RemoteSession:
    """Owns the connection. One thread reads and writes, so the TLS socket is never used concurrently."""

    def __init__(self, connection):
        self.connection = connection
        self.events = queue.Queue()
        self.outgoing = queue.Queue()
        self.closed = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        self.thread.start()

    def close(self):
        self.closed.set()

    def send(self, frame_type, payload=b""):
        self.outgoing.put((frame_type, payload))

    def set_inputs(self, mask):
        self.send(shell.FRAME_INPUT_ENABLE, bytes([mask]))

    def send_key(self, codepoint, pressed, ctrl=False, alt=False):
        flags = (1 if pressed else 0) | (2 if ctrl else 0) | (4 if alt else 0)
        self.send(shell.FRAME_INPUT_KEY, struct.pack(">IB", codepoint, flags))

    def send_touch(self, points):
        """Sends all points that are touched now, as (x, y) pairs. An empty list releases everything"""
        points = points[:TOUCH_POINTS_MAX]
        payload = bytes([len(points)]) + b"".join(struct.pack(">HH", max(x, 0), max(y, 0)) for x, y in points)
        self.send(shell.FRAME_INPUT_TOUCH, payload)

    def _run(self):
        connection = self.connection
        connection.socket.settimeout(IO_POLL_SECONDS)
        try:
            while not self.closed.is_set():
                try:
                    if not connection.receive():
                        self.events.put(("closed", "the device closed the connection"))
                        return
                except socket.timeout:
                    pass
                while (frame := connection.pop_frame()) is not None:
                    self.events.put(("frame", frame))
                while True:
                    try:
                        frame_type, payload = self.outgoing.get_nowait()
                    except queue.Empty:
                        break
                    connection.socket.sendall(struct.pack(">BH", frame_type, len(payload)) + payload)
        except (OSError, ValueError) as error:
            self.events.put(("closed", f"connection lost: {error}"))
        finally:
            connection.close()


def parse_state(payload):
    """@return (width, height, color_format, swap_xy, mirror_x, mirror_y, invert, on, orientation), or None for a malformed payload.
    The size is that of the pixels that the device draws. The orientation describes the UI: bits 0 and 1 are its rotation
    in quarter turns clockwise, and bit 2 is set when the pixels were rotated in software."""
    if len(payload) != 11:
        return None
    width, height, color_format, swap_xy, mirror_x, mirror_y, invert, on, orientation = struct.unpack(">HHBBBBBBB", payload)
    return width, height, color_format, bool(swap_xy), bool(mirror_x), bool(mirror_y), bool(invert), bool(on), orientation & ORIENTATION_MASK


def parse_rect(color_format, payload):
    """@return (x, y, width, height, pixels) with RGB pixels, or None for a malformed or unsupported rectangle"""
    if len(payload) < 9:
        return None
    x, y, width, height, flags = struct.unpack(">HHHHB", payload[:9])
    data = payload[9:]
    if flags & RECT_FLAG_DEFLATE:
        try:
            data = zlib.decompress(data)
        except zlib.error:
            return None
    pixels = decode_pixels(color_format, width, height, data) if width * height > 0 else None
    return None if pixels is None else (x, y, width, height, pixels)


class Frame:
    """The RGB pixels that the device draws"""

    def __init__(self, width, height):
        self.width, self.height = width, height
        self.pixels = bytearray(width * height * 3)

    def paste(self, x, y, width, height, pixels):
        """Copies a rectangle into the frame, clipped to its bounds"""
        visible = min(width, self.width - x)
        if visible <= 0:
            return
        for row in range(min(height, self.height - y)):
            start = ((y + row) * self.width + x) * 3
            source = row * width * 3
            self.pixels[start:start + visible * 3] = pixels[source:source + visible * 3]


def run_viewer(session, first_state, title, appearance="system"):
    """Shows the window until it is closed or the connection drops"""
    from _flet_theme import apply_theme, ft

    width, height, color_format, _, _, _, invert, on, orientation = first_state

    class Viewer:

        def __init__(self, page):
            self.page = page
            self.frame = Frame(width, height)
            self.invert, self.on = invert, on
            # What the device reports about the UI, and the quarter turns that the user added with the rotate button
            self.orientation = orientation
            self.manual_turns = 0
            self.dirty = True
            self.closed = False
            # Keyboard and touch are enabled when the session starts, see below
            self.inputs = DEFAULT_INPUTS
            # Touch: the position of the pressed pointer in device pixels, and the modifier keys that add a second finger
            self.pointer_position = None
            self.modifiers = set()
            self.held_keys = {}
            self.sent_points = []
            self.zoom = 100

            page.title = title
            apply_theme(page, {"dark": ft.ThemeMode.DARK, "light": ft.ThemeMode.LIGHT}.get(appearance, ft.ThemeMode.SYSTEM))
            page.padding = WINDOW_MARGIN
            page.spacing = 0
            page.window.on_event = self.window_event
            page.window.min_width = TOOLBAR_WIDTH + MIN_AREA_WIDTH + 3 * WINDOW_MARGIN
            page.window.min_height = MIN_AREA_HEIGHT + 2 * WINDOW_MARGIN
            # When the viewer last resized the window itself
            self.own_resize_time = 0.0

            self.input_buttons = {
                INPUT_KEYBOARD: self.tool_button(ft.Icons.KEYBOARD, "Keyboard input", lambda _e: self.toggle_input(INPUT_KEYBOARD)),
                INPUT_TOUCH: self.tool_button(ft.Icons.TOUCH_APP, "Touch input", lambda _e: self.toggle_input(INPUT_TOUCH)),
            }
            self.zoom_in_button = self.tool_button(ft.Icons.ZOOM_IN, "Zoom in", lambda _e: self.step_zoom(1))
            self.zoom_label = ft.Text("100%", size=12, text_align=ft.TextAlign.CENTER)
            self.zoom_out_button = self.tool_button(ft.Icons.ZOOM_OUT, "Zoom out", lambda _e: self.step_zoom(-1))
            # Only used for messages: nothing is shown while all is well
            self.status = ft.Text("", size=11, color=ft.Colors.ERROR, text_align=ft.TextAlign.CENTER, width=TOOLBAR_WIDTH - 8)
            self.toolbar = toolbar = ft.Container(
                width=TOOLBAR_WIDTH, bgcolor=ft.Colors.SURFACE_CONTAINER_LOW, border_radius=16,
                padding=ft.Padding.symmetric(vertical=8),
                content=ft.Column([
                    *self.input_buttons.values(),
                    ft.Container(height=12),
                    self.zoom_in_button, self.zoom_label, self.zoom_out_button,
                    ft.Container(height=12),
                    self.tool_button(ft.Icons.ROTATE_RIGHT, "Rotate the view", lambda _e: self.rotate_view()),
                    self.tool_button(ft.Icons.PHOTO_CAMERA_OUTLINED, "Save a screenshot", lambda _e: self.take_screenshot()),
                    self.status,
                ], spacing=4, horizontal_alignment=ft.CrossAxisAlignment.CENTER, scroll=ft.ScrollMode.AUTO),
            )
            self.refresh_input_buttons()

            self.image = ft.Image(src=self.png(), fit=ft.BoxFit.FILL, filter_quality=ft.FilterQuality.NONE,
                                  gapless_playback=True, left=0, top=0)
            self.touch_layer = ft.Stack([], left=0, top=0)
            self.screen = ft.Stack([self.image, self.touch_layer], clip_behavior=ft.ClipBehavior.HARD_EDGE)
            self.gestures = ft.GestureDetector(
                content=ft.Container(self.screen, bgcolor=ft.Colors.BLACK),
                mouse_cursor=ft.MouseCursor.PRECISE, drag_interval=0,
                on_pan_down=lambda e: self.pointer(e.local_position, True),
                on_pan_update=lambda e: self.pointer(e.local_position, True),
                on_pan_end=lambda _e: self.pointer(None, False),
                on_pan_cancel=lambda _e: self.pointer(None, False),
            )
            # The image is centered when the area is larger, e.g. for a display smaller than the minimum window size
            self.keys = ft.KeyboardListener(
                content=self.gestures,
                autofocus=True,
                on_key_down=lambda e: self.key(e.key, True),
                on_key_repeat=lambda e: self.key(e.key, True),
                on_key_up=lambda e: self.key(e.key, False),
            )
            # The image is centered when the area is larger, e.g. for a display smaller than the minimum window size
            self.area = ft.Container(self.keys, alignment=ft.Alignment.CENTER, expand=True,
                                     size_change_interval=RESIZE_INTERVAL_MS, on_size_change=self.area_resized)
            page.add(ft.Row([toolbar, self.area], spacing=WINDOW_MARGIN, expand=True,
                            vertical_alignment=ft.CrossAxisAlignment.STRETCH))
            self.resize_screen()
            page.run_task(self.poll)

        def tool_button(self, icon, tooltip, on_click):
            def clicked(event):
                on_click(event)
                self.page.run_task(self.keys.focus)
            return ft.IconButton(icon, tooltip=tooltip, on_click=clicked)

        def window_event(self, event):
            if event.type == ft.WindowEventType.BLUR:
                self.release_all()
            elif event.type == ft.WindowEventType.CLOSE:
                self.closed = True
                session.close()

        def toggle_input(self, bit):
            self.inputs ^= bit
            session.set_inputs(self.inputs)
            if not self.inputs & INPUT_TOUCH:
                self.pointer_position = None
                self.sent_points = []
                self.show_touch_marks([])
            self.refresh_input_buttons()

        def refresh_input_buttons(self):
            """An enabled input is highlighted, a disabled one is dimmed"""
            for bit, button in self.input_buttons.items():
                enabled = bool(self.inputs & bit)
                button.bgcolor = ft.Colors.PRIMARY_CONTAINER if enabled else None
                button.icon_color = ft.Colors.ON_PRIMARY_CONTAINER if enabled else ft.Colors.OUTLINE

        def displayed_pixels(self):
            """The image of the device as it is shown, at its own size. @return (pixels, width, height)"""
            pixels = self.frame.pixels
            # The mirror flags are not applied: the panel mirrors to compensate for its own scan direction,
            # so the pixels that draw calls carry already show the intended image
            if not self.on:
                pixels = bytes(len(pixels))
            elif self.invert:
                pixels = bytes(pixels).translate(_INVERT)
            return rotate_pixels(pixels, self.frame.width, self.frame.height, self.view_turns())

        def png(self, level=1):
            return encode_png(*self.displayed_pixels(), level=level)

        def ui_rotation(self):
            return self.orientation & ORIENTATION_ROTATION_MASK

        def view_turns(self):
            """Quarter turns clockwise that are applied to the pixels of the device: those that undo the rotation of the
            display driver's pixels, which makes the UI upright, and those of the rotate button"""
            software = self.ui_rotation() if self.orientation & ORIENTATION_SOFTWARE else 0
            return (software + self.manual_turns) & 3

        def view_size(self):
            """The size of the image as it is shown"""
            if self.view_turns() & 1:
                return self.frame.height, self.frame.width
            return self.frame.width, self.frame.height

        def native_position(self, x, y):
            """Converts a position on the shown image to the one that the touch device reports.
            LVGL maps positions of the touch device, which has the native orientation of the display, to the UI
            by rotating them clockwise by the rotation of the UI. This undoes the rotate button first and then that."""
            width, height = self.view_size()
            x, y, width, height = undo_quarter_turns(x, y, width, height, self.manual_turns)
            x, y, _, _ = undo_quarter_turns(x, y, width, height, self.ui_rotation())
            return x, y

        def take_screenshot(self):
            """Saves the image of the device without zoom to the current folder"""
            path = os.path.abspath(datetime.datetime.now().strftime("screenshot %Y-%m-%d %H-%M-%S.png"))
            try:
                with open(path, "wb") as file:
                    file.write(self.png(level=9))
            except OSError as error:
                self.show_message(f"Screenshot failed: {error}")
                return
            self.show_message(f"Saved {os.path.basename(path)}")
            print(f"Saved {path}", flush=True)

        def show_message(self, text):
            self.page.show_dialog(ft.SnackBar(ft.Text(text), duration=ft.Duration(seconds=3)))

        def factor(self):
            """Logical pixels of the window per pixel of the device image"""
            return self.zoom / 100

        def scaled_size(self):
            width, height = self.view_size()
            return max(round(width * self.factor()), 1), max(round(height * self.factor()), 1)

        def resize_screen(self, fit_window=True):
            """Sizes the image to the zoom and the rotation, and the window to the image unless the user sized it"""
            image_width, image_height = self.scaled_size()
            for control in (self.image, self.screen, self.touch_layer):
                control.width, control.height = image_width, image_height
            if fit_window:
                chrome_width, chrome_height = self.chrome()
                self.own_resize_time = time.monotonic()
                self.page.window.width = TOOLBAR_WIDTH + max(image_width, MIN_AREA_WIDTH) + 3 * WINDOW_MARGIN + chrome_width
                self.page.window.height = max(image_height, MIN_AREA_HEIGHT) + 2 * WINDOW_MARGIN + chrome_height
            self.show_touch_marks(self.touch_points())
            self.dirty = True
            self.page.update()

        def area_resized(self, event):
            """Scales the image proportionally to a window that the user resizes"""
            if time.monotonic() - self.own_resize_time < OWN_RESIZE_SECONDS:
                return
            view_width, view_height = self.view_size()
            percent = min(event.width / view_width, event.height / view_height) * 100
            if abs(percent - self.zoom) >= 0.5:
                self.set_zoom(percent, fit_window=False)

        def chrome(self):
            """The size of the window's frame and title bar: the difference between the window and its content"""
            window, page = self.page.window, self.page
            if window.width and window.height and page.width and page.height:
                return max(window.width - page.width, 0), max(window.height - page.height, 0)
            return 0, 0

        def rotate_view(self):
            """Turns the shown image a quarter clockwise, on top of what the device reports about its UI"""
            self.manual_turns = (self.manual_turns + 1) & 3
            self.pointer_position = None
            self.sent_points = []
            self.resize_screen()

        def step_zoom(self, direction):
            """Zooms to the next step of ZOOM_STEP_PERCENT, also from a zoom that fits a resized window"""
            steps = self.zoom / ZOOM_STEP_PERCENT
            steps = math.floor(steps + 1e-6) + 1 if direction > 0 else math.ceil(steps - 1e-6) - 1
            self.set_zoom(steps * ZOOM_STEP_PERCENT)

        def set_zoom(self, percent, fit_window=True):
            self.zoom = min(max(percent, ZOOM_MIN_PERCENT), ZOOM_MAX_PERCENT)
            self.zoom_label.value = f"{round(self.zoom)}%"
            self.zoom_in_button.disabled = self.zoom >= ZOOM_MAX_PERCENT
            self.zoom_out_button.disabled = self.zoom <= ZOOM_MIN_PERCENT
            self.resize_screen(fit_window)

        def frame_position(self, position):
            """The pixel of the device image under the pointer, regardless of the zoom"""
            width, height = self.view_size()
            x = min(max(int(position.x / self.factor()), 0), width - 1)
            y = min(max(int(position.y / self.factor()), 0), height - 1)
            return x, y

        def touch_points(self):
            """The fingers that are down: the pointer, and a second finger when Ctrl or Shift is held.
            Ctrl mirrors the pointer around the center of the image, which pinches or spreads.
            Shift keeps a fixed distance to the pointer, which drags with two fingers."""
            if self.pointer_position is None:
                return []
            x, y = self.pointer_position
            view_width, view_height = self.view_size()
            max_x, max_y = view_width - 1, view_height - 1
            points = [(x, y)]
            if self.modifiers & set(CONTROL_KEYS):
                points.append((max_x - x, max_y - y))
            elif self.modifiers & set(SHIFT_KEYS):
                second_x = x + TWO_FINGER_SPACING
                points.append((second_x if second_x <= max_x else max(x - TWO_FINGER_SPACING, 0), y))
            return points

        def send_touch_points(self):
            """Sends the fingers when they changed, and shows them on the image"""
            points = self.touch_points()
            self.show_touch_marks(points)
            self.touch_layer.update()
            native = [self.native_position(x, y) for x, y in points]
            if self.inputs & INPUT_TOUCH and native != self.sent_points:
                session.send_touch(native)
                self.sent_points = native

        def show_touch_marks(self, points):
            factor = self.factor()
            self.touch_layer.controls = [
                ft.Container(left=(x + 0.5) * factor - TOUCH_MARK_RADIUS, top=(y + 0.5) * factor - TOUCH_MARK_RADIUS,
                             width=2 * TOUCH_MARK_RADIUS, height=2 * TOUCH_MARK_RADIUS, shape=ft.BoxShape.CIRCLE,
                             border=ft.Border.all(2, ft.Colors.PRIMARY))
                for x, y in points
            ]

        def release_all(self):
            """Releases keys, fingers and modifiers, because releases that happen in another window never arrive"""
            for codepoint in self.held_keys.values():
                session.send_key(codepoint, False)
            self.held_keys.clear()
            self.modifiers.clear()
            self.pointer_position = None
            self.send_touch_points()

        def pointer(self, position, pressed):
            if not self.inputs & INPUT_TOUCH:
                return
            self.pointer_position = self.frame_position(position) if pressed else None
            self.send_touch_points()

        def key(self, key, pressed):
            if key in CONTROL_KEYS + SHIFT_KEYS + ALT_KEYS:
                (self.modifiers.add if pressed else self.modifiers.discard)(key)
                if self.pointer_position is not None:
                    self.send_touch_points()
            if self.inputs & INPUT_KEYBOARD:
                # The release must match the press, even when the modifiers changed in between
                if pressed:
                    codepoint = self.held_keys.get(key) or key_codepoint(key, bool(self.modifiers & set(SHIFT_KEYS)))
                    if codepoint:
                        self.held_keys[key] = codepoint
                else:
                    codepoint = self.held_keys.pop(key, 0)
                if codepoint:
                    session.send_key(codepoint, pressed, bool(self.modifiers & set(CONTROL_KEYS)),
                                     bool(self.modifiers & set(ALT_KEYS)))

        def apply_state(self, state):
            new_width, new_height, _, _, _, _, self.invert, self.on, new_orientation = state
            resized = (new_width, new_height) != (self.frame.width, self.frame.height) or new_orientation != self.orientation
            self.orientation = new_orientation
            if (new_width, new_height) != (self.frame.width, self.frame.height):
                self.frame = Frame(new_width, new_height)
            if resized:
                self.resize_screen()
            self.dirty = True

        def handle_events(self):
            for _ in range(MAX_EVENTS_PER_POLL):
                try:
                    kind, value = session.events.get_nowait()
                except queue.Empty:
                    return
                if kind == "closed":
                    self.status.value = value
                    self.inputs = 0
                    self.refresh_input_buttons()
                    self.page.update()
                    continue
                frame_type, payload = value
                if frame_type == shell.FRAME_REMOTE_RECT:
                    rect = parse_rect(color_format, payload)
                    if rect is not None:
                        self.frame.paste(*rect)
                        self.dirty = True
                elif frame_type == shell.FRAME_REMOTE_STATE:
                    state = parse_state(payload)
                    if state is not None:
                        self.apply_state(state)
                elif frame_type == shell.FRAME_FAIL:
                    self.status.value = payload.decode("utf-8", errors="replace")
                    self.page.update()

        async def poll(self):
            loop = asyncio.get_running_loop()
            last_redraw = 0.0
            while not self.closed:
                self.handle_events()
                now = loop.time()
                if self.dirty and now - last_redraw >= REDRAW_SECONDS:
                    self.dirty = False
                    last_redraw = now
                    self.image.src = self.png()
                    self.image.update()
                await asyncio.sleep(POLL_SECONDS)

    session.start()
    session.set_inputs(DEFAULT_INPUTS)
    ft.run(Viewer)
    session.close()
