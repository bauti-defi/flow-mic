#!/usr/bin/env bash
# Builds and flashes the Flow Mic firmware for one board model.
#
#   ./scripts/flash-firmware.sh --board <touch-lcd|epaper> [--erase] [--port PORT] [SERIAL_PORT]
#
# - --board touch-lcd: Waveshare ESP32-S3-Touch-LCD-1.54 (16MB flash)
# - --board epaper:    Waveshare ESP32-S3-ePaper-1.54 V2 (8MB flash)
# - Builds in firmware/build/<board> with that board's sdkconfig defaults.
# - Refuses to flash when the port's reported flash size does not match the board.
# - Loads ESP-IDF from $IDF_PATH or ~/esp/esp-idf if idf.py isn't already on PATH.
# - Auto-detects the USB serial port when only one device is connected.
# - --erase wipes the whole flash first (use on a new/wiped device or to clear pairing/NVS).
# - Sends queued Wi-Fi credentials to the device over USB serial; the device stores them in NVS.
# - Pair the computer afterward over USB with scripts/pair-device.sh (see README).
# - --force skips the flash-size check; use only when you are certain of the board.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
erase=0
force=0
board=""
port=""

usage() {
    sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
}

die() {
    echo "error: $*" >&2
    exit 2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        -e|--erase) erase=1; shift ;;
        --force) force=1; shift ;;
        -h|--help) usage; exit 0 ;;
        --board)
            [ "$#" -ge 2 ] || die "--board needs a value"
            board="$2"; shift 2 ;;
        --board=*)
            board="${1#*=}"; shift ;;
        --port)
            [ "$#" -ge 2 ] || die "--port needs a value"
            port="$2"; shift 2 ;;
        --port=*)
            port="${1#*=}"; shift ;;
        /dev/*)
            [ -z "$port" ] || die "serial port given twice"
            port="$1"; shift ;;
        *)
            die "unknown argument: $1 (try --help)" ;;
    esac
done

case "$board" in
    touch-lcd|touch_lcd_154|touch_lcd)
        board="touch-lcd"
        board_defaults="boards/touch_lcd.defaults"
        expected_mb=16
        board_macro="CONFIG_FLOWMIC_BOARD_TOUCH_LCD_154"
        ;;
    epaper|epaper_154|epaper-154)
        board="epaper"
        board_defaults="boards/epaper.defaults"
        expected_mb=8
        board_macro="CONFIG_FLOWMIC_BOARD_EPAPER_154"
        ;;
    "")
        usage >&2
        die "--board <touch-lcd|epaper> is required; refusing to guess the board" ;;
    *)
        die "unknown board: $board (use touch-lcd or epaper)" ;;
esac

secrets="${FLOWMIC_SECRETS_DIR:-$HOME/.config/flowmic}"
if [ "$erase" = 1 ] && [ ! -s "$secrets/wifi_networks" ]; then
    echo "No queued Wi-Fi credentials in $secrets; running scripts/setup-wifi.sh"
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
        echo "Multiple serial ports found; pass one explicitly with --port or as the last argument: ${ports[*]}" >&2
        exit 1
    fi
fi
[ -e "$port" ] || { echo "serial port not found: $port" >&2; exit 1; }

cd "$root/firmware"
build_dir="$root/firmware/build/$board"
mkdir -p "$root/firmware/build"
# Keep each board in its own build directory/config so 16MB and 8MB images can never mix.
if [ -f "$build_dir/sdkconfig" ]; then
    if ! grep -q "^${board_macro}=y$" "$build_dir/sdkconfig"; then
        echo "error: $build_dir/sdkconfig belongs to a different board; remove $build_dir and retry" >&2
        exit 1
    fi
fi
echo "building $board firmware in $build_dir..."
# FLOWMIC_SELFTEST is a CMake cache variable: a bench build (-DFLOWMIC_SELFTEST=1) would otherwise
# stick in $build_dir and every later flash would ship the self-pressing test firmware.
SDKCONFIG_DEFAULTS="sdkconfig.defaults;$board_defaults" \
    idf.py -B "$build_dir" -DSDKCONFIG="$build_dir/sdkconfig" -DIDF_TARGET=esp32s3 \
        -DFLOWMIC_SELFTEST=0 build
if ! grep -q "^${board_macro}=y$" "$build_dir/sdkconfig" ||
   ! grep -q "^CONFIG_ESPTOOLPY_FLASHSIZE_${expected_mb}MB=y$" "$build_dir/sdkconfig"; then
    echo "error: generated $build_dir/sdkconfig does not match $board (expected ${expected_mb}MB)" >&2
    exit 1
fi

# Verify the physical board before writing: wrong flash size almost certainly means the other board.
flash_id_out="$(esptool.py --port "$port" --chip esp32s3 --before default_reset --after hard_reset flash_id 2>&1)" || {
    echo "$flash_id_out" >&2
    echo "error: could not identify the ESP32-S3 board on $port" >&2
    exit 1
}
detected_mb="$(printf '%s\n' "$flash_id_out" | sed -n 's/.*Detected flash size: *\([0-9][0-9]*\)MB.*/\1/p' | tail -1)"
if [ "$detected_mb" != "$expected_mb" ]; then
    if [ "$force" != 1 ]; then
        echo "error: --board $board expects ${expected_mb}MB flash, but $port reports ${detected_mb:-unknown}MB" >&2
        echo "       refusing to flash. Verify the board/port, or pass --force only if you are certain." >&2
        exit 1
    fi
    echo "warning: --force: port reports ${detected_mb:-unknown}MB, expected ${expected_mb}MB; continuing" >&2
fi

if [ "$erase" = 1 ]; then
    echo "erasing flash on $port ($board)..."
    idf.py -B "$build_dir" -DSDKCONFIG="$build_dir/sdkconfig" -p "$port" erase-flash
fi
idf.py -B "$build_dir" -DSDKCONFIG="$build_dir/sdkconfig" -p "$port" flash
echo
echo "flashed $board firmware to $port"
if [ -s "$secrets/wifi_networks" ]; then
    "$root/scripts/provision-wifi.sh" "$port"
fi
if [ "$erase" = 1 ]; then
    echo "flash was erased: NVS was wiped (Wi-Fi and computer pairing); Wi-Fi was re-provisioned above."
    echo "Pair this computer with the device over USB: ./scripts/pair-device.sh $port --board $board"
    echo "Then let the receiver reconnect (or restart its LaunchAgent)."
fi
echo "logs: cd firmware && idf.py -B build/$board -DSDKCONFIG=build/$board/sdkconfig -p $port monitor   (Ctrl-] exits)"
