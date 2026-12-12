#!/usr/bin/env bash
# Run inside espressif/idf:v6.1 with an isolated network and an empty work directory.
set -euo pipefail
cd "$(dirname "$0")/../.."
export IDF_COMPONENT_MANAGER=0
cmake -S . -B build-host -G Ninja -DKUBE32_BUILD_FIRMWARE=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build-host --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}" --target kube32-sim
idf.py -B build-qemu -DIDF_TARGET=esp32c3 -DSDKCONFIG=build-qemu/sdkconfig \
    '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.qemu' build
(
    cd build-qemu
    esptool --chip esp32c3 merge-bin -o flash-merged.bin --pad-to-size 4MB @flash_args
)
python3 tools/ci/qemu_smoke.py
