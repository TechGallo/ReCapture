#!/bin/sh
set -eu

macos_directory=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
capture_directory=$("$macos_directory/build-capture.sh")
case "${1:-}" in
    "") name="ReCapture Probe"; executable=ReCaptureProbe; definition=PROBE ;;
    --viewer) name=ReCapture; executable=ReCapture; definition=VIEWER ;;
    *) printf '%s\n' 'Uso: build-probe.sh [--viewer]' >&2; exit 2 ;;
esac
bundle="$macos_directory/../build/macos/$name.app"
contents="$bundle/Contents"

mkdir -p "$contents/MacOS" "$contents/Resources/hd60s/data"
if [ "$definition" = VIEWER ]; then
    helpers="start"
    rm -f "$contents/Resources/hd60s/demux"
else
    helpers="start demux"
fi
for helper in $helpers; do
    cp "$capture_directory/$helper" "$contents/Resources/hd60s/$helper"
    codesign --force --sign - "$contents/Resources/hd60s/$helper"
done
cp "$capture_directory/LICENSE" "$contents/Resources/hd60s/"
cp "$capture_directory/data/cold-init-replay.txt" "$contents/Resources/hd60s/data/"
cp "$macos_directory/../icons/ReCapture.icns" "$contents/Resources/ReCapture.icns"
cp "$macos_directory/Probe-Info.plist" "$contents/Info.plist"
if [ "$definition" = VIEWER ]; then
    /usr/libexec/PlistBuddy -c 'Set :CFBundleExecutable ReCapture' \
        -c 'Set :CFBundleIdentifier com.techgallo.recapture' \
        -c 'Set :CFBundleName ReCapture' "$contents/Info.plist"

    stream_obj="$macos_directory/../build/macos/HD60SStream.o"
    xcrun clang++ -arch arm64 -mmacosx-version-min=14.0 -std=c++17 -O2 -Wall -Wextra \
        -I"$macos_directory/vendor/hd60s-arm64/src" \
        -c "$macos_directory/HD60SStream.cpp" -o "$stream_obj"

    xcrun swiftc -target arm64-apple-macos14.0 -enable-bare-slash-regex \
        -module-cache-path "$macos_directory/../build/macos/ModuleCache" -O \
        -import-objc-header "$macos_directory/HD60SStream.h" \
        -D "$definition" \
        "$macos_directory/CaptureProbe.swift" "$macos_directory/ViewerUI.swift" "$macos_directory/VideoView.swift" "$macos_directory/AudioPlayback.swift" \
        "$stream_obj" -framework IOKit -framework CoreFoundation -framework CoreVideo -Xlinker -lc++ \
        -o "$contents/MacOS/$executable"
else
    xcrun swiftc -target arm64-apple-macos14.0 -enable-bare-slash-regex \
        -module-cache-path "$macos_directory/../build/macos/ModuleCache" -O \
        -D "$definition" \
        "$macos_directory/CaptureProbe.swift" "$macos_directory/VideoView.swift" "$macos_directory/AudioPlayback.swift" \
        -o "$contents/MacOS/$executable"
fi

codesign --force --sign - "$bundle"
codesign --verify --deep --strict "$bundle"
printf '%s\n' "$bundle"
