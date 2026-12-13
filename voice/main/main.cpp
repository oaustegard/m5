// SPDX-License-Identifier: MIT
// Core2 push-to-talk voice assistant. Hold button A and speak: the microphone
// streams to a Cloudflare Worker over one WebSocket; the Worker answers with
// text (streamed onto the screen) and speech (played through the speaker).
// The protocol is in voice/README.md.
//
// Buttons (the three touch circles under the screen):
//   A (hold)    talk; up to 30 s per utterance
//   B           cancel: stop generating and speaking
//   C           reset the conversation and clear the screen
//   hold C 3 s  forget WiFi and start the setup access point
//   hold A while powering on: the same
//
// Threads:
//   app_main (UI)  reads the buttons and draws from a PSRAM canvas
//   capture        records the microphone and sends 100 ms binary frames
//   playback       feeds the ring buffer of received speech to the speaker
//   esp_websocket  the library's task: its event handler parses JSON, fills
//                  the ring buffer and updates the shared state
// The Core2's microphone and speaker share I2S pins, so only one is running
// at a time (audio_set()).
#include <M5Unified.h>
#include <atomic>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

extern "C" {
#include "provision.h"
}

static const char *TAG = "core2-voice";

#define SAMPLE_RATE 16000
#define MIC_FRAME_SAMPLES 1600                 // 100 ms
#define MAX_UTTERANCE_SAMPLES (30 * SAMPLE_RATE)  // 30 s
#define RING_BYTES (1 << 19)                   // 512 KiB = 16 s of 16 kHz s16le
#define PLAY_CHUNK_SAMPLES 2048                // 128 ms per playRaw
#define PLAY_BUFS 3
#define PLAY_PREBUFFER_BYTES 6400              // 200 ms before speech starts
#define PLAY_CHANNEL 0
#define SPEAKER_VOLUME 180
#define TEXT_MAX 8192                          // largest JSON control frame

// ---------------------------------------------------------------- shared state

enum assistant_state { AS_IDLE, AS_LISTENING, AS_THINKING, AS_SPEAKING };

static SemaphoreHandle_t lock;
static struct {
    char transcript[640];
    char reply[3072];
    char error[120];
    int astate;
    bool ws_up;
    int ws_status;  // HTTP status of the last refused handshake, 0 if none
    int level;      // microphone level 0..100 while listening
    int version;    // bumped on every change the screen should show
} sh;

static esp_websocket_client_handle_t ws;
static EventGroupHandle_t net_events;
#define NET_UP BIT0
static volatile int wifi_reason;

static char ws_url[256];
static char ws_key[160];
static char ws_headers[256];

static std::atomic<bool> talking;       // the UI: button A is down
static std::atomic<bool> talk_busy;     // the capture task is between start and stop
static std::atomic<bool> drop_audio;    // discard speech until the next thinking/speaking state
static std::atomic<bool> spk_busy;      // the playback task has speech queued or waiting

static void bump(void) { sh.version++; }

// Copies src to dst, cutting at a whole UTF-8 character.
static void copy_utf8(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((uint8_t)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static void set_error(const char *msg) {
    xSemaphoreTake(lock, portMAX_DELAY);
    copy_utf8(sh.error, sizeof sh.error, msg);
    bump();
    xSemaphoreGive(lock);
}

static void set_state(int s) {
    xSemaphoreTake(lock, portMAX_DELAY);
    if (sh.astate != s) {
        sh.astate = s;
        bump();
    }
    xSemaphoreGive(lock);
}

static void clear_text(void) {
    xSemaphoreTake(lock, portMAX_DELAY);
    sh.transcript[0] = sh.reply[0] = sh.error[0] = 0;
    bump();
    xSemaphoreGive(lock);
}

// ---------------------------------------------------------------- audio mode

// The microphone and speaker share pins on the Core2: M5Unified wants one
// ended before the other begins.
enum { AM_NONE, AM_MIC, AM_SPK };
static SemaphoreHandle_t audio_mx;
static int audio_am = AM_NONE;
static bool spk_in_use[PLAY_BUFS];

static bool audio_set(int want) {
    xSemaphoreTake(audio_mx, portMAX_DELAY);
    bool ok = true;
    if (audio_am != want) {
        if (audio_am == AM_SPK) {
            M5.Speaker.stop();
            M5.Speaker.end();
            for (bool &b : spk_in_use) b = false;  // end() dropped every queued request
        } else if (audio_am == AM_MIC) {
            M5.Mic.end();
        }
        audio_am = AM_NONE;
        if (want == AM_MIC) {
            ok = M5.Mic.begin();
        } else if (want == AM_SPK) {
            ok = M5.Speaker.begin();
            if (ok) {
                M5.Speaker.setVolume(SPEAKER_VOLUME);
                M5.Speaker.setAllChannelVolume(255);
            }
        }
        if (ok) audio_am = want;
    }
    xSemaphoreGive(audio_mx);
    return ok;
}

// ---------------------------------------------------------------- speech ring

// Single producer (the websocket task), single consumer (the playback task).
// The counters only grow; the capacity divides 2^32, so subtraction wraps right.
// Only whole samples (even byte counts) are ever committed.
static uint8_t *ring;
static std::atomic<uint32_t> ring_wr, ring_rd;
static std::atomic<bool> audio_end_flag;
static std::atomic<uint32_t> audio_end_pos;
static std::atomic<bool> flush_req;
static std::atomic<uint32_t> flush_to;

static inline uint32_t ring_fill(void) { return ring_wr.load(std::memory_order_acquire) - ring_rd.load(std::memory_order_acquire); }

// Called from the websocket task. Waits (backpressure on the TCP stream) when
// the ring is full; gives up after 5 s so a stuck speaker cannot wedge it.
static void ring_write(const uint8_t *p, size_t n) {
    int waited = 0;
    while (n > 0) {
        uint32_t free_bytes = RING_BYTES - ring_fill();
        if (free_bytes == 0) {
            if (waited >= 5000 || drop_audio.load()) return;
            vTaskDelay(pdMS_TO_TICKS(10));
            waited += 10;
            continue;
        }
        size_t k = n < free_bytes ? n : free_bytes;
        uint32_t w = ring_wr.load(std::memory_order_relaxed);
        for (size_t i = 0; i < k; i++) ring[(w + i) & (RING_BYTES - 1)] = p[i];
        ring_wr.store(w + k, std::memory_order_release);
        p += k;
        n -= k;
    }
}

// Asks the playback task to drop everything queued and buffered so far.
static void playback_flush(void) {
    flush_to.store(ring_wr.load());
    flush_req.store(true);
}

static int16_t *play_buf[PLAY_BUFS];

// Runs in the speaker task: the chunk's memory is ours again.
static void on_speaker_release(void *, const void *data, uint8_t) {
    for (int i = 0; i < PLAY_BUFS; i++) {
        if (data == play_buf[i]) spk_in_use[i] = false;
    }
}

static void playback_task(void *) {
    bool started = false;
    int next = 0;
    for (;;) {
        if (flush_req.exchange(false)) {
            xSemaphoreTake(audio_mx, portMAX_DELAY);
            if (audio_am == AM_SPK) {
                M5.Speaker.stop();
                vTaskDelay(pdMS_TO_TICKS(30));  // let the cut buffer's release arrive
                for (bool &b : spk_in_use) b = false;
            }
            xSemaphoreGive(audio_mx);
            ring_rd.store(flush_to.load());
            audio_end_flag.store(false);
            started = false;
            spk_busy.store(false);
        }
        uint32_t fill = ring_fill() & ~1u;
        bool ending = audio_end_flag.load(std::memory_order_acquire);
        if (ending && fill == 0 && !started) {  // an answer with no audio
            audio_end_flag.store(false);
            continue;
        }
        if (talking.load() || talk_busy.load() || (fill == 0 && !ending && !started)) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        if (!started && fill < PLAY_PREBUFFER_BYTES && !ending) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        if (!audio_set(AM_SPK)) {
            set_error("speaker failed to start");
            ring_rd.store(ring_wr.load());
            audio_end_flag.store(false);
            started = false;
            continue;
        }
        spk_busy.store(true);
        started = true;

        xSemaphoreTake(audio_mx, portMAX_DELAY);
        if (audio_am == AM_SPK) {
            // Queue chunks while the speaker has room: it holds two per channel.
            while (M5.Speaker.isPlaying(PLAY_CHANNEL) < 2 && !spk_in_use[next]) {
                fill = ring_fill() & ~1u;
                bool ending_now = audio_end_flag.load(std::memory_order_acquire);
                size_t want = PLAY_CHUNK_SAMPLES * 2;
                if (fill == 0) break;
                if (fill < want) {
                    // A short chunk only when nothing is queued behind it (the
                    // speaker would otherwise go silent) or the answer is over.
                    if (!ending_now && M5.Speaker.isPlaying(PLAY_CHANNEL) != 0) break;
                    want = fill;
                }
                uint32_t r = ring_rd.load(std::memory_order_relaxed);
                uint8_t *dst = (uint8_t *)play_buf[next];
                for (size_t i = 0; i < want; i++) dst[i] = ring[(r + i) & (RING_BYTES - 1)];
                spk_in_use[next] = true;
                if (!M5.Speaker.playRaw(play_buf[next], want / 2, SAMPLE_RATE, false, 1, PLAY_CHANNEL, false)) {
                    spk_in_use[next] = false;
                    break;
                }
                ring_rd.store(r + want, std::memory_order_release);
                next = (next + 1) % PLAY_BUFS;
            }
        }
        xSemaphoreGive(audio_mx);

        // The answer is over once the ring is empty and the speaker has played out.
        if (ending && ring_fill() < 2) {
            bool quiet = true;
            xSemaphoreTake(audio_mx, portMAX_DELAY);
            if (audio_am == AM_SPK) quiet = M5.Speaker.isPlaying(PLAY_CHANNEL) == 0;
            xSemaphoreGive(audio_mx);
            if (quiet && !flush_req.load()) {
                audio_end_flag.store(false);
                started = false;
                spk_busy.store(false);
                xSemaphoreTake(lock, portMAX_DELAY);
                if (sh.astate == AS_SPEAKING) sh.astate = AS_IDLE;
                bump();
                xSemaphoreGive(lock);
            }
        } else if (started && ring_fill() < 2) {
            // Ring empty mid-answer: if the speaker also drained, re-prebuffer.
            xSemaphoreTake(audio_mx, portMAX_DELAY);
            bool quiet = audio_am != AM_SPK || M5.Speaker.isPlaying(PLAY_CHANNEL) == 0;
            xSemaphoreGive(audio_mx);
            if (quiet) {
                started = false;
                if (!ending) spk_busy.store(false);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

// ---------------------------------------------------------------- websocket

static bool ws_ready(void) { return ws && esp_websocket_client_is_connected(ws); }

static bool ws_send_json(const char *json) {
    if (!ws_ready()) return false;
    return esp_websocket_client_send_text(ws, json, strlen(json), pdMS_TO_TICKS(2000)) >= 0;
}

static void handle_json(const char *text) {
    cJSON *root = cJSON_Parse(text);
    if (!root) {
        ESP_LOGW(TAG, "bad JSON from server");
        return;
    }
    const cJSON *type = cJSON_GetObjectItem(root, "type");
    const char *t = cJSON_IsString(type) ? type->valuestring : "";
    if (strcmp(t, "state") == 0) {
        const cJSON *s = cJSON_GetObjectItem(root, "state");
        const char *sv = cJSON_IsString(s) ? s->valuestring : "";
        int st = -1;
        if (strcmp(sv, "idle") == 0) st = AS_IDLE;
        else if (strcmp(sv, "listening") == 0) st = AS_LISTENING;
        else if (strcmp(sv, "thinking") == 0) st = AS_THINKING;
        else if (strcmp(sv, "speaking") == 0) st = AS_SPEAKING;
        if (st == AS_THINKING || st == AS_SPEAKING) drop_audio.store(false);  // new speech may follow
        if (st >= 0) set_state(st);
    } else if (strcmp(t, "transcript") == 0) {
        const cJSON *x = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(x)) {
            xSemaphoreTake(lock, portMAX_DELAY);
            copy_utf8(sh.transcript, sizeof sh.transcript, x->valuestring);
            bump();
            xSemaphoreGive(lock);
        }
    } else if (strcmp(t, "reply") == 0) {
        const cJSON *x = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(x)) {
            xSemaphoreTake(lock, portMAX_DELAY);
            size_t len = strlen(sh.reply), add = strlen(x->valuestring);
            if (len + add >= sizeof sh.reply) {
                // Full: drop the oldest half, from a character boundary.
                size_t cut = sizeof sh.reply / 2;
                while (cut < len && ((uint8_t)sh.reply[cut] & 0xC0) == 0x80) cut++;
                memmove(sh.reply, sh.reply + cut, len - cut + 1);
                len -= cut;
                if (add >= sizeof sh.reply - len) {
                    add = sizeof sh.reply - len - 1;
                    // A piece cut at the limit must not leave half a character.
                    while (add > 0 && ((uint8_t)x->valuestring[add] & 0xC0) == 0x80) add--;
                }
            }
            memcpy(sh.reply + len, x->valuestring, add);
            sh.reply[len + add] = 0;
            bump();
            xSemaphoreGive(lock);
        }
    } else if (strcmp(t, "reply_end") == 0) {
        xSemaphoreTake(lock, portMAX_DELAY);
        bump();
        xSemaphoreGive(lock);
    } else if (strcmp(t, "audio_end") == 0) {
        if (!drop_audio.load()) {
            audio_end_pos.store(ring_wr.load());
            audio_end_flag.store(true, std::memory_order_release);
        }
    } else if (strcmp(t, "error") == 0) {
        const cJSON *x = cJSON_GetObjectItem(root, "message");
        set_error(cJSON_IsString(x) ? x->valuestring : "server error");
    }
    cJSON_Delete(root);
}

static void ws_handler(void *, esp_event_base_t, int32_t id, void *event_data) {
    auto *e = (esp_websocket_event_data_t *)event_data;
    // State owned by this task: the frame being assembled and a leftover byte
    // of an odd-length audio frame.
    static char text[TEXT_MAX + 1];
    static size_t text_len;
    static bool text_skip;
    static uint8_t cur_op;  // 1 text, 2 binary: what a continuation (op 0) belongs to
    static uint8_t carry;
    static bool have_carry;

    switch (id) {
        case WEBSOCKET_EVENT_CONNECTED:
            text_len = 0;
            have_carry = false;
            xSemaphoreTake(lock, portMAX_DELAY);
            sh.ws_up = true;
            sh.ws_status = 0;
            bump();
            xSemaphoreGive(lock);
            ESP_LOGI(TAG, "websocket connected");
            break;
        case WEBSOCKET_EVENT_ERROR:
            if (e->error_handle.esp_ws_handshake_status_code) {
                xSemaphoreTake(lock, portMAX_DELAY);
                sh.ws_status = e->error_handle.esp_ws_handshake_status_code;
                bump();
                xSemaphoreGive(lock);
                ESP_LOGW(TAG, "websocket handshake refused: HTTP %d", sh.ws_status);
            }
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            have_carry = false;
            text_len = 0;
            xSemaphoreTake(lock, portMAX_DELAY);
            sh.ws_up = false;
            bump();
            xSemaphoreGive(lock);
            ESP_LOGW(TAG, "websocket closed");
            break;
        case WEBSOCKET_EVENT_DATA: {
            // Ping/pong and close frames are not for us. (On whatsapp/ a PONG
            // once leaked into the data stream and broke its framing.)
            if (e->op_code == 0x09 || e->op_code == 0x0A || e->op_code == 0x08) return;
            if (e->data_len <= 0 && e->payload_len != 0) return;
            if (e->op_code == 0x1 || e->op_code == 0x2) cur_op = e->op_code;
            else if (e->op_code != 0x0) return;
            const uint8_t *p = (const uint8_t *)e->data_ptr;
            size_t n = (size_t)e->data_len;

            if (cur_op == 0x2) {
                // The same leaked-PONG bytes (8a 00) tagged as binary: not audio.
                if (e->payload_offset == 0 && e->payload_len == 2 && n == 2 && p[0] == 0x8A && p[1] == 0x00) return;
                // An odd byte left over from the previous frame pairs with this
                // frame's first byte: the stream is continuous PCM.
                if (drop_audio.load()) {
                    have_carry = false;
                    return;
                }
                if (have_carry && n > 0) {
                    uint8_t pair[2] = {carry, p[0]};
                    ring_write(pair, 2);
                    p++;
                    n--;
                    have_carry = false;
                }
                if (n & 1) {
                    carry = p[n - 1];
                    have_carry = true;
                    n--;
                }
                if (n) ring_write(p, n);
                return;
            }

            // Text: pieces arrive in order; a new message starts at op 1, offset 0.
            if (e->op_code == 0x1 && e->payload_offset == 0) {
                text_len = 0;
                text_skip = e->payload_len > TEXT_MAX;
                if (text_skip) ESP_LOGW(TAG, "dropping %d byte text frame", e->payload_len);
            }
            if (text_skip) return;
            if (text_len + n > TEXT_MAX) {
                text_skip = true;
                return;
            }
            memcpy(text + text_len, p, n);
            text_len += n;
            if (e->fin && (e->payload_offset + e->data_len >= e->payload_len)) {
                text[text_len] = 0;
                text_len = 0;
                handle_json(text);
            }
            break;
        }
        default:
            break;
    }
}

static bool ws_setup(void) {
    if (!provision_voice_load(ws_url, sizeof ws_url, ws_key, sizeof ws_key)) return false;
    // Strip a trailing newline or space a hand-typed key may carry.
    ws_key[strcspn(ws_key, " \r\n\t")] = 0;
    snprintf(ws_headers, sizeof ws_headers, "Authorization: Bearer %s\r\n", ws_key);
    memset(ws_key, 0, sizeof ws_key);
    esp_websocket_client_config_t cfg = {};
    cfg.uri = ws_url;
    cfg.headers = ws_headers;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 4096;
    cfg.task_stack = 6144;
    cfg.network_timeout_ms = 10000;
    cfg.reconnect_timeout_ms = 3000;  // auto-reconnect stays on
    // A WebSocket ping every 20 s keeps the connection open through
    // Cloudflare and NATs. A missing PONG is not fatal (the library would
    // drop the connection), because a TCP failure is noticed on its own and a
    // leaked PONG is filtered in ws_handler.
    cfg.ping_interval_sec = 20;
    cfg.disable_pingpong_discon = true;
    ws = esp_websocket_client_init(&cfg);
    if (!ws) return false;
    esp_websocket_register_events(ws, WEBSOCKET_EVENT_ANY, ws_handler, NULL);
    return esp_websocket_client_start(ws) == ESP_OK;
}

// ---------------------------------------------------------------- capture

static QueueHandle_t mic_done;
static TaskHandle_t capture_handle;

static void on_mic_release(void *, void *data, size_t) {
    xQueueSend(mic_done, &data, 0);  // the capture task owns the buffer again
}

static void capture_task(void *) {
    static int16_t *bufs[3];
    for (auto &b : bufs) b = (int16_t *)heap_caps_malloc(MIC_FRAME_SAMPLES * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        talk_busy.store(true);
        bool bad_mic = false;
        if (!audio_set(AM_MIC)) {
            set_error("microphone failed to start");
            bad_mic = true;
        } else if (!ws_send_json("{\"type\":\"start\"}")) {
            set_error("not connected");
            bad_mic = true;
        }
        if (bad_mic) {
            audio_set(AM_NONE);
            talking.store(false);
            set_state(AS_IDLE);
            talk_busy.store(false);
            continue;
        }
        set_state(AS_LISTENING);

        // Two buffers in flight while a third is being sent: record() is
        // asynchronous and the release callback hands each buffer back.
        xQueueReset(mic_done);
        int inflight = 0;
        for (int i = 0; i < 2; i++) {
            if (M5.Mic.record(bufs[i], MIC_FRAME_SAMPLES, SAMPLE_RATE)) inflight++;
        }
        int16_t *spare = bufs[2];
        size_t total = 0;
        bool capped = false;
        int idle_waits = 0;
        while (inflight > 0) {
            int16_t *d;
            if (xQueueReceive(mic_done, &d, pdMS_TO_TICKS(200)) != pdTRUE) {
                if (++idle_waits > 10) break;  // the microphone stopped delivering
                continue;
            }
            idle_waits = 0;
            inflight--;
            total += MIC_FRAME_SAMPLES;
            if (total >= MAX_UTTERANCE_SAMPLES) capped = true;
            if (talking.load() && !capped && spare && M5.Mic.record(spare, MIC_FRAME_SAMPLES, SAMPLE_RATE)) {
                inflight++;
                spare = nullptr;
            }
            int peak = 0;
            for (int i = 0; i < MIC_FRAME_SAMPLES; i += 4) {
                int v = d[i] < 0 ? -d[i] : d[i];
                if (v > peak) peak = v;
            }
            if (ws_ready()) esp_websocket_client_send_bin(ws, (const char *)d, MIC_FRAME_SAMPLES * 2, pdMS_TO_TICKS(2000));
            if (!spare) spare = d;
            xSemaphoreTake(lock, portMAX_DELAY);
            int lv = peak * 100 / 12000;  // speech peaks around a third of full scale
            sh.level = lv > 100 ? 100 : lv;
            bump();
            xSemaphoreGive(lock);
        }
        ws_send_json("{\"type\":\"stop\"}");
        audio_set(AM_NONE);
        talking.store(false);
        xSemaphoreTake(lock, portMAX_DELAY);
        sh.level = 0;
        if (sh.astate == AS_LISTENING) sh.astate = AS_THINKING;
        bump();
        xSemaphoreGive(lock);
        if (capped) set_error("30 s limit: sent what I heard");
        talk_busy.store(false);
    }
}

// ---------------------------------------------------------------- screen

static M5Canvas canvas(&M5.Display);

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

struct line_t {
    uint16_t off, len;
};

// Word-wraps text to maxw pixels with the canvas's current font. Returns the
// number of lines (at most max_lines; the text beyond is ignored).
static int wrap(M5Canvas &c, const char *text, int maxw, line_t *out, int max_lines) {
    int n = 0;
    size_t i = 0, len = strlen(text);
    size_t start = 0, last_space = (size_t)-1;
    int w = 0;
    int w_at_space = 0;
    while (i < len && n < max_lines) {
        size_t cl = 1;
        uint8_t b = (uint8_t)text[i];
        if (b >= 0xF0) cl = 4;
        else if (b >= 0xE0) cl = 3;
        else if (b >= 0xC0) cl = 2;
        if (i + cl > len) cl = len - i;
        if (b == '\n') {
            out[n++] = {(uint16_t)start, (uint16_t)(i - start)};
            start = i + 1;
            last_space = (size_t)-1;
            w = 0;
            i++;
            continue;
        }
        char tmp[5] = {0};
        memcpy(tmp, text + i, cl);
        int cw = c.textWidth(tmp);
        if (w + cw > maxw && i > start) {
            size_t brk = i;
            size_t next = i;
            if (last_space != (size_t)-1 && last_space > start) {
                brk = last_space;       // break at the space, which is dropped
                next = last_space + 1;
            }
            out[n++] = {(uint16_t)start, (uint16_t)(brk - start)};
            start = next;
            // Re-measure what carried over to the new line.
            w = 0;
            last_space = (size_t)-1;
            for (size_t k = start; k < i;) {
                uint8_t kb = (uint8_t)text[k];
                size_t kl = kb >= 0xF0 ? 4 : kb >= 0xE0 ? 3 : kb >= 0xC0 ? 2 : 1;
                char kt[5] = {0};
                memcpy(kt, text + k, kl);
                w += c.textWidth(kt);
                if (kb == ' ') last_space = k;
                k += kl;
            }
            (void)w_at_space;
            if (n >= max_lines) break;
        }
        if (b == ' ') last_space = i;
        w += cw;
        i += cl;
    }
    if (n < max_lines && (start < len || n == 0)) out[n++] = {(uint16_t)start, (uint16_t)(len - start)};
    return n;
}

static void draw_lines(M5Canvas &c, const char *text, const line_t *lines, int first, int count, int x, int y, int lh) {
    char buf[200];
    for (int i = 0; i < count; i++) {
        const line_t &l = lines[first + i];
        size_t n = l.len < sizeof buf - 1 ? l.len : sizeof buf - 1;
        memcpy(buf, text + l.off, n);
        buf[n] = 0;
        c.drawString(buf, x, y + i * lh);
    }
}

static const char *state_name(int s) {
    switch (s) {
        case AS_LISTENING: return "listening";
        case AS_THINKING: return "thinking";
        case AS_SPEAKING: return "speaking";
        default: return "idle";
    }
}

static uint16_t state_color(int s) {
    switch (s) {
        case AS_LISTENING: return TFT_RED;
        case AS_THINKING: return TFT_YELLOW;
        case AS_SPEAKING: return TFT_GREEN;
        default: return 0x7BEF;
    }
}

struct view_t {
    char transcript[sizeof sh.transcript];
    char reply[sizeof sh.reply];
    char error[sizeof sh.error];
    int astate, level, ws_status;
    bool ws_up, wifi_up, speaking;
};

static void draw(const view_t &v) {
    auto &c = canvas;
    c.fillScreen(TFT_BLACK);
    c.setTextDatum(top_left);

    // Status bar: WiFi and server on the left, assistant state on the right.
    c.fillRect(0, 0, 320, 22, 0x2104);
    c.setFont(&fonts::efontJA_12);
    c.fillCircle(10, 11, 4, v.wifi_up ? TFT_GREEN : TFT_RED);
    c.setTextColor(0xC618);
    c.drawString("WiFi", 18, 4);
    c.fillCircle(66, 11, 4, v.ws_up ? TFT_GREEN : (v.wifi_up ? TFT_ORANGE : TFT_RED));
    char sv[40];
    if (v.ws_up) snprintf(sv, sizeof sv, "server");
    else if (v.ws_status) snprintf(sv, sizeof sv, "refused (%d)", v.ws_status);
    else snprintf(sv, sizeof sv, "connecting");
    c.drawString(sv, 74, 4);
    c.setTextDatum(top_right);
    c.setTextColor(state_color(v.astate));
    c.drawString(state_name(v.astate), 314, 4);
    c.fillCircle(320 - 14 - c.textWidth(state_name(v.astate)) - 6, 11, 4, state_color(v.astate));
    c.setTextDatum(top_left);

    // Microphone level while listening.
    c.fillRect(0, 24, 320, 5, 0x1082);
    if (v.astate == AS_LISTENING) {
        int w = 320 * v.level / 100;
        c.fillRect(0, 24, w, 5, v.level > 85 ? TFT_RED : TFT_GREEN);
    }

    c.setFont(&fonts::efontJA_14);
    int lh = c.fontHeight() + 2;
    const int top = 34, bottom = 206;
    static line_t tl[24], rl[256];
    int tn = wrap(c, v.transcript, 308, tl, 24);
    int rn = wrap(c, v.reply, 308, rl, 256);
    int max_rows = (bottom - top) / lh;
    int t_show = tn < 3 ? tn : 3;
    if (v.reply[0] && t_show > max_rows - 2) t_show = max_rows > 2 ? max_rows - 2 : 0;
    int y = top;
    if (t_show > 0) {
        c.setTextColor(0x8410);  // grey
        draw_lines(c, v.transcript, tl, tn - t_show, t_show, 6, y, lh);
        y += t_show * lh + 2;
        if (rn > 0 && v.reply[0]) {
            c.drawFastHLine(6, y, 308, 0x2945);
            y += 4;
        }
    }
    int rows = (bottom - y) / lh;
    if (v.reply[0] && rows > 0) {
        int show = rn < rows ? rn : rows;
        c.setTextColor(TFT_WHITE);
        draw_lines(c, v.reply, rl, rn - show, show, 6, y, lh);  // the tail stays in view
    } else if (!v.transcript[0] && !v.error[0]) {
        c.setTextColor(0x5AEB);
        c.setTextDatum(top_center);
        c.drawString(!v.wifi_up ? "Joining WiFi..." : !v.ws_up ? "Connecting to the server..." : "Hold A and speak", 160, 90);
        c.setTextDatum(top_left);
    }

    if (v.error[0]) {
        c.setFont(&fonts::efontJA_12);
        c.setTextColor(TFT_RED);
        c.fillRect(0, 207, 320, 17, 0x1000);
        char buf[96];
        copy_utf8(buf, sizeof buf, v.error);
        while (strlen(buf) > 3 && c.textWidth(buf) > 308) {
            size_t n = strlen(buf) - 1;
            while (n > 0 && ((uint8_t)buf[n] & 0xC0) == 0x80) n--;
            buf[n] = 0;
        }
        c.drawString(buf, 6, 209);
    }

    // Button hints over the touch circles.
    c.setFont(&fonts::efontJA_10);
    c.setTextDatum(middle_center);
    c.setTextColor(v.astate == AS_LISTENING ? TFT_RED : 0x7BEF);
    c.drawString("hold: talk", 53, 232);
    c.setTextColor(0x7BEF);
    c.drawString("cancel", 160, 232);
    c.drawString("reset", 267, 232);
    c.pushSprite(0, 0);
}

// ---------------------------------------------------------------- wifi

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
    esp_wifi_set_ps(WIFI_PS_NONE);  // audio frames go out at once, not at the next beacon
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
    d.drawString("or: voice/tools/setup.py", 160, 205);
    provision_run();  // never returns
}

static void forget_wifi_and_restart(void) {
    screen("Forgetting WiFi", "restarting...");
    provision_clear();
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

// ---------------------------------------------------------------- main

extern "C" void app_main(void) {
    auto cfg = M5.config();
    M5.begin(cfg);  // the Core2's default rotation (0) is landscape
    screen("Voice", "Starting...");

    // The microphone: 16 kHz mono. (Pins come from M5Unified's Core2 preset.)
    auto mc = M5.Mic.config();
    mc.sample_rate = SAMPLE_RATE;
    mc.stereo = false;
    M5.Mic.config(mc);
    // Neither the microphone nor the speaker runs until audio_set() starts one.
    M5.Mic.end();
    M5.Speaker.end();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    net_events = xEventGroupCreate();
    provision_serial_start();  // WIFI and VOICE lines work in every state below

    // Holding A as the device powers on forgets WiFi. (Touch buttons need a
    // few polls before they report a touch that began before boot.)
    for (int i = 0; i < 15; i++) {
        M5.update();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (M5.BtnA.isPressed()) forget_wifi_and_restart();

    lock = xSemaphoreCreateMutex();
    audio_mx = xSemaphoreCreateMutex();
    mic_done = xQueueCreate(4, sizeof(void *));

    char ssid[33] = {0}, pass[65] = {0};
    if (!provision_load(ssid, sizeof ssid, pass, sizeof pass)) start_setup_ap();

    char url[256], key[160];
    if (!provision_voice_load(url, sizeof url, key, sizeof key)) {
        memset(key, 0, sizeof key);
        screen("Server not set up", "On the Mac, with the Core2 plugged in:", "python3 voice/tools/setup.py --url wss://...",
               TFT_ORANGE);
        for (;;) {
            M5.update();
            if (M5.BtnC.pressedFor(3000)) forget_wifi_and_restart();
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    memset(key, 0, sizeof key);

    screen("Joining WiFi", ssid);
    wifi_join(ssid, pass);
    int64_t deadline = esp_timer_get_time() + 30 * 1000000LL;
    while (!(xEventGroupGetBits(net_events) & NET_UP)) {
        M5.update();
        if (M5.BtnC.pressedFor(3000)) forget_wifi_and_restart();
        if (esp_timer_get_time() > deadline) {
            char why[48];
            const char *t = wifi_reason_text(wifi_reason);
            if (t) {
                snprintf(why, sizeof why, "%s: %s", ssid, t);
            } else {
                snprintf(why, sizeof why, "%s (reason %d)", ssid, wifi_reason);
            }
            screen("Can't join WiFi", why, "hold C 3 s to change network", TFT_ORANGE);
            deadline = esp_timer_get_time() + 10 * 1000000LL;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    canvas.setPsram(true);
    canvas.setColorDepth(16);
    ring = (uint8_t *)heap_caps_malloc(RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    for (auto &b : play_buf) b = (int16_t *)heap_caps_malloc(PLAY_CHUNK_SAMPLES * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    bool bufs_ok = ring != NULL;
    for (auto b : play_buf) bufs_ok = bufs_ok && b != NULL;
    if (!canvas.createSprite(320, 240) || !bufs_ok) {
        screen("Out of memory", "PSRAM buffers failed", nullptr, TFT_RED);
        for (;;) vTaskDelay(portMAX_DELAY);
    }

    M5.Speaker.setBufferReleaseCallback(NULL, on_speaker_release);
    M5.Mic.setBufferReleaseCallback(NULL, on_mic_release);
    xTaskCreate(playback_task, "playback", 4096, NULL, 4, NULL);
    xTaskCreate(capture_task, "capture", 4096, NULL, 4, &capture_handle);
    if (!ws_setup()) set_error("cannot start the websocket client");

    static view_t v;
    int drawn_version = -1;
    bool drawn_wifi = false, drawn_speaking = false;
    int64_t last_draw_us = 0, buzz_until_us = 0;
    for (;;) {
        M5.update();
        int64_t now = esp_timer_get_time();

        if (M5.BtnA.wasPressed() && !talking.load() && !talk_busy.load()) {
            if (!ws_ready()) {
                set_error("not connected to the server");
            } else {
                clear_text();
                drop_audio.store(true);  // anything still arriving belongs to the last answer
                playback_flush();
                set_state(AS_LISTENING);
                talking.store(true);
                xTaskNotifyGive(capture_handle);
                M5.Power.setVibration(160);  // a short buzz: the press is felt before the mic is up
                buzz_until_us = now + 60000;
            }
        }
        if (M5.BtnA.wasReleased()) talking.store(false);
        if (M5.BtnB.wasPressed() && !talking.load()) {
            ws_send_json("{\"type\":\"cancel\"}");
            drop_audio.store(true);
            playback_flush();
            set_state(AS_IDLE);
        }
        if (M5.BtnC.wasReleased() && !talking.load()) {
            ws_send_json("{\"type\":\"reset\"}");
            drop_audio.store(true);
            playback_flush();
            clear_text();
            set_state(AS_IDLE);
        }
        if (M5.BtnC.pressedFor(3000)) forget_wifi_and_restart();
        if (buzz_until_us && now > buzz_until_us) {
            M5.Power.setVibration(0);
            buzz_until_us = 0;
        }

        bool wifi_up = xEventGroupGetBits(net_events) & NET_UP;
        bool speaking = spk_busy.load();
        xSemaphoreTake(lock, portMAX_DELAY);
        int version = sh.version;
        bool listening = sh.astate == AS_LISTENING;
        bool need = version != drawn_version || wifi_up != drawn_wifi || speaking != drawn_speaking ||
                    now - last_draw_us > (listening ? 80000 : 1000000);
        if (need) {
            memcpy(v.transcript, sh.transcript, sizeof v.transcript);
            memcpy(v.reply, sh.reply, sizeof v.reply);
            memcpy(v.error, sh.error, sizeof v.error);
            v.astate = sh.astate;
            v.level = sh.level;
            v.ws_status = sh.ws_status;
            v.ws_up = sh.ws_up;
        }
        xSemaphoreGive(lock);
        if (need) {
            v.wifi_up = wifi_up;
            v.speaking = speaking;
            if (v.astate == AS_IDLE && speaking) v.astate = AS_SPEAKING;  // audio is still draining
            draw(v);
            drawn_version = version;
            drawn_wifi = wifi_up;
            drawn_speaking = speaking;
            last_draw_us = now;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
