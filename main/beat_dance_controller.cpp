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
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

namespace stackchan::app::beat_dance {

namespace {

constexpr const char* kTag = "beat-dance";
constexpr TickType_t kTickPeriod = pdMS_TO_TICKS(20); // 50 Hz (matches servo_task)

// Led modes matching main/led_task.cpp
constexpr std::uint8_t kLedOff      = 0;
constexpr std::uint8_t kLedSolid    = 1;
constexpr std::uint8_t kLedGradient = 3;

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

void beat_dance_task(void*)
{
    float bpm = 120.0f;
    bool key_valid = false;
    bool is_minor = false;
    std::uint8_t musical_key = 0;

    float beat_env = 0.0f;
    float parts_env = 0.0f;
    float music_env = 0.0f;
    float beat_avg = 0.0f;

    float mouth_level = 0.0f;
    float led_flash = 0.0f;
    std::uint32_t led_flash_color = 0x00FFFFFFu;
    bool led_rainbow_burst = false;
    std::uint32_t led_rainbow_until_ms = 0;

    float cmd_yaw = 0.0f;
    float cmd_pitch = 0.0f;
    std::uint16_t cmd_move_ms = 220;

    int sway_dir = 1;
    bool nod_down = false;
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

    auto trigger_banzai = [&](std::uint32_t ts, std::uint32_t duration_ms) {
        banzai_until_ms = ts + duration_ms;
        g_state->face.hand_mode.store(static_cast<std::uint8_t>(avatar::HandMode::Banzai),
                                      std::memory_order_relaxed);
        g_state->face.hand_trigger_seq.fetch_add(1u, std::memory_order_release);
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
        cmd_move_ms = std::clamp<std::uint16_t>(move_ms, 80, 500);
        g_state->servo.target_yaw_deg.store(cmd_yaw, std::memory_order_relaxed);
        g_state->servo.target_pitch_deg.store(cmd_pitch, std::memory_order_relaxed);
        g_state->servo.move_time_ms.store(cmd_move_ms, std::memory_order_relaxed);
        g_state->servo.speed_override.store(0, std::memory_order_relaxed);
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
                    is_idle = false;
                }

                // Adaptive rising-edge onset detector for zero-config Audio Beat & Music dancing (#1)
                const float energy = std::max(b, m * 0.85f);
                const bool strong_onset = (energy > 0.18f) &&
                                          (energy > beat_avg + 0.10f) &&
                                          (now - last_onset_ms >= 150u);
                beat_avg = beat_avg * 0.82f + energy * 0.18f;

                if (strong_onset) {
                    last_onset_ms = now;
                    const float intensity = std::clamp(energy * 1.15f + duck * 0.3f, 0.35f, 1.0f);
                    // Only drive envelope bounce if no drum pad hit just fired within 90ms
                    if (now - last_pad_servo_ms >= 90u) {
                        sway_dir = -sway_dir;
                        const float yaw = sway_dir * (8.0f + 10.0f * intensity);
                        const float pitch = -(7.0f + 8.0f * intensity);
                        apply_servo(yaw, pitch, std::min<std::uint16_t>(half_beat_ms, 150));
                        nod_down = true;
                        nod_return_at_ms = now + std::min<std::uint32_t>(half_beat_ms, 160u);
                    }
                    if (intensity > led_flash) {
                        led_flash = intensity;
                        led_flash_color = (b >= m) ? 0x00FFFFFFu : mood_base_color(key_valid, is_minor, musical_key);
                    }
                    if (intensity > 0.55f) {
                        emit_sparkles(now, (intensity > 0.80f) ? 2u : 1u, false);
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
                last_active_ms = now;
                is_idle = false;
                const float vel = std::clamp(p.velocity / 127.0f, 0.25f, 1.0f);

                if (p.part_id == BEAT_PART_VOICE_SHOT) {
                    // Voice one-shot shout (#2): Surprised/excited face + Banzai hands + manga bubble + sparkles!
                    const char* shout = voice_shout_text(p.note_number);
                    if (shout) {
                        g_state->set_balloon_text(shout, /*hold_ms=*/950);
                        ESP_LOGI(kTag, "[SC:ACT_AVATAR] shout=\"%s\" voice_id=%u (BANZAI!)",
                                 shout, static_cast<unsigned>(p.note_number));
                    }
                    mouth_level = 1.0f;
                    shout_until_ms = now + 720u;
                    trigger_banzai(now, 780u);
                    g_state->face.expression.store(static_cast<int>(avatar::Expression::Surprised),
                                                   std::memory_order_relaxed);
                    apply_servo(0.0f, 10.0f, 110);
                    last_pad_servo_ms = now;
                    nod_down = true;
                    nod_return_at_ms = now + 260u;
                    led_flash = 1.0f;
                    led_rainbow_burst = true;
                    led_rainbow_until_ms = now + 450u;
                    emit_sparkles(now, 3u, /*force=*/true);
                } else if (p.part_id == BEAT_PART_DRUM_KICK) {
                    // Kick: punchy downward pitch nod + both-hand bounce + white LED pulse
                    if (now - last_pad_servo_ms >= 65u) {
                        const float pitch = -(10.0f + 8.0f * vel);
                        apply_servo(cmd_yaw * 0.6f, pitch, 110);
                        last_pad_servo_ms = now;
                        nod_down = true;
                        nod_return_at_ms = now + std::min<std::uint32_t>(half_beat_ms, 155u);
                    }
                    drum_bounce_until_ms = now + 260u;
                    emit_drum_hand(0, vel);
                    emit_sparkles(now, 1u, false);
                    led_flash = std::max(led_flash, 0.65f + 0.35f * vel);
                    led_flash_color = 0x00FFFFFFu;
                    ESP_LOGI(kTag, "[SC:ACT_SERVO] kick vel=%u pitch=%.1f",
                             static_cast<unsigned>(p.velocity), cmd_pitch);
                } else if (p.part_id == BEAT_PART_DRUM_SNARE) {
                    // Snare / Clap / Rim: crisp alternating Yaw snap + alternating hand bounce + amber flash
                    if (now - last_pad_servo_ms >= 65u) {
                        sway_dir = -sway_dir;
                        const float yaw = sway_dir * (12.0f + 10.0f * vel);
                        apply_servo(yaw, 4.0f * vel, 120);
                        last_pad_servo_ms = now;
                        nod_down = false;
                    }
                    hand_side_toggle = -hand_side_toggle;
                    drum_bounce_until_ms = now + 260u;
                    emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel);
                    emit_sparkles(now, 2u, false);
                    led_flash = std::max(led_flash, 0.55f + 0.35f * vel);
                    led_flash_color = 0x00FF8818u;
                } else if (p.part_id == BEAT_PART_DRUM_HIHAT) {
                    // Hi-hat / Shaker: subtle upward micro-bounce + quick alternating hand tap + cyan twinkle
                    if (now - last_pad_servo_ms >= 90u) {
                        apply_servo(cmd_yaw, 5.0f * vel, 95);
                        last_pad_servo_ms = now;
                    }
                    hand_side_toggle = -hand_side_toggle;
                    drum_bounce_until_ms = now + 180u;
                    emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel * 0.55f);
                    if (led_flash < 0.45f) {
                        led_flash = 0.45f;
                        led_flash_color = 0x0020E8FFu;
                    }
                } else if (p.part_id == BEAT_PART_DRUM_OTHER) {
                    // Crash / Ride (pads 9, 10) vs Toms (pads 4..6)
                    if (p.note_number == 9 || p.note_number == 10) {
                        apply_servo(0.0f, 13.0f, 130);
                        last_pad_servo_ms = now;
                        nod_down = true;
                        nod_return_at_ms = now + 240u;
                        shout_until_ms = std::max(shout_until_ms, now + 520u);
                        trigger_banzai(now, 580u);
                        g_state->face.expression.store(static_cast<int>(avatar::Expression::Surprised),
                                                       std::memory_order_relaxed);
                        led_flash = 1.0f;
                        led_rainbow_burst = true;
                        led_rainbow_until_ms = now + 500u;
                        emit_sparkles(now, 3u, /*force=*/true);
                    } else if (now - last_pad_servo_ms >= 70u) {
                        sway_dir = -sway_dir;
                        apply_servo(sway_dir * 14.0f, -6.0f, 115);
                        last_pad_servo_ms = now;
                        hand_side_toggle = -hand_side_toggle;
                        drum_bounce_until_ms = now + 240u;
                        emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel);
                        led_flash = std::max(led_flash, 0.65f);
                        led_flash_color = 0x00FF40C0u;
                    }
                } else {
                    // General Sampler Pad hit
                    if (now - last_pad_servo_ms >= 75u) {
                        sway_dir = -sway_dir;
                        apply_servo(sway_dir * 11.0f, -8.0f * vel, 120);
                        last_pad_servo_ms = now;
                        nod_down = true;
                        nod_return_at_ms = now + 150u;
                    }
                    hand_side_toggle = -hand_side_toggle;
                    drum_bounce_until_ms = now + 240u;
                    emit_drum_hand(static_cast<std::int8_t>(hand_side_toggle), vel);
                    mouth_level = std::max(mouth_level, 0.65f * vel);
                    led_flash = std::max(led_flash, 0.70f * vel);
                    led_flash_color = mood_base_color(key_valid, is_minor, musical_key);
                }
                break;
            }

            case BEAT_EVENT_TICK: {
                if (BEAT_KEY_MOOD_IS_VALID(p.velocity)) {
                    key_valid = true;
                    is_minor = BEAT_KEY_MOOD_IS_MINOR(p.velocity);
                    musical_key = BEAT_KEY_MOOD_KEY(p.velocity);
                }
                const bool playing = (p.flags & BEAT_FLAG_PLAYING) != 0;
                if (playing) {
                    last_active_ms = now;
                    is_idle = false;
                    // Gentle BPM-locked beat bounce if no recent pad hit
                    if (now - last_pad_servo_ms >= 140u && now - last_onset_ms >= 140u) {
                        const bool downbeat = (p.note_number == 0);
                        sway_dir = -sway_dir;
                        apply_servo(sway_dir * (downbeat ? 14.0f : 9.0f),
                                    downbeat ? -10.0f : -5.0f,
                                    std::min<std::uint16_t>(half_beat_ms, 180));
                        nod_down = true;
                        nod_return_at_ms = now + std::min<std::uint32_t>(half_beat_ms, 180u);
                        if (downbeat && led_flash < 0.55f) {
                            led_flash = 0.55f;
                            led_flash_color = mood_base_color(key_valid, is_minor, musical_key);
                        }
                    }
                }
                break;
            }

            case BEAT_EVENT_STOP: {
                beat_env = parts_env = music_env = 0.0f;
                mouth_level = 0.0f;
                nod_down = false;
                shout_until_ms = 0;
                banzai_until_ms = 0;
                drum_bounce_until_ms = 0;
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
                // Phase 2 hook ready: Gater strobe override
                if (p.part_id == BEAT_FX_GATER) {
                    set_gater_override(p.note_number != 0, p.velocity);
                }
                break;
            }

            default:
                break;
            }
        }

        // Spring-back rebound from downward nod so the head visibly bounces on the beat
        if (!is_idle && nod_down && now >= nod_return_at_ms) {
            nod_down = false;
            apply_servo(cmd_yaw, 5.0f, 130);
        }

        // Graceful idle return when audio stops for > 1.8 s
        if (!is_idle && last_active_ms != 0 && (now - last_active_ms) > 1800u) {
            is_idle = true;
            beat_env = parts_env = music_env = 0.0f;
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

        // Publish cartoon hand animation mode, BPM, and energy for render_task (30fps)
        avatar::HandMode hand_mode = avatar::HandMode::Idle;
        if (now < banzai_until_ms) {
            hand_mode = avatar::HandMode::Banzai;
        } else if (now < drum_bounce_until_ms) {
            hand_mode = avatar::HandMode::DrumBounce;
        } else if (!is_idle) {
            hand_mode = avatar::HandMode::Swing;
        }
        const float hand_energy = is_idle ? 0.0f : std::max({beat_env, parts_env, music_env, led_flash * 0.6f});
        g_state->face.hand_mode.store(static_cast<std::uint8_t>(hand_mode), std::memory_order_relaxed);
        g_state->face.hand_energy.store(std::clamp(hand_energy, 0.0f, 1.0f), std::memory_order_relaxed);
        g_state->face.beat_bpm.store(bpm, std::memory_order_relaxed);

        // Keep Neutral as the main expression during normal playback, beats, and regular drum/pad
        // hits (reserving Surprised for Voice one-shot shouts & Crash hits; key mood still drives
        // the LED color palette).
        if (!is_idle && now >= shout_until_ms) {
            g_state->face.expression.store(static_cast<int>(avatar::Expression::Neutral),
                                           std::memory_order_relaxed);
        }

        // --- Switchable LED Reaction Controller (+ Phase 2 Gater override) ---
        // Stay completely OFF (0,0,0) when idle/silent; light up ONLY in sync with
        // real sound, beats, or pad hits, decaying cleanly back to OFF when quiet.
        led_flash *= 0.82f; // Smooth ~200ms decay at 50 Hz
        if (led_flash < 0.03f) led_flash = 0.0f;
        if (led_rainbow_burst && now >= led_rainbow_until_ms) {
            led_rainbow_burst = false;
        }

        const float audio_env = std::max({beat_env, parts_env, music_env});
        const std::uint32_t mood_rgb = mood_base_color(key_valid, is_minor, musical_key);
        if (g_gater_override.load(std::memory_order_relaxed)) {
            // Phase 2 Gater strobe override hook
            const bool on = ((now / 60u) & 1u) == 0;
            g_state->led.mode.store(on ? kLedSolid : kLedOff, std::memory_order_relaxed);
            g_state->led.color.store(on ? 0x0040FF80u : 0u, std::memory_order_relaxed);
            g_state->led.brightness.store(on ? 220 : 0, std::memory_order_relaxed);
        } else {
            const auto lmode = current_led_mode();
            switch (lmode) {
            case LedReactionMode::KickPulse:
            default: {
                if (led_rainbow_burst) {
                    g_state->led.mode.store(kLedGradient, std::memory_order_relaxed);
                    g_state->led.gradient_period_ds.store(8, std::memory_order_relaxed);
                    g_state->led.brightness.store(190, std::memory_order_relaxed);
                } else if (led_flash >= 0.03f) {
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(led_flash * 235.0f, 0.0f, 235.0f));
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
                const float level = std::max(audio_env, led_flash * 0.85f);
                if (level >= 0.03f) {
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(level * 220.0f, 0.0f, 220.0f));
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
                const float level = std::max(audio_env, led_flash);
                if (level >= 0.03f) {
                    // Faster rainbow rotation at higher BPM / beat hits
                    const float base_ds = std::clamp<float>(4800.0f / bpm, 12.0f, 60.0f);
                    const std::uint8_t period_ds = static_cast<std::uint8_t>(
                        std::clamp<float>(base_ds * (1.0f - 0.55f * level), 6.0f, 60.0f));
                    const std::uint8_t br = static_cast<std::uint8_t>(
                        std::clamp<float>(level * 210.0f, 0.0f, 210.0f));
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
                     "[SC:ACT_SERVO] rx=%lu bpm=%.1f yaw=%.1f pitch=%.1f mouth=%.2f env(b=%.2f p=%.2f m=%.2f) led=%s mood=%s",
                     static_cast<unsigned long>(rx_count), bpm, cmd_yaw, cmd_pitch, mouth_level,
                     beat_env, parts_env, music_env,
                     led_mode_label(current_led_mode()),
                     key_valid ? (is_minor ? "minor" : "major") : "none");
        }

        vTaskDelayUntil(&last_wake, kTickPeriod);
    }
}

}  // namespace

void start(SharedState& state, const ServoLimits& limits)
{
    g_state = &state;
    g_limits = limits;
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

}  // namespace stackchan::app::beat_dance
