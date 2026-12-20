#include "EvdevInput.h"

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/drivers/mouse.h>
#include <tactility/drivers/touch.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/time.h>

#include <linux/input.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iterator>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace linux_desktop {

namespace {

constexpr auto* TAG = "EvdevInput";
constexpr auto* INPUT_PATH = "/dev/input";
constexpr size_t MAX_DEVICES = 16;
constexpr size_t KEY_QUEUE_CAPACITY = 32;
// FreeRTOS tasks must not block in system calls, as that stops the scheduler, so the devices are polled
constexpr uint32_t POLL_INTERVAL_MS = 10;
constexpr uint32_t RESCAN_INTERVAL_MS = 2000;

// The characters of the US layout, by key code. The first unprintable key code is KEY_LEFTSHIFT.
constexpr char NORMAL_KEYS[] =
    "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0" "asdfghjkl;'`" "\0" "\\zxcvbnm,./" "\0\0\0" " ";
constexpr char SHIFTED_KEYS[] =
    "\0\0" "!@#$%^&*()_+" "\0\0" "QWERTYUIOP{}" "\0\0" "ASDFGHJKL:\"~" "\0" "|ZXCVBNM<>?" "\0\0\0" " ";
constexpr size_t KEY_TABLE_SIZE = sizeof(NORMAL_KEYS) - 1;

enum DeviceKind : uint8_t {
    KIND_TOUCH = 1 << 0,
    KIND_MOUSE = 1 << 1,
    KIND_KEYBOARD = 1 << 2,
};

struct InputDevice {
    int fd = -1;
    char name[16] = {};
    uint8_t kinds = 0;
    int32_t x_min = 0;
    int32_t x_max = 1;
    int32_t y_min = 0;
    int32_t y_max = 1;

    // What this device holds, so a removal releases only its own input
    bool touch_pressed = false;
    uint8_t mouse_buttons = 0;
    uint8_t modifiers = 0;
    /** The key that each pressed key code reported, so that its release reports the same key */
    uint32_t pressed_keys[KEY_MAX + 1] = {};
};

struct EvdevState {
    // A FreeRTOS mutex, as a task that blocks on an OS mutex stops the scheduler
    Mutex mutex {};
    InputDevice devices[MAX_DEVICES];
    uint16_t width = 0;
    uint16_t height = 0;

    int32_t touch_x = 0;
    int32_t touch_y = 0;
    bool touch_pressed = false;

    int32_t mouse_dx = 0;
    int32_t mouse_dy = 0;
    uint8_t mouse_buttons = 0;

    uint8_t modifiers = 0;
    KeyboardKeyData key_queue[KEY_QUEUE_CAPACITY] = {};
    size_t key_head = 0;
    size_t key_count = 0;

    Thread* thread = nullptr;
    EvdevChangedCallback on_changed = nullptr;

    EvdevState() {
        mutex_construct(&mutex);
    }
};

struct Lock {
    Mutex& mutex;

    explicit Lock(Mutex& mutex) : mutex(mutex) {
        mutex_lock(&mutex);
    }

    ~Lock() {
        mutex_unlock(&mutex);
    }
};

EvdevState& state() {
    static EvdevState* instance = tt::newObject<EvdevState>();
    check(instance != nullptr);
    return *instance;
}

bool test_bit(const unsigned long* bits, unsigned int bit) {
    constexpr unsigned int BITS_PER_LONG = sizeof(unsigned long) * 8;
    return (bits[bit / BITS_PER_LONG] >> (bit % BITS_PER_LONG)) & 1UL;
}

uint8_t classify(int fd, InputDevice* device) {
    constexpr unsigned int BITS_PER_LONG = sizeof(unsigned long) * 8;
    unsigned long key_bits[KEY_MAX / BITS_PER_LONG + 1] = {};
    unsigned long rel_bits[REL_MAX / BITS_PER_LONG + 1] = {};
    unsigned long abs_bits[ABS_MAX / BITS_PER_LONG + 1] = {};
    unsigned long properties[INPUT_PROP_MAX / BITS_PER_LONG + 1] = {};
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits);
    ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits);
    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits);
    ioctl(fd, EVIOCGPROP(sizeof(properties)), properties);

    uint8_t kinds = 0;
    // Touchpads report absolute positions too, but only touchscreens are direct input devices
    if (test_bit(abs_bits, ABS_X) && test_bit(abs_bits, ABS_Y) && test_bit(properties, INPUT_PROP_DIRECT)) {
        input_absinfo x = {};
        input_absinfo y = {};
        if (ioctl(fd, EVIOCGABS(ABS_X), &x) == 0 && ioctl(fd, EVIOCGABS(ABS_Y), &y) == 0 && x.maximum > x.minimum && y.maximum > y.minimum) {
            device->x_min = x.minimum;
            device->x_max = x.maximum;
            device->y_min = y.minimum;
            device->y_max = y.maximum;
            kinds |= KIND_TOUCH;
        }
    }
    if (test_bit(rel_bits, REL_X) && test_bit(rel_bits, REL_Y) && test_bit(key_bits, BTN_LEFT)) {
        kinds |= KIND_MOUSE;
    }
    if (test_bit(key_bits, KEY_A) && test_bit(key_bits, KEY_Z) && test_bit(key_bits, KEY_ENTER)) {
        kinds |= KIND_KEYBOARD;
    }
    return kinds;
}

/** Opens the event devices that aren't open yet. Call with the mutex held. */
void scan(EvdevState& evdev) {
    DIR* directory = opendir(INPUT_PATH);
    if (directory == nullptr) {
        return;
    }
    while (const dirent* entry = readdir(directory)) {
        if (strncmp(entry->d_name, "event", 5) != 0 || strlen(entry->d_name) >= sizeof(InputDevice::name)) {
            continue;
        }
        const bool known = std::any_of(std::begin(evdev.devices), std::end(evdev.devices), [entry](const InputDevice& device) {
            return device.fd >= 0 && strcmp(device.name, entry->d_name) == 0;
        });
        if (known) {
            continue;
        }
        InputDevice* slot = std::find_if(std::begin(evdev.devices), std::end(evdev.devices), [](const InputDevice& device) {
            return device.fd < 0;
        });
        if (slot == std::end(evdev.devices)) {
            break;
        }
        char path[64];
        snprintf(path, sizeof(path), "%s/%s", INPUT_PATH, entry->d_name);
        const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        InputDevice device;
        device.kinds = classify(fd, &device);
        if (device.kinds == 0) {
            close(fd);
            continue;
        }
        device.fd = fd;
        strcpy(device.name, entry->d_name);
        *slot = device;
        LOG_I(TAG, "Using %s:%s%s%s", path,
            (device.kinds & KIND_TOUCH) ? " touch" : "",
            (device.kinds & KIND_MOUSE) ? " mouse" : "",
            (device.kinds & KIND_KEYBOARD) ? " keyboard" : "");
    }
    closedir(directory);
}

void push_key(EvdevState& evdev, const KeyboardKeyData& data) {
    if (evdev.key_count == KEY_QUEUE_CAPACITY) {
        return;
    }
    evdev.key_queue[(evdev.key_head + evdev.key_count) % KEY_QUEUE_CAPACITY] = data;
    evdev.key_count++;
}

uint32_t to_key(uint16_t code, bool shift) {
    switch (code) {
        case KEY_ESC: return CODEPOINT_ESCAPE;
        case KEY_BACKSPACE: return CODEPOINT_BACKSPACE;
        case KEY_TAB: return CODEPOINT_TAB;
        case KEY_ENTER:
        case KEY_KPENTER: return CODEPOINT_ENTER;
        case KEY_DELETE: return CODEPOINT_DELETE;
        case KEY_LEFT: return CODEPOINT_ARROW_LEFT;
        case KEY_RIGHT: return CODEPOINT_ARROW_RIGHT;
        case KEY_UP: return CODEPOINT_ARROW_UP;
        case KEY_DOWN: return CODEPOINT_ARROW_DOWN;
        case KEY_HOME: return CODEPOINT_HOME;
        case KEY_END: return CODEPOINT_END;
        default:
            if (code < KEY_TABLE_SIZE) {
                return static_cast<uint8_t>(shift ? SHIFTED_KEYS[code] : NORMAL_KEYS[code]);
            }
            return 0;
    }
}

uint8_t to_modifier(uint16_t code) {
    switch (code) {
        case KEY_LEFTSHIFT:
        case KEY_RIGHTSHIFT: return KEYBOARD_MODIFIER_SHIFT;
        case KEY_LEFTCTRL:
        case KEY_RIGHTCTRL: return KEYBOARD_MODIFIER_CTRL;
        case KEY_LEFTALT:
        case KEY_RIGHTALT: return KEYBOARD_MODIFIER_ALT;
        default: return 0;
    }
}

int32_t scale(int32_t value, int32_t min, int32_t max, uint16_t size) {
    return std::clamp((value - min) * (size - 1) / (max - min), 0, size - 1);
}

/** Combines what the devices hold. Call with the mutex held. */
void update_held(EvdevState& evdev) {
    evdev.touch_pressed = false;
    evdev.mouse_buttons = 0;
    evdev.modifiers = 0;
    for (const InputDevice& device : evdev.devices) {
        evdev.touch_pressed = evdev.touch_pressed || device.touch_pressed;
        evdev.mouse_buttons |= device.mouse_buttons;
        evdev.modifiers |= device.modifiers;
    }
}

/** Releases what a removed device held, e.g. a key of a keyboard that disconnected. Call with the mutex held. */
void release_state(EvdevState& evdev, InputDevice& device) {
    device.touch_pressed = false;
    device.mouse_buttons = 0;
    device.modifiers = 0;
    for (uint32_t& key : device.pressed_keys) {
        if (key != 0) {
            KeyboardKeyData data = {};
            data.key = key;
            data.pressed = false;
            push_key(evdev, data);
            key = 0;
        }
    }
    update_held(evdev);
}

/** Applies an event. Call with the mutex held. */
void handle_event(EvdevState& evdev, InputDevice& device, const input_event& event) {
    if (event.type == EV_ABS && (device.kinds & KIND_TOUCH)) {
        if (event.code == ABS_X || event.code == ABS_MT_POSITION_X) {
            evdev.touch_x = scale(event.value, device.x_min, device.x_max, evdev.width);
        } else if (event.code == ABS_Y || event.code == ABS_MT_POSITION_Y) {
            evdev.touch_y = scale(event.value, device.y_min, device.y_max, evdev.height);
        }
    } else if (event.type == EV_REL && (device.kinds & KIND_MOUSE)) {
        if (event.code == REL_X) {
            evdev.mouse_dx += event.value;
        } else if (event.code == REL_Y) {
            evdev.mouse_dy += event.value;
        }
    } else if (event.type == EV_KEY) {
        // Auto repeat (value 2) is done by LVGL itself
        if (event.value == 2) {
            return;
        }
        const bool pressed = event.value == 1;
        if (event.code == BTN_TOUCH && (device.kinds & KIND_TOUCH)) {
            device.touch_pressed = pressed;
            update_held(evdev);
        } else if (event.code >= BTN_LEFT && event.code <= BTN_MIDDLE && (device.kinds & KIND_MOUSE)) {
            const uint8_t bit = 1 << (event.code - BTN_LEFT);
            device.mouse_buttons = pressed ? (device.mouse_buttons | bit) : (device.mouse_buttons & ~bit);
            update_held(evdev);
        } else if ((device.kinds & KIND_KEYBOARD) && event.code <= KEY_MAX) {
            const uint8_t modifier = to_modifier(event.code);
            if (modifier != 0) {
                device.modifiers = pressed ? (device.modifiers | modifier) : (device.modifiers & ~modifier);
                update_held(evdev);
                return;
            }
            KeyboardKeyData data = {};
            data.pressed = pressed;
            data.modifiers = evdev.modifiers;
            data.ctrl = (evdev.modifiers & KEYBOARD_MODIFIER_CTRL) != 0;
            data.alt = (evdev.modifiers & KEYBOARD_MODIFIER_ALT) != 0;
            if (pressed) {
                data.key = to_key(event.code, (evdev.modifiers & KEYBOARD_MODIFIER_SHIFT) != 0);
                device.pressed_keys[event.code] = data.key;
            } else {
                data.key = device.pressed_keys[event.code];
                device.pressed_keys[event.code] = 0;
            }
            if (data.key != 0) {
                push_key(evdev, data);
            }
        }
    }
}

/** The kinds of the open devices. Call with the mutex held. */
EvdevDevices get_kinds(const EvdevState& evdev) {
    EvdevDevices found;
    for (const InputDevice& device : evdev.devices) {
        found.touch = found.touch || (device.kinds & KIND_TOUCH);
        found.mouse = found.mouse || (device.kinds & KIND_MOUSE);
        found.keyboard = found.keyboard || (device.kinds & KIND_KEYBOARD);
    }
    return found;
}

bool operator!=(const EvdevDevices& a, const EvdevDevices& b) {
    return a.touch != b.touch || a.mouse != b.mouse || a.keyboard != b.keyboard;
}

int32_t reader_main(void*) {
    auto& evdev = state();
    TickType_t last_scan = get_ticks();
    EvdevDevices reported;
    {
        Lock lock(evdev.mutex);
        reported = get_kinds(evdev);
    }
    while (true) {
        delay_millis(POLL_INTERVAL_MS);
        pollfd fds[MAX_DEVICES];
        size_t indices[MAX_DEVICES];
        nfds_t count = 0;
        EvdevDevices current;
        {
            Lock lock(evdev.mutex);
            if (get_ticks() - last_scan > millis_to_ticks(RESCAN_INTERVAL_MS)) {
                scan(evdev);
                last_scan = get_ticks();
            }
            current = get_kinds(evdev);
            for (size_t i = 0; i < MAX_DEVICES; i++) {
                if (evdev.devices[i].fd >= 0) {
                    fds[count] = { evdev.devices[i].fd, POLLIN, 0 };
                    indices[count] = i;
                    count++;
                }
            }
        }
        // Outside of the lock, as the callback adds and removes devices that read the state
        if (current != reported) {
            reported = current;
            if (evdev.on_changed != nullptr) {
                evdev.on_changed(current);
            }
        }
        if (poll(fds, count, 0) <= 0) {
            continue;
        }

        Lock lock(evdev.mutex);
        for (nfds_t i = 0; i < count; i++) {
            if (fds[i].revents == 0) {
                continue;
            }
            InputDevice& device = evdev.devices[indices[i]];
            input_event events[32];
            const ssize_t length = read(device.fd, events, sizeof(events));
            if (length < 0 && errno != EAGAIN) {
                // Unplugged
                LOG_I(TAG, "Removed /dev/input/%s", device.name);
                release_state(evdev, device);
                close(device.fd);
                device = InputDevice();
                update_held(evdev);
                continue;
            }
            for (ssize_t e = 0; e < length / static_cast<ssize_t>(sizeof(input_event)); e++) {
                handle_event(evdev, device, events[e]);
            }
        }
    }
    return 0;
}

// region Drivers

error_t start(Device*) { return ERROR_NONE; }
error_t stop(Device*) { return ERROR_NONE; }

error_t touch_read_data(Device*, TickType_t) {
    return ERROR_NONE;
}

bool touch_get_touched_points(Device*, uint16_t* x, uint16_t* y, uint16_t* strength, uint8_t* point_count, uint8_t max_point_count) {
    auto& evdev = state();
    Lock lock(evdev.mutex);
    if (!evdev.touch_pressed || max_point_count == 0) {
        *point_count = 0;
        return false;
    }
    x[0] = static_cast<uint16_t>(evdev.touch_x);
    y[0] = static_cast<uint16_t>(evdev.touch_y);
    if (strength != nullptr) {
        strength[0] = 0xFFFF;
    }
    *point_count = 1;
    return true;
}

const TouchApi evdev_touch_api = {
    .enter_sleep = nullptr,
    .exit_sleep = nullptr,
    .read_data = touch_read_data,
    .get_touched_points = touch_get_touched_points,
    .set_swap_xy = nullptr,
    .get_swap_xy = nullptr,
    .set_mirror_x = nullptr,
    .get_mirror_x = nullptr,
    .set_mirror_y = nullptr,
    .get_mirror_y = nullptr,
};

error_t mouse_read_delta(Device*, int32_t* out_dx, int32_t* out_dy) {
    auto& evdev = state();
    Lock lock(evdev.mutex);
    *out_dx = evdev.mouse_dx;
    *out_dy = evdev.mouse_dy;
    evdev.mouse_dx = 0;
    evdev.mouse_dy = 0;
    return ERROR_NONE;
}

error_t mouse_get_button_pressed(Device*, uint8_t index, bool* out_pressed) {
    auto& evdev = state();
    Lock lock(evdev.mutex);
    *out_pressed = (evdev.mouse_buttons & (1 << index)) != 0;
    return ERROR_NONE;
}

const MouseApi evdev_mouse_api = {
    .button_count = 3,
    .read_delta = mouse_read_delta,
    .get_button_pressed = mouse_get_button_pressed,
    .read_wheel = nullptr,
};

error_t keyboard_read_key(Device*, KeyboardKeyData* data) {
    auto& evdev = state();
    Lock lock(evdev.mutex);
    if (evdev.key_count == 0) {
        *data = {};
        return ERROR_NONE;
    }
    *data = evdev.key_queue[evdev.key_head];
    evdev.key_head = (evdev.key_head + 1) % KEY_QUEUE_CAPACITY;
    evdev.key_count--;
    data->continue_reading = evdev.key_count > 0;
    return ERROR_NONE;
}

const KeyboardApi evdev_keyboard_api = {
    .capabilities = 0,
    .read_key = keyboard_read_key,
    .get_backlight = nullptr,
};

// endregion

} // namespace

EvdevDevices evdev_input_start(uint16_t width, uint16_t height, EvdevChangedCallback on_changed) {
    auto& evdev = state();
    EvdevDevices found;
    {
        Lock lock(evdev.mutex);
        evdev.width = width;
        evdev.height = height;
        evdev.on_changed = on_changed;
        scan(evdev);
        found = get_kinds(evdev);
    }
    evdev.thread = thread_alloc_full("evdev", 8192, reader_main, nullptr, -1);
    if (evdev.thread == nullptr || thread_start(evdev.thread) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start the input thread");
    }
    return found;
}

} // namespace linux_desktop

extern "C" {

Driver evdev_touch_driver = {
    .name = "evdev-touch",
    .compatible = (const char*[]) { "tactility,evdev-touch", nullptr },
    .start_device = linux_desktop::start,
    .stop_device = linux_desktop::stop,
    .probe = nullptr,
    .api = &linux_desktop::evdev_touch_api,
    .device_type = &TOUCH_TYPE,
    .internal = nullptr,
};

Driver evdev_mouse_driver = {
    .name = "evdev-mouse",
    .compatible = (const char*[]) { "tactility,evdev-mouse", nullptr },
    .start_device = linux_desktop::start,
    .stop_device = linux_desktop::stop,
    .probe = nullptr,
    .api = &linux_desktop::evdev_mouse_api,
    .device_type = &MOUSE_TYPE,
    .internal = nullptr,
};

Driver evdev_keyboard_driver = {
    .name = "evdev-keyboard",
    .compatible = (const char*[]) { "tactility,evdev-keyboard", nullptr },
    .start_device = linux_desktop::start,
    .stop_device = linux_desktop::stop,
    .probe = nullptr,
    .api = &linux_desktop::evdev_keyboard_api,
    .device_type = &KEYBOARD_TYPE,
    .internal = nullptr,
};

}
