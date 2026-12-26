#!/usr/bin/env bash
# Builds the flowmic receiver and installs it as a per-user LaunchAgent:
# starts at login, restarts if it exits. Logs: ~/Library/Logs/flowmic.log
#
#   ./install-receiver.sh             install or update
#   ./install-receiver.sh --uninstall remove the agent and binary
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
label=com.flowmic.receiver
app_dir="$HOME/Library/Application Support/flowmic"
bin="$app_dir/flowmic-receiver"
sign_dir="$app_dir/signing"
sign_keychain="$sign_dir/identity.keychain-db"
sign_password_file="$sign_dir/keychain-password"
sign_cert_name="Flow Mic Local Signing"
sign_identifier="com.flowmic.receiver"
sign_available=0
sign_identity=""
sign_keychain_password=""
plist="$HOME/Library/LaunchAgents/$label.plist"
log="$HOME/Library/Logs/flowmic.log"
domain="gui/$(id -u)"

# Creates the persistent self-signed code-signing identity used to give every
# receiver build the same designated requirement (identifier + certificate),
# so TCC keeps Accessibility/PostEvent across rebuilds. Dedicated keychain in
# the app directory: no login-keychain changes and no keychain GUI prompts.
create_signing_identity() {
    local tmp_dir pw sha kc
    tmp_dir="$(mktemp -d "$app_dir/.signing.XXXXXX")" || return 1
    if ! pw="$(/usr/bin/openssl rand -hex 24 2>/dev/null)" || [ -z "$pw" ]; then
        rm -rf "$tmp_dir"
        return 1
    fi
    cat > "$tmp_dir/openssl.cnf" <<'EOF'
[req]
distinguished_name = dn
prompt = no
x509_extensions = v3_codesign
[dn]
CN = Flow Mic Local Signing
[v3_codesign]
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature
extendedKeyUsage = critical,codeSigning
subjectKeyIdentifier = hash
EOF
    if ! /usr/bin/openssl req -x509 -newkey rsa:2048 -nodes \
        -keyout "$tmp_dir/key.pem" -out "$tmp_dir/cert.pem" \
        -days 3650 -config "$tmp_dir/openssl.cnf" >/dev/null 2>&1; then
        rm -rf "$tmp_dir"
        return 1
    fi
    kc="$tmp_dir/identity.keychain-db"
    if ! security create-keychain -p "$pw" "$kc" >/dev/null 2>&1 ||
       ! security unlock-keychain -p "$pw" "$kc" >/dev/null 2>&1 ||
       ! security import "$tmp_dir/key.pem" -k "$kc" -T /usr/bin/codesign -T /usr/bin/security >/dev/null 2>&1 ||
       ! security import "$tmp_dir/cert.pem" -k "$kc" -T /usr/bin/codesign -T /usr/bin/security >/dev/null 2>&1 ||
       ! security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k "$pw" "$kc" >/dev/null 2>&1; then
        rm -rf "$tmp_dir"
        return 1
    fi
    sha="$(security find-certificate -c "$sign_cert_name" -Z "$kc" 2>/dev/null |
           awk '/SHA-1 hash:/ { print tolower($3); exit }' || true)"
    if [ -z "$sha" ]; then
        rm -rf "$tmp_dir"
        return 1
    fi
    if ! ( umask 077; printf '%s\n' "$pw" > "$tmp_dir/keychain-password" ); then
        rm -rf "$tmp_dir"
        return 1
    fi
    chmod 600 "$kc" "$tmp_dir/keychain-password"
    # Keep only the keychain and its password file in the final signing directory.
    find "$tmp_dir" -mindepth 1 -maxdepth 1 \
        ! -name "$(basename "$kc")" ! -name keychain-password -exec rm -rf {} +
    if [ -e "$sign_dir" ] || ! mv "$tmp_dir" "$sign_dir"; then
        rm -rf "$tmp_dir"
        return 1
    fi
    sign_identity="$sha"
    sign_keychain_password="$pw"
    sign_available=1
    return 0
}

prepare_signing_identity() {
    sign_available=0
    sign_identity=""
    sign_keychain_password=""
    if [ -e "$sign_dir" ]; then
        if [ ! -f "$sign_keychain" ] || [ ! -f "$sign_password_file" ]; then
            echo "error: $sign_dir is incomplete. Remove it to recreate the local signing identity (you will need to re-grant Accessibility once)." >&2
            exit 1
        fi
        sign_keychain_password="$(cat "$sign_password_file")"
        chmod 600 "$sign_keychain" "$sign_password_file" 2>/dev/null || true
        if [ -z "$sign_keychain_password" ] ||
           ! security unlock-keychain -p "$sign_keychain_password" "$sign_keychain" >/dev/null 2>&1; then
            echo "error: cannot unlock local signing keychain $sign_keychain. Remove $sign_dir to recreate it (you will need to re-grant Accessibility once)." >&2
            exit 1
        fi
        sign_identity="$(security find-certificate -c "$sign_cert_name" -Z "$sign_keychain" 2>/dev/null |
                         awk '/SHA-1 hash:/ { print tolower($3); exit }' || true)"
        if [ -z "$sign_identity" ]; then
            echo "error: local signing certificate missing from $sign_keychain. Remove $sign_dir to recreate it (you will need to re-grant Accessibility once)." >&2
            exit 1
        fi
        sign_available=1
        return 0
    fi
    if ! create_signing_identity; then
        echo "warning: could not create a local signing identity; installing an ad-hoc signed binary." >&2
        echo "warning: macOS will require remove/re-add in Accessibility after each rebuild." >&2
    fi
}

sign_binary() {
    local src="$1" dst="$2" out status
    if ! security unlock-keychain -p "$sign_keychain_password" "$sign_keychain" >/dev/null 2>&1; then
        echo "error: cannot unlock local signing keychain $sign_keychain" >&2
        return 1
    fi
    cp "$src" "$dst" || return 1
    if ! out="$(codesign --force --keychain "$sign_keychain" --identifier "$sign_identifier" \
                          -s "$sign_identity" "$dst" 2>&1)"; then
        echo "error: codesign failed: $out" >&2
        return 1
    fi
    codesign --verify --strict "$dst" >/dev/null 2>&1
    status=$?
    security lock-keychain "$sign_keychain" >/dev/null 2>&1 || true
    return "$status"
}

designated_requirement() {
    { codesign -d -r - "$1" 2>&1 || true; } |
        awk '/designated =>/ { line=$0; sub(/^#* *designated => /, "", line); print line; exit }'
}

cdhash_of() {
    { codesign -dvvv "$1" 2>&1 || true; } |
        awk -F= '/^CDHash=/ { hash=$2 } END { print hash }'
}

if [ "${1:-}" = "--uninstall" ]; then
    launchctl bootout "$domain/$label" 2>/dev/null || true
    rm -f "$plist" "$bin" "$app_dir/flowmic"
    rm -rf "$sign_dir"
    rmdir "$app_dir" 2>/dev/null || true
    rm -f "$log"
    echo "uninstalled $label (for full removal incl. driver and secrets run scripts/uninstall.sh)"
    exit 0
fi

mkdir -p "$here/build" "$app_dir" "$HOME/Library/LaunchAgents" "$HOME/Library/Logs"
swiftc -O -swift-version 5 "$here/receiver/main.swift" -o "$here/build/flowmic"
prepare_signing_identity

# Optional environment passed to the LaunchAgent:
#   FLOWMIC_HOST=192.168.1.50 ./install-receiver.sh   (skip mDNS; useful across subnets)
#   FLOWMIC_PTT_KEY=none                              (disable Fn dictation key)
#   FLOWMIC_ENTER_DELAY=0.4                           (seconds to wait before Return)
env_entries=""
add_env() {
    env_entries+="        <key>$1</key><string>$2</string>
"
}
if [ -n "${FLOWMIC_HOST:-}" ]; then
    case "$FLOWMIC_HOST" in
        *[!A-Za-z0-9.:_-]*) echo "FLOWMIC_HOST contains unsupported characters" >&2; exit 2 ;;
    esac
    add_env FLOWMIC_HOST "$FLOWMIC_HOST"
fi
if [ -n "${FLOWMIC_PTT_KEY:-}" ]; then
    case "$FLOWMIC_PTT_KEY" in
        *[!A-Za-z0-9_-]*) echo "FLOWMIC_PTT_KEY contains unsupported characters" >&2; exit 2 ;;
    esac
    add_env FLOWMIC_PTT_KEY "$FLOWMIC_PTT_KEY"
fi
if [ -n "${FLOWMIC_ENTER_DELAY:-}" ]; then
    case "$FLOWMIC_ENTER_DELAY" in
        *[!0-9.]*) echo "FLOWMIC_ENTER_DELAY must be a number of seconds" >&2; exit 2 ;;
    esac
    add_env FLOWMIC_ENTER_DELAY "$FLOWMIC_ENTER_DELAY"
fi
env_block=""
if [ -n "$env_entries" ]; then
    env_block="    <key>EnvironmentVariables</key>
    <dict>
${env_entries}    </dict>
"
fi

new_plist="$(mktemp)"
work_dir="$(mktemp -d)"
trap 'rm -rf "$work_dir"; rm -f "$new_plist"' EXIT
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

# Sign the build with the persistent local identity when available so the designated
# requirement (and thus the TCC Accessibility/PostEvent grant) stays stable across rebuilds.
candidate="$here/build/flowmic"
if [ "$sign_available" = 1 ]; then
    candidate="$work_dir/flowmic"
    if ! sign_binary "$here/build/flowmic" "$candidate"; then
        echo "error: could not sign the receiver with the local identity; leaving $bin unchanged" >&2
        exit 1
    fi
fi

had_bin=0
installed_cdhash=""
installed_dr=""
if [ -f "$bin" ]; then
    had_bin=1
    installed_cdhash="$(cdhash_of "$bin")"
    installed_dr="$(designated_requirement "$bin")"
fi
candidate_cdhash="$(cdhash_of "$candidate")"
candidate_dr="$(designated_requirement "$candidate")"

binary_unchanged=0
if [ "$had_bin" = 1 ]; then
    if [ -n "$installed_cdhash" ] && [ "$installed_cdhash" = "$candidate_cdhash" ]; then
        binary_unchanged=1
    else
        case "$installed_dr" in
            cdhash\ H*)
                # Pre-existing ad-hoc (linker-signed) binary: compare the raw build byte for
                # byte so an unchanged checkout leaves that binary and its TCC grant alone.
                if cmp -s "$here/build/flowmic" "$bin"; then
                    binary_unchanged=1
                fi
                ;;
        esac
    fi
fi

# launchctl bootout + immediate bootstrap can race and fail with error 5; retry briefly.
start_agent() {
    local attempt
    for attempt in 1 2 3; do
        if launchctl bootstrap "$domain" "$plist" 2>/dev/null; then return 0; fi
        sleep 1
        launchctl bootout "$domain/$label" 2>/dev/null || true
        sleep 1
    done
    launchctl bootstrap "$domain" "$plist"
}

# Leave an unchanged installed binary untouched: replacing it would revoke its TCC grant.
if [ "$binary_unchanged" = 1 ] && [ -f "$plist" ] && cmp -s "$new_plist" "$plist"; then
    launchctl bootout "$domain/$label" 2>/dev/null || true
    echo "receiver unchanged; keeping installed binary and its permissions"
    start_agent
    exit 0
fi

launchctl bootout "$domain/$label" 2>/dev/null || true
replaced=0
permission_reset=0
if [ "$binary_unchanged" = 0 ]; then
    if [ "$had_bin" = 1 ]; then
        replaced=1
        if [ -n "$installed_dr" ] && [ "$installed_dr" != "$candidate_dr" ]; then
            permission_reset=1
        fi
    fi
    install -m 0755 "$candidate" "$bin"
fi
mv "$new_plist" "$plist"
chmod 644 "$plist"

start_agent
rm -f "$app_dir/flowmic"
echo "installed $label; logs: $log"
if [ "$replaced" = 1 ]; then
    if [ "$permission_reset" = 1 ]; then
        echo "The receiver binary changed and its macOS code requirement changed, so macOS will not carry over the old Accessibility/PostEvent grant."
        echo "Re-grant it once:"
        echo "  1. Open System Settings > Privacy & Security > Accessibility:"
        echo "     open \"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility\""
        echo "  2. Select old flowmic entries and press minus (Remove)."
        echo "  3. Run: launchctl kickstart -k gui/$(id -u)/$label"
        echo "  4. When flowmic-receiver appears in the list, toggle it on."
        if [ "$sign_available" = 1 ]; then
            echo "This build is signed with the persistent local identity in $sign_dir, so later rebuilds keep the grant."
        else
            echo "Stable signing is unavailable on this machine, so each rebuild needs this remove/re-add."
        fi
    else
        echo "Receiver rebuilt with the same local signing identity; macOS normally keeps the Accessibility/PostEvent grant."
        echo "If Fn or Return stop working, remove old flowmic entries in System Settings > Privacy & Security > Accessibility,"
        echo "restart the receiver, then toggle it on:"
        echo "  open \"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility\""
        echo "  launchctl kickstart -k gui/$(id -u)/$label"
    fi
fi
if [ "$replaced" = 0 ]; then
    if [ "$had_bin" = 1 ]; then
        echo "LaunchAgent updated; keeping installed binary and its permissions"
    else
        echo "First run: allow flowmic-receiver under System Settings > Privacy & Security > Accessibility (needed to press Fn for Wispr Flow and Return for PLUS). If it isn't listed, click + and pick $bin."
        if [ "$sign_available" = 1 ]; then
            echo "Signed with the persistent local identity in $sign_dir; later rebuilds keep this permission."
        fi
    fi
fi
