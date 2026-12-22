// SPDX-FileCopyrightText: 2026 Kenta IDA <fuga@fugafuga.org>
// SPDX-License-Identifier: BSL-1.0

#include "board/io_expander_py32.hpp"

#include <array>
#include <cstring>

#include <M5Unified.h>
#include <esp_log.h>

namespace stackchan::board {

namespace {

constexpr std::uint8_t kRegVersion = 0x02;
constexpr std::uint8_t kRegGpioModeLow = 0x03;
constexpr std::uint8_t kRegGpioModeHigh = 0x04;
constexpr std::uint8_t kRegGpioOutLow = 0x05;
constexpr std::uint8_t kRegGpioOutHigh = 0x06;
constexpr std::uint8_t kRegGpioPullUpLow = 0x09;
constexpr std::uint8_t kRegGpioPullUpHigh = 0x0A;
constexpr std::uint8_t kRegGpioPullDownLow = 0x0B;
constexpr std::uint8_t kRegGpioPullDownHigh = 0x0C;
constexpr std::uint8_t kRegGpioDrvLow = 0x13;
constexpr std::uint8_t kRegGpioDrvHigh = 0x14;
// LED strip on the M5 base. The PY32 owns the NeoPixel timing — the host
// just writes a count + RGB565 LE RAM and toggles the refresh bit.
constexpr std::uint8_t kRegLedCfg = 0x24;          // [5:0]=count, [6]=refresh
constexpr std::uint8_t kRegLedRamStart = 0x30;     // 32 LEDs × 2 B each
constexpr std::uint8_t kLedCfgRefreshBit = 1u << 6;
constexpr std::uint8_t kLedCfgCountMask = 0x3F;

} // namespace

tl::expected<Py32Expander, Error> Py32Expander::probe(std::uint8_t address)
{
    const std::uint8_t version = m5::In_I2C.readRegister8(address, kRegVersion, kI2cFreq);
    if (version == 0x00 || version == 0xFF) {
        return tl::unexpected{Error::ExpanderProbe};
    }
    return Py32Expander{address};
}

tl::expected<void, Error> Py32Expander::write_bit(std::uint8_t reg_l, std::uint8_t reg_h, std::uint8_t pin, bool value)
{
    const std::uint8_t reg = (pin < 8) ? reg_l : reg_h;
    const std::uint8_t mask = static_cast<std::uint8_t>(1u << (pin & 0x7));

    const std::uint8_t current = m5::In_I2C.readRegister8(address_, reg, kI2cFreq);
    const std::uint8_t next = value ? static_cast<std::uint8_t>(current | mask) : static_cast<std::uint8_t>(current & ~mask);
    if (!m5::In_I2C.writeRegister8(address_, reg, next, kI2cFreq)) {
        return tl::unexpected{Error::ExpanderWrite};
    }
    return {};
}

tl::expected<void, Error> Py32Expander::set_direction(std::uint8_t pin, bool output)
{
    return write_bit(kRegGpioModeLow, kRegGpioModeHigh, pin, output);
}

tl::expected<void, Error> Py32Expander::set_pull_up(std::uint8_t pin, bool enable)
{
    // Clear pull-down first to avoid pull-up/down conflict, then set pull-up.
    if (auto r = write_bit(kRegGpioPullDownLow, kRegGpioPullDownHigh, pin, false); !r) {
        return r;
    }
    return write_bit(kRegGpioPullUpLow, kRegGpioPullUpHigh, pin, enable);
}

tl::expected<void, Error> Py32Expander::set_drive_mode(std::uint8_t pin, bool open_drain)
{
    return write_bit(kRegGpioDrvLow, kRegGpioDrvHigh, pin, open_drain);
}

tl::expected<void, Error> Py32Expander::digital_write(std::uint8_t pin, bool level)
{
    return write_bit(kRegGpioOutLow, kRegGpioOutHigh, pin, level);
}

tl::expected<void, Error> Py32Expander::init_led_pin()
{
    // Match official StackChan BSP + proven board_hal.cpp sequence for Pin 13:
    // Output (M_H bit5=1), Pull-down OFF (PD_H bit5=0), Pull-up ON (PU_H bit5=1),
    // Push-pull (DRV_H bit5=0).
    if (auto r = set_direction(kPinRgbLed, /*output=*/true); !r) return r;
    if (auto r = set_pull_up(kPinRgbLed, /*enable=*/true); !r) return r;
    if (auto r = set_drive_mode(kPinRgbLed, /*open_drain=*/false); !r) return r;
    return {};
}

tl::expected<void, Error> Py32Expander::ensure_led_pin_ready()
{
    constexpr std::uint8_t kPinRgbLedMask = static_cast<std::uint8_t>(1u << (kPinRgbLed & 0x7));
    const std::uint8_t gm_h = m5::In_I2C.readRegister8(address_, kRegGpioModeHigh, kI2cFreq);
    const std::uint8_t drv_h = m5::In_I2C.readRegister8(address_, kRegGpioDrvHigh, kI2cFreq);
    if ((gm_h & kPinRgbLedMask) == 0u || (drv_h & kPinRgbLedMask) != 0u) {
        ESP_LOGW("py32", "Pin 13 LED config lost (M_H=0x%02X DRV_H=0x%02X) -> restoring",
                 gm_h, drv_h);
        if (auto r = init_led_pin(); !r) return r;
        if (last_count_ > 0) {
            if (auto r = set_led_count(last_count_); !r) return r;
        }
    }
    return {};
}

tl::expected<void, Error> Py32Expander::set_led_count(std::uint8_t count)
{
    if (count > kMaxLeds) count = kMaxLeds;
    const std::uint8_t masked = count & kLedCfgCountMask;
    if (!m5::In_I2C.writeRegister8(address_, kRegLedCfg, masked, kI2cFreq)) {
        return tl::unexpected{Error::ExpanderWrite};
    }
    // Cache so refresh_leds() can write `count | bit6` without re-reading.
    last_count_ = masked;
    return {};
}

tl::expected<void, Error>
Py32Expander::write_led_colors(const std::uint8_t* data, std::size_t count)
{
    if (data == nullptr || count == 0) return {};
    if (count > kMaxLeds) count = kMaxLeds;
    const std::size_t n_bytes = count * 2;
    // Single contiguous [reg, payload...] transfer with unconditional stop() so
    // m5::In_I2C never leaves a transaction open on transient write errors.
    std::array<std::uint8_t, 1 + kMaxLeds * 2> pkt{};
    pkt[0] = kRegLedRamStart;
    std::memcpy(&pkt[1], data, n_bytes);

    bool ram_ok = false;
    if (m5::In_I2C.start(address_, false, kI2cFreq)) {
        const bool wr_ok = m5::In_I2C.write(pkt.data(), 1 + n_bytes);
        const bool stop_ok = m5::In_I2C.stop();
        ram_ok = wr_ok && stop_ok;
    }
    if (!ram_ok) {
        static int s_warn_throttle = 0;
        if ((s_warn_throttle++ & 31) == 0) {
            ESP_LOGW("py32", "led RAM write failed (count=%u)", (unsigned)count);
        }
        return tl::unexpected{Error::ExpanderWrite};
    }
    return {};
}

tl::expected<void, Error> Py32Expander::refresh_leds()
{
    // Single write of `count | bit6` — PY32 latches RAM → WS2812 line when
    // both the count (bits 0-5 matching N) and bit 6 are set in REG_LED_CFG,
    // then self-clears bit 6 after committing. Skipping the upstream BSP's
    // read-modify-write halves per-frame I2C activity (2 transactions:
    // RAM burst + this write), reducing contention with M5Unified's other
    // I2C consumers — see docs/known_issues.md §1 for the lgfx mutex race
    // this addresses.
    if (!m5::In_I2C.writeRegister8(address_, kRegLedCfg,
                                   last_count_ | kLedCfgRefreshBit, kI2cFreq)) {
        static int s_warn_throttle = 0;
        if ((s_warn_throttle++ & 31) == 0) {
            ESP_LOGW("py32", "led refresh write failed");
        }
        return tl::unexpected{Error::ExpanderWrite};
    }
    return {};
}

} // namespace stackchan::board
