#!/usr/bin/env bash
# Pairs this computer with a Flow Mic over the trusted USB serial console.
#
#   ./scripts/pair-device.sh [SERIAL_PORT]
#
# Sends the receiver's P-256 public identity key (FLOWMIC_PAIR <hex>) to the device, which
# pins it in NVS and replaces any previously paired computer, and saves the device's public
# key to ~/.config/flowmic/device_pub. Both pins are established over trusted USB, so no
# trust-on-first-use or shared secret exists. The computer's private key never leaves
# ~/.config/flowmic/mac_key; the device stores only the public key.
# Requires the receiver to be installed first (mac/install-receiver.sh) so mac_key exists.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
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

receiver=""
for candidate in \
    "$HOME/Library/Application Support/flowmic/flowmic-receiver" \
    "$root/mac/build/flowmic"; do
    if [ -x "$candidate" ]; then
        receiver="$candidate"
        break
    fi
done
if [ -z "$receiver" ]; then
    echo "receiver binary not found; run ./mac/install-receiver.sh first" >&2
    exit 1
fi

mac_pub="$("$receiver" --print-mac-pub 2>/dev/null)" || {
    echo "error: could not load/create the computer identity key" >&2
    exit 1
}
case "$mac_pub" in
    *[!0-9a-f]*|"") echo "error: invalid computer public key from receiver" >&2; exit 1 ;;
esac
[ "${#mac_pub}" -eq 130 ] || { echo "error: invalid computer public key length" >&2; exit 1; }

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

secrets_dir="${FLOWMIC_SECRETS_DIR:-$HOME/.config/flowmic}"
"$py" - "$port" "$mac_pub" "$secrets_dir" <<'PY'
import os
import sys
import time
import serial

port, mac_pub, secrets_dir = sys.argv[1], sys.argv[2], sys.argv[3]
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

time.sleep(1.5)
ser.write(("FLOWMIC_PAIR " + mac_pub + "\n").encode())
ser.flush()

buf = ""
found = None
dev_pub_hex = None
deadline = time.time() + 10
while time.time() < deadline:
    chunk = ser.read(512)
    if not chunk:
        time.sleep(0.02)
        continue
    text = chunk.decode("utf-8", "replace")
    buf += text
    for line in text.splitlines():
        if "paired with computer" in line or "FLOWMIC_PAIR" in line:
            print(line)
    for line in buf.splitlines():
        if line.startswith("FLOWMIC_PAIR_OK "):
            candidate = line.split(" ", 1)[1].strip()
            if len(candidate) == 130 and all(c in "0123456789abcdef" for c in candidate):
                dev_pub_hex = candidate
                found = "ok"
    if found == "ok":
        break
    if "FLOWMIC_PAIR_ERR" in buf:
        found = "err"
        break
ser.close()
if found != "ok" or dev_pub_hex is None:
    print(f"error: device did not accept pairing (response: {found or 'timeout'})", file=sys.stderr)
    sys.exit(1)

dev_pub = bytes.fromhex(dev_pub_hex)
if len(dev_pub) != 65 or dev_pub[0] != 0x04:
    print("error: device returned an invalid public key", file=sys.stderr)
    sys.exit(1)
os.makedirs(secrets_dir, mode=0o700, exist_ok=True)
os.chmod(secrets_dir, 0o700)
path = os.path.join(secrets_dir, "device_pub")
tmp = f"{path}.tmp.{os.getpid()}"
fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
try:
    os.write(fd, dev_pub)
    os.fsync(fd)
finally:
    os.close(fd)
os.replace(tmp, path)
print(f"saved pinned device key {path} (mode 0600)")
print("paired this computer with the device over USB")
PY

# Restart the receiver so it loads the freshly pinned device key.
domain="gui/$(id -u)"
if launchctl print "$domain/com.flowmic.receiver" >/dev/null 2>&1; then
    launchctl kickstart -k "$domain/com.flowmic.receiver" >/dev/null 2>&1 || true
    echo "restarted com.flowmic.receiver"
fi
