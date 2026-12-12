#!/usr/bin/env bash
# Run in a disposable checkout with PlatformIO and esptool 5 installed.
set -euo pipefail
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# Rebuild the app version even on incremental runs. Package the first image
# exactly as a release, then relink the same app with a different identity.
build=.pio/build/esp32s3
build_version() {
    rm -f "$build/generated/kube32_build_info.h"
    KUBE32_VERSION="$1" pio run -e esp32s3
    python3 scripts/release/package-firmware.py --version "$1" --out "$work"
}

build_version emu-base
build_version emu-upgrade
python3 tools/ci/esp_emu_smoke.py --emulator "${ESP_EMU_PATH:-esp-emu}" \
    --flash "$work/kube32-firmware-esp32s3-emu-base.bin" \
    --initial "$work/kube32-firmware-esp32s3-emu-base-app.bin" \
    --upgrade "$work/kube32-firmware-esp32s3-emu-upgrade-app.bin"
