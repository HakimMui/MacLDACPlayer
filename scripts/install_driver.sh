#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DRIVER_SRC="$ROOT_DIR/build/MacLDACAudio.driver"
DRIVER_DST="/Library/Audio/Plug-Ins/HAL/MacLDACAudio.driver"

if [ ! -d "$DRIVER_SRC" ]; then
    echo "Driver not built yet. Building first..."
    "$ROOT_DIR/scripts/build_app.sh"
fi

echo "==> Installing MacLDACAudio.driver to /Library/Audio/Plug-Ins/HAL/..."
sudo rm -rf "$DRIVER_DST"
sudo cp -R "$DRIVER_SRC" "$DRIVER_DST"
sudo chown -R root:wheel "$DRIVER_DST"
sudo codesign --force --deep --sign - "$DRIVER_DST" 2>/dev/null || true

echo "==> Restarting macOS CoreAudio daemon (coreaudiod)..."
sudo killall coreaudiod || true

echo "==> Done! 'WH-1000XM4 (LDAC)' is now available in macOS Sound Output!"
