// SPDX-License-Identifier: BSL-1.0

#include "beat_dance_controller.hpp"
#include "espnow_remote/espnow_remote.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include <avatar/avatar.hpp>
#include <avatar/telepresence_face.hpp>
#include <config_service/task_stack.hpp>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

namespace stackchan::app::beat_dance {

namespace {

constexpr const char* kTag = "beat-dance";
constexpr const char* kNvsNamespace = "beat_dance";
constexpr const char* kNvsKeyFaceStyle = "face_style";
constexpr const char* kNvsKeyFaceColor = "face_color";
constexpr const char* kNvsKeyHandsEn   = "hands_en";
constexpr const char* kNvsKeyLedBrStep = "led_br_step";
constexpr TickType_t kTickPeriod = pdMS_TO_TICKS(20); // 50 Hz (matches servo_task)

// Led modes matching main/led_task.cpp
constexpr std::uint8_t kLedOff      = 0;
constexpr std::uint8_t kLedSolid    = 1;
constexpr std::uint8_t kLedGradient = 3;

// Step 0 M5Base power safety ceilings (keeps PY32 12-LED peak < 130 mA, preventing AXP2101 UVLO)
constexpr std::uint8_t kLedMaxHit     = 88u; // Vivid pad/kick hits & voice rainbow bursts
constexpr std::uint8_t kLedMaxMood    = 76u; // Mood glow & continuous rainbow
constexpr std::uint8_t kLedMaxGater   = 70u; // Gater strobe (1-2 channel colors, no white)
constexpr std::uint16_t kMinSafeServoMs = 115u; // Soften dual-SCS0009 inrush overlap

// 4 tap-friendly LED brightness stops: OFF(0%) / LOW(33%) / MID(67%) / HIGH(100%)
// Independent hardware-balanced ceilings:
//   - M5Base PY32 12-LED (diffused base, RGB565):   OFF=0, LOW=20, MID=48, HIGH=88 (/255)
//   - GROVE NEKOMIMI 18-LED (GPIO9 RMT, naked 24b): OFF=0, LOW= 3, MID=12, HIGH=44 (/255)
constexpr std::uint8_t kLedStepPct[4]          = {0u, 33u, 67u, 100u};
constexpr std::uint8_t kLedStepCeiling[4]      = {0u, 20u, 48u, kLedMaxHit};
constexpr std::uint8_t kNekomimiStepCeiling[4] = {0u,  3u, 12u, 44u};
constexpr const char*  kLedStepLabel[4]        = {"OFF", "LOW", "MID", "HIGH"};

std::uint8_t scale_led_brightness(std::uint8_t raw_br, std::uint8_t user_pct)
{
    const std::uint8_t idx = led_brightness_step_index(user_pct);
    const std::uint8_t step_ceil = kLedStepCeiling[idx];
    if (step_ceil == 0u || raw_br == 0u) return 0u;
    const std::uint8_t capped = std::min<std::uint8_t>(raw_br, kLedMaxHit);
    if (idx >= 3u) return capped;
    const std::uint32_t scaled =
        (static_cast<std::uint32_t>(capped) * static_cast<std::uint32_t>(step_ceil) +
         (kLedMaxHit / 2u)) /
        static_cast<std::uint32_t>(kLedMaxHit);
    // Floor active animations to >=8 (1-LSB on PY32 RGB565 R/B) so LOW=20 and MID=48
    // stay vivid across all hues on PY32 while NEKOMIMI scales smoothly down to >=1.
    const std::uint32_t min_floor = std::min<std::uint32_t>(8u, step_ceil);
    return static_cast<std::uint8_t>(std::clamp<std::uint32_t>(scaled, min_floor, step_ceil));
}

struct RxEvent {
    beat_dance_packet_t pkt;
    std::int8_t rssi;
};

SharedState* g_state = nullptr;
ServoLimits g_limits{};
QueueHandle_t g_rx_queue = nullptr;

std::atomic<std::uint8_t> g_led_mode{static_cast<std::uint8_t>(LedReactionMode::KickPulse)};
std::atomic<bool> g_gater_override{false};
std::atomic<std::uint8_t> g_gater_intensity{0};

std::uint32_t now_ms()
{
    return static_cast<std::uint32_t>(esp_timer_get_time() / 1000);
}

const char* voice_shout_text(std::uint8_t voice_id)
{
    switch (voice_id) {
    case BEAT_VOICE_1:       return "ONE!";
    case BEAT_VOICE_2:       return "TWO!";
    case BEAT_VOICE_3:       return "THREE!";
    case BEAT_VOICE_4:       return "FOUR!";
    case BEAT_VOICE_GO:      return "GO!";
    case BEAT_VOICE_HEY:     return "HEY!";
    case BEAT_VOICE_YEAH:    return "YEAH!";
    case BEAT_VOICE_HAI:     return "HAI!";
    case BEAT_VOICE_GENERIC: return "YEAH!";
    default:                 return nullptr;
    }
}

std::uint32_t mood_base_color(bool key_valid, bool is_minor, std::uint8_t key)
{
    if (!key_valid) {
        return 0x0020B0FFu; // Crisp cyan-blue default
    }
    if (is_minor) {
        // Cool minor palette (violet / indigo / magenta / deep cyan)
        static constexpr std::uint32_t kMinorColors[4] = {
            0x008030FFu, 0x003060FFu, 0x00C020C0u, 0x002090D0u
        };
        return kMinorColors[key & 0x03u];
    }
    // Warm major palette (gold / coral / sky / mint)
    static constexpr std::uint32_t kMajorColors[4] = {
        0x00FFB020u, 0x00FF6030u, 0x0030D0FFu, 0x0040E080u
    };
    return kMajorColors[key & 0x03u];
}

// High-saturation full-hue-wheel HSV -> 0x00RRGGBB (S=1, V=1)
std::uint32_t hsv_to_rgb24(float h_deg)
{
    h_deg = std::fmod(h_deg, 360.0f);
    if (h_deg < 0.0f) h_deg += 360.0f;
    const float h6 = h_deg / 60.0f;
    const int sector = static_cast<int>(h6) % 6;
    const float f = h6 - std::floor(h6);
    const std::uint8_t v = 255;
    const std::uint8_t q = static_cast<std::uint8_t>(255.0f * (1.0f - f));
    const std::uint8_t t = static_cast<std::uint8_t>(255.0f * f);
    std::uint8_t r = 0, g = 0, b = 0;
    switch (sector) {
    case 0: r = v; g = t; b = 0; break;
    case 1: r = q; g = v; b = 0; break;
    case 2: r = 0; g = v; b = t; break;
    case 3: r = 0; g = q; b = v; break;
    case 4: r = t; g = 0; b = v; break;
    default: r = v; g = 0; b = q; break;
    }
    // Gently balance WS2812's perceptually dominant green die (~0.78x) so yellow/orange/cyan
    // stay warm & crisp instead of shifting lime-green while pure green remains bright & vivid.
    g = static_cast<std::uint8_t>((static_cast<std::uint16_t>(g) * 200u) / 255u);
    return (static_cast<std::uint32_t>(r) << 16) |
           (static_cast<std::uint32_t>(g) << 8) |
           static_cast<std::uint32_t>(b);
}

constexpr float kPi    = 3.14159265f;
constexpr float kTwoPi = 6.28318530f;

const char* dance_mode_label(std::uint8_t mode)
{
    switch (mode) {
    case DANCE_MODE_FIGURE8: return "FIGURE8";
    case DANCE_MODE_VHOP:    return "VHOP";
    case DANCE_MODE_SWAY:
    default:                 return "SWAY";
    }
}

float wrap_2pi(float rad)
{
    rad = std::fmod(rad, kTwoPi);
    if (rad < 0.0f) rad += kTwoPi;
    return rad;
}

float wrap_pi(float rad)
{
    rad = std::fmod(rad + kPi, kTwoPi);
    if (rad < 0.0f) rad += kTwoPi;
    return rad - kPi;
}

// Strictly exclusive 3-tier choreography evaluator (no muddy mixing between modes).
// Continuous phase phi (0..2*PI per 2 beats) is deterministically locked to packet step64.
// Active dancing uses a ~+15 deg upward gaze baseline (positive Pitch = UP on SCS0009,
// limits [-5, +52]) for natural eye contact from a desk, while idle/stopped rests at 0 deg.
void eval_dance_pose(std::uint8_t mode, float phi, float& out_yaw, float& out_pitch)
{
    const float s = std::sin(phi);
    switch (mode) {
    case DANCE_MODE_FIGURE8:
        // Mode 1 (八の字 ∞ リサージュ): balanced silky figure-8 centered around upward gaze (+4..+32 deg)
        out_yaw   = 30.0f * s;
        out_pitch = 18.0f + 14.0f * std::sin(2.0f * phi);
        break;
    case DANCE_MODE_VHOP:
        // Mode 2 (左右ホップ): balanced diagonal V-Hop (UP-RIGHT +34 -> CENTER +12 -> UP-LEFT +34 -> CENTER +12)
        out_yaw   = 34.0f * s;
        out_pitch = 12.0f + 22.0f * std::fabs(s);
        break;
    case DANCE_MODE_SWAY:
    default:
        // Mode 0 (左右首振り): balanced horizontal groove with steady +15 deg upward gaze
        out_yaw   = 26.0f * s;
        out_pitch = 15.0f;
        break;
    }
    out_pitch = std::clamp(out_pitch, -5.0f, 52.0f);
}

struct SectionProfile {
    float servo_scale;
    float hand_scale;
    float led_scale;
};

SectionProfile section_profile(std::uint8_t sec, bool multi_section_active)
{
    if (!multi_section_active) {
        return {1.00f, 1.00f, 1.00f}; // Single-loop default: lively Groove
    }
    switch (sec & 0x03u) {
    case 0:  return {0.55f, 0.55f, 0.65f}; // S1: Chill / Intro
    case 1:  return {1.00f, 1.00f, 1.00f}; // S2: Groove
    case 2:  return {1.22f, 1.20f, 1.18f}; // S3: Buildup
    default: return {1.38f, 1.35f, 1.30f}; // S4: Drop / Climax
    }
}

void beat_dance_task(void*)
{
    float bpm = 120.0f;
    bool key_valid = false;
    bool is_minor = false;
    std::uint8_t musical_key = 0;

    // Phase 2 (#5): Loop Section S1..S4 choreography state
    std::uint8_t current_section = 0;
    bool multi_section_seen = false;
    std::uint32_t last_s4_banzai_ms = 0;

    // Phase 2 (#3): DJ FX state (Scratch lever + Gater strobe; no Tape Stop)
    bool scratch_active = false;
    std::uint32_t scratch_until_ms = 0;
    std::uint32_t scratch_bubble_cooldown_ms = 0;
    std::uint32_t gater_until_ms = 0;
    bool last_gater_strobe_on = false;
    std::uint8_t gater_color_step = 0;

    float beat_env = 0.0f;
    float parts_env = 0.0f;
    float music_env = 0.0f;
    float beat_avg = 0.0f;

    float mouth_level = 0.0f;
    float led_flash = 0.0f;
    std::uint32_t led_flash_color = 0x00FF4020u;
    std::uint32_t led_flash_hold_until_ms = 0;
    std::uint32_t pad_led_lock_until_ms = 0;
    bool led_rainbow_burst = false;
    std::uint32_t led_rainbow_until_ms = 0;

    // Vivid full-spectrum hue generator (hardware-RNG seeded; jumps 70..150 deg per hit
    // so every consecutive press is unmistakably a different vivid color across
    // red, orange, yellow, green, cyan, blue, purple, magenta, and pink).
    std::uint32_t color_rng = esp_random();
    if (color_rng == 0u) color_rng = 0x5A17C3E9u;
    float last_hue_deg = static_cast<float>(esp_random() % 360u);
    auto next_vivid_color = [&]() -> std::uint32_t {
        color_rng ^= color_rng << 13;
        color_rng ^= color_rng >> 17;
        color_rng ^= color_rng << 5;
        const float jump = 70.0f + static_cast<float>(color_rng % 81u); // 70..150 deg
        last_hue_deg = std::fmod(last_hue_deg + jump, 360.0f);
        return hsv_to_rgb24(last_hue_deg);
    };

    // Launch a bright, power-safe (<= kLedMaxHit = 88/255) vivid pad flash with a short
    // peak hold so led_task (30 Hz) always renders multiple crisp frames of the pad's
    // chosen color before smooth decay, and lock out BEAT_EVENT_ENVELOPE color stomping.
    auto trigger_pad_led = [&](std::uint32_t ts, float peak_flash, std::uint32_t hold_ms) {
        led_flash = std::clamp(peak_flash, 0.85f, 1.0f);
        led_flash_color = next_vivid_color();
        led_flash_hold_until_ms = ts + hold_ms;
        pad_led_lock_until_ms = ts + hold_ms + 60u;
    };

    float cmd_yaw = 0.0f;
    float cmd_pitch = 0.0f;
    std::uint16_t cmd_move_ms = 220;

    // 3-Tier Synchronized Dance Choreography engine state (SWAY / FIGURE8 / VHOP + upward accent pop)
    std::uint8_t active_dance_mode = DANCE_MODE_SWAY;
    std::uint8_t prev_dance_mode = DANCE_MODE_SWAY;
    std::uint32_t mode_blend_start_ms = 0;
    constexpr std::uint32_t kModeBlendMs = 150u;
    float dance_phi = 0.0f;
    bool dance_phi_valid = false;
    std::uint32_t dance_last_step_ms = 0;
    std::uint32_t dance_ramp_start_ms = 0;
    constexpr std::uint32_t kDanceRampMs = 200u;

    // One-shot ~280ms upward head-pop accent (CLAP / CRASH / Top-Row accent hits)
    bool accent_pop_active = false;
    std::uint32_t accent_pop_start_ms = 0;
    std::uint32_t last_accent_pop_ms = 0;
    float accent_pop_peak_pitch = 30.0f;
    constexpr std::uint32_t kAccentPopDurMs = 280u;
    constexpr std::uint32_t kAccentPopCooldownMs = 320u;

    int sway_dir = 1;
    bool nod_up = false;
    float nod_return_pitch = 3.0f;
    std::int8_t next_phys_spin_dir = 1; // Strictly alternates +1 (CW) -> -1 (CCW) for zero net twist
    std::uint32_t last_phys_spin_ms = 0;
    std::uint32_t last_active_ms = 0;
    std::uint32_t last_onset_ms = 0;
    std::uint32_t last_pad_servo_ms = 0;
    std::uint32_t manual_override_until_ms = 0;   // Crisp spotlight for manual finger presses when stopped / Voice Banzai
    std::uint32_t transport_playing_until_ms = 0; // Active while BEAT_FLAG_PLAYING packets arrive
    std::uint32_t nod_return_at_ms = 0;
    std::uint32_t shout_until_ms = 0;
    std::uint32_t banzai_until_ms = 0;
    std::uint32_t drum_bounce_until_ms = 0;
    std::uint32_t last_sparkle_ms = 0;
    std::uint32_t last_diag_log_ms = 0;
    std::uint32_t rx_count = 0;
    int hand_side_toggle = 1;
    bool is_idle = true;

    // Randomly choose Happy vs Surprised on Banzai (50/50 PRNG, cap streak at 2)
    bool last_banzai_happy = false;
    std::uint8_t banzai_expr_streak = 0;
    auto pick_banzai_expression = [&]() -> avatar::Expression {
        color_rng ^= color_rng << 13;
        color_rng ^= color_rng >> 17;
        color_rng ^= color_rng << 5;
        bool happy = ((color_rng & 1u) != 0u);
        if (happy == last_banzai_happy) {
            if (banzai_expr_streak >= 2u) {
                happy = !happy;
                banzai_expr_streak = 1u;
            } else {
                ++banzai_expr_streak;
            }
        } else {
            banzai_expr_streak = 1u;
        }
        last_banzai_happy = happy;
        return happy ? avatar::Expression::Happy : avatar::Expression::Surprised;
    };

    auto trigger_banzai = [&](std::uint32_t ts, std::uint32_t duration_ms, bool allow_phys_spin = true) {
        banzai_until_ms = ts + duration_ms;
        const auto expr = pick_banzai_expression();
        g_state->face.expression.store(static_cast<int>(expr), std::memory_order_relaxed);
        g_state->face.hand_mode.store(static_cast<std::uint8_t>(avatar::HandMode::Banzai),
                                      std::memory_order_relaxed);
        g_state->face.hand_trigger_seq.fetch_add(1u, std::memory_order_release);

        // Rare 360-degree full-face spin gag (~28% random chance, random CW/CCW)
        color_rng ^= color_rng << 13;
        color_rng ^= color_rng >> 17;
        color_rng ^= color_rng << 5;
        if ((color_rng % 100u) < 28u) {
            const std::int8_t dir = (((color_rng >> 16) & 1u) != 0u) ? 1 : -1;
            g_state->face.spin_dir.store(dir, std::memory_order_relaxed);
            g_state->face.spin_trigger_seq.fetch_add(1u, std::memory_order_release);
            ESP_LOGI(kTag, "[SC:ACT_AVATAR] 360-deg Banzai spin gag! dir=%d",
                     static_cast<int>(dir));
        }

        // Rare battery-only physical 360-deg Yaw spin (~18% chance, >=5.5s cooldown,
        // strictly alternating CW then CCW so cumulative net twist is always zero).
        constexpr std::uint32_t kSpin360CooldownMs = 5500u;
        color_rng ^= color_rng << 13;
        color_rng ^= color_rng >> 17;
        color_rng ^= color_rng << 5;
        if (allow_phys_spin && !scratch_active &&
            (last_phys_spin_ms == 0 || (ts - last_phys_spin_ms) >= kSpin360CooldownMs) &&
            !g_state->servo.spin360_busy.load(std::memory_order_relaxed) &&
            (color_rng % 100u) < 18u) {
            const bool usb_tethered = g_state->battery.usb_connected.load(std::memory_order_relaxed);
            const std::int16_t vbus_mv = g_state->battery.vbus_mv.load(std::memory_order_relaxed);
            if (usb_tethered) {
                last_phys_spin_ms = ts;
                ESP_LOGI(kTag, "[SC:SPIN360] skipped (usb=1 vbus=%dmV) - tethered safety guard",
                         static_cast<int>(vbus_mv));
            } else {
                const std::int8_t dir = next_phys_spin_dir;
                next_phys_spin_dir = static_cast<std::int8_t>(-next_phys_spin_dir);
                last_phys_spin_ms = ts;
                g_state->servo.spin360_dir.store(dir, std::memory_order_relaxed);
                g_state->servo.spin360_seq.fetch_add(1u, std::memory_order_release);
                ESP_LOGI(kTag, "[SC:SPIN360] triggered! dir=%s (%+d) vbus=%dmV",
                         dir > 0 ? "CW" : "CCW", static_cast<int>(dir), static_cast<int>(vbus_mv));
            }
        }
    };

    auto emit_drum_hand = [&](std::int8_t side, float vel) {
        g_state->face.drum_hit_side.store(side, std::memory_order_relaxed);
        g_state->face.drum_hit_vel.store(std::clamp(vel, 0.25f, 1.0f), std::memory_order_relaxed);
        g_state->face.drum_hit_seq.fetch_add(1u, std::memory_order_release);
    };

    auto emit_sparkles = [&](std::uint32_t ts, std::uint8_t level, bool force = false) {
        if (!force && (ts - last_sparkle_ms) < 280u) return;
        last_sparkle_ms = ts;
        g_state->face.sparkle_burst_level.store(level, std::memory_order_relaxed);
        g_state->face.sparkle_burst_seq.fetch_add(1u, std::memory_order_release);
    };

    auto apply_servo = [&](float yaw, float pitch, std::uint16_t move_ms) {
        cmd_yaw = clamp_deg(yaw, g_limits.yaw_min_deg, g_limits.yaw_max_deg);
        cmd_pitch = clamp_deg(pitch, g_limits.pitch_min_deg, g_limits.pitch_max_deg);
        cmd_move_ms = std::clamp<std::uint16_t>(move_ms, kMinSafeServoMs, 500);
        if (!g_state->servo.spin360_busy.load(std::memory_order_relaxed)) {
            g_state->servo.target_yaw_deg.store(cmd_yaw, std::memory_order_relaxed);
        }
        g_state->servo.target_pitch_deg.store(cmd_pitch, std::memory_order_relaxed);
        g_state->servo.move_time_ms.store(cmd_move_ms, std::memory_order_relaxed);
        g_state->servo.speed_override.store(0, std::memory_order_relaxed);
    };

    // Smooth 50 Hz trajectory streaming helper (small per-frame deltas -> zero inrush, silky curves)
    auto apply_servo_stream = [&](float yaw, float pitch, std::uint16_t move_ms) {
        cmd_yaw = clamp_deg(yaw, g_limits.yaw_min_deg, g_limits.yaw_max_deg);
        cmd_pitch = clamp_deg(pitch, g_limits.pitch_min_deg, g_limits.pitch_max_deg);
        cmd_move_ms = std::clamp<std::uint16_t>(move_ms, 55, 260);
        if (!g_state->servo.spin360_busy.load(std::memory_order_relaxed)) {
            g_state->servo.target_yaw_deg.store(cmd_yaw, std::memory_order_relaxed);
        }
        g_state->servo.target_pitch_deg.store(cmd_pitch, std::memory_order_relaxed);
        g_state->servo.move_time_ms.store(cmd_move_ms, std::memory_order_relaxed);
        g_state->servo.speed_override.store(0, std::memory_order_relaxed);
    };

    // Strict 1-axis-at-a-time helpers for discrete gestures (stopped manual hits / Voice Banzai / Scratch):
    auto apply_yaw_only = [&](float yaw, std::uint16_t move_ms) {
        nod_up = false;
        apply_servo(yaw, 0.0f, move_ms);
    };
    auto apply_pitch_only = [&](float pitch, std::uint16_t move_ms,
                                std::uint32_t return_at_ms, float return_pitch = 0.0f) {
        apply_servo(0.0f, pitch, move_ms);
        nod_up = (return_at_ms != 0);
        nod_return_pitch = return_pitch;
        nod_return_at_ms = return_at_ms;
    };
    auto apply_home = [&](std::uint16_t move_ms) {
        nod_up = false;
        apply_servo(0.0f, 0.0f, move_ms);
    };

    auto sync_dance_mode_from_flags = [&](std::uint8_t flags, std::uint32_t ts) {
        std::uint8_t next_mode = BEAT_FLAG_GET_DANCE(flags);
        if (next_mode > DANCE_MODE_VHOP) {
            next_mode = DANCE_MODE_VHOP;
        }
        if (next_mode != active_dance_mode) {
            prev_dance_mode = active_dance_mode;
            active_dance_mode = next_mode;
            mode_blend_start_ms = ts;
            ESP_LOGI(kTag, "[SC:DANCE_MODE] %s -> %s (phi=%.2f bpm=%.1f)",
                     dance_mode_label(prev_dance_mode),
                     dance_mode_label(active_dance_mode),
                     dance_phi, bpm);
        }
    };

    // Deterministic multi-unit phase lock: 1 full 2*PI cycle per 2 beats (32 steps of step64).
    // All Stack-chans receive identical step64 + bpm_x10, staying 100% in lockstep.
    auto lock_dance_phase = [&](std::uint8_t step64, float pull_gain, std::uint32_t ts) {
        const float pkt_phi = static_cast<float>(step64 & 31u) * (kTwoPi / 32.0f);
        if (!dance_phi_valid) {
            dance_phi = pkt_phi;
            dance_phi_valid = true;
            dance_last_step_ms = ts;
            dance_ramp_start_ms = ts;
            return;
        }
        const float err = wrap_pi(pkt_phi - dance_phi);
        if (std::fabs(err) > 1.35f) {
            dance_phi = pkt_phi;
        } else {
            dance_phi = wrap_2pi(dance_phi + err * pull_gain);
        }
    };

    auto trigger_accent_pop = [&](std::uint32_t ts, float vel) {
        if (scratch_active) return;
        if (last_accent_pop_ms != 0 && (ts - last_accent_pop_ms) < kAccentPopCooldownMs) {
            return;
        }
        accent_pop_active = true;
        accent_pop_start_ms = ts;
        last_accent_pop_ms = ts;
        // Lively upward head-pop clearly above the +15..+34 deg active dance range (clamped safely <= +52 deg)
        accent_pop_peak_pitch = std::clamp(40.0f + 5.0f * vel, 40.0f, 45.0f);
    };

    auto sync_section_from_flags = [&](std::uint8_t flags) {
        const std::uint8_t flag_sec =
            static_cast<std::uint8_t>((flags & BEAT_FLAG_SECTION_MASK) >> BEAT_FLAG_SECTION_SHIFT);
        if (flag_sec > 0u) {
            multi_section_seen = true;
        }
        current_section = flag_sec;
    };

    TickType_t last_wake = xTaskGetTickCount();
    for (;;) {
        const std::uint32_t now = now_ms();
        RxEvent ev;
        while (xQueueReceive(g_rx_queue, &ev, 0) == pdTRUE) {
            ++rx_count;
            const auto& p = ev.pkt;
            if (p.bpm_x10 >= 400 && p.bpm_x10 <= 2400) {
                bpm = p.bpm_x10 / 10.0f;
            }

            switch (p.event_type) {
            case BEAT_EVENT_ENVELOPE: {
                // Drives mouth lip-sync, hand swing energy, ambient LEDs, 3-tier dance mode,
                // and deterministic 30 Hz phase lock (no erratic audio-amplitude servo jitter!).
                sync_section_from_flags(p.flags);
                sync_dance_mode_from_flags(p.flags, now);
                const auto sp = section_profile(current_section, multi_section_seen);
                if (BEAT_KEY_MOOD_IS_VALID(p.part_id)) {
                    key_valid = true;
                    is_minor = BEAT_KEY_MOOD_IS_MINOR(p.part_id);
                    musical_key = BEAT_KEY_MOOD_KEY(p.part_id);
                }
                const float b = p.note_number / 255.0f;
                const float pt = p.velocity / 255.0f;
                const float m = p.motion_id / 255.0f;
                const float duck = p.led_color_idx / 255.0f;

                beat_env = std::max(b, beat_env * 0.65f);
                parts_env = std::max(pt, parts_env * 0.65f);
                music_env = std::max(m, music_env * 0.70f);

                const float combined = std::max({b, pt, m});
                const bool playing = (p.flags & BEAT_FLAG_PLAYING) != 0;
                if (playing) {
                    transport_playing_until_ms = now + 650u;
                    // Multi-unit phase lock: ENVELOPE carries step_phase (0..63) in led_pattern at 30 Hz.
                    lock_dance_phase(p.led_pattern & 0x3Fu, 0.28f, now);
                }
                if (combined > 0.04f || playing) {
                    last_active_ms = now;
                    is_idle = false;
                }

                // Gentle onset detector for visual-only LED/hand/sparkle energy (ZERO servo commands!)
                const float energy = std::max({b, pt * 0.80f, m * 0.85f});
                const bool strong_onset = (energy > 0.18f) &&
                                          (energy > beat_avg + 0.10f) &&
                                          (now - last_onset_ms >= 150u);
                beat_avg = beat_avg * 0.82f + energy * 0.18f;

                if (strong_onset) {
                    last_onset_ms = now;
                    const float intensity = std::clamp(energy * 1.15f + duck * 0.3f, 0.35f, 1.0f);
                    // S3 Buildup / S4 Drop: add upbeat alternating hand pops on strong onsets
                    if (multi_section_seen && current_section >= 2u && !scratch_active &&
                        now >= manual_override_until_ms) {
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = std::max(drum_bounce_until_ms, now + 180u);
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle),
                                       std::clamp(intensity * 0.85f, 0.35f, 1.0f));
                    }
                    const float scaled_flash = std::clamp(intensity * sp.led_scale, 0.55f, 1.0f);
                    if (now >= pad_led_lock_until_ms && scaled_flash > led_flash * 0.85f) {
                        led_flash = std::max(led_flash, scaled_flash);
                        led_flash_color = next_vivid_color();
                        led_flash_hold_until_ms = std::max(led_flash_hold_until_ms, now + 80u);
                    }
                    const float sparkle_thresh = (multi_section_seen && current_section >= 2u) ? 0.42f : 0.55f;
                    if (intensity > sparkle_thresh) {
                        const std::uint8_t lvl =
                            (multi_section_seen && current_section == 3u && intensity > 0.70f) ? 3u
                            : (intensity > 0.78f ? 2u : 1u);
                        emit_sparkles(now, lvl, false);
                    }
                }

                // Real-time lip-sync driven by parts + music envelope (#1)
                const float lip_target = std::clamp(std::max(pt * 1.25f, m * 0.72f), 0.0f, 1.0f);
                if (lip_target > mouth_level) {
                    mouth_level = lip_target;
                }
                break;
            }

            case BEAT_EVENT_PAD_HIT: {
                sync_section_from_flags(p.flags);
                sync_dance_mode_from_flags(p.flags, now);
                const auto sp = section_profile(current_section, multi_section_seen);
                last_active_ms = now;
                const bool woke_now = is_idle;
                is_idle = false;
                const bool transport_active = ((p.flags & BEAT_FLAG_PLAYING) != 0) ||
                                              (now < transport_playing_until_ms);
                if ((p.flags & BEAT_FLAG_PLAYING) != 0) {
                    transport_playing_until_ms = now + 650u;
                }
                const bool is_live_manual = ((p.flags & BEAT_FLAG_LIVE_HIT) != 0);
                const float vel = std::clamp(p.velocity / 127.0f, 0.25f, 1.0f);

                // Physical 3-row x 4-col pad mapping from KANTAN Play core (pkt.extra = pad 0..11):
                //   row 0 (pad 0..3):  Top Row    (上段 P9..P12) -> Upward Head-Pop Accent
                //   row 1 (pad 4..7):  Middle Row (中段 P5..P8)  -> Stopped: Yaw mirror; Playing: keeps 3-tier groove
                //   row 2 (pad 8..11): Bottom Row (下段 P1..P4)  -> Stopped: Yaw groove; Playing: keeps 3-tier groove
                const std::uint8_t phys_pad = (p.extra < 12u) ? p.extra : 8u;
                const std::uint8_t phys_row = phys_pad / 4u; // 0=Top, 1=Mid, 2=Bottom
                const std::uint8_t phys_col = phys_pad % 4u; // 0=FarL, 1=InnerL, 2=InnerR, 3=FarR

                const bool is_crash_banzai =
                    (p.part_id == BEAT_PART_DRUM_OTHER) && (p.note_number == 9u || p.note_number == 10u);
                // Baseline playback (DANCE_MODE_SWAY, non-live) MUST NEVER trigger upward head-pop accents!
                // Accents fire ONLY on explicit user manual presses OR custom 90s loop accent cues.
                const bool allow_accent = is_live_manual || (active_dance_mode != DANCE_MODE_SWAY);
                const bool is_accent_hit =
                    allow_accent &&
                    (((p.flags & BEAT_FLAG_ACCENT) != 0) ||
                     (is_live_manual && is_crash_banzai) ||
                     (is_live_manual && p.part_id == BEAT_PART_DRUM_SNARE && p.note_number == 3u) ||
                     (is_live_manual && phys_row == 0u));

                // While transport is actively dancing, keep 3-tier choreography fluid (zero 900ms freeze!)
                // and fire lively ~280ms upward head-pop accents on CLAP/CRASH/Top-Row hits.
                // When transport is stopped, live manual hits retain crisp 1-axis tactile head feedback.
                auto drive_manual_row_1axis = [&](std::uint32_t min_gap_ms) {
                    if (is_accent_hit) {
                        trigger_accent_pop(now, vel);
                        return;
                    }
                    if (!is_live_manual || transport_active) {
                        return;
                    }
                    manual_override_until_ms = now + 700u;
                    if (scratch_active || (!woke_now && (now - last_pad_servo_ms) < min_gap_ms)) {
                        return;
                    }
                    last_pad_servo_ms = now;
                    if (phys_row == 0u) {
                        const float pitch = std::clamp((28.0f + 4.0f * vel), 28.0f, 32.0f);
                        apply_pitch_only(pitch, 120, now + 220u, 0.0f);
                    } else if (phys_row == 1u) {
                        static constexpr float kMidColYaw[4] = {-34.0f, -24.0f, 24.0f, 34.0f};
                        float yaw = kMidColYaw[phys_col] * (0.90f + 0.10f * vel);
                        if (std::fabs(yaw - cmd_yaw) < 18.0f) {
                            yaw = ((p.seq_num & 1u) == 0u) ? 30.0f : -30.0f;
                        }
                        sway_dir = (yaw >= 0.0f) ? 1 : -1;
                        apply_yaw_only(yaw, 180);
                    } else {
                        sway_dir = ((p.seq_num & 1u) == 0u) ? 1 : -1;
                        apply_yaw_only(sway_dir * 30.0f, 180);
                    }
                };

                // Subtle LED helper for loop replay (never stomps a live manual button's vivid color)
                auto trigger_pad_or_replay_led = [&](float peak_flash, std::uint32_t hold_ms) {
                    if (is_live_manual) {
                        trigger_pad_led(now, peak_flash, hold_ms);
                    } else if (now >= pad_led_lock_until_ms) {
                        led_flash = std::max(led_flash, std::clamp(peak_flash * 0.80f, 0.55f, 0.90f));
                        led_flash_color = next_vivid_color();
                        led_flash_hold_until_ms = std::max(led_flash_hold_until_ms, now + 80u);
                    }
                };

                if (p.part_id == BEAT_PART_VOICE_SHOT) {
                    // Voice one-shot shout (#2): dramatic Pitch UP Look-Up (+40 deg, Yaw 0) + Banzai!
                    const char* shout = voice_shout_text(p.note_number);
                    if (shout) {
                        g_state->set_balloon_text(shout, /*hold_ms=*/950);
                        ESP_LOGI(kTag, "[SC:ACT_AVATAR] shout=\"%s\" voice_id=%u pad=%u live=%d (BANZAI!)",
                                 shout, static_cast<unsigned>(p.note_number), static_cast<unsigned>(phys_pad),
                                 is_live_manual ? 1 : 0);
                    }
                    mouth_level = 1.0f;
                    shout_until_ms = now + 720u;
                    if (is_live_manual) {
                        manual_override_until_ms = now + 520u;
                        if (!scratch_active) {
                            apply_pitch_only(40.0f, 140, now + 360u, 0.0f);
                            last_pad_servo_ms = now;
                        }
                        trigger_banzai(now, 780u, /*allow_phys_spin=*/true);
                    } else if (now >= manual_override_until_ms) {
                        trigger_banzai(now, 640u, /*allow_phys_spin=*/false);
                    }
                    if (is_live_manual || now >= pad_led_lock_until_ms) {
                        led_flash = 1.0f;
                        led_rainbow_burst = true;
                        led_rainbow_until_ms = now + 450u;
                    }
                    emit_sparkles(now, 3u, /*force=*/is_live_manual);
                } else if (is_crash_banzai) {
                    // Crash / Ride Banzai:
                    // Display/avatar/LED effects (Banzai hands, Happy/Surprised, LCD face spin gag,
                    // rainbow burst, sparkles) ALWAYS run on Baseline + custom loops!
                    // Physical servo upward head-pop fires ONLY on explicit manual presses or
                    // custom 90s loop accent cues (NEVER on automated Baseline playback).
                    shout_until_ms = std::max(shout_until_ms, now + 520u);
                    if (is_live_manual || (allow_accent && ((p.flags & BEAT_FLAG_ACCENT) != 0))) {
                        trigger_accent_pop(now, 1.0f);
                    }
                    if (is_live_manual) {
                        trigger_banzai(now, 580u, /*allow_phys_spin=*/true);
                    } else if (now >= manual_override_until_ms) {
                        trigger_banzai(now, 480u, /*allow_phys_spin=*/false);
                    }
                    if (is_live_manual || now >= pad_led_lock_until_ms) {
                        led_flash = 1.0f;
                        led_rainbow_burst = true;
                        led_rainbow_until_ms = now + 500u;
                    }
                    emit_sparkles(now, 3u, /*force=*/is_live_manual);
                } else if (p.part_id == BEAT_PART_DRUM_KICK) {
                    drive_manual_row_1axis(65u);
                    if (is_live_manual || now >= banzai_until_ms) {
                        drum_bounce_until_ms = now + 260u;
                        emit_drum_hand(0, is_live_manual ? vel : vel * 0.65f);
                    }
                    emit_sparkles(now, 1u, false);
                    trigger_pad_or_replay_led((0.88f + 0.12f * vel) * sp.led_scale, 120u);
                } else if (p.part_id == BEAT_PART_DRUM_SNARE) {
                    drive_manual_row_1axis(65u);
                    if (is_live_manual || now >= banzai_until_ms) {
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = now + 260u;
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), is_live_manual ? vel : vel * 0.65f);
                    }
                    emit_sparkles(now, 2u, false);
                    trigger_pad_or_replay_led((0.86f + 0.14f * vel) * sp.led_scale, 120u);
                } else if (p.part_id == BEAT_PART_DRUM_HIHAT) {
                    drive_manual_row_1axis(90u);
                    if (is_live_manual || now >= banzai_until_ms) {
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = now + 180u;
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel * 0.50f);
                    }
                    trigger_pad_or_replay_led(0.85f * sp.led_scale, 95u);
                } else if (p.part_id == BEAT_PART_BASS) {
                    drive_manual_row_1axis(75u);
                    if (is_live_manual || now >= banzai_until_ms) {
                        drum_bounce_until_ms = now + 240u;
                        emit_drum_hand(0, std::clamp(vel * (is_live_manual ? 0.85f : 0.55f), 0.30f, 1.0f));
                    }
                    mouth_level = std::max(mouth_level, 0.50f * vel);
                    trigger_pad_or_replay_led((0.88f + 0.12f * vel) * sp.led_scale, 120u);
                } else if (p.part_id == BEAT_PART_CHORD) {
                    drive_manual_row_1axis(75u);
                    if (is_live_manual || now >= banzai_until_ms) {
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = now + 260u;
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel * (is_live_manual ? 0.85f : 0.55f));
                    }
                    emit_sparkles(now, 1u, false);
                    mouth_level = std::max(mouth_level, 0.58f * vel);
                    trigger_pad_or_replay_led((0.88f + 0.12f * vel) * sp.led_scale, 120u);
                } else if (p.part_id == BEAT_PART_MELODY) {
                    drive_manual_row_1axis(75u);
                    if (is_live_manual || now >= banzai_until_ms) {
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = now + 220u;
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel * (is_live_manual ? 0.75f : 0.50f));
                    }
                    mouth_level = std::max(mouth_level, 0.75f * vel);
                    trigger_pad_or_replay_led((0.86f + 0.14f * vel) * sp.led_scale, 120u);
                } else if (p.part_id == BEAT_PART_DRUM_OTHER) {
                    drive_manual_row_1axis(70u);
                    if (is_live_manual || now >= banzai_until_ms) {
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = now + 240u;
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), is_live_manual ? vel : vel * 0.60f);
                    }
                    trigger_pad_or_replay_led(0.90f * sp.led_scale, 120u);
                } else {
                    // General Sampler Pad hit
                    drive_manual_row_1axis(75u);
                    if (is_live_manual || now >= banzai_until_ms) {
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = now + 240u;
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), is_live_manual ? vel : vel * 0.60f);
                    }
                    mouth_level = std::max(mouth_level, 0.65f * vel);
                    trigger_pad_or_replay_led((0.88f + 0.12f * vel) * sp.led_scale, 120u);
                }
                if (is_live_manual) {
                    ESP_LOGI(kTag, "[SC:ACT_MANUAL] pad=%u row=%u part=%u yaw=%.1f pitch=%.1f rgb=#%06lX",
                             static_cast<unsigned>(phys_pad), static_cast<unsigned>(phys_row),
                             static_cast<unsigned>(p.part_id), cmd_yaw, cmd_pitch,
                             static_cast<unsigned long>(led_flash_color));
                }
                break;
            }

            case BEAT_EVENT_TICK: {
                // Synchronized 3-tier dance phase & mode lock on every BEAT_EVENT_TICK during Play!
                sync_section_from_flags(p.flags);
                sync_dance_mode_from_flags(p.flags, now);
                const auto sp = section_profile(current_section, multi_section_seen);
                if (BEAT_KEY_MOOD_IS_VALID(p.velocity)) {
                    key_valid = true;
                    is_minor = BEAT_KEY_MOOD_IS_MINOR(p.velocity);
                    musical_key = BEAT_KEY_MOOD_KEY(p.velocity);
                }
                const bool playing = (p.flags & BEAT_FLAG_PLAYING) != 0;
                if (playing) {
                    last_active_ms = now;
                    is_idle = false;
                    transport_playing_until_ms = now + 650u;
                    lock_dance_phase(p.note_number & 0x3Fu, 0.55f, now);

                    const bool downbeat = (p.note_number == 0);
                    if (downbeat && now >= pad_led_lock_until_ms) {
                        if (multi_section_seen && current_section == 3u) {
                            // S4 Drop climax: vivid rainbow downbeat burst (without hijacking manual servos)
                            led_flash = 1.0f;
                            led_rainbow_burst = true;
                            led_rainbow_until_ms = std::max(led_rainbow_until_ms, now + 280u);
                            emit_sparkles(now, 2u, false);
                            if (now >= manual_override_until_ms && now >= shout_until_ms &&
                                (now - last_s4_banzai_ms) >= 1800u) {
                                last_s4_banzai_ms = now;
                                trigger_banzai(now, 440u, /*allow_phys_spin=*/false);
                            }
                        } else {
                            led_flash = std::max(led_flash, std::clamp(0.80f * sp.led_scale, 0.65f, 1.0f));
                            led_flash_color = next_vivid_color();
                            led_flash_hold_until_ms = std::max(led_flash_hold_until_ms, now + 80u);
                        }
                    }
                }
                break;
            }

            case BEAT_EVENT_STOP: {
                beat_env = parts_env = music_env = 0.0f;
                mouth_level = 0.0f;
                nod_up = false;
                manual_override_until_ms = 0;
                transport_playing_until_ms = 0;
                active_dance_mode = DANCE_MODE_SWAY;
                prev_dance_mode = DANCE_MODE_SWAY;
                mode_blend_start_ms = 0;
                dance_phi_valid = false;
                dance_ramp_start_ms = 0;
                accent_pop_active = false;
                shout_until_ms = 0;
                banzai_until_ms = 0;
                drum_bounce_until_ms = 0;
                scratch_active = false;
                scratch_until_ms = 0;
                gater_until_ms = 0;
                set_gater_override(false, 0u);
                led_flash = 0.0f;
                led_flash_hold_until_ms = 0;
                pad_led_lock_until_ms = 0;
                led_rainbow_burst = false;
                is_idle = true;
                apply_home(320);
                g_state->face.expression.store(static_cast<int>(avatar::Expression::Neutral),
                                               std::memory_order_relaxed);
                g_state->face.mouth_open.store(0.0f, std::memory_order_relaxed);
                g_state->face.hand_mode.store(static_cast<std::uint8_t>(avatar::HandMode::Idle),
                                              std::memory_order_relaxed);
                g_state->face.hand_energy.store(0.0f, std::memory_order_relaxed);
                ESP_LOGI(kTag, "[SC:ACT_SERVO] stop -> return home");
                break;
            }

            case BEAT_EVENT_FX: {
                sync_dance_mode_from_flags(p.flags, now);
                // Phase 2 (#3): DJ FX — Scratch lever rapid head-shake & Gater LED strobe (no Tape Stop)
                if (p.part_id == BEAT_FX_SCRATCH) {
                    const bool active = (p.note_number != 0);
                    if (active) {
                        const int delta = static_cast<int>(p.velocity) - 128;
                        const std::int8_t dir = (delta >= 0) ? 1 : -1;
                        const float intensity = std::clamp(std::abs(delta) / 100.0f, 0.45f, 1.0f);
                        const bool fresh_start = !scratch_active;
                        scratch_active = true;
                        scratch_until_ms = now + 450u;
                        last_active_ms = now;
                        is_idle = false;

                        // Rapid DJ left-right Yaw head-shake ONLY (Pitch held steady at 0 deg)
                        const float yaw = static_cast<float>(dir) * (16.0f + 10.0f * intensity);
                        apply_yaw_only(yaw, kMinSafeServoMs);
                        last_pad_servo_ms = now;

                        // Energetic alternating DJ turntable hand chop + sparkles + vivid LED flash
                        drum_bounce_until_ms = now + 300u;
                        emit_drum_hand(dir, intensity);
                        trigger_pad_led(now, 0.92f, 100u);
                        emit_sparkles(now, 2u, fresh_start);

                        if (fresh_start && now >= scratch_bubble_cooldown_ms) {
                            scratch_bubble_cooldown_ms = now + 900u;
                            g_state->set_balloon_text("SCRATCH!", /*hold_ms=*/750);
                            ESP_LOGI(kTag, "[SC:ACT_FX] SCRATCH! dir=%d int=%.2f",
                                     static_cast<int>(dir), intensity);
                        }
                    } else if (scratch_active) {
                        scratch_active = false;
                        scratch_until_ms = 0;
                        apply_home(180);
                        ESP_LOGI(kTag, "[SC:ACT_FX] scratch end");
                    }
                } else if (p.part_id == BEAT_FX_GATER) {
                    const bool active = (p.note_number != 0);
                    set_gater_override(active, p.velocity);
                    if (active) {
                        gater_until_ms = now + 10000u;
                        gater_color_step = 0u;
                        last_gater_strobe_on = false;
                        last_active_ms = now;
                        is_idle = false;
                        ESP_LOGI(kTag, "[SC:ACT_FX] GATER ON param=%u",
                                 static_cast<unsigned>(p.velocity));
                    } else {
                        gater_until_ms = 0;
                        last_gater_strobe_on = false;
                        ESP_LOGI(kTag, "[SC:ACT_FX] GATER OFF");
                    }
                } else if (p.part_id == BEAT_FX_SPEED) {
                    // Intentionally ignored: top-right spring lever changes audio tempo without
                    // overriding Stack-chan's button-row choreography, bubbles, or LEDs.
                }
                break;
            }

            case BEAT_EVENT_SECTION: {
                // Phase 2 (#5): Loop Section S1..S4 buildup & drop choreography
                const std::uint8_t sec = p.part_id & 0x03u;
                const bool pending = (p.extra != 0);
                if (BEAT_KEY_MOOD_IS_VALID(p.note_number)) {
                    key_valid = true;
                    is_minor = BEAT_KEY_MOOD_IS_MINOR(p.note_number);
                    musical_key = BEAT_KEY_MOOD_KEY(p.note_number);
                }
                if (sec > 0u || pending) {
                    multi_section_seen = true;
                }
                if (pending) {
                    if (sec == 3u) {
                        // Anticipation sparkles when S4 Drop is queued
                        emit_sparkles(now, 2u, false);
                    }
                    ESP_LOGI(kTag, "[SC:SECTION] pending=S%u", static_cast<unsigned>(sec + 1u));
                } else {
                    const std::uint8_t prev_sec = current_section;
                    current_section = sec;
                    ESP_LOGI(kTag, "[SC:SECTION] active=S%u (prev=S%u)",
                             static_cast<unsigned>(sec + 1u), static_cast<unsigned>(prev_sec + 1u));
                    const bool active_transport = ((p.flags & BEAT_FLAG_PLAYING) != 0) || !is_idle;
                    if (sec == 3u && prev_sec != 3u) {
                        // S4 Drop impact: dramatic +44 deg look-up + "DROP!" bubble + Banzai + rainbow!
                        last_active_ms = now;
                        is_idle = false;
                        g_state->set_balloon_text("DROP!", /*hold_ms=*/900);
                        mouth_level = 1.0f;
                        shout_until_ms = now + 620u;
                        last_s4_banzai_ms = now;
                        const bool can_drive_drop = (!scratch_active && now >= manual_override_until_ms);
                        if (can_drive_drop) {
                            apply_pitch_only(44.0f, 145, now + 380u, 0.0f);
                            last_pad_servo_ms = now;
                            manual_override_until_ms = now + 600u;
                        }
                        trigger_banzai(now, 740u, /*allow_phys_spin=*/can_drive_drop);
                        led_flash = 1.0f;
                        led_rainbow_burst = true;
                        led_rainbow_until_ms = now + 560u;
                        emit_sparkles(now, 3u, /*force=*/true);
                    } else if (sec == 2u && prev_sec != 2u && active_transport) {
                        // S3 Buildup cue
                        g_state->set_balloon_text("BUILD!", /*hold_ms=*/700);
                        emit_sparkles(now, 2u, /*force=*/true);
                    }
                }
                break;
            }

            default:
                break;
            }
        }

        // Auto-expire scratch / gater safety timeouts if a release packet was ever lost
        if (scratch_active && now >= scratch_until_ms) {
            scratch_active = false;
            apply_home(180);
        }
        if (g_gater_override.load(std::memory_order_relaxed) && gater_until_ms != 0 && now >= gater_until_ms) {
            set_gater_override(false, 0u);
            gater_until_ms = 0;
            last_gater_strobe_on = false;
        }

        // Smooth settle back to (0, 0) after an upward Pitch pop / look-up
        if (!is_idle && !scratch_active && nod_up && now >= nod_return_at_ms) {
            nod_up = false;
            apply_servo(0.0f, nod_return_pitch, 135);
        }

        // 50 Hz 3-Tier Synchronized Dance Choreography Engine (SWAY / FIGURE8 / VHOP)
        // + smooth ~150ms crossfade on mode transitions + lively ~280ms upward head-pop accents!
        if (!is_idle && !scratch_active && !nod_up && now >= manual_override_until_ms) {
            if (now < transport_playing_until_ms) {
                if (!dance_phi_valid) {
                    dance_phi = 0.0f;
                    dance_phi_valid = true;
                    dance_last_step_ms = now;
                    dance_ramp_start_ms = now;
                }
                const std::uint32_t dt_ms =
                    (dance_last_step_ms != 0 && now >= dance_last_step_ms)
                        ? std::min<std::uint32_t>(now - dance_last_step_ms, 80u)
                        : 20u;
                dance_last_step_ms = now;

                // Continuous phase integration: 2*PI per 2 beats (omega = PI * bpm / 60 rad/s)
                const float omega = kPi * std::clamp(bpm, 50.0f, 220.0f) / 60.0f;
                dance_phi = wrap_2pi(dance_phi + omega * (static_cast<float>(dt_ms) * 0.001f));

                float target_yaw = 0.0f;
                float target_pitch = 4.0f;
                eval_dance_pose(active_dance_mode, dance_phi, target_yaw, target_pitch);

                // Smooth ~150ms smoothstep crossfade when transitioning between exclusive modes
                if (mode_blend_start_ms != 0 && (now - mode_blend_start_ms) < kModeBlendMs) {
                    float alpha = static_cast<float>(now - mode_blend_start_ms) /
                                  static_cast<float>(kModeBlendMs);
                    alpha = alpha * alpha * (3.0f - 2.0f * alpha);
                    float prev_yaw = 0.0f;
                    float prev_pitch = 4.0f;
                    eval_dance_pose(prev_dance_mode, dance_phi, prev_yaw, prev_pitch);
                    target_yaw   = prev_yaw   + (target_yaw   - prev_yaw)   * alpha;
                    target_pitch = prev_pitch + (target_pitch - prev_pitch) * alpha;
                }

                // Gentle 200ms ramp-in when starting dance from neutral home
                if (dance_ramp_start_ms != 0 && (now - dance_ramp_start_ms) < kDanceRampMs) {
                    float ramp = static_cast<float>(now - dance_ramp_start_ms) /
                                 static_cast<float>(kDanceRampMs);
                    ramp = ramp * ramp * (3.0f - 2.0f * ramp);
                    target_yaw   *= ramp;
                    target_pitch *= ramp;
                }

                // One-shot ~280ms upward head-pop accent (CLAP / CRASH / Top-Row)
                if (accent_pop_active) {
                    const std::uint32_t el = now - accent_pop_start_ms;
                    if (el >= kAccentPopDurMs) {
                        accent_pop_active = false;
                    } else {
                        float env = 0.0f;
                        if (el < 90u) {
                            env = std::sin((static_cast<float>(el) / 90.0f) * (kPi * 0.5f));
                        } else {
                            const float t = static_cast<float>(el - 90u) /
                                            static_cast<float>(kAccentPopDurMs - 90u);
                            env = 0.5f * (1.0f + std::cos(t * kPi));
                        }
                        target_pitch = target_pitch + (accent_pop_peak_pitch - target_pitch) * env;
                        target_pitch = std::clamp(target_pitch, -5.0f, 52.0f);
                    }
                }

                apply_servo_stream(target_yaw, target_pitch, 60u);
            } else if (accent_pop_active) {
                // Standalone CLAP/CRASH/Top-Row upward head-pop while transport is stopped
                const std::uint32_t el = now - accent_pop_start_ms;
                if (el >= kAccentPopDurMs) {
                    accent_pop_active = false;
                    apply_servo_stream(0.0f, 0.0f, 120u);
                } else {
                    float env = 0.0f;
                    if (el < 90u) {
                        env = std::sin((static_cast<float>(el) / 90.0f) * (kPi * 0.5f));
                    } else {
                        const float t = static_cast<float>(el - 90u) /
                                        static_cast<float>(kAccentPopDurMs - 90u);
                        env = 0.5f * (1.0f + std::cos(t * kPi));
                    }
                    const float p_pop = std::clamp(accent_pop_peak_pitch * env, -5.0f, 52.0f);
                    apply_servo_stream(0.0f, p_pop, 60u);
                }
            }
        }

        // Graceful idle return when audio stops for > 1.8 s (regardless of section)
        if (!is_idle && !scratch_active && !g_gater_override.load(std::memory_order_relaxed) &&
            last_active_ms != 0 && (now - last_active_ms) > 1800u) {
            is_idle = true;
            beat_env = parts_env = music_env = 0.0f;
            manual_override_until_ms = 0;
            transport_playing_until_ms = 0;
            active_dance_mode = DANCE_MODE_SWAY;
            prev_dance_mode = DANCE_MODE_SWAY;
            mode_blend_start_ms = 0;
            dance_phi_valid = false;
            dance_ramp_start_ms = 0;
            accent_pop_active = false;
            led_flash = 0.0f;
            led_flash_hold_until_ms = 0;
            pad_led_lock_until_ms = 0;
            led_rainbow_burst = false;
            apply_home(380);
            g_state->face.expression.store(static_cast<int>(avatar::Expression::Neutral),
                                           std::memory_order_relaxed);
            g_state->face.mouth_form.store(-1.0f, std::memory_order_relaxed);
            ESP_LOGI(kTag, "[SC:ACT_SERVO] idle timeout -> neutral home");
        }

        // Smooth decay of envelopes & mouth lip-sync (snap tiny tails cleanly to 0)
        beat_env *= 0.86f;
        parts_env *= 0.84f;
        music_env *= 0.88f;
        if (beat_env < 0.015f) beat_env = 0.0f;
        if (parts_env < 0.015f) parts_env = 0.0f;
        if (music_env < 0.015f) music_env = 0.0f;
        if (now < shout_until_ms) {
            mouth_level = std::max(mouth_level, 0.85f);
        } else {
            mouth_level *= 0.78f;
            if (mouth_level < 0.02f) mouth_level = 0.0f;
        }
        g_state->face.mouth_open.store(mouth_level, std::memory_order_relaxed);
        g_state->face.mouth_form.store(-1.0f, std::memory_order_relaxed);

        // Publish cartoon hand animation mode, BPM, and section-scaled energy for render_task (30fps)
        const auto cur_sp = section_profile(current_section, multi_section_seen);
        avatar::HandMode hand_mode = avatar::HandMode::Idle;
        if (now < banzai_until_ms) {
            hand_mode = avatar::HandMode::Banzai;
        } else if (scratch_active || now < drum_bounce_until_ms) {
            hand_mode = avatar::HandMode::DrumBounce;
        } else if (!is_idle) {
            hand_mode = avatar::HandMode::Swing;
        }
        const float raw_hand_energy =
            is_idle ? 0.0f : std::max({beat_env, parts_env, music_env, led_flash * 0.6f});
        const float hand_energy = std::clamp(raw_hand_energy * cur_sp.hand_scale, 0.0f, 1.0f);
        g_state->face.hand_mode.store(static_cast<std::uint8_t>(hand_mode), std::memory_order_relaxed);
        g_state->face.hand_energy.store(hand_energy, std::memory_order_relaxed);
        g_state->face.beat_bpm.store(bpm, std::memory_order_relaxed);

        // Keep Neutral as the main expression during normal playback, beats, and regular drum/pad
        // hits (reserving Happy/Surprised 50/50 for Banzai: Voice shouts, Crash hits, and S4 Drop).
        if (!is_idle && now >= shout_until_ms && now >= banzai_until_ms) {
            g_state->face.expression.store(static_cast<int>(avatar::Expression::Neutral),
                                           std::memory_order_relaxed);
        }

        // --- Switchable LED Reaction Controller (+ Phase 2 Gater strobe override) ---
        // Stay completely OFF (0,0,0) when idle/silent; hold fresh pad hits at peak
        // brightness briefly so led_task latches vivid full-hue colors, then decay cleanly
        // back to OFF before entering the dim RGB565 (<12/255) quantization tail.
        if (now >= led_flash_hold_until_ms) {
            led_flash *= 0.80f;
            if (led_flash < 0.14f) led_flash = 0.0f;
        }
        if (led_rainbow_burst && now >= led_rainbow_until_ms) {
            led_rainbow_burst = false;
        }

        const float audio_env = std::max({beat_env, parts_env, music_env});
        const std::uint32_t mood_rgb = mood_base_color(key_valid, is_minor, musical_key);
        const std::uint8_t user_br_pct =
            g_state->led.user_brightness_pct.load(std::memory_order_relaxed);
        const bool preview_open =
            g_state->led.brightness_overlay_open.load(std::memory_order_relaxed);
        if (preview_open) {
            // Live preview on BOTH M5Base PY32 (0/20/48/88) and GROVE NEKOMIMI (0/3/12/44)
            // while the Settings overlay is open (led_task applies NEKOMIMI secondary scale).
            const std::uint8_t preview_br = led_brightness_step_ceiling(user_br_pct);
            if (preview_br == 0u) {
                g_state->led.mode.store(kLedOff, std::memory_order_relaxed);
                g_state->led.color.store(0u, std::memory_order_relaxed);
                g_state->led.brightness.store(0u, std::memory_order_relaxed);
            } else {
                g_state->led.mode.store(kLedSolid, std::memory_order_relaxed);
                g_state->led.color.store(0x0000F0FFu, std::memory_order_relaxed);
                g_state->led.brightness.store(preview_br, std::memory_order_relaxed);
            }
        } else if (led_brightness_step_ceiling(user_br_pct) == 0u) {
            // User set LED brightness to 0% (OFF): stay completely dark across all animations.
            g_state->led.mode.store(kLedOff, std::memory_order_relaxed);
            g_state->led.color.store(0u, std::memory_order_relaxed);
            g_state->led.brightness.store(0u, std::memory_order_relaxed);
        } else if (g_gater_override.load(std::memory_order_relaxed)) {
            // Phase 2 (#3) + Step 0 Power-Safe Gater: BPM-synced 16th/8th-note strobe using
            // vivid 1-2 channel colors (no all-3-channel white) capped at <=70/255 (<130mA peak).
            const std::uint8_t gparam = g_gater_intensity.load(std::memory_order_relaxed);
            const float beat_ms = 60000.0f / std::clamp(bpm, 50.0f, 220.0f);
            const float step_ms = (gparam >= 45u) ? (beat_ms * 0.25f) : (beat_ms * 0.50f);
            const std::uint32_t half_ms = static_cast<std::uint32_t>(
                std::clamp(step_ms * 0.5f, 50.0f, 160.0f));
            const std::uint32_t slot = now / half_ms;
            const bool strobe_on = (slot & 1u) == 0u;
            if (strobe_on && !last_gater_strobe_on) {
                gater_color_step = static_cast<std::uint8_t>((gater_color_step + 1u) % 4u);
                if (!scratch_active) {
                    const std::int8_t gdir = ((gater_color_step & 1u) == 0u) ? 1 : -1;
                    hand_side_toggle = gdir;
                    drum_bounce_until_ms = now + 120u;
                    emit_drum_hand(gdir, 0.45f);
                }
            }
            last_gater_strobe_on = strobe_on;
            static constexpr std::uint32_t kStrobePalette[4] = {
                0x0000F0FFu, // electric cyan (G+B)
                0x00FF00D8u, // neon magenta (R+B)
                0x00FFE000u, // acid yellow (R+G)
                0x0000FF40u, // rave green (G)
            };
            g_state->led.mode.store(strobe_on ? kLedSolid : kLedOff, std::memory_order_relaxed);
            g_state->led.color.store(strobe_on ? kStrobePalette[gater_color_step] : 0u,
                                     std::memory_order_relaxed);
            g_state->led.brightness.store(
                strobe_on ? scale_led_brightness(kLedMaxGater, user_br_pct) : 0u,
                std::memory_order_relaxed);
        } else {
            const auto lmode = current_led_mode();
            switch (lmode) {
            case LedReactionMode::KickPulse:
            default: {
                if (led_rainbow_burst) {
                    g_state->led.mode.store(kLedGradient, std::memory_order_relaxed);
                    g_state->led.gradient_period_ds.store(8, std::memory_order_relaxed);
                    g_state->led.brightness.store(
                        scale_led_brightness(kLedMaxHit, user_br_pct), std::memory_order_relaxed);
                } else if (led_flash >= 0.14f) {
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(led_flash * static_cast<float>(kLedMaxHit), 12.0f, static_cast<float>(kLedMaxHit)));
                    g_state->led.mode.store(kLedSolid, std::memory_order_relaxed);
                    g_state->led.color.store(led_flash_color, std::memory_order_relaxed);
                    g_state->led.brightness.store(
                        scale_led_brightness(br, user_br_pct), std::memory_order_relaxed);
                } else {
                    g_state->led.mode.store(kLedOff, std::memory_order_relaxed);
                    g_state->led.color.store(0u, std::memory_order_relaxed);
                    g_state->led.brightness.store(0u, std::memory_order_relaxed);
                }
                break;
            }
            case LedReactionMode::MoodGlow: {
                // Vivid random pad flashes ALWAYS shine through in MoodGlow too;
                // mood_rgb provides ambient key/mood glow between pad hits.
                const float level = audio_env * cur_sp.led_scale;
                if (led_rainbow_burst) {
                    g_state->led.mode.store(kLedGradient, std::memory_order_relaxed);
                    g_state->led.gradient_period_ds.store(8, std::memory_order_relaxed);
                    g_state->led.brightness.store(
                        scale_led_brightness(kLedMaxHit, user_br_pct), std::memory_order_relaxed);
                } else if (led_flash >= 0.14f) {
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(led_flash * static_cast<float>(kLedMaxHit), 12.0f, static_cast<float>(kLedMaxHit)));
                    g_state->led.mode.store(kLedSolid, std::memory_order_relaxed);
                    g_state->led.color.store(led_flash_color, std::memory_order_relaxed);
                    g_state->led.brightness.store(
                        scale_led_brightness(br, user_br_pct), std::memory_order_relaxed);
                } else if (level >= 0.16f) {
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(level * static_cast<float>(kLedMaxMood), 12.0f, static_cast<float>(kLedMaxMood)));
                    g_state->led.mode.store(kLedSolid, std::memory_order_relaxed);
                    g_state->led.color.store(mood_rgb, std::memory_order_relaxed);
                    g_state->led.brightness.store(
                        scale_led_brightness(br, user_br_pct), std::memory_order_relaxed);
                } else {
                    g_state->led.mode.store(kLedOff, std::memory_order_relaxed);
                    g_state->led.color.store(0u, std::memory_order_relaxed);
                    g_state->led.brightness.store(0u, std::memory_order_relaxed);
                }
                break;
            }
            case LedReactionMode::Rainbow: {
                const float level = std::max(audio_env, led_flash) * cur_sp.led_scale;
                if (level >= 0.16f || led_rainbow_burst) {
                    const float eff = led_rainbow_burst ? std::max(level, 0.90f) : level;
                    // Faster rainbow rotation at higher BPM / beat hits
                    const float base_ds = std::clamp<float>(4800.0f / bpm, 12.0f, 60.0f);
                    const std::uint8_t period_ds = static_cast<std::uint8_t>(
                        std::clamp<float>(base_ds * (1.0f - 0.55f * std::min(eff, 1.0f)), 6.0f, 60.0f));
                    const std::uint8_t max_br = led_rainbow_burst ? kLedMaxHit : kLedMaxMood;
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(eff * static_cast<float>(max_br), 12.0f, static_cast<float>(max_br)));
                    g_state->led.mode.store(kLedGradient, std::memory_order_relaxed);
                    g_state->led.gradient_period_ds.store(period_ds, std::memory_order_relaxed);
                    g_state->led.brightness.store(
                        scale_led_brightness(br, user_br_pct), std::memory_order_relaxed);
                } else {
                    g_state->led.mode.store(kLedOff, std::memory_order_relaxed);
                    g_state->led.color.store(0u, std::memory_order_relaxed);
                    g_state->led.brightness.store(0u, std::memory_order_relaxed);
                }
                break;
            }
            }
        }

        // Throttled 1 Hz live verification telemetry while dancing
        if (!is_idle && (now - last_diag_log_ms) >= 1000u) {
            last_diag_log_ms = now;
            ESP_LOGI(kTag,
                     "[SC:ACT_SERVO] rx=%lu bpm=%.1f dm=%s phi=%.2f pop=%d sec=S%u yaw=%.1f pitch=%.1f mouth=%.2f env(b=%.2f p=%.2f m=%.2f) led=%s(#%06lX br=%u) fx(scr=%d gate=%d)",
                     static_cast<unsigned long>(rx_count), bpm,
                     dance_mode_label(active_dance_mode), dance_phi,
                     accent_pop_active ? 1 : 0,
                     static_cast<unsigned>(current_section + 1u),
                     cmd_yaw, cmd_pitch, mouth_level,
                     beat_env, parts_env, music_env,
                     led_mode_label(current_led_mode()),
                     static_cast<unsigned long>(g_state->led.color.load(std::memory_order_relaxed)),
                     static_cast<unsigned>(g_state->led.brightness.load(std::memory_order_relaxed)),
                     static_cast<int>(scratch_active),
                     static_cast<int>(g_gater_override.load(std::memory_order_relaxed)));
        }

        vTaskDelayUntil(&last_wake, kTickPeriod);
    }
}

void load_face_prefs_nvs()
{
    std::uint8_t style = 0;
    std::uint8_t color_idx = 0;
    bool hands = true;
    std::uint8_t led_step = 3u; // default HIGH (100%, 88/255)
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) == ESP_OK) {
        std::uint8_t v = 0;
        if (nvs_get_u8(h, kNvsKeyFaceStyle, &v) == ESP_OK &&
            v < static_cast<std::uint8_t>(avatar::FaceStyle::Count)) {
            style = v;
        }
        std::uint8_t fc = 0;
        if (nvs_get_u8(h, kNvsKeyFaceColor, &fc) == ESP_OK &&
            fc < avatar::kFaceColorThemeCount) {
            color_idx = fc;
        }
        std::uint8_t he = 1;
        if (nvs_get_u8(h, kNvsKeyHandsEn, &he) == ESP_OK) {
            hands = (he != 0);
        }
        std::uint8_t step = 3u;
        if (nvs_get_u8(h, kNvsKeyLedBrStep, &step) == ESP_OK && step < 4u) {
            led_step = step;
        }
        nvs_close(h);
    }
    const std::uint8_t led_br_pct = kLedStepPct[led_step];
    if (g_state) {
        g_state->face.face_style.store(style, std::memory_order_relaxed);
        g_state->face.face_color_idx.store(color_idx, std::memory_order_relaxed);
        g_state->face.hands_enabled.store(hands, std::memory_order_relaxed);
        g_state->led.user_brightness_pct.store(led_br_pct, std::memory_order_relaxed);
    }
    stackchan::espnow::set_announce_meta(style, color_idx);
    ESP_LOGI(kTag, "[SC:FACE] loaded NVS face_style=%u (%s) face_color=%u (%s) hands_enabled=%u",
             static_cast<unsigned>(style),
             avatar::face_style_label(static_cast<avatar::FaceStyle>(style)),
             static_cast<unsigned>(color_idx),
             avatar::face_color_theme(color_idx).label,
             hands ? 1u : 0u);
    ESP_LOGI(kTag, "[SC:LED] loaded NVS led_br_step=%u (%s %u%%, py32=%u/255 neko=%u/255)",
             static_cast<unsigned>(led_step),
             kLedStepLabel[led_step],
             static_cast<unsigned>(led_br_pct),
             static_cast<unsigned>(kLedStepCeiling[led_step]),
             static_cast<unsigned>(kNekomimiStepCeiling[led_step]));
}

void save_face_pref_u8_nvs(const char* key, std::uint8_t val)
{
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "[SC:FACE] nvs_open failed: %s", esp_err_to_name(err));
        return;
    }
    err = nvs_set_u8(h, key, val);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "[SC:FACE] nvs_set(%s) failed: %s", key, esp_err_to_name(err));
    }
}

}  // namespace

void start(SharedState& state, const ServoLimits& limits)
{
    g_state = &state;
    g_limits = limits;
    load_face_prefs_nvs();
    if (!g_rx_queue) {
        g_rx_queue = xQueueCreate(32, sizeof(RxEvent));
    }
    // Keep servos active during Beat Dance; speaker stays silent on Stack-chan.
    // Start LED bar completely OFF (0,0,0) until real sound/beat/pad hits arrive.
    g_state->servo.dance_active.store(true, std::memory_order_relaxed);
    g_state->led.mouth_sync_enabled.store(false, std::memory_order_relaxed);
    g_state->led.mode.store(kLedOff, std::memory_order_relaxed);
    g_state->led.color.store(0u, std::memory_order_relaxed);
    g_state->led.brightness.store(0u, std::memory_order_relaxed);

    if (xTaskCreatePinnedToCoreWithCaps(beat_dance_task, "beat_dance", 4096, nullptr, 3,
                                        nullptr, 1, stackchan::kNoFlashTaskStackCaps) != pdPASS) {
        ESP_LOGE(kTag, "xTaskCreate(beat_dance) failed");
    } else {
        ESP_LOGI(kTag, "[SC:BEAT_DANCE] started (led_mode=%s)",
                 led_mode_label(current_led_mode()));
    }
}

void on_packet(const beat_dance_packet_t& pkt, std::int8_t rssi)
{
    if (!g_rx_queue) return;
    RxEvent ev{pkt, rssi};
    (void)xQueueSend(g_rx_queue, &ev, 0);
}

LedReactionMode current_led_mode()
{
    const auto v = g_led_mode.load(std::memory_order_relaxed);
    return (v < static_cast<std::uint8_t>(LedReactionMode::Count))
               ? static_cast<LedReactionMode>(v)
               : LedReactionMode::KickPulse;
}

const char* led_mode_label(LedReactionMode mode)
{
    switch (mode) {
    case LedReactionMode::KickPulse: return "KICK PULSE";
    case LedReactionMode::MoodGlow:  return "MOOD GLOW";
    case LedReactionMode::Rainbow:   return "RAINBOW";
    default:                         return "KICK PULSE";
    }
}

LedReactionMode cycle_led_mode()
{
    const auto next = static_cast<std::uint8_t>(
        (g_led_mode.load(std::memory_order_relaxed) + 1u) %
        static_cast<std::uint8_t>(LedReactionMode::Count));
    g_led_mode.store(next, std::memory_order_relaxed);
    const auto mode = static_cast<LedReactionMode>(next);
    if (g_state) {
        const char* short_lbl = (mode == LedReactionMode::KickPulse) ? "LED: KICK"
                              : (mode == LedReactionMode::MoodGlow)  ? "LED: MOOD"
                                                                     : "LED: RAINBOW";
        g_state->set_balloon_text(short_lbl, /*hold_ms=*/1400);
    }
    ESP_LOGI(kTag, "[SC:ACT_LED] mode switched -> %s", led_mode_label(mode));
    return mode;
}

void set_gater_override(bool active, std::uint8_t intensity)
{
    g_gater_intensity.store(intensity, std::memory_order_relaxed);
    g_gater_override.store(active, std::memory_order_relaxed);
}

std::uint8_t step_face_style(int delta)
{
    constexpr int kCount = static_cast<int>(avatar::FaceStyle::Count);
    const int cur = g_state
        ? static_cast<int>(g_state->face.face_style.load(std::memory_order_relaxed))
        : 0;
    int next = (cur + delta) % kCount;
    if (next < 0) next += kCount;
    const auto next_u8 = static_cast<std::uint8_t>(next);
    const auto style = static_cast<avatar::FaceStyle>(next_u8);
    if (g_state) {
        g_state->face.face_style.store(next_u8, std::memory_order_relaxed);
        g_state->set_hud_toast(avatar::face_style_label(style), /*hold_ms=*/1500);
        stackchan::espnow::set_announce_meta(
            next_u8, g_state->face.face_color_idx.load(std::memory_order_relaxed));
    }
    save_face_pref_u8_nvs(kNvsKeyFaceStyle, next_u8);
    ESP_LOGI(kTag, "[SC:FACE] face_style switched -> %u (%s)",
             static_cast<unsigned>(next_u8), avatar::face_style_label(style));
    return next_u8;
}

bool toggle_hands_enabled()
{
    const bool cur = g_state
        ? g_state->face.hands_enabled.load(std::memory_order_relaxed)
        : true;
    const bool next = !cur;
    if (g_state) {
        g_state->face.hands_enabled.store(next, std::memory_order_relaxed);
        g_state->set_hud_toast(next ? "HANDS: ON" : "HANDS: OFF", /*hold_ms=*/1500);
    }
    save_face_pref_u8_nvs(kNvsKeyHandsEn, next ? 1u : 0u);
    ESP_LOGI(kTag, "[SC:FACE] hands_enabled toggled -> %s", next ? "ON" : "OFF");
    return next;
}

std::uint8_t led_brightness_step_index(std::uint8_t pct)
{
    if (pct < 17u) return 0u;  // 0%  (OFF)
    if (pct < 50u) return 1u;  // 33% (LOW)
    if (pct < 84u) return 2u;  // 67% (MID)
    return 3u;                 // 100% (HIGH)
}

std::uint8_t snap_led_brightness_pct(int pct)
{
    if (pct <= 0) return kLedStepPct[0];
    if (pct >= 100) return kLedStepPct[3];
    return kLedStepPct[led_brightness_step_index(static_cast<std::uint8_t>(pct))];
}

std::uint8_t led_brightness_step_ceiling(std::uint8_t pct)
{
    return kLedStepCeiling[led_brightness_step_index(pct)];
}

std::uint8_t nekomimi_brightness_step_ceiling(std::uint8_t pct)
{
    return kNekomimiStepCeiling[led_brightness_step_index(pct)];
}

const char* led_brightness_step_label(std::uint8_t pct)
{
    return kLedStepLabel[led_brightness_step_index(pct)];
}

std::uint8_t load_led_brightness_pct_nvs()
{
    std::uint8_t led_step = 3u;
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) == ESP_OK) {
        std::uint8_t step = 3u;
        if (nvs_get_u8(h, kNvsKeyLedBrStep, &step) == ESP_OK && step < 4u) {
            led_step = step;
        }
        nvs_close(h);
    }
    return kLedStepPct[led_step];
}

void set_led_brightness_preview_pct(std::uint8_t pct)
{
    const std::uint8_t snapped = snap_led_brightness_pct(static_cast<int>(pct));
    if (g_state) {
        g_state->led.user_brightness_pct.store(snapped, std::memory_order_relaxed);
    }
}

void set_face_color_preview_idx(std::uint8_t idx)
{
    const std::uint8_t clamped = (idx < avatar::kFaceColorThemeCount) ? idx : 0u;
    if (g_state) {
        g_state->face.face_color_idx.store(clamped, std::memory_order_relaxed);
    }
}

std::uint8_t commit_led_brightness_overlay()
{
    std::uint8_t pct = 100u;
    std::uint8_t color_idx = 0u;
    if (g_state) {
        pct = snap_led_brightness_pct(
            static_cast<int>(g_state->led.user_brightness_pct.load(std::memory_order_relaxed)));
        color_idx = g_state->face.face_color_idx.load(std::memory_order_relaxed);
        if (color_idx >= avatar::kFaceColorThemeCount) color_idx = 0u;
        g_state->led.user_brightness_pct.store(pct, std::memory_order_relaxed);
        g_state->face.face_color_idx.store(color_idx, std::memory_order_relaxed);
        g_state->led.brightness_overlay_open.store(false, std::memory_order_release);
        stackchan::espnow::set_announce_meta(
            g_state->face.face_style.load(std::memory_order_relaxed), color_idx);
    }
    const std::uint8_t step = led_brightness_step_index(pct);
    save_face_pref_u8_nvs(kNvsKeyLedBrStep, step);
    save_face_pref_u8_nvs(kNvsKeyFaceColor, color_idx);
    ESP_LOGI(kTag, "[SC:SETTINGS] saved NVS led_br_step=%u (%s %u%%, py32=%u/255 neko=%u/255) face_color=%u (%s)",
             static_cast<unsigned>(step),
             kLedStepLabel[step],
             static_cast<unsigned>(pct),
             static_cast<unsigned>(kLedStepCeiling[step]),
             static_cast<unsigned>(kNekomimiStepCeiling[step]),
             static_cast<unsigned>(color_idx),
             avatar::face_color_theme(color_idx).label);
    return pct;
}

}  // namespace stackchan::app::beat_dance
