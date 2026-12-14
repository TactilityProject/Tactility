// SPDX-License-Identifier: Apache-2.0
#include "lr1110_radio.h"

#include "lr11x0_radiolib_hal.h"

#include <tactility/Memory.hpp>

#include <tactility/check.h>
#include <tactility/concurrent/event_group.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/drivers/antenna_switch.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/log.h>

#include <initializer_list>

#include <RadioLib.h>

#include <esp_random.h>

#define TAG "lr1110"

namespace {

// TX-done wait is derived from the packet's time-on-air: fixed timeouts either
// false-time-out on slow configs (high SF / narrow BW, airtime up to seconds) or
// wait needlessly long on fast ones. The margin covers PA ramp and command latency;
// the fallback is used only when RadioLib can't compute airtime for the modem config.
constexpr auto LR1110_TX_TIMEOUT_MARGIN_MILLIS = 1000;
constexpr auto LR1110_TX_TIMEOUT_FALLBACK_MILLIS = 2000;
constexpr uint32_t LR1110_INTERRUPT_BIT = (1 << 0);
constexpr uint32_t LR1110_IRQ_EVENT_BIT = (1 << 1);
constexpr uint32_t LR1110_QUEUED_TX_BIT = (1 << 2);
constexpr uint32_t LR1110_REQUEST_BIT = (1 << 3);
constexpr uint32_t LR1110_RESPONSE_BIT = (1 << 0);
// Preamble and sync word detection are latched in the IRQ status for isReceiving(), but only RX done is routed to the IRQ line
constexpr auto LR1110_IRQ_FLAGS = RADIOLIB_IRQ_RX_DEFAULT_FLAGS | (1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED) | (1UL << RADIOLIB_IRQ_SYNC_WORD_VALID);
constexpr auto LR1110_REQUEST_TIMEOUT_MILLIS = 1000;
constexpr auto LR1110_RX_RETRY_MILLIS = 1000;
constexpr auto LR1110_CAD_TIMEOUT_MILLIS = 500;
constexpr auto LR1110_LBT_MAX_ATTEMPTS = 5;
constexpr auto LR1110_LBT_BACKOFF_MIN_MILLIS = 20;
constexpr auto LR1110_LBT_BACKOFF_MAX_MILLIS = 200;
constexpr size_t LR1110_THREAD_STACK_SIZE = 4096;

const char* toString(enum RadioState state) {
    switch (state) {
        case RADIO_STATE_OFF:
            return "off";
        case RADIO_STATE_ON_PENDING:
            return "on-pending";
        case RADIO_STATE_ON:
            return "on";
        case RADIO_STATE_OFF_PENDING:
            return "off-pending";
        case RADIO_STATE_ERROR:
            return "error";
        default:
            return "unknown";
    }
}

const char* toString(enum RadioModulation modulation) {
    switch (modulation) {
        case RADIO_MODULATION_NONE:
            return "none";
        case RADIO_MODULATION_FSK:
            return "FSK";
        case RADIO_MODULATION_LORA:
            return "LoRa";
        case RADIO_MODULATION_LR_FHSS:
            return "LR-FHSS";
        default:
            return "unknown";
    }
}

const char* toString(enum RadioParameter parameter) {
    switch (parameter) {
        case RADIO_PARAMETER_POWER:
            return "power";
        case RADIO_PARAMETER_BOOSTED_GAIN:
            return "boosted gain";
        case RADIO_PARAMETER_FREQUENCY:
            return "frequency";
        case RADIO_PARAMETER_BANDWIDTH:
            return "bandwidth";
        case RADIO_PARAMETER_SPREADING_FACTOR:
            return "spreading factor";
        case RADIO_PARAMETER_CODING_RATE:
            return "coding rate";
        case RADIO_PARAMETER_SYNC_WORD:
            return "sync word";
        case RADIO_PARAMETER_PREAMBLE_LENGTH:
            return "preamble length";
        case RADIO_PARAMETER_FREQUENCY_DEVIATION:
            return "frequency deviation";
        case RADIO_PARAMETER_DATA_RATE:
            return "data rate";
        case RADIO_PARAMETER_NARROW_GRID:
            return "narrow grid";
        case RADIO_PARAMETER_CURRENT_LIMIT:
            return "current limit";
        case RADIO_PARAMETER_LBT:
            return "listen-before-talk";
        case RADIO_PARAMETER_LBT_RSSI_THRESHOLD:
            return "listen-before-talk RSSI threshold";
        default:
            return "unknown";
    }
}

template<typename T>
constexpr error_t checkLimitsAndApply(T& target, const int32_t value, const int32_t lower, const int32_t upper, const int32_t step = 0) {
    if ((value >= lower) && (value <= upper)) {
        if ((step != 0) && ((value % step) != 0)) {
            return ERROR_OUT_OF_RANGE;
        }

        target = static_cast<T>(value);
        return ERROR_NONE;
    }
    return ERROR_OUT_OF_RANGE;
}

template<typename T>
constexpr error_t checkValuesAndApply(T& target, const int32_t value, std::initializer_list<int32_t> valids) {
    for (int32_t valid : valids) {
        if (value == valid) {
            target = static_cast<T>(value);
            return ERROR_NONE;
        }
    }
    return ERROR_OUT_OF_RANGE;
}

/** Exposes the chip's version and errors, for presence checks and to explain a failed begin() */
class Lr1110Chip final : public LR1110 {
public:
    using LR1110::LR1110;
    using LR11x0::getErrors;
    using LR11x0::getVersion;
};

/** RadioLib's RF switch pins for the DIOs of rf-switch-dios, in the order of its bits */
const uint32_t RF_SWITCH_DIOS[Module::RFSWITCH_MAX_PINS] = {
    RADIOLIB_LR11X0_DIO5,
    RADIOLIB_LR11X0_DIO6,
    RADIOLIB_LR11X0_DIO7,
    RADIOLIB_LR11X0_DIO8,
    RADIOLIB_LR11X0_DIO10,
};

} // namespace

struct Lr1110Radio::RadioParts {
    Lr11x0RadiolibHal hal;
    Module radioModule;
    Lr1110Chip radio;

    explicit RadioParts(const Settings& settings)
        : hal(settings.spi_host, settings.spi_frequency_hz, settings.spi_controller)
        , radioModule(&hal, settings.pin_cs, RADIOLIB_NC, settings.pin_reset, settings.pin_busy)
        , radio(&radioModule) {}
};

Lr1110Radio::Lr1110Radio(const Settings& settings)
    : settings(settings) {
    recursive_mutex_construct(&mutex);
    mutex_construct(&requestMutex);
    event_group_construct(&events);
    event_group_construct(&responses);
    parts = tt::newObject<RadioParts>(settings);
    check(parts != nullptr);
}

Lr1110Radio::~Lr1110Radio() {
    setEnabled(false);
    tt::deleteObject(parts);
    event_group_destruct(&responses);
    event_group_destruct(&events);
    mutex_destruct(&requestMutex);
    recursive_mutex_destruct(&mutex);
}

// Datasheet: NRESET must be held low for at least 100 us
constexpr uint32_t RESET_PULSE_MICROS = 200;

error_t Lr1110Radio::probe() const {
    // NRESET output, idle high. BUSY input without pull-up: some modules drive BUSY through a
    // series resistor, which an internal pull-up overpowers.
    gpio_config_t reset_conf = {
        .pin_bit_mask = (1ULL << settings.pin_reset),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&reset_conf);
    gpio_set_level(settings.pin_reset, 1);

    gpio_config_t busy_conf = {
        .pin_bit_mask = (1ULL << settings.pin_busy),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&busy_conf);

    // Reset pulse (datasheet: NRESET low for >= 100 us triggers a full reset)
    const int busyBeforeReset = gpio_get_level(settings.pin_busy);
    gpio_set_level(settings.pin_reset, 0);
    delay_micros(RESET_PULSE_MICROS);
    const int busyDuringReset = gpio_get_level(settings.pin_busy);
    gpio_set_level(settings.pin_reset, 1);

    // After reset the chip boots with BUSY high, then drives BUSY low once it
    // reaches standby. A line stuck high means no chip is answering.
    constexpr auto PROBE_TIMEOUT_MILLIS = 300;
    // BUSY level per millisecond after the reset, logged when the probe fails
    char busyTrace[PROBE_TIMEOUT_MILLIS + 2] = {};
    int elapsed = 0;
    while (true) {
        const int busy = gpio_get_level(settings.pin_busy);
        busyTrace[elapsed] = busy ? '1' : '0';
        if (busy == 0) {
            break;
        }
        if (elapsed >= PROBE_TIMEOUT_MILLIS) {
            LOG_E(TAG, "Probe failed: BUSY (GPIO %d) stuck high after reset — module absent or unpowered?", settings.pin_busy);
            LOG_E(TAG, "BUSY before reset %d, during reset %d, after reset per ms: %s", busyBeforeReset, busyDuringReset, busyTrace);
            return ERROR_RESOURCE;
        }
        delay_millis(1);
        elapsed++;
    }

    LOG_I(TAG, "Probe OK: LR1110 answered reset in ~%d ms (BUSY low)", elapsed);
    return ERROR_NONE;
}

// region Thread lifecycle

void Lr1110Radio::irqIsr(void* context) {
    auto* self = static_cast<Lr1110Radio*>(context);
    // The IRQ line is armed as a HIGH_LEVEL interrupt (edge types are unreliable on the
    // ESP32 per erratum 3.11). A level interrupt re-fires for as long as the line
    // is asserted, so mask it here and let the radio thread re-arm once it has
    // cleared the modem IRQ (which drops the line low again).
    gpio_descriptor_disable_interrupt(self->settings.irq);
    event_group_set(self->events, LR1110_IRQ_EVENT_BIT);
}

int32_t Lr1110Radio::threadMainStatic(void* context) {
    return static_cast<Lr1110Radio*>(context)->threadMain();
}

bool Lr1110Radio::isThreadInterrupted() const {
    lock();
    const bool interrupted = threadInterrupted;
    unlock();
    return interrupted;
}

int32_t Lr1110Radio::threadMain() {
    int rc = doBegin(getModulation());
    bool hasRx = false;
    if (rc != 0) {
        return rc;
    }
    setState(RADIO_STATE_ON);

    while (!isThreadInterrupted()) {
        // Re-arm the IRQ line: the ISR masks the HIGH_LEVEL interrupt on each fire, so the
        // modem's next RX/TX-done needs it enabled again. The line is low here (the
        // previous IRQ was cleared by doReceive()/doTransmit()); re-arming while it
        // were still asserted would just self-fire once and be absorbed by the
        // empty-read guard in doReceive().
        gpio_descriptor_enable_interrupt(settings.irq);

        hasRx = doListen();

        // Thread might've been interrupted in the meanwhile
        if (isThreadInterrupted()) {
            break;
        }

        // Service a received packet before deciding to transmit: an RX-done and a
        // queued TX can coincide in the same iteration, and dropping the RX here would
        // lose the packet outright.
        if (hasRx) {
            doReceive();
        }
        if (getTxQueueSize() > 0) {
            doTransmit();
            // One wake is set for any number of queued packets
            if (getTxQueueSize() > 0) {
                event_group_set(events, LR1110_QUEUED_TX_BIT);
            }
        }
    }

    doEnd();
    return 0;
}

error_t Lr1110Radio::setEnabled(bool enabled) {
    lock();

    if (stopping) {
        unlock();
        return ERROR_RESOURCE_BUSY;
    }

    if (enabled) {
        if ((thread != nullptr) && (thread_get_state(thread) != THREAD_STATE_STOPPED)) {
            LOG_W(TAG, "Already started");
            unlock();
            return ERROR_NONE;
        }

        if (modulation == RADIO_MODULATION_NONE) {
            LOG_E(TAG, "Cannot enable without a modulation set");
            unlock();
            return ERROR_INVALID_STATE;
        }

        if (thread != nullptr) {
            thread_free(thread);
            thread = nullptr;
        }

        threadInterrupted = false;
        setState(RADIO_STATE_ON_PENDING);

        thread = thread_alloc_full("LR1110", LR1110_THREAD_STACK_SIZE, threadMainStatic, this, tskNO_AFFINITY);
        if (thread == nullptr) {
            setState(RADIO_STATE_ERROR);
            unlock();
            return ERROR_OUT_OF_MEMORY;
        }
        thread_set_stack_external(thread, true);
        thread_set_priority(thread, THREAD_PRIORITY_HIGH);

        if (thread_start(thread) != ERROR_NONE) {
            thread_free(thread);
            thread = nullptr;
            setState(RADIO_STATE_ERROR);
            unlock();
            return ERROR_UNDEFINED;
        }

        unlock();
        return ERROR_NONE;
    } else {
        setState(RADIO_STATE_OFF_PENDING);

        if (thread != nullptr) {
            threadInterrupted = true;
            event_group_set(events, LR1110_INTERRUPT_BIT);

            if (thread_get_state(thread) != THREAD_STATE_STOPPED) {
                stopping = true;
                // Unlock so the thread can lock
                unlock();
                thread_join(thread, portMAX_DELAY, pdMS_TO_TICKS(10));
                lock();
                stopping = false;
            }

            thread_free(thread);
            thread = nullptr;
        }

        setState(RADIO_STATE_OFF);
        unlock();
        return ERROR_NONE;
    }
}

// endregion

// region State, modulation and callbacks

enum RadioState Lr1110Radio::getState() const {
    lock();
    const auto result = state;
    unlock();
    return result;
}

error_t Lr1110Radio::setAntenna(uint32_t antenna) {
    lock();

    error_t result = ERROR_NONE;
    if (settings.antenna_switch == nullptr) {
        result = ERROR_NOT_SUPPORTED;
    } else if (!device_is_ready(settings.antenna_switch) || state != RADIO_STATE_OFF) {
        result = ERROR_INVALID_STATE;
    } else {
        result = antenna_switch_set_antenna(settings.antenna_switch, antenna);
    }

    unlock();
    return result;
}

void Lr1110Radio::setState(enum RadioState newState) {
    lock();
    if (state == newState) {
        unlock();
        return;
    }
    LOG_I(TAG, "State: %s -> %s", toString(state), toString(newState));
    state = newState;
    unlock();

    radio_state_event_emit(settings.device, newState);
}

error_t Lr1110Radio::setModulation(enum RadioModulation newModulation) {
    if (!((newModulation == RADIO_MODULATION_NONE) || canTransmit(newModulation) || canReceive(newModulation))) {
        return ERROR_NOT_SUPPORTED;
    }

    // Held across the check and the change, so an enable can't come in between
    lock();
    if (stopping || (state == RADIO_STATE_ON_PENDING) || (state == RADIO_STATE_ON)) {
        unlock();
        return ERROR_INVALID_STATE;
    }
    LOG_I(TAG, "Modulation set to %s", toString(newModulation));
    modulation = newModulation;
    unlock();
    return ERROR_NONE;
}

enum RadioModulation Lr1110Radio::getModulation() const {
    lock();
    const auto result = modulation;
    unlock();
    return result;
}

error_t Lr1110Radio::publishRx(const uint8_t* data, size_t length, float rssi, float snr) {
    return radio_rx_event_emit(settings.device, data, length, rssi, snr);
}

error_t Lr1110Radio::publishTx(RadioTxId id, enum RadioTransmissionState txState) {
    return radio_tx_event_emit(settings.device, id, txState);
}

// endregion

// region TX queue

size_t Lr1110Radio::getTxQueueSize() const {
    lock();
    const auto size = txQueue.size();
    unlock();
    return size;
}

Lr1110Radio::TxItem Lr1110Radio::popNextQueuedTx() {
    lock();
    auto tx = std::move(txQueue.front());
    txQueue.pop_front();
    unlock();
    return tx;
}

error_t Lr1110Radio::transmit(const uint8_t* data, size_t length, RadioTxId* id) {
    TxItem item = {.id = 0, .data = tt::std::vector<uint8_t>(data, data + length)};
    lock();
    const auto txId = lastTxId;
    lastTxId++;
    unlock();
    item.id = txId;

    // QUEUED is the first event of a transmission, so it's published before the radio thread can take the packet
    publishTx(txId, RADIO_TRANSMISSION_STATE_QUEUED);

    lock();
    txQueue.push_back(std::move(item));
    LOG_D(TAG, "TX id=%d queued: %u bytes (queue depth %u)", (int)txId, (unsigned)length, (unsigned)txQueue.size());
    unlock();
    event_group_set(events, LR1110_QUEUED_TX_BIT);

    if (id != nullptr) {
        *id = txId;
    }
    return ERROR_NONE;
}

// endregion

// region Parameters

error_t Lr1110Radio::setBaseParameter(enum RadioParameter parameter, int32_t value) {
    switch (parameter) {
        case RADIO_PARAMETER_POWER:
            return checkLimitsAndApply(power, value, -9, 22);
        case RADIO_PARAMETER_BOOSTED_GAIN:
            return checkLimitsAndApply(boostedGain, value, 0, 1, 1);
        case RADIO_PARAMETER_LBT:
            return checkLimitsAndApply(lbt, value, 0, 1, 1);
        case RADIO_PARAMETER_LBT_RSSI_THRESHOLD:
            return checkLimitsAndApply(lbtRssiThreshold, value, -140, 0);
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

error_t Lr1110Radio::setLoraParameter(enum RadioParameter parameter, int32_t value) {
    switch (parameter) {
        // Frequency in Hz (150..960 MHz)
        case RADIO_PARAMETER_FREQUENCY:
            return checkLimitsAndApply(frequency, value, 150000000, 960000000);
        // Bandwidth in Hz (RadioLib's supported LoRa bandwidths, expressed in Hz)
        case RADIO_PARAMETER_BANDWIDTH:
            return checkValuesAndApply(bandwidth, value, {62500, 125000, 250000, 500000});
        case RADIO_PARAMETER_SPREADING_FACTOR:
            return checkLimitsAndApply(spreadingFactor, value, 5, 12, 1);
        case RADIO_PARAMETER_CODING_RATE:
            return checkLimitsAndApply(codingRate, value, 5, 8, 1);
        case RADIO_PARAMETER_SYNC_WORD:
            return checkLimitsAndApply(syncWord, value, 0, 255);
        case RADIO_PARAMETER_PREAMBLE_LENGTH:
            return checkLimitsAndApply(preambleLength, value, 0, 65535);
        default:
            break;
    }

    LOG_W(TAG, "Tried to set unsupported LoRa parameter \"%s\" to %d", toString(parameter), (int)value);
    return ERROR_NOT_SUPPORTED;
}

error_t Lr1110Radio::setFskParameter(enum RadioParameter parameter, int32_t value) {
    switch (parameter) {
        // Frequency in Hz (150..960 MHz)
        case RADIO_PARAMETER_FREQUENCY:
            return checkLimitsAndApply(frequency, value, 150000000, 960000000);
        // RX bandwidth in Hz (RadioLib's supported FSK bandwidths, expressed in Hz)
        case RADIO_PARAMETER_BANDWIDTH:
            return checkValuesAndApply(bandwidth, value, {4800, 5800, 7300, 9700, 11700, 14600, 19500, 23400, 29300, 39000, 46900, 58600, 78200, 93800, 117300, 156200, 187200, 234300, 312000, 373600, 467000});
        case RADIO_PARAMETER_PREAMBLE_LENGTH:
            return checkLimitsAndApply(preambleLength, value, 0, 65535);
        // Bit rate in bit/s (0.6..300 kbps)
        case RADIO_PARAMETER_DATA_RATE:
            return checkLimitsAndApply(bitRate, value, 600, 300000);
        // Frequency deviation in Hz (0..200 kHz)
        case RADIO_PARAMETER_FREQUENCY_DEVIATION:
            return checkLimitsAndApply(frequencyDeviation, value, 0, 200000);
        default:
            break;
    }

    LOG_W(TAG, "Tried to set unsupported FSK parameter \"%s\" to %d", toString(parameter), (int)value);
    return ERROR_NOT_SUPPORTED;
}

error_t Lr1110Radio::setParameter(enum RadioParameter parameter, int32_t value) {
    lock();

    error_t result = setBaseParameter(parameter, value);
    if (result == ERROR_NOT_SUPPORTED) {
        switch (modulation) {
            case RADIO_MODULATION_LORA:
                result = setLoraParameter(parameter, value);
                break;
            case RADIO_MODULATION_FSK:
                result = setFskParameter(parameter, value);
                break;
            default:
                break;
        }
    }

    if (result == ERROR_NONE) {
        LOG_D(TAG, "Parameter %s = %d", toString(parameter), (int)value);
    }

    unlock();
    return result;
}

error_t Lr1110Radio::getBaseParameter(enum RadioParameter parameter, int32_t* value) const {
    switch (parameter) {
        case RADIO_PARAMETER_POWER:
            *value = power;
            return ERROR_NONE;
        case RADIO_PARAMETER_BOOSTED_GAIN:
            *value = boostedGain;
            return ERROR_NONE;
        case RADIO_PARAMETER_LBT:
            *value = lbt;
            return ERROR_NONE;
        case RADIO_PARAMETER_LBT_RSSI_THRESHOLD:
            *value = lbtRssiThreshold;
            return ERROR_NONE;
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

error_t Lr1110Radio::getLoraParameter(enum RadioParameter parameter, int32_t* value) const {
    switch (parameter) {
        case RADIO_PARAMETER_FREQUENCY:
            *value = frequency;
            return ERROR_NONE;
        case RADIO_PARAMETER_BANDWIDTH:
            *value = bandwidth;
            return ERROR_NONE;
        case RADIO_PARAMETER_SPREADING_FACTOR:
            *value = spreadingFactor;
            return ERROR_NONE;
        case RADIO_PARAMETER_CODING_RATE:
            *value = codingRate;
            return ERROR_NONE;
        case RADIO_PARAMETER_SYNC_WORD:
            *value = syncWord;
            return ERROR_NONE;
        case RADIO_PARAMETER_PREAMBLE_LENGTH:
            *value = preambleLength;
            return ERROR_NONE;
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

error_t Lr1110Radio::getFskParameter(enum RadioParameter parameter, int32_t* value) const {
    switch (parameter) {
        case RADIO_PARAMETER_FREQUENCY:
            *value = frequency;
            return ERROR_NONE;
        case RADIO_PARAMETER_BANDWIDTH:
            *value = bandwidth;
            return ERROR_NONE;
        case RADIO_PARAMETER_DATA_RATE:
            *value = bitRate;
            return ERROR_NONE;
        case RADIO_PARAMETER_FREQUENCY_DEVIATION:
            *value = frequencyDeviation;
            return ERROR_NONE;
        case RADIO_PARAMETER_PREAMBLE_LENGTH:
            *value = preambleLength;
            return ERROR_NONE;
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

error_t Lr1110Radio::getParameter(enum RadioParameter parameter, int32_t* value) const {
    lock();

    // No warnings are emitted to be able to discover parameters by return status
    error_t result = getBaseParameter(parameter, value);
    if (result == ERROR_NOT_SUPPORTED) {
        switch (modulation) {
            case RADIO_MODULATION_LORA:
                result = getLoraParameter(parameter, value);
                break;
            case RADIO_MODULATION_FSK:
                result = getFskParameter(parameter, value);
                break;
            default:
                break;
        }
    }

    unlock();
    return result;
}

// endregion

// region Radio operations (radio thread only)

// The IRQ line (DIO9) uses the GPIO descriptor callback API in HIGH_LEVEL mode. The interrupt is
// armed (enabled) per cycle by the radio thread loop and masked by the ISR on each
// fire; the modem asserts it for RX/TX-done, which the driver clears by reading
// the packet or finishing the transmission. Edge-triggered interrupts are avoided
// on purpose (ESP32 erratum 3.11: subsequent edge interrupts may be missed, which
// for a radio would drop an RX/TX-done and stall the thread).
bool Lr1110Radio::registerIrqIsr() {
    gpio_flags_t flags = GPIO_FLAG_DIRECTION_INPUT;
    flags = GPIO_FLAG_INTERRUPT_TO_OPTIONS(flags, GPIO_INTERRUPT_HIGH_LEVEL);
    if (gpio_descriptor_set_flags(settings.irq, flags) != ERROR_NONE ||
        gpio_descriptor_add_callback(settings.irq, irqIsr, this) != ERROR_NONE) {
        LOG_E(TAG, "Failed to install IRQ interrupt");
        return false;
    }
    return true;
}

void Lr1110Radio::unregisterIrqIsr() {
    gpio_descriptor_disable_interrupt(settings.irq);
    gpio_descriptor_remove_callback(settings.irq);
}

int Lr1110Radio::doBegin(enum RadioModulation beginModulation) {
    int16_t rc = RADIOLIB_ERR_NONE;
    auto& radio = parts->radio;

    // Parameter changes take effect on the next start
    lock();
    active = {
        .modulation = beginModulation,
        .power = power,
        .frequency = frequency,
        .bandwidth = bandwidth,
        .spreadingFactor = spreadingFactor,
        .codingRate = codingRate,
        .syncWord = syncWord,
        .preambleLength = preambleLength,
        .bitRate = bitRate,
        .frequencyDeviation = frequencyDeviation,
        .boostedGain = boostedGain,
        .lbt = lbt,
        .lbtRssiThreshold = lbtRssiThreshold,
    };
    unlock();

    // RadioLib can't tell when the HAL fails to add its SPI device
    parts->hal.spiBegin();
    if (!parts->hal.isSpiReady()) {
        LOG_E(TAG, "SPI device unavailable");
        setState(RADIO_STATE_ERROR);
        return -1;
    }

    // RadioLib takes MHz/kHz/kbps floats; the driver stores Hz/bit/s integers.
    const float frequencyMhz = static_cast<float>(active.frequency) / 1000000.0f;
    const float bandwidthKhz = static_cast<float>(active.bandwidth) / 1000.0f;

    if (beginModulation == RADIO_MODULATION_LORA) {
        LOG_I(
            TAG,
            "Starting LoRa: %.3f MHz, BW %.2f kHz, SF%u, CR 4/%u, sync 0x%02X, preamble %u, %d dBm, TCXO %.1f V",
            frequencyMhz,
            bandwidthKhz,
            active.spreadingFactor,
            active.codingRate,
            active.syncWord,
            active.preambleLength,
            active.power,
            settings.tcxo_voltage
        );
        rc = radio.begin(
            frequencyMhz,
            bandwidthKhz,
            active.spreadingFactor,
            active.codingRate,
            active.syncWord,
            active.power,
            active.preambleLength,
            settings.tcxo_voltage
        );
    } else if (beginModulation == RADIO_MODULATION_FSK) {
        const float bitRateKbps = static_cast<float>(active.bitRate) / 1000.0f;
        const float frequencyDeviationKhz = static_cast<float>(active.frequencyDeviation) / 1000.0f;
        LOG_I(
            TAG,
            "Starting FSK: %.3f MHz, %.2f kbps, deviation %.1f kHz, BW %.1f kHz, preamble %u, %d dBm",
            frequencyMhz,
            bitRateKbps,
            frequencyDeviationKhz,
            bandwidthKhz,
            active.preambleLength,
            active.power
        );
        rc = radio.beginGFSK(
            frequencyMhz,
            bitRateKbps,
            frequencyDeviationKhz,
            bandwidthKhz,
            active.power,
            active.preambleLength,
            settings.tcxo_voltage
        );
    } else {
        LOG_E(TAG, "LR1110 not capable of modulation \"%s\"", toString(beginModulation));
        setState(RADIO_STATE_ERROR);
        return -1;
    }

    if (rc != RADIOLIB_ERR_NONE) {
        uint16_t errors = 0;
        radio.getErrors(&errors);
        // Error bits: 0 LF RC calibration, 1 HF RC calibration, 2 ADC calibration, 3 PLL calibration, 4 image calibration, 5 HF XOSC start, 6 LF XOSC start, 7 PLL lock
        LOG_E(TAG, "RadioLib initialization failed with code %hi, chip errors 0x%04X", rc, (unsigned)errors);
        setState(RADIO_STATE_ERROR);
        return -1;
    }

    uint8_t hardware = 0;
    uint8_t chip = 0;
    uint8_t firmwareMajor = 0;
    uint8_t firmwareMinor = 0;
    if (radio.getVersion(&hardware, &chip, &firmwareMajor, &firmwareMinor) == RADIOLIB_ERR_NONE) {
        LOG_I(TAG, "Hardware 0x%02X, firmware %u.%02X", hardware, firmwareMajor, firmwareMinor);
    }

    // begin() selects the LDO
    rc = settings.use_regulator_ldo ? radio.setRegulatorLDO() : radio.setRegulatorDCDC();
    if (rc != RADIOLIB_ERR_NONE) {
        LOG_E(TAG, "Setting the %s regulator failed with code %hi", settings.use_regulator_ldo ? "LDO" : "DC-DC", rc);
        setState(RADIO_STATE_ERROR);
        return -1;
    }

    // begin() resets the chip, so the RF switch is configured afterwards
    if (settings.rf_switch_dios != 0) {
        uint32_t pins[Module::RFSWITCH_MAX_PINS];
        for (size_t i = 0; i < Module::RFSWITCH_MAX_PINS; i++) {
            pins[i] = (settings.rf_switch_dios & (1U << i)) ? RF_SWITCH_DIOS[i] : RADIOLIB_NC;
        }
        // The levels are those of the HAL, which uses 1 for high
        const auto levels = [](uint8_t mask, uint32_t* values) {
            for (size_t i = 0; i < Module::RFSWITCH_MAX_PINS; i++) {
                values[i] = (mask & (1U << i)) ? 1U : 0U;
            }
        };
        Module::RfSwitchMode_t table[] = {
            { LR11x0::MODE_STBY, {} },
            { LR11x0::MODE_RX, {} },
            { LR11x0::MODE_TX, {} },
            { LR11x0::MODE_TX_HP, {} },
            END_OF_MODE_TABLE,
        };
        levels(settings.rf_switch_standby, table[0].values);
        levels(settings.rf_switch_rx, table[1].values);
        levels(settings.rf_switch_tx, table[2].values);
        levels(settings.rf_switch_tx_hp, table[3].values);
        radio.setRfSwitchTable(pins, table);
    }

    rc = radio.setRxBoostedGainMode(active.boostedGain);
    if (rc != RADIOLIB_ERR_NONE) {
        LOG_E(TAG, "Setting RX boosted gain to %s failed with code %hi", active.boostedGain ? "true" : "false", rc);
        setState(RADIO_STATE_ERROR);
        return -1;
    }

    if (!registerIrqIsr()) {
        radio.sleep();
        setState(RADIO_STATE_ERROR);
        return -1;
    }
    LOG_I(TAG, "Modem initialized (chip verified by RadioLib)");
    return 0;
}

void Lr1110Radio::doEnd() {
    unregisterIrqIsr();
    // Leave the modem in its lowest-power state; the next enable runs a full begin()
    const int16_t rc = parts->radio.sleep();
    if (rc != RADIOLIB_ERR_NONE) {
        LOG_W(TAG, "Putting modem to sleep failed with code %hi", rc);
    } else {
        LOG_I(TAG, "Modem put to sleep");
    }
}

bool Lr1110Radio::isReceptionInProgress() {
    const RadioModulation currentModulation = active.modulation;
    const uint32_t spreading = active.spreadingFactor;
    const uint32_t bandwidthHz = static_cast<uint32_t>(active.bandwidth);
    const uint32_t coding = active.codingRate;
    const uint32_t preambleSymbols = active.preambleLength;
    auto& radio = parts->radio;
    // One flag reports a valid FSK sync word and a valid LoRa header
    constexpr uint32_t preambleFlags = RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED;
    constexpr uint32_t headerFlags = RADIOLIB_LR11X0_IRQ_SYNC_WORD_HEADER_VALID;
    constexpr uint32_t detected = preambleFlags | headerFlags;
    constexpr uint32_t ended = RADIOLIB_LR11X0_IRQ_RX_DONE | RADIOLIB_LR11X0_IRQ_HEADER_ERR | RADIOLIB_LR11X0_IRQ_CRC_ERR | RADIOLIB_LR11X0_IRQ_TIMEOUT;
    const uint32_t irq = radio.getIrqFlags();
    if ((irq & detected) == 0 || (irq & ended) != 0) {
        // A reception that failed without RX done leaves its detection flags latched
        if ((irq & ended) != 0 && (irq & RADIOLIB_LR11X0_IRQ_RX_DONE) == 0) {
            radio.clearIrqFlags(detected | ended);
        }
        receptionSeenAt = 0;
        headerSeen = false;
        return false;
    }

    // The time limits are those of LoRa
    if (currentModulation != RADIO_MODULATION_LORA || bandwidthHz == 0) {
        return true;
    }

    const uint64_t symbolMicros = (1000000ULL << spreading) / bandwidthHz;
    const uint32_t syncCoefficient = (spreading <= 6) ? 25 : 17;
    const uint32_t preambleMillis = static_cast<uint32_t>(((preambleSymbols + 8) * 4 + syncCoefficient) * symbolMicros / 4 / 1000) + 1;
    const uint32_t packetMillis = radio.getTimeOnAir(RADIOLIB_LR11X0_MAX_PACKET_LENGTH) / 1000;
    uint32_t payloadMillis = (packetMillis > preambleMillis) ? packetMillis - preambleMillis : LR1110_TX_TIMEOUT_FALLBACK_MILLIS;
    // The sender may use a higher coding rate
    if (coding >= 5 && coding < 8) {
        payloadMillis = payloadMillis * 8 / coding;
    }

    const TickType_t now = xTaskGetTickCount();
    const bool header = (irq & headerFlags) != 0;
    if (receptionSeenAt == 0 || (header && !headerSeen)) {
        receptionSeenAt = now;
        headerSeen = header;
    }
    const uint32_t limitMillis = headerSeen ? payloadMillis : preambleMillis;
    if (now - receptionSeenAt > pdMS_TO_TICKS(limitMillis)) {
        radio.clearIrqFlags(headerSeen ? detected : preambleFlags);
        receptionSeenAt = 0;
        headerSeen = false;
        return false;
    }
    return true;
}

void Lr1110Radio::doTransmit() {
    currentTx = popNextQueuedTx();
    auto& radio = parts->radio;

    // Standby would abort the packet, so the sender decides when to try again
    if (isReceptionInProgress()) {
        LOG_I(TAG, "TX id=%d: receiving a packet", (int)currentTx.id);
        resumeReceive = true;
        publishTx(currentTx.id, RADIO_TRANSMISSION_STATE_CHANNEL_BUSY);
        return;
    }

    int16_t rc = radio.standby();
    if (rc != RADIOLIB_ERR_NONE) {
        LOG_W(TAG, "RadioLib returned %hi on TX standby", rc);
    }

    switch (waitForClearChannel()) {
        case ChannelState::Clear:
            break;
        case ChannelState::Busy:
            LOG_W(TAG, "TX id=%d: channel busy", (int)currentTx.id);
            publishTx(currentTx.id, RADIO_TRANSMISSION_STATE_CHANNEL_BUSY);
            return;
        case ChannelState::Failed:
            if (!isThreadInterrupted()) {
                LOG_E(TAG, "TX id=%d: listen-before-talk failed", (int)currentTx.id);
            }
            publishTx(currentTx.id, RADIO_TRANSMISSION_STATE_ERROR);
            return;
    }

    // The ISR masks the interrupt when the RX-done of a received packet fires, so it's armed for the TX-done
    radio.clearIrqFlags(RADIOLIB_LR11X0_IRQ_ALL);
    event_group_clear(events, LR1110_IRQ_EVENT_BIT);
    gpio_descriptor_enable_interrupt(settings.irq);

    LOG_I(TAG, "TX id=%d: %u bytes (%u more queued)", (int)currentTx.id, (unsigned)currentTx.data.size(), (unsigned)getTxQueueSize());
    rc = radio.startTransmit(currentTx.data.data(), currentTx.data.size());
    if (rc != RADIOLIB_ERR_NONE) {
        LOG_E(TAG, "Error transmitting id=%d, rc=%hi", (int)currentTx.id, rc);
        publishTx(currentTx.id, RADIO_TRANSMISSION_STATE_ERROR);
        return;
    }

    publishTx(currentTx.id, RADIO_TRANSMISSION_STATE_TRANSMIT_PENDING);

    // Time-on-air (microseconds) for the current modem config; 0 if RadioLib can't
    // compute it, in which case fall back to a fixed timeout.
    const uint32_t airtimeMillis = radio.getTimeOnAir(currentTx.data.size()) / 1000;
    const uint32_t txTimeoutMillis = (airtimeMillis > 0)
        ? (airtimeMillis + LR1110_TX_TIMEOUT_MARGIN_MILLIS)
        : LR1110_TX_TIMEOUT_FALLBACK_MILLIS;

    // The IRQ line only tells that the modem raised an interrupt, so the modem's status tells which
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(txTimeoutMillis);
    bool done = false;
    while (!done && !isThreadInterrupted()) {
        const TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0) {
            break;
        }
        uint32_t flags = 0;
        event_group_wait(events, LR1110_INTERRUPT_BIT | LR1110_IRQ_EVENT_BIT, false, true, &flags, deadline - now);
        if ((flags & LR1110_IRQ_EVENT_BIT) == 0) {
            continue;
        }
        const uint32_t irq = radio.getIrqFlags();
        if ((irq & RADIOLIB_LR11X0_IRQ_TX_DONE) != 0) {
            done = true;
        } else if ((irq & RADIOLIB_LR11X0_IRQ_TIMEOUT) != 0) {
            break;
        } else {
            radio.clearIrqFlags(irq);
            gpio_descriptor_enable_interrupt(settings.irq);
        }
    }

    // Clean up after transmission
    radio.finishTransmit();

    // Publish a terminal state so a caller that queued this TX still gets a final callback for its id
    // when setEnabled(false) races with an in-flight transmit.
    if (isThreadInterrupted()) {
        publishTx(currentTx.id, RADIO_TRANSMISSION_STATE_ERROR);
    } else if (done) {
        LOG_I(TAG, "TX id=%d: done", (int)currentTx.id);
        publishTx(currentTx.id, RADIO_TRANSMISSION_STATE_TRANSMITTED);
    } else {
        LOG_W(TAG, "TX id=%d: no TX-done IRQ within %u ms", (int)currentTx.id, (unsigned)txTimeoutMillis);
        publishTx(currentTx.id, RADIO_TRANSMISSION_STATE_TIMEOUT);
    }
}

bool Lr1110Radio::doListen() {
    auto& radio = parts->radio;

    // A packet that held back a transmission is still coming in. Duty-cycled RX needs the LoRa preamble.
    int16_t rc = RADIOLIB_ERR_NONE;
    if (resumeReceive) {
        resumeReceive = false;
    } else if (active.modulation == RADIO_MODULATION_LORA) {
        rc = radio.startReceiveDutyCycleAuto(active.preambleLength, 0, LR1110_IRQ_FLAGS);
    } else {
        rc = radio.startReceive(RADIOLIB_LR11X0_RX_TIMEOUT_INF, LR1110_IRQ_FLAGS);
    }
    if (rc != RADIOLIB_ERR_NONE) {
        LOG_E(TAG, "Error starting RX, RadioLib returned %hi", rc);
        setState(RADIO_STATE_ERROR);
        // Retry later, or sooner when the radio is turned off
        event_group_wait(events, LR1110_INTERRUPT_BIT, false, false, nullptr, pdMS_TO_TICKS(LR1110_RX_RETRY_MILLIS));
        return false;
    }
    if (getState() == RADIO_STATE_ERROR) {
        setState(RADIO_STATE_ON);
    }

    while (true) {
        uint32_t flags = 0;
        event_group_wait(
            events,
            LR1110_INTERRUPT_BIT | LR1110_IRQ_EVENT_BIT | LR1110_QUEUED_TX_BIT | LR1110_REQUEST_BIT,
            false,
            false,
            &flags,
            portMAX_DELAY
        );
        // Requests are served without leaving RX, so a packet in flight isn't lost
        if ((flags & (LR1110_INTERRUPT_BIT | LR1110_IRQ_EVENT_BIT | LR1110_QUEUED_TX_BIT)) == 0) {
            event_group_clear(events, LR1110_REQUEST_BIT);
            handleRequest();
            continue;
        }
        event_group_clear(events, flags & (LR1110_INTERRUPT_BIT | LR1110_IRQ_EVENT_BIT | LR1110_QUEUED_TX_BIT));
        // A packet that arrived after the wake is received before a transmission can discard it
        if ((event_group_get(events) & LR1110_IRQ_EVENT_BIT) != 0) {
            event_group_clear(events, LR1110_IRQ_EVENT_BIT);
            flags |= LR1110_IRQ_EVENT_BIT;
        }
        return (flags & LR1110_IRQ_EVENT_BIT) != 0;
    }
}

void Lr1110Radio::doReceive() {
    auto& radio = parts->radio;

    uint16_t rxSize = radio.getPacketLength(true);
    tt::std::vector<uint8_t> data(rxSize);
    int16_t rc = radio.readData(data.data(), rxSize);
    if (rc != RADIOLIB_ERR_NONE) {
        LOG_E(TAG, "Error receiving data, RadioLib returned %hi", rc);
    } else if (rxSize == 0) {
        // Empty read: skip silently to avoid log flooding on spurious IRQs.
    } else {
        const float rssi = radio.getRSSI();
        const float snr = radio.getSNR();
        LOG_I(TAG, "RX: %u bytes, RSSI %.1f dBm, SNR %.1f dB", (unsigned)data.size(), rssi, snr);
        publishRx(data.data(), data.size(), rssi, snr);
        radio.finishReceive();
    }
}

Lr1110Radio::ChannelState Lr1110Radio::getChannelState() {
    auto& radio = parts->radio;

    if (active.modulation == RADIO_MODULATION_LORA) {
        // Channel activity detection reports through the IRQ line
        event_group_clear(events, LR1110_IRQ_EVENT_BIT);
        gpio_descriptor_enable_interrupt(settings.irq);
        int16_t rc = radio.startChannelScan();
        if (rc != RADIOLIB_ERR_NONE) {
            LOG_W(TAG, "Channel scan failed to start, RadioLib returned %hi", rc);
            return ChannelState::Failed;
        }
        uint32_t flags = 0;
        event_group_wait(events, LR1110_IRQ_EVENT_BIT, false, true, &flags, pdMS_TO_TICKS(LR1110_CAD_TIMEOUT_MILLIS));
        auto result = ChannelState::Failed;
        if ((flags & LR1110_IRQ_EVENT_BIT) != 0) {
            const int16_t scan = radio.getChannelScanResult();
            if (scan == RADIOLIB_LORA_DETECTED) {
                result = ChannelState::Busy;
            } else if (scan == RADIOLIB_CHANNEL_FREE) {
                result = ChannelState::Clear;
            }
        }
        radio.clearIrqFlags(RADIOLIB_LR11X0_IRQ_ALL);
        radio.standby();
        return result;
    }

    // FSK: sample the RSSI in continuous RX
    if (radio.startReceive() != RADIOLIB_ERR_NONE) {
        return ChannelState::Failed;
    }
    delay_millis(2);
    const float rssi = radio.getRSSI(false);
    radio.standby();
    radio.clearIrqFlags(RADIOLIB_LR11X0_IRQ_ALL);
    return (rssi >= static_cast<float>(active.lbtRssiThreshold)) ? ChannelState::Busy : ChannelState::Clear;
}

Lr1110Radio::ChannelState Lr1110Radio::waitForClearChannel() {
    if (!active.lbt) {
        return ChannelState::Clear;
    }

    for (int attempt = 0; attempt < LR1110_LBT_MAX_ATTEMPTS; attempt++) {
        const auto channel = getChannelState();
        if (channel != ChannelState::Busy) {
            return channel;
        }
        const uint32_t backoffMillis = LR1110_LBT_BACKOFF_MIN_MILLIS + (esp_random() % (LR1110_LBT_BACKOFF_MAX_MILLIS - LR1110_LBT_BACKOFF_MIN_MILLIS));
        LOG_D(TAG, "Channel busy, backing off %u ms", (unsigned)backoffMillis);
        // Returns early when the radio is being turned off
        if (event_group_wait(events, LR1110_INTERRUPT_BIT, false, false, nullptr, pdMS_TO_TICKS(backoffMillis)) == ERROR_NONE) {
            return ChannelState::Failed;
        }
    }
    return ChannelState::Busy;
}

void Lr1110Radio::handleRequest() {
    auto& radio = parts->radio;
    lock();
    const auto request = pendingRequest;
    const auto sequence = requestSequence;
    unlock();

    Response result;
    if (request == Request::Present) {
        uint8_t hardware = 0;
        uint8_t chip = 0;
        uint8_t firmwareMajor = 0;
        uint8_t firmwareMinor = 0;
        const int16_t rc = radio.getVersion(&hardware, &chip, &firmwareMajor, &firmwareMinor);
        result.result = (rc == RADIOLIB_ERR_NONE && chip == RADIOLIB_LR11X0_DEVICE_LR1110) ? ERROR_NONE : ERROR_NOT_FOUND;
    } else if (request == Request::Rssi) {
        result.rssi = radio.getRSSI(false);
    } else if (request == Request::Receiving) {
        result.receiving = isReceptionInProgress();
    }

    lock();
    response = result;
    responseSequence = sequence;
    unlock();
    event_group_set(responses, LR1110_RESPONSE_BIT);
}

error_t Lr1110Radio::performRequest(Request request, Response* result) {
    if (getState() != RADIO_STATE_ON) {
        return ERROR_INVALID_STATE;
    }

    mutex_lock(&requestMutex);
    lock();
    pendingRequest = request;
    const uint32_t sequence = ++requestSequence;
    unlock();
    event_group_clear(responses, LR1110_RESPONSE_BIT);
    event_group_set(events, LR1110_REQUEST_BIT);

    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(LR1110_REQUEST_TIMEOUT_MILLIS);
    error_t outcome = ERROR_TIMEOUT;
    while (true) {
        const TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0 ||
            event_group_wait(responses, LR1110_RESPONSE_BIT, false, true, nullptr, deadline - now) != ERROR_NONE) {
            break;
        }
        lock();
        const bool matches = responseSequence == sequence;
        if (matches) {
            *result = response;
        }
        unlock();
        if (matches) {
            outcome = result->result;
            break;
        }
    }
    mutex_unlock(&requestMutex);
    return outcome;
}

error_t Lr1110Radio::getRssi(float* rssi) {
    Response result;
    const error_t outcome = performRequest(Request::Rssi, &result);
    if (outcome == ERROR_NONE) {
        *rssi = result.rssi;
    }
    return outcome;
}

error_t Lr1110Radio::checkPresent() {
    if (getState() != RADIO_STATE_ON) {
        return ERROR_NONE;
    }
    // A busy or changing radio counts as present
    Response result;
    return (performRequest(Request::Present, &result) == ERROR_NOT_FOUND) ? ERROR_NOT_FOUND : ERROR_NONE;
}

error_t Lr1110Radio::isReceiving(bool* receiving) {
    Response result;
    const error_t outcome = performRequest(Request::Receiving, &result);
    if (outcome == ERROR_NONE) {
        *receiving = result.receiving;
    }
    return outcome;
}

// endregion
