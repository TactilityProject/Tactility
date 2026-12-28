// SPDX-License-Identifier: Apache-2.0
#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/device_event.h>
#include <tactility/log.h>
#include <tactility/drivers/audio_codec.h>
#include <tactility/drivers/audio_stream.h>

#include "resampler.h"

#include <algorithm>
#include <cstring>
#include <vector>

#define TAG "AudioStream"

// About the audio that the output buffers hold. A longer wait between writes than this empties it.
constexpr uint32_t PLAYBACK_BUFFER_MS = 30;

namespace {

// Linear-interpolation resampler. Cheap and good enough for voice/UI audio; S3/P4 have
// plenty of headroom for this at the rates this subsystem targets (16k/44.1k/48k).
// Operates on interleaved 16-bit PCM, which is what esp_codec_dev / our codec drivers use.
size_t resample_s16(const int16_t* in, size_t in_frames, uint8_t channels,
                   uint32_t in_rate, uint32_t out_rate,
                   int16_t* out, size_t out_frame_capacity) {
    if (in_rate == out_rate) {
        size_t frames = (in_frames < out_frame_capacity) ? in_frames : out_frame_capacity;
        std::memcpy(out, in, frames * channels * sizeof(int16_t));
        return frames;
    }

    if (in_frames == 0) {
        return 0;
    }

    double ratio = (double) in_rate / (double) out_rate;
    size_t out_frames = 0;
    for (; out_frames < out_frame_capacity; out_frames++) {
        double src_pos = (double) out_frames * ratio;
        size_t src_index = (size_t) src_pos;
        if (src_index + 1 >= in_frames) {
            if (src_index >= in_frames) {
                break;
            }
            // Last frame: no next sample to interpolate with, repeat it.
            for (uint8_t channel = 0; channel < channels; channel++) {
                out[out_frames * channels + channel] = in[src_index * channels + channel];
            }
            continue;
        }

        double frac = src_pos - (double) src_index;
        for (uint8_t channel = 0; channel < channels; channel++) {
            int16_t a = in[src_index * channels + channel];
            int16_t b = in[(src_index + 1) * channels + channel];
            out[out_frames * channels + channel] = (int16_t) ((double) a + ((double) b - (double) a) * frac);
        }
    }

    return out_frames;
}

// Converts between interleaved S16 PCM with different channel counts.
// - channels_out < channels_in: downmix by averaging the first `channels_out` source channels
//   plus folding any extra source channels into them round-robin (e.g. 4 -> 1 averages all 4;
//   4 -> 2 averages {0,2} into channel 0 and {1,3} into channel 1).
// - channels_out > channels_in: upmix by repeating source channels round-robin (e.g. mono -> stereo
//   duplicates the single channel into both output channels).
// - equal: copies through.
void convert_channels_s16(const int16_t* in, size_t frames, uint8_t channels_in,
                        int16_t* out, uint8_t channels_out) {
    if (channels_in == channels_out) {
        std::memcpy(out, in, frames * channels_in * sizeof(int16_t));
        return;
    }

    for (size_t frame = 0; frame < frames; frame++) {
        const int16_t* in_frame = in + frame * channels_in;
        int16_t* out_frame = out + frame * channels_out;

        if (channels_out < channels_in) {
            for (uint8_t out_ch = 0; out_ch < channels_out; out_ch++) {
                int32_t sum = 0;
                uint8_t count = 0;
                for (uint8_t in_ch = out_ch; in_ch < channels_in; in_ch += channels_out) {
                    sum += in_frame[in_ch];
                    count++;
                }
                out_frame[out_ch] = (int16_t) (sum / (int32_t) count);
            }
        } else {
            for (uint8_t out_ch = 0; out_ch < channels_out; out_ch++) {
                out_frame[out_ch] = in_frame[out_ch % channels_in];
            }
        }
    }
}

struct AudioStreamHandleImpl : AudioStreamHandleData {
    AudioCodecDirection direction = AUDIO_CODEC_DIR_BOTH;
    struct AudioStreamConfig config = {};
    uint32_t codec_rate = 0;
    uint8_t codec_channels = 0;
    uint8_t bytes_per_frame = 0;     // app-side frame size (config.channels)
    uint8_t codec_bytes_per_frame = 0; // codec-side frame size (codec_channels)
    // Bound at open time; the AudioStreamData slot can be re-bound mid-handle by
    // on_codec_device_event, but I/O must keep targeting this codec. Nulled when this codec's
    // device is being removed, so close_stream() skips audio_codec_close(). Holds a reference:
    // whoever nulls it releases the reference.
    Device* codec = nullptr;
    float input_gain = 1.0f; // fixed digital gain multiplier, input direction only (see audio_codec_get_input_gain_multiplier)
    std::vector<uint8_t> codec_buffer;    // raw codec-rate/codec-channel PCM, scratch
    std::vector<uint8_t> convert_buffer;  // intermediate scratch for the second conversion stage
    // Playback statistics, logged when the stream closes: they show whether the app feeds audio fast enough
    uint32_t stat_writes = 0;
    uint32_t stat_late_writes = 0;     // writes that came after the buffered audio had run out
    uint32_t stat_max_gap_ms = 0;      // longest time between the end of a write and the next write
    uint32_t stat_max_write_ms = 0;
    uint64_t stat_audio_frames = 0;    // the audio of all writes together
    TickType_t stat_last_write_end = 0;
    ContinuousResampler write_resampler;  // output direction: resamples the app's chunks to the codec rate without seams

    // Lets close_stream() and on_codec_device_event() independently wait for this handle's
    // in-flight I/O to drain without racing each other or double-freeing it: each waits on its
    // own semaphore (a shared one would only wake one of them), and lifetime_refs ensures
    // whichever finishes last is the one that deletes `handle`. All fields here are only
    // touched while `AudioStreamData::mutex` is held, except the semaphore give/take themselves.
    bool listener_closed = false;
    bool closing = false;
    int busy_count = 0;
    int lifetime_refs = 1; // the implicit reference held by the open handle itself
    SemaphoreHandle_t drain_semaphore = nullptr;
    SemaphoreHandle_t listener_drain_semaphore = nullptr;
};

constexpr size_t CODEC_NAME_SIZE = 32;

struct AudioStreamData {
    // These hold a reference
    Device* input_codec = nullptr;
    Device* output_codec = nullptr;
    // The names of the codecs that are bound while they are started, empty for automatic
    char input_preferred[CODEC_NAME_SIZE] = "";
    char output_preferred[CODEC_NAME_SIZE] = "";
    bool input_enabled = true;
    bool output_enabled = true;

    // Codecs reject volume/mute/gain calls until their chip is initialized, which only
    // happens when a stream of that direction is first opened (audio_codec_open ->
    // esp_codec_dev_open -> chip's open()/enable()). A Settings UI must be able to set
    // these regardless of whether anything is currently streaming, so we cache the desired
    // values here, apply them best-effort immediately, and replay them once the codec opens.
    float input_volume = 100.0f;
    float output_volume = 100.0f;
    bool input_muted = false;
    bool output_muted = false;
    AudioStreamHandleImpl* open_input = nullptr;
    AudioStreamHandleImpl* open_output = nullptr;
    // Handles that a re-bind took out of open_input/open_output while their codec stayed started. Their owner
    // still has to close them, and they are invalidated when their codec stops before that.
    std::vector<AudioStreamHandleImpl*> detached_handles;
    // Guards open_input/open_output and the closing/busy_count fields of any handle reachable
    // through them, so close (possibly forced by set_enabled) can't race with read/write.
    SemaphoreHandle_t mutex = nullptr;

    // Set to the codec being opened while open_stream() holds the reservation placeholder in
    // open_input/open_output; there's no handle yet to mark listener_closed, so a STOPPED event
    // during that window instead polls this field until the open resolves.
    Device* input_reservation_codec = nullptr;
    Device* output_reservation_codec = nullptr;

    // A codec whose detached handle closed while an open of this direction reserved it. The handle left it open
    // for that open, which closes it when it fails. See close_stream().
    Device* input_deferred_close_codec = nullptr;
    Device* output_deferred_close_codec = nullptr;

    // The audio-stream device this state belongs to; used by on_codec_device_event (which
    // only receives the state as context) for notify_change().
    Device* self = nullptr;
    EventSubscription* device_subscription = nullptr;

    AudioStreamChangeCallback change_callback = nullptr;
    void* change_callback_user_data = nullptr;
};

// Reads the registered change callback under the lock, then invokes it outside the lock
// (same lock-then-release-then-act pattern as codec_for_direction).
void notify_change(AudioStreamData* data, Device* device, AudioCodecDirection direction, AudioStreamChange change) {
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    AudioStreamChangeCallback callback = data->change_callback;
    void* user_data = data->change_callback_user_data;
    xSemaphoreGive(data->mutex);

    if (callback != nullptr) {
        callback(device, direction, change, user_data);
    }
}

#define GET_DATA(device) (static_cast<AudioStreamData*>(device_get_driver_data(device)))

/** @return true when an open stream other than @a except, or an open that reserved it, uses @a codec. Requires the mutex. */
bool is_codec_owned(const AudioStreamData* data, const Device* codec, const AudioStreamHandleImpl* except) {
    auto* reservation = reinterpret_cast<AudioStreamHandleImpl*>(1);
    for (auto* other : { data->open_input, data->open_output }) {
        if (other != nullptr && other != reservation && other != except && other->codec == codec) {
            return true;
        }
    }
    return data->input_reservation_codec == codec || data->output_reservation_codec == codec;
}

/**
 * Ends the reservation of a failed open. The codec is closed when a detached handle left it open for this open
 * and nothing else uses it.
 */
void release_failed_reservation(AudioStreamData* data, bool is_input, Device* codec) {
    AudioStreamHandleImpl** slot = is_input ? &data->open_input : &data->open_output;
    Device** reservation_codec = is_input ? &data->input_reservation_codec : &data->output_reservation_codec;
    Device** deferred = is_input ? &data->input_deferred_close_codec : &data->output_deferred_close_codec;
    auto* reservation = reinterpret_cast<AudioStreamHandleImpl*>(1);
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    if (*slot == reservation) { *slot = nullptr; }
    *reservation_codec = nullptr;
    const bool must_close = *deferred == codec && !is_codec_owned(data, codec, nullptr);
    *deferred = nullptr;
    xSemaphoreGive(data->mutex);
    if (must_close) {
        audio_codec_close(codec);
    }
}

void put_codec(Device* codec) {
    if (codec != nullptr) {
        device_put(codec);
    }
}

// The matches hold a reference
struct CodecSearchContext {
    AudioCodecDirection wanted_direction;
    const char* preferred_name = "";
    Device* preferred_match = nullptr;
    Device* exact_match = nullptr;
    Device* fallback_match = nullptr;
};

bool find_codec_by_direction(Device* device, void* context_ptr) {
    auto* context = static_cast<CodecSearchContext*>(context_ptr);
    if (!device_is_ready(device)) {
        return true; // continue searching
    }

    AudioCodecDirection capabilities = AUDIO_CODEC_DIR_BOTH;
    if (audio_codec_get_capabilities(device, &capabilities) != ERROR_NONE) {
        return true;
    }

    if ((capabilities & context->wanted_direction) == context->wanted_direction
        && context->preferred_name[0] != '\0' && strcmp(device->name, context->preferred_name) == 0
        && device_get(device) == ERROR_NONE) {
        context->preferred_match = device;
        return false;
    }

    if (capabilities == context->wanted_direction) {
        // Dedicated codec for exactly this direction (e.g. an input-only mic ADC) --
        // prefer it over a wider-capability codec. Without a preferred codec, stop looking.
        if (context->exact_match == nullptr && device_get(device) == ERROR_NONE) {
            context->exact_match = device;
        }
        return context->preferred_name[0] != '\0';
    }

    if ((capabilities & context->wanted_direction) == context->wanted_direction
        && context->fallback_match == nullptr && device_get(device) == ERROR_NONE) {
        // Supports the wanted direction as part of a wider capability set (e.g. a
        // BOTH-capable codec asked for INPUT). Remember it but keep looking -- boards
        // commonly pair a BOTH-capable output codec with a separate dedicated input
        // ADC, and binding the wrong one makes both directions fight over the same
        // physical esp_codec_dev handle (reopen for input reconfigures/breaks output).
        context->fallback_match = device;
    }

    return true;
}

/** The caller releases the returned codec with put_codec() */
Device* find_first_codec_supporting(AudioCodecDirection direction, const char* preferred_name) {
    CodecSearchContext context = { .wanted_direction = direction, .preferred_name = preferred_name };
    device_for_each_of_type(&AUDIO_CODEC_TYPE, &context, find_codec_by_direction);
    Device* best = context.preferred_match;
    for (Device* match : { context.exact_match, context.fallback_match }) {
        if (best == nullptr) {
            best = match;
        } else {
            put_codec(match);
        }
    }
    return best;
}

/** Copies the name of the preferred codec of the direction */
void get_preferred_codec(AudioStreamData* data, AudioCodecDirection direction, char (&out_name)[CODEC_NAME_SIZE]) {
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    strcpy(out_name, (direction == AUDIO_CODEC_DIR_INPUT) ? data->input_preferred : data->output_preferred);
    xSemaphoreGive(data->mutex);
}

// The audio-stream device is constructed while modules start, which happens before the
// device tree's codec devices (nested under i2c0) are started. So codecs can't be resolved
// at start_device time — resolve (and cache) them lazily on first use instead, by which
// point the device tree has finished starting.
// The caller releases the returned codec with put_codec().
Device* codec_for_direction(AudioStreamData* data, AudioCodecDirection direction) {
    Device** slot = (direction == AUDIO_CODEC_DIR_INPUT) ? &data->input_codec : &data->output_codec;

    // Fast path: already resolved (the common case after first use).
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    Device* existing = *slot;
    if (existing != nullptr) {
        check(device_get(existing) == ERROR_NONE);
    }
    xSemaphoreGive(data->mutex);
    if (existing != nullptr) {
        return existing;
    }

    // Slow path: resolve outside the lock (device_for_each_of_type can be costly), then
    // re-check under the mutex before committing -- avoids two threads racing to write
    // *slot (and double-logging "Bound ... codec").
    char preferred_name[CODEC_NAME_SIZE];
    get_preferred_codec(data, direction, preferred_name);
    Device* found = find_first_codec_supporting(direction, preferred_name);

    xSemaphoreTake(data->mutex, portMAX_DELAY);
    // A codec that is ready here still notifies on_codec_device_event() when it stops, which releases the slot
    if (*slot == nullptr && found != nullptr && device_is_ready(found)) {
        LOG_I(TAG, "Bound %s codec: %s", (direction == AUDIO_CODEC_DIR_INPUT) ? "input" : "output", found->name);
        *slot = found;
        found = nullptr;
    }
    Device* result = *slot;
    if (result != nullptr) {
        check(device_get(result) == ERROR_NONE);
    }
    xSemaphoreGive(data->mutex);
    put_codec(found);
    return result;
}

// Marks I/O as in-flight on `handle` and hands back the codec to use, preventing close_stream()
// from freeing it underneath us. Returns false if the handle is closing/closed (caller must
// bail with an error). Reads handle->codec under the same lock as the validity check so it can't
// race on_codec_device_event's mutex-protected null-out. Must be paired with io_end() and
// put_codec(), as the codec is referenced.
bool io_begin(AudioStreamData* data, AudioStreamHandleImpl* handle, Device** out_codec) {
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    bool is_input = (handle->direction == AUDIO_CODEC_DIR_INPUT);
    AudioStreamHandleImpl* slot_value = is_input ? data->open_input : data->open_output;
    if (slot_value != handle || handle->closing || handle->listener_closed || handle->codec == nullptr) {
        xSemaphoreGive(data->mutex);
        return false;
    }
    *out_codec = handle->codec;
    check(device_get(handle->codec) == ERROR_NONE);
    handle->busy_count++;
    xSemaphoreGive(data->mutex);
    return true;
}

// Drops one lifetime reference; on the last one, deletes handle's semaphores (nulled out first
// so nothing else can observe a dangling pointer) and returns true so the caller frees `handle`
// itself. Never touches handle->codec: that stays close_stream()'s own responsibility.
bool release_lifetime_ref(AudioStreamData* data, AudioStreamHandleImpl* handle) {
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    handle->lifetime_refs--;
    bool last_ref = (handle->lifetime_refs == 0);
    SemaphoreHandle_t drain_to_delete = nullptr;
    SemaphoreHandle_t listener_drain_to_delete = nullptr;
    if (last_ref) {
        drain_to_delete = handle->drain_semaphore;
        listener_drain_to_delete = handle->listener_drain_semaphore;
        handle->drain_semaphore = nullptr;
        handle->listener_drain_semaphore = nullptr;
    }
    xSemaphoreGive(data->mutex);

    if (drain_to_delete != nullptr) {
        vSemaphoreDelete(drain_to_delete);
    }
    if (listener_drain_to_delete != nullptr) {
        vSemaphoreDelete(listener_drain_to_delete);
    }
    return last_ref;
}

void io_end(AudioStreamData* data, AudioStreamHandleImpl* handle) {
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    handle->busy_count--;
    // Give under data->mutex: semaphore fields are only nulled under this same mutex before
    // deletion, so this can't target an already-freed semaphore.
    if (handle->busy_count == 0) {
        if (handle->closing && handle->drain_semaphore != nullptr) {
            xSemaphoreGive(handle->drain_semaphore);
        }
        if (handle->listener_closed && handle->listener_drain_semaphore != nullptr) {
            xSemaphoreGive(handle->listener_drain_semaphore);
        }
    }
    xSemaphoreGive(data->mutex);
}

// Re-binds each direction's codec on hotplug. A stream open on the old codec is marked
// listener_closed so it drains and closes safely; for STOPPED, the codec pointer is nulled
// first too, since the Device memory is freed right after this callback returns and an
// in-flight read/write may still be using it (io_begin captured the pointer before the null-out).
// The wait below is bounded because read/write's own timeout guarantees it finishes on its own;
// an unbounded wait here could deadlock hotplug teardown. DEVICE_EVENT_STOPPED (not STOPPING) is
// used because the device only drops out of find_first_codec_supporting's candidates once
// STOPPING has already been notified.
void rebind_direction(AudioStreamData* data, AudioCodecDirection direction, DeviceEvent event) {
    char preferred_name[CODEC_NAME_SIZE];
    get_preferred_codec(data, direction, preferred_name);
    Device* preferred = find_first_codec_supporting(direction, preferred_name);

    xSemaphoreTake(data->mutex, portMAX_DELAY);
    // Stopped after the search: a next event or use searches again
    if (preferred != nullptr && !device_is_ready(preferred)) {
        put_codec(preferred);
        preferred = nullptr;
    }
    Device** codec_slot = (direction == AUDIO_CODEC_DIR_INPUT) ? &data->input_codec : &data->output_codec;
    Device* current = *codec_slot;
    if (preferred == current) {
        xSemaphoreGive(data->mutex);
        put_codec(preferred);
        return;
    }

    AudioStreamHandleImpl** open_slot = (direction == AUDIO_CODEC_DIR_INPUT) ? &data->open_input : &data->open_output;
    AudioStreamHandleImpl* open_handle = *open_slot;
    auto* reservation = reinterpret_cast<AudioStreamHandleImpl*>(1);
    AudioStreamHandleImpl* drained_handle = nullptr;
    bool must_drain = false;
    bool released_by_handle = false;
    Device** reservation_codec = (direction == AUDIO_CODEC_DIR_INPUT) ? &data->input_reservation_codec : &data->output_reservation_codec;
    bool must_wait_for_open = (event == DEVICE_EVENT_STOPPED && open_handle == reservation && *reservation_codec == current);
    if (open_handle != nullptr && open_handle != reservation) {
        if (event == DEVICE_EVENT_STOPPED && open_handle->codec == current) {
            open_handle->codec = nullptr;
            released_by_handle = true;
            // read/write_stream capture `codec` into a local before this callback's mutex
            // window can run, so I/O already past that point is still using the pointer
            // we just nulled out -- wait for it before returning, since our caller (the
            // STOPPED event's source) frees that Device's memory right after we return.
            must_drain = (open_handle->busy_count > 0);
            if (must_drain) {
                // Own semaphore, since close_stream() can be waiting on drain_semaphore
                // concurrently for this same handle. Take a lifetime ref too so a concurrent
                // close_stream() can't free `handle` out from under this wait.
                open_handle->listener_drain_semaphore = xSemaphoreCreateBinary();
                open_handle->lifetime_refs++;
            }
            drained_handle = open_handle;
        }
        open_handle->listener_closed = true;
        *open_slot = nullptr;
        if (open_handle->codec != nullptr) {
            data->detached_handles.push_back(open_handle);
        }
    }
    *codec_slot = preferred;
    LOG_I(
        TAG,
        "Re-bound %s codec: %s -> %s",
        (direction == AUDIO_CODEC_DIR_INPUT) ? "input" : "output",
        (current != nullptr) ? current->name : "(none)",
        (preferred != nullptr) ? preferred->name : "(none)"
    );
    xSemaphoreGive(data->mutex);

    if (must_drain && drained_handle->listener_drain_semaphore != nullptr) {
        // Bounded to 2s (comfortably covers every timeout this codebase's callers use), since
        // there's no way to cancel an in-flight audio_codec_read/write call.
        xSemaphoreTake(drained_handle->listener_drain_semaphore, pdMS_TO_TICKS(2000));
        if (release_lifetime_ref(data, drained_handle)) {
            delete drained_handle;
        }
    }

    if (must_wait_for_open) {
        // open_stream() is between reserving the slot and audio_codec_open() returning, so
        // there's no handle yet to mark listener_closed/drain: poll for the reservation to
        // resolve instead. Bounded for the same reason as the drain wait above.
        for (int waited_ms = 0; waited_ms < 2000; waited_ms += 20) {
            xSemaphoreTake(data->mutex, portMAX_DELAY);
            bool resolved = (*reservation_codec != current);
            xSemaphoreGive(data->mutex);
            if (resolved) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }

    // The references of the slot and of the handle
    put_codec(current);
    if (released_by_handle) {
        put_codec(current);
    }
    notify_change(data, data->self, direction, AUDIO_STREAM_CHANGE_CODEC);
}

/** Invalidates the detached handles of a codec that stopped, as its memory is freed after the event */
void invalidate_detached_handles(AudioStreamData* data, Device* codec) {
    std::vector<AudioStreamHandleImpl*> drained;
    size_t released = 0;
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    for (auto* handle : data->detached_handles) {
        if (handle->codec != codec) {
            continue;
        }
        handle->codec = nullptr;
        released++;
        // Same as for the open handle in rebind_direction(): I/O can still use the codec
        if (handle->busy_count > 0) {
            if (handle->listener_drain_semaphore == nullptr) {
                handle->listener_drain_semaphore = xSemaphoreCreateBinary();
            }
            if (handle->listener_drain_semaphore != nullptr) {
                handle->lifetime_refs++;
                drained.push_back(handle);
            }
        }
    }
    std::erase_if(data->detached_handles, [](const AudioStreamHandleImpl* handle) { return handle->codec == nullptr; });
    xSemaphoreGive(data->mutex);

    for (auto* handle : drained) {
        xSemaphoreTake(handle->listener_drain_semaphore, pdMS_TO_TICKS(2000));
        if (release_lifetime_ref(data, handle)) {
            delete handle;
        }
    }
    for (size_t i = 0; i < released; i++) {
        put_codec(codec);
    }
}

void on_codec_device_event(const void*, const void* event_data, size_t, void* context) {
    auto* data = static_cast<AudioStreamData*>(context);
    const auto& [dev, event] = *static_cast<const DeviceEventInfo*>(event_data);
    if (device_get_type(dev) != &AUDIO_CODEC_TYPE) {
        return;
    }
    if (event != DEVICE_EVENT_STARTED && event != DEVICE_EVENT_STOPPED) {
        return;
    }

    if (event == DEVICE_EVENT_STOPPED) {
        invalidate_detached_handles(data, dev);
    }
    rebind_direction(data, AUDIO_CODEC_DIR_INPUT, event);
    rebind_direction(data, AUDIO_CODEC_DIR_OUTPUT, event);
}

// region AudioStreamApi

error_t open_stream(Device* device, const struct AudioStreamConfig* config, AudioCodecDirection direction, AudioStreamHandle* out_handle) {
    if (config->bits_per_sample != 8 && config->bits_per_sample != 16
        && config->bits_per_sample != 24 && config->bits_per_sample != 32) {
        // bytes_per_frame/codec_bytes_per_frame below assume a whole number of bytes per
        // sample; anything else corrupts every frame-size calculation in read/write_stream.
        return ERROR_INVALID_ARGUMENT;
    }

    if (config->channels == 0) {
        return ERROR_INVALID_ARGUMENT;
    }

    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }

    bool is_input = (direction == AUDIO_CODEC_DIR_INPUT);
    Device* codec = codec_for_direction(data, direction);
    if (codec == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }

    xSemaphoreTake(data->mutex, portMAX_DELAY);

    if ((is_input && !data->input_enabled) || (!is_input && !data->output_enabled)) {
        xSemaphoreGive(data->mutex);
        put_codec(codec);
        return ERROR_NOT_ALLOWED;
    }

    AudioStreamHandleImpl** slot = is_input ? &data->open_input : &data->open_output;
    if (*slot != nullptr) {
        xSemaphoreGive(data->mutex);
        put_codec(codec);
        return ERROR_INVALID_STATE;
    }

    // Reserve the slot with a placeholder so concurrent opens can't race past the check
    // above while we do the (potentially slow) codec open below outside the lock.
    auto* reservation = reinterpret_cast<AudioStreamHandleImpl*>(1);
    *slot = reservation;
    // See input_reservation_codec's comment: no handle exists yet for a concurrent STOPPED
    // event to mark listener_closed on, so it polls this instead.
    Device** reservation_codec = is_input ? &data->input_reservation_codec : &data->output_reservation_codec;
    *reservation_codec = codec;
    xSemaphoreGive(data->mutex);

    uint32_t codec_rate = 0;
    if (audio_codec_get_native_sample_rate(codec, direction, &codec_rate) != ERROR_NONE || codec_rate == 0) {
        release_failed_reservation(data, is_input, codec);
        put_codec(codec);
        return ERROR_RESOURCE;
    }

    // Must open with the codec's native channel layout (e.g. 4 for a 4-slot TDM mic ADC):
    // opening with the app's count can silently corrupt the stream (ES7210 TDM halves its bit
    // depth for <= 2 channels). We convert to the app's requested layout ourselves.
    uint8_t codec_channels = config->channels;
    if (audio_codec_get_native_channels(codec, direction, &codec_channels) != ERROR_NONE || codec_channels == 0) {
        codec_channels = config->channels;
    }

    struct AudioCodecStreamConfig codec_config = {
        .sample_rate = codec_rate,
        .bits_per_sample = config->bits_per_sample,
        .channels = codec_channels,
        .direction = direction,
    };

    if (audio_codec_open(codec, &codec_config) != ERROR_NONE) {
        LOG_E(TAG, "Failed to open codec for %s", is_input ? "input" : "output");
        release_failed_reservation(data, is_input, codec);
        put_codec(codec);
        return ERROR_RESOURCE;
    }

    // The chip is initialized now -- replay any volume/mute settings that were requested
    // before this stream existed (set_volume/set_mute cache them but the chip rejects them
    // until opened).
    if (is_input) {
        audio_codec_set_volume(codec, AUDIO_CODEC_DIR_INPUT, data->input_volume);
        audio_codec_set_mute(codec, AUDIO_CODEC_DIR_INPUT, data->input_muted);
    } else {
        audio_codec_set_volume(codec, AUDIO_CODEC_DIR_OUTPUT, data->output_volume);
        audio_codec_set_mute(codec, AUDIO_CODEC_DIR_OUTPUT, data->output_muted);
    }

    auto* handle = new AudioStreamHandleImpl();
    handle->device = device;
    handle->direction = direction;
    handle->config = *config;
    handle->codec = codec;
    handle->codec_rate = codec_rate;
    handle->codec_channels = codec_channels;
    handle->bytes_per_frame = (uint8_t) ((config->bits_per_sample / 8) * config->channels);
    handle->codec_bytes_per_frame = (uint8_t) ((config->bits_per_sample / 8) * codec_channels);
    if (is_input) {
        audio_codec_get_input_gain_multiplier(codec, &handle->input_gain);
    }
    handle->drain_semaphore = xSemaphoreCreateBinary();
    if (handle->drain_semaphore == nullptr) {
        LOG_E(TAG, "Failed to create drain semaphore");
        delete handle;
        audio_codec_close(codec);
        xSemaphoreTake(data->mutex, portMAX_DELAY);
        if (*slot == reservation) { *slot = nullptr; }
        *reservation_codec = nullptr;
        (is_input ? data->input_deferred_close_codec : data->output_deferred_close_codec) = nullptr;
        xSemaphoreGive(data->mutex);
        put_codec(codec);
        return ERROR_OUT_OF_MEMORY;
    }

    xSemaphoreTake(data->mutex, portMAX_DELAY);
    Device* bound_codec = is_input ? data->input_codec : data->output_codec;
    const bool enabled = is_input ? data->input_enabled : data->output_enabled;
    if (bound_codec != codec || !enabled) {
        // The direction was disabled, or a codec device event re-bound this direction to another codec while we were
        // opening this one (e.g. USB headphones attached mid-open). Undo the open instead
        // of committing a handle whose codec no longer matches the slot: the app's retry
        // picks up the new codec.
        if (*slot == reservation) {
            *slot = nullptr;
        }
        *reservation_codec = nullptr;
        (is_input ? data->input_deferred_close_codec : data->output_deferred_close_codec) = nullptr;
        xSemaphoreGive(data->mutex);
        audio_codec_close(codec);
        put_codec(codec);
        vSemaphoreDelete(handle->drain_semaphore);
        delete handle;
        return enabled ? ERROR_RESOURCE : ERROR_NOT_ALLOWED;
    }
    *slot = handle;
    *reservation_codec = nullptr;
    // The new stream owns the codec that a detached handle left open for it
    (is_input ? data->input_deferred_close_codec : data->output_deferred_close_codec) = nullptr;
    xSemaphoreGive(data->mutex);

    *out_handle = handle;
    return ERROR_NONE;
}

error_t open_input(Device* device, const struct AudioStreamConfig* config, AudioStreamHandle* out_handle) {
    return open_stream(device, config, AUDIO_CODEC_DIR_INPUT, out_handle);
}

error_t open_output(Device* device, const struct AudioStreamConfig* config, AudioStreamHandle* out_handle) {
    return open_stream(device, config, AUDIO_CODEC_DIR_OUTPUT, out_handle);
}

error_t read_stream(AudioStreamHandle handle_base, void* out_data, size_t data_size, size_t* bytes_read, TickType_t timeout) {
    auto* handle = static_cast<AudioStreamHandleImpl*>(handle_base);
    if (handle->direction != AUDIO_CODEC_DIR_INPUT || handle->bytes_per_frame == 0) {
        return ERROR_INVALID_STATE;
    }

    auto* data = GET_DATA(handle->device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }

    size_t requested_frames = data_size / handle->bytes_per_frame;
    if (requested_frames == 0) {
        if (bytes_read != nullptr) {
            *bytes_read = 0;
        }
        return ERROR_NONE;
    }

    Device* codec = nullptr;
    if (!io_begin(data, handle, &codec)) {
        return ERROR_INVALID_STATE;
    }

    bool same_rate = (handle->codec_rate == handle->config.sample_rate);
    bool same_channels = (handle->codec_channels == handle->config.channels);

    size_t read_bytes = 0;
    error_t result;
    if (same_rate && same_channels) {
        size_t codec_bytes_read = 0;
        result = audio_codec_read(codec, out_data, data_size, &codec_bytes_read, timeout);
        read_bytes = codec_bytes_read;
    } else {
        // Read enough codec-rate frames to produce the requested number of output-rate frames.
        size_t codec_frames = (size_t) ((double) requested_frames * ((double) handle->codec_rate / (double) handle->config.sample_rate)) + 2;
        size_t codec_bytes_needed = codec_frames * handle->codec_bytes_per_frame;
        if (handle->codec_buffer.size() < codec_bytes_needed) {
            handle->codec_buffer.resize(codec_bytes_needed);
        }

        size_t codec_bytes_read = 0;
        result = audio_codec_read(codec, handle->codec_buffer.data(), codec_bytes_needed, &codec_bytes_read, timeout);
        if (result == ERROR_NONE) {
            size_t codec_frames_read = codec_bytes_read / handle->codec_bytes_per_frame;
            const int16_t* rate_input = reinterpret_cast<const int16_t*>(handle->codec_buffer.data());
            uint8_t rate_input_channels = handle->codec_channels;
            size_t rate_input_frames = codec_frames_read;

            // Downmix first (while still at the codec's higher rate -- cheaper) if needed.
            if (!same_channels) {
                size_t convert_bytes_needed = codec_frames_read * handle->bytes_per_frame;
                if (handle->convert_buffer.size() < convert_bytes_needed) {
                    handle->convert_buffer.resize(convert_bytes_needed);
                }
                convert_channels_s16(rate_input, codec_frames_read, handle->codec_channels,
                                   reinterpret_cast<int16_t*>(handle->convert_buffer.data()), handle->config.channels);
                rate_input = reinterpret_cast<const int16_t*>(handle->convert_buffer.data());
                rate_input_channels = handle->config.channels;
            }

            size_t out_frames = resample_s16(
                rate_input, rate_input_frames, rate_input_channels,
                handle->codec_rate, handle->config.sample_rate,
                reinterpret_cast<int16_t*>(out_data), requested_frames);

            read_bytes = out_frames * handle->bytes_per_frame;
        }
    }

    if (bytes_read != nullptr) {
        *bytes_read = read_bytes;
    }

    if (result == ERROR_NONE && handle->input_gain != 1.0f && read_bytes > 0) {
        auto* samples = reinterpret_cast<int16_t*>(out_data);
        size_t sample_count = read_bytes / sizeof(int16_t);
        for (size_t i = 0; i < sample_count; i++) {
            float boosted = (float) samples[i] * handle->input_gain;
            samples[i] = (int16_t) (boosted < -32768.0f ? -32768.0f : boosted > 32767.0f ? 32767.0f : boosted);
        }
    }

    // Codecs such as the ES8311 have no ADC mute, so input mute is applied here by discarding
    // the captured signal. Apply it regardless of the read result: a codec can report partial
    // bytes together with an error, and those bytes must not leak while muted. Also honour the
    // codec's reported mute state so another client's direct mute is reflected in the samples.
    if (read_bytes > 0) {
        xSemaphoreTake(data->mutex, portMAX_DELAY);
        bool muted = data->input_muted;
        xSemaphoreGive(data->mutex);

        if (!muted) {
            bool codec_muted = false;
            if (audio_codec_get_mute(codec, AUDIO_CODEC_DIR_INPUT, &codec_muted) == ERROR_NONE) {
                muted = codec_muted;
            }
        }

        if (muted) {
            memset(out_data, 0, read_bytes);
        }
    }

    io_end(data, handle);
    put_codec(codec);
    return result;
}

error_t write_stream(AudioStreamHandle handle_base, const void* in_data, size_t data_size, size_t* bytes_written, TickType_t timeout) {
    auto* handle = static_cast<AudioStreamHandleImpl*>(handle_base);
    if (handle->direction != AUDIO_CODEC_DIR_OUTPUT || handle->bytes_per_frame == 0) {
        return ERROR_INVALID_STATE;
    }

    auto* data = GET_DATA(handle->device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }

    size_t in_frames = data_size / handle->bytes_per_frame;
    if (in_frames == 0) {
        if (bytes_written != nullptr) {
            *bytes_written = 0;
        }
        return ERROR_NONE;
    }

    Device* codec = nullptr;
    if (!io_begin(data, handle, &codec)) {
        return ERROR_INVALID_STATE;
    }

    bool same_rate = (handle->codec_rate == handle->config.sample_rate);
    bool same_channels = (handle->codec_channels == handle->config.channels);

    const TickType_t write_start = xTaskGetTickCount();
    if (handle->stat_writes > 0) {
        const uint32_t gap_ms = pdTICKS_TO_MS(write_start - handle->stat_last_write_end);
        handle->stat_max_gap_ms = std::max(handle->stat_max_gap_ms, gap_ms);
        if (gap_ms > PLAYBACK_BUFFER_MS) {
            handle->stat_late_writes++;
        }
    }

    error_t result;
    // A write that fails is tried again with the same input, which has to be resampled from the same position
    ContinuousResampler resampler_before_write;
    bool restore_resampler = false;
    if (same_rate && same_channels) {
        size_t codec_bytes_written = 0;
        result = audio_codec_write(codec, in_data, data_size, &codec_bytes_written, timeout);
        if (bytes_written != nullptr) {
            // Report in terms of input bytes consumed, matching codec_bytes_written 1:1 here.
            *bytes_written = codec_bytes_written;
        }
    } else {
        const int16_t* rate_input = reinterpret_cast<const int16_t*>(in_data);
        uint8_t rate_input_channels = handle->config.channels;
        size_t rate_input_frames = in_frames;

        // Upmix/downmix first (while still at the app's rate -- cheaper if downmixing) if needed.
        if (!same_channels) {
            size_t convert_bytes_needed = in_frames * handle->codec_bytes_per_frame;
            if (handle->convert_buffer.size() < convert_bytes_needed) {
                handle->convert_buffer.resize(convert_bytes_needed);
            }
            convert_channels_s16(rate_input, in_frames, handle->config.channels,
                               reinterpret_cast<int16_t*>(handle->convert_buffer.data()), handle->codec_channels);
            rate_input = reinterpret_cast<const int16_t*>(handle->convert_buffer.data());
            rate_input_channels = handle->codec_channels;
        }

        size_t codec_frame_capacity = (size_t) ((double) rate_input_frames * ((double) handle->codec_rate / (double) handle->config.sample_rate)) + 2;
        size_t codec_bytes_capacity = codec_frame_capacity * handle->codec_bytes_per_frame;
        if (handle->codec_buffer.size() < codec_bytes_capacity) {
            handle->codec_buffer.resize(codec_bytes_capacity);
        }

        size_t codec_frames;
        if (same_rate) {
            codec_frames = rate_input_frames;
            std::memcpy(handle->codec_buffer.data(), rate_input, rate_input_frames * handle->codec_bytes_per_frame);
        } else {
            // The state carries over to the next write, so the writes' seams don't click
            resampler_before_write = handle->write_resampler;
            restore_resampler = true;
            codec_frames = handle->write_resampler.process(
                rate_input, rate_input_frames, rate_input_channels,
                handle->config.sample_rate, handle->codec_rate,
                reinterpret_cast<int16_t*>(handle->codec_buffer.data()), codec_frame_capacity);
        }

        size_t codec_bytes_to_write = codec_frames * handle->codec_bytes_per_frame;
        size_t codec_bytes_written = 0;
        result = audio_codec_write(codec, handle->codec_buffer.data(), codec_bytes_to_write, &codec_bytes_written, timeout);
        if (result != ERROR_NONE && restore_resampler) {
            handle->write_resampler = resampler_before_write;
        }
        if (result == ERROR_NONE && bytes_written != nullptr) {
            // The caller provided `data_size` worth of input; we consumed all of it (resampled/converted).
            *bytes_written = data_size;
        }
    }

    handle->stat_last_write_end = xTaskGetTickCount();
    handle->stat_writes++;
    handle->stat_max_write_ms = std::max<uint32_t>(handle->stat_max_write_ms, pdTICKS_TO_MS(handle->stat_last_write_end - write_start));
    handle->stat_audio_frames += in_frames;

    io_end(data, handle);
    put_codec(codec);
    return result;
}

error_t close_stream(AudioStreamHandle handle_base) {
    auto* handle = static_cast<AudioStreamHandleImpl*>(handle_base);
    auto* data = GET_DATA(handle->device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }

    bool is_input = (handle->direction == AUDIO_CODEC_DIR_INPUT);
    AudioStreamHandleImpl** slot = is_input ? &data->open_input : &data->open_output;

    xSemaphoreTake(data->mutex, portMAX_DELAY);
    if (handle->closing) {
        // Already being closed by another caller
        xSemaphoreGive(data->mutex);
        return ERROR_NONE;
    }
    handle->closing = true;
    if (*slot == handle) {
        *slot = nullptr;
    }
    std::erase(data->detached_handles, handle);
    bool must_drain = (handle->busy_count > 0);
    // Close the codec this handle was opened against - NOT the current slot value, which may
    // since have been re-bound to a different codec by a device event. Read under the mutex:
    // on_codec_device_event() nulls this same field (also under the mutex) right before the
    // codec Device's memory is freed, so reading it unlocked could race and capture a pointer
    // that's about to dangle.
    Device* codec = handle->codec;
    Device* referenced_codec = codec;
    handle->codec = nullptr;
    // A handle that a re-bind detached can share its codec with a newer stream, e.g. after switching away from
    // the codec and back. That stream owns the codec now, so it stays open. An open that only reserved it
    // closes it when it fails.
    if (handle->listener_closed && codec != nullptr && is_codec_owned(data, codec, handle)) {
        if (data->input_reservation_codec == codec) {
            data->input_deferred_close_codec = codec;
        }
        if (data->output_reservation_codec == codec) {
            data->output_deferred_close_codec = codec;
        }
        codec = nullptr;
    }
    xSemaphoreGive(data->mutex);

    if (must_drain && handle->drain_semaphore != nullptr) {
        xSemaphoreTake(handle->drain_semaphore, portMAX_DELAY);
    }

    if (handle->direction == AUDIO_CODEC_DIR_OUTPUT && handle->stat_writes > 0) {
        LOG_I(TAG, "Playback of %u ms in %u writes: %u late (gap > %u ms), longest gap %u ms, longest write %u ms",
            static_cast<unsigned>(handle->stat_audio_frames * 1000 / handle->config.sample_rate), static_cast<unsigned>(handle->stat_writes),
            static_cast<unsigned>(handle->stat_late_writes), static_cast<unsigned>(PLAYBACK_BUFFER_MS),
            static_cast<unsigned>(handle->stat_max_gap_ms), static_cast<unsigned>(handle->stat_max_write_ms));
    }

    if (codec != nullptr) {
        audio_codec_close(codec);
    }
    put_codec(referenced_codec);

    // Releases this call's (the app's) lifetime reference. If a codec-hotplug listener is
    // concurrently waiting to drain this same handle (see AudioStreamHandleImpl's comment), its
    // own reference keeps `handle` alive until it finishes too - only the last release actually
    // deletes it.
    if (release_lifetime_ref(data, handle)) {
        delete handle;
    }
    return ERROR_NONE;
}

error_t set_volume(Device* device, AudioCodecDirection direction, float volume_percent) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }
    Device* codec = codec_for_direction(data, direction);
    if (codec == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }

    bool is_input = (direction == AUDIO_CODEC_DIR_INPUT);
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    if (is_input) { data->input_volume = volume_percent; } else { data->output_volume = volume_percent; }
    xSemaphoreGive(data->mutex);

    // The chip rejects this until it's been opened by a stream of this direction; that's
    // fine -- the cached value above gets replayed in open_stream() once it is.
    audio_codec_set_volume(codec, direction, volume_percent);
    put_codec(codec);
    notify_change(data, device, direction, AUDIO_STREAM_CHANGE_VOLUME);
    return ERROR_NONE;
}

error_t get_volume(Device* device, AudioCodecDirection direction, float* volume_percent) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }
    Device* codec = codec_for_direction(data, direction);
    if (codec == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }

    const error_t error = audio_codec_get_volume(codec, direction, volume_percent);
    put_codec(codec);
    if (error == ERROR_NONE) {
        return ERROR_NONE;
    }

    // Codec not open yet -- report the cached/desired value instead.
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    *volume_percent = (direction == AUDIO_CODEC_DIR_INPUT) ? data->input_volume : data->output_volume;
    xSemaphoreGive(data->mutex);
    return ERROR_NONE;
}

error_t set_mute(Device* device, AudioCodecDirection direction, bool muted) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }
    Device* codec = codec_for_direction(data, direction);
    if (codec == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }

    bool is_input = (direction == AUDIO_CODEC_DIR_INPUT);
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    if (is_input) { data->input_muted = muted; } else { data->output_muted = muted; }
    xSemaphoreGive(data->mutex);

    // As with volume, the chip may reject this until opened; cached value is replayed
    // in open_stream().
    audio_codec_set_mute(codec, direction, muted);
    put_codec(codec);
    notify_change(data, device, direction, AUDIO_STREAM_CHANGE_MUTE);
    return ERROR_NONE;
}

error_t get_mute(Device* device, AudioCodecDirection direction, bool* muted) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }
    Device* codec = codec_for_direction(data, direction);
    if (codec == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }

    // Input mute is applied in read_stream() (most simple codecs, including the ES8311, have no
    // ADC mute), so the cached flag is authoritative there. Also include the codec's own mute
    // state in case another client muted it directly. Output mute is a real codec control.
    if (direction == AUDIO_CODEC_DIR_INPUT) {
        bool codec_muted = false;
        const bool codec_has_mute = audio_codec_get_mute(codec, direction, &codec_muted) == ERROR_NONE;
        put_codec(codec);
        xSemaphoreTake(data->mutex, portMAX_DELAY);
        const bool software_muted = data->input_muted;
        xSemaphoreGive(data->mutex);
        *muted = software_muted || (codec_has_mute && codec_muted);
        return ERROR_NONE;
    }

    const error_t error = audio_codec_get_mute(codec, direction, muted);
    put_codec(codec);
    if (error == ERROR_NONE) {
        return ERROR_NONE;
    }

    xSemaphoreTake(data->mutex, portMAX_DELAY);
    *muted = data->output_muted;
    xSemaphoreGive(data->mutex);
    return ERROR_NONE;
}

/**
 * Ends the open stream of a direction and closes its codec. The handle stays valid until its owner closes it, as the
 * owner can use it at any time.
 */
void end_open_stream(AudioStreamData* data, bool is_input) {
    auto* reservation = reinterpret_cast<AudioStreamHandleImpl*>(1);
    AudioStreamHandleImpl** slot = is_input ? &data->open_input : &data->open_output;

    xSemaphoreTake(data->mutex, portMAX_DELAY);
    AudioStreamHandleImpl* handle = *slot;
    // An open that only reserved the slot finds out itself that the direction is disabled
    if (handle == nullptr || handle == reservation) {
        xSemaphoreGive(data->mutex);
        return;
    }
    *slot = nullptr;
    handle->listener_closed = true;
    Device* codec = handle->codec;
    handle->codec = nullptr;
    const bool must_drain = handle->busy_count > 0;
    if (must_drain) {
        handle->listener_drain_semaphore = xSemaphoreCreateBinary();
        // Keeps the handle when its owner closes it during the wait
        handle->lifetime_refs++;
    }
    xSemaphoreGive(data->mutex);

    if (must_drain) {
        if (handle->listener_drain_semaphore != nullptr) {
            xSemaphoreTake(handle->listener_drain_semaphore, portMAX_DELAY);
        }
        if (release_lifetime_ref(data, handle)) {
            delete handle;
        }
    }
    if (codec != nullptr) {
        audio_codec_close(codec);
    }
    put_codec(codec);
}

error_t set_enabled(Device* device, AudioCodecDirection direction, bool enabled) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }

    bool is_input = (direction == AUDIO_CODEC_DIR_INPUT);
    Device* codec = codec_for_direction(data, direction);
    const bool has_codec = codec != nullptr;
    put_codec(codec);

    // Kept without a codec too, so a codec that is connected later can't be opened while it's disabled
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    if (is_input) {
        data->input_enabled = enabled;
    } else {
        data->output_enabled = enabled;
    }
    if (!has_codec) {
        xSemaphoreGive(data->mutex);
        // The state changed, so it's saved like with a codec
        notify_change(data, device, direction, AUDIO_STREAM_CHANGE_ENABLED);
        return ERROR_NOT_SUPPORTED;
    }
    xSemaphoreGive(data->mutex);

    if (!enabled) {
        end_open_stream(data, is_input);
    }

    notify_change(data, device, direction, AUDIO_STREAM_CHANGE_ENABLED);
    return ERROR_NONE;
}

error_t get_enabled(Device* device, AudioCodecDirection direction, bool* enabled) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }
    // Kept without a codec too, see set_enabled()
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    *enabled = (direction == AUDIO_CODEC_DIR_INPUT) ? data->input_enabled : data->output_enabled;
    xSemaphoreGive(data->mutex);
    return ERROR_NONE;
}

error_t is_supported(Device* device, AudioCodecDirection direction, bool* supported) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }
    Device* codec = codec_for_direction(data, direction);
    *supported = codec != nullptr;
    put_codec(codec);
    return ERROR_NONE;
}

error_t set_change_callback(Device* device, AudioStreamChangeCallback callback, void* user_data) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_RESOURCE;
    }

    xSemaphoreTake(data->mutex, portMAX_DELAY);
    data->change_callback = callback;
    data->change_callback_user_data = user_data;
    xSemaphoreGive(data->mutex);
    return ERROR_NONE;
}

error_t set_preferred_codec(Device* device, AudioCodecDirection direction, const char* codec_name) {
    auto* data = GET_DATA(device);
    const char* name = (codec_name != nullptr) ? codec_name : "";
    if (strlen(name) >= CODEC_NAME_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    xSemaphoreTake(data->mutex, portMAX_DELAY);
    strcpy((direction == AUDIO_CODEC_DIR_INPUT) ? data->input_preferred : data->output_preferred, name);
    xSemaphoreGive(data->mutex);
    rebind_direction(data, direction, DEVICE_EVENT_STARTED);
    return ERROR_NONE;
}

error_t get_codec(Device* device, AudioCodecDirection direction, Device** out_codec) {
    *out_codec = codec_for_direction(GET_DATA(device), direction);
    return ERROR_NONE;
}

static const struct AudioStreamApi API = {
    .open_input = open_input,
    .open_output = open_output,
    .read = read_stream,
    .write = write_stream,
    .close = close_stream,
    .set_volume = set_volume,
    .get_volume = get_volume,
    .set_mute = set_mute,
    .get_mute = get_mute,
    .set_enabled = set_enabled,
    .get_enabled = get_enabled,
    .is_supported = is_supported,
    .set_change_callback = set_change_callback,
    .set_preferred_codec = set_preferred_codec,
    .get_codec = get_codec,
};

// endregion

// region Driver lifecycle

error_t start_device(Device* device) {
    auto* data = new AudioStreamData();
    data->mutex = xSemaphoreCreateMutex();
    if (data->mutex == nullptr) {
        delete data;
        return ERROR_OUT_OF_MEMORY;
    }
    data->self = device;
    device_set_driver_data(device, data);
    const error_t error = event_subscribe_callback(device_event_channel(), nullptr, on_codec_device_event, data, &data->device_subscription);
    if (error != ERROR_NONE) {
        device_set_driver_data(device, nullptr);
        vSemaphoreDelete(data->mutex);
        delete data;
    }
    return error;
}

error_t stop_device(Device* device) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_NONE;
    }

    // Stop reacting to codec device events before tearing anything down.
    event_unsubscribe(data->device_subscription);

    if (data->open_input != nullptr) {
        close_stream(data->open_input);
    }
    if (data->open_output != nullptr) {
        close_stream(data->open_output);
    }
    // The owners of these handles can't close them anymore
    for (auto* handle : data->detached_handles) {
        put_codec(handle->codec);
        handle->codec = nullptr;
    }
    put_codec(data->input_codec);
    put_codec(data->output_codec);

    device_set_driver_data(device, nullptr);
    if (data->mutex != nullptr) {
        vSemaphoreDelete(data->mutex);
    }
    delete data;
    return ERROR_NONE;
}

// endregion

} // namespace

extern "C" {

Driver audio_stream_driver = {
    .name = "audio-stream",
    .compatible = (const char*[]) { "audio-stream", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = &API,
    .device_type = &AUDIO_STREAM_TYPE,
    .internal = nullptr,
};

Device audio_stream_device = {
    .address = 0,
    .name = "audio-stream0",
    .config = nullptr,
    .parent = nullptr,
    .flags = 0,
    .internal = nullptr,
};

}
