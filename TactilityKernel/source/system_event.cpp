#include <tactility/system_event.h>

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/error.h>
#include <tactility/event.h>
#include <tactility/Memory.hpp>
#include <tactility/std/vector.hpp>
#include <tactility/time.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace {

constexpr size_t SYSTEM_EVENT_TYPE_COUNT = static_cast<size_t>(KERNEL_EVENT_POWER_RESUMED) + 1;

constexpr std::array<EventChannel, SYSTEM_EVENT_TYPE_COUNT> make_channels() {
    std::array<EventChannel, SYSTEM_EVENT_TYPE_COUNT> result {};
    for (auto& channel : result) {
        channel = { .name = "system_event", .max_size = SYSTEM_EVENT_MAX_DATA_SIZE, .internal = nullptr };
    }
    return result;
}

std::array<EventChannel, SYSTEM_EVENT_TYPE_COUNT> channels = make_channels();

EventChannel* get_channel(SystemEventType type) {
    return &channels[static_cast<size_t>(type)];
}

// region Deprecated callbacks

struct LegacyCallback {
    SystemEventType type;
    system_event_callback_t callback;
    void* context;
    EventSubscription* subscription;
};

struct LegacyCallbacks {
    Mutex mutex {};
    tt::std::vector<LegacyCallback*> callbacks {};

    LegacyCallbacks() { mutex_construct(&mutex); }
};

LegacyCallbacks& legacy_callbacks() {
    static LegacyCallbacks* instance = tt::newObject<LegacyCallbacks>();
    check(instance != nullptr);
    return *instance;
}

void call_legacy(const void*, const void* data, size_t size, void* context) {
    auto* legacy = static_cast<LegacyCallback*>(context);
    SystemEvent event {};
    event.type = legacy->type;
    event.timestamp = get_micros_since_boot();
    if (size > 0) {
        memcpy(event.data, data, size);
    }
    event.data_len = size;
    legacy->callback(&event, legacy->context);
}

// endregion

EventSubscription* get_poll_subscription(const SystemEventSubscription* sub) {
    return reinterpret_cast<EventSubscription*>(sub->internal.next);
}

} // namespace

extern "C" {

EventChannel* system_event_channel(SystemEventType type) {
    return get_channel(type);
}

error_t system_event_emit(SystemEventType type, const void* data, size_t data_len) {
    return event_emit(get_channel(type), nullptr, data, std::min(data_len, SYSTEM_EVENT_MAX_DATA_SIZE));
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

error_t system_event_callback_add(SystemEventType type, system_event_callback_t callback, void* context) {
    auto* legacy = tt::newObject<LegacyCallback>(LegacyCallback { type, callback, context, nullptr });
    if (legacy == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    auto& state = legacy_callbacks();
    mutex_lock(&state.mutex);
    error_t error = event_subscribe_callback(get_channel(type), nullptr, call_legacy, legacy, &legacy->subscription);
    if (error == ERROR_NONE) {
        state.callbacks.push_back(legacy);
    }
    mutex_unlock(&state.mutex);
    if (error != ERROR_NONE) {
        tt::deleteObject(legacy);
    }
    return error;
}

error_t system_event_callback_remove(SystemEventType type, system_event_callback_t callback) {
    auto& state = legacy_callbacks();
    mutex_lock(&state.mutex);
    const auto found = std::ranges::find_if(state.callbacks, [type, callback](const LegacyCallback* legacy) {
        return legacy->type == type && legacy->callback == callback;
    });
    LegacyCallback* legacy = nullptr;
    if (found != state.callbacks.end()) {
        legacy = *found;
        state.callbacks.erase(found);
    }
    mutex_unlock(&state.mutex);
    if (legacy == nullptr) {
        return ERROR_NOT_FOUND;
    }
    event_unsubscribe(legacy->subscription);
    tt::deleteObject(legacy);
    return ERROR_NONE;
}

error_t system_event_subscribe(SystemEventSubscription* sub, TaskEventGroup* event_group) {
    EventSubscription* subscription = nullptr;
    const error_t error = event_subscribe_queue(get_channel(sub->event.type), nullptr, event_group, 1, &subscription);
    if (error != ERROR_NONE) {
        return error;
    }
    sub->bit = event_subscription_get_bit(subscription);
    sub->event.data_len = 0;
    sub->internal.event_group = event_group;
    sub->internal.cancelled = false;
    // The deprecated struct has no field for the subscription
    sub->internal.next = reinterpret_cast<SystemEventSubscription*>(subscription);
    return ERROR_NONE;
}

error_t system_event_unsubscribe(SystemEventSubscription* sub) {
    auto* subscription = get_poll_subscription(sub);
    if (subscription == nullptr || sub->internal.cancelled) {
        return ERROR_NOT_FOUND;
    }
    event_unsubscribe(subscription);
    sub->internal.cancelled = true;
    sub->internal.next = nullptr;
    return ERROR_NONE;
}

error_t system_event_poll(SystemEventSubscription* sub) {
    auto* subscription = get_poll_subscription(sub);
    if (subscription == nullptr) {
        return sub->internal.cancelled ? ERROR_INVALID_STATE : ERROR_TIMEOUT;
    }
    size_t size = 0;
    if (event_poll(subscription, nullptr, sub->event.data, SYSTEM_EVENT_MAX_DATA_SIZE, &size) != ERROR_NONE) {
        return ERROR_TIMEOUT;
    }
    sub->event.data_len = size;
    sub->event.timestamp = get_micros_since_boot();
    return ERROR_NONE;
}

error_t system_event_get_data(SystemEventSubscription* sub, uint8_t* data, size_t data_len) {
    if (data_len < sub->event.data_len) {
        return ERROR_BUFFER_OVERFLOW;
    }
    memcpy(data, sub->event.data, sub->event.data_len);
    return ERROR_NONE;
}

#pragma GCC diagnostic pop

} // extern "C"
