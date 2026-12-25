#!/usr/bin/env bash
# Run live emulated boot + API + Wasm pod smoke tests across all emulatable Espressif chips.
#
# Usage:
#   tools/ci/test_emulated_chips.sh [--build-root DIR] [--chips "esp32 esp32c3 ..."] [--promote-cp]
#
# Expects each chip's merged flash image at:
#   <build-root>/<chip>/flash-merged.bin
# (and for esp32c61 in QEMU OpenETH: <build-root>/esp32c61-qemu/flash-merged.bin,
# falling back to <build-root>/esp32c61/flash-merged.bin).
#
# Auto-detects esp-emu v1.6+ and Espressif QEMU 20261109 from PATH, ESP_EMU_PATH /
# QEMU_RISCV32 / QEMU_XTENSA env vars, or .cache/emu/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_ROOT="${KUBE32_EMU_BUILD_ROOT:-/tmp/k32-emu-builds}"
CHIPS="${KUBE32_EMU_CHIPS:-esp32 esp32c3 esp32c5 esp32c6 esp32c61 esp32h2 esp32p4}"
EXTRA_ARGS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-root) BUILD_ROOT="$2"; shift 2 ;;
        --chips) CHIPS="$2"; shift 2 ;;
        *) EXTRA_ARGS+=("$1"); shift ;;
    esac
done

pass=0
fail=0
failed_chips=()

for chip in $CHIPS; do
    echo "================================================================"
    echo " Emulated smoke test: $chip"
    echo "================================================================"
    flash="$BUILD_ROOT/$chip/flash-merged.bin"
    extra=("${EXTRA_ARGS[@]}")
    if [[ "$chip" == "esp32c61" ]]; then
        if [[ -f "$BUILD_ROOT/esp32c61-qemu/flash-merged.bin" ]]; then
            flash="$BUILD_ROOT/esp32c61-qemu/flash-merged.bin"
        fi
        extra+=(--backend qemu --net openeth)
    fi
    if [[ ! -f "$flash" ]]; then
        echo "ERROR: missing merged flash image $flash" >&2
        fail=$((fail + 1))
        failed_chips+=("$chip(missing)")
        continue
    fi
    if python3 "$ROOT/tools/ci/chip_emu_smoke.py" --chip "$chip" --flash "$flash" "${extra[@]}"; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1))
        failed_chips+=("$chip")
    fi
done

echo "================================================================"
echo " Summary: $pass passed, $fail failed"
if [[ $fail -gt 0 ]]; then
    echo " Failed chips: ${failed_chips[*]}" >&2
    exit 1
fi
