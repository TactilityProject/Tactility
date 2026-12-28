// SPDX-License-Identifier: Apache-2.0
#ifdef __linux__

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/gpio.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/gpio_descriptor.h>
#include <tactility/drivers/linux_gpio.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/std/vector.hpp>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <climits>
#include <linux/gpio.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define TAG "linux_gpio"

namespace {

constexpr auto* CONSUMER = "tactility";
constexpr int MAX_PINS = 256;

struct LinuxGpioInternal {
    Mutex mutex {};
    int chip_fd = -1;
    /** A line is requested by the first set_flags() call of its pin */
    int line_fds[MAX_PINS];

    LinuxGpioInternal() {
        mutex_construct(&mutex);
        for (int& fd : line_fds) {
            fd = -1;
        }
    }

    ~LinuxGpioInternal() {
        mutex_destruct(&mutex);
    }
};

#define GET_CONFIG(device) ((const LinuxGpioConfig*)(device)->config)

struct Watch {
    Device* device;
    int descriptor;
    /** The file name of the chip in its folder */
    const char* name;
};

/** Watches the folders of the chips, so a chip that appears, disappears or changes permissions is probed */
struct Watcher {
    Mutex mutex {};
    int fd = -1;
    tt::std::vector<Watch> watches {};

    Watcher() { mutex_construct(&mutex); }
};

Watcher& watcher() {
    static Watcher* instance = tt::newObject<Watcher>();
    check(instance != nullptr);
    return *instance;
}

constexpr uint32_t WATCH_MASK = IN_CREATE | IN_DELETE | IN_ATTRIB | IN_MOVED_TO | IN_MOVED_FROM;

int32_t watcher_main(void*) {
    auto& state = watcher();
    alignas(inotify_event) char buffer[sizeof(inotify_event) + NAME_MAX + 1];
    while (true) {
        const ssize_t length = read(state.fd, buffer, sizeof(buffer));
        if (length <= 0) {
            if (length < 0 && errno != EINTR) {
                LOG_E(TAG, "Failed to read inotify events: %s", strerror(errno));
                return -1;
            }
            continue;
        }
        mutex_lock(&state.mutex);
        for (ssize_t offset = 0; offset < length;) {
            const auto* event = reinterpret_cast<const inotify_event*>(buffer + offset);
            for (const auto& watch : state.watches) {
                // Events were lost when the queue overflowed
                if ((event->mask & IN_Q_OVERFLOW) != 0 || (watch.descriptor == event->wd && event->len > 0 && strcmp(event->name, watch.name) == 0)) {
                    device_hotplug_notify(watch.device);
                }
            }
            offset += static_cast<ssize_t>(sizeof(inotify_event) + event->len);
        }
        mutex_unlock(&state.mutex);
    }
}

/** Starts the task that reads the events on first use. It runs until the system stops */
error_t start_watcher(Watcher& state) {
    if (state.fd >= 0) {
        return ERROR_NONE;
    }
    const int fd = inotify_init1(IN_CLOEXEC);
    if (fd < 0) {
        LOG_E(TAG, "Failed to create inotify instance: %s", strerror(errno));
        return ERROR_RESOURCE;
    }
    auto* thread = thread_alloc_full("linux_gpio_watch", 4096, watcher_main, nullptr, -1);
    if (thread == nullptr) {
        close(fd);
        return ERROR_OUT_OF_MEMORY;
    }
    // A task that blocks in a system call keeps the CPU of the simulator, so it gets the priority of the idle task,
    // which then takes turns with it
    thread_set_priority(thread, THREAD_PRIORITY_NONE);
    state.fd = fd;
    if (thread_start(thread) != ERROR_NONE) {
        state.fd = -1;
        close(fd);
        thread_free(thread);
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}
#define GET_INTERNAL_FROM_DESCRIPTOR(descriptor) ((LinuxGpioInternal*)(descriptor)->controller_context)

error_t errno_to_error(int error) {
    switch (error) {
        case EBUSY:
            return ERROR_RESOURCE_BUSY;
        case EACCES:
        case EPERM:
            return ERROR_NOT_ALLOWED;
        case EINVAL:
            return ERROR_INVALID_ARGUMENT;
        default:
            return ERROR_RESOURCE;
    }
}

bool to_line_flags(gpio_flags_t flags, uint64_t* line_flags) {
    uint64_t result;
    // The kernel rejects input and output together. An output line reads back its level too.
    if (flags & GPIO_FLAG_DIRECTION_OUTPUT) {
        result = GPIO_V2_LINE_FLAG_OUTPUT;
    } else if (flags & GPIO_FLAG_DIRECTION_INPUT) {
        result = GPIO_V2_LINE_FLAG_INPUT;
    } else {
        return false;
    }

    if (flags & GPIO_FLAG_PULL_UP) {
        result |= GPIO_V2_LINE_FLAG_BIAS_PULL_UP;
    } else if (flags & GPIO_FLAG_PULL_DOWN) {
        result |= GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN;
    } else {
        result |= GPIO_V2_LINE_FLAG_BIAS_DISABLED;
    }

    *line_flags = result;
    return true;
}

/** Requests a line without changing its configuration, so it can be read. Call with the mutex held. */
int request_line_as_is(LinuxGpioInternal* internal, gpio_pin_t pin) {
    gpio_v2_line_request request = {};
    request.offsets[0] = pin;
    strncpy(request.consumer, CONSUMER, sizeof(request.consumer) - 1);
    request.num_lines = 1;
    if (ioctl(internal->chip_fd, GPIO_V2_GET_LINE_IOCTL, &request) != 0) {
        return -1;
    }
    internal->line_fds[pin] = request.fd;
    return request.fd;
}

} // namespace

extern "C" {

static error_t set_level(GpioDescriptor* descriptor, bool high) {
    auto* internal = GET_INTERNAL_FROM_DESCRIPTOR(descriptor);
    // Active low is tracked in software, like the other GPIO controllers
    const bool level = (descriptor->flags & GPIO_FLAG_ACTIVE_LOW) != 0 ? !high : high;

    mutex_lock(&internal->mutex);
    const int fd = internal->line_fds[descriptor->pin];
    error_t result = ERROR_INVALID_STATE;
    if (fd >= 0) {
        gpio_v2_line_values values = {};
        values.bits = level ? 1 : 0;
        values.mask = 1;
        result = ioctl(fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &values) == 0 ? ERROR_NONE : errno_to_error(errno);
    }
    mutex_unlock(&internal->mutex);
    return result;
}

static error_t get_level(GpioDescriptor* descriptor, bool* high) {
    auto* internal = GET_INTERNAL_FROM_DESCRIPTOR(descriptor);

    mutex_lock(&internal->mutex);
    int fd = internal->line_fds[descriptor->pin];
    // A pin can be read without acquiring it
    if (fd < 0) {
        fd = request_line_as_is(internal, descriptor->pin);
    }
    error_t result = errno_to_error(errno);
    if (fd >= 0) {
        gpio_v2_line_values values = {};
        values.mask = 1;
        if (ioctl(fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &values) == 0) {
            const bool level = (values.bits & 1) != 0;
            *high = (descriptor->flags & GPIO_FLAG_ACTIVE_LOW) != 0 ? !level : level;
            result = ERROR_NONE;
        } else {
            result = errno_to_error(errno);
        }
    }
    mutex_unlock(&internal->mutex);
    return result;
}

static error_t set_flags(GpioDescriptor* descriptor, gpio_flags_t flags) {
    const auto* config = GET_CONFIG(descriptor->controller);
    if (descriptor->pin >= config->gpioCount) {
        return ERROR_INVALID_ARGUMENT;
    }

    uint64_t line_flags;
    if (!to_line_flags(flags, &line_flags)) {
        return ERROR_INVALID_ARGUMENT;
    }

    auto* internal = GET_INTERNAL_FROM_DESCRIPTOR(descriptor);
    error_t result = ERROR_NONE;
    mutex_lock(&internal->mutex);
    int& line_fd = internal->line_fds[descriptor->pin];
    if (line_fd >= 0) {
        gpio_v2_line_config line_config = {};
        line_config.flags = line_flags;
        // Without an output value the kernel drives an output low, so an output keeps its level
        gpio_v2_line_values values = {};
        values.mask = 1;
        if (line_flags & GPIO_V2_LINE_FLAG_OUTPUT) {
            if (ioctl(line_fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &values) != 0) {
                result = errno_to_error(errno);
                mutex_unlock(&internal->mutex);
                return result;
            }
            line_config.num_attrs = 1;
            line_config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
            line_config.attrs[0].attr.values = values.bits & 1;
            line_config.attrs[0].mask = 1;
        }
        if (ioctl(line_fd, GPIO_V2_LINE_SET_CONFIG_IOCTL, &line_config) != 0) {
            result = errno_to_error(errno);
        }
    } else {
        gpio_v2_line_request request = {};
        request.offsets[0] = descriptor->pin;
        strncpy(request.consumer, CONSUMER, sizeof(request.consumer) - 1);
        request.config.flags = line_flags;
        request.num_lines = 1;
        if (ioctl(internal->chip_fd, GPIO_V2_GET_LINE_IOCTL, &request) == 0) {
            line_fd = request.fd;
        } else {
            result = errno_to_error(errno);
            LOG_E(TAG, "Failed to request line %u: %s", descriptor->pin, strerror(errno));
        }
    }
    if (result == ERROR_NONE) {
        descriptor->flags = flags;
    }
    mutex_unlock(&internal->mutex);
    return result;
}

static error_t get_flags(GpioDescriptor* descriptor, gpio_flags_t* flags) {
    auto* internal = GET_INTERNAL_FROM_DESCRIPTOR(descriptor);

    gpio_v2_line_info info = {};
    info.offset = descriptor->pin;
    if (ioctl(internal->chip_fd, GPIO_V2_GET_LINEINFO_IOCTL, &info) != 0) {
        return errno_to_error(errno);
    }

    gpio_flags_t output = descriptor->flags & GPIO_FLAG_ACTIVE_LOW;
    if (info.flags & GPIO_V2_LINE_FLAG_INPUT) {
        output |= GPIO_FLAG_DIRECTION_INPUT;
    }
    if (info.flags & GPIO_V2_LINE_FLAG_OUTPUT) {
        output |= GPIO_FLAG_DIRECTION_OUTPUT;
    }
    if (info.flags & GPIO_V2_LINE_FLAG_BIAS_PULL_UP) {
        output |= GPIO_FLAG_PULL_UP;
    }
    if (info.flags & GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN) {
        output |= GPIO_FLAG_PULL_DOWN;
    }

    *flags = output;
    return ERROR_NONE;
}

static error_t get_native_pin_number(GpioDescriptor* descriptor, void* pin_number) {
    *static_cast<unsigned int*>(pin_number) = descriptor->pin;
    return ERROR_NONE;
}

static error_t add_callback(GpioDescriptor*, void (*)(void*), void*) {
    return ERROR_NOT_SUPPORTED;
}

static error_t remove_callback(GpioDescriptor*) {
    return ERROR_NOT_SUPPORTED;
}

static error_t enable_interrupt(GpioDescriptor*) {
    return ERROR_NOT_SUPPORTED;
}

static error_t disable_interrupt(GpioDescriptor*) {
    return ERROR_NOT_SUPPORTED;
}

// Most machines have no GPIO chip, or the user lacks access to it: then the device is absent instead of failing the boot
static error_t probe(Device* device) {
    return access(GET_CONFIG(device)->path, R_OK | W_OK) == 0 ? ERROR_NONE : ERROR_NOT_FOUND;
}

static error_t add_watch(Device* device) {
    const char* path = GET_CONFIG(device)->path;
    const char* slash = strrchr(path, '/');
    char folder[PATH_MAX];
    if (slash == nullptr) {
        snprintf(folder, sizeof(folder), ".");
    } else if (slash == path) {
        snprintf(folder, sizeof(folder), "/");
    } else {
        snprintf(folder, sizeof(folder), "%.*s", static_cast<int>(slash - path), path);
    }
    const char* name = slash == nullptr ? path : slash + 1;

    auto& state = watcher();
    mutex_lock(&state.mutex);
    error_t error = start_watcher(state);
    if (error == ERROR_NONE) {
        const int descriptor = inotify_add_watch(state.fd, folder, WATCH_MASK);
        if (descriptor < 0) {
            LOG_W(TAG, "Failed to watch %s, it is polled: %s", folder, strerror(errno));
            error = ERROR_RESOURCE;
        } else {
            state.watches.push_back({ device, descriptor, name });
        }
    }
    mutex_unlock(&state.mutex);
    return error;
}

static void remove_watch(Device* device) {
    auto& state = watcher();
    mutex_lock(&state.mutex);
    int descriptor = -1;
    for (auto it = state.watches.begin(); it != state.watches.end(); ++it) {
        if (it->device == device) {
            descriptor = it->descriptor;
            state.watches.erase(it);
            break;
        }
    }
    bool shared = false;
    for (const auto& watch : state.watches) {
        shared = shared || watch.descriptor == descriptor;
    }
    // Chips in the same folder share the descriptor
    if (descriptor >= 0 && !shared) {
        inotify_rm_watch(state.fd, descriptor);
    }
    mutex_unlock(&state.mutex);
}

static error_t watch(Device* device, bool enable) {
    if (!enable) {
        remove_watch(device);
        return ERROR_NONE;
    }
    return add_watch(device);
}

static error_t start(Device* device) {
    const auto* config = GET_CONFIG(device);

    const int chip_fd = open(config->path, O_RDWR | O_CLOEXEC);
    if (chip_fd < 0) {
        LOG_E(TAG, "Failed to open %s: %s", config->path, strerror(errno));
        return errno_to_error(errno);
    }

    auto* internal = tt::newObject<LinuxGpioInternal>();
    if (internal == nullptr) {
        close(chip_fd);
        return ERROR_OUT_OF_MEMORY;
    }
    internal->chip_fd = chip_fd;

    const error_t error = gpio_controller_init_descriptors(device, config->gpioCount, internal);
    if (error != ERROR_NONE) {
        close(chip_fd);
        tt::deleteObject(internal);
    }
    return error;
}

static error_t stop(Device* device) {
    auto* internal = static_cast<LinuxGpioInternal*>(gpio_controller_get_controller_context(device));
    check(gpio_controller_deinit_descriptors(device) == ERROR_NONE);

    for (const int fd : internal->line_fds) {
        if (fd >= 0) {
            close(fd);
        }
    }
    close(internal->chip_fd);
    tt::deleteObject(internal);
    return ERROR_NONE;
}

static const GpioControllerApi linux_gpio_api = {
    .set_level = set_level,
    .get_level = get_level,
    .set_flags = set_flags,
    .get_flags = get_flags,
    .get_native_pin_number = get_native_pin_number,
    .add_callback = add_callback,
    .remove_callback = remove_callback,
    .enable_interrupt = enable_interrupt,
    .disable_interrupt = disable_interrupt
};

Driver linux_gpio_driver = {
    .name = "linux_gpio",
    .compatible = (const char*[]) { "posix,linux-gpio", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = probe,
    .api = static_cast<const void*>(&linux_gpio_api),
    .device_type = &GPIO_CONTROLLER_TYPE,
    .watch = watch,
    .internal = nullptr
};

} // extern "C"

#endif
