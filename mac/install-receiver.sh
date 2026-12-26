#!/usr/bin/env bash
# Builds the espmic receiver and installs it as a per-user LaunchAgent:
# starts at login, restarts if it exits. Logs: ~/Library/Logs/espmic.log
#
#   ./install-receiver.sh             install or update
#   ./install-receiver.sh --uninstall remove the agent and binary
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
label=com.espmic.receiver
app_dir="$HOME/Library/Application Support/espmic"
bin="$app_dir/espmic"
plist="$HOME/Library/LaunchAgents/$label.plist"
log="$HOME/Library/Logs/espmic.log"
domain="gui/$(id -u)"

launchctl bootout "$domain/$label" 2>/dev/null || true

if [ "${1:-}" = "--uninstall" ]; then
    rm -f "$plist" "$bin"
    rmdir "$app_dir" 2>/dev/null || true
    rm -f "$log"
    echo "uninstalled $label (for full removal incl. driver and secrets run scripts/uninstall.sh)"
    exit 0
fi

mkdir -p "$here/build" "$app_dir" "$HOME/Library/LaunchAgents" "$HOME/Library/Logs"
swiftc -O -swift-version 5 "$here/receiver/main.swift" -o "$here/build/espmic"

# Optional environment passed to the LaunchAgent:
#   ESPMIC_HOST=[redacted-ip] ./install-receiver.sh   (skip mDNS; useful across subnets)
#   ESPMIC_PTT_KEY=none                              (disable Fn dictation key)
#   ESPMIC_ENTER_DELAY=0.4                           (seconds to wait before Return)
env_entries=""
add_env() {
    env_entries+="        <key>$1</key><string>$2</string>
"
}
if [ -n "${ESPMIC_HOST:-}" ]; then
    case "$ESPMIC_HOST" in
        *[!A-Za-z0-9.:_-]*) echo "ESPMIC_HOST contains unsupported characters" >&2; exit 2 ;;
    esac
    add_env ESPMIC_HOST "$ESPMIC_HOST"
fi
if [ -n "${ESPMIC_PTT_KEY:-}" ]; then
    case "$ESPMIC_PTT_KEY" in
        *[!A-Za-z0-9_-]*) echo "ESPMIC_PTT_KEY contains unsupported characters" >&2; exit 2 ;;
    esac
    add_env ESPMIC_PTT_KEY "$ESPMIC_PTT_KEY"
fi
if [ -n "${ESPMIC_ENTER_DELAY:-}" ]; then
    case "$ESPMIC_ENTER_DELAY" in
        *[!0-9.]*) echo "ESPMIC_ENTER_DELAY must be a number of seconds" >&2; exit 2 ;;
    esac
    add_env ESPMIC_ENTER_DELAY "$ESPMIC_ENTER_DELAY"
fi
env_block=""
if [ -n "$env_entries" ]; then
    env_block="    <key>EnvironmentVariables</key>
    <dict>
${env_entries}    </dict>
"
fi

new_plist="$(mktemp)"
trap 'rm -f "$new_plist"' EXIT
cat > "$new_plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>$label</string>
    <key>ProgramArguments</key><array><string>$bin</string></array>
    <key>RunAtLoad</key><true/>
    <key>KeepAlive</key><true/>
    <key>ThrottleInterval</key><integer>5</integer>
    <key>ProcessType</key><string>Interactive</string>
${env_block}    <key>StandardErrorPath</key><string>$log</string>
    <key>StandardOutPath</key><string>$log</string>
</dict>
</plist>
EOF
plutil -lint "$new_plist" >/dev/null

# macOS ties Accessibility/PostEvent permission to the exact binary hash. Replacing an
# unchanged binary would silently revoke it, so leave it alone and only restart the agent.
if cmp -s "$here/build/espmic" "$bin" && [ -f "$plist" ] && cmp -s "$new_plist" "$plist"; then
    echo "receiver unchanged; keeping installed binary and its permissions"
    launchctl bootstrap "$domain" "$plist"
    exit 0
fi
replaced=0
if ! cmp -s "$here/build/espmic" "$bin"; then
    [ -f "$bin" ] && replaced=1
    install -m 0755 "$here/build/espmic" "$bin"
fi
mv "$new_plist" "$plist"
chmod 644 "$plist"

launchctl bootstrap "$domain" "$plist"
echo "installed $label; logs: $log"
if [ "$replaced" = 1 ]; then
    echo "The receiver binary changed, so macOS may refuse to press Fn until you re-grant it:"
    echo "  1. System Settings > Privacy & Security > Accessibility: select espmic and press minus (Remove)"
    echo "  2. launchctl kickstart -k gui/$(id -u)/com.espmic.receiver"
    echo "  3. When espmic reappears in the list, toggle it on"
fi
echo "First run: allow espmic under System Settings > Privacy & Security > Accessibility (needed to press Fn for Wispr Flow). If it isn't listed, click + and pick ~/Library/Application Support/espmic/espmic."
