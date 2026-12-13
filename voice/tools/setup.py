#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Point the Core2 voice assistant at its Worker, over USB.

Run it on the computer the Core2 is plugged in to:

    python3 voice/tools/setup.py --url wss://m5-voice.<you>.workers.dev/ws
    python3 voice/tools/setup.py --url wss://... --wifi MyWiFi   # also set WiFi (asks for the password)

It writes one line to the Core2 over the serial port, which the firmware saves
in NVS:  VOICE <wss url><TAB><device key>

--key is the device key the Worker checks (the DEVICE_KEY secret). Without it a
random 32-byte key is generated (hex) and printed once: give it to the Worker
with

    npx wrangler secret put DEVICE_KEY

and paste it when asked. Run this script again with --key to reuse it.

Needs pyserial (`pip install pyserial`; ESP-IDF's Python environment has it).
"""

import argparse
import getpass
import glob
import secrets
import sys
import time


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
        sys.exit("The Core2 did not confirm. Is the voice/ firmware flashed?")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--url", required=True, help="the Worker's WebSocket URL, wss://<worker>/ws")
    ap.add_argument("--key", help="the device key (default: generate one and print it)")
    ap.add_argument("--port", help="the Core2's serial port (default: the first USB serial port)")
    ap.add_argument("--wifi", metavar="SSID", help="also send WiFi details; the password is asked for")
    args = ap.parse_args()

    if not (args.url.startswith("wss://") or args.url.startswith("ws://")):
        sys.exit("--url must start with wss:// (or ws:// for a local test)")
    if len(args.url) > 200 or "\t" in args.url or "\n" in args.url:
        sys.exit("--url: up to 200 characters, no tabs")

    key = args.key
    generated = False
    if not key:
        key = secrets.token_hex(32)
        generated = True
    if not (8 <= len(key) <= 128) or any(c in key for c in "\t\r\n "):
        sys.exit("--key: 8 to 128 characters, no spaces or tabs")

    wifi = None
    if args.wifi:
        pw = getpass.getpass(f"Password for {args.wifi}: ")
        if len(args.wifi.encode()) > 32 or len(pw.encode()) > 64 or "\t" in args.wifi + pw:
            sys.exit("SSID up to 32 bytes, password up to 64, no tabs")
        wifi = (args.wifi, pw)

    try:
        import serial  # pyserial
    except ImportError:
        sys.exit("Needs pyserial: pip install pyserial (or run from ESP-IDF's environment)")

    if generated:
        print("Generated a device key. It is shown once; the Worker needs the same value:")
        print()
        print("  " + key)
        print()
        print("Give it to the Worker with:  npx wrangler secret put DEVICE_KEY   (paste the key when asked)")
        print()

    port = args.port or find_port()
    with serial.Serial(port, 115200, timeout=0.2) as ser:
        if wifi:
            send(ser, f"WIFI {wifi[0]}\t{wifi[1]}", "saved credentials for")
            print(f"WiFi '{wifi[0]}' saved on the Core2.")
        send(ser, f"VOICE {args.url}\t{key}", "saved voice settings")
        print("Voice server saved on the Core2.")
    print("The Core2 restarts, joins WiFi and connects. Hold A and speak.")


if __name__ == "__main__":
    main()
