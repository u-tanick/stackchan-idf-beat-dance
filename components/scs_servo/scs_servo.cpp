// SPDX-FileCopyrightText: 2026 Kenta IDA <fuga@fugafuga.org>
// SPDX-License-Identifier: BSL-1.0

#include "scs_servo/scs_servo.hpp"

#include <array>

namespace stackchan::scs_servo {

namespace {

constexpr std::uint8_t kInstPing = 0x01;
constexpr std::uint8_t kInstRead = 0x02;
constexpr std::uint8_t kInstWrite = 0x03;

constexpr std::uint8_t kRegMinAngleLimit = 0x09; // 4 bytes: min_hi, min_lo, max_hi, max_lo (EEPROM)
constexpr std::uint8_t kRegTorqueEnable = 0x28;
constexpr std::uint8_t kRegGoalPositionLow = 0x2A;
constexpr std::uint8_t kRegGoalTime = 0x2C;      // Used as signed PWM output in SCSCL wheel mode
constexpr std::uint8_t kRegEepromLock = 0x30;    // 0 = unlock EEPROM, 1 = lock EEPROM
constexpr std::uint8_t kRegPresentPositionLow = 0x38;

} // namespace

tl::expected<void, ScsError> ScsServo::ping()
{
    std::array<std::uint8_t, 4> scratch{};
    auto r = bus_.transact(id_, kInstPing, {}, scratch);
    if (!r) {
        return tl::unexpected{r.error()};
    }
    return {};
}

tl::expected<void, ScsError> ScsServo::enable_torque(bool on)
{
    const std::array<std::uint8_t, 2> params{kRegTorqueEnable, static_cast<std::uint8_t>(on ? 1 : 0)};
    std::array<std::uint8_t, 4> scratch{};
    auto r = bus_.transact(id_, kInstWrite, params, scratch);
    if (!r) {
        return tl::unexpected{r.error()};
    }
    return {};
}

tl::expected<void, ScsError>
ScsServo::write_goal_position(std::uint16_t raw, std::uint16_t time_ms, std::uint16_t speed)
{
    // SCSCL series uses big-endian wire format (high byte first) for multi-byte
    // register values. See FTServo_Arduino SCS::Host2SCS with End=1.
    const std::array<std::uint8_t, 7> params{
        kRegGoalPositionLow,
        static_cast<std::uint8_t>((raw >> 8) & 0xFF),
        static_cast<std::uint8_t>(raw & 0xFF),
        static_cast<std::uint8_t>((time_ms >> 8) & 0xFF),
        static_cast<std::uint8_t>(time_ms & 0xFF),
        static_cast<std::uint8_t>((speed >> 8) & 0xFF),
        static_cast<std::uint8_t>(speed & 0xFF),
    };
    std::array<std::uint8_t, 4> scratch{};
    auto r = bus_.transact(id_, kInstWrite, params, scratch);
    if (!r) {
        return tl::unexpected{r.error()};
    }
    return {};
}

tl::expected<std::uint16_t, ScsError> ScsServo::read_present_position()
{
    const std::array<std::uint8_t, 2> params{kRegPresentPositionLow, 2};
    std::array<std::uint8_t, 4> scratch{};
    auto r = bus_.transact(id_, kInstRead, params, scratch);
    if (!r) {
        return tl::unexpected{r.error()};
    }
    if (r->size() < 2) {
        return tl::unexpected{ScsError::BadLength};
    }
    // Big-endian response: high byte first.
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>((*r)[0]) << 8) | (*r)[1]);
}

tl::expected<std::pair<std::uint16_t, std::uint16_t>, ScsError> ScsServo::read_angle_limits()
{
    const std::array<std::uint8_t, 2> params{kRegMinAngleLimit, 4};
    std::array<std::uint8_t, 6> scratch{};
    auto r = bus_.transact(id_, kInstRead, params, scratch);
    if (!r) {
        return tl::unexpected{r.error()};
    }
    if (r->size() < 4) {
        return tl::unexpected{ScsError::BadLength};
    }
    const std::uint16_t min_raw =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>((*r)[0]) << 8) | (*r)[1]);
    const std::uint16_t max_raw =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>((*r)[2]) << 8) | (*r)[3]);
    return std::pair{min_raw, max_raw};
}

tl::expected<void, ScsError> ScsServo::set_eeprom_lock(bool locked)
{
    const std::array<std::uint8_t, 2> params{kRegEepromLock, static_cast<std::uint8_t>(locked ? 1 : 0)};
    std::array<std::uint8_t, 4> scratch{};
    auto r = bus_.transact(id_, kInstWrite, params, scratch);
    if (!r) {
        return tl::unexpected{r.error()};
    }
    return {};
}

tl::expected<void, ScsError>
ScsServo::write_angle_limits(std::uint16_t min_raw, std::uint16_t max_raw)
{
    const std::array<std::uint8_t, 5> params{
        kRegMinAngleLimit,
        static_cast<std::uint8_t>((min_raw >> 8) & 0xFF),
        static_cast<std::uint8_t>(min_raw & 0xFF),
        static_cast<std::uint8_t>((max_raw >> 8) & 0xFF),
        static_cast<std::uint8_t>(max_raw & 0xFF),
    };
    std::array<std::uint8_t, 4> scratch{};
    auto r = bus_.transact(id_, kInstWrite, params, scratch);
    if (!r) {
        return tl::unexpected{r.error()};
    }
    return {};
}

tl::expected<void, ScsError> ScsServo::write_pwm(std::int16_t pwm)
{
    // SCSCL wheel/PWM mode uses register 0x2C (Goal Time) in big-endian:
    // bits 0..9 = magnitude (0..1000), bit 10 (0x0400) = reverse direction.
    std::uint16_t encoded = 0;
    if (pwm < 0) {
        const int mag = (-pwm > 1000) ? 1000 : -pwm;
        encoded = static_cast<std::uint16_t>(mag) | 0x0400u;
    } else {
        const int mag = (pwm > 1000) ? 1000 : pwm;
        encoded = static_cast<std::uint16_t>(mag);
    }
    const std::array<std::uint8_t, 3> params{
        kRegGoalTime,
        static_cast<std::uint8_t>((encoded >> 8) & 0xFF),
        static_cast<std::uint8_t>(encoded & 0xFF),
    };
    std::array<std::uint8_t, 4> scratch{};
    auto r = bus_.transact(id_, kInstWrite, params, scratch);
    if (!r) {
        return tl::unexpected{r.error()};
    }
    return {};
}

} // namespace stackchan::scs_servo
