#!/usr/bin/env bash
# Sends queued Wi-Fi credentials (~/.config/flowmic/wifi_networks) to a running Flow Mic
# over its USB serial console. The device stores them in NVS ("wifi" namespace) and
# remembers them across normal reflashes; flash erase wipes them. On success the local
# pending credentials file is deleted, so the Mac keeps no copy of the Wi-Fi password.
set -euo pipefail

port="${1:-}"
if [ -z "$port" ]; then
    shopt -s nullglob
    ports=(/dev/cu.usbmodem* /dev/tty.usbmodem* /dev/cu.usbserial-* /dev/ttyUSB*)
    shopt -u nullglob
    if [ "${#ports[@]}" -eq 1 ]; then
        port="${ports[0]}"
    else
        echo "Usage: $0 <serial-port>   (found: ${ports[*]:-none})" >&2
        exit 2
    fi
fi
[ -e "$port" ] || { echo "serial port not found: $port" >&2; exit 1; }

dir="${FLOWMIC_SECRETS_DIR:-$HOME/.config/flowmic}"
nets_file="$dir/wifi_networks"
[ -s "$nets_file" ] || { echo "no pending Wi-Fi credentials in $nets_file"; exit 0; }

# pyserial ships with the ESP-IDF Python environment; load ESP-IDF if needed.
if ! python3 -c 'import serial' >/dev/null 2>&1 && ! python -c 'import serial' >/dev/null 2>&1; then
    idf_dir="${IDF_PATH:-$HOME/esp/esp-idf}"
    if [ -f "$idf_dir/export.sh" ]; then
        # shellcheck disable=SC1091
        . "$idf_dir/export.sh" >/dev/null
    fi
fi
if command -v python >/dev/null 2>&1 && python -c 'import serial' >/dev/null 2>&1; then
    py=python
elif python3 -c 'import serial' >/dev/null 2>&1; then
    py=python3
else
    echo "pyserial not found (install ESP-IDF or python3 -m pip install pyserial)" >&2
    exit 1
fi

"$py" - "$port" "$nets_file" <<'PY'
import os
import sys
import time
import serial

port, nets_file = sys.argv[1], sys.argv[2]
networks = []
with open(nets_file, "r", encoding="utf-8") as f:
    for line in f:
        line = line.rstrip("\n")
        if not line:
            continue
        ssid, passwd = line.split("\t", 1)
        networks.append((ssid, passwd))
if not networks:
    sys.exit(0)

# Wait for the USB CDC device to finish rebooting after the flash.
ser = None
for _ in range(40):
    try:
        ser = serial.Serial(port, 115200, timeout=0.2)
        break
    except OSError:
        time.sleep(0.25)
if ser is None:
    print(f"error: cannot open {port}", file=sys.stderr)
    sys.exit(1)

seen_got_ip = False
scan_tail = ""

def scan_output(text):
    global seen_got_ip, scan_tail
    combined = scan_tail + text
    if "got ip " in combined:
        seen_got_ip = True
    scan_tail = combined[-16:]

def read_until(needles, deadline):
    buf = ""
    while time.time() < deadline:
        chunk = ser.read(512)
        if chunk:
            text = chunk.decode("utf-8", "replace")
            buf += text
            scan_output(text)
            sys.stdout.write(text)
            sys.stdout.flush()
            for n in needles:
                if n in buf:
                    return n
        else:
            time.sleep(0.02)
    return None

# Let the application boot and start its console task, then send hex-encoded credentials.
time.sleep(1.5)
for i, (ssid, passwd) in enumerate(networks):
    if "\n" in ssid or "\r" in ssid or "\t" in ssid or "\n" in passwd or "\r" in passwd:
        print("error: control character in queued Wi-Fi credentials", file=sys.stderr)
        sys.exit(1)
    line = "FLOWMIC_WIFI " + ssid.encode().hex() + " " + passwd.encode().hex() + "\n"
    ser.write(line.encode())
    ser.flush()
    got = read_until(("FLOWMIC_WIFI_OK", "FLOWMIC_WIFI_ERR"), time.time() + 10)
    if got != "FLOWMIC_WIFI_OK":
        print(f"error: device did not acknowledge Wi-Fi network {i + 1}/{len(networks)}", file=sys.stderr)
        ser.close()
        sys.exit(1)

# Wait until the device reports a DHCP lease (it may have arrived during a per-network wait).
if not seen_got_ip:
    got = read_until(("got ip ",), time.time() + 25)
else:
    got = "got ip "
ser.close()
if got is None:
    print("error: Wi-Fi provisioned, but the device did not get an IP address within 25 s", file=sys.stderr)
    sys.exit(1)

os.unlink(nets_file)
print(f"\nprovisioned {len(networks)} Wi-Fi network(s); device remembers them in NVS; removed local pending credentials")
PY
