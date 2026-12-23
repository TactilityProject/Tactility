// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

// The first byte of a transfer on the SPI or I2C bus
constexpr uint8_t BUS_WRITE_REGISTER = 0x00;
constexpr uint8_t BUS_READ_REGISTER = 0x40;
constexpr uint8_t BUS_LOAD_FIFO = 0x80;
constexpr uint8_t BUS_READ_FIFO = 0x9F;

constexpr uint8_t COMMAND_SET_DEFAULT = 0xC1;
constexpr uint8_t COMMAND_STOP = 0xC2;
constexpr uint8_t COMMAND_TRANSMIT_WITHOUT_CRC = 0xC5;
constexpr uint8_t COMMAND_TRANSMIT_WUPA = 0xC7;
constexpr uint8_t COMMAND_ADJUST_REGULATORS = 0xD6;
constexpr uint8_t COMMAND_CLEAR_FIFO = 0xDB;
constexpr uint8_t COMMAND_MEASURE_VDD = 0xDF;
/** Selects the second register space for the register access that follows in the same transfer */
constexpr uint8_t COMMAND_SPACE_B_ACCESS = 0xFB;

/** Marks the registers of the second register space */
constexpr uint8_t SPACE_B = 0x80;

constexpr uint8_t REGISTER_IO_CONFIGURATION_1 = 0x00;
constexpr uint8_t REGISTER_IO_CONFIGURATION_2 = 0x01;
constexpr uint8_t REGISTER_OPERATION_CONTROL = 0x02;
constexpr uint8_t REGISTER_MODE = 0x03;
constexpr uint8_t REGISTER_BIT_RATE = 0x04;
constexpr uint8_t REGISTER_ISO14443A = 0x05;
constexpr uint8_t REGISTER_STREAM_MODE = 0x09;
constexpr uint8_t REGISTER_AUXILIARY = 0x0A;
constexpr uint8_t REGISTER_RECEIVER_1 = 0x0B;
constexpr uint8_t REGISTER_NO_RESPONSE_TIMER_1 = 0x10;
constexpr uint8_t REGISTER_TIMER_CONTROL = 0x12;
constexpr uint8_t REGISTER_MASK_INTERRUPTS = 0x16;
constexpr uint8_t REGISTER_INTERRUPTS = 0x1A;
constexpr uint8_t REGISTER_FIFO_STATUS_1 = 0x1E;
constexpr uint8_t REGISTER_COLLISION = 0x20;
constexpr uint8_t REGISTER_TX_BYTES_1 = 0x22;
constexpr uint8_t REGISTER_AD_RESULT = 0x25;
constexpr uint8_t REGISTER_ANTENNA_TUNING_A = 0x26;
constexpr uint8_t REGISTER_TX_DRIVER = 0x28;
constexpr uint8_t REGISTER_REGULATOR_CONTROL = 0x2C;
constexpr uint8_t REGISTER_AUXILIARY_DISPLAY = 0x31;
constexpr uint8_t REGISTER_IDENTITY = 0x3F;
constexpr uint8_t REGISTER_EMD_SUPPRESSION = SPACE_B | 0x05;
constexpr uint8_t REGISTER_CORRELATOR_1 = SPACE_B | 0x0C;
constexpr uint8_t REGISTER_AUXILIARY_MODULATION = SPACE_B | 0x28;
constexpr uint8_t REGISTER_RESISTIVE_AM = SPACE_B | 0x2A;
constexpr uint8_t REGISTER_OVERSHOOT_1 = SPACE_B | 0x30;

// REGISTER_IO_CONFIGURATION_1: disables the clock output
constexpr uint8_t IO1_CLOCK_OUTPUT_OFF = 0x07;
// REGISTER_IO_CONFIGURATION_2
constexpr uint8_t IO2_SUPPLY_3V = 1 << 7;
constexpr uint8_t IO2_STRONG_DRIVER = 1 << 2;
// REGISTER_OPERATION_CONTROL
constexpr uint8_t OPERATION_ENABLE = 1 << 7;
constexpr uint8_t OPERATION_RX = 1 << 6;
constexpr uint8_t OPERATION_TX = 1 << 3;
// REGISTER_MODE: the modulation is OOK, unless MODE_AM is set
constexpr uint8_t MODE_ISO14443A = 0x1 << 3;
constexpr uint8_t MODE_FELICA = 0x3 << 3;
constexpr uint8_t MODE_SUBCARRIER_STREAM = 0xE << 3;
constexpr uint8_t MODE_AM = 1 << 2;
// REGISTER_BIT_RATE
constexpr uint8_t BIT_RATE_106 = 0x00;
constexpr uint8_t BIT_RATE_212 = 0x11;
// REGISTER_ISO14443A
constexpr uint8_t ISO14443A_ANTICOLLISION = 1 << 0;
/** The FIFO holds the parity bits of sent frames */
constexpr uint8_t ISO14443A_NO_TX_PARITY = 1 << 7;
/** Keeps the parity bits of responses in the FIFO, without checking them */
constexpr uint8_t ISO14443A_NO_RX_PARITY = 1 << 6;
// REGISTER_AUXILIARY: keeps the checksum of responses in the FIFO, without checking it
constexpr uint8_t AUXILIARY_NO_RX_CRC = 1 << 7;
// REGISTER_TIMER_CONTROL: the no response timer runs in steps of 4096 carrier periods (302 us)
constexpr uint8_t TIMER_NO_RESPONSE_STEP_4096 = 1 << 0;
// REGISTER_REGULATOR_CONTROL
constexpr uint8_t REGULATOR_MANUAL = 1 << 7;
constexpr uint8_t REGULATOR_MEASURE_MASK = 0x07;
// REGISTER_AUXILIARY_DISPLAY
constexpr uint8_t DISPLAY_OSCILLATOR_OK = 1 << 4;
// REGISTER_IDENTITY
constexpr uint8_t IDENTITY_TYPE_MASK = 0xF8;
constexpr uint8_t IDENTITY_TYPE_ST25R3916 = 5 << 3;
// REGISTER_EMD_SUPPRESSION
constexpr uint8_t EMD_START_ON_4_BITS = 1 << 6;
// REGISTER_TX_DRIVER
constexpr uint8_t TX_DRIVER_AM_10_PERCENT = 0x5 << 4;
// REGISTER_AUXILIARY_MODULATION
constexpr uint8_t MODULATION_REGULATOR_AM_OFF = 1 << 7;
constexpr uint8_t MODULATION_RESISTIVE_AM = 1 << 3;
// REGISTER_RESISTIVE_AM
constexpr uint8_t RESISTIVE_AM_MINIMUM_NON_OVERLAP = 1 << 7;

// The interrupt registers as a little endian value
constexpr uint32_t INTERRUPT_RX_END = 1U << 4;
constexpr uint32_t INTERRUPT_COLLISION = 1U << 2;
constexpr uint32_t INTERRUPT_COMMAND_DONE = 1U << 15;
constexpr uint32_t INTERRUPT_NO_RESPONSE = 1U << 14;
constexpr uint32_t INTERRUPT_PARITY_ERROR = 1U << 22;
constexpr uint32_t INTERRUPT_HARD_FRAMING_ERROR = 1U << 20;
