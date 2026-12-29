#!/usr/bin/env bash
# Run inside espressif/idf:v6.1 with an isolated network and an empty work directory.
set -euo pipefail
cd "$(dirname "$0")/../.."
export IDF_COMPONENT_MANAGER=0

build_board() {
    local chip=$1 out=$2 flash=$3 images=$4
    idf.py -B "$out" -DIDF_TARGET="$chip" -DSDKCONFIG="$out/sdkconfig" -DKUBE32_QEMU_TESTS=ON \
        -DKUBE32_EMBED_IMAGES="$images" \
        '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.qemu;sdkconfig.defaults.qemu-cluster' build
    (cd "$out" && esptool --chip "$chip" merge-bin -o flash-merged.bin --pad-to-size "$flash" @flash_args)
}

build_board esp32s3 build-qemu-s3 8MB echo
build_board esp32c3 build-qemu 4MB all
python3 tools/ci/qemu_smoke.py
