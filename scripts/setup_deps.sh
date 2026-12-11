#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
THIRD_PARTY="$ROOT_DIR/third_party"
FW_DIR="$THIRD_PARTY/realtek_fw"

echo "==> [1/4] Checking Homebrew dependencies..."
for pkg in cmake pkg-config libusb ffmpeg; do
    if brew list --versions "$pkg" >/dev/null 2>&1; then
        echo "  [OK] $pkg already installed"
    else
        echo "  [INSTALL] $pkg"
        brew install "$pkg"
    fi
done

mkdir -p "$THIRD_PARTY" "$FW_DIR"

echo "==> [2/4] Cloning bluekitchen/btstack..."
if [ ! -d "$THIRD_PARTY/btstack/.git" ]; then
    git clone --depth 1 https://github.com/bluekitchen/btstack.git "$THIRD_PARTY/btstack"
else
    echo "  [OK] third_party/btstack already present"
fi

echo "==> [3/4] Cloning EHfive/ldacBT..."
if [ ! -d "$THIRD_PARTY/ldacBT/.git" ]; then
    git clone --depth 1 --recurse-submodules https://github.com/EHfive/ldacBT.git "$THIRD_PARTY/ldacBT"
else
    echo "  [OK] third_party/ldacBT already present"
fi

echo "==> [4/4] Fetching Realtek RTL8761BU firmware from linux-firmware..."
FW_BASE_URL="https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/rtl_bt"
for f in rtl8761bu_fw.bin rtl8761bu_config.bin rtl8761b_fw.bin rtl8761b_config.bin; do
    if [ ! -f "$FW_DIR/$f" ]; then
        echo "  Downloading $f..."
        curl -fSL "$FW_BASE_URL/$f" -o "$FW_DIR/$f" || echo "  [WARN] Could not fetch $f (optional)"
    else
        echo "  [OK] $f already present"
    fi
    # BTstack's btstack_chipset_realtek looks up extensionless filenames (e.g. rtl8761bu_fw, rtl8761bu_config)
    base="${f%.bin}"
    if [ -f "$FW_DIR/$f" ] && [ ! -f "$FW_DIR/$base" ]; then
        cp "$FW_DIR/$f" "$FW_DIR/$base"
    fi
done

echo "==> Setup complete!"
ls -lh "$FW_DIR"
