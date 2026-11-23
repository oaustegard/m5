// SPDX-License-Identifier: MIT
// A small Spotify Web API client: refresh-token auth, the player state, and
// the playback commands. Calls block; run them off the UI task.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool active;   // a device has a playback session; false when Spotify says 204
    bool playing;
    int64_t progress_ms, duration_ms;
    char id[64];        // track or episode id; changes with the track
    char title[192];
    char artist[192];   // artists joined with ", ", or the show for an episode
    char device[64];    // where it is playing, e.g. the amp
    char art_url[192];  // the ~300 px cover, empty if there is none
} sp_state;

typedef enum {
    SP_OK = 0,
    SP_NO_CREDS,   // nothing provisioned
    SP_AUTH,       // the refresh token was rejected: authorize again
    SP_NET,        // no response
    SP_RATE,       // 429: wait sp_retry_after() seconds
    SP_NO_DEVICE,  // 404 from a command: nothing to control
    SP_PREMIUM,    // 403 from a command: playback control needs Premium
    SP_HTTP,       // any other status
} sp_err;

typedef enum { SP_RESTART, SP_PREVIOUS, SP_PLAY, SP_PAUSE, SP_NEXT } sp_cmd;

// Loads the client id and refresh token from NVS. False if there are none.
bool sp_init(void);
sp_err sp_poll(sp_state *out);
sp_err sp_command(sp_cmd cmd);
// Downloads a URL into a malloc'd buffer (PSRAM); NULL on failure.
uint8_t *sp_fetch(const char *url, size_t *len);
int sp_retry_after(void);
int sp_last_status(void);

#ifdef __cplusplus
}
#endif
