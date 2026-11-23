// SPDX-License-Identifier: MIT
#include "spotify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "spotify";

static char client_id[65];
static char refresh_token[401];
static char access_token[400];
static int64_t access_expires_us;
static int retry_after_s;
static int last_status;

// The API connection stays open between requests (keep-alive), so a poll
// costs one request instead of a TLS handshake.
static esp_http_client_handle_t api;

typedef struct {
    char *buf;
    int cap, len;
} body_t;

static esp_err_t on_event(esp_http_client_event_t *e) {
    body_t *b = (body_t *)e->user_data;
    if (e->event_id == HTTP_EVENT_ON_HEADER && strcasecmp(e->header_key, "Retry-After") == 0) {
        retry_after_s = atoi(e->header_value);
    } else if (e->event_id == HTTP_EVENT_ON_DATA && b && b->buf) {
        if (b->len + e->data_len >= b->cap) {
            int cap = b->cap * 2;
            while (b->len + e->data_len >= cap) cap *= 2;
            char *n = heap_caps_realloc(b->buf, cap, MALLOC_CAP_SPIRAM);
            if (!n) return ESP_FAIL;
            b->buf = n;
            b->cap = cap;
        }
        memcpy(b->buf + b->len, e->data, e->data_len);
        b->len += e->data_len;
        b->buf[b->len] = 0;
    }
    return ESP_OK;
}

static void body_init(body_t *b, int cap) {
    b->buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    b->cap = b->buf ? cap : 0;
    b->len = 0;
    if (b->buf) b->buf[0] = 0;
}

static esp_http_client_handle_t client_new(const char *url, body_t *b) {
    esp_http_client_config_t c = {
        .url = url,
        .event_handler = on_event,
        .user_data = b,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .keep_alive_enable = true,
    };
    return esp_http_client_init(&c);
}

bool sp_init(void) {
    nvs_handle_t h;
    if (nvs_open("spotify", NVS_READONLY, &h) != ESP_OK) return false;
    size_t a = sizeof client_id, r = sizeof refresh_token;
    bool ok = nvs_get_str(h, "client_id", client_id, &a) == ESP_OK &&
              nvs_get_str(h, "refresh", refresh_token, &r) == ESP_OK && client_id[0] && refresh_token[0];
    nvs_close(h);
    return ok;
}

// Exchanges the refresh token for an access token. Spotify may rotate the
// refresh token as it does so (it does for PKCE clients); the new one is
// saved, since the old one stops working.
static sp_err refresh(void) {
    if (!client_id[0]) return SP_NO_CREDS;
    char form[600];
    snprintf(form, sizeof form, "grant_type=refresh_token&refresh_token=%s&client_id=%s", refresh_token, client_id);
    body_t b;
    body_init(&b, 2048);
    esp_http_client_handle_t c = client_new("https://accounts.spotify.com/api/token", &b);
    esp_http_client_set_method(c, HTTP_METHOD_POST);
    esp_http_client_set_header(c, "Content-Type", "application/x-www-form-urlencoded");
    esp_http_client_set_post_field(c, form, strlen(form));
    esp_err_t err = esp_http_client_perform(c);
    int status = err == ESP_OK ? esp_http_client_get_status_code(c) : 0;
    esp_http_client_cleanup(c);
    last_status = status;
    sp_err res = SP_OK;
    if (status != 200) {
        ESP_LOGW(TAG, "token refresh: %s status %d %.200s", esp_err_to_name(err), status, b.buf ? b.buf : "");
        // 400 invalid_grant: the token was revoked or already rotated away.
        res = status == 400 || status == 401 ? SP_AUTH : status == 429 ? SP_RATE : SP_NET;
    } else {
        cJSON *j = cJSON_Parse(b.buf);
        const char *at = cJSON_GetStringValue(cJSON_GetObjectItem(j, "access_token"));
        const char *rt = cJSON_GetStringValue(cJSON_GetObjectItem(j, "refresh_token"));
        cJSON *exp = cJSON_GetObjectItem(j, "expires_in");
        if (at && strlen(at) < sizeof access_token) {
            strcpy(access_token, at);
            int secs = cJSON_IsNumber(exp) ? exp->valueint : 3600;
            access_expires_us = esp_timer_get_time() + (int64_t)(secs - 120) * 1000000;
            ESP_LOGI(TAG, "access token valid for %d s", secs);
        } else {
            res = SP_HTTP;
        }
        if (rt && strcmp(rt, refresh_token) != 0 && strlen(rt) < sizeof refresh_token) {
            strcpy(refresh_token, rt);
            nvs_handle_t h;
            if (nvs_open("spotify", NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_str(h, "refresh", refresh_token);
                nvs_commit(h);
                nvs_close(h);
            }
            ESP_LOGI(TAG, "refresh token rotated and saved");
        }
        cJSON_Delete(j);
    }
    free(b.buf);
    return res;
}

// One request to api.spotify.com. Returns the HTTP status, 0 on a network
// error. Refreshes the access token first when it is due, and once more on 401.
static int api_call(esp_http_client_method_t method, const char *path, body_t *b, sp_err *err) {
    *err = SP_OK;
    char url[256];
    snprintf(url, sizeof url, "https://api.spotify.com%s", path);
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!access_token[0] || esp_timer_get_time() > access_expires_us) {
            sp_err e = refresh();
            if (e != SP_OK) {
                *err = e;
                return last_status;
            }
        }
        if (!api) api = client_new(url, NULL);
        esp_http_client_set_url(api, url);
        esp_http_client_set_method(api, method);
        esp_http_client_set_user_data(api, b);
        char auth[sizeof access_token + 8];
        snprintf(auth, sizeof auth, "Bearer %s", access_token);
        esp_http_client_set_header(api, "Authorization", auth);
        // No body. esp_http_client still sends Content-Length: 0 on a POST
        // or PUT, without which Spotify answers 411.
        esp_http_client_set_post_field(api, NULL, 0);
        retry_after_s = 0;
        esp_err_t e = esp_http_client_perform(api);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "%s: %s", path, esp_err_to_name(e));
            esp_http_client_cleanup(api);
            api = NULL;
            if (attempt == 0) continue;  // a stale keep-alive connection; try a fresh one
            *err = SP_NET;
            return last_status = 0;
        }
        int status = last_status = esp_http_client_get_status_code(api);
        if (status == 401 && attempt == 0) {
            access_token[0] = 0;
            if (b) b->len = 0;
            continue;
        }
        if (status == 429) *err = SP_RATE;
        else if (status == 403) *err = SP_PREMIUM;
        else if (status == 404) *err = SP_NO_DEVICE;
        else if (status == 401) *err = SP_AUTH;
        else if (status >= 300) *err = SP_HTTP;
        if (status >= 300) ESP_LOGW(TAG, "%s: status %d %.200s", path, status, b && b->buf ? b->buf : "");
        return status;
    }
    return 0;
}

static void copy(char *dst, size_t cap, const char *src) {
    snprintf(dst, cap, "%s", src ? src : "");
}

// Picks the image closest to 300 px wide.
static const char *pick_image(cJSON *images) {
    const char *best = NULL;
    int best_d = 1 << 30;
    cJSON *im;
    cJSON_ArrayForEach(im, images) {
        cJSON *w = cJSON_GetObjectItem(im, "width");
        int d = cJSON_IsNumber(w) ? abs(w->valueint - 300) : 1000;
        if (d < best_d) {
            best_d = d;
            best = cJSON_GetStringValue(cJSON_GetObjectItem(im, "url"));
        }
    }
    return best;
}

sp_err sp_poll(sp_state *out) {
    body_t b;
    body_init(&b, 8192);
    sp_err err;
    // market=from_token drops the long available_markets lists from the reply.
    int status = api_call(HTTP_METHOD_GET, "/v1/me/player?market=from_token&additional_types=episode", &b, &err);
    if (status == 204 || (status == 200 && b.len == 0)) {
        memset(out, 0, sizeof *out);
        free(b.buf);
        return SP_OK;
    }
    if (err != SP_OK) {
        free(b.buf);
        return err;
    }
    cJSON *j = cJSON_Parse(b.buf);
    free(b.buf);
    if (!j) return SP_HTTP;
    memset(out, 0, sizeof *out);
    out->active = true;
    out->playing = cJSON_IsTrue(cJSON_GetObjectItem(j, "is_playing"));
    cJSON *p = cJSON_GetObjectItem(j, "progress_ms");
    out->progress_ms = cJSON_IsNumber(p) ? (int64_t)p->valuedouble : 0;
    copy(out->device, sizeof out->device,
         cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(j, "device"), "name")));
    cJSON *item = cJSON_GetObjectItem(j, "item");
    if (cJSON_IsObject(item)) {
        copy(out->id, sizeof out->id, cJSON_GetStringValue(cJSON_GetObjectItem(item, "id")));
        copy(out->title, sizeof out->title, cJSON_GetStringValue(cJSON_GetObjectItem(item, "name")));
        cJSON *d = cJSON_GetObjectItem(item, "duration_ms");
        out->duration_ms = cJSON_IsNumber(d) ? (int64_t)d->valuedouble : 0;
        cJSON *artists = cJSON_GetObjectItem(item, "artists");
        if (cJSON_IsArray(artists)) {
            cJSON *a;
            size_t n = 0;
            cJSON_ArrayForEach(a, artists) {
                const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(a, "name"));
                if (!name) continue;
                n += snprintf(out->artist + n, n < sizeof out->artist ? sizeof out->artist - n : 0, "%s%s",
                              n ? ", " : "", name);
                if (n >= sizeof out->artist) break;
            }
            const char *img = pick_image(cJSON_GetObjectItem(cJSON_GetObjectItem(item, "album"), "images"));
            copy(out->art_url, sizeof out->art_url, img);
        } else {  // a podcast episode
            cJSON *show = cJSON_GetObjectItem(item, "show");
            copy(out->artist, sizeof out->artist, cJSON_GetStringValue(cJSON_GetObjectItem(show, "name")));
            const char *img = pick_image(cJSON_GetObjectItem(item, "images"));
            if (!img) img = pick_image(cJSON_GetObjectItem(show, "images"));
            copy(out->art_url, sizeof out->art_url, img);
        }
    } else {
        // An ad, or a type the API does not describe.
        const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(j, "currently_playing_type"));
        copy(out->title, sizeof out->title, type && strcmp(type, "ad") == 0 ? "Advertisement" : "");
    }
    cJSON_Delete(j);
    return SP_OK;
}

sp_err sp_command(sp_cmd cmd) {
    static const struct {
        esp_http_client_method_t method;
        const char *path;
    } calls[] = {
        [SP_RESTART] = {HTTP_METHOD_PUT, "/v1/me/player/seek?position_ms=0"},
        [SP_PREVIOUS] = {HTTP_METHOD_POST, "/v1/me/player/previous"},
        [SP_PLAY] = {HTTP_METHOD_PUT, "/v1/me/player/play"},
        [SP_PAUSE] = {HTTP_METHOD_PUT, "/v1/me/player/pause"},
        [SP_NEXT] = {HTTP_METHOD_POST, "/v1/me/player/next"},
    };
    body_t b;
    body_init(&b, 1024);
    sp_err err;
    api_call(calls[cmd].method, calls[cmd].path, &b, &err);
    free(b.buf);
    return err;
}

uint8_t *sp_fetch(const char *url, size_t *len) {
    body_t b;
    body_init(&b, 48 * 1024);
    if (!b.buf) return NULL;
    esp_http_client_handle_t c = client_new(url, &b);
    esp_err_t err = esp_http_client_perform(c);
    int status = err == ESP_OK ? esp_http_client_get_status_code(c) : 0;
    esp_http_client_cleanup(c);
    if (status != 200 || b.len == 0) {
        ESP_LOGW(TAG, "image: %s status %d", esp_err_to_name(err), status);
        free(b.buf);
        return NULL;
    }
    *len = b.len;
    return (uint8_t *)b.buf;
}

int sp_retry_after(void) { return retry_after_s; }
int sp_last_status(void) { return last_status; }
