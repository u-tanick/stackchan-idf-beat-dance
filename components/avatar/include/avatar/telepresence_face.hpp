// SPDX-License-Identifier: BSL-1.0
// Native M5Canvas C++ Avatar Skin for Beat Dance Stack-chan:
//   - Telepresence-style 7 expressions (rounded pill mouth, Surprised oval + !!,
//     Happy heart + pink cheeks, Doubt ?, Sad, Angry, Sleepy)
//   - Animated white-outline cartoon hands (Idle / Swing / DrumBounce / Banzai)
//   - Manga-style upper-right pop-up speech bubble (auto-suppresses corner marks)
//   - Zero-heap 12-slot sparkle & music-note particle pool

#pragma once

#include <M5GFX.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include "avatar/expression.hpp"

namespace stackchan::avatar {

enum class HandMode : std::uint8_t {
    Idle       = 0,
    Swing      = 1,
    DrumBounce = 2,
    Banzai     = 3,
};

enum class FaceStyle : std::uint8_t {
    Classic    = 0,
    Sunglasses = 1,
    BBoyCap    = 2,
    Glasses    = 3,
    Ribbon     = 4,
    Headphones = 5,
    Ham        = 6,
    Crown      = 7,
    Mustache   = 8,
    Count      = 9,
};

inline const char* face_style_label(FaceStyle style) noexcept
{
    switch (style) {
    case FaceStyle::Classic:    return "1/9 CLASSIC";
    case FaceStyle::Sunglasses: return "2/9 SUNGLASSES";
    case FaceStyle::BBoyCap:    return "3/9 B-BOY CAP";
    case FaceStyle::Glasses:    return "4/9 GLASSES";
    case FaceStyle::Ribbon:     return "5/9 RIBBON";
    case FaceStyle::Headphones: return "6/9 HEADPHONES";
    case FaceStyle::Ham:        return "7/9 CUTE HAM";
    case FaceStyle::Crown:      return "8/9 MINI CROWN";
    case FaceStyle::Mustache:   return "9/9 MUSTACHE";
    default:                    return "1/9 CLASSIC";
    }
}

struct FaceColorTheme {
    const char* label;
    std::uint8_t bg_r, bg_g, bg_b;
    std::uint8_t fg_r, fg_g, fg_b;
    bool is_light_bg;
};

constexpr std::uint8_t kFaceColorThemeCount = 8u;

inline const FaceColorTheme& face_color_theme(std::uint8_t idx) noexcept
{
    static constexpr FaceColorTheme kThemes[kFaceColorThemeCount] = {
        {"CLASSIC",   0,   0,   0, 255, 255, 255, false}, // 0: Black bg / White fg (default)
        {"WHITE",   248, 250, 252,  18,  24,  38, true }, // 1: White bg / Dark fg
        {"CYBER",    10,  18,  42,  34, 211, 238, false}, // 2: Cyber Navy / Neon Cyan
        {"ACID",      8,  20,  14,  56, 255, 104, false}, // 3: Acid Dark / Acid Green
        {"SAKURA",  255, 133, 179,  58,  12,  34, true }, // 4: Vivid Sakura Pink / Deep Berry
        {"RETRO",    24,  16,  10, 255, 192,  48, false}, // 5: Retro Dark / Amber Gold
        {"GREEN",   104, 220, 136,  11,  46,  23, true }, // 6: Fresh Mint Green / Deep Forest
        {"ORANGE",  255, 184,  48,  54,  28,   4, true }, // 7: Sunny Mango Orange / Deep Brown
    };
    return kThemes[(idx < kFaceColorThemeCount) ? idx : 0u];
}

struct TelepresenceFrameInput {
    std::uint32_t now_ms = 0;
    Expression expression = Expression::Neutral;
    FaceStyle face_style = FaceStyle::Classic;
    std::uint8_t face_color_idx = 0;
    bool hands_enabled = true;
    float mouth_open = 0.0f;
    float gaze_h = 0.0f;
    float gaze_v = 0.0f;

    HandMode hand_mode = HandMode::Idle;
    float hand_energy = 0.0f;
    float beat_bpm = 120.0f;
    std::uint32_t hand_trigger_seq = 0;

    std::uint32_t drum_hit_seq = 0;
    std::int8_t drum_hit_side = 0; // -1 = left, +1 = right, 0 = both
    float drum_hit_vel = 0.0f;

    std::uint32_t sparkle_burst_seq = 0;
    std::uint8_t sparkle_burst_level = 1; // 1..3
};

class TelepresenceFace {
public:
    void set_balloon_text(std::string_view text, std::uint32_t hold_ms, std::uint32_t now_ms);
    void clear_balloon() noexcept;
    bool is_balloon_done() const noexcept { return balloon_done_; }
    bool is_balloon_visible() const noexcept { return !balloon_text_.empty() && !balloon_done_; }

    void set_hud_toast(std::string_view text, std::uint32_t hold_ms, std::uint32_t now_ms);

    void render(M5Canvas& canvas, const TelepresenceFrameInput& in);

private:
    struct Particle {
        bool active = false;
        bool is_note = false; // false = 4-point sparkle, true = music note
        float x = 0.0f;
        float y = 0.0f;
        float vx = 0.0f;
        float vy = 0.0f;
        float base_size = 6.0f;
        std::uint32_t born_ms = 0;
        std::uint32_t life_ms = 700;
        std::uint8_t color_idx = 0;
    };

    std::uint32_t next_rand() noexcept;
    void spawn_particles(std::uint32_t now_ms, std::uint8_t level);
    void update_and_draw_particles(M5Canvas& canvas, std::uint32_t now_ms, float dt_s);
    void draw_face_accessory_back(M5Canvas& canvas, FaceStyle style, float breath, float energy,
                                  std::uint16_t fg, std::uint16_t bg);
    void draw_face_accessory_front(M5Canvas& canvas, FaceStyle style, Expression expr,
                                   int lx, int rx, int ey, int mx, int my,
                                   float mouth_open, float energy,
                                   std::uint16_t fg, std::uint16_t bg);
    void draw_cartoon_hand(M5Canvas& canvas, float cx, float cy, float angle_rad,
                           float scale, int dir_sign, std::uint16_t fg, std::uint16_t bg);
    void draw_manga_bubble(M5Canvas& canvas, std::uint32_t now_ms);
    void draw_hud_toast(M5Canvas& canvas, std::uint32_t now_ms);

    float smooth_mouth_ = 0.0f;
    float smooth_gaze_x_ = 0.0f;
    float smooth_gaze_y_ = 0.0f;

    // Smooth cartoon open-palm hand kinematics (screen-left & screen-right)
    float lh_x_ = 104.0f, lh_y_ = 212.0f, lh_ang_ = -0.26f;
    float rh_x_ = 216.0f, rh_y_ = 212.0f, rh_ang_ = +0.26f;
    float hand_scale_ = 1.0f;
    float lh_drum_pop_ = 0.0f;
    float rh_drum_pop_ = 0.0f;
    float swing_phase_ = 0.0f;

    std::uint32_t last_frame_ms_ = 0;
    std::uint32_t last_hand_trigger_seq_ = 0;
    std::uint32_t banzai_launch_ms_ = 0;
    bool banzai_launching_ = false;
    std::uint32_t last_drum_seq_ = 0;
    std::uint32_t last_sparkle_seq_ = 0;

    // Blink & idle micro-saccade state
    std::uint32_t next_blink_ms_ = 2600;
    std::uint32_t blink_start_ms_ = 0;
    bool blinking_ = false;
    std::uint32_t next_saccade_ms_ = 1800;
    float idle_gaze_x_ = 0.0f;
    float idle_gaze_y_ = 0.0f;
    std::uint32_t rng_state_ = 0x2468ACE1u;

    // Manga speech bubble state
    std::string balloon_text_;
    std::uint32_t balloon_start_ms_ = 0;
    std::uint32_t balloon_hold_ms_ = 0;
    bool balloon_done_ = true;

    // Bottom-centered brief ASCII HUD toast (face style / hands toggle)
    std::string hud_toast_text_;
    std::uint32_t hud_toast_start_ms_ = 0;
    std::uint32_t hud_toast_hold_ms_ = 0;
    bool hud_toast_done_ = true;

    // Zero-heap particle pool
    std::array<Particle, 12> particles_{};
};

}  // namespace stackchan::avatar
