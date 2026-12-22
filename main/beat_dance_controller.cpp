// SPDX-License-Identifier: BSL-1.0

#include "beat_dance_controller.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include <avatar/avatar.hpp>
#include <avatar/telepresence_face.hpp>
#include <config_service/task_stack.hpp>
#include <esp_log.h>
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
constexpr const char* kNvsKeyHandsEn   = "hands_en";
constexpr TickType_t kTickPeriod = pdMS_TO_TICKS(20); // 50 Hz (matches servo_task)

// Led modes matching main/led_task.cpp
constexpr std::uint8_t kLedOff      = 0;
constexpr std::uint8_t kLedSolid    = 1;
constexpr std::uint8_t kLedGradient = 3;

// Step 0 M5Base power safety ceilings (keeps PY32 12-LED peak < 130 mA, preventing AXP2101 UVLO)
constexpr std::uint8_t kLedMaxHit     = 88u; // Vivid pad/kick hits & voice rainbow bursts
constexpr std::uint8_t kLedMaxMood    = 76u; // Mood glow & continuous rainbow
constexpr std::uint8_t kLedMaxGater   = 70u; // Gater strobe (1-2 channel colors, no white)
constexpr std::uint8_t kLedMaxSpeedUp = 80u; // Step 2 SPEED UP! shimmer
constexpr std::uint8_t kLedMaxSpeedDn = 68u; // Step 2 SLOW... deep pulse
constexpr std::uint16_t kMinSafeServoMs = 115u; // Soften dual-SCS0009 inrush overlap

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
    return (static_cast<std::uint32_t>(r) << 16) |
           (static_cast<std::uint32_t>(g) << 8) |
           static_cast<std::uint32_t>(b);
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

    // Step 2: Master turntable speed/pitch FX state
    bool speed_fx_active = false;
    std::uint8_t speed_fx_val = 128u;
    std::uint32_t speed_fx_until_ms = 0;
    std::uint32_t speed_bubble_cooldown_ms = 0;
    std::uint32_t last_speed_motion_ms = 0;
    std::int8_t last_speed_dir = 0;
    bool speed_nod_phase = false;

    float beat_env = 0.0f;
    float parts_env = 0.0f;
    float music_env = 0.0f;
    float beat_avg = 0.0f;

    float mouth_level = 0.0f;
    float led_flash = 0.0f;
    std::uint32_t led_flash_color = 0x00FF4020u;
    bool led_rainbow_burst = false;
    std::uint32_t led_rainbow_until_ms = 0;

    // Vivid full-spectrum hue generator (jumps 65..155 deg per hit/pulse)
    std::uint32_t color_rng = 0x5A17C3E9u;
    float last_hue_deg = 15.0f;
    auto next_vivid_color = [&]() -> std::uint32_t {
        color_rng ^= color_rng << 13;
        color_rng ^= color_rng >> 17;
        color_rng ^= color_rng << 5;
        const float jump = 65.0f + static_cast<float>(color_rng % 91u); // 65..155 deg
        last_hue_deg = std::fmod(last_hue_deg + jump, 360.0f);
        return hsv_to_rgb24(last_hue_deg);
    };

    float cmd_yaw = 0.0f;
    float cmd_pitch = 0.0f;
    std::uint16_t cmd_move_ms = 220;

    int sway_dir = 1;
    bool nod_up = false;
    float nod_return_pitch = 3.0f;
    std::int8_t next_phys_spin_dir = 1; // Strictly alternates +1 (CW) -> -1 (CCW) for zero net twist
    std::uint32_t last_phys_spin_ms = 0;
    std::uint32_t last_active_ms = 0;
    std::uint32_t last_onset_ms = 0;
    std::uint32_t last_pad_servo_ms = 0;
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

    auto trigger_banzai = [&](std::uint32_t ts, std::uint32_t duration_ms) {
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
        if (!scratch_active &&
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

    // Snappy +18 deg upward perk-up on first sound after idle so Stack-chan visibly wakes up.
    auto wake_from_idle_if_needed = [&](std::uint32_t ts) {
        if (!is_idle) return;
        is_idle = false;
        if (!scratch_active) {
            apply_servo(0.0f, 18.0f, 150);
            last_pad_servo_ms = ts;
            nod_up = true;
            nod_return_pitch = 4.0f;
            nod_return_at_ms = ts + 220u;
            ESP_LOGI(kTag, "[SC:ACT_SERVO] wake perk-up pitch=+18.0");
        }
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
            const std::uint16_t half_beat_ms = static_cast<std::uint16_t>(
                std::clamp<float>(30000.0f / bpm, 110.0f, 340.0f));

            switch (p.event_type) {
            case BEAT_EVENT_ENVELOPE: {
                sync_section_from_flags(p.flags);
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
                if (combined > 0.04f || playing) {
                    last_active_ms = now;
                    wake_from_idle_if_needed(now);
                }

                // Adaptive rising-edge onset detector for zero-config Audio Beat, Synth Parts & Music (#1 + Step 0)
                const float energy = std::max({b, pt * 0.80f, m * 0.85f});
                const bool strong_onset = (energy > 0.18f) &&
                                          (energy > beat_avg + 0.10f) &&
                                          (now - last_onset_ms >= 150u);
                beat_avg = beat_avg * 0.82f + energy * 0.18f;

                if (strong_onset) {
                    last_onset_ms = now;
                    const float intensity = std::clamp(energy * 1.15f + duck * 0.3f, 0.35f, 1.0f);
                    // Upward 3D figure-8 bounce from 0 deg (+14..+24 deg) phase-shifted with Yaw sway
                    if (!scratch_active && (now - last_pad_servo_ms >= 90u)) {
                        sway_dir = -sway_dir;
                        const float yaw = sway_dir * (9.0f + 10.0f * intensity) * sp.servo_scale;
                        const float pitch = std::clamp((14.0f + 9.0f * intensity) * sp.servo_scale, 10.0f, 32.0f);
                        apply_servo(yaw, pitch, std::min<std::uint16_t>(half_beat_ms, 150));
                        nod_up = true;
                        nod_return_pitch = 3.0f;
                        nod_return_at_ms = now + std::min<std::uint32_t>(half_beat_ms, 165u);
                    }
                    // S3 Buildup / S4 Drop: add upbeat alternating hand pops on strong onsets
                    if (multi_section_seen && current_section >= 2u && !scratch_active) {
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = std::max(drum_bounce_until_ms, now + 180u);
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle),
                                       std::clamp(intensity * 0.85f, 0.35f, 1.0f));
                    }
                    const float scaled_flash = std::clamp(intensity * sp.led_scale, 0.30f, 1.0f);
                    if (scaled_flash > led_flash * 0.85f) {
                        led_flash = std::max(led_flash, scaled_flash);
                        led_flash_color = next_vivid_color();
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
                const auto sp = section_profile(current_section, multi_section_seen);
                last_active_ms = now;
                const bool woke_now = is_idle;
                is_idle = false;
                const float vel = std::clamp(p.velocity / 127.0f, 0.25f, 1.0f);

                if (p.part_id == BEAT_PART_VOICE_SHOT) {
                    // Voice one-shot shout (#2): dramatic +40 deg look-up + Banzai + manga bubble + rainbow!
                    const char* shout = voice_shout_text(p.note_number);
                    if (shout) {
                        g_state->set_balloon_text(shout, /*hold_ms=*/950);
                        ESP_LOGI(kTag, "[SC:ACT_AVATAR] shout=\"%s\" voice_id=%u (BANZAI!)",
                                 shout, static_cast<unsigned>(p.note_number));
                    }
                    mouth_level = 1.0f;
                    shout_until_ms = now + 720u;
                    if (!scratch_active) {
                        apply_servo(0.0f, 40.0f, 140);
                        last_pad_servo_ms = now;
                        nod_up = true;
                        nod_return_pitch = 4.0f;
                        nod_return_at_ms = now + 360u;
                    }
                    trigger_banzai(now, 780u);
                    led_flash = 1.0f;
                    led_rainbow_burst = true;
                    led_rainbow_until_ms = now + 450u;
                    emit_sparkles(now, 3u, /*force=*/true);
                } else if (p.part_id == BEAT_PART_DRUM_KICK) {
                    // Kick: punchy UPWARD pitch bounce (+15..+24 deg) + both-hand bounce + vivid LED pulse
                    if (!scratch_active && (woke_now || (now - last_pad_servo_ms >= 65u))) {
                        sway_dir = -sway_dir;
                        const float pitch = std::clamp((15.0f + 9.0f * vel) * sp.servo_scale, 12.0f, 32.0f);
                        apply_servo(sway_dir * 6.0f * sp.servo_scale, pitch, 115);
                        last_pad_servo_ms = now;
                        nod_up = true;
                        nod_return_pitch = 2.0f;
                        nod_return_at_ms = now + std::min<std::uint32_t>(half_beat_ms, 160u);
                    }
                    drum_bounce_until_ms = now + 260u;
                    emit_drum_hand(0, vel);
                    emit_sparkles(now, 1u, false);
                    led_flash = std::clamp((0.65f + 0.35f * vel) * sp.led_scale, 0.45f, 1.0f);
                    led_flash_color = next_vivid_color();
                    ESP_LOGI(kTag, "[SC:ACT_SERVO] kick vel=%u pitch=%.1f",
                             static_cast<unsigned>(p.velocity), cmd_pitch);
                } else if (p.part_id == BEAT_PART_DRUM_SNARE) {
                    // Snare / Clap / Rim: crisp alternating Yaw snap + upward pop (+11..+18 deg)
                    if (!scratch_active && (woke_now || (now - last_pad_servo_ms >= 65u))) {
                        sway_dir = -sway_dir;
                        const float yaw = sway_dir * (14.0f + 10.0f * vel) * sp.servo_scale;
                        const float pitch = std::clamp((11.0f + 7.0f * vel) * sp.servo_scale, 8.0f, 26.0f);
                        apply_servo(yaw, pitch, 120);
                        last_pad_servo_ms = now;
                        nod_up = true;
                        nod_return_pitch = 3.0f;
                        nod_return_at_ms = now + std::min<std::uint32_t>(half_beat_ms, 170u);
                    }
                    hand_side_toggle = -hand_side_toggle;
                    drum_bounce_until_ms = now + 260u;
                    emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel);
                    emit_sparkles(now, 2u, false);
                    led_flash = std::clamp((0.60f + 0.35f * vel) * sp.led_scale, 0.45f, 1.0f);
                    led_flash_color = next_vivid_color();
                } else if (p.part_id == BEAT_PART_DRUM_HIHAT) {
                    // Hi-hat / Shaker: crisp upward micro-bounce (+9..+15 deg) + quick hand tap
                    if (!scratch_active && (woke_now || (now - last_pad_servo_ms >= 90u))) {
                        const float pitch = std::clamp((9.0f + 6.0f * vel) * sp.servo_scale, 8.0f, 20.0f);
                        apply_servo(cmd_yaw, pitch, kMinSafeServoMs);
                        last_pad_servo_ms = now;
                        nod_up = true;
                        nod_return_pitch = 3.0f;
                        nod_return_at_ms = now + 140u;
                    }
                    hand_side_toggle = -hand_side_toggle;
                    drum_bounce_until_ms = now + 180u;
                    emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel * 0.55f);
                    led_flash = std::max(led_flash, std::clamp(0.55f * sp.led_scale, 0.40f, 0.85f));
                    led_flash_color = next_vivid_color();
                } else if (p.part_id == BEAT_PART_BASS) {
                    // Bass / TB-303 hit -> groovy upward figure-8 pump (+14..+22 deg) + hand pop + vivid LED
                    if (!scratch_active && (woke_now || (now - last_pad_servo_ms >= 75u))) {
                        sway_dir = -sway_dir;
                        const float pitch = std::clamp((14.0f + 8.0f * vel) * sp.servo_scale, 12.0f, 30.0f);
                        apply_servo(sway_dir * (10.0f + 6.0f * vel) * sp.servo_scale, pitch, 120);
                        last_pad_servo_ms = now;
                        nod_up = true;
                        nod_return_pitch = 2.0f;
                        nod_return_at_ms = now + std::min<std::uint32_t>(half_beat_ms, 165u);
                    }
                    drum_bounce_until_ms = now + 240u;
                    emit_drum_hand(0, std::clamp(vel * 0.85f, 0.35f, 1.0f));
                    mouth_level = std::max(mouth_level, 0.50f * vel);
                    led_flash = std::clamp((0.68f + 0.30f * vel) * sp.led_scale, 0.48f, 1.0f);
                    led_flash_color = next_vivid_color();
                } else if (p.part_id == BEAT_PART_CHORD) {
                    // Chord synth hit -> expressive wide yaw sway + upward lift (+13..+21 deg)
                    if (!scratch_active && (woke_now || (now - last_pad_servo_ms >= 75u))) {
                        sway_dir = -sway_dir;
                        const float pitch = std::clamp((13.0f + 8.0f * vel) * sp.servo_scale, 10.0f, 28.0f);
                        apply_servo(sway_dir * (14.0f + 8.0f * vel) * sp.servo_scale, pitch, 130);
                        last_pad_servo_ms = now;
                        nod_up = true;
                        nod_return_pitch = 4.0f;
                        nod_return_at_ms = now + std::min<std::uint32_t>(half_beat_ms, 190u);
                    }
                    hand_side_toggle = -hand_side_toggle;
                    drum_bounce_until_ms = now + 260u;
                    emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel * 0.85f);
                    emit_sparkles(now, 1u, false);
                    mouth_level = std::max(mouth_level, 0.58f * vel);
                    led_flash = std::clamp((0.68f + 0.30f * vel) * sp.led_scale, 0.48f, 1.0f);
                    led_flash_color = next_vivid_color();
                } else if (p.part_id == BEAT_PART_MELODY) {
                    // Melody synth hit -> note-tracked upward look (+10..+26 deg) + nimble Yaw sway
                    if (!scratch_active && (woke_now || (now - last_pad_servo_ms >= 75u))) {
                        sway_dir = -sway_dir;
                        const float note_up = 10.0f + std::clamp((static_cast<int>(p.note_number) - 48) * 0.45f, 0.0f, 16.0f);
                        apply_servo(sway_dir * (10.0f + 6.0f * vel) * sp.servo_scale,
                                    std::clamp(note_up * sp.servo_scale, 8.0f, 32.0f), 120);
                        last_pad_servo_ms = now;
                        nod_up = true;
                        nod_return_pitch = 4.0f;
                        nod_return_at_ms = now + 180u;
                    }
                    hand_side_toggle = -hand_side_toggle;
                    drum_bounce_until_ms = now + 220u;
                    emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel * 0.75f);
                    mouth_level = std::max(mouth_level, 0.75f * vel);
                    led_flash = std::clamp((0.65f + 0.30f * vel) * sp.led_scale, 0.45f, 1.0f);
                    led_flash_color = next_vivid_color();
                } else if (p.part_id == BEAT_PART_DRUM_OTHER) {
                    // Crash / Ride (pads 9, 10) vs Toms (pads 4..6)
                    if (p.note_number == 9 || p.note_number == 10) {
                        if (!scratch_active) {
                            apply_servo(0.0f, 36.0f, 135);
                            last_pad_servo_ms = now;
                            nod_up = true;
                            nod_return_pitch = 4.0f;
                            nod_return_at_ms = now + 320u;
                        }
                        shout_until_ms = std::max(shout_until_ms, now + 520u);
                        trigger_banzai(now, 580u);
                        led_flash = 1.0f;
                        led_rainbow_burst = true;
                        led_rainbow_until_ms = now + 500u;
                        emit_sparkles(now, 3u, /*force=*/true);
                    } else if (woke_now || (now - last_pad_servo_ms >= 70u)) {
                        if (!scratch_active) {
                            sway_dir = -sway_dir;
                            apply_servo(sway_dir * 14.0f * sp.servo_scale,
                                        std::clamp(16.0f * sp.servo_scale, 10.0f, 26.0f), 115);
                            last_pad_servo_ms = now;
                            nod_up = true;
                            nod_return_pitch = 3.0f;
                            nod_return_at_ms = now + 160u;
                        }
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = now + 240u;
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel);
                        led_flash = std::clamp(0.75f * sp.led_scale, 0.50f, 1.0f);
                        led_flash_color = next_vivid_color();
                    }
                } else {
                    // General Sampler Pad hit
                    if (!scratch_active && (woke_now || (now - last_pad_servo_ms >= 75u))) {
                        sway_dir = -sway_dir;
                        const float pitch = std::clamp((14.0f + 8.0f * vel) * sp.servo_scale, 12.0f, 28.0f);
                        apply_servo(sway_dir * 12.0f * sp.servo_scale, pitch, 120);
                        last_pad_servo_ms = now;
                        nod_up = true;
                        nod_return_pitch = 2.0f;
                        nod_return_at_ms = now + 155u;
                    }
                    hand_side_toggle = -hand_side_toggle;
                    drum_bounce_until_ms = now + 240u;
                    emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel);
                    mouth_level = std::max(mouth_level, 0.65f * vel);
                    led_flash = std::clamp((0.72f * vel) * sp.led_scale, 0.45f, 1.0f);
                    led_flash_color = next_vivid_color();
                }
                break;
            }

            case BEAT_EVENT_TICK: {
                sync_section_from_flags(p.flags);
                const auto sp = section_profile(current_section, multi_section_seen);
                if (BEAT_KEY_MOOD_IS_VALID(p.velocity)) {
                    key_valid = true;
                    is_minor = BEAT_KEY_MOOD_IS_MINOR(p.velocity);
                    musical_key = BEAT_KEY_MOOD_KEY(p.velocity);
                }
                const bool playing = (p.flags & BEAT_FLAG_PLAYING) != 0;
                if (playing) {
                    last_active_ms = now;
                    wake_from_idle_if_needed(now);
                    const bool downbeat = (p.note_number == 0);
                    // Lively BPM-locked upward figure-8 bounce if no scratch / recent pad hit
                    if (!scratch_active && (now - last_pad_servo_ms >= 140u) && (now - last_onset_ms >= 140u)) {
                        sway_dir = -sway_dir;
                        const float pitch = std::clamp((downbeat ? 20.0f : 14.0f) * sp.servo_scale, 10.0f, 30.0f);
                        apply_servo(sway_dir * (downbeat ? 14.0f : 9.0f) * sp.servo_scale,
                                    pitch,
                                    std::min<std::uint16_t>(half_beat_ms, 180));
                        nod_up = true;
                        nod_return_pitch = 2.0f;
                        nod_return_at_ms = now + std::min<std::uint32_t>(half_beat_ms, 180u);
                        if (downbeat) {
                            if (multi_section_seen && current_section == 3u) {
                                // S4 Drop climax: vivid rainbow downbeat burst + occasional Banzai look-up!
                                led_flash = 1.0f;
                                led_rainbow_burst = true;
                                led_rainbow_until_ms = std::max(led_rainbow_until_ms, now + 280u);
                                emit_sparkles(now, 2u, false);
                                if (now >= shout_until_ms && (now - last_s4_banzai_ms) >= 1800u) {
                                    last_s4_banzai_ms = now;
                                    apply_servo(0.0f, 38.0f, 140);
                                    nod_return_pitch = 4.0f;
                                    nod_return_at_ms = now + 300u;
                                    trigger_banzai(now, 440u);
                                }
                            } else {
                                led_flash = std::max(led_flash, std::clamp(0.60f * sp.led_scale, 0.35f, 1.0f));
                                led_flash_color = next_vivid_color();
                            }
                        }
                    }
                }
                break;
            }

            case BEAT_EVENT_STOP: {
                beat_env = parts_env = music_env = 0.0f;
                mouth_level = 0.0f;
                nod_up = false;
                shout_until_ms = 0;
                banzai_until_ms = 0;
                drum_bounce_until_ms = 0;
                scratch_active = false;
                scratch_until_ms = 0;
                speed_fx_active = false;
                speed_fx_val = 128u;
                speed_fx_until_ms = 0;
                last_speed_dir = 0;
                gater_until_ms = 0;
                set_gater_override(false, 0u);
                led_flash = 0.0f;
                led_rainbow_burst = false;
                is_idle = true;
                apply_servo(0.0f, 0.0f, 320);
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

                        // Rapid DJ left-right Yaw head-shake with energetic +12 deg upward tilt
                        const float yaw = static_cast<float>(dir) * (16.0f + 10.0f * intensity);
                        apply_servo(yaw, 12.0f, kMinSafeServoMs);
                        last_pad_servo_ms = now;
                        nod_up = false;

                        // Energetic alternating DJ turntable hand chop + sparkles + vivid LED flash
                        drum_bounce_until_ms = now + 300u;
                        emit_drum_hand(dir, intensity);
                        led_flash = 0.92f;
                        led_flash_color = next_vivid_color();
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
                        apply_servo(0.0f, 0.0f, 180);
                        ESP_LOGI(kTag, "[SC:ACT_FX] scratch end");
                    }
                } else if (p.part_id == BEAT_FX_GATER) {
                    const bool active = (p.note_number != 0);
                    set_gater_override(active, p.velocity);
                    if (active) {
                        gater_until_ms = now + 10000u;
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
                    // Step 2: Master turntable speed/pitch choreography
                    const bool active = (p.note_number != 0);
                    if (active) {
                        speed_fx_active = true;
                        speed_fx_val = p.velocity;
                        speed_fx_until_ms = now + 4000u;
                        last_active_ms = now;
                        is_idle = false;
                        const std::int8_t sdir =
                            (p.velocity > 134u) ? 1 : (p.velocity < 122u) ? -1 : 0;
                        if (sdir != 0 && (sdir != last_speed_dir || now >= speed_bubble_cooldown_ms)) {
                            last_speed_dir = sdir;
                            speed_bubble_cooldown_ms = now + 1100u;
                            g_state->set_balloon_text(sdir > 0 ? "SPEED UP!" : "SLOW...", /*hold_ms=*/850);
                            ESP_LOGI(kTag, "[SC:ACT_FX] %s val=%u bpm=%.1f",
                                     sdir > 0 ? "SPEED UP!" : "SLOW...",
                                     static_cast<unsigned>(p.velocity), bpm);
                        }
                    } else {
                        if (speed_fx_active) {
                            ESP_LOGI(kTag, "[SC:ACT_FX] speed end -> 100%%");
                        }
                        speed_fx_active = false;
                        speed_fx_val = 128u;
                        speed_fx_until_ms = 0;
                        last_speed_dir = 0;
                    }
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
                        if (!scratch_active) {
                            apply_servo(0.0f, 44.0f, 145);
                            last_pad_servo_ms = now;
                            nod_up = true;
                            nod_return_pitch = 4.0f;
                            nod_return_at_ms = now + 380u;
                        }
                        trigger_banzai(now, 740u);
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

        // Auto-expire scratch / speed / gater safety timeouts if a release packet was ever lost
        if (scratch_active && now >= scratch_until_ms) {
            scratch_active = false;
            apply_servo(0.0f, 0.0f, 180);
        }
        if (speed_fx_active && speed_fx_until_ms != 0 && now >= speed_fx_until_ms) {
            speed_fx_active = false;
            speed_fx_val = 128u;
            speed_fx_until_ms = 0;
            last_speed_dir = 0;
        }
        if (g_gater_override.load(std::memory_order_relaxed) && gater_until_ms != 0 && now >= gater_until_ms) {
            set_gater_override(false, 0u);
            gater_until_ms = 0;
            last_gater_strobe_on = false;
        }

        // Step 2: Continuous Speed Up / Slow Down turntable choreography (upward Pitch range)
        const bool speed_up = speed_fx_active && (speed_fx_val > 134u);
        const bool speed_down = speed_fx_active && (speed_fx_val < 122u);
        if (speed_up && !scratch_active) {
            if ((now - last_speed_motion_ms) >= 155u) {
                last_speed_motion_ms = now;
                speed_nod_phase = !speed_nod_phase;
                sway_dir = -sway_dir;
                apply_servo(sway_dir * 15.0f, speed_nod_phase ? 30.0f : 22.0f, kMinSafeServoMs);
                last_pad_servo_ms = now;
                nod_up = false;
                hand_side_toggle = -hand_side_toggle;
                drum_bounce_until_ms = now + 200u;
                emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), 0.85f);
                emit_sparkles(now, 2u, false);
            }
        } else if (speed_down && !scratch_active) {
            if ((now - last_speed_motion_ms) >= 420u) {
                last_speed_motion_ms = now;
                speed_nod_phase = !speed_nod_phase;
                sway_dir = -sway_dir;
                apply_servo(sway_dir * 11.0f, speed_nod_phase ? 4.0f : 1.0f, 360);
                last_pad_servo_ms = now;
                nod_up = false;
            }
        }

        // Smooth settle back toward base (0..+4 deg) after an upward beat bounce / look-up
        if (!is_idle && !scratch_active && nod_up && now >= nod_return_at_ms) {
            nod_up = false;
            apply_servo(cmd_yaw, nod_return_pitch, 135);
        }

        // Graceful idle return when audio stops for > 1.8 s (regardless of section)
        if (!is_idle && !scratch_active && !speed_fx_active && !g_gater_override.load(std::memory_order_relaxed) &&
            last_active_ms != 0 && (now - last_active_ms) > 1800u) {
            is_idle = true;
            beat_env = parts_env = music_env = 0.0f;
            led_flash = 0.0f;
            led_rainbow_burst = false;
            apply_servo(0.0f, 0.0f, 380);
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
        const float hand_energy = std::clamp(
            (speed_up ? std::max(raw_hand_energy, 0.90f)
             : speed_down ? std::max(raw_hand_energy * 0.55f, 0.35f)
                          : raw_hand_energy) * cur_sp.hand_scale,
            0.0f, 1.0f);
        g_state->face.hand_mode.store(static_cast<std::uint8_t>(hand_mode), std::memory_order_relaxed);
        g_state->face.hand_energy.store(hand_energy, std::memory_order_relaxed);
        g_state->face.beat_bpm.store(speed_down ? std::max(45.0f, bpm * 0.70f) : bpm,
                                     std::memory_order_relaxed);

        // Keep Neutral as the main expression during normal playback, beats, and regular drum/pad
        // hits (reserving Happy/Surprised 50/50 for Banzai: Voice shouts, Crash hits, and S4 Drop).
        if (!is_idle && now >= shout_until_ms && now >= banzai_until_ms) {
            g_state->face.expression.store(static_cast<int>(avatar::Expression::Neutral),
                                           std::memory_order_relaxed);
        }

        // --- Switchable LED Reaction Controller (+ Phase 2 Gater strobe override) ---
        // Stay completely OFF (0,0,0) when idle/silent; light up ONLY in sync with
        // real sound, beats, pad hits, or active FX, decaying cleanly back to OFF when quiet.
        led_flash *= 0.82f; // Smooth ~200ms decay at 50 Hz
        if (led_flash < 0.03f) led_flash = 0.0f;
        if (led_rainbow_burst && now >= led_rainbow_until_ms) {
            led_rainbow_burst = false;
        }

        const float audio_env = std::max({beat_env, parts_env, music_env});
        const std::uint32_t mood_rgb = mood_base_color(key_valid, is_minor, musical_key);
        if (g_gater_override.load(std::memory_order_relaxed)) {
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
                    hand_side_toggle = -hand_side_toggle;
                    drum_bounce_until_ms = now + 120u;
                    emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), 0.45f);
                    apply_servo(cmd_yaw * 0.7f, (hand_side_toggle > 0) ? 16.0f : 6.0f, kMinSafeServoMs);
                    last_pad_servo_ms = now;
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
            g_state->led.brightness.store(strobe_on ? kLedMaxGater : 0u, std::memory_order_relaxed);
        } else if (speed_up) {
            // Step 2 SPEED UP!: power-safe bright cyan/yellow/rainbow shimmer (<= 80/255)
            g_state->led.mode.store(kLedGradient, std::memory_order_relaxed);
            g_state->led.gradient_period_ds.store(6, std::memory_order_relaxed);
            g_state->led.brightness.store(kLedMaxSpeedUp, std::memory_order_relaxed);
        } else if (speed_down) {
            // Step 2 SLOW...: power-safe deep purple/blue slow pulse (<= 68/255)
            const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(now) * 0.0045f);
            const std::uint8_t br = static_cast<std::uint8_t>(
                std::clamp<float>(pulse * static_cast<float>(kLedMaxSpeedDn), 24.0f, static_cast<float>(kLedMaxSpeedDn)));
            const std::uint32_t col = ((now / 700u) & 1u) ? 0x005818FFu : 0x001840FFu;
            g_state->led.mode.store(kLedSolid, std::memory_order_relaxed);
            g_state->led.color.store(col, std::memory_order_relaxed);
            g_state->led.brightness.store(br, std::memory_order_relaxed);
        } else {
            const auto lmode = current_led_mode();
            switch (lmode) {
            case LedReactionMode::KickPulse:
            default: {
                if (led_rainbow_burst) {
                    g_state->led.mode.store(kLedGradient, std::memory_order_relaxed);
                    g_state->led.gradient_period_ds.store(8, std::memory_order_relaxed);
                    g_state->led.brightness.store(kLedMaxHit, std::memory_order_relaxed);
                } else if (led_flash >= 0.03f) {
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(led_flash * static_cast<float>(kLedMaxHit), 0.0f, static_cast<float>(kLedMaxHit)));
                    g_state->led.mode.store(kLedSolid, std::memory_order_relaxed);
                    g_state->led.color.store(led_flash_color, std::memory_order_relaxed);
                    g_state->led.brightness.store(br, std::memory_order_relaxed);
                } else {
                    g_state->led.mode.store(kLedOff, std::memory_order_relaxed);
                    g_state->led.color.store(0u, std::memory_order_relaxed);
                    g_state->led.brightness.store(0u, std::memory_order_relaxed);
                }
                break;
            }
            case LedReactionMode::MoodGlow: {
                const float level = std::max(audio_env, led_flash * 0.85f) * cur_sp.led_scale;
                if (led_rainbow_burst) {
                    g_state->led.mode.store(kLedGradient, std::memory_order_relaxed);
                    g_state->led.gradient_period_ds.store(8, std::memory_order_relaxed);
                    g_state->led.brightness.store(kLedMaxHit, std::memory_order_relaxed);
                } else if (level >= 0.03f) {
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(level * static_cast<float>(kLedMaxMood), 0.0f, static_cast<float>(kLedMaxMood)));
                    g_state->led.mode.store(kLedSolid, std::memory_order_relaxed);
                    g_state->led.color.store(mood_rgb, std::memory_order_relaxed);
                    g_state->led.brightness.store(br, std::memory_order_relaxed);
                } else {
                    g_state->led.mode.store(kLedOff, std::memory_order_relaxed);
                    g_state->led.color.store(0u, std::memory_order_relaxed);
                    g_state->led.brightness.store(0u, std::memory_order_relaxed);
                }
                break;
            }
            case LedReactionMode::Rainbow: {
                const float level = std::max(audio_env, led_flash) * cur_sp.led_scale;
                if (level >= 0.03f || led_rainbow_burst) {
                    const float eff = led_rainbow_burst ? std::max(level, 0.90f) : level;
                    // Faster rainbow rotation at higher BPM / beat hits
                    const float base_ds = std::clamp<float>(4800.0f / bpm, 12.0f, 60.0f);
                    const std::uint8_t period_ds = static_cast<std::uint8_t>(
                        std::clamp<float>(base_ds * (1.0f - 0.55f * std::min(eff, 1.0f)), 6.0f, 60.0f));
                    const std::uint8_t max_br = led_rainbow_burst ? kLedMaxHit : kLedMaxMood;
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(eff * static_cast<float>(max_br), 0.0f, static_cast<float>(max_br)));
                    g_state->led.mode.store(kLedGradient, std::memory_order_relaxed);
                    g_state->led.gradient_period_ds.store(period_ds, std::memory_order_relaxed);
                    g_state->led.brightness.store(br, std::memory_order_relaxed);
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
                     "[SC:ACT_SERVO] rx=%lu bpm=%.1f sec=S%u yaw=%.1f pitch=%.1f mouth=%.2f env(b=%.2f p=%.2f m=%.2f) led=%s fx(scr=%d gate=%d spd=%u)",
                     static_cast<unsigned long>(rx_count), bpm,
                     static_cast<unsigned>(current_section + 1u),
                     cmd_yaw, cmd_pitch, mouth_level,
                     beat_env, parts_env, music_env,
                     led_mode_label(current_led_mode()),
                     static_cast<int>(scratch_active),
                     static_cast<int>(g_gater_override.load(std::memory_order_relaxed)),
                     static_cast<unsigned>(speed_fx_active ? speed_fx_val : 128u));
        }

        vTaskDelayUntil(&last_wake, kTickPeriod);
    }
}

void load_face_prefs_nvs()
{
    std::uint8_t style = 0;
    bool hands = true;
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) == ESP_OK) {
        std::uint8_t v = 0;
        if (nvs_get_u8(h, kNvsKeyFaceStyle, &v) == ESP_OK &&
            v < static_cast<std::uint8_t>(avatar::FaceStyle::Count)) {
            style = v;
        }
        std::uint8_t he = 1;
        if (nvs_get_u8(h, kNvsKeyHandsEn, &he) == ESP_OK) {
            hands = (he != 0);
        }
        nvs_close(h);
    }
    if (g_state) {
        g_state->face.face_style.store(style, std::memory_order_relaxed);
        g_state->face.hands_enabled.store(hands, std::memory_order_relaxed);
    }
    ESP_LOGI(kTag, "[SC:FACE] loaded NVS face_style=%u (%s) hands_enabled=%u",
             static_cast<unsigned>(style),
             avatar::face_style_label(static_cast<avatar::FaceStyle>(style)),
             hands ? 1u : 0u);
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

}  // namespace stackchan::app::beat_dance
