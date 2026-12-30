// SPDX-License-Identifier: BSL-1.0

#include "avatar/telepresence_face.hpp"

#include <algorithm>
#include <cmath>

namespace stackchan::avatar {

namespace {

constexpr float kPi = 3.14159265f;

void draw_sparkle(M5Canvas& canvas, int cx, int cy, int r, std::uint16_t col)
{
    if (r < 2) return;
    const int inner = std::max(1, r / 3);
    canvas.fillTriangle(cx, cy - r, cx - inner, cy, cx + inner, cy, col);
    canvas.fillTriangle(cx, cy + r, cx - inner, cy, cx + inner, cy, col);
    canvas.fillTriangle(cx - r, cy, cx, cy - inner, cx, cy + inner, col);
    canvas.fillTriangle(cx + r, cy, cx, cy - inner, cx, cy + inner, col);
}

void draw_music_note(M5Canvas& canvas, int x, int y, float scale, std::uint16_t col)
{
    const int rx = std::max(2, static_cast<int>(std::lround(4.5f * scale)));
    const int ry = std::max(2, static_cast<int>(std::lround(3.5f * scale)));
    const int stem_h = std::max(6, static_cast<int>(std::lround(14.0f * scale)));
    const int stem_w = std::max(2, static_cast<int>(std::lround(2.5f * scale)));
    const int flag_w = std::max(4, static_cast<int>(std::lround(7.0f * scale)));
    const int flag_h = std::max(3, static_cast<int>(std::lround(5.0f * scale)));
    canvas.fillEllipse(x, y, rx, ry, col);
    canvas.fillRect(x + rx - stem_w, y - stem_h, stem_w, stem_h, col);
    canvas.fillTriangle(x + rx, y - stem_h, x + rx, y - stem_h + flag_h,
                        x + rx + flag_w, y - stem_h + flag_h / 2 + 2, col);
}

void draw_capsule(M5Canvas& canvas, float x0, float y0, float x1, float y1,
                  float r, std::uint16_t col)
{
    const int ir = std::max(1, static_cast<int>(std::lround(r)));
    const int ix0 = static_cast<int>(std::lround(x0));
    const int iy0 = static_cast<int>(std::lround(y0));
    const int ix1 = static_cast<int>(std::lround(x1));
    const int iy1 = static_cast<int>(std::lround(y1));
    canvas.fillCircle(ix0, iy0, ir, col);
    canvas.fillCircle(ix1, iy1, ir, col);
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.5f) return;
    const float nx = (-dy / len) * r;
    const float ny = (dx / len) * r;
    const int ax = static_cast<int>(std::lround(x0 + nx));
    const int ay = static_cast<int>(std::lround(y0 + ny));
    const int bx = static_cast<int>(std::lround(x0 - nx));
    const int by = static_cast<int>(std::lround(y0 - ny));
    const int cx = static_cast<int>(std::lround(x1 + nx));
    const int cy = static_cast<int>(std::lround(y1 + ny));
    const int dxp = static_cast<int>(std::lround(x1 - nx));
    const int dyp = static_cast<int>(std::lround(y1 - ny));
    canvas.fillTriangle(ax, ay, bx, by, cx, cy, col);
    canvas.fillTriangle(bx, by, cx, cy, dxp, dyp, col);
}

struct Pt {
    float x;
    float y;
};

Pt rot_pt(float cx, float cy, float deg, float lx, float ly)
{
    const float rad = deg * (kPi / 180.0f);
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    return {cx + lx * c - ly * s, cy + lx * s + ly * c};
}

void draw_quad_bezier(M5Canvas& canvas, float x0, float y0, float cx, float cy,
                      float x1, float y1, float r, std::uint16_t col, int steps)
{
    float px = x0;
    float py = y0;
    for (int i = 1; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        const float u = 1.0f - t;
        const float nx = u * u * x0 + 2.0f * u * t * cx + t * t * x1;
        const float ny = u * u * y0 + 2.0f * u * t * cy + t * t * y1;
        draw_capsule(canvas, px, py, nx, ny, r, col);
        px = nx;
        py = ny;
    }
}

void draw_cubic_bezier(M5Canvas& canvas, float x0, float y0, float c1x, float c1y,
                       float c2x, float c2y, float x1, float y1,
                       float r, std::uint16_t col, int steps)
{
    float px = x0;
    float py = y0;
    for (int i = 1; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        const float u = 1.0f - t;
        const float u2 = u * u;
        const float t2 = t * t;
        const float nx = u2 * u * x0 + 3.0f * u2 * t * c1x + 3.0f * u * t2 * c2x + t2 * t * x1;
        const float ny = u2 * u * y0 + 3.0f * u2 * t * c1y + 3.0f * u * t2 * c2y + t2 * t * y1;
        draw_capsule(canvas, px, py, nx, ny, r, col);
        px = nx;
        py = ny;
    }
}

void draw_convex_poly(M5Canvas& canvas, const Pt* pts, int n, std::uint16_t col)
{
    if (n < 3) return;
    const int x0 = static_cast<int>(std::lround(pts[0].x));
    const int y0 = static_cast<int>(std::lround(pts[0].y));
    for (int i = 1; i + 1 < n; ++i) {
        canvas.fillTriangle(
            x0, y0,
            static_cast<int>(std::lround(pts[i].x)),
            static_cast<int>(std::lround(pts[i].y)),
            static_cast<int>(std::lround(pts[i + 1].x)),
            static_cast<int>(std::lround(pts[i + 1].y)),
            col);
    }
}

void draw_poly_outline(M5Canvas& canvas, const Pt* pts, int n, float r, std::uint16_t col)
{
    if (n < 2) return;
    for (int i = 0; i < n; ++i) {
        const int j = (i + 1) % n;
        draw_capsule(canvas, pts[i].x, pts[i].y, pts[j].x, pts[j].y, r, col);
    }
}

}  // namespace

std::uint32_t TelepresenceFace::next_rand() noexcept
{
    std::uint32_t x = rng_state_;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state_ = x;
    return x;
}

void TelepresenceFace::set_balloon_text(std::string_view text, std::uint32_t hold_ms,
                                        std::uint32_t now_ms)
{
    balloon_text_.assign(text.data(), text.size());
    balloon_start_ms_ = now_ms;
    balloon_hold_ms_ = (hold_ms == 0) ? 1400u : hold_ms;
    balloon_done_ = balloon_text_.empty();
}

void TelepresenceFace::clear_balloon() noexcept
{
    balloon_text_.clear();
    balloon_hold_ms_ = 0;
    balloon_done_ = true;
}

void TelepresenceFace::set_hud_toast(std::string_view text, std::uint32_t hold_ms,
                                     std::uint32_t now_ms)
{
    hud_toast_text_.assign(text.data(), text.size());
    hud_toast_start_ms_ = now_ms;
    hud_toast_hold_ms_ = (hold_ms == 0) ? 1500u : hold_ms;
    hud_toast_done_ = hud_toast_text_.empty();
}

void TelepresenceFace::draw_hud_toast(M5Canvas& canvas, std::uint32_t now_ms)
{
    if (hud_toast_text_.empty() || hud_toast_done_) return;

    const std::uint32_t elapsed = now_ms - hud_toast_start_ms_;
    if (elapsed >= hud_toast_hold_ms_) {
        hud_toast_done_ = true;
        return;
    }

    // Subtle slide-up on entry and slide-down on exit
    int y_off = 0;
    constexpr std::uint32_t kInMs = 100u;
    constexpr std::uint32_t kOutMs = 150u;
    if (elapsed < kInMs) {
        const float t = static_cast<float>(elapsed) / static_cast<float>(kInMs);
        y_off = static_cast<int>(std::lround((1.0f - t) * (1.0f - t) * 14.0f));
    } else if (hud_toast_hold_ms_ > kOutMs && elapsed > hud_toast_hold_ms_ - kOutMs) {
        const float rem = static_cast<float>(hud_toast_hold_ms_ - elapsed) /
                          static_cast<float>(kOutMs);
        y_off = static_cast<int>(std::lround((1.0f - rem) * 14.0f));
    }

    canvas.setFont(&fonts::lgfxJapanGothic_16);
    canvas.setTextSize(1);
    const int tw = canvas.textWidth(hud_toast_text_.c_str());
    const int bw = std::clamp(tw + 22, 86, 224);
    const int bh = 24;
    const int bx = 160 - bw / 2;
    const int by = 211 + y_off;
    const int rad = 12;

    const std::uint16_t pill_bg = canvas.color565(18, 24, 36);
    const std::uint16_t pill_rim = canvas.color565(34, 211, 238);
    const std::uint16_t white = canvas.color565(255, 255, 255);

    canvas.fillRoundRect(bx, by, bw, bh, rad, pill_bg);
    canvas.drawRoundRect(bx, by, bw, bh, rad, pill_rim);
    canvas.setTextColor(white, pill_bg);
    canvas.setTextDatum(lgfx::textdatum_t::middle_center);
    canvas.setClipRect(bx + 4, by + 1, bw - 8, bh - 2);
    canvas.drawString(hud_toast_text_.c_str(), bx + bw / 2, by + bh / 2);
    canvas.clearClipRect();
}

void TelepresenceFace::draw_face_accessory_back(M5Canvas& canvas, FaceStyle style,
                                                float breath, float energy,
                                                std::uint16_t fg, std::uint16_t bg)
{
    const float bob = breath * 0.45f;
    switch (style) {
    case FaceStyle::BBoyCap: {
        // Off-center left, mirrored & cocked down-left (-16 deg) red flat-brim street cap
        const float cx = 122.0f;
        const float cy = 36.0f + bob;
        const float deg = -16.0f;
        const std::uint16_t red_dome = canvas.color565(239, 68, 68);
        const std::uint16_t red_brim = canvas.color565(220, 38, 38);
        const std::uint16_t yellow = canvas.color565(253, 224, 71);

        // Dome (sampled arch polygon + crisp white outline)
        constexpr int kArchN = 12;
        Pt dome[kArchN + 1];
        for (int i = 0; i <= kArchN; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kArchN);
            const float u = 1.0f - t;
            const float lx = u * u * u * (-64.0f) + 3.0f * u * u * t * (-62.0f) +
                             3.0f * u * t * t * (62.0f) + t * t * t * (64.0f);
            const float ly = u * u * u * (16.0f) + 3.0f * u * u * t * (-26.0f) +
                             3.0f * u * t * t * (-26.0f) + t * t * t * (16.0f);
            dome[i] = rot_pt(cx, cy, deg, lx, ly);
        }
        draw_convex_poly(canvas, dome, kArchN + 1, red_dome);
        draw_poly_outline(canvas, dome, kArchN + 1, 1.8f, fg);

        // White front panel stripe (slightly shifted toward the left brim side)
        constexpr int kStripeN = 8;
        Pt stripe[kStripeN + 1];
        for (int i = 0; i <= kStripeN; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kStripeN);
            const float u = 1.0f - t;
            const float lx = u * u * u * (-24.0f) + 3.0f * u * u * t * (-22.0f) +
                             3.0f * u * t * t * (16.0f) + t * t * t * (18.0f);
            const float ly = u * u * u * (15.0f) + 3.0f * u * u * t * (-15.0f) +
                             3.0f * u * t * t * (-15.0f) + t * t * t * (15.0f);
            stripe[i] = rot_pt(cx, cy, deg, lx, ly);
        }
        draw_convex_poly(canvas, stripe, kStripeN + 1, fg);

        // Yellow top button
        const Pt btn = rot_pt(cx, cy, deg, 0.0f, -17.0f);
        canvas.fillCircle(static_cast<int>(std::lround(btn.x)),
                          static_cast<int>(std::lround(btn.y)), 5, yellow);

        // Mirrored flat brim jutting to the LEFT and dipping down-left
        const Pt brim[6] = {
            rot_pt(cx, cy, deg, 68.0f, 14.0f),
            rot_pt(cx, cy, deg, -98.0f, 11.0f),
            rot_pt(cx, cy, deg, -102.0f, 18.0f),
            rot_pt(cx, cy, deg, -93.0f, 27.0f),
            rot_pt(cx, cy, deg, -74.0f, 27.0f),
            rot_pt(cx, cy, deg, 65.0f, 24.0f),
        };
        draw_convex_poly(canvas, brim, 6, red_brim);
        draw_poly_outline(canvas, brim, 6, 1.8f, fg);

        // Yellow accent stripe across brim
        const Pt b0 = rot_pt(cx, cy, deg, -88.0f, 19.0f);
        const Pt b1 = rot_pt(cx, cy, deg, 58.0f, 19.0f);
        draw_capsule(canvas, b0.x, b0.y, b1.x, b1.y, 1.4f, yellow);
        break;
    }
    case FaceStyle::Ribbon: {
        // Cute bright pink bow ribbon perched upper-left (-14 deg) so it sits cleanly below
        // the battery gauge and never collides with upper-right Happy heart / !! / speech bubble
        const float cx = 88.0f;
        const float cy = 48.0f + bob;
        const float deg = -14.0f;
        const std::uint16_t pink_wing = canvas.color565(244, 114, 182);
        const std::uint16_t pink_tail = canvas.color565(236, 72, 153);
        const std::uint16_t pink_knot = canvas.color565(251, 207, 232);

        // Trailing tails behind bow
        const Pt ltail[4] = {
            rot_pt(cx, cy, deg, -7.0f, 5.0f),
            rot_pt(cx, cy, deg, -22.0f, 31.0f),
            rot_pt(cx, cy, deg, -9.0f, 27.0f),
            rot_pt(cx, cy, deg, -2.0f, 9.0f),
        };
        const Pt rtail[4] = {
            rot_pt(cx, cy, deg, 7.0f, 5.0f),
            rot_pt(cx, cy, deg, 22.0f, 31.0f),
            rot_pt(cx, cy, deg, 9.0f, 27.0f),
            rot_pt(cx, cy, deg, 2.0f, 9.0f),
        };
        draw_convex_poly(canvas, ltail, 4, pink_tail);
        draw_convex_poly(canvas, rtail, 4, pink_tail);

        // Left & right rounded bow wings with white outline
        const Pt lwing[5] = {
            rot_pt(cx, cy, deg, -5.0f, 0.0f),
            rot_pt(cx, cy, deg, -34.0f, -18.0f),
            rot_pt(cx, cy, deg, -39.0f, -4.0f),
            rot_pt(cx, cy, deg, -38.0f, 10.0f),
            rot_pt(cx, cy, deg, -30.0f, 20.0f),
        };
        const Pt rwing[5] = {
            rot_pt(cx, cy, deg, 5.0f, 0.0f),
            rot_pt(cx, cy, deg, 34.0f, -18.0f),
            rot_pt(cx, cy, deg, 39.0f, -4.0f),
            rot_pt(cx, cy, deg, 38.0f, 10.0f),
            rot_pt(cx, cy, deg, 30.0f, 20.0f),
        };
        draw_convex_poly(canvas, lwing, 5, pink_wing);
        draw_poly_outline(canvas, lwing, 5, 1.6f, fg);
        draw_convex_poly(canvas, rwing, 5, pink_wing);
        draw_poly_outline(canvas, rwing, 5, 1.6f, fg);

        // Center pastel knot with white ring
        const Pt knot = rot_pt(cx, cy, deg, 0.0f, 2.0f);
        const int kx = static_cast<int>(std::lround(knot.x));
        const int ky = static_cast<int>(std::lround(knot.y));
        canvas.fillCircle(kx, ky, 11, fg);
        canvas.fillCircle(kx, ky, 8, pink_knot);
        break;
    }
    case FaceStyle::Headphones: {
        // High-arch DJ Headphones framing the top edge + chunky plush earpads with glowing LEDs
        const std::uint16_t band_w = (bg == 0u || ((bg >> 11) + ((bg >> 5) & 0x3Fu) / 2u + (bg & 0x1Fu)) < 48u)
                                         ? canvas.color565(226, 232, 240)
                                         : canvas.color565(51, 65, 85);
        const std::uint16_t cyan = canvas.color565(34, 211, 238);
        const std::uint16_t magenta = canvas.color565(244, 114, 182);
        const std::uint16_t cup_dark = canvas.color565(30, 41, 59);
        const std::uint16_t cushion_col = canvas.color565(51, 65, 85);

        // Tall arch reaching apex ~y=9 px near top of 320x240 LCD
        draw_cubic_bezier(canvas, 20.0f, 104.0f, 20.0f, -23.0f, 300.0f, -23.0f, 300.0f, 104.0f,
                          6.0f, band_w, 26);
        draw_cubic_bezier(canvas, 28.0f, 102.0f, 28.0f, -14.0f, 292.0f, -14.0f, 292.0f, 102.0f,
                          2.0f, cyan, 24);

        const int bar_h = 38 + static_cast<int>(std::lround(18.0f * std::clamp(energy, 0.0f, 1.0f)));
        const int bar_y = 124 - bar_h / 2;

        // Left chunky earpad (34x84 shell + plush inner cushion + cyan LED bar)
        canvas.fillRoundRect(26, 86, 14, 76, 7, cushion_col);
        canvas.fillRoundRect(2, 82, 34, 84, 15, cyan);
        canvas.fillRoundRect(7, 87, 24, 74, 11, cup_dark);
        canvas.fillRoundRect(14, bar_y, 10, bar_h, 5, cyan);
        canvas.fillRoundRect(17, bar_y + 4, 4, bar_h - 8, 2, fg);

        // Right chunky earpad (34x84 shell + plush inner cushion + magenta LED bar)
        canvas.fillRoundRect(280, 86, 14, 76, 7, cushion_col);
        canvas.fillRoundRect(284, 82, 34, 84, 15, magenta);
        canvas.fillRoundRect(289, 87, 24, 74, 11, cup_dark);
        canvas.fillRoundRect(296, bar_y, 10, bar_h, 5, magenta);
        canvas.fillRoundRect(299, bar_y + 4, 4, bar_h - 8, 2, fg);
        break;
    }
    case FaceStyle::Ham: {
        // Blue Hamham-inspired cute round white-outlined ears with pink inner circles
        const int ey_ear = static_cast<int>(std::lround(48.0f + bob));
        const std::uint16_t inner_pink = canvas.color565(249, 168, 212);
        for (int ex : {66, 254}) {
            canvas.fillCircle(ex, ey_ear, 24, fg);
            canvas.fillCircle(ex, ey_ear, 19, bg);
            canvas.fillCircle(ex, ey_ear, 12, inner_pink);
        }
        break;
    }
    case FaceStyle::Crown: {
        // Jauntily perched upper-right (+13 deg) golden yellow 3-peak mini crown with colorful jewels
        const float cx = 218.0f;
        const float cy = 30.0f + bob * 0.45f;
        const float deg = 13.0f;
        const std::uint16_t gold = canvas.color565(250, 204, 21);
        const std::uint16_t j_left = canvas.color565(253, 224, 71);
        const std::uint16_t j_mid = canvas.color565(251, 113, 133);
        const std::uint16_t j_right = canvas.color565(56, 189, 248);

        const Pt bl = rot_pt(cx, cy, deg, -34.0f, 22.0f);
        const Pt lp = rot_pt(cx, cy, deg, -40.0f, -14.0f);
        const Pt lv = rot_pt(cx, cy, deg, -14.0f, 4.0f);
        const Pt cp = rot_pt(cx, cy, deg, 0.0f, -22.0f);
        const Pt rv = rot_pt(cx, cy, deg, 14.0f, 4.0f);
        const Pt rp = rot_pt(cx, cy, deg, 40.0f, -14.0f);
        const Pt br = rot_pt(cx, cy, deg, 34.0f, 22.0f);

        auto tri = [&](Pt a, Pt b, Pt c) {
            canvas.fillTriangle(
                static_cast<int>(std::lround(a.x)), static_cast<int>(std::lround(a.y)),
                static_cast<int>(std::lround(b.x)), static_cast<int>(std::lround(b.y)),
                static_cast<int>(std::lround(c.x)), static_cast<int>(std::lround(c.y)),
                gold);
        };
        tri(bl, lp, lv);
        tri(bl, lv, br);
        tri(lv, cp, rv);
        tri(lv, rv, br);
        tri(rv, rp, br);

        const Pt perim[7] = {bl, lp, lv, cp, rv, rp, br};
        draw_poly_outline(canvas, perim, 7, 1.8f, fg);

        const Pt jl = rot_pt(cx, cy, deg, -40.0f, -16.0f);
        const Pt jm = rot_pt(cx, cy, deg, 0.0f, -24.0f);
        const Pt jr = rot_pt(cx, cy, deg, 40.0f, -16.0f);
        canvas.fillCircle(static_cast<int>(std::lround(jl.x)), static_cast<int>(std::lround(jl.y)), 5, j_left);
        canvas.fillCircle(static_cast<int>(std::lround(jm.x)), static_cast<int>(std::lround(jm.y)), 5, j_mid);
        canvas.fillCircle(static_cast<int>(std::lround(jr.x)), static_cast<int>(std::lround(jr.y)), 5, j_right);
        break;
    }
    case FaceStyle::Mustache:
        // Forehead stays pure black; big gentleman handlebar mustache renders in front layer
        break;
    default:
        break;
    }
}

void TelepresenceFace::draw_face_accessory_front(M5Canvas& canvas, FaceStyle style, Expression expr,
                                                 int lx, int rx, int ey, int mx, int my,
                                                 float mouth_open, float energy,
                                                 std::uint16_t fg, std::uint16_t /*bg*/)
{
    switch (style) {
    case FaceStyle::Sunglasses: {
        // Neon-cyan rimmed dark DJ sunglasses; lifts -8 px on Surprised!
        const int sy = ey + ((expr == Expression::Surprised) ? -8 : 0);
        const std::uint16_t cyan = canvas.color565(34, 211, 238);
        const std::uint16_t lens_dark = canvas.color565(14, 23, 38);
        const std::uint16_t sheen_c = canvas.color565(72, 224, 245);

        // Temples & arched bridge
        draw_capsule(canvas, static_cast<float>(lx - 60), static_cast<float>(sy - 9),
                     static_cast<float>(lx - 38), static_cast<float>(sy - 7), 2.5f, cyan);
        draw_capsule(canvas, static_cast<float>(rx + 38), static_cast<float>(sy - 7),
                     static_cast<float>(rx + 60), static_cast<float>(sy - 9), 2.5f, cyan);
        draw_quad_bezier(canvas, static_cast<float>(lx + 38), static_cast<float>(sy - 6),
                         static_cast<float>((lx + rx) / 2), static_cast<float>(sy - 14),
                         static_cast<float>(rx - 38), static_cast<float>(sy - 6), 2.5f, cyan, 8);

        // Left & right rounded lenses with cyan rim + diagonal specular reflections
        for (int cx : {lx, rx}) {
            const int x0 = cx - 40;
            const int y0 = sy - 20;
            canvas.fillRoundRect(x0 - 4, y0 - 4, 88, 48, 14, cyan);
            canvas.fillRoundRect(x0, y0, 80, 40, 10, lens_dark);
            draw_capsule(canvas, static_cast<float>(cx - 24), static_cast<float>(y0 + 30),
                         static_cast<float>(cx - 4), static_cast<float>(y0 + 9), 2.0f, fg);
            draw_capsule(canvas, static_cast<float>(cx - 6), static_cast<float>(y0 + 30),
                         static_cast<float>(cx + 6), static_cast<float>(y0 + 16), 1.3f, sheen_c);
        }
        break;
    }
    case FaceStyle::Glasses: {
        // Stylish larger Boston-style frames (~72x60 px lenses) with keyhole bridge,
        // thicker ~5px stroke, outer temple lugs, and subtle sky-blue diagonal lens shine
        const std::uint16_t frame = fg;
        const std::uint16_t shine = canvas.color565(56, 189, 248);

        auto draw_boston_lens = [&](int cx, int cy, float out_sign) {
            // Classic Boston silhouette: gently flattened/broader upper brow tapering softly
            // into a full rounded lower rim
            static constexpr Pt kBase[14] = {
                {  0.0f, -29.0f},  // top brow center
                { 20.0f, -28.0f},  // upper-outer brow
                { 34.0f, -22.0f},  // outer upper corner
                { 37.0f, -11.0f},  // outer upper side (widest at temple)
                { 35.0f,   3.0f},  // outer mid side (gently tapering in)
                { 29.0f,  17.0f},  // outer lower cheek
                { 17.0f,  27.0f},  // outer lower curve
                {  0.0f,  31.0f},  // bottom center
                {-17.0f,  27.0f},  // inner lower curve
                {-28.0f,  17.0f},  // inner lower cheek
                {-33.0f,   3.0f},  // inner mid side
                {-35.0f, -10.0f},  // inner upper side
                {-31.0f, -21.0f},  // inner upper corner
                {-18.0f, -28.0f},  // upper-inner brow
            };
            Pt pts[14];
            for (int i = 0; i < 14; ++i) {
                pts[i] = {static_cast<float>(cx) + kBase[i].x * out_sign,
                          static_cast<float>(cy) + kBase[i].y};
            }
            draw_poly_outline(canvas, pts, 14, 2.6f, frame);

            // Outer endpiece lug + side temple arm
            const float lug_x0 = static_cast<float>(cx) + 36.0f * out_sign;
            const float lug_x1 = static_cast<float>(cx) + 42.0f * out_sign;
            const float tmp_x1 = static_cast<float>(cx) + 58.0f * out_sign;
            draw_capsule(canvas, lug_x0, static_cast<float>(cy - 15),
                         lug_x1, static_cast<float>(cy - 16), 3.1f, frame);
            draw_capsule(canvas, lug_x1, static_cast<float>(cy - 16),
                         tmp_x1, static_cast<float>(cy - 20), 2.4f, frame);

            // Subtle diagonal sky-blue lens shine streaks in upper-left quadrant (clear of eye)
            draw_capsule(canvas, static_cast<float>(cx - 24), static_cast<float>(cy - 9),
                         static_cast<float>(cx - 12), static_cast<float>(cy - 21), 1.5f, shine);
            draw_capsule(canvas, static_cast<float>(cx - 17), static_cast<float>(cy - 6),
                         static_cast<float>(cx - 9), static_cast<float>(cy - 14), 1.1f, shine);
        };

        draw_boston_lens(lx, ey, -1.0f);
        draw_boston_lens(rx, ey, +1.0f);

        // Classic high-arched Boston keyhole nose bridge
        const float mid_x = static_cast<float>(lx + rx) * 0.5f;
        draw_quad_bezier(canvas, static_cast<float>(lx + 33), static_cast<float>(ey - 13),
                         mid_x, static_cast<float>(ey - 25),
                         static_cast<float>(rx - 33), static_cast<float>(ey - 13), 2.5f, frame, 12);
        draw_capsule(canvas, static_cast<float>(lx + 34), static_cast<float>(ey - 9),
                     static_cast<float>(lx + 39), static_cast<float>(ey - 13), 2.0f, frame);
        draw_capsule(canvas, static_cast<float>(rx - 34), static_cast<float>(ey - 9),
                     static_cast<float>(rx - 39), static_cast<float>(ey - 13), 2.0f, frame);
        break;
    }
    case FaceStyle::Mustache: {
        // Bold, large expressive handlebar/gentleman mustache (~128px span) replacing the mouth
        const std::uint16_t amber = canvas.color565(245, 158, 11);
        const std::uint16_t gold_hi = canvas.color565(253, 224, 71);
        const bool lively = (mouth_open > 0.12f) || (expr == Expression::Happy) ||
                            (expr == Expression::Surprised);
        const float active_amp = std::max(mouth_open, std::clamp(energy, 0.0f, 1.0f));
        const float lift = -mouth_open * 6.5f - ((expr == Expression::Surprised) ? 6.0f : 0.0f);
        const float bounce = lively ? (std::fabs(std::sin(swing_phase_ * 2.0f)) *
                                       (2.5f + 3.5f * active_amp))
                                    : 0.0f;
        const float wiggle = lively ? (std::sin(swing_phase_ * 2.0f) *
                                       (2.0f + 3.5f * active_amp))
                                    : 0.0f;
        const float happy_curl = (expr == Expression::Happy) ? -4.0f : 0.0f;
        const float sx = static_cast<float>(mx);
        const float sy = static_cast<float>(my + 2) + lift - bounce;

        auto draw_mustache_pass = [&](float pad, std::uint16_t col) {
            for (int side : {-1, 1}) {
                const float s = static_cast<float>(side);
                const float tip_dy = s * wiggle + happy_curl;

                // Segment 1: lush plump inner/cheek body (0 -> 53 px)
                constexpr int kBodySteps = 10;
                const float p0x = sx,             p0y = sy - 1.0f;
                const float p1x = sx + s * 16.0f, p1y = sy - 12.0f;
                const float p2x = sx + s * 38.0f, p2y = sy + 9.0f + tip_dy * 0.45f;
                const float p3x = sx + s * 53.0f, p3y = sy + 8.0f + tip_dy * 0.75f;
                float px = p0x;
                float py = p0y;
                for (int i = 1; i <= kBodySteps; ++i) {
                    const float t = static_cast<float>(i) / static_cast<float>(kBodySteps);
                    const float u = 1.0f - t;
                    const float u2 = u * u;
                    const float t2 = t * t;
                    const float nx = u2 * u * p0x + 3.0f * u2 * t * p1x +
                                     3.0f * u * t2 * p2x + t2 * t * p3x;
                    const float ny = u2 * u * p0y + 3.0f * u2 * t * p1y +
                                     3.0f * u * t2 * p2y + t2 * t * p3y;
                    const float r = (t < 0.35f) ? (7.0f + 4.5f * (t / 0.35f))
                                                : (11.5f - 5.3f * ((t - 0.35f) / 0.65f));
                    draw_capsule(canvas, px, py, nx, ny, std::max(1.5f, r + pad), col);
                    px = nx;
                    py = ny;
                }

                // Segment 2: bold curled handlebar tip (53 -> ~64 px, curling upward & inward)
                constexpr int kCurlSteps = 8;
                const float q0x = p3x,            q0y = p3y;
                const float q1x = sx + s * 65.0f, q1y = sy + 7.0f + tip_dy * 0.85f;
                const float q2x = sx + s * 68.0f, q2y = sy - 5.0f + tip_dy;
                const float q3x = sx + s * 59.0f, q3y = sy - 10.0f + tip_dy;
                px = q0x;
                py = q0y;
                for (int i = 1; i <= kCurlSteps; ++i) {
                    const float t = static_cast<float>(i) / static_cast<float>(kCurlSteps);
                    const float u = 1.0f - t;
                    const float u2 = u * u;
                    const float t2 = t * t;
                    const float nx = u2 * u * q0x + 3.0f * u2 * t * q1x +
                                     3.0f * u * t2 * q2x + t2 * t * q3x;
                    const float ny = u2 * u * q0y + 3.0f * u2 * t * q1y +
                                     3.0f * u * t2 * q2y + t2 * t * q3y;
                    const float r = 6.2f - 3.8f * t;
                    draw_capsule(canvas, px, py, nx, ny, std::max(1.4f, r + pad), col);
                    px = nx;
                    py = ny;
                }
            }
        };

        // Crisp white outer silhouette + rich golden-amber fill + warm upper ridge sheen
        draw_mustache_pass(2.3f, fg);
        draw_mustache_pass(0.0f, amber);
        for (int side : {-1, 1}) {
            const float s = static_cast<float>(side);
            draw_quad_bezier(canvas, sx + s * 9.0f, sy - 5.0f,
                             sx + s * 20.0f, sy - 7.5f,
                             sx + s * 32.0f, sy - 2.5f, 1.8f, gold_hi, 6);
        }
        break;
    }
    default:
        break;
    }
}

void TelepresenceFace::spawn_particles(std::uint32_t now_ms, std::uint8_t level)
{
    const int to_spawn = (level >= 3) ? 6 : (level == 2 ? 3 : 2);
    int spawned = 0;
    for (auto& p : particles_) {
        if (p.active) continue;
        p.active = true;
        p.born_ms = now_ms;
        p.life_ms = 580u + (next_rand() % 340u);
        p.is_note = (level >= 2) ? ((next_rand() & 1u) != 0) : ((next_rand() % 3u) == 0);
        p.color_idx = static_cast<std::uint8_t>(next_rand() % 5u);

        // Spawn along the left/right edges so eyes & mouth remain clean and readable
        const bool right_side = (next_rand() & 1u) != 0;
        const float rx = static_cast<float>(next_rand() % 42u);
        const float ry = static_cast<float>(next_rand() % 115u);
        p.x = right_side ? (266.0f + rx) : (12.0f + rx);
        p.y = 76.0f + ry;
        p.vx = (right_side ? 1.0f : -1.0f) * (6.0f + static_cast<float>(next_rand() % 14u));
        p.vy = -(26.0f + static_cast<float>(next_rand() % 28u));
        p.base_size = (level >= 3) ? (7.5f + static_cast<float>(next_rand() % 4u))
                                   : (5.5f + static_cast<float>(next_rand() % 3u));

        if (++spawned >= to_spawn) break;
    }
}

void TelepresenceFace::update_and_draw_particles(M5Canvas& canvas, std::uint32_t now_ms, float dt_s)
{
    const std::uint16_t palette[5] = {
        canvas.color565(255, 228, 70),   // gold
        canvas.color565(80, 240, 255),   // cyan
        canvas.color565(255, 115, 175),  // warm pink
        canvas.color565(135, 255, 120),  // mint lime
        canvas.color565(255, 255, 255),  // bright white
    };

    for (auto& p : particles_) {
        if (!p.active) continue;
        const std::uint32_t age = now_ms - p.born_ms;
        if (age >= p.life_ms) {
            p.active = false;
            continue;
        }
        p.x += p.vx * dt_s;
        p.y += p.vy * dt_s;
        const float t = static_cast<float>(age) / static_cast<float>(p.life_ms);
        // Quick pop-in, graceful shrink-out
        const float env = (t < 0.18f) ? (t / 0.18f) : (1.0f - (t - 0.18f) / 0.82f);
        const float twinkle = 0.82f + 0.18f * std::sin(t * 18.0f);
        const float s = std::clamp(env * twinkle, 0.0f, 1.0f);
        if (s < 0.15f) continue;

        const std::uint16_t col = palette[p.color_idx % 5u];
        const int px = static_cast<int>(std::lround(p.x));
        const int py = static_cast<int>(std::lround(p.y));
        if (p.is_note) {
            draw_music_note(canvas, px, py, s * (p.base_size / 7.5f), col);
        } else {
            const int r = std::max(2, static_cast<int>(std::lround(p.base_size * s)));
            draw_sparkle(canvas, px, py, r, col);
        }
    }
}

void TelepresenceFace::draw_cartoon_hand(M5Canvas& canvas, float cx, float cy, float angle_rad,
                                         float scale, int dir_sign,
                                         std::uint16_t fg, std::uint16_t bg)
{
    const float ca = std::cos(angle_rad);
    const float sa = std::sin(angle_rad);
    auto xf = [&](float lx, float ly, float& ox, float& oy) {
        const float sx = lx * static_cast<float>(dir_sign) * scale;
        const float sy = ly * scale;
        ox = cx + sx * ca - sy * sa;
        oy = cy + sx * sa + sy * ca;
    };

    // Open-palm (👐) silhouette in local space (~49x49 px at scale=1.0):
    //   dir_sign = +1 (screen-right hand): -x = inward/thumb, +x = outward/pinky, -y = up
    //   dir_sign = -1 (screen-left hand):  mirrored horizontally so both thumbs point inward!
    float palm_x, palm_y;
    float kn_in_x, kn_in_y;
    float kn_out_x, kn_out_y;
    float th_b_x, th_b_y, th_t_x, th_t_y;

    xf(-0.5f,  3.5f, palm_x,   palm_y);    // smooth rounded palm heel
    xf(-8.0f, -5.5f, kn_in_x,  kn_in_y);   // index knuckle
    xf( 8.5f, -4.0f, kn_out_x, kn_out_y);  // pinky knuckle
    xf(-7.5f,  3.2f, th_b_x,   th_b_y);    // thumb mount
    xf(-22.0f,-6.5f, th_t_x,   th_t_y);    // thumb tip (~45 deg inward)

    struct FingerSpec {
        float bx, by, tx, ty, r;
    };
    // 4 clearly separated fanning fingers: Index, Middle (tallest), Ring, Pinky (shortest)
    static constexpr FingerSpec kFingers[4] = {
        { -9.2f, -7.2f, -13.6f, -25.0f, 2.70f },  // Index
        { -2.4f, -8.8f,  -2.8f, -29.2f, 2.80f },  // Middle (tallest)
        {  4.4f, -7.8f,   7.8f, -26.2f, 2.70f },  // Ring
        { 10.2f, -4.6f,  17.2f, -18.5f, 2.50f },  // Pinky (shortest)
    };
    float fbx[4], fby[4], ftx[4], fty[4];
    for (int i = 0; i < 4; ++i) {
        xf(kFingers[i].bx, kFingers[i].by, fbx[i], fby[i]);
        xf(kFingers[i].tx, kFingers[i].ty, ftx[i], fty[i]);
    }

    const float outline = 2.5f * scale;
    const float r_palm  = 10.6f * scale;
    const float r_kn    = 5.5f * scale;
    const float r_thumb = 3.15f * scale;

    auto draw_pass = [&](float pad, std::uint16_t col) {
        // Smooth rounded palm base + upper knuckle bridge
        canvas.fillCircle(static_cast<int>(std::lround(palm_x)),
                          static_cast<int>(std::lround(palm_y)),
                          std::max(1, static_cast<int>(std::lround(r_palm + pad))), col);
        draw_capsule(canvas, kn_in_x, kn_in_y, kn_out_x, kn_out_y, r_kn + pad, col);
        draw_capsule(canvas, kn_in_x, kn_in_y, palm_x, palm_y, 6.0f * scale + pad, col);
        draw_capsule(canvas, kn_out_x, kn_out_y, palm_x, palm_y, 5.8f * scale + pad, col);

        // Distinct inward-angled thumb
        draw_capsule(canvas, th_b_x, th_b_y, th_t_x, th_t_y, r_thumb + pad, col);

        // 4 clearly separated rounded-capsule fingers
        for (int i = 0; i < 4; ++i) {
            draw_capsule(canvas, fbx[i], fby[i], ftx[i], fty[i],
                         kFingers[i].r * scale + pad, col);
        }
    };

    // Two-pass vector silhouette: crisp white outer outline (+2.5px), pure black interior
    // keeping bright white valleys between all 4 fingers and thumb
    draw_pass(outline, fg);
    draw_pass(0.0f, bg);
}

void TelepresenceFace::draw_manga_bubble(M5Canvas& canvas, std::uint32_t now_ms)
{
    if (balloon_text_.empty() || balloon_done_) return;

    const std::uint32_t elapsed = now_ms - balloon_start_ms_;
    if (balloon_hold_ms_ != UINT32_MAX && elapsed >= balloon_hold_ms_) {
        balloon_done_ = true;
        return;
    }

    // Pop-in spring scale (0.45 -> 1.08 -> 1.00) and gentle shrink-out at end
    float scale = 1.0f;
    constexpr std::uint32_t kPopPeak = 85;
    constexpr std::uint32_t kPopSettle = 145;
    constexpr std::uint32_t kPopOut = 140;
    if (elapsed < kPopPeak) {
        const float t = static_cast<float>(elapsed) / static_cast<float>(kPopPeak);
        scale = 0.45f + 0.63f * (1.0f - (1.0f - t) * (1.0f - t));
    } else if (elapsed < kPopSettle) {
        const float t = static_cast<float>(elapsed - kPopPeak) /
                        static_cast<float>(kPopSettle - kPopPeak);
        scale = 1.08f - 0.08f * t;
    } else if (balloon_hold_ms_ != UINT32_MAX && balloon_hold_ms_ > kPopOut &&
               elapsed > balloon_hold_ms_ - kPopOut) {
        const float rem = static_cast<float>(balloon_hold_ms_ - elapsed) /
                          static_cast<float>(kPopOut);
        scale = std::clamp(0.35f + 0.65f * rem, 0.35f, 1.0f);
    }

    // Pick bold 24px font for punchy shouts ("HEY!", "ONE!", "YEAH!"), 16px for longer toasts
    canvas.setFont(&fonts::lgfxJapanGothic_24);
    canvas.setTextSize(1);
    int tw = canvas.textWidth(balloon_text_.c_str());
    const lgfx::IFont* font = &fonts::lgfxJapanGothic_24;
    if (tw > 122) {
        font = &fonts::lgfxJapanGothic_16;
        canvas.setFont(font);
        tw = canvas.textWidth(balloon_text_.c_str());
    }

    const int base_w = std::clamp(tw + 24, 76, 146);
    const int base_h = (font == &fonts::lgfxJapanGothic_24) ? 42 : 34;

    const int bw = std::max(36, static_cast<int>(std::lround(base_w * scale)));
    const int bh = std::max(20, static_cast<int>(std::lround(base_h * scale)));

    // Anchored cleanly in upper-right shoulder zone (x ~ 166..312, y ~ 10..56)
    const int anchor_cx = 312 - base_w / 2;
    const int anchor_cy = 10 + base_h / 2;
    const int bx = std::clamp(anchor_cx - bw / 2, 160, 314 - bw);
    const int by = std::max(6, anchor_cy - bh / 2);
    const int rad = std::min(12, bh / 2);

    const std::uint16_t white = canvas.color565(255, 255, 255);
    const std::uint16_t dark = canvas.color565(18, 18, 24);
    const std::uint16_t accent = canvas.color565(255, 195, 45);

    // Manga speech tail pointing down-left toward Stack-chan's face
    const int tx0 = bx + 16;
    const int ty0 = by + bh - 3;
    const int tx1 = bx + 30;
    const int ty1 = by + bh - 3;
    const int tip_x = bx + 4;
    const int tip_y = by + bh + std::max(6, static_cast<int>(std::lround(11.0f * scale)));

    // Subtle pop shadow/accent halo behind bubble so it jumps off black background
    canvas.fillRoundRect(bx + 2, by + 2, bw, bh, rad, accent);

    // Tail border + fill
    canvas.fillTriangle(tx0 - 2, ty0, tx1 + 2, ty1, tip_x - 2, tip_y + 2, dark);
    canvas.fillRoundRect(bx - 1, by - 1, bw + 2, bh + 2, rad + 1, dark);
    canvas.fillRoundRect(bx, by, bw, bh, rad, white);
    canvas.fillTriangle(tx0, ty0 - 2, tx1, ty1 - 2, tip_x, tip_y, white);
    canvas.drawLine(tx0 - 1, ty0 + 1, tip_x - 1, tip_y + 1, dark);
    canvas.drawLine(tx1 + 1, ty1 + 1, tip_x - 1, tip_y + 1, dark);
    canvas.drawRoundRect(bx, by, bw, bh, rad, dark);

    // Render crisp centered label once pop-in reaches readable size
    if (scale >= 0.72f) {
        canvas.setFont(font);
        canvas.setTextColor(dark, white);
        canvas.setTextDatum(lgfx::textdatum_t::middle_center);
        canvas.setClipRect(bx + 4, by + 2, bw - 8, bh - 4);
        canvas.drawString(balloon_text_.c_str(), bx + bw / 2, by + bh / 2);
        canvas.clearClipRect();
    }
}

void TelepresenceFace::render(M5Canvas& canvas, const TelepresenceFrameInput& in)
{
    const std::uint32_t now_ms = in.now_ms;
    const float dt_s = (last_frame_ms_ == 0)
                           ? 0.033f
                           : std::clamp(static_cast<float>(now_ms - last_frame_ms_) * 0.001f,
                                        0.005f, 0.12f);
    last_frame_ms_ = now_ms;

    // 1. Trigger Banzai re-launch, drum bounce, and sparkle bursts on sequence edges
    if (in.hand_trigger_seq != last_hand_trigger_seq_) {
        last_hand_trigger_seq_ = in.hand_trigger_seq;
        banzai_launch_ms_ = now_ms;
        banzai_launching_ = true;
        // Snap immediately back to the lower Idle rest pose so consecutive Voice/Crash
        // taps (e.g. ONE! -> TWO! -> THREE!) visibly shoot upward fresh every time!
        lh_x_ = 104.0f;
        lh_y_ = 212.0f;
        lh_ang_ = -0.26f;
        rh_x_ = 216.0f;
        rh_y_ = 212.0f;
        rh_ang_ = +0.26f;
        hand_scale_ = 1.0f;
    }
    if (in.drum_hit_seq != last_drum_seq_) {
        last_drum_seq_ = in.drum_hit_seq;
        const float pop = std::clamp(0.45f + 0.55f * in.drum_hit_vel, 0.4f, 1.0f);
        if (in.drum_hit_side < 0) {
            lh_drum_pop_ = std::max(lh_drum_pop_, pop);
        } else if (in.drum_hit_side > 0) {
            rh_drum_pop_ = std::max(rh_drum_pop_, pop);
        } else {
            lh_drum_pop_ = std::max(lh_drum_pop_, pop);
            rh_drum_pop_ = std::max(rh_drum_pop_, pop);
        }
    }
    if (in.sparkle_burst_seq != last_sparkle_seq_) {
        last_sparkle_seq_ = in.sparkle_burst_seq;
        spawn_particles(now_ms, in.sparkle_burst_level);
    }

    // 2. Smooth lip-sync & gaze (+ gentle idle saccade when external gaze is zero)
    const float target_mouth = std::clamp(in.mouth_open, 0.0f, 1.0f);
    const float mouth_alpha = (target_mouth > smooth_mouth_) ? 0.58f : 0.30f;
    smooth_mouth_ += (target_mouth - smooth_mouth_) * mouth_alpha;

    if (now_ms >= next_saccade_ms_) {
        next_saccade_ms_ = now_ms + 1800u + (next_rand() % 2800u);
        if ((next_rand() % 3u) == 0) {
            idle_gaze_x_ = 0.0f;
            idle_gaze_y_ = 0.0f;
        } else {
            idle_gaze_x_ = (static_cast<float>(static_cast<int>(next_rand() % 201u) - 100) / 100.0f) * 0.45f;
            idle_gaze_y_ = (static_cast<float>(static_cast<int>(next_rand() % 201u) - 100) / 100.0f) * 0.30f;
        }
    }
    const bool has_cmd_gaze = (std::fabs(in.gaze_h) > 0.01f || std::fabs(in.gaze_v) > 0.01f);
    const float target_gx = std::clamp(has_cmd_gaze ? in.gaze_h : idle_gaze_x_, -1.0f, 1.0f);
    const float target_gy = std::clamp(has_cmd_gaze ? in.gaze_v : idle_gaze_y_, -1.0f, 1.0f);
    smooth_gaze_x_ += (target_gx - smooth_gaze_x_) * 0.22f;
    smooth_gaze_y_ += (target_gy - smooth_gaze_y_) * 0.22f;

    // 3. Natural blinking (150 ms every 2.8 .. 5.8 s)
    float eye_open = 1.0f;
    if (!blinking_ && now_ms >= next_blink_ms_) {
        blinking_ = true;
        blink_start_ms_ = now_ms;
    }
    if (blinking_) {
        const std::uint32_t dt = now_ms - blink_start_ms_;
        constexpr std::uint32_t kBlinkDurationMs = 150;
        if (dt >= kBlinkDurationMs) {
            blinking_ = false;
            next_blink_ms_ = now_ms + 2800u + (next_rand() % 3000u);
            eye_open = 1.0f;
        } else {
            const float phase = static_cast<float>(dt) / static_cast<float>(kBlinkDurationMs);
            eye_open = std::fabs(1.0f - 2.0f * phase);
        }
    }

    // 4. Breathing phase
    const float breath_phase = std::sin(static_cast<float>(now_ms) * 0.0022f);
    const float breath = breath_phase * 2.5f;

    const auto& theme = face_color_theme(in.face_color_idx);
    const std::uint16_t bg = canvas.color565(theme.bg_r, theme.bg_g, theme.bg_b);
    const std::uint16_t fg = canvas.color565(theme.fg_r, theme.fg_g, theme.fg_b);
    const std::uint16_t blush = canvas.color565(255, 107, 157);
    const std::uint16_t soft_blush = canvas.color565(172, 72, 110);
    const std::uint16_t heart_col = canvas.color565(255, 100, 140);
    const std::uint16_t surprise_col = canvas.color565(255, 220, 60);
    const std::uint16_t anger_col = canvas.color565(255, 95, 95);
    const std::uint16_t sad_col = canvas.color565(115, 190, 255);
    const std::uint16_t doubt_col = canvas.color565(130, 215, 255);
    const std::uint16_t sparkle_gold = canvas.color565(253, 224, 71);

    const FaceStyle style = (static_cast<std::uint8_t>(in.face_style) <
                             static_cast<std::uint8_t>(FaceStyle::Count))
                                ? in.face_style
                                : FaceStyle::Classic;

    canvas.fillScreen(bg);

    // 5. Peripheral beat sparkles & music notes (behind accessories, hands & bubble)
    update_and_draw_particles(canvas, now_ms, dt_s);

    // 5b. Back-layer face variant accessories (cap, ribbon, headphones, ham ears, crown)
    draw_face_accessory_back(canvas, style, breath, in.hand_energy, fg, bg);

    // 6. Upper-right expression marks — suppressed whenever manga bubble is visible!
    // Shift slightly right when Mini Crown is active so it harmonizes cleanly with the perched crown.
    const int mark_dx = (style == FaceStyle::Crown) ? 10 : 0;
    const bool bubble_active = !balloon_text_.empty() && !balloon_done_ &&
                               (balloon_hold_ms_ == UINT32_MAX ||
                                (now_ms - balloon_start_ms_) < balloon_hold_ms_);
    const Expression expr = in.expression;
    if (!bubble_active) {
        if (expr == Expression::Happy) {
            const int hx = 278 + mark_dx;
            const int hy = 44;
            const float r = 12.0f + 1.8f * breath_phase;
            const int lobe_r = static_cast<int>(std::lround(r * 0.56f));
            const int lobe_dx = static_cast<int>(std::lround(r * 0.52f));
            const int lobe_dy = static_cast<int>(std::lround(r * 0.25f));
            const int tang_dx = lobe_dx + static_cast<int>(std::lround(lobe_r * 0.72f));
            const int tang_y = hy - lobe_dy + static_cast<int>(std::lround(lobe_r * 0.72f));
            const int tip_y = hy + static_cast<int>(std::lround(r * 1.15f));
            canvas.fillCircle(hx - lobe_dx, hy - lobe_dy, lobe_r, heart_col);
            canvas.fillCircle(hx + lobe_dx, hy - lobe_dy, lobe_r, heart_col);
            canvas.fillTriangle(hx - lobe_dx, hy - lobe_dy, hx + lobe_dx, hy - lobe_dy, hx, tip_y,
                                heart_col);
            canvas.fillTriangle(hx - tang_dx, tang_y, hx + tang_dx, tang_y, hx, tip_y, heart_col);
        } else if (expr == Expression::Surprised) {
            const int bob = static_cast<int>(std::lround(breath_phase * 2.0f));
            const int top_y = 24 + bob;
            const int bot_y = 48 + bob;
            const int dot_y = bot_y + 9;
            for (int bx : {269 + mark_dx, 287 + mark_dx}) {
                canvas.fillCircle(bx, top_y + 4, 4, surprise_col);
                canvas.fillTriangle(bx - 4, top_y + 4, bx + 4, top_y + 4, bx - 2, bot_y,
                                    surprise_col);
                canvas.fillTriangle(bx + 4, top_y + 4, bx + 2, bot_y, bx - 2, bot_y,
                                    surprise_col);
                canvas.fillCircle(bx, bot_y, 2, surprise_col);
                canvas.fillCircle(bx, dot_y, 4, surprise_col);
            }
        } else if (expr == Expression::Angry) {
            const int cx = 278 + mark_dx;
            const int cy = 46;
            const int rr = static_cast<int>(std::lround(11.0f + 2.5f * breath_phase));
            const int bar = std::max(6, (rr * 2) / 3);
            const int half_bar = bar / 2;
            canvas.fillRect(cx - half_bar, cy - rr, bar, rr * 2, anger_col);
            canvas.fillRect(cx - rr, cy - half_bar, rr * 2, bar, anger_col);
            if (bar > 4) {
                canvas.fillRect(cx - half_bar + 2, cy - rr, bar - 4, rr * 2, bg);
                canvas.fillRect(cx - rr, cy - half_bar + 2, rr * 2, bar - 4, bg);
            }
        } else if (expr == Expression::Sad) {
            const int cx = 274 + mark_dx;
            const int top_y = 14;
            const int h = static_cast<int>(std::lround(28.0f + std::fabs(4.0f * breath_phase)));
            canvas.fillRect(cx - 10, top_y, 3, h / 2, sad_col);
            canvas.fillRect(cx, top_y, 3, (h * 3) / 4, sad_col);
            canvas.fillRect(cx + 10, top_y, 3, h, sad_col);
        } else if (expr == Expression::Doubt) {
            const int bob = static_cast<int>(std::lround(breath_phase * 2.0f));
            const int qx = 278 + mark_dx;
            const int top_cy = 37 + bob;
            canvas.fillArc(qx, top_cy, 11, 6, 185.0f, 50.0f, doubt_col);
            canvas.fillCircle(qx - 8, top_cy - 1, 2, doubt_col);
            canvas.fillCircle(qx + 5, top_cy + 6, 2, doubt_col);
            canvas.fillTriangle(qx + 7, top_cy + 8, qx + 3, top_cy + 4, qx + 2, top_cy + 13,
                                doubt_col);
            canvas.fillTriangle(qx + 3, top_cy + 4, qx + 2, top_cy + 13, qx - 2, top_cy + 9,
                                doubt_col);
            canvas.fillCircle(qx, top_cy + 11, 2, doubt_col);
            canvas.fillRoundRect(qx - 2, top_cy + 11, 5, 7, 2, doubt_col);
            canvas.fillCircle(qx, top_cy + 25, 3, doubt_col);
        }
    }

    // 7. Eyes, eyebrows & cheeks (320x240 proportions with breathing room for top accessories)
    const int gx = static_cast<int>(std::lround(smooth_gaze_x_ * 12.0f));
    const int gy = static_cast<int>(std::lround(smooth_gaze_y_ * 8.0f + breath));

    const int lx = 98 + gx;
    const int rx = 222 + gx;
    const int ey = 106 + gy;
    const int eye_r = (expr == Expression::Surprised)
                          ? 13
                          : ((style == FaceStyle::Ham) ? 9 : 10);

    auto draw_eye = [&](int cx, int cy, bool is_screen_left) {
        if (expr == Expression::Happy) {
            canvas.fillCircle(cx, cy, eye_r + 2, fg);
            canvas.fillCircle(cx, cy + 5, eye_r + 1, bg);
            canvas.fillRect(cx - eye_r - 3, cy + 4, (eye_r + 3) * 2, eye_r + 4, bg);
            return;
        }
        const int half_h = std::max(1, static_cast<int>(std::lround(eye_r * eye_open)));
        if (half_h <= 2) {
            canvas.fillRoundRect(cx - eye_r, cy - 2, eye_r * 2, 4, 2, fg);
        } else {
            canvas.fillEllipse(cx, cy, eye_r, half_h, fg);
            if (expr == Expression::Sleepy) {
                canvas.fillRect(cx - eye_r - 1, cy - eye_r - 1, (eye_r + 1) * 2, eye_r + 1, bg);
            } else if (expr == Expression::Angry || expr == Expression::Sad) {
                const bool mask_left_corner =
                    (expr == Expression::Angry) ? !is_screen_left : is_screen_left;
                const int x2 = mask_left_corner ? (cx - eye_r - 1) : (cx + eye_r + 1);
                canvas.fillTriangle(cx - eye_r - 1, cy - eye_r - 1, cx + eye_r + 1,
                                    cy - eye_r - 1, x2, cy + 1, bg);
            } else if (expr == Expression::Doubt) {
                const int lid_h = is_screen_left ? (eye_r - 1) : (eye_r - 3);
                canvas.fillRect(cx - eye_r - 1, cy - eye_r - 1, (eye_r + 1) * 2, lid_h, bg);
            } else if (style == FaceStyle::Crown && eye_open > 0.45f) {
                // Cute kirakira sparkle highlight dots inside round eyes for Mini Crown
                canvas.fillCircle(cx + 4, cy - 4, 3, bg);
                canvas.fillCircle(cx - 3, cy + 3, 2, sparkle_gold);
            }
        }
    };

    if (style != FaceStyle::Sunglasses) {
        draw_eye(lx, ey, /*is_screen_left=*/true);
        draw_eye(rx, ey, /*is_screen_left=*/false);
    }

    auto draw_tilted_brow = [&](int cx, int cy, int w, int h, int dy_right_minus_left) {
        const int hw = w / 2;
        const int hh = h / 2;
        const int dy = dy_right_minus_left / 2;
        const int x1 = cx - hw;
        const int x2 = cx + hw;
        const int y1 = cy - dy;
        const int y2 = cy + dy;
        canvas.fillTriangle(x1, y1 - hh, x1, y1 + hh, x2, y2 - hh, fg);
        canvas.fillTriangle(x1, y1 + hh, x2, y2 - hh, x2, y2 + hh, fg);
    };

    if (expr == Expression::Angry) {
        draw_tilted_brow(lx, ey - 22, 34, 5, +10);
        draw_tilted_brow(rx, ey - 22, 34, 5, -10);
    } else if (expr == Expression::Sad) {
        draw_tilted_brow(lx, ey - 24, 32, 4, -9);
        draw_tilted_brow(rx, ey - 24, 32, 4, +9);
    }

    if (expr == Expression::Happy || style == FaceStyle::Ribbon || style == FaceStyle::Ham) {
        const std::uint16_t cheek_col = (expr == Expression::Happy) ? blush : soft_blush;
        canvas.fillEllipse(lx - 26, ey + 28, 14, 7, cheek_col);
        canvas.fillEllipse(rx + 26, ey + 28, 14, 7, cheek_col);
    }

    // 8. Rounded pill / expressive mouth (positioned cleanly above cartoon hands)
    const int mx = 160 + static_cast<int>(std::lround(smooth_gaze_x_ * 6.0f));
    const int my = 152 + static_cast<int>(std::lround(breath));

    const int min_w = 46;
    const int max_w = 82;
    const int min_h = 8;
    const int max_h = 38;

    const int mw = min_w + static_cast<int>(std::lround((max_w - min_w) * (1.0f - smooth_mouth_ * 0.35f)));
    const int mh = min_h + static_cast<int>(std::lround((max_h - min_h) * smooth_mouth_));

    if (style == FaceStyle::Mustache) {
        // Big handlebar mustache replaces the pill mouth; when speaking wide or Surprised,
        // subtly peek the open mouth underneath the bouncing mustache!
        if (expr == Expression::Surprised) {
            const int surp_rx = 13 + static_cast<int>(std::lround(5.0f * smooth_mouth_));
            const int surp_ry = 14 + static_cast<int>(std::lround(6.0f * smooth_mouth_));
            canvas.fillEllipse(mx, my + 12, surp_rx, surp_ry, fg);
        } else if (smooth_mouth_ > 0.12f) {
            const int peek_w = 24 + static_cast<int>(std::lround(18.0f * smooth_mouth_));
            const int peek_h = 8 + static_cast<int>(std::lround(16.0f * smooth_mouth_));
            const int peek_r = std::min(peek_w, peek_h) / 2;
            canvas.fillRoundRect(mx - peek_w / 2, my + 10 - peek_h / 2, peek_w, peek_h, peek_r, fg);
        }
    } else if (expr == Expression::Surprised) {
        const int surp_rx = 15 + static_cast<int>(std::lround(7.0f * smooth_mouth_));
        const int surp_ry = 21 + static_cast<int>(std::lround(8.0f * smooth_mouth_));
        canvas.fillEllipse(mx, my + 6, surp_rx, surp_ry, fg);
    } else if (style == FaceStyle::Ham && expr == Expression::Neutral && smooth_mouth_ <= 0.12f) {
        // Blue Hamham-style cute omega (ω) mouth when quiet/neutral; switches smoothly to pill on lip-sync
        draw_quad_bezier(canvas, static_cast<float>(mx - 16), static_cast<float>(my - 2),
                         static_cast<float>(mx - 8), static_cast<float>(my + 9),
                         static_cast<float>(mx), static_cast<float>(my), 2.5f, fg, 8);
        draw_quad_bezier(canvas, static_cast<float>(mx), static_cast<float>(my),
                         static_cast<float>(mx + 8), static_cast<float>(my + 9),
                         static_cast<float>(mx + 16), static_cast<float>(my - 2), 2.5f, fg, 8);
    } else if (expr == Expression::Sad && smooth_mouth_ < 0.22f) {
        canvas.fillEllipse(mx, my + 8, 24, 12, fg);
        canvas.fillEllipse(mx, my + 12, 22, 11, bg);
        canvas.fillRect(mx - 26, my + 8, 52, 16, bg);
    } else if (expr == Expression::Angry && smooth_mouth_ < 0.22f) {
        canvas.fillEllipse(mx, my + 6, 22, 9, fg);
        canvas.fillEllipse(mx, my + 11, 20, 8, bg);
        canvas.fillRect(mx - 24, my + 7, 48, 14, bg);
    } else if (expr == Expression::Doubt && smooth_mouth_ < 0.22f) {
        const int dmx = mx + 6;
        canvas.fillTriangle(dmx - 22, my + 2, dmx - 22, my - 3, dmx + 22, my - 5, fg);
        canvas.fillTriangle(dmx - 22, my + 2, dmx + 22, my - 5, dmx + 22, my, fg);
    } else {
        const int radius = std::min(mw, mh) / 2;
        canvas.fillRoundRect(mx - mw / 2, my - mh / 2, mw, mh, radius, fg);
    }

    // Advance beat phase before front accessories so Mustache bounce stays frame-accurate
    const float bpm = std::clamp(in.beat_bpm, 50.0f, 220.0f);
    const float energy = std::clamp(in.hand_energy, 0.0f, 1.0f);
    swing_phase_ += dt_s * (bpm / 60.0f) * kPi; // 1 half-cycle per beat
    if (swing_phase_ > 2.0f * kPi) swing_phase_ -= 2.0f * kPi;

    // 8b. Front-layer face accessories (DJ Sunglasses, Boston Glasses, Gentleman Mustache)
    draw_face_accessory_front(canvas, style, expr, lx, rx, ey, mx, my,
                              smooth_mouth_, energy, fg, bg);

    // 9. Animated white-outline cartoon hands (Idle / Swing / DrumBounce / Banzai)

    // Smooth drum pop decay
    lh_drum_pop_ *= std::pow(0.06f, dt_s);
    rh_drum_pop_ *= std::pow(0.06f, dt_s);
    if (lh_drum_pop_ < 0.02f) lh_drum_pop_ = 0.0f;
    if (rh_drum_pop_ < 0.02f) rh_drum_pop_ = 0.0f;

    // Default Idle 👐 pose: tilted slightly outward (±15 deg), resting gently below mouth
    constexpr float kIdleLx = 104.0f, kIdleRx = 216.0f, kIdleY = 212.0f, kIdleAng = 0.26f;
    float tgt_lx = kIdleLx, tgt_ly = kIdleY + breath * 1.4f, tgt_la = -kIdleAng - breath_phase * 0.05f;
    float tgt_rx = kIdleRx, tgt_ry = kIdleY + breath * 1.4f, tgt_ra = +kIdleAng + breath_phase * 0.05f;
    float tgt_scale = 1.0f;
    float hand_alpha = 0.28f;
    bool direct_banzai_rise = false;

    switch (in.hand_mode) {
    case HandMode::Banzai: {
        // Phase A (0..180ms): crisp ease-out upward launch from lower Idle rest pose,
        // sweeping slightly outward around mouth/eyes so consecutive presses shoot up fresh!
        // Phase B (>180ms): joyful energetic pump at raised Banzai peak.
        constexpr std::uint32_t kRiseMs = 180u;
        const std::uint32_t elapsed = now_ms - banzai_launch_ms_;
        if (banzai_launching_ && elapsed < kRiseMs) {
            const float t = static_cast<float>(elapsed) / static_cast<float>(kRiseMs);
            const float inv = 1.0f - t;
            const float ease = 1.0f - inv * inv * inv; // cubic ease-out
            const float arc_out = std::sin(t * kPi) * 10.0f;
            const float overshoot = std::sin(t * kPi) * 5.0f;

            lh_x_ = kIdleLx + (40.0f - kIdleLx) * ease - arc_out;
            lh_y_ = kIdleY + (104.0f - kIdleY) * ease - overshoot;
            lh_ang_ = -kIdleAng + (-0.34f + kIdleAng) * ease;

            rh_x_ = kIdleRx + (280.0f - kIdleRx) * ease + arc_out;
            rh_y_ = kIdleY + (104.0f - kIdleY) * ease - overshoot;
            rh_ang_ = +kIdleAng + (+0.34f - kIdleAng) * ease;

            hand_scale_ = 1.0f + (0.96f - 1.0f) * ease;
            direct_banzai_rise = true;
        } else {
            banzai_launching_ = false;
            const float pump = std::fabs(std::sin(swing_phase_ * 2.0f));
            tgt_lx = 40.0f - pump * 2.5f;
            tgt_ly = 110.0f - pump * 12.0f;
            tgt_la = -0.28f - pump * 0.12f;

            tgt_rx = 280.0f + pump * 2.5f;
            tgt_ry = 110.0f - pump * 12.0f;
            tgt_ra = +0.28f + pump * 0.12f;
            tgt_scale = 0.96f;
            hand_alpha = 0.42f;
        }
        break;
    }
    case HandMode::DrumBounce:
    case HandMode::Swing: {
        banzai_launching_ = false;
        const float sw = std::sin(swing_phase_);
        const float bob = std::fabs(std::cos(swing_phase_));
        const float amp = 0.35f + 0.65f * energy;
        const float sway_x = sw * (12.0f * amp);
        const float sway_y = -bob * (13.0f * amp);

        // Shift slightly outward on drum pop so raised fingers clear the mouth cleanly
        tgt_lx = 98.0f + sway_x - lh_drum_pop_ * 12.0f;
        tgt_ly = 210.0f + sway_y - lh_drum_pop_ * 26.0f;
        tgt_la = -0.26f + sw * (0.28f * amp) - lh_drum_pop_ * 0.22f;

        tgt_rx = 222.0f + sway_x + rh_drum_pop_ * 12.0f;
        tgt_ry = 210.0f + sway_y - rh_drum_pop_ * 26.0f;
        tgt_ra = +0.26f + sw * (0.28f * amp) + rh_drum_pop_ * 0.22f;
        hand_alpha = (lh_drum_pop_ > 0.3f || rh_drum_pop_ > 0.3f) ? 0.52f : 0.30f;
        break;
    }
    case HandMode::Idle:
    default: {
        banzai_launching_ = false;
        // Even in idle, honor momentary drum pops if the user taps a pad while stopped
        tgt_lx -= lh_drum_pop_ * 10.0f;
        tgt_rx += rh_drum_pop_ * 10.0f;
        tgt_ly -= lh_drum_pop_ * 24.0f;
        tgt_ry -= rh_drum_pop_ * 24.0f;
        tgt_la -= lh_drum_pop_ * 0.20f;
        tgt_ra += rh_drum_pop_ * 0.20f;
        hand_alpha = (lh_drum_pop_ > 0.3f || rh_drum_pop_ > 0.3f) ? 0.45f : 0.18f;
        break;
    }
    }

    if (!direct_banzai_rise) {
        lh_x_       += (tgt_lx - lh_x_) * hand_alpha;
        lh_y_       += (tgt_ly - lh_y_) * hand_alpha;
        lh_ang_     += (tgt_la - lh_ang_) * hand_alpha;
        rh_x_       += (tgt_rx - rh_x_) * hand_alpha;
        rh_y_       += (tgt_ry - rh_y_) * hand_alpha;
        rh_ang_     += (tgt_ra - rh_ang_) * hand_alpha;
        hand_scale_ += (tgt_scale - hand_scale_) * 0.30f;
    }

    // Screen-left hand has dir_sign = -1 (thumb points right/inward), screen-right has +1 (thumb points left/inward)
    if (in.hands_enabled) {
        draw_cartoon_hand(canvas, lh_x_, lh_y_, lh_ang_, hand_scale_, -1, fg, bg);
        draw_cartoon_hand(canvas, rh_x_, rh_y_, rh_ang_, hand_scale_, +1, fg, bg);
    }

    // 10. Manga-style upper-right pop-up speech bubble (drawn last over everything except HUD)
    draw_manga_bubble(canvas, now_ms);

    // 11. Bottom-centered brief ASCII HUD toast (face style / hands toggle)
    draw_hud_toast(canvas, now_ms);
}

}  // namespace stackchan::avatar
