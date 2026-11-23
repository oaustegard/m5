# spotify

A Spotify remote for the Core2. It shows what Spotify is playing on any of
your devices (an amp over Spotify Connect, a phone, a laptop) with the cover,
title and artist, and its three buttons control playback. The Core2 plays no
audio; it talks to the [Spotify Web API](https://developer.spotify.com/documentation/web-api).
Playback control needs Spotify Premium.

| button | does |
|---|---|
| A | back to the start of the track; press twice quickly for the previous track |
| B | play / pause |
| C | next track |
| hold A 3 s | forget WiFi and start the setup network |

Each press buzzes the vibration motor, since Spotify takes a moment to answer.
The screen shows the cover (160 px), title, artist, a progress bar, the device
it is playing on, and pause bars when paused. Titles in any script that
efont covers (Latin, Greek, Cyrillic, CJK) are drawn; long ones are cut with
"...". Podcast episodes show the show's name and art.

## Setup

1. **Spotify app.** At <https://developer.spotify.com/dashboard>, create an
   app, tick *Web API*, and add the redirect URI
   `http://127.0.0.1:8888/callback`. Copy its client id.
2. **Flash** with the Core2 plugged in:
   ```sh
   cd spotify
   . ~/esp/esp-idf/export.sh
   idf.py -p /dev/cu.usbserial-0237B08C flash
   ```
3. **Sign in.** With the Core2 still plugged in:
   ```sh
   python3 tools/setup.py --client-id <client id>
   ```
   Your browser opens Spotify's consent page. After you approve, the script
   sends the client id and refresh token to the Core2 over USB serial, and the
   Core2 restarts into the player. Add `--wifi <SSID>` to set WiFi the same way
   (it asks for the password). WiFi saved by `whatsapp/` carries over: both
   firmwares keep it in the same NVS partition.

No secret is in the repository or the firmware image. The refresh token lives
only in the Core2's NVS. Spotify rotates it on refresh, and the firmware saves
the new one each time. If the screen says *Spotify sign-in failed*, run
`tools/setup.py` again.

## How it works

`main/spotify.c` gets an access token from the refresh token (PKCE public
client, so no client secret) and polls `GET /v1/me/player` every 3 s while
playing and every 6 s otherwise, over one keep-alive TLS connection. The
buttons call `seek?position_ms=0`, `previous`, `play`/`pause` and `next`, and
the next poll comes 0.7 s after a command. A new cover (the ~300 px JPEG) is
downloaded before the track change is shown, then decoded once into a PSRAM
sprite. All HTTP runs on its own task; the UI task reads the touch buttons
every 20 ms and draws into a full-screen PSRAM canvas, so presses are never
missed while a request is in flight. A 429 is honoured with its
`Retry-After`.

The partition table keeps `nvs` at 0x9000 like `whatsapp/` and stops below
0x410000, so flashing this does not touch WhatsApp's Signal key partition.
