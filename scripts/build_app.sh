#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
APP_BUNDLE="$ROOT_DIR/build/MacLDACPlayer.app"

echo "==> [1/3] Building C Core Engine (libldac_core.a + ldac_cli_test)..."
cmake -S "$ROOT_DIR" -B "$ROOT_DIR/build"
cmake --build "$ROOT_DIR/build" -j 8

echo "==> [2/3] Building Native SwiftUI macOS App..."
cd "$ROOT_DIR/ui_macos"
swift build -c release

BIN_PATH="$ROOT_DIR/ui_macos/.build/release/MacLDACPlayer"

echo "==> [3/3] Packaging $APP_BUNDLE..."
rm -rf "$APP_BUNDLE"
mkdir -p "$APP_BUNDLE/Contents/MacOS" "$APP_BUNDLE/Contents/Resources/realtek_fw"

cp "$BIN_PATH" "$APP_BUNDLE/Contents/MacOS/MacLDACPlayer"
cp "$ROOT_DIR/third_party/realtek_fw/"rtl8761* "$APP_BUNDLE/Contents/Resources/realtek_fw/"
if [ -d "$ROOT_DIR/build/MacLDACAudio.driver" ]; then
    mkdir -p "$ROOT_DIR/build/MacLDACAudio.driver/Contents/Resources"
    codesign --force --deep --sign - "$ROOT_DIR/build/MacLDACAudio.driver" 2>/dev/null || true
    cp -R "$ROOT_DIR/build/MacLDACAudio.driver" "$APP_BUNDLE/Contents/Resources/MacLDACAudio.driver"
fi

cat > "$APP_BUNDLE/Contents/Info.plist" << 'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleExecutable</key>
    <string>MacLDACPlayer</string>
    <key>CFBundleIdentifier</key>
    <string>com.macldac.player</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>MacLDACPlayer</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>14.2</string>
    <key>NSMicrophoneUsageDescription</key>
    <string>MacLDACPlayer reads audio from the WH-1000XM4 (LDAC) virtual audio loopback device to stream it over LDAC 990 kbps.</string>
    <key>NSAudioCaptureUsageDescription</key>
    <string>MacLDACPlayer captures macOS system audio (Apple Music, Spotify, YouTube, etc.) to stream Hi-Res LDAC 990 kbps to your Bluetooth headphones.</string>
    <key>NSAppSleepDisabled</key>
    <true/>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
EOF

# Bundle all non-system dylibs (libusb, ffmpeg, etc.) so the .app is 100% standalone without Homebrew
echo "==> [3.5/4] Bundling standalone dylibs (libusb + FFmpeg)..."
python3 "$ROOT_DIR/scripts/bundle_dylibs.py" "$APP_BUNDLE"

# Ad-hoc sign so macOS Gatekeeper / local launch runs smoothly without sandbox
codesign --force --deep --sign - "$APP_BUNDLE" 2>/dev/null || true

echo "==> Build Complete!"
echo "    App Bundle : $APP_BUNDLE"
echo "    CLI Tool   : $ROOT_DIR/build/ldac_cli_test"
echo "    Launch App : open \"$APP_BUNDLE\""
