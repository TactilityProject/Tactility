// SPDX-License-Identifier: Apache-2.0
#include <gps_uart/private/nmea.h>
#include <gps_uart/private/receiver.h>

#include <tactility/log.h>

#include <minmea.h>

namespace gps_uart {

constexpr auto* TAG = "gps_uart";

// Receivers send sentences at least once per second
constexpr uint32_t LISTEN_TIMEOUT_MS = 2000;
constexpr uint32_t READ_SLICE_MS = 50;
constexpr int DETECT_IDENTIFY_ATTEMPTS = 2;

bool nmea_wait_for_sentence(SerialPort& port, uint32_t timeout_ms) {
    NmeaLineReader reader;
    const uint32_t start = port.millis();
    while (!port.is_cancelled() && port.millis() - start < timeout_ms) {
        uint8_t byte;
        if (port.read_byte(byte, READ_SLICE_MS) && reader.feed(byte) && minmea_check(reader.line(), true)) {
            return true;
        }
    }
    return false;
}

/** @return true when the receiver has the configuration, also when it was just configured */
static bool ensure_ublox_configured(SerialPort& port, UbxParser& parser, GpsModel model, CheckResult& check) {
    check = ublox_check(port, parser, model);
    if (check == CheckResult::Configured) {
        LOG_I(TAG, "%s is configured", gps_model_to_string(model));
        return true;
    }
    if (check == CheckResult::NoResponse) {
        return false;
    }
    LOG_I(TAG, "Configuring %s", gps_model_to_string(model));
    return ublox_configure(port, parser, model);
}

static PrepareResult detect(SerialPort& port, UbxParser& parser, ReceiverState& state) {
    LOG_I(TAG, "Detecting receiver");
    while (true) {
        // A receiver that has its NMEA output disabled can still answer UBX
        const bool streams_nmea = nmea_wait_for_sentence(port, LISTEN_TIMEOUT_MS);
        if (port.is_cancelled()) {
            return PrepareResult::Cancelled;
        }
        const GpsModel model = ublox_identify(port, parser, DETECT_IDENTIFY_ATTEMPTS);
        if (port.is_cancelled()) {
            return PrepareResult::Cancelled;
        }

        if (ubx_is_ublox(model)) {
            LOG_I(TAG, "Detected %s", gps_model_to_string(model));
            CheckResult check;
            const bool configured = ensure_ublox_configured(port, parser, model, check);
            if (port.is_cancelled()) {
                return PrepareResult::Cancelled;
            }
            if (!configured) {
                LOG_W(TAG, "Failed to configure %s", gps_model_to_string(model));
            }
            state = { model, configured };
            return PrepareResult::Ready;
        }
        if (streams_nmea) {
            LOG_I(TAG, "Using NMEA receiver without configuration");
            state = { GPS_MODEL_UNKNOWN, true };
            return PrepareResult::Ready;
        }
    }
}

/** @return true when the receiver of the remembered state still answers as the same model */
static bool is_same_receiver(SerialPort& port, UbxParser& parser, GpsModel model) {
    // A plain NMEA receiver is recognized by its sentences and by not answering UBX
    if (model == GPS_MODEL_UNKNOWN && !nmea_wait_for_sentence(port, LISTEN_TIMEOUT_MS)) {
        return false;
    }
    return ublox_identify(port, parser, 1) == model;
}

PrepareResult receiver_prepare(SerialPort& port, UbxParser& parser, GpsModel configured_model, ReceiverState& state) {
    if (state.configured && configured_model == GPS_MODEL_UNKNOWN) {
        const bool same = is_same_receiver(port, parser, state.model);
        if (port.is_cancelled()) {
            return PrepareResult::Cancelled;
        }
        if (same) {
            return PrepareResult::Ready;
        }
        LOG_I(TAG, "Receiver changed");
        state = { GPS_MODEL_UNKNOWN, false };
    }
    if (state.configured) {
        return PrepareResult::Ready;
    }

    const GpsModel model = state.model != GPS_MODEL_UNKNOWN ? state.model : configured_model;
    if (ubx_is_ublox(model)) {
        CheckResult check;
        if (ensure_ublox_configured(port, parser, model, check)) {
            state = { model, true };
            return PrepareResult::Ready;
        }
        if (port.is_cancelled()) {
            return PrepareResult::Cancelled;
        }
        LOG_W(TAG, "%s %s", gps_model_to_string(model), check == CheckResult::NoResponse ? "doesn't respond" : "failed to configure");
    } else if (model != GPS_MODEL_UNKNOWN) {
        state = { model, true };
        return PrepareResult::Ready;
    }

    return detect(port, parser, state);
}

} // namespace gps_uart
