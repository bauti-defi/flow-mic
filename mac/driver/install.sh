#!/usr/bin/env bash
# Installs the built driver into the system HAL plug-in folder and restarts coreaudiod.
# Asks for an admin password through the standard macOS dialog.
set -euo pipefail
bundle="$(cd "$(dirname "$0")" && pwd)/build/EspMic.driver"
[ -d "$bundle" ] || { echo "run build.sh first" >&2; exit 1; }
codesign --verify "$bundle"
dest=/Library/Audio/Plug-Ins/HAL/EspMic.driver
# Root cannot read ~/Desktop (TCC), so stage the bundle in a private temp dir first.
stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
ditto "$bundle" "$stage/EspMic.driver"
osascript -e "do shell script \"rm -rf '$dest' && cp -R '$stage/EspMic.driver' '$dest' && chown -R root:wheel '$dest' && chmod -R u=rwX,go=rX '$dest' && killall coreaudiod\" with administrator privileges"
echo "installed $dest"
