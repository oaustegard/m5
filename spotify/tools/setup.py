#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Sign the Core2 Spotify remote in to your Spotify account, over USB.

Run it on the computer the Core2 is plugged into:

    python3 spotify/tools/setup.py                 # sign in, send the token
    python3 spotify/tools/setup.py --wifi MyWiFi   # also set WiFi (asks for the password)

It runs Spotify's authorization-code flow with PKCE, so no client secret is
needed: your browser opens Spotify's consent page, Spotify redirects back to a
one-shot server on http://127.0.0.1:8888/callback, and the script trades the
code for a refresh token. It then writes the client id and refresh token to the
Core2 over the serial port as one line, which the firmware saves in NVS. The
token goes from Spotify to the device and is not written anywhere else.

One-time Spotify setup: at https://developer.spotify.com/dashboard create an
app, tick "Web API", and add the redirect URI http://127.0.0.1:8888/callback.
Pass its client id with --client-id the first time; it is remembered in
~/.config/m5-spotify/client_id (a client id is not a secret).

Needs pyserial (`pip install pyserial`; ESP-IDF's Python environment has it).
"""

import argparse
import base64
import getpass
import glob
import hashlib
import http.server
import json
import os
import secrets
import sys
import time
import urllib.parse
import urllib.request
import webbrowser

REDIRECT = "http://127.0.0.1:8888/callback"
SCOPES = "user-read-playback-state user-modify-playback-state user-read-currently-playing"
CONFIG = os.path.expanduser("~/.config/m5-spotify/client_id")


def authorize(client_id):
    verifier = secrets.token_urlsafe(64)
    challenge = base64.urlsafe_b64encode(hashlib.sha256(verifier.encode()).digest()).rstrip(b"=").decode()
    state = secrets.token_urlsafe(16)
    url = "https://accounts.spotify.com/authorize?" + urllib.parse.urlencode({
        "client_id": client_id,
        "response_type": "code",
        "redirect_uri": REDIRECT,
        "scope": SCOPES,
        "state": state,
        "code_challenge_method": "S256",
        "code_challenge": challenge,
    })

    got = {}

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            if not self.path.startswith("/callback"):
                self.send_response(404)
                self.end_headers()
                return
            got.update({k: v[0] for k, v in q.items()})
            ok = "code" in got and got.get("state") == state
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.end_headers()
            msg = "Signed in. You can close this tab." if ok else "Sign-in failed: " + got.get("error", "state mismatch")
            self.wfile.write(f"<!doctype html><title>Core2 Spotify</title><p style='font:20px system-ui'>{msg}".encode())

        def log_message(self, *a):
            pass

    server = http.server.HTTPServer(("127.0.0.1", 8888), Handler)
    print("Opening Spotify's sign-in page. If no browser opens, visit:\n  " + url)
    webbrowser.open(url)
    while "code" not in got and "error" not in got:
        server.handle_request()
    server.server_close()
    if got.get("state") != state or "code" not in got:
        sys.exit("Spotify sign-in failed: " + got.get("error", "state mismatch"))

    body = urllib.parse.urlencode({
        "grant_type": "authorization_code",
        "code": got["code"],
        "redirect_uri": REDIRECT,
        "client_id": client_id,
        "code_verifier": verifier,
    }).encode()
    req = urllib.request.Request("https://accounts.spotify.com/api/token", data=body,
                                 headers={"Content-Type": "application/x-www-form-urlencoded"})
    try:
        with urllib.request.urlopen(req) as r:
            tok = json.load(r)
    except urllib.error.HTTPError as e:
        sys.exit(f"Token exchange failed: {e.code} {e.read().decode(errors='replace')}")
    granted = set(tok.get("scope", "").split())
    missing = set(SCOPES.split()) - granted
    if missing:
        print("warning: Spotify did not grant " + ", ".join(sorted(missing)))
    return tok["refresh_token"]


def find_port():
    ports = sorted(glob.glob("/dev/cu.usbserial-*") + glob.glob("/dev/ttyUSB*") + glob.glob("/dev/ttyACM*"))
    if not ports:
        sys.exit("No Core2 serial port found; plug it in or pass --port.")
    if len(ports) > 1:
        print("Several serial ports; using " + ports[0] + " (pass --port to choose)")
    return ports[0]


def wait_for(ser, needle, timeout):
    """Reads device log lines until one contains needle. True if it came."""
    end = time.time() + timeout
    buf = b""
    while time.time() < end:
        buf += ser.read(256)
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            if needle.encode() in line:
                return True
    return False


def send(ser, line, confirm):
    # Opening the port resets the Core2; wait for its serial task.
    if not wait_for(ser, "serial: ready", 15):
        print("(no ready line from the Core2; sending anyway)")
    ser.write(line.encode() + b"\n")
    ser.flush()
    if not wait_for(ser, confirm, 5):
        sys.exit("The Core2 did not confirm. Is the spotify/ firmware flashed?")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--client-id", help="your Spotify app's client id (remembered after the first run)")
    ap.add_argument("--port", help="the Core2's serial port (default: the first USB serial port)")
    ap.add_argument("--wifi", metavar="SSID", help="also send WiFi details; the password is asked for")
    ap.add_argument("--wifi-only", action="store_true", help="send WiFi details and skip Spotify")
    args = ap.parse_args()

    try:
        import serial  # pyserial
    except ImportError:
        sys.exit("Needs pyserial: pip install pyserial (or run from ESP-IDF's environment)")

    wifi = None
    if args.wifi:
        pw = getpass.getpass(f"Password for {args.wifi}: ")
        if len(args.wifi.encode()) > 32 or len(pw.encode()) > 64 or "\t" in args.wifi + pw:
            sys.exit("SSID up to 32 bytes, password up to 64, no tabs")
        wifi = (args.wifi, pw)
    elif args.wifi_only:
        sys.exit("--wifi-only needs --wifi SSID")

    refresh = client_id = None
    if not args.wifi_only:
        client_id = args.client_id
        if not client_id and os.path.exists(CONFIG):
            client_id = open(CONFIG).read().strip()
        if not client_id:
            sys.exit("Pass --client-id (from https://developer.spotify.com/dashboard; see the top of this file)")
        os.makedirs(os.path.dirname(CONFIG), exist_ok=True)
        with open(CONFIG, "w") as f:
            f.write(client_id + "\n")
        refresh = authorize(client_id)
        print("Signed in to Spotify.")

    port = args.port or find_port()
    with serial.Serial(port, 115200, timeout=0.2) as ser:
        if refresh:
            send(ser, f"SPOTIFY {client_id}\t{refresh}", "saved Spotify credentials")
            print("Spotify token saved on the Core2.")
        if wifi:
            send(ser, f"WIFI {wifi[0]}\t{wifi[1]}", "saved credentials for")
            print(f"WiFi '{wifi[0]}' saved on the Core2.")
    print("The Core2 restarts and shows what is playing.")


if __name__ == "__main__":
    main()
