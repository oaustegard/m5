// SPDX-License-Identifier: MIT
// Core2 Spotify remote: shows what Spotify is playing on any of your devices
// (the cover, title and artist) and controls it through the Spotify Web API.
// The Core2 plays no audio itself.
//
// Buttons (the three touch circles under the screen):
//   A         back to the start of the track; twice quickly: previous track
//   B         play / pause
//   C         next track
//   hold A 3 s  forget WiFi and start the setup access point
//
// Threads: the UI task (app_main) reads the buttons and draws; the net task
// makes every HTTP call. Commands go to the net task through a queue, and the
// player state and cover come back under a mutex.
#include <M5Unified.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"

extern "C" {
#include "provision.h"
#include "spotify.h"
}

static const char *TAG = "core2-spotify";

#define POLL_PLAYING_MS 3000  // while something plays
#define POLL_IDLE_MS 6000     // paused or nothing playing
#define POLL_AFTER_CMD_MS 700 // Spotify takes a moment to reflect a command
#define DOUBLE_PRESS_MS 600   // second press of A within this is "previous"
#define ART 160               // cover size on screen

// ---------------------------------------------------------------- shared state

enum ui_status { ST_STARTING, ST_OK, ST_NO_CREDS, ST_AUTH, ST_OFFLINE };

static SemaphoreHandle_t lock;
static struct {
    sp_state now;
    int64_t sampled_us;  // when now.progress_ms was true
    ui_status status;
    uint8_t *art;  // a new cover for the UI task to decode; it frees it
    size_t art_len;
    bool art_none;  // the new track has no cover
    char toast[64];
    int64_t toast_until_us;
    int version;  // bumped on every change the screen should show
} shared;

static QueueHandle_t cmds;

static void toast(const char *msg) {
    snprintf(shared.toast, sizeof shared.toast, "%s", msg);
    shared.toast_until_us = esp_timer_get_time() + 3000000;
    shared.version++;
}

// ---------------------------------------------------------------- net task

static void net_task(void *) {
    char art_url[sizeof shared.now.art_url] = "";
    int64_t next_poll = 0;
    bool playing = false;
    for (;;) {
        int wait_ms = (int)((next_poll - esp_timer_get_time()) / 1000);
        sp_cmd cmd;
        if (wait_ms > 0 && xQueueReceive(cmds, &cmd, pdMS_TO_TICKS(wait_ms)) == pdTRUE) {
            if (cmd == SP_PLAY || cmd == SP_PAUSE) cmd = playing ? SP_PAUSE : SP_PLAY;  // B toggles
            sp_err e = sp_command(cmd);
            xSemaphoreTake(lock, portMAX_DELAY);
            if (e == SP_OK) {
                if (cmd == SP_PLAY || cmd == SP_PAUSE) {
                    playing = cmd == SP_PLAY;
                    shared.now.playing = playing;
                    shared.now.progress_ms += (esp_timer_get_time() - shared.sampled_us) / 1000;
                    shared.sampled_us = esp_timer_get_time();
                    shared.version++;
                } else if (cmd == SP_RESTART) {
                    shared.now.progress_ms = 0;
                    shared.sampled_us = esp_timer_get_time();
                    shared.version++;
                }
            } else if (e == SP_NO_DEVICE) {
                toast("No active Spotify device");
            } else if (e == SP_PREMIUM) {
                toast("Spotify refused (Premium needed?)");
            } else if (e == SP_RATE) {
                toast("Spotify says slow down");
            } else if (e == SP_AUTH) {
                shared.status = ST_AUTH;
                shared.version++;
            } else {
                toast("Command failed");
            }
            xSemaphoreGive(lock);
            next_poll = esp_timer_get_time() + POLL_AFTER_CMD_MS * 1000LL;
            continue;
        }

        sp_state s;
        sp_err e = sp_poll(&s);
        int64_t now = esp_timer_get_time();
        if (e == SP_RATE) {
            int ra = sp_retry_after();
            next_poll = now + (ra > 0 ? ra : 10) * 1000000LL;
            continue;
        }
        if (e != SP_OK) {
            xSemaphoreTake(lock, portMAX_DELAY);
            ui_status st = e == SP_AUTH ? ST_AUTH : ST_OFFLINE;
            if (shared.status != st) {
                shared.status = st;
                shared.version++;
            }
            xSemaphoreGive(lock);
            next_poll = now + (e == SP_AUTH ? 60000 : POLL_IDLE_MS) * 1000LL;
            continue;
        }
        playing = s.playing;

        // A new cover: download it before showing the new track, so title and
        // art change together.
        uint8_t *art = NULL;
        size_t art_len = 0;
        bool art_changed = strcmp(s.art_url, art_url) != 0;
        if (art_changed && s.art_url[0]) art = sp_fetch(s.art_url, &art_len);

        xSemaphoreTake(lock, portMAX_DELAY);
        bool changed = shared.status != ST_OK || s.active != shared.now.active || s.playing != shared.now.playing ||
                       strcmp(s.id, shared.now.id) != 0 || strcmp(s.title, shared.now.title) != 0 ||
                       strcmp(s.device, shared.now.device) != 0;
        shared.now = s;
        shared.sampled_us = now;
        shared.status = ST_OK;
        if (art_changed) {
            free(shared.art);
            shared.art = art;
            shared.art_len = art_len;
            shared.art_none = art == NULL;
            changed = true;
            strcpy(art_url, art || !s.art_url[0] ? s.art_url : "");  // retry a failed download next poll
        }
        if (changed) shared.version++;
        xSemaphoreGive(lock);
        next_poll = now + (s.playing ? POLL_PLAYING_MS : POLL_IDLE_MS) * 1000LL;
    }
}

// ---------------------------------------------------------------- screen

static M5Canvas canvas(&M5.Display);
static M5Canvas cover(&M5.Display);
static bool have_cover;

static void screen(const char *title, const char *line1 = nullptr, const char *line2 = nullptr,
                   uint16_t color = TFT_WHITE) {
    auto &d = M5.Display;
    d.startWrite();
    d.fillScreen(TFT_BLACK);
    d.setTextDatum(top_center);
    d.setTextColor(color, TFT_BLACK);
    d.setFont(&fonts::FreeSansBold12pt7b);
    d.drawString(title, d.width() / 2, 70);
    d.setFont(&fonts::FreeSans9pt7b);
    d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    if (line1) d.drawString(line1, d.width() / 2, 120);
    if (line2) d.drawString(line2, d.width() / 2, 150);
    d.endWrite();
}

// Draws text at (x, y) with the current datum, cut to fit max_w with "..."
// (whole UTF-8 characters only).
static void draw_fit(M5Canvas &c, const char *text, int x, int y, int max_w) {
    char buf[200];
    snprintf(buf, sizeof buf, "%s", text);
    if (c.textWidth(buf) > max_w) {
        size_t n = strlen(buf);
        for (;;) {
            while (n > 0 && ((uint8_t)buf[n - 1] & 0xC0) == 0x80) n--;  // continuation bytes
            if (n > 0) n--;                                             // the lead byte
            while (n > 0 && buf[n - 1] == ' ') n--;
            if (n == 0) break;
            strcpy(buf + n, "...");
            if (c.textWidth(buf) <= max_w) break;
        }
    }
    c.drawString(buf, x, y);
}

static void fmt_time(char *out, size_t cap, int64_t ms) {
    int s = (int)(ms / 1000);
    snprintf(out, cap, "%d:%02d", s / 60, s % 60);
}

// The three button hints along the bottom edge, over the touch circles.
static void draw_hints(M5Canvas &c, bool playing) {
    const uint16_t col = 0x7BEF;  // grey
    int y = 233;
    // A: bar and left triangle
    int x = 53;
    c.fillRect(x - 8, y - 5, 2, 10, col);
    c.fillTriangle(x + 6, y - 5, x + 6, y + 5, x - 4, y, col);
    // B: pause bars while playing, a play triangle while paused
    x = 160;
    if (playing) {
        c.fillRect(x - 5, y - 5, 3, 10, col);
        c.fillRect(x + 2, y - 5, 3, 10, col);
    } else {
        c.fillTriangle(x - 4, y - 5, x - 4, y + 5, x + 6, y, col);
    }
    // C: right triangle and bar
    x = 267;
    c.fillTriangle(x - 6, y - 5, x - 6, y + 5, x + 4, y, col);
    c.fillRect(x + 6, y - 5, 2, 10, col);
}

static void draw(const sp_state &s, int64_t progress_ms, ui_status st, const char *toast_msg) {
    auto &c = canvas;
    c.fillScreen(TFT_BLACK);
    c.setTextDatum(top_center);

    if (st == ST_AUTH || st == ST_OFFLINE || st == ST_STARTING || !s.active) {
        c.setFont(&fonts::FreeSansBold12pt7b);
        c.setTextColor(st == ST_AUTH ? TFT_ORANGE : TFT_WHITE);
        const char *title = st == ST_AUTH       ? "Spotify sign-in failed"
                            : st == ST_OFFLINE  ? "Can't reach Spotify"
                            : st == ST_STARTING ? "Connecting..."
                                                : "Nothing playing";
        c.drawString(title, 160, 80);
        c.setFont(&fonts::FreeSans9pt7b);
        c.setTextColor(TFT_LIGHTGREY);
        if (st == ST_AUTH) {
            c.drawString("Run spotify/tools/setup.py", 160, 125);
            c.drawString("on the Mac to sign in again", 160, 148);
        } else if (st == ST_OK) {
            c.drawString("Start Spotify on any device", 160, 125);
        } else if (st == ST_OFFLINE) {
            c.drawString("Retrying...", 160, 125);
        }
    } else {
        if (have_cover) {
            cover.pushSprite(&c, (320 - ART) / 2, 4);
        } else {
            c.fillRect((320 - ART) / 2, 4, ART, ART, 0x2104);
            c.setFont(&fonts::FreeSansBold24pt7b);
            c.setTextColor(0x4208);
            c.setTextDatum(middle_center);
            c.drawString("?", 160, 4 + ART / 2);
            c.setTextDatum(top_center);
        }
        // Paused: dim bars over the left margin, so it reads from across the room.
        if (!s.playing) {
            c.fillRect(30, 60, 8, 40, TFT_WHITE);
            c.fillRect(44, 60, 8, 40, TFT_WHITE);
        }
        // Where it plays, small, in the right margin.
        if (s.device[0]) {
            c.setFont(&fonts::efontJA_10);
            c.setTextColor(0x7BEF);
            c.setTextDatum(top_left);
            draw_fit(c, s.device, (320 + ART) / 2 + 6, 8, (320 - ART) / 2 - 10);
            c.setTextDatum(top_center);
        }
        // efont carries Latin, Greek, Cyrillic and CJK glyphs.
        c.setFont(&fonts::efontJA_16_b);
        c.setTextColor(TFT_WHITE);
        draw_fit(c, s.title, 160, 170, 308);
        c.setFont(&fonts::efontJA_14);
        c.setTextColor(TFT_LIGHTGREY);
        draw_fit(c, s.artist, 160, 190, 308);

        // Progress
        if (s.duration_ms > 0) {
            int64_t p = progress_ms < s.duration_ms ? progress_ms : s.duration_ms;
            int bx = 44, bw = 232, by = 213;
            c.fillRect(bx, by, bw, 3, 0x39E7);
            c.fillRect(bx, by, (int)(bw * p / s.duration_ms), 3, 0x1DB9 /* Spotify green-ish */);
            char t[12];
            c.setFont(&fonts::efontJA_10);
            c.setTextColor(0x7BEF);
            c.setTextDatum(middle_right);
            fmt_time(t, sizeof t, p);
            c.drawString(t, bx - 4, by + 1);
            c.setTextDatum(middle_left);
            fmt_time(t, sizeof t, s.duration_ms);
            c.drawString(t, bx + bw + 4, by + 1);
            c.setTextDatum(top_center);
        }
        draw_hints(c, s.playing);
    }

    if (toast_msg) {
        c.setFont(&fonts::FreeSans9pt7b);
        int w = c.textWidth(toast_msg) + 20;
        c.fillRoundRect(160 - w / 2, 96, w, 30, 6, TFT_ORANGE);
        c.setTextColor(TFT_BLACK);
        c.setTextDatum(middle_center);
        c.drawString(toast_msg, 160, 111);
        c.setTextDatum(top_center);
    }
    c.pushSprite(0, 0);
}

static void decode_cover(const uint8_t *jpg, size_t len) {
    if (!jpg) {
        have_cover = false;
        return;
    }
    cover.fillScreen(TFT_BLACK);
    // Covers are square; Spotify's middle size is 300 px. Scale to fit ART.
    int w = 0, h = 0;
    // The JPEG SOF0/SOF2 marker carries the size; read it to pick the scale.
    for (size_t i = 2; i + 9 < len; i++) {
        if (jpg[i] == 0xFF && (jpg[i + 1] == 0xC0 || jpg[i + 1] == 0xC2)) {
            h = jpg[i + 5] << 8 | jpg[i + 6];
            w = jpg[i + 7] << 8 | jpg[i + 8];
            break;
        }
    }
    float scale = w > 0 ? (float)ART / (w > h ? w : h) : (float)ART / 300;
    have_cover = cover.drawJpg(jpg, len, 0, 0, ART, ART, 0, 0, scale, scale);
    if (!have_cover) ESP_LOGW(TAG, "cover: JPEG decode failed (%u bytes, %dx%d)", (unsigned)len, w, h);
}

// ---------------------------------------------------------------- wifi

static EventGroupHandle_t net_events;
#define NET_UP BIT0
static volatile int wifi_reason;

static const char *wifi_reason_text(int r) {
    switch (r) {
        case WIFI_REASON_NO_AP_FOUND:
            return "network not found (2.4 GHz only)";
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_MIC_FAILURE:
        case WIFI_REASON_CONNECTION_FAIL:
            return "wrong password?";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            return "unsupported security mode";
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return "signal too weak";
        default:
            return nullptr;
    }
}

static void wifi_handler(void *, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        auto *e = (wifi_event_sta_disconnected_t *)data;
        if (e->reason != wifi_reason) ESP_LOGW(TAG, "wifi disconnected, reason %d", e->reason);
        wifi_reason = e->reason;
        xEventGroupClearBits(net_events, NET_UP);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(net_events, NET_UP);
    }
}

static void wifi_join(const char *ssid, const char *pass) {
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_handler, NULL);
    wifi_config_t wc = {};
    strncpy((char *)wc.sta.ssid, ssid, sizeof wc.sta.ssid);
    strncpy((char *)wc.sta.password, pass, sizeof wc.sta.password);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);  // commands go out at once, not at the next beacon
    esp_wifi_connect();
}

static void start_setup_ap(void) {
    auto &d = M5.Display;
    d.fillScreen(TFT_WHITE);
    d.qrcode("WIFI:T:nopass;S:" PROVISION_AP_SSID ";;", 10, 10, 140, 1);
    d.setTextColor(TFT_BLACK, TFT_WHITE);
    d.setTextDatum(top_left);
    d.setFont(&fonts::FreeSans9pt7b);
    d.drawString("WiFi setup", 160, 20);
    d.drawString("1. Join network", 160, 60);
    d.drawString(PROVISION_AP_SSID, 160, 80);
    d.drawString("2. Open", 160, 115);
    d.drawString("192.168.4.1", 160, 135);
    d.drawString("3. Enter your WiFi", 160, 170);
    d.drawString("or: tools/setup.py", 160, 205);
    provision_run();  // never returns
}

// ---------------------------------------------------------------- main

extern "C" void app_main(void) {
    auto cfg = M5.config();
    M5.begin(cfg);  // the Core2's default rotation (0) is landscape
    screen("Spotify", "Starting...");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    net_events = xEventGroupCreate();
    provision_serial_start();  // WIFI and SPOTIFY lines work in every state below

    char ssid[33] = {0}, pass[65] = {0};
    if (!provision_load(ssid, sizeof ssid, pass, sizeof pass)) start_setup_ap();

    if (!sp_init()) {
        screen("Spotify not set up", "On the Mac, with the Core2 plugged in:", "python3 spotify/tools/setup.py",
               TFT_ORANGE);
        for (;;) {
            M5.update();
            if (M5.BtnA.pressedFor(3000)) {
                provision_clear();
                esp_restart();
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    screen("Joining WiFi", ssid);
    wifi_join(ssid, pass);
    int64_t deadline = esp_timer_get_time() + 30 * 1000000LL;
    while (!(xEventGroupGetBits(net_events) & NET_UP)) {
        M5.update();
        if (M5.BtnA.pressedFor(3000)) {
            provision_clear();
            esp_restart();
        }
        if (esp_timer_get_time() > deadline) {
            char why[48];
            const char *t = wifi_reason_text(wifi_reason);
            if (t) {
                snprintf(why, sizeof why, "%s: %s", ssid, t);
            } else {
                snprintf(why, sizeof why, "%s (reason %d)", ssid, wifi_reason);
            }
            screen("Can't join WiFi", why, "hold A 3 s to change network", TFT_ORANGE);
            deadline = esp_timer_get_time() + 10 * 1000000LL;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    canvas.setPsram(true);
    canvas.setColorDepth(16);
    cover.setPsram(true);
    cover.setColorDepth(16);
    if (!canvas.createSprite(320, 240) || !cover.createSprite(ART, ART)) {
        screen("Out of memory", "PSRAM sprites failed", nullptr, TFT_RED);
        for (;;) vTaskDelay(portMAX_DELAY);
    }

    lock = xSemaphoreCreateMutex();
    cmds = xQueueCreate(8, sizeof(sp_cmd));
    shared.status = ST_STARTING;
    xTaskCreatePinnedToCore(net_task, "net", 8192, NULL, 5, NULL, 0);

    int drawn_version = -1;
    int64_t last_a_us = 0, last_draw_us = 0, buzz_until_us = 0;
    bool toast_shown = false;
    sp_state s = {};
    int64_t sampled_us = 0;
    ui_status st = ST_STARTING;
    for (;;) {
        M5.update();
        int64_t now = esp_timer_get_time();

        sp_cmd cmd;
        bool have_cmd = false;
        if (M5.BtnA.wasPressed()) {
            cmd = now - last_a_us < DOUBLE_PRESS_MS * 1000LL ? SP_PREVIOUS : SP_RESTART;
            last_a_us = cmd == SP_PREVIOUS ? 0 : now;
            have_cmd = true;
        } else if (M5.BtnB.wasPressed()) {
            cmd = SP_PLAY;  // the net task turns it into play or pause
            have_cmd = true;
        } else if (M5.BtnC.wasPressed()) {
            cmd = SP_NEXT;
            have_cmd = true;
        }
        if (have_cmd) {
            // A short buzz, so a press is felt before Spotify answers.
            M5.Power.setVibration(160);
            buzz_until_us = now + 60000;
            xQueueSend(cmds, &cmd, 0);
        }
        if (buzz_until_us && now > buzz_until_us) {
            M5.Power.setVibration(0);
            buzz_until_us = 0;
        }
        if (M5.BtnA.pressedFor(3000)) {
            provision_clear();
            esp_restart();
        }

        // Take what the net task has.
        uint8_t *art = NULL;
        size_t art_len = 0;
        bool art_update = false;
        char toast_msg[sizeof shared.toast] = "";
        xSemaphoreTake(lock, portMAX_DELAY);
        int version = shared.version;
        if (version != drawn_version) {
            s = shared.now;
            sampled_us = shared.sampled_us;
            st = shared.status;
        }
        if (shared.art || shared.art_none) {
            art = shared.art;
            art_len = shared.art_len;
            art_update = true;
            shared.art = NULL;
            shared.art_none = false;
        }
        bool toast_on = now < shared.toast_until_us;
        if (toast_on) strcpy(toast_msg, shared.toast);
        xSemaphoreGive(lock);

        if (art_update) {
            decode_cover(art, art_len);
            free(art);
        }
        // Redraw on a change, when a toast comes or goes, and once a second
        // for the progress bar while playing.
        bool tick = s.playing && now - last_draw_us > 1000000;
        if (version != drawn_version || art_update || toast_on != toast_shown || tick) {
            int64_t progress = s.progress_ms + (s.playing ? (now - sampled_us) / 1000 : 0);
            draw(s, progress, st, toast_on ? toast_msg : nullptr);
            drawn_version = version;
            toast_shown = toast_on;
            last_draw_us = now;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
