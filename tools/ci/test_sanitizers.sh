#!/usr/bin/env bash
# ASan makes wasm3 use the pool allocator for guest RAM, just as on a board.
# Exercise that path as well as the guard-page path in the Release suite.
set -euo pipefail
cd "$(dirname "$0")/../.."
build=${1:-build/sanitizers}
# Match CI on fresh builds. GCC 13.3 leaks ASan fake stack slots during
# repeated Wasm compilation (GCC PR120475). Keep explicit toolchains.
if [[ -z ${CC:-} && -z ${CXX:-} ]] && command -v clang >/dev/null && command -v clang++ >/dev/null; then
    export CC=clang CXX=clang++
fi
flags="-fsanitize=address,undefined -fno-omit-frame-pointer"
tests=(
    test_wasm_runtime test_pod_memory_caps test_pod_pool_fit
    test_pod_assets test_container_faults test_container_termination
    test_pod_snapshot test_service_calls test_inline_images test_blob_images
    test_kubelet_api_stream test_api_streams test_protobuf_body test_patch test_server_side_apply
)
cmake -S . -B "$build" -DKUBE32_BUILD_FIRMWARE=OFF -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_C_FLAGS="$flags" -DCMAKE_CXX_FLAGS="$flags"
cmake --build "$build" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-2}" --target "${tests[@]}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:+$UBSAN_OPTIONS:}halt_on_error=1:print_stacktrace=1"
export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}halt_on_error=1"
pattern=$(IFS='|'; echo "${tests[*]}")
(cd "$build" && ctest --output-on-failure --timeout 300 -R "^($pattern)$")
