#!/usr/bin/env bash
# Builds and flashes the Flow Mic firmware.
#
#   ./scripts/flash-firmware.sh [--erase] [SERIAL_PORT]
#
# - Prompts for Wi-Fi credentials (scripts/setup-wifi.sh) if they are missing or after --erase.
# - Loads ESP-IDF from $IDF_PATH or ~/esp/esp-idf if idf.py isn't already on PATH.
# - Auto-detects the USB serial port when only one device is connected.
# - --erase wipes the whole flash first (use on a new/wiped device or to clear pairing/NVS).
# - Sends queued Wi-Fi credentials to the device over USB serial; the device stores them in NVS.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
erase=0
port=""

usage() {
    sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
}

for arg in "$@"; do
    case "$arg" in
        -e|--erase) erase=1 ;;
        -h|--help) usage; exit 0 ;;
        /dev/*) port="$arg" ;;
        *) echo "unknown argument: $arg (try --help)" >&2; exit 2 ;;
    esac
done

secrets="${FLOWMIC_SECRETS_DIR:-$HOME/.config/flowmic}"
if [ ! -s "$secrets/wifi_secrets.h" ] || [ ! -s "$secrets/psk" ] || { [ "$erase" = 1 ] && [ ! -s "$secrets/wifi_networks" ]; }; then
    echo "Wi-Fi provisioning / PSK missing in $secrets; running scripts/setup-wifi.sh"
    "$root/scripts/setup-wifi.sh"
fi

if ! command -v idf.py >/dev/null 2>&1; then
    idf_dir="${IDF_PATH:-$HOME/esp/esp-idf}"
    if [ ! -f "$idf_dir/export.sh" ]; then
        echo "ESP-IDF not found at $idf_dir. Install it (see README step 1) or set IDF_PATH." >&2
        exit 1
    fi
    # shellcheck disable=SC1091
    . "$idf_dir/export.sh" >/dev/null
fi

if [ -z "$port" ]; then
    shopt -s nullglob
    ports=(/dev/cu.usbmodem* /dev/tty.usbmodem* /dev/cu.usbserial-* /dev/ttyUSB*)
    shopt -u nullglob
    if [ "${#ports[@]}" -eq 1 ]; then
        port="${ports[0]}"
    elif [ "${#ports[@]}" -eq 0 ]; then
        echo "No USB serial port found. Plug the device in and check ls /dev/cu.usbmodem*" >&2
        exit 1
    else
        echo "Multiple serial ports found; pass one explicitly: ${ports[*]}" >&2
        exit 1
    fi
fi
[ -e "$port" ] || { echo "serial port not found: $port" >&2; exit 1; }

cd "$root/firmware"
if [ ! -f sdkconfig ]; then
    idf.py set-target esp32s3
fi
if [ "$erase" = 1 ]; then
    echo "erasing flash on $port..."
    idf.py -p "$port" erase-flash
fi
idf.py -p "$port" flash
echo
echo "flashed $port"
if [ -s "$secrets/wifi_networks" ]; then
    "$root/scripts/provision-wifi.sh" "$port"
fi
if [ "$erase" = 1 ]; then
    echo "flash was erased: NVS was wiped; Wi-Fi was re-provisioned above and is now remembered on the device."
    echo "The device/receiver auto-pair on the next valid handshake (no button press)."
    echo "To force re-pairing, also delete ~/.config/flowmic/device_pub (update mac_key if the receiver's MAC changed)."
fi
echo "logs: cd firmware && idf.py -p $port monitor   (Ctrl-] exits)"
