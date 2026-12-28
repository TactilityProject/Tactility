#include <Tactility/app/dialog/Dialog.h>
#include <Tactility/i18n/Localisation.h>

#include <bluetooth/bluetooth_service.h>
#include <localisation/tr.h>
#include <lvgl_window_manager/window_manager.h>
#include <service/manifest.h>

#include <tactility/Memory.hpp>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/drivers/bluetooth.h>
#include <tactility/log.h>
#include <tactility/string/Format.hpp>
#include <tactility/time.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

namespace tt::service::bluetoothpairing {

constexpr auto* TAG = "BluetoothPairing";
constexpr size_t THREAD_STACK_SIZE = 4096;
// A dialog whose app closed never answers, so its prompt ends after this time
constexpr TickType_t PROMPT_TIMEOUT = pdMS_TO_TICKS(60000);

struct State {
    Device* device = nullptr;
    // Guards thread and threadActive. The thread only exists while the radio is on.
    Mutex threadMutex {};
    Thread* thread = nullptr;
    bool threadActive = false;
    std::atomic<bool> running { false };
    TaskEventGroup eventGroup {};
    EventSubscription* subscription = nullptr;
    uint32_t stopBit = 0;
    uint32_t answerBit = 0;
    // Only used by the service thread
    bool agentRegistered = false;

    // Guards the fields below. Set while a dialog waits for an answer, until the service thread sent it.
    Mutex mutex {};
    bool promptOpen = false;
    // Tells the prompts apart, so the answer of a dialog only counts for the request that it shows
    uint32_t promptId = 0;
    TickType_t promptTick = 0;
    BtAddr promptAddr {};
    bool answered = false;
    bool accepted = false;
    uint32_t passkey = 0;
};

/** The running service for the callbacks of the dialogs, which can outlive it */
struct Registry {
    Mutex mutex {};
    State* state = nullptr;
    Registry() { mutex_construct(&mutex); }
    ~Registry() { mutex_destruct(&mutex); }
};

static Registry registry;

static void setRegisteredState(State* state) {
    mutex_lock(&registry.mutex);
    registry.state = state;
    mutex_unlock(&registry.mutex);
}

static bool findName(const BluetoothPeer* peer, void* context) {
    auto* lookup = static_cast<std::pair<const uint8_t*, std::string*>*>(context);
    if (memcmp(peer->addr, lookup->first, BT_ADDR_LEN) == 0 && peer->name[0] != '\0') {
        *lookup->second = peer->name;
        return false;
    }
    return true;
}

static std::string getPeerName(const BtAddr addr) {
    std::string name;
    std::pair<const uint8_t*, std::string*> lookup { addr, &name };
    bluetooth_service_for_each_scan_result(&lookup, findName);
    if (name.empty()) {
        bluetooth_service_for_each_paired_peer(&lookup, findName);
    }
    if (name.empty()) {
        name = tt::string::format("%02x:%02x:%02x:%02x:%02x:%02x", addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
    }
    return name;
}

static bool getTopmostApp(AppInstanceId* outId) {
    return window_manager_get_topmost_app(outId) == ERROR_NONE;
}

/** Runs on the task of the dialog. An answer to a prompt that was closed or replaced is dropped. */
static void answer(uint32_t promptId, bool accepted, uint32_t passkey) {
    // Held while the state is used, so the service can't stop meanwhile
    mutex_lock(&registry.mutex);
    State* state = registry.state;
    if (state != nullptr) {
        mutex_lock(&state->mutex);
        const bool current = state->promptOpen && state->promptId == promptId;
        if (current) {
            state->answered = true;
            state->accepted = accepted;
            state->passkey = passkey;
        }
        mutex_unlock(&state->mutex);
        if (current) {
            task_event_group_signal(&state->eventGroup, state->answerBit);
        }
    }
    mutex_unlock(&registry.mutex);
}

static void* toUserData(uint32_t promptId) {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(promptId));
}

static uint32_t toPromptId(void* userData) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(userData));
}

static void reject(State* state, const BtAddr addr) {
    if (bluetooth_pair_respond(state->device, addr, false, 0) != ERROR_NONE) {
        LOG_W(TAG, "Pairing rejection not accepted");
    }
}

static void closePrompt(State* state) {
    mutex_lock(&state->mutex);
    state->promptOpen = false;
    state->answered = false;
    mutex_unlock(&state->mutex);
}

static void onPairRequest(State* state, const BtPairRequestData& request) {
    const auto name = getPeerName(request.addr);
    const auto passkey = tt::string::format("%06lu", static_cast<unsigned long>(request.passkey));

    AppInstanceId appId = 0;
    const bool hasApp = getTopmostApp(&appId);

    if (request.action == BT_PAIR_ACTION_DISPLAY_PASSKEY) {
        if (hasApp) {
            app::dialog::alert(appId, tr("Pairing"), i18n::format(tr("Type {} on {}"), { passkey, name }));
        }
        return;
    }

    // An answer belongs to the request that its dialog shows, so a request that can't be shown is rejected
    mutex_lock(&state->mutex);
    const bool busy = state->promptOpen && static_cast<int32_t>(get_ticks() - state->promptTick) < static_cast<int32_t>(PROMPT_TIMEOUT);
    if (!busy) {
        state->promptOpen = true;
        state->promptId++;
        state->promptTick = get_ticks();
        memcpy(state->promptAddr, request.addr, BT_ADDR_LEN);
        state->answered = false;
    }
    const uint32_t promptId = state->promptId;
    mutex_unlock(&state->mutex);
    if (busy) {
        reject(state, request.addr);
        return;
    }

    error_t error = ERROR_INVALID_STATE;
    if (hasApp && request.action == BT_PAIR_ACTION_CONFIRM_PASSKEY) {
        error = app::dialog::alert(appId, tr("Pairing"), i18n::format(tr("Does {} show {}?"), { name, passkey }), { tr("Yes"), tr("No") }, [](int32_t button, void* userData) {
            answer(toPromptId(userData), button == 0, 0);
        }, toUserData(promptId));
    } else if (hasApp) {
        error = app::dialog::input(appId, tr("Pairing"), i18n::format(tr("Enter the passkey that {} shows"), { name }), "", [](bool confirmed, const char* text, void* userData) {
            char* end = nullptr;
            const unsigned long value = confirmed && text != nullptr ? strtoul(text, &end, 10) : 0;
            const bool valid = confirmed && end != text && *end == '\0' && value < 1000000;
            answer(toPromptId(userData), valid, static_cast<uint32_t>(value));
        }, toUserData(promptId));
    }
    if (error != ERROR_NONE) {
        closePrompt(state);
        reject(state, request.addr);
    }
}

static void sendAnswer(State* state) {
    mutex_lock(&state->mutex);
    const bool answered = state->answered;
    BtAddr addr;
    memcpy(addr, state->promptAddr, BT_ADDR_LEN);
    const bool accepted = state->accepted;
    const uint32_t passkey = state->passkey;
    if (answered) {
        state->answered = false;
        state->promptOpen = false;
    }
    mutex_unlock(&state->mutex);
    if (answered && bluetooth_pair_respond(state->device, addr, accepted, passkey) != ERROR_NONE) {
        LOG_W(TAG, "Pairing answer not accepted");
    }
}

static void onPairResult(State* state, const BtPairResultData& result) {
    mutex_lock(&state->mutex);
    const bool prompted = state->promptOpen && memcmp(state->promptAddr, result.addr, BT_ADDR_LEN) == 0;
    mutex_unlock(&state->mutex);
    if (prompted) {
        closePrompt(state);
    }
    AppInstanceId appId = 0;
    if ((result.result == BT_PAIR_RESULT_FAILED || result.result == BT_PAIR_RESULT_REJECTED) && getTopmostApp(&appId)) {
        app::dialog::alert(appId, tr("Pairing"), i18n::format(tr("Pairing with {} failed"), { getPeerName(result.addr) }));
    }
}

/** Registers the pairing agent while the radio is on */
static void syncAgent(State* state) {
    BtRadioState radioState = BT_RADIO_STATE_OFF;
    const bool on = bluetooth_get_radio_state(state->device, &radioState) == ERROR_NONE && radioState == BT_RADIO_STATE_ON;
    if (on == state->agentRegistered) {
        return;
    }
    if (bluetooth_set_pair_agent(state->device, on) == ERROR_NONE) {
        state->agentRegistered = on;
    } else if (on) {
        LOG_W(TAG, "Pairing agent not registered");
    } else {
        state->agentRegistered = false;
    }
    if (!on) {
        closePrompt(state);
    }
}

static bool isRadioOff(State* state) {
    BtRadioState radioState = BT_RADIO_STATE_OFF;
    return bluetooth_get_radio_state(state->device, &radioState) != ERROR_NONE || radioState == BT_RADIO_STATE_OFF;
}

static void handleEvents(State* state) {
    sendAnswer(state);
    BtEvent event {};
    while (event_poll(state->subscription, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
        switch (event.type) {
            case BT_EVENT_RADIO_STATE_CHANGED:
                syncAgent(state);
                break;
            case BT_EVENT_PAIR_REQUEST:
                onPairRequest(state, event.pair_request);
                break;
            case BT_EVENT_PAIR_RESULT:
                onPairResult(state, event.pair_result);
                break;
            default:
                break;
        }
    }
}

static int32_t threadMain(void* context) {
    auto* state = static_cast<State*>(context);
    syncAgent(state);
    while (true) {
        task_event_group_wait_any(&state->eventGroup, nullptr, portMAX_DELAY);
        if (state->running.load()) {
            handleEvents(state);
        }
        // Held until the thread is done with the state, so a start knows whether this thread goes on
        mutex_lock(&state->threadMutex);
        if (!state->running.load() || isRadioOff(state)) {
            break;
        }
        mutex_unlock(&state->threadMutex);
    }
    if (state->agentRegistered) {
        bluetooth_set_pair_agent(state->device, false);
        state->agentRegistered = false;
    }
    closePrompt(state);
    state->threadActive = false;
    mutex_unlock(&state->threadMutex);
    return 0;
}

/** Starts the thread unless it runs. Events that arrived without a thread wait for it. */
static void startThread(State* state) {
    mutex_lock(&state->threadMutex);
    if (!state->threadActive && state->running.load()) {
        if (state->thread != nullptr) {
            // It ended by itself
            thread_join(state->thread, portMAX_DELAY, pdMS_TO_TICKS(10));
            thread_free(state->thread);
        }
        state->thread = thread_alloc_full("bt_pairing", THREAD_STACK_SIZE, threadMain, state, -1);
        if (state->thread != nullptr) {
            thread_set_stack_external(state->thread, true);
        }
        if (state->thread != nullptr && thread_start(state->thread) == ERROR_NONE) {
            state->threadActive = true;
        } else {
            LOG_E(TAG, "Failed to start the thread");
            if (state->thread != nullptr) {
                thread_free(state->thread);
                state->thread = nullptr;
            }
        }
    }
    mutex_unlock(&state->threadMutex);
}

static void onRadioRequest(Device* device, bool enabled, void* context) {
    auto* state = static_cast<State*>(context);
    if (enabled && device == state->device) {
        startThread(state);
    }
}

static void releaseResources(State* state) {
    if (state->subscription != nullptr) {
        event_unsubscribe(state->subscription);
        state->subscription = nullptr;
    }
    if (state->stopBit != 0) {
        task_event_group_release_bit(&state->eventGroup, state->stopBit);
        state->stopBit = 0;
    }
    if (state->answerBit != 0) {
        task_event_group_release_bit(&state->eventGroup, state->answerBit);
        state->answerBit = 0;
    }
    task_event_group_destruct(&state->eventGroup);
    if (state->device != nullptr) {
        device_put(state->device);
        state->device = nullptr;
    }
}

static void* createService(const ::ServiceManifest* /*manifest*/) {
    auto* state = tt::newObject<State>();
    if (state != nullptr) {
        mutex_construct(&state->mutex);
        mutex_construct(&state->threadMutex);
    }
    return state;
}

static void destroyService(const ::ServiceManifest* /*manifest*/, void* data) {
    auto* state = static_cast<State*>(data);
    if (state == nullptr) {
        return;
    }
    mutex_destruct(&state->threadMutex);
    mutex_destruct(&state->mutex);
    tt::deleteObject(state);
}

static error_t onStart(::ServiceInstance* /*instance*/, void* data) {
    auto* state = static_cast<State*>(data);
    if (state == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    if (device_get_first_by_type(&BLUETOOTH_TYPE, &state->device) != ERROR_NONE) {
        state->device = nullptr;
        return ERROR_NOT_FOUND;
    }
    task_event_group_construct(&state->eventGroup);
    if (task_event_group_claim_bit(&state->eventGroup, &state->stopBit) != ERROR_NONE ||
        task_event_group_claim_bit(&state->eventGroup, &state->answerBit) != ERROR_NONE) {
        releaseResources(state);
        return ERROR_RESOURCE;
    }
    if (event_subscribe_queue(bluetooth_event_channel(), state->device, &state->eventGroup, BT_EVENT_QUEUE_CAPACITY, &state->subscription) != ERROR_NONE) {
        releaseResources(state);
        return ERROR_RESOURCE;
    }
    state->running.store(true);
    setRegisteredState(state);
    if (bluetooth_radio_request_callback_add(onRadioRequest, state) != ERROR_NONE) {
        state->running.store(false);
        setRegisteredState(nullptr);
        releaseResources(state);
        return ERROR_RESOURCE;
    }
    if (!isRadioOff(state)) {
        startThread(state);
    }
    return ERROR_NONE;
}

static void onStop(::ServiceInstance* /*instance*/, void* data) {
    auto* state = static_cast<State*>(data);
    // After this no dialog uses the state
    setRegisteredState(nullptr);
    // After this nothing starts the thread
    bluetooth_radio_request_callback_remove(onRadioRequest, state);
    state->running.store(false);
    task_event_group_signal(&state->eventGroup, state->stopBit);
    mutex_lock(&state->threadMutex);
    Thread* thread = state->thread;
    state->thread = nullptr;
    mutex_unlock(&state->threadMutex);
    // Joined without the lock, which the thread takes
    if (thread != nullptr) {
        thread_join(thread, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(thread);
    }
    closePrompt(state);
    releaseResources(state);
}

extern const ::ServiceManifest manifest = {
    .id = "tactility.bluetoothpairing",
    .create_service = createService,
    .destroy_service = destroyService,
    .on_start = onStart,
    .on_stop = onStop
};

} // namespace tt::service::bluetoothpairing
