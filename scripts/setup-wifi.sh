#!/usr/bin/env bash
# Queues Wi-Fi credentials for runtime provisioning over the trusted USB serial console
# (nothing is compiled into the firmware and no shared secret is stored on the Mac).
# The queued network is sent to the device by scripts/flash-firmware.sh (via
# scripts/provision-wifi.sh) and then removed locally; the device remembers it in its own
# NVS and keeps it across normal reflashes. Override the directory with
# FLOWMIC_SECRETS_DIR. The network must be 2.4 GHz and WPA2/WPA3 (8-63 char password).
set -euo pipefail
export LC_ALL=C  # SSID/password limits are in bytes, not characters

dir="${FLOWMIC_SECRETS_DIR:-$HOME/.config/flowmic}"
nets_file="$dir/wifi_networks"

# Non-interactive: set FLOWMIC_WIFI_SSID and FLOWMIC_WIFI_PASS in the environment.
if [ -n "${FLOWMIC_WIFI_SSID:-}" ]; then
    ssid="$FLOWMIC_WIFI_SSID"
else
    read -r -p "Wi-Fi network name (2.4 GHz): " ssid
fi
if [ -n "${FLOWMIC_WIFI_PASS:-}" ]; then
    pass="$FLOWMIC_WIFI_PASS"
else
    read -r -s -p "Wi-Fi password: " pass
    echo
fi

for v in "$ssid" "$pass"; do
    case "$v" in
        *\"*|*\\*) echo "names/passwords containing \" or \\ are not supported" >&2; exit 1 ;;
        *[[:cntrl:]]*) echo "names/passwords containing control characters are not supported" >&2; exit 1 ;;
    esac
done
[ ${#ssid} -ge 1 ] && [ ${#ssid} -le 32 ] || { echo "network name must be 1-32 bytes" >&2; exit 1; }
[ ${#pass} -ge 8 ] && [ ${#pass} -le 63 ] || { echo "WPA2 password must be 8-63 characters" >&2; exit 1; }

umask 077
mkdir -p "$dir"
chmod 700 "$dir"

# Pending credentials to provision over USB serial on the next flash; newest 8, deduplicated.
saved_ssids=()
saved_passes=()
if [ -s "$nets_file" ]; then
    while IFS=$'\t' read -r h_ssid h_pass; do
        [ -n "$h_ssid" ] || continue
        saved_ssids+=("$h_ssid")
        saved_passes+=("$h_pass")
    done < "$nets_file"
fi
found=0
for i in "${!saved_ssids[@]}"; do
    if [ "${saved_ssids[$i]}" = "$ssid" ]; then
        saved_passes[$i]="$pass"
        found=1
        break
    fi
done
if [ "$found" = 0 ]; then
    saved_ssids+=("$ssid")
    saved_passes+=("$pass")
fi
while [ "${#saved_ssids[@]}" -gt 8 ]; do
    saved_ssids=("${saved_ssids[@]:1}")
    saved_passes=("${saved_passes[@]:1}")
done

tmp_nets="$(mktemp "$dir/.wifi_networks.XXXXXX")"
: > "$tmp_nets"
for i in "${!saved_ssids[@]}"; do
    printf '%s\t%s\n' "${saved_ssids[$i]}" "${saved_passes[$i]}" >> "$tmp_nets"
done
chmod 600 "$tmp_nets"
mv "$tmp_nets" "$nets_file"
echo "queued Wi-Fi provisioning for ${#saved_ssids[@]} network(s) in $nets_file"
