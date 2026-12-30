// SPDX-License-Identifier: BSL-1.0
// Phase 1 Beat Dance Controller for Stack-chan (KANTAN Sampler ESP-NOW link).
// Handles:
//   - #1 Zero-config Audio Beat & Music Auto-Dancer (3-bus envelope + Key/Minor mood)
//   - #2 12 Drum Pad Dance + Voice One-Shot Shout speech bubble
//   - Switchable LED Reaction Modes (Kick Pulse / Mood Glow / Rainbow) + Phase 2 Gater override hook

#pragma once

#include <cstdint>

#include <espnow_remote/beat_dance_packet.h>
#include "servo_limits.hpp"
#include "shared_state.hpp"

namespace stackchan::app::beat_dance {

enum class LedReactionMode : std::uint8_t {
    KickPulse = 0, // Default: flashes brightly on kick / strong beat and decays smoothly
    MoodGlow  = 1, // Major/Minor mood color modulated smoothly by audio envelope
    Rainbow   = 2, // Flowing rainbow accelerated by BPM & energy
    Count     = 3,
};

// Start the 50 Hz Beat Dance reaction engine task.
void start(SharedState& state, const ServoLimits& limits);

// Feed an incoming 16-byte BeatDance ESP-NOW packet (non-blocking; safe from RX callback).
void on_packet(const beat_dance_packet_t& pkt, std::int8_t rssi);

// Cycle LED reaction mode (KickPulse -> MoodGlow -> Rainbow), show a brief balloon toast,
// and log the new mode. Safe to call from demo_loop on screen tap.
LedReactionMode cycle_led_mode();

LedReactionMode current_led_mode();
const char* led_mode_label(LedReactionMode mode);

// Phase 2 hook: Gater strobe override (takes priority over base LED mode while active).
void set_gater_override(bool active, std::uint8_t intensity);

// Step 7: Face style (9 variants, horizontal swipe) & cartoon hands toggle (vertical swipe).
// Both persist to NVS ("beat_dance") and MUST be called from an internal-RAM task (demo_loop).
std::uint8_t step_face_style(int delta);
bool toggle_hands_enabled();

// LED Brightness Slider (4 snap steps: 0%=OFF, 33%=LOW, 67%=MID, 100%=HIGH):
//   M5Base PY32 12-LED (diffused):  0 / 20 / 48 / 88 of 255
//   GROVE NEKOMIMI 18-LED (naked):  0 /  3 / 12 / 44 of 255
std::uint8_t snap_led_brightness_pct(int pct);
std::uint8_t led_brightness_step_index(std::uint8_t pct);
std::uint8_t led_brightness_step_ceiling(std::uint8_t pct);
std::uint8_t nekomimi_brightness_step_ceiling(std::uint8_t pct);
const char* led_brightness_step_label(std::uint8_t pct);
// Read persisted brightness pct (0/33/67/100; default 100) from NVS (internal-RAM task only).
std::uint8_t load_led_brightness_pct_nvs();
// Update live preview brightness pct / face color idx while settings overlay is open.
void set_led_brightness_preview_pct(std::uint8_t pct);
void set_face_color_preview_idx(std::uint8_t idx);
// Save BOTH led_br_step (0..3) and face_color (0..5) to NVS ("beat_dance") and close overlay.
// MUST be called from an internal-RAM task (demo_loop).
std::uint8_t commit_led_brightness_overlay();

}  // namespace stackchan::app::beat_dance
