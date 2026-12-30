// SPDX-FileCopyrightText: 2026 Kenta IDA <fuga@fugafuga.org>
// SPDX-License-Identifier: BSL-1.0

#include <config_service/task_stack.hpp>
#include "render_task.hpp"

#include <cmath>
#include <cstdio>
#include <string>

#include <esp_log.h>
#include <esp_psram.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "avatar/avatar.hpp"
#include "avatar/canvas.hpp"
#include "avatar/canvas_m5gfx.hpp"
#include "avatar/telepresence_face.hpp"
#include "beat_dance_controller.hpp"
#include "face_config.hpp"
#include "screens.hpp"

namespace stackchan::app {

namespace {

constexpr const char* kTag = "render";
constexpr TickType_t kPeriodTicks = pdMS_TO_TICKS(33);

using avatar::RichCanvas;

// Battery gauge overlay, composited into the frame just before present (same
// frame as the face — drawing after present flickers). `pct` is 0..100; values
// < 0 are filtered out by the caller. Wrapped in a group so the direct strategy
// composites it off-screen.
void draw_battery_gauge(RichCanvas& canvas, int pct)
{
    constexpr int x = 6, y = 6, w = 34, h = 16; // battery body
    constexpr int nub_w = 3, nub_h = 6;          // positive terminal nub
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    const std::uint16_t white = canvas.color565(235, 235, 235);
    const std::uint16_t black = canvas.color565(0, 0, 0);
    const std::uint16_t fill = pct >= 50 ? canvas.color565(80, 220, 120)
                              : (pct >= 20 ? canvas.color565(235, 200, 90)
                                           : canvas.color565(230, 110, 110));

    canvas.begin_group(x - 1, y - 1, w + nub_w + 44, h + 2);
    // Backing panel behind the icon + text so it stays legible over the face.
    canvas.fillRect(x - 1, y - 1, w + nub_w + 44, h + 2, black);
    // Body outline + terminal.
    canvas.drawRoundRect(x, y, w, h, 2, white);
    canvas.fillRect(x + w, y + (h - nub_h) / 2, nub_w, nub_h, white);
    // Charge fill proportional to percent.
    const int inner_w = w - 4;
    const int filled = (inner_w * pct + 50) / 100;
    if (filled > 0) {
        canvas.fillRect(x + 2, y + 2, filled, h - 4, fill);
    }
    // Percent text to the right of the icon.
    char label[8];
    std::snprintf(label, sizeof(label), "%d%%", pct);
    canvas.setTextDatum(lgfx::textdatum_t::middle_left);
    canvas.setTextColor(white, black);
    canvas.setTextSize(1);
    canvas.drawString(label, x + w + nub_w + 4, y + h / 2);
    canvas.end_group();
}

// One-touch mute badge: a struck-through speaker glyph shown whenever
// speaker_muted is set, so the user can tell at a glance why the device is
// silent. Drawn in the top-left corner — on touch boards the same corner is
// the tap zone (device_ui::handle_tap) that toggles the flag, so the badge
// doubles as the "tap here to unmute" affordance.
void draw_mute_badge(RichCanvas& canvas, int x, int y)
{
    constexpr int w = 34, h = 16;
    const std::uint16_t white = canvas.color565(235, 235, 235);
    const std::uint16_t black = canvas.color565(0, 0, 0);
    const std::uint16_t red = canvas.color565(230, 110, 110);

    canvas.begin_group(x - 1, y - 1, w + 2, h + 2);
    canvas.fillRoundRect(x - 1, y - 1, w + 2, h + 2, 3, black);
    canvas.drawRoundRect(x - 1, y - 1, w + 2, h + 2, 3, red);
    // Speaker glyph: driver box + cone.
    canvas.fillRect(x + 5, y + 5, 4, 6, white);
    canvas.fillTriangle(x + 9, y + 8, x + 16, y + 1, x + 16, y + 15, white);
    // Diagonal red bar across the glyph (two triangles — the Canvas
    // abstraction has no thick-line primitive).
    canvas.fillTriangle(x + 20, y + 1, x + 24, y + 1, x + 32, y + 15, red);
    canvas.fillTriangle(x + 20, y + 1, x + 28, y + 15, x + 32, y + 15, red);
    canvas.end_group();
}

// High-contrast Long-Press Settings overlay (320x240 CoreS3):
//   Top:    4-step LED Brightness slider (OFF=0 / LOW=6 / MID=24 / HIGH=88 of 255)
//   Middle: 6-theme Face Color picker (rounded swatches with mini-face bg+fg preview)
//   Bottom: Prominent [ OK ] button (persists both to NVS & closes overlay)
// Both rows are inset >=35 px from CoreS3 left/right bezels while touch hit-boxes span x=0..319.
void draw_led_brightness_overlay(RichCanvas& canvas, std::uint8_t pct, std::uint8_t face_color_idx)
{
    M5Canvas* sp = canvas.native_canvas();
    const std::uint8_t idx = beat_dance::led_brightness_step_index(pct);
    const std::uint8_t col_idx =
        (face_color_idx < avatar::kFaceColorThemeCount) ? face_color_idx : 0u;
    static constexpr int kStopX[4] = {54, 125, 195, 266};
    static constexpr const char* kStopLbl[4] = {"OFF", "LOW", "MID", "HIGH"};
    static constexpr std::uint8_t kStopPct[4] = {0u, 33u, 67u, 100u};
    constexpr int kTrackY = 58;
    constexpr int kTrackH = 10;

    const std::uint16_t bg_outer = canvas.color565(6, 10, 18);
    const std::uint16_t card_bg  = canvas.color565(17, 24, 39);
    const std::uint16_t divider  = canvas.color565(30, 41, 59);
    const std::uint16_t border_c = (idx == 0u) ? canvas.color565(100, 116, 139)
                                               : canvas.color565(34, 211, 238);
    const std::uint16_t accent_c = (idx == 0u) ? canvas.color565(148, 163, 184)
                                 : (idx == 3u) ? canvas.color565(56, 255, 104)
                                               : canvas.color565(34, 211, 238);
    const std::uint16_t track_bg = canvas.color565(30, 41, 59);
    const std::uint16_t track_bd = canvas.color565(71, 85, 105);
    const std::uint16_t white    = canvas.color565(248, 250, 252);
    const std::uint16_t muted    = canvas.color565(148, 163, 184);
    const std::uint16_t ok_bg    = canvas.color565(56, 255, 104);
    const std::uint16_t ok_fg    = canvas.color565(11, 15, 26);

    if (sp != nullptr) {
        sp->fillScreen(bg_outer);
        // Main dark card
        sp->fillRoundRect(10, 6, 300, 228, 12, card_bg);
        sp->drawRoundRect(10, 6, 300, 228, 12, border_c);
        sp->drawRoundRect(11, 7, 298, 226, 11, border_c);

        // --- Section 1: LED BRIGHTNESS ---
        sp->setFont(&fonts::Font2);
        sp->setTextSize(1);
        sp->setTextDatum(lgfx::textdatum_t::middle_left);
        sp->setTextColor(muted, card_bg);
        sp->drawString("LED BRIGHTNESS", 30, 24);

        char readout[24];
        if (idx == 0u) {
            std::snprintf(readout, sizeof(readout), "OFF (0%%)");
        } else {
            std::snprintf(readout, sizeof(readout), "%s %u%%",
                          kStopLbl[idx], static_cast<unsigned>(kStopPct[idx]));
        }
        sp->setTextDatum(lgfx::textdatum_t::middle_right);
        sp->setTextColor(accent_c, card_bg);
        sp->drawString(readout, 290, 24);

        // Horizontal slider track
        sp->fillRoundRect(kStopX[0] - 6, kTrackY - kTrackH / 2,
                          (kStopX[3] - kStopX[0]) + 12, kTrackH, 5, track_bg);
        sp->drawRoundRect(kStopX[0] - 6, kTrackY - kTrackH / 2,
                          (kStopX[3] - kStopX[0]) + 12, kTrackH, 5, track_bd);

        const int thumb_x = kStopX[idx];
        if (idx > 0u) {
            sp->fillRoundRect(kStopX[0] - 5, kTrackY - kTrackH / 2 + 1,
                              (thumb_x - kStopX[0]) + 10, kTrackH - 2, 4, accent_c);
        }

        // 4 tick stops + labels
        sp->setTextDatum(lgfx::textdatum_t::middle_center);
        for (int i = 0; i < 4; ++i) {
            const bool passed = (i <= static_cast<int>(idx));
            const bool selected = (i == static_cast<int>(idx));
            sp->fillCircle(kStopX[i], kTrackY, 6, passed ? accent_c : track_bg);
            sp->drawCircle(kStopX[i], kTrackY, 6, passed ? white : track_bd);
            sp->setTextColor(selected ? accent_c : muted, card_bg);
            sp->drawString(kStopLbl[i], kStopX[i], 84);
        }

        // Draggable circular thumb
        sp->fillCircle(thumb_x, kTrackY, 13, accent_c);
        sp->fillCircle(thumb_x, kTrackY, 9, white);
        sp->fillCircle(thumb_x, kTrackY, 4, (idx == 0u) ? track_bd : accent_c);

        // Divider
        sp->drawFastHLine(24, 102, 272, divider);

        // --- Section 2: FACE COLOR (8 themes, bezel-free centered [ < ] PREVIEW [ > ] picker) ---
        sp->setTextDatum(lgfx::textdatum_t::middle_left);
        sp->setTextColor(muted, card_bg);
        sp->drawString("FACE COLOR", 30, 116);

        char col_lbl[24];
        std::snprintf(col_lbl, sizeof(col_lbl), "%u/%u %s",
                      static_cast<unsigned>(col_idx + 1u),
                      static_cast<unsigned>(avatar::kFaceColorThemeCount),
                      avatar::face_color_theme(col_idx).label);
        sp->setTextDatum(lgfx::textdatum_t::middle_right);
        sp->setTextColor(ok_bg, card_bg);
        sp->drawString(col_lbl, 290, 116);

        // Centered controls well away from bezels:
        //   Left  [ < ] : x =  72..116 (44x44, cy = 152)
        //   Center pill : x = 122..198 (76x44, cy = 152)
        //   Right [ > ] : x = 204..248 (44x44, cy = 152)
        constexpr int kPickY = 130;
        constexpr int kPickH = 44;
        constexpr int kPickCy = kPickY + kPickH / 2; // 152

        // Left [ < ] button
        sp->fillRoundRect(72, kPickY, 44, kPickH, 9, track_bg);
        sp->drawRoundRect(72, kPickY, 44, kPickH, 9, muted);
        sp->fillTriangle(86, kPickCy, 101, kPickCy - 9, 101, kPickCy + 9, white);

        // Large center preview pill with active theme bg/fg mini Stack-chan face
        const auto& th = avatar::face_color_theme(col_idx);
        const std::uint16_t s_bg = sp->color565(th.bg_r, th.bg_g, th.bg_b);
        const std::uint16_t s_fg = sp->color565(th.fg_r, th.fg_g, th.fg_b);
        sp->drawRoundRect(120, kPickY - 2, 80, kPickH + 4, 11, ok_bg);
        sp->drawRoundRect(121, kPickY - 1, 78, kPickH + 2, 10, ok_bg);
        sp->fillRoundRect(122, kPickY, 76, kPickH, 9, s_bg);
        sp->drawRoundRect(122, kPickY, 76, kPickH, 9, white);
        // Cute mini Stack-chan face preview (two eyes + pill mouth)
        sp->fillCircle(148, kPickCy - 5, 4, s_fg);
        sp->fillCircle(172, kPickCy - 5, 4, s_fg);
        sp->fillRoundRect(149, kPickCy + 6, 22, 5, 2, s_fg);

        // Right [ > ] button
        sp->fillRoundRect(204, kPickY, 44, kPickH, 9, track_bg);
        sp->drawRoundRect(204, kPickY, 44, kPickH, 9, muted);
        sp->fillTriangle(234, kPickCy, 219, kPickCy - 9, 219, kPickCy + 9, white);

        // 8 compact page dots centered below the preview pill (y = 181, x = 125..195)
        const int dots_start_x = 160 - (static_cast<int>(avatar::kFaceColorThemeCount) - 1) * 5;
        for (std::uint8_t i = 0; i < avatar::kFaceColorThemeCount; ++i) {
            const int dx = dots_start_x + static_cast<int>(i) * 10;
            const bool active = (i == col_idx);
            sp->fillCircle(dx, 181, active ? 3 : 2, active ? ok_bg : track_bd);
        }

        // --- Section 3: Prominent [ OK ] button ---
        sp->fillRoundRect(88, 188, 144, 36, 9, ok_bg);
        sp->drawRoundRect(88, 188, 144, 36, 9, white);
        sp->setFont(&fonts::Font4);
        sp->setTextDatum(lgfx::textdatum_t::middle_center);
        sp->setTextColor(ok_fg, ok_bg);
        sp->drawString("OK", 160, 207);
    } else {
        canvas.fillRect(0, 0, 320, 240, bg_outer);
        canvas.fillRoundRect(10, 6, 300, 228, 12, card_bg);
        canvas.drawRoundRect(10, 6, 300, 228, 12, border_c);
        canvas.setTextDatum(lgfx::textdatum_t::middle_center);
        canvas.setTextSize(2);
        canvas.setTextColor(accent_c, card_bg);
        canvas.drawString(kStopLbl[idx], 160, 58);
        canvas.fillRoundRect(96, 188, 128, 36, 9, ok_bg);
        canvas.setTextColor(ok_fg, ok_bg);
        canvas.drawString("OK", 160, 206);
    }
}

void render_task_entry(void* arg)
{
    auto& args = *static_cast<RenderTaskArgs*>(arg);
    M5GFX& display = *args.display;
    SharedState* state = args.state;

    // The drawing strategy (= how the system reaches the panel) is owned here
    // (main), not by the avatar / on-device UI — they render through the
    // abstract Canvas. Chosen at runtime by PSRAM availability:
    //   - PSRAM present: BufferedCanvas — one full-screen sprite, pushed once.
    //   - PSRAM absent:  DirectCanvas   — draw to the panel + small scratch.
    // Both objects are cheap to construct (no buffer until used), so we hold
    // both and bind the base reference to the chosen one.
    // Canvas dims follow the display at runtime (CoreS3 = 320x240,
    // AtomS3R = 128x128) so the avatar / device-UI / balloon all adapt
    // without per-board ifdefs.
    const std::int32_t canvas_w = display.width();
    const std::int32_t canvas_h = display.height();
    avatar::BufferedCanvas buffered{display, args.circular_display};
    avatar::DirectCanvas direct{display, args.circular_display};
    avatar::RichCanvas* cv = nullptr;
    // PSRAM presence drives the buffered (full framebuffer) vs direct
    // (partial-update) canvas choice. When SPIRAM is disabled at compile
    // time (AtomS3 slim profile) esp_psram_get_size is removed from the
    // build, so guard the call out and force the direct path.
#if CONFIG_SPIRAM
    const bool has_psram = esp_psram_get_size() > 0;
#else
    const bool has_psram = false;
#endif
    if (has_psram && buffered.begin(canvas_w, canvas_h)) {
        cv = &buffered;
        ESP_LOGI(kTag, "PSRAM detected: buffered full-screen framebuffer (%dx%d)",
                 static_cast<int>(canvas_w), static_cast<int>(canvas_h));
    } else {
        direct.begin();
        cv = &direct;
        ESP_LOGI(kTag, "no PSRAM framebuffer: direct + partial-buffer rendering (%dx%d)",
                 static_cast<int>(canvas_w), static_cast<int>(canvas_h));
    }
    RichCanvas& canvas = *cv;

    avatar::Avatar avatar;
    avatar::TelepresenceFace telepresence_face;
    const bool use_telepresence_skin = (canvas.native_canvas() != nullptr);
    if (use_telepresence_skin) {
        ESP_LOGI(kTag, "avatar: Telepresence C++ skin active (cartoon hands + manga bubble + sparkles)");
    }

    int last_expression = -1;
    std::uint32_t last_balloon_version = 0;
    std::uint32_t balloon_applied_version = 0; // version of the balloon the avatar is showing
    std::uint32_t last_hud_toast_version = 0;
    std::uint32_t last_face_config_version = 0;
    std::uint32_t last_face_bytecode_version = 0;
    std::uint32_t last_spin_seq = state->face.spin_trigger_seq.load(std::memory_order_relaxed);
    bool spin_active = false;
    std::uint32_t spin_start_ms = 0;
    std::int8_t spin_dir = 1;
    M5Canvas spin_buf;
    bool spin_buf_ready = false;
    constexpr std::uint32_t kSpinDurationMs = 500u;
    std::string balloon_scratch;
    bool balloon_pending = false;
    bool ui_was_active = false;
    bool last_muted = false;

    for (;;) {
        const std::uint32_t now_ms = static_cast<std::uint32_t>(esp_timer_get_time() / 1000);

        // Camera session: the sprite compose + panel push is the dominant
        // PSRAM bandwidth consumer, and the camera's EDMA writes its frame
        // into a PSRAM fb — running both concurrently tears the captured
        // image (bands of corrupt pixels; confirmed on hardware at RGB565's
        // 2 B/px rate). Freeze the face for the ~1.5 s session.
        if (state->i2c_quiesce.load(std::memory_order_acquire)) {
            spin_active = false;
            ui_was_active = true; // full repaint when the session ends
            vTaskDelay(kPeriodTicks);
            continue;
        }

        // A full-screen overlay (SoftAP QR screen > per-board settings UI —
        // priority lives in screens::init) takes the panel over from the
        // avatar. Canvas-based overlays render lazily and report whether
        // they repainted (present only then); the AP screen paints the
        // panel directly (M5GFX::qrcode isn't in the Canvas abstraction)
        // and returns false so the stale canvas is never pushed over it.
        if (screens::overlay_active()) {
            spin_active = false;
            if (screens::draw_overlay(canvas)) {
                canvas.end_frame();
            }
            ui_was_active = true; // force avatar full-repaint on exit
            vTaskDelay(kPeriodTicks);
            continue;
        }
        if (state->led.brightness_overlay_open.load(std::memory_order_acquire)) {
            spin_active = false;
            draw_led_brightness_overlay(
                canvas,
                state->led.user_brightness_pct.load(std::memory_order_relaxed),
                state->face.face_color_idx.load(std::memory_order_relaxed));
            canvas.end_frame();
            ui_was_active = true; // force avatar full-repaint on exit
            vTaskDelay(kPeriodTicks);
            continue;
        }
        if (ui_was_active) {
            // Returning to the avatar — force a full repaint so the direct
            // strategy clears the whole panel (UI content) before redrawing.
            ui_was_active = false;
            avatar.request_full_repaint();
            last_expression = -1; // force a fresh expression apply
        }

        // Live face-tuning updates (BLE settings UI / boot-time NVS restore).
        // Parsing the JSON here keeps it off the BLE host task's small stack.
        const std::uint32_t face_config_version = args.state->face_config_version();
        if (face_config_version != last_face_config_version) {
            avatar.set_face_tuning(parse_face_tuning(args.state->snapshot_face_config()));
            last_face_config_version = face_config_version;
        }

        // Live face DSL bytecode swap. The HTTP / BLE upload sinks push the
        // raw .avbc into SharedState here (off the host task), and we apply it
        // — empty payload means "revert to firmware default".
        const std::uint32_t face_bc_version = args.state->face_bytecode_version();
        if (face_bc_version != last_face_bytecode_version) {
            auto bc = args.state->snapshot_face_bytecode();
            if (bc.empty()) {
                avatar.reset_face_bytecode();
            } else {
                avatar.load_face_bytecode(bc);
            }
            last_face_bytecode_version = face_bc_version;
        }

        // Mute badge appears/disappears with the flag; the direct (partial-
        // update) strategy never repaints untouched pixels, so force a full
        // repaint on each edge or the stale badge lingers after unmute.
        const bool muted_now = state->speaker.muted.load(std::memory_order_relaxed);
        if (muted_now != last_muted) {
            last_muted = muted_now;
            avatar.request_full_repaint();
        }

        const int expr = args.state->face.expression.load(std::memory_order_relaxed);
        if (expr != last_expression) {
            avatar.set_expression(static_cast<avatar::Expression>(expr));
            last_expression = expr;
        }
        avatar.set_mouth_open(args.state->face.mouth_open.load(std::memory_order_relaxed));
        avatar.set_mouth_form(args.state->face.mouth_form.load(std::memory_order_relaxed));
        avatar.set_gaze(args.state->face.gaze_target_h.load(std::memory_order_relaxed),
                        args.state->face.gaze_target_v.load(std::memory_order_relaxed));

        const std::uint32_t balloon_version = args.state->balloon_version();
        if (balloon_version != last_balloon_version) {
            if (args.state->balloon_visible()) {
                std::uint32_t hold_ms = 0;
                args.state->snapshot_balloon(balloon_scratch, hold_ms, balloon_applied_version);
                if (use_telepresence_skin) {
                    telepresence_face.set_balloon_text(balloon_scratch, hold_ms, now_ms);
                } else {
                    avatar.set_balloon_text(balloon_scratch, hold_ms);
                }
                balloon_pending = true;
                last_balloon_version = balloon_applied_version;
            } else {
                if (use_telepresence_skin) {
                    telepresence_face.clear_balloon();
                } else {
                    avatar.clear_balloon();
                }
                balloon_pending = false;
                last_balloon_version = balloon_version;
            }
        }

        const std::uint32_t hud_toast_version = args.state->hud_toast_version();
        if (hud_toast_version != last_hud_toast_version) {
            last_hud_toast_version = hud_toast_version;
            if (use_telepresence_skin) {
                const auto toast = args.state->snapshot_hud_toast();
                telepresence_face.set_hud_toast(toast.text, toast.hold_ms, now_ms);
            }
        }

        const std::uint32_t spin_seq =
            args.state->face.spin_trigger_seq.load(std::memory_order_acquire);
        if (spin_seq != last_spin_seq) {
            last_spin_seq = spin_seq;
            if (use_telepresence_skin) {
                spin_active = true;
                spin_start_ms = now_ms;
                spin_dir = (args.state->face.spin_dir.load(std::memory_order_relaxed) < 0) ? -1 : 1;
            }
        }

        // Render face into the frame buffer; HUD overlays compose on top before end_frame().
        if (use_telepresence_skin) {
            avatar::TelepresenceFrameInput fin{};
            fin.now_ms = now_ms;
            fin.expression = static_cast<avatar::Expression>(expr);
            fin.face_style = static_cast<avatar::FaceStyle>(
                args.state->face.face_style.load(std::memory_order_relaxed));
            fin.face_color_idx = args.state->face.face_color_idx.load(std::memory_order_relaxed);
            fin.hands_enabled = args.state->face.hands_enabled.load(std::memory_order_relaxed);
            fin.mouth_open = args.state->face.mouth_open.load(std::memory_order_relaxed);
            fin.gaze_h = args.state->face.gaze_target_h.load(std::memory_order_relaxed);
            fin.gaze_v = args.state->face.gaze_target_v.load(std::memory_order_relaxed);
            fin.hand_trigger_seq =
                args.state->face.hand_trigger_seq.load(std::memory_order_acquire);
            fin.hand_mode = static_cast<avatar::HandMode>(
                args.state->face.hand_mode.load(std::memory_order_relaxed));
            fin.hand_energy = args.state->face.hand_energy.load(std::memory_order_relaxed);
            fin.beat_bpm = args.state->face.beat_bpm.load(std::memory_order_relaxed);
            fin.drum_hit_seq = args.state->face.drum_hit_seq.load(std::memory_order_relaxed);
            fin.drum_hit_side = args.state->face.drum_hit_side.load(std::memory_order_relaxed);
            fin.drum_hit_vel = args.state->face.drum_hit_vel.load(std::memory_order_relaxed);
            fin.sparkle_burst_seq =
                args.state->face.sparkle_burst_seq.load(std::memory_order_relaxed);
            fin.sparkle_burst_level =
                args.state->face.sparkle_burst_level.load(std::memory_order_relaxed);
            telepresence_face.render(*canvas.native_canvas(), fin);
        } else {
            avatar.tick(now_ms, canvas);
        }

        // Battery gauge overlay. Live from SharedState.
        bool gauge_shown = false;
        if (state->battery.gauge_enabled.load(std::memory_order_relaxed)) {
            const int pct = state->battery.pct.load(std::memory_order_relaxed);
            if (pct >= 0) {
                draw_battery_gauge(canvas, pct);
                gauge_shown = true;
            }
        }

        // Mute badge, below the battery gauge when both are up. Round
        // panels (StopWatch) inset it to the inscribed square so it stays
        // on the visible circle.
        if (state->speaker.muted.load(std::memory_order_relaxed)) {
            const int inset = args.circular_display
                ? static_cast<int>(canvas_w * (1.0f - 0.70710678f) * 0.5f) + 4
                : 6;
            draw_mute_badge(canvas, inset, inset + (gauge_shown ? 22 : 0));
        }

        if (spin_active) {
            const std::uint32_t elapsed = now_ms - spin_start_ms;
            if (elapsed >= kSpinDurationMs) {
                spin_active = false;
                canvas.end_frame();
            } else {
                const float t = static_cast<float>(elapsed) / static_cast<float>(kSpinDurationMs);
                // Smooth cubic ease-in-out full 360-deg spin + subtle mid-spin zoom-out (1.0 -> 0.80 -> 1.0)
                const float ease = (t < 0.5f)
                                       ? (4.0f * t * t * t)
                                       : (1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f);
                const float angle_deg = static_cast<float>(spin_dir) * 360.0f * ease;
                const float zoom = 1.0f - 0.20f * std::sin(t * 3.14159265f);

                M5Canvas* src = canvas.native_canvas();
                if (src != nullptr) {
                    if (!spin_buf_ready && has_psram) {
                        spin_buf.setColorDepth(16);
                        spin_buf.setPsram(true);
                        spin_buf_ready = (spin_buf.createSprite(canvas_w, canvas_h) != nullptr);
                    }
                    const float cx = static_cast<float>(canvas_w) * 0.5f;
                    const float cy = static_cast<float>(canvas_h) * 0.5f;
                    src->setPivot(cx, cy);
                    if (spin_buf_ready) {
                        spin_buf.fillScreen(0);
                        src->pushRotateZoom(&spin_buf, cx, cy, angle_deg, zoom, zoom);
                        spin_buf.pushSprite(&display, 0, 0);
                    } else {
                        display.startWrite();
                        display.fillScreen(0);
                        src->pushRotateZoom(&display, cx, cy, angle_deg, zoom, zoom);
                        display.endWrite();
                    }
                } else {
                    canvas.end_frame();
                }
            }
        } else {
            canvas.end_frame();
        }

        const bool balloon_done_now = use_telepresence_skin
                                          ? telepresence_face.is_balloon_done()
                                          : avatar.is_balloon_done();
        if (balloon_pending && balloon_done_now) {
            balloon_pending = false;
            // Completion of *this* balloon only: if the next one was set in the
            // meantime (chunk subtitles), the notify is ignored and it gets applied
            // on the next loop instead of being wiped.
            args.state->notify_balloon_complete(balloon_applied_version);
        }

        // Use vTaskDelay (not vTaskDelayUntil) so the IDLE task on this core
        // always gets at least one tick, even if a frame ran long.
        vTaskDelay(kPeriodTicks);
    }
}

} // namespace

void start_render_task(RenderTaskArgs& args)
{
    // Stack in PSRAM: pure drawing into the PSRAM framebuffer + M5GFX push;
    // touch/settings persistence happens on the main task (demo_loop), so
    // this task never touches flash / NVS. Frees 8 KiB of internal RAM.
    if (xTaskCreatePinnedToCoreWithCaps(render_task_entry, "render", 8192, &args, 5, nullptr, 1,
                                        stackchan::kNoFlashTaskStackCaps) != pdPASS) {
        ESP_LOGE(kTag, "xTaskCreate(render) failed");
    }
}

} // namespace stackchan::app
