# Contributing to Kube32

## Development setup

Install the required toolchains for the components you work on:

| Component | Required tools |
| :--- | :--- |
| Host simulator and C++ tests | CMake 3.16 or newer, C++17 compiler, Python 3 |
| ESP32-S3 firmware | PlatformIO Core 6.1, `espressif32 @ 6.13.0`, ESP-IDF 5.5.3 (`esp32s3`, `atoms3r-cam`) |
| Multi-chip ESP-IDF firmware | ESP-IDF 6.1.1 (`espressif/idf:v6.1.1`: `esp32`, `esp32s2`, `esp32s3`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`) or ESP-IDF master `7b9cc1ac` (`esp32s31` ESP-Mosaico), `esptool >= 5.6` for ESP32-S31 |
| WebAssembly apps | `clang` with `wasm32` target support, `rust-lld` |
| Rust SDK | Rust via `rustup` with target `wasm32-unknown-unknown` |
| `kube32` command (`python/`) | Python 3.9 or newer; `uv` to build and install the package |

Add the WebAssembly target to your Rust toolchain:

```bash
rustup target add wasm32-unknown-unknown
```

## Building

### Host simulator

Configure and build the simulator and unit test binaries:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8
```

CMake embeds the files under `images/` at configure time. Re-run the `cmake -S . -B build` step after adding or removing files in `images/`.

Simulator flags in `src/main_host.cpp` include `--role standalone|control-plane|worker`, `--node-name`, `--node-id`, `--port`, `--join`, `--tls`, `--api-ca`, `--token-file`, `--egress-ca`, `--node-ip`, `--data-dir`, `--enable-flash`, `--ipc-port`, `--ingress-port`, `--pod-port`, `--peer`, `--kubelet-name`, `--workers`, `--board`, `--worker-board`, `--token`, `--psram`, `--heap-budget`, `--system-reserved`, `--pod-cores`, `--blob-region`, `--sim-i2c`, `--sim-mic`, `--sim-devices`, `--mac-audio`/`--no-mac-audio`, `--lease-interval`, `--not-ready-timeout`, `--eviction-timeout`, `--reconcile-interval`, `--version`, plus Linux hardware flags (`--fb`, `--keyboard-dev`, `--keymap`, `--i2c-bus`, `--thermal`, `--backlight`, `--screen-owner`, `--audio-card`, `--ir-rx`, `--ir-tx`). See [docs/cli-reference.md](docs/cli-reference.md#kube32-sim) for all flags and defaults. Set `KUBE32_SD_ROOT=<dir>` to simulate a microSD card.

### Firmware

Build the ESP32-S3 firmware image (or the experimental `atoms3r-cam` variant):

```bash
pio run -e esp32s3
pio run -e atoms3r-cam
```

The pre-build script `tools/pio_embed.py` generates `generated/embedded_blobs.cpp` under each environment’s build directory. [Select modules](docs/firmware-updates.md#choose-the-modules-on-a-board) with `KUBE32_EMBED_IMAGES` to test boards with different firmware. Build artifacts `bootloader.bin`, `partitions.bin`, and `firmware.bin` are written to `.pio/build/<env>/`. `partitions.csv` uses two 3.25 MiB (`0x340000`) A/B OTA slots (`ota_0`, `ota_1`) on 8 MB flash (`esp32s3`, `esp32`, `esp32c5`, `esp32c6`, `esp32c61`); `partitions-esp32c3.csv` uses a single 3.69 MiB app slot on 4 MB flash (`esp32c3`, `esp32s2`, `esp32h2`); `partitions-coreboard.csv` uses two 5 MiB slots on 16 MB flash (`esp32s31` CoreBoard); `partitions-esp32p4.csv` uses two 5 MiB slots plus a 4 MiB `blobs` partition on 16 MB flash (`esp32p4`); and `partitions-kit.csv` (ESP-Mosaico) preserves the factory first 2 MiB with two 5 MiB slots starting at `0x210000`.

A plain ESP-IDF build works for every target, from an environment set up by ESP-IDF's `export.sh` or inside `espressif/idf:v6.1.1`. The build directory holds its own `sdkconfig`, so one checkout can build several targets:

```bash
# Verified ESP32-S3 or any emulated/experimental chip (esp32, esp32s2, esp32c3, esp32c5, esp32c6, esp32c61, esp32h2, esp32p4):
idf.py -B build-esp32c6 -DIDF_TARGET=esp32c6 -DSDKCONFIG=build-esp32c6/sdkconfig build
# ESP-Mosaico (ESP-IDF master 7b9cc1ac; flash with tools/kit_flash.py --write; scripts/flash.sh refuses partitions-kit.csv):
idf.py -B build-esp32s31 -DIDF_TARGET=esp32s31 -DSDKCONFIG=build-esp32s31/sdkconfig build
```

`tools/embed_assets.py` generates the embedded tables at configure time. ESP-IDF fails the build when the image does not fit the smallest app slot of the active partition table, as `tools/pio_slot_check.py` does under PlatformIO. To build the simulator from a shell where `IDF_PATH` is set, pass `-DKUBE32_BUILD_FIRMWARE=OFF` to CMake.

### Two-board cluster in Espressif QEMU

Run the committed sources in [Espressif QEMU](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c3/api-guides/tools/qemu.html) with Docker (`espressif/idf:v6.1.1`). The container uses no host ports, board, kubeconfig, or network connection.

```bash
git archive HEAD | docker run --rm -i --network none -w /work espressif/idf:v6.1.1 \
  bash -ec 'tar -xf - && bash tools/ci/test_qemu.sh'
```

Upstream Espressif QEMU release `esp-develop-9.2.2-20261109` supports **9 Espressif machines** across `qemu-system-xtensa` (`esp32`, `esp32s3`) and `qemu-system-riscv32` (`esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32h4`, `esp32p4`) with flash (`if=mtd`), UART, `open_eth`, eFuse, timers, GPIO, and crypto peripherals (note: `espressif/idf:v6.1.1` bundles an older QEMU for `esp32`/`esp32s3`/`esp32c3`, so CI and `tools/ci/test_emulated_chips.sh` fetch `esp-develop-9.2.2-20261109` for the newer RISC-V machines such as `esp32c61`).

For local edits, run `bash tools/ci/test_qemu.sh` in a disposable checkout inside the same image. It builds both ESP-IDF apps with `sdkconfig.defaults.qemu` and merges each with its bootloader, partition table and OTA data. Run `python3 tools/ci/qemu_smoke.py` to exercise the same builds again. Each run drops and restores the C3 link twice. Use `--partitions 4` for a longer run. It uses private copies of the flash images.

- Both QEMU builds enable a boot test that reuses one task stack, checks detached task cleanup, verifies PSRAM reclamation and checks the heap before the network starts. The release images omit this test.
- The [ESP32-S3](https://github.com/espressif/esp-toolchain-docs/blob/main/qemu/esp32s3/README.md) gets 8 MiB flash, 2 MiB quad PSRAM and a temporary virtual eFuse file specifying a MAC and the factory ADC calibration version. Its normal boot logic makes it the control plane. A paused rollout selects the S3 by chip and confirms its existing image while the single-slot C3 stays outside the selection.
- An ESP32-C3 with 4 MiB flash joins as a worker through the forwarded API port. The test checks that the running slot is unavailable for blobs and OTA. A Deployment requiring RISC-V waits for a reservation to lift. The next revision tolerates the reservation. Both serve two requests. A `NoExecute` taint then evicts the Pod and holds its replacement Pending.
- A two-replica Deployment requires two hostnames. One Pod becomes Ready on the S3. Its sibling waits until the test removes the C3 taint. The test then requires a Ready replica on each chip.
- A standalone ReplicaSet adopts a running C3 Pod and adds a second replica on the S3. The original Pod must keep its UID and request counter across scale-down and orphan deletion. A replacement set adopts it again and waits for the C3 to stop it during foreground deletion.
- The S3 rejects a drain under a 100% PodDisruptionBudget and accepts a dry run after the budget allows one disruption. QEMU then disconnects the C3 Ethernet link. The S3 marks its Pod unready when the lease expires and refuses to evict the last healthy Pod. After reconnection, the original C3 container must serve the next request.
- The C3 rejects a PSRAM requirement and admits an echo Pod requesting GPIO 0, which the S3 reserves for input only. A second Pod waits for the C3 to release the pin. The test checks the heartbeat and both Pod identities. The echo module does no electrical I/O.
- A companion waits for a Pod that requests PSRAM. Both must run on the S3. The companion blocks a later Pod through anti-affinity. After removing the companion, the test calls the PSRAM Pod through a Service and Ingress, writes a ConfigMap and kills the S3 emulator immediately after acknowledgement. A second boot from the same flash must recover the ConfigMap, Pod identity and working Ingress.

- After recovery, the test sets an administrator credential on the S3 serial console and boots the same flash again. It reads the board certificate over UART, verifies HTTPS, issues a ServiceAccount token and checks namespace access, live RoleBinding removal and token revocation.
- The C3 installs the S3 certificate over UART before receiving the token. After reboot it registers over HTTPS, renews its Lease and runs a Wasm Pod. A link cut must withdraw readiness, and reconnection must preserve the Pod UID and counter. To reach the C3 behind its own QEMU NAT, the test adds a temporary unschedulable Node with the C3 certificate and forwarded address. The S3 reads the C3's blob inventory through the verified kubelet proxy. A serial API request and checks on internal heap and task stacks exercise the same C3 without PSRAM.

Both CPUs run FreeRTOS. The test uses QEMU's OpenCores Ethernet interfaces and user-mode forwarding. The S3 emulator profile uses software SHA and AES because emulated GDMA failed during TLS. Physical builds retain hardware acceleration. Wi-Fi, ESP-NOW, real sensors, flash wear, power loss during a physical erase and timing under load still need hardware tests.

### Wi-Fi and firmware updates in esp-emu

Install [Espressif esp-emu](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/api-guides/tools/esp-emu.html) on Linux (`x86_64`/`arm64`) or macOS (`arm64`). CI uses [v1.6.0](https://github.com/espressif/esp-emulator/releases/tag/v1.6.0) with a pinned archive checksum, supporting **8 Espressif chips** (`esp32`, `esp32s3`, `esp32s31`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32h2`, `esp32p4`) with real mask ROM, ESP-IDF bootloader, NVS, full A/B OTA, user-mode networking (`--net user`), Wi-Fi, native EMAC (on `esp32p4` and `esp32`), OpenETH, PSRAM, and peripheral models. Put the binary on `PATH` or set `ESP_EMU_PATH`. Install PlatformIO 6.1.18 and esptool 5.4.0 in a Python environment. Run this in a disposable checkout because the test rebuilds the default S3 output twice with distinct version strings.

```bash
bash tools/ci/test_esp_emu.sh
```

The test packages two standard ESP32-S3 builds with the release script. It runs the first with 8 MiB of PSRAM, provisions the emulator's Wi-Fi access point over virtual UART and checks the DHCP address on the Node. It resumes a suspended Indexed Job, checks each Rust Pod's output and waits for TTL cleanup. All API requests use the board's serial gateway on a temporary loopback port.

The test gives an echo Pod 4 KiB of linear memory, sends an oversized request, then checks that it still serves the next request. A second module traps after writing the start of a successful reply. The client must receive a complete HTTP 500 response.

The test deploys `examples/board-temperature.json`. It checks that the original sensor keeps sampling while the replacement fails its readiness check and then rolls out a working revision. This exercises the ESP-IDF sensor API on the emulator. Temperature accuracy needs a physical board.

With an echo Pod running, the test uploads an image through the firmware API in 32 KiB ranges. It checks that pause and a PodDisruptionBudget each prevent activation, then confirms a new boot in the second slot. It stages the first image again, resets during verification and checks bootloader rollback, the failed rollout and the original Pod UID.

### Multi-chip emulation

Run the multi-chip boot and smoke harness across emulated Espressif targets using `esp-emu` v1.6.0 (`esp32`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32h2`, `esp32p4` with native EMAC) and Espressif QEMU `esp-develop-9.2.2-20261109` (`esp32c61` over OpenETH, plus QEMU fallback):

```bash
bash tools/ci/test_emulated_chips.sh
```

The harness verifies each chip boots cleanly without panics, logs `[EXPERIMENTAL: emulated, unverified on physical hardware]`, reports `maturity=emulated` on `K32_CMD:STATUS` and `"maturity": "emulated"` on `GET /version`, registers its Node with `kube32.io/maturity: emulated`, and executes Wasm workloads. (`esp32s2` has no offline Espressif emulator and is compile-verified in `espressif/idf:v6.1.1` as `experimental`.)

The two emulators cover different hardware paths. QEMU runs the mixed cluster over OpenCores Ethernet (and adds `esp32c61`). The OTA and Wi-Fi/EMAC suites use `esp-emu` v1.6.0 with standard firmware and all ESP-IDF image checks enabled. Physical power loss, RF behavior, flash wear and electrical I/O still need board tests.

### Example apps and Rust SDK

Build the Tessera pods and web bundle:

```bash
make -C apps/tessera
```

Build the Rust SDK and example modules:

```bash
cd sdk/rust && cargo build --release --target wasm32-unknown-unknown --locked
```

The Indexed Job in `examples/indexed-job.json` contains the compiled sensor-batch module. After changing the Rust code, build with the Rust version in `.github/workflows/ci.yml` and run `python3 examples/sensor-batch/embed.py` from `sdk/rust`. CI checks the bytes and the image name with `--check`.

### The kube32 command

The `kube32` command is the Python package in `python/` (`python/src/kube32`). `tools/kube32-cli` runs it from the source tree. Build the sdist and the wheel, or install the checkout as the `kube32` tool:

```bash
uv build python
uv tool install --force ./python
```

The wheel carries `include/runtime/k32_app_abi.h` and the counter example's `src/lib.rs`, which `python/hatch_build.py` copies at build time.

When changing a Wasm import, update the C declaration in `include/runtime/k32_app_abi.h` and its runtime binding. Run `python3 tools/generate_abi.py` with a wasm32-capable clang and commit `python/src/kube32/_abi.py`. The generator compiles the header to read the actual Wasm signatures. For hardware imports, check the permission mapping in `python/src/kube32/wasm.py` too. CI compares the generated signatures to the runtime registrations.

### Documentation

Build the documentation site with strict link checking:

```bash
uv run --with "mkdocs-material>=9.5" mkdocs build --strict
```

## Running tests

Run the local test suites before opening a pull request:

```bash
# C++ unit tests
ctest --test-dir build --output-on-failure

# Exercise the board's Wasm memory allocator under ASan and UBSan.
# The normal desktop build uses OS guard pages for guest memory.
CC=clang CXX=clang++ bash tools/ci/test_sanitizers.sh

# Tessera native tests (db, api, web) and model checks
make -C apps/tessera test
make -C models check

# kube32 command tests, from the source tree (pyserial runs the gateway and console tests)
python3 -m pytest tools/tests
python3 -m unittest discover -s tools/tests -v
KUBE32_SIM=build/kube32-sim python3 -m unittest discover -s tools/tests -p test_kube32_mcp_sim.py -v

# the same tests against an installed kube32 package
KUBE32_TEST_INSTALLED=1 "$(uv tool dir)/kube32/bin/python" -m unittest discover -s tools/tests -v

# Rust SDK unit tests and ABI checks
cd sdk/rust && cargo test -p kube32-sdk --locked --features linalg
for m in sdk/rust/target/wasm32-unknown-unknown/release/*.wasm; do
  python3 tools/kube32-cli check "$m"
done
```

The sanitizer script prefers Clang, as CI does. It respects an explicit `CC` and `CXX`. For GCC, use a release with the [ASan stack cleanup fix](https://github.com/gcc-mirror/gcc/commit/aac7bb773f7d1c), such as GCC 13.4. GCC 13.3 can spend most of the heap exhaustion test scanning occupied ASan stack slots on ARM64. Use a fresh directory when changing compilers, for example `CC=clang CXX=clang++ bash tools/ci/test_sanitizers.sh build/clang-san`.

### Integration suites

Start a single-node simulator that models a board without PSRAM, as CI does, then run `tests/integration/runner.py`. Use `--target sim|hw` to select a simulator or board cluster. Available `--suite` values are `api`, `validation`, `resources`, `workloads`, `cluster`, `federation`, `devices`, `llm`, and `all`. The `federation` suite requires `make -C federation build` first:

```bash
./build/kube32-sim --role standalone --workers "" --psram 0 &
python3 tests/integration/runner.py --target sim --server http://127.0.0.1:6443 --suite api
(cd federation && KUBE32_TEST_API=http://127.0.0.1:6443 go test -count=1 -v ../tests/integration/client_go_test.go)
```

The Go test reuses the federation module's pinned Kubernetes client. It sends protobuf creates with `dryRun=All` to the specified simulator and compares each returned Pod template with the one the client sent.

The `llm` suite and parts of the `cluster` suite need clang with lld (wasm-ld), kubectl and numpy. A suite that lacks one of them prints `[SKIP]` locally and fails when `CI=true` or `KUBE32_REQUIRE_TOOLS=1` is set. `tools/ci/Dockerfile` builds an image with the full toolchain:

```bash
docker build -t kube32-ci:24.04 -f tools/ci/Dockerfile tools/ci
docker run --rm -e CI=true -v "$PWD":/src -w /src kube32-ci:24.04 python3 tests/integration/runner.py --suite llm
```

## Testing on boards

Flash one board at a time with no other process holding the serial port:

```bash
bash scripts/flash.sh <port> 921600
```

Prefer the native USB-Serial/JTAG port over a CH340 USB-UART bridge. CH340 bridges drop data above 115200 baud. Do not press G0 on the Cardputer during a flash.

If automatic reset does not enter the bootloader, send `K32_CMD:BOOTLOADER` on the serial console and flash without resetting:

```bash
KUBE32_FLASH_BEFORE=no-reset bash scripts/flash.sh <port> 921600
```

### Serial console

Connect at 115200 baud. Opening the serial port resets the board. Keep a single reader process attached and log to a file to avoid repeated resets.

Diagnostic commands:
- `K32_CMD:STATUS` prints node name, role, free heap, PSRAM, uptime, pod count, storage, auth, and TLS state.
- `K32_CMD:TASKS` prints FreeRTOS task states and stack high-water marks.
- `K32_CMD:ACCESSLOG:on` enables per-request HTTP logging, and `K32_CMD:ACCESSLOG:off` disables it.
- `K32_CMD:SD` prints microSD card state.
- `K32_CMD:KEY:<text>` injects keystrokes on the Cardputer.

See [docs/flashing-troubleshooting.md](docs/flashing-troubleshooting.md) for the full command list (use `tools/kit_flash.py` on ESP-Mosaico instead of `scripts/flash.sh`). When your change affects board behavior, include the target chip and board profile (verified: `generic`, `cardputer`, `atoms3-lite`, `s31-coreboard`, `esp-mosaico`, `cardputer-zero`, `macos`; or experimental profiles listed by `K32_CMD:BOARDS` / `docs/hardware-spec.md`) and console or `kubectl` output in the pull request description.

## Code style

- Match the formatting, naming, and structure of the surrounding code.
- Firmware and host simulator share `src/` and `include/`. Keep target-specific entry points in `src/main_esp32.cpp` and `src/main_host.cpp`.
- Use `std::printf` with a literal format string for firmware console messages. Pulling C++ streams and locales into the ESP32-S3 image cost about 222 KiB of flash and 5.7 KiB of static RAM. Keep host-only stream headers inside the host guard.
- Write code comments in the present tense.
- Do not commit generated build outputs or `src/embedded/embedded_blobs_esp.cpp`. Only rebuilt pod and web assets under `images/` are committed alongside their source changes.
- Never commit Wi-Fi credentials, bearer tokens, MAC addresses, or local network addresses.

## Commit messages

Format commit messages using Conventional Commits with a scope:

```text
type(scope[,scope]): concise description in lowercase with no trailing period
```

- Allowed types are `feat`, `fix`, `perf`, `chore`, `docs`, `test`, and `style`.
- Common scopes are `api`, `kubelet`, `runtime`, `net`, `ipc`, `firmware`, `sd`, `tessera`, and `devex`.
- Explain the reason for the change in the commit body. Keep unrelated changes in separate commits.

## Pull request checklist

- [ ] Host simulator builds and all `ctest` programs pass.
- [ ] `make -C apps/tessera test`, `make -C models check`, the `tools/tests` suite, and `cargo test -p kube32-sdk --locked --features linalg` pass.
- [ ] `pio run -e esp32s3` succeeds when C++ or embedded image files change.
- [ ] Rebuilt binaries in `images/` are included if pod or web sources changed.
- [ ] PR description states whether the change was tested on the host simulator, ESP32-S3/ESP32-S31/Linux boards, or both.
- [ ] No credentials, MAC addresses, or local paths appear in code, logs, or documentation.

## Licensing

Kube32 is licensed under the Apache License 2.0 in `LICENSE`. Contributions are licensed under the same terms. Third-party code must use a compatible license and retain its license notices.
