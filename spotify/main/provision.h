// SPDX-License-Identifier: MIT
// WiFi and Spotify credentials: stored in NVS, entered over USB serial or,
// for WiFi, through a setup access point.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PROVISION_AP_SSID "Core2-Spotify"

// Loads saved credentials. Returns true if both were found.
bool provision_load(char *ssid, int ssid_len, char *pass, int pass_len);
void provision_clear(void);
// Listens on the USB serial port for "WIFI <ssid><TAB><password>" and
// "SPOTIFY <client id><TAB><refresh token>"; either saves and restarts.
void provision_serial_start(void);
// Starts the open access point and a web form at http://192.168.4.1 (with a
// captive-portal DNS so phones open it themselves), which saves WiFi
// credentials and restarts the device. Never returns.
void provision_run(void);

#ifdef __cplusplus
}
#endif
