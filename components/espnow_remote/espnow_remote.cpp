// SPDX-FileCopyrightText: 2026 Kenta IDA <fuga@fugafuga.org>
// SPDX-License-Identifier: BSL-1.0

#include "espnow_remote/espnow_remote.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace stackchan::espnow {

namespace {

constexpr const char* kTag = "espnow-rx";

std::uint8_t g_receiver_id = 1;
PoseHandler g_pose_handler;
BeatHandler g_beat_handler;

std::uint8_t g_send_target_id = 0;
bool g_sender_ready = false;

bool g_transport_up = false;
int g_transport_channel = 0;

std::uint8_t g_self_mac[6] = {};
char g_self_label[4] = {'0', '0', '0', '0'};
std::atomic<std::uint32_t> g_pending_scan_nonce{0};
std::atomic<std::uint8_t> g_announce_face_style{0};
std::atomic<std::uint8_t> g_announce_face_color{0};
esp_timer_handle_t g_announce_timer = nullptr;

static const uint8_t s_broadcast_mac[ESP_NOW_ETH_ALEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

void on_announce_timer_cb(void*)
{
    if (!g_transport_up) return;
    beat_disco_packet_t resp = {};
    resp.magic[0] = BEAT_DISCO_MAGIC_0;
    resp.magic[1] = BEAT_DISCO_MAGIC_1;
    resp.type = BEAT_DISCO_SCAN_ANNOUNCE;
    resp.version = BEAT_DISCO_VERSION;
    resp.scan_nonce = g_pending_scan_nonce.load(std::memory_order_relaxed);
    std::memcpy(resp.mac, g_self_mac, sizeof(resp.mac));
    std::memcpy(resp.label, g_self_label, sizeof(resp.label));
    resp.face_style = g_announce_face_style.load(std::memory_order_relaxed);
    resp.face_color = g_announce_face_color.load(std::memory_order_relaxed);

    const esp_err_t e = esp_now_send(s_broadcast_mac, reinterpret_cast<const uint8_t*>(&resp), sizeof(resp));
    ESP_LOGI(kTag, "[SC:DISCO] sent SCAN_ANNOUNCE SC-%.4s nonce=0x%08lx err=%s",
             g_self_label, static_cast<unsigned long>(resp.scan_nonce), esp_err_to_name(e));
}

// ネイティブ ESP-NOW 受信コールバック (ESP-IDF 5.0+)
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 1)
void on_native_recv(const esp_now_recv_info_t* recv_info, const uint8_t* data, int size)
#else
void on_native_recv(const uint8_t* addr, const uint8_t* data, int size)
#endif
{
    if (!data || size <= 0) return;

    int8_t rssi = 0;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 1)
    if (recv_info && recv_info->rx_ctrl) {
        rssi = static_cast<int8_t>(recv_info->rx_ctrl->rssi);
    }
#endif

    // 1. BeatDance パケット (16バイト固定, magic 0xBD, 0x01)
    if (size == sizeof(beat_dance_packet_t) && data[0] == BEAT_DANCE_MAGIC_0 && data[1] == BEAT_DANCE_MAGIC_1) {
        beat_dance_packet_t pkt;
        std::memcpy(&pkt, data, sizeof(pkt));

        bool match = (pkt.target_id == 0 || pkt.target_id == g_receiver_id);
        static std::int64_t s_last_env_log_us = 0;
        const std::int64_t now_us = esp_timer_get_time();
        const bool is_env = (pkt.event_type == BEAT_EVENT_ENVELOPE);
        if (!is_env || (now_us - s_last_env_log_us) >= 1000000) {
            if (is_env) s_last_env_log_us = now_us;
            ESP_LOGI(kTag, "[SC:RX_BEAT] seq=%u type=%u part=%u note=%u vel=%u bpm=%.1f rssi=%d match=%s",
                     pkt.seq_num, pkt.event_type, pkt.part_id, pkt.note_number, pkt.velocity,
                     pkt.bpm_x10 / 10.0f, static_cast<int>(rssi), match ? "YES" : "NO");
        }

        if (match && g_beat_handler) {
            g_beat_handler(pkt, rssi);
        }
        return;
    }

    // 1b. Step 6 Discovery パケット (20バイト固定, magic 0xBD, 0xD1)
    //     Must be checked BEFORE the 8-byte Pose fallback below.
    if (size == sizeof(beat_disco_packet_t) && data[0] == BEAT_DISCO_MAGIC_0 && data[1] == BEAT_DISCO_MAGIC_1) {
        beat_disco_packet_t disco;
        std::memcpy(&disco, data, sizeof(disco));
        if (disco.type == BEAT_DISCO_SCAN_REQ && g_announce_timer != nullptr) {
            g_pending_scan_nonce.store(disco.scan_nonce, std::memory_order_relaxed);
            // Non-blocking MAC-seeded jitter (15..120ms) to avoid multi-unit RF collision
            const std::uint32_t seed = (static_cast<std::uint32_t>(g_self_mac[4]) * 31u)
                                     + (static_cast<std::uint32_t>(g_self_mac[5]) * 17u)
                                     + static_cast<std::uint32_t>(esp_timer_get_time() & 0x3Fu);
            const std::uint32_t jitter_ms = 15u + (seed % 106u);
            (void)esp_timer_stop(g_announce_timer);
            (void)esp_timer_start_once(g_announce_timer, static_cast<std::uint64_t>(jitter_ms) * 1000ULL);
        }
        return;
    }

    // 2. 公式リモコン互換 8バイト ポーズパケット
    if (size >= 8) {
        const uint8_t tid = data[0];
        if (tid != 0 && tid != g_receiver_id) {
            return; // 他機宛
        }
        Pose pose;
        pose.target_id = tid;
        pose.yaw = static_cast<std::int16_t>(data[1] | (data[2] << 8));
        pose.pitch = static_cast<std::int16_t>(data[3] | (data[4] << 8));
        pose.speed = static_cast<std::int16_t>(data[5] | (data[6] << 8));
        pose.laser = data[7];
        pose.rssi = rssi;

        if (g_pose_handler) {
            g_pose_handler(pose);
        }
        return;
    }

    ESP_LOGD(kTag, "Unknown packet size=%d ignored", size);
}

tl::expected<void, esp_err_t> wifi_init_fixed_channel(int ch)
{
    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return tl::unexpected(e);
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return tl::unexpected(e);
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if ((e = esp_wifi_init(&cfg)) != ESP_OK) return tl::unexpected(e);
    if ((e = esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK) return tl::unexpected(e);
    if ((e = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK) return tl::unexpected(e);
    if ((e = esp_wifi_start()) != ESP_OK) return tl::unexpected(e);

    esp_wifi_set_promiscuous(true);
    if ((e = esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE)) != ESP_OK) return tl::unexpected(e);
    esp_wifi_set_promiscuous(false);
    return {};
}

tl::expected<void, esp_err_t> ensure_transport(int ch)
{
    if (g_transport_up) {
        if (ch != g_transport_channel) {
            ESP_LOGW(kTag, "transport already up on ch %d; ignoring request for ch %d",
                     g_transport_channel, ch);
        }
        return {};
    }

    if (auto r = wifi_init_fixed_channel(ch); !r) {
        ESP_LOGE(kTag, "wifi init failed: %s", esp_err_to_name(r.error()));
        return r;
    }

    esp_err_t e = esp_now_init();
    if (e != ESP_OK) {
        ESP_LOGE(kTag, "esp_now_init failed: %s", esp_err_to_name(e));
        return tl::unexpected(e);
    }

    e = esp_now_register_recv_cb(on_native_recv);
    if (e != ESP_OK) {
        ESP_LOGE(kTag, "esp_now_register_recv_cb failed: %s", esp_err_to_name(e));
        return tl::unexpected(e);
    }

    // ブロードキャストピアを登録
    esp_now_peer_info_t peer = {};
    peer.channel = ch;
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    std::memcpy(peer.peer_addr, s_broadcast_mac, ESP_NOW_ETH_ALEN);
    e = esp_now_add_peer(&peer);
    if (e != ESP_OK && e != ESP_ERR_ESPNOW_EXIST) {
        ESP_LOGW(kTag, "esp_now_add_peer broadcast failed: %s", esp_err_to_name(e));
    }

    // Step 6: Cache Wi-Fi STA MAC & 4-char uppercase suffix + create one-shot announce timer
    esp_read_mac(g_self_mac, ESP_MAC_WIFI_STA);
    char lbl[8] = {};
    std::snprintf(lbl, sizeof(lbl), "%02X%02X", g_self_mac[4], g_self_mac[5]);
    std::memcpy(g_self_label, lbl, 4);
    if (!g_announce_timer) {
        esp_timer_create_args_t targs = {};
        targs.callback = &on_announce_timer_cb;
        targs.arg = nullptr;
        targs.dispatch_method = ESP_TIMER_TASK;
        targs.name = "sc_disco";
        esp_err_t te = esp_timer_create(&targs, &g_announce_timer);
        if (te != ESP_OK) {
            ESP_LOGW(kTag, "esp_timer_create(sc_disco) failed: %s", esp_err_to_name(te));
        }
    }

    g_transport_up = true;
    g_transport_channel = ch;
    return {};
}

}  // namespace

tl::expected<void, esp_err_t> start(const ReceiverConfig& cfg, PoseHandler on_pose, BeatHandler on_beat)
{
    const int ch = std::clamp<int>(cfg.channel, 1, 13);
    g_receiver_id = cfg.receiver_id;
    g_pose_handler = std::move(on_pose);
    g_beat_handler = std::move(on_beat);

    ESP_LOGI(kTag, "ESP-NOW receiver: channel=%d receiver_id=%u", ch, g_receiver_id);
    if (auto r = ensure_transport(ch); !r) return r;

    std::uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY);
    ESP_LOGI(kTag, "[SC:BOOT] listening as " MACSTR " on channel %d (id %u)", MAC2STR(mac), ch, g_receiver_id);
    return {};
}

void set_beat_handler(BeatHandler on_beat)
{
    g_beat_handler = std::move(on_beat);
}

void set_announce_meta(std::uint8_t face_style, std::uint8_t face_color)
{
    g_announce_face_style.store(face_style, std::memory_order_relaxed);
    g_announce_face_color.store(face_color, std::memory_order_relaxed);
}

tl::expected<void, esp_err_t> start_sender(const SenderConfig& cfg)
{
    const int ch = std::clamp<int>(cfg.channel, 1, 13);
    g_send_target_id = cfg.target_id;

    ESP_LOGI(kTag, "ESP-NOW sender: channel=%d target_id=%u", ch, g_send_target_id);
    if (auto r = ensure_transport(ch); !r) return r;
    g_sender_ready = true;

    std::uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY);
    ESP_LOGI(kTag, "broadcasting as " MACSTR " on channel %d (target %u)", MAC2STR(mac), ch,
             g_send_target_id);
    return {};
}

esp_err_t send(std::int16_t yaw, std::int16_t pitch, std::int16_t speed, std::uint8_t laser)
{
    if (!g_sender_ready) return ESP_ERR_INVALID_STATE;
    std::uint8_t pkt[8];
    pkt[0] = g_send_target_id;
    pkt[1] = static_cast<std::uint8_t>(yaw & 0xFF);
    pkt[2] = static_cast<std::uint8_t>((yaw >> 8) & 0xFF);
    pkt[3] = static_cast<std::uint8_t>(pitch & 0xFF);
    pkt[4] = static_cast<std::uint8_t>((pitch >> 8) & 0xFF);
    pkt[5] = static_cast<std::uint8_t>(speed & 0xFF);
    pkt[6] = static_cast<std::uint8_t>((speed >> 8) & 0xFF);
    pkt[7] = laser;
    return esp_now_send(s_broadcast_mac, pkt, sizeof(pkt));
}

}  // namespace stackchan::espnow
