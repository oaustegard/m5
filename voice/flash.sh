#!/usr/bin/env bash
# Build the voice firmware, flash it to the Core2, and optionally provision it.
#
#   voice/flash.sh                                   # build + flash
#   voice/flash.sh --url wss://m5-voice.<sub>.workers.dev/ws [--wifi SSID] [--key KEY]
#                                                    # build + flash + send Worker URL/key (and WiFi)
#   PORT=/dev/cu.usbserial-XXXX voice/flash.sh       # another serial port
#   voice/flash.sh --no-pull                         # skip git pull
#
# Uses ESP-IDF 5.4 in $IDF_PATH or ~/esp/esp-idf, and installs it there on first run.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
pull=1
setup_args=()
while [ $# -gt 0 ]; do
  case "$1" in
    --no-pull) pull=0 ;;
    --url|--wifi|--key) setup_args+=("$1" "$2"); shift ;;
    -h|--help) sed -n 2,11p "$0"; exit 0 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
  shift
done

if [ "$pull" = 1 ]; then
  git -C "$here/.." pull --ff-only origin main
fi

idf="${IDF_PATH:-$HOME/esp/esp-idf}"
if [ ! -f "$idf/export.sh" ]; then
  # First run on this Mac: install ESP-IDF 5.4.4 (about 2 GB, 5-15 minutes).
  echo "ESP-IDF not found at $idf; installing v5.4.4 there (one time, 5-15 min)..."
  command -v git >/dev/null || { echo "git is missing: run xcode-select --install" >&2; exit 1; }
  command -v python3 >/dev/null || { echo "python3 is missing: run xcode-select --install" >&2; exit 1; }
  mkdir -p "$(dirname "$idf")"
  git clone -b v5.4.4 --depth 1 --recursive --shallow-submodules \
    https://github.com/espressif/esp-idf "$idf"
  "$idf/install.sh" esp32
fi
# shellcheck disable=SC1091
. "$idf/export.sh" >/dev/null

port="${PORT:-}"
if [ -z "$port" ]; then
  port="$(ls /dev/cu.usbserial-* /dev/ttyUSB* /dev/ttyACM* 2>/dev/null | head -1 || true)"
fi
[ -n "$port" ] || { echo "No Core2 serial port found. Plug it in, or set PORT=..." >&2; exit 1; }
echo "Core2 on $port"

cd "$here"
[ -f sdkconfig ] || idf.py set-target esp32
idf.py -p "$port" build flash

if [ ${#setup_args[@]} -gt 0 ]; then
  sleep 3   # let the Core2 boot before provisioning
  python3 tools/setup.py --port "$port" "${setup_args[@]}"
else
  echo
  echo "Flashed. To connect it to the Worker, run:"
  echo "  $0 --no-pull --url wss://m5-voice.<subdomain>.workers.dev/ws"
  echo "(add --wifi <SSID> if the Core2 has no WiFi saved yet)"
fi
