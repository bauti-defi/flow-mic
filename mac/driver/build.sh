#!/usr/bin/env bash
# Builds the "Waveshare Mic" virtual audio device from BlackHole (ExistentialAudio/BlackHole),
# pinned to an exact upstream commit. No Xcode needed: plain clang + codesign (ad-hoc).
#
# Devices produced (they share one ring buffer):
#   "Waveshare Mic"       visible, input only   -> pick this as the microphone in any app
#   "Waveshare Mic Feed"  hidden,  output only  -> the espmic receiver writes here
set -euo pipefail

BLACKHOLE_REPO=https://github.com/ExistentialAudio/BlackHole.git
BLACKHOLE_TAG=v0.7.3
BLACKHOLE_COMMIT=fd80bb03a7e64de91f95698acff67168d28ab195

here="$(cd "$(dirname "$0")" && pwd)"
out="$here/build"
src="$out/BlackHole"
bundle="$out/EspMic.driver"

mkdir -p "$out"
if [ ! -d "$src/.git" ]; then
    git clone -q --depth 1 -b "$BLACKHOLE_TAG" "$BLACKHOLE_REPO" "$src"
fi
actual="$(git -C "$src" rev-parse HEAD)"
if [ "$actual" != "$BLACKHOLE_COMMIT" ]; then
    echo "BlackHole commit mismatch: expected $BLACKHOLE_COMMIT, got $actual" >&2
    exit 1
fi

rm -rf "$bundle"
mkdir -p "$bundle/Contents/MacOS" "$bundle/Contents/Resources"

# BlackHole hard-codes the "Virtual" transport type. Chromium-based apps (e.g. Wispr Flow) label
# such devices "Name (Virtual)" and hide them from their microphone lists, so report "unknown".
sed 's/kAudioDeviceTransportTypeVirtual/kDevice_TransportType/' "$src/BlackHole/BlackHole.c" > "$out/EspMic.c"
grep -q kDevice_TransportType "$out/EspMic.c"

clang -bundle -O2 -arch arm64 -arch x86_64 -mmacosx-version-min=12.0 \
    -DkDriver_Name='"EspMic"' \
    -DkPlugIn_BundleID='"com.espmic.driver"' \
    -DkPlugIn_Icon='"BlackHole.icns"' \
    -DkHas_Driver_Name_Format=false \
    -DkManufacturer_Name='"esp-mic"' \
    -DkDevice_Name='"Waveshare Mic"' \
    -DkDevice_IsHidden=false \
    -DkDevice_HasInput=true \
    -DkDevice_HasOutput=false \
    -DkDevice2_Name='"Waveshare Mic Feed"' \
    -DkDevice2_IsHidden=true \
    -DkDevice2_HasInput=false \
    -DkDevice2_HasOutput=true \
    -DkNumber_Of_Channels=1 \
    -DkSampleRates=48000 \
    -DkCanBeDefaultSystemDevice=false \
    -DkDevice_TransportType=kAudioDeviceTransportTypeUnknown \
    -framework CoreAudio -framework CoreFoundation -framework Accelerate \
    -o "$bundle/Contents/MacOS/EspMic" \
    "$out/EspMic.c"

cp "$src/BlackHole/BlackHole.icns" "$bundle/Contents/Resources/"
sed -e 's/\${EXECUTABLE_NAME}/EspMic/' \
    -e 's/\$(PRODUCT_BUNDLE_IDENTIFIER)/com.espmic.driver/' \
    -e 's/\${PRODUCT_NAME}/EspMic/' \
    -e 's/\$(MARKETING_VERSION)/0.7.3/' \
    "$src/BlackHole/BlackHole.plist" > "$bundle/Contents/Info.plist"
plutil -lint "$bundle/Contents/Info.plist" >/dev/null

codesign --force --sign - "$bundle"
echo "built $bundle"
