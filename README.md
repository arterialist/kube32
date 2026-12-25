# kube32

[![Latest release](https://img.shields.io/github/v/release/arterialist/kube32)](https://github.com/arterialist/kube32/releases/latest)
[![CI](https://github.com/arterialist/kube32/actions/workflows/ci.yml/badge.svg)](https://github.com/arterialist/kube32/actions/workflows/ci.yml)
[![Docs](https://github.com/arterialist/kube32/actions/workflows/docs.yaml/badge.svg)](https://github.com/arterialist/kube32/actions/workflows/docs.yaml)

kube32 is a Kubernetes-compatible control plane and WebAssembly pod runtime for ESP32-S3 and ESP32-S31 microcontrollers, with experimental and emulator-tested support across the broader ESP32 family and Linux single-board computers.

`kubectl` and k9s manage a cluster of boards over Wi-Fi or USB serial. Pods are WebAssembly modules executed by the [wasm3](https://github.com/wasm3/wasm3) interpreter. Each chip target uses the same firmware for both roles. A board with PSRAM acts as the control plane and runs a local kubelet, while boards without PSRAM join as workers. The same sources build `kube32-sim`, a host simulator for macOS and Linux.

[Quick start](#quick-start) · [Flash an ESP32-S3](https://arterialist.github.io/kube32/flash/) · [Documentation](https://arterialist.github.io/kube32/) · [Release notes](CHANGELOG.md)

This README follows `main`. For the examples and instructions that match a published build, open the [latest release](https://github.com/arterialist/kube32/releases/latest) and select its tag.

## Features

- [Share a Deployment](docs/server-side-apply.md) with `kubectl apply --server-side`. Let a fleet operator manage the Wasm image, a site manage its settings and an autoscaler manage replicas.
- [Run a specific Wasm build](docs/architecture/scheduler.md#place-pods-by-embedded-image) across boards with different firmware. Choose the modules each board carries, schedule by SHA-256 digest and check the bytes the kubelet started with `kubectl`.
- [Schedule pods on specific boards](docs/architecture/scheduler.md#reserve-a-board) with node selectors, required and weighted node affinity, taints and tolerations. [Place related Pods together or apart](docs/architecture/scheduler.md#place-pods-together-or-apart) with inter-Pod affinity. [Spread replicas across boards or zones](docs/architecture/scheduler.md#spread-replicas-across-boards) and [roll out Deployments](docs/deployments.md) with availability budgets, readiness delays and progress deadlines.
- Kubernetes API serving Pod, Node, Namespace, Service, Endpoints, EndpointSlice, Ingress, NetworkPolicy, Deployment, ReplicaSet, StatefulSet, HorizontalPodAutoscaler, DaemonSet, ControllerRevision, Job, CronJob, PodDisruptionBudget, PersistentVolumeClaim, ConfigMap, Secret, Lease, Event, Device, Checkpoint, FirmwareRollout, and metrics for `kubectl` and k9s, including watch streams, Table output, OpenAPI v3 validation, and log tailing.
- [Roll back a Deployment](docs/deployments.md#inspect-and-undo-a-rollout) with `kubectl rollout undo`. The control board keeps prior Pod templates and their inline Wasm modules across restarts.
- [Adopt running Pods](docs/deployments.md#manage-running-pods-with-a-replicaset) with a standalone ReplicaSet. Scale the group across boards and keep the original Wasm instances serving when you release them.
- [Keep each replica’s name and data](docs/statefulsets.md) with a StatefulSet. Call a specific peer through a headless Service and recover its local volume across Pod replacement and firmware upgrades.
- [Autoscale Wasm Pods](docs/autoscaling.md) with `kubectl autoscale`. The control board reads CPU and memory usage from its workers and adjusts a Deployment, standalone ReplicaSet or StatefulSet.
- [Run a sensor on each board](docs/architecture/scheduler.md#daemonset) with a DaemonSet. Start a replacement alongside the old Pod when there is spare RAM, or release an exclusive device before replacing its Pod. [Inspect and undo driver updates](docs/architecture/scheduler.md#inspect-and-undo-a-driver-update) with `kubectl rollout`.
- [Split a batch across boards](docs/architecture/scheduler.md#job) with Indexed Jobs. Each Pod receives its own index, and the controller tracks results, retries and cleanup. [Run the Rust example](examples/indexed-job.json) with `kubectl create -f examples/indexed-job.json`.
- [Schedule recurring Jobs](docs/architecture/scheduler.md#cronjob) in the site's local time. The control plane on the board handles missed starts, overlapping work and history limits. Try `kubectl create -f examples/scheduled-job.json`.
- WebAssembly pods in [wasm3](https://github.com/wasm3/wasm3) with SDKs and templates for Rust, C, and AssemblyScript, using either a request-handler ABI with `k32_handle` or an entry-point ABI with `app_main`, plus configurable memory limits and per-call gas budgets.
- Service routing, HTTP Ingress with host and prefix rules, Server-Sent Events streams, embedded static asset bundles via `k32_resp_asset` and `StaticBundle`, and synchronous pod-to-pod HTTP calls via `k32_http_call`.
- [Keep data on a board](docs/storage.md#bind-a-claim-to-a-board) with a PersistentVolumeClaim. The scheduler binds the first writer to local flash or microSD and returns later consumers to that board. Try `kubectl create -f examples/local-volume/`.
- Persistent object store backed by a CRC-checked journal on a raw flash partition or the microSD card, plus rotated container logs for `kubectl logs --previous`.
- Peripheral access gated per pod by a capability firewall covering GPIO pins, ADC channels, I2C and UART buses, RMT/IR, display, capacitive touch, key matrix, I2S speaker and microphone, addressable RGB LED, chip temperature, ESP-Mosaico Camera and Interaction modules, IMU, vibration motor, and microSD storage, plus Linux SBC hardware and macOS CoreAudio speaker backends in `kube32-sim`.
- Devices: sensors, actuators, and expansion modules as API objects. Nodes find and identify I2C parts (also behind a PaHub multiplexer), alongside internal (`chip-temp`, `mosaico-camera`, `mosaico-interact`) and GPIO (`button`, `switch`) drivers. The control plane runs each driver on the node with the hardware, and apps on any node read it through a Service.
- AI agents: `kube32 mcp` is a Model Context Protocol server. Claude Code and other agents list, read and describe Devices, send them actions within owner-declared limits, inspect workloads and logs (`list_workloads`, `pod_logs`), call HTTP Services (`call_service` and dynamic `kube32.io/mcp-tools`), capture camera frames (`capture_camera`), and build and deploy pods. See [docs/mcp.md](docs/mcp.md).
- [Protect ready replicas during board maintenance](docs/operations.md#draining-a-board) with a policy/v1 PodDisruptionBudget. Concurrent drains share the same allowance, including stateful moves still taking a snapshot.
- Pod migration: a running pod moves to another node with its memory and clock, on `kube32 move`, `kubectl drain`, memory pressure, a faster node, or a hardware need (`k32_need`, `kube32.io/placement: hardware`), copies state between pods (`kube32 copy`), and restores from a periodic checkpoint when its node is lost. See [docs/migration.md](docs/migration.md).
- [Startup, readiness and liveness probes](docs/architecture/wasm-runtime.md#pod-health-checks) run on the Pod's Wasm handler. A Pod can leave Service traffic, recover or restart according to its checks and `restartPolicy`.
- [Share a core across Pods](docs/architecture/wasm-runtime.md#cpu-limits) with CPU requests and limits in millicores. Set [namespace defaults and quotas](docs/api-reference.md#limit-ranges) and inspect actual use with `kubectl top pods`.
- Container lifecycle management with exponential CrashLoopBackOff and distinct exit codes for Wasm traps, gas exhaustion, and `OOMKilled`.
- [Enroll each worker over HTTPS](docs/cluster-access.md#enroll-a-worker) with `kube32 worker enroll` after installing the control board's public certificate. Rotate a single board's credential or revoke it with `kubectl delete workercredential <node>`. Authentication is off by default.
- [Give an operator access to one namespace](docs/cluster-access.md#namespace-access-for-an-operator) with ServiceAccounts, Roles and RoleBindings. Issue short-lived credentials with `kubectl create token` over TLS. The board generates its own ECDSA P-256 certificate. Authentication is optional.
- [Roll out firmware to selected boards](docs/firmware-updates.md#canary-updates-in-a-mixed-cluster), pause between reboots and respect PodDisruptionBudgets. Each board checks the written slot against the SHA-256 and rolls back an unconfirmed boot.
- Pub/sub events via `k32_event_emit` and `kube32.io/event-topics`, bridged across nodes over ESP-NOW and UDP port 7400.
- Multi-node host simulator `kube32-sim`, and the `kube32` command for flashing boards, running the simulator, and creating, building, checking, and deploying pods over the network or to node storage.

## Hardware

**Verified on physical hardware:**

| Role | Requirements | Reference board |
| --- | --- | --- |
| Control plane | ESP32-S3, 8 MB flash, 2 MB or more quad SPI PSRAM | Generic ESP32-S3 devkit with 2 MB PSRAM |
| Worker | Any ESP32-S3 with 8 MB flash | M5Stack Cardputer (`cardputer`) with ST7789 display, keypad, speaker, and microSD; M5Stack AtomS3 Lite (`atoms3-lite`) |
| Control plane or worker | ESP32-S31, 16 MB flash, octal PSRAM | Espressif ESP32-S31-Function-CoreBoard-1 (`s31-coreboard`), ESP-Mosaico (`esp-mosaico`, 480x480 AMOLED, touch, audio, Camera/Interaction modules) |
| Host / Linux SBC | macOS or Linux (`x86_64` / `arm64`) | `kube32-sim`, M5Stack Cardputer Zero (`--board cardputer-zero`), or macOS CoreAudio (`--board macos`) |

**Experimental / Emulated (unverified on physical hardware):**

- **Emulated ESP32 chips (`emulated`)**: `esp32` (Wi-Fi + native RMII EMAC), `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2` (serial/OpenETH), and `esp32p4` (native RMII EMAC) — compiled, booted, and smoke-tested in `esp-emu` v1.6.0 and/or Espressif QEMU.
- **Compile-verified (`experimental`)**: `esp32s2`, experimental board profiles across the family (including `atoms3r-cam`, `feather-s3-tft`, `esp32-s3-box-3`, `wt32-eth01`, `olimex-esp32-poe`, `m5stickc-plus2`, `waveshare-c6-lcd-1.47`, `esp32p4-function-ev`, and XIAO/DevKit profiles), and Linux SBC presets (`raspberry-pi`, `orange-pi`, `luckfox-pico`, `linux-generic`).

Every unverified target labels itself `kube32.io/maturity: emulated|experimental`, logs a boot warning, and requires opt-in (`kube32 flash --chip <target> --experimental` or the [experimental browser installer](https://arterialist.github.io/kube32/flash/#experimental-emulated-chips); run `kube32 flash --list-chips` for all targets).

See [docs/hardware-spec.md](docs/hardware-spec.md) for the full maturity matrix, pin assignments, and memory budgets. Without boards, run the [ESP32-S3 + ESP32-C3 cluster in Espressif QEMU](CONTRIBUTING.md#two-board-cluster-in-espressif-qemu), [Wi-Fi and OTA rollback in esp-emu](CONTRIBUTING.md#wi-fi-and-firmware-updates-in-esp-emu), or the [multi-chip emulation suite](CONTRIBUTING.md#multi-chip-emulation).

## Performance

Measured on an ESP32-S3 devkit (control plane, 2 MB PSRAM) and an M5Stack Cardputer (worker, no PSRAM), both at 240 MHz. [docs/benchmarks.md](docs/benchmarks.md) has the details and the commands to repeat them.

| Measurement | Result |
| --- | --- |
| Compute in a pod against the same C code run natively | 32 to 95 times slower (wasm3 interpreter) |
| A call from a pod into a host function | about 1.5 µs |
| A sensor driver pod on the worker | 20 to 25 KB of its 80 KiB pod pool |
| The worker's platform services | about 65 KB of SRAM |
| `GET /api/v1/pods` over Wi-Fi | 148 ms median |
| A pod from `kubectl apply` to `Running` | 2.8 s |
| `kube32-sim` with a worker on ARM64 Linux, idle | 6.4 MiB, 0.33 % of a core (k3s v1.33.1: 574 to 918 MiB, 2.2 to 3.2 %) |

Use pods for control logic, I/O and glue code. Put heavy computation in native host functions.

## Install

- **Boards**: install the latest ESP32-S3 release from the browser at [arterialist.github.io/kube32/flash](https://arterialist.github.io/kube32/flash/), which also sets up the board's Wi-Fi (ESP32-S31 boards build from source with `idf.py`).
- **Simulator**: run the container image, then point `kubectl` at `http://127.0.0.1:6443`:

  ```sh
  docker run --rm -p 6443:6443 -p 8080:8080 ghcr.io/arterialist/kube32-sim
  ```

  Each [release](https://github.com/arterialist/kube32/releases) also has `kube32-sim` for macOS and Linux.
- **SDKs**: `cargo add kube32-sdk` for Rust pods, and the `kube32-c-sdk` archive of each release for C pods.

See [docs/releases.md](docs/releases.md) for every release asset.

## Quick start

Install the `kube32` command with [uv](https://docs.astral.sh/uv/) ([Install](docs/install.md)). It flashes boards, runs the simulator, and builds and deploys pods. `kubectl` manages the cluster.

```sh
uv tool install kube32
```

### Simulator

Start a two-node cluster on macOS or Linux:

```sh
kube32 sim --ingress-port 8080 --pod-port 17000
```

In a second terminal, configure `kubectl`:

```sh
kubectl config set-cluster kube32-sim --server=http://127.0.0.1:6443
kubectl config set-context kube32-sim --cluster=kube32-sim
kubectl config use-context kube32-sim
kubectl get nodes
```

Create an app, build it, deploy it, and call it through the pod port:

```sh
kube32 new hello --lang c
kube32 build hello
kube32 deploy hello/build/hello.wasm
curl -H 'X-Kube32-Pod: default/hello' http://127.0.0.1:17000/
```

### Boards

Flash each board over USB, then open its serial console:

```sh
kube32 flash
kube32 console
```

Provision Wi-Fi and the board profile on the console:

```text
K32_CMD:BOARD:cardputer          # Cardputer worker only
K32_CMD:WIFI:<ssid>:<password>   # both boards
K32_CMD:AP:off                   # control plane
K32_CMD:API:<control-plane-ip>   # worker
```

Point `kubectl` at the control plane IP:

```sh
kubectl config set-cluster kube32 --server=http://<control-plane-ip>:6443
kubectl config set-context kube32 --cluster=kube32
kubectl config use-context kube32
kubectl get nodes
```

See [docs/quickstart.md](docs/quickstart.md) for full setup instructions and TLS configuration.

### From source

Build the simulator with CMake and the firmware with PlatformIO (ESP32-S3 / `atoms3r-cam`) or ESP-IDF (ESP32-S31 and all other ESP32 family targets):

```sh
cmake -S . -B build && cmake --build build -j8
./build/kube32-sim --ingress-port 8080 --pod-port 17000
pio run -e esp32s3 && bash scripts/flash.sh <serial-port> 921600
```

For ESP-Mosaico (`esp32s31`), build with `idf.py -B build-esp32s31 -DIDF_TARGET=esp32s31 -DSDKCONFIG=build-esp32s31/sdkconfig build` and flash with `tools/kit_flash.py --build build-esp32s31 --from-console <port> --write` (use `sdkconfig.coreboard` + `scripts/flash.sh --build` for CoreBoard). In a checkout, `tools/kube32-cli` runs the `kube32` commands. See [CONTRIBUTING.md](CONTRIBUTING.md).

## Example: Tessera

Tessera is an issue tracker made of four WebAssembly pods routed by an Ingress. `tessera-web` and `tessera-api` run on the control plane to serve the web UI and in-memory search index. `tessera-db` and `tessera-hud` run on the Cardputer worker to persist records to an append-only log on the microSD card and drive the LCD and keypad (`tessera-hud` is silent by default; sound is opt-in via `HUD_SOUND=1` and the speaker capability).

Generate the sample dataset, upload it to the worker's microSD card, and deploy:

```sh
make -C apps/tessera dataset
kube32 push apps/tessera/build/card/kube32/volumes/tessera-db --node <worker-node> --path volumes/tessera-db
kubectl apply -f examples/tessera.yaml
```

Open `http://<control-plane-ip>/` or `http://127.0.0.1:8080/` on the simulator, and sign in as `mara` with password `demo`.

## Example: DOOM and a multi-model app, one apply apart

The devkit runs DOOM's game and BSP pass, the Cardputer draws the frames and takes the keyboard, and a browser joins as player 2 through the Ingress. wordsketch shares the same two boards: speak a word to the Cardputer and three neural networks in five pods hear it, draw it and write a story about it.

Both live as blobs on the boards, so switching is a plain rollout. The manifests stop the running app first, and the swap finishes in 12 to 15 s:

```sh
kubectl apply -f apps/wordsketch/build/wordsketch.yaml
kubectl apply -f apps/doom/build/doom.yaml
```

![k9s while kubectl switches the boards from DOOM to wordsketch and back](docs/assets/examples/swap-k9s.gif)

![Player 2 in the browser with player 1 in view](docs/assets/examples/doom-two-players.jpg)

Build steps and measurements: [DOOM](docs/examples/doom.md) and [wordsketch](docs/examples/wordsketch.md). Other examples in `apps/` and `examples/` include [`lockstep`](apps/lockstep/README.md) + [`voter`](apps/voter/README.md) (cross-architecture TMR with `Copy` repair), [`mandelbrot`](apps/mandelbrot/README.md) (cross-architecture live migration), `checkin` (hardware-following pod), [`clusterview`](apps/clusterview/README.md), and [`mosaico-verify`](apps/mosaico-verify/README.md).

## Documentation

Full documentation is published at [https://arterialist.github.io/kube32/](https://arterialist.github.io/kube32/).

- [Install](docs/install.md)
- [Quick start](docs/quickstart.md)
- [Install from the browser](docs/flash.md)
- [Hardware specification](docs/hardware-spec.md)
- [Flashing and the serial console](docs/flashing-troubleshooting.md)
- [Firmware updates](docs/firmware-updates.md)
- [Writing app pods](docs/app-development.md)
- [Cluster access and authentication](docs/cluster-access.md)
- [Services, Ingress and pod-to-pod calls](docs/networking.md)
- [Storage and volumes](docs/storage.md)
- [Peripherals](docs/peripherals.md)
- [Devices](docs/devices.md)
- [MCP server for agents](docs/mcp.md)
- [Pod migration](docs/migration.md)
- [Benchmarks](docs/benchmarks.md)
- [Example: Tessera](docs/examples/tessera.md)
- [Example: neural networks in pods](docs/examples/models.md)
- [Example: DOOM across two boards](docs/examples/doom.md)
- [Example: wordsketch](docs/examples/wordsketch.md)
- [Architecture overview](docs/architecture/index.md)
- [Cluster health and Prometheus monitoring](docs/operations.md)
- [Kubernetes API coverage](docs/api-reference.md)
- [CLI and tools reference](docs/cli-reference.md)
- [Releases](docs/releases.md)

## Contributing

Contributions are welcome. Read [CONTRIBUTING.md](CONTRIBUTING.md) for build instructions, test suites, and coding guidelines, or open an issue on [GitHub](https://github.com/arterialist/kube32).

## Security

See [SECURITY.md](SECURITY.md) for the deployment security model and instructions on reporting vulnerabilities privately.

## License

Apache License 2.0. See [LICENSE](LICENSE). `third_party/wasm3` is licensed under the MIT License in `third_party/wasm3/LICENSE`. The BME688 compensation in `apps/drivers/bme688` comes from the Bosch Sensortec BME68x Sensor API under the BSD-3-Clause license. The notice is in its source file.
