# Kube32

Kube32 is a Kubernetes-compatible control plane and WebAssembly pod runtime for ESP32-S3 and ESP32-S31 microcontrollers (with opt-in `emulated` and `experimental` support across the broader ESP32 family and Linux single-board computers), written in C++17. One firmware image per chip runs on every board, and the same sources build `kube32-sim`, a host simulator for macOS and Linux (including Linux SBCs with real hardware such as the verified Cardputer Zero and experimental Raspberry Pi, Orange Pi, and Luckfox Pico presets, plus macOS CoreAudio speaker output). A board with PSRAM runs the control plane, including the API server, scheduler, controllers, journaled object store, and Ingress controller. Every board runs a kubelet that executes pods as WebAssembly modules in the wasm3 interpreter, with access to storage and hardware peripherals granted per pod.

```mermaid
flowchart LR
    kubectl["kubectl / k9s"] -->|":6443"| cp["Control plane board<br/>API server, scheduler, controllers,<br/>object store, Ingress, kubelet"]
    browser["Browser"] -->|":80 Ingress"| cp
    cp <-->|"HTTP / ESP-NOW / UDP"| w1["Worker board<br/>kubelet + wasm3 pods"]
    cp <-->|"HTTP / ESP-NOW / UDP"| w2["Worker board<br/>kubelet + wasm3 pods"]
```

## Where to start

| Topic | Page |
| --- | --- |
| Install the `kube32` command with uv | [Install](install.md) |
| Run the simulator or boot a board cluster | [Quick start](quickstart.md) |
| Flash the latest ESP32-S3 release from the browser | [Install from the browser](flash.md) |
| Share a workload between a fleet operator and a site | [Server-side apply](server-side-apply.md) |
| Update a Deployment, undo a rollout or adopt running Pods | [Deployments and ReplicaSets](deployments.md) |
| Give each replica a stable name and volume | [StatefulSets](statefulsets.md) |
| Scale replicas using CPU and memory measurements | [Autoscaling](autoscaling.md) |
| Supported boards, memory layout, and pin capacities | [Hardware specification](hardware-spec.md) |
| Flash firmware and configure nodes over USB serial | [Flashing and the serial console](flashing-troubleshooting.md) |
| Cluster OTA firmware rollouts and bootloader rollback | [Firmware updates](firmware-updates.md) |
| Configure `kubectl`, k9s, TLS, and bearer tokens | [Cluster access](cluster-access.md) |
| Build and package WebAssembly pods in C, Rust, or AssemblyScript | [Writing app pods](app-development.md) |
| Services, Ingress routing, pod-to-pod HTTP, and event topics | [Networking and Ingress](networking.md) |
| Control plane journal, persistent volumes, blobs, and node storage | [Storage and persistence](storage.md) |
| Claim GPIO, I2C, UART, ADC, RMT/IR, display, touch, keypad, audio, LED, and Mosaico modules | [Peripherals and capabilities](peripherals.md) |
| Sensors and switches as Devices: discovery, driver pods, shared I2C buses | [Devices](devices.md) |
| Let AI agents read Devices, inspect workloads, call Services, capture camera frames, and deploy pods over MCP | [MCP server for agents](mcp.md) |
| Pod checkpoints, live migration, Copy checkpoints, and hardware-following pods | [Pod migration](migration.md) |
| Four-pod issue tracker running across a devkit and Cardputer | [Tessera example](examples/tessera.md) |
| Language models, a diffusion model, a denoiser and a keyword spotter running in pods | [Neural networks in pods](examples/models.md) |
| A spoken word becomes a drawing and a story, three models in five pods | [wordsketch](examples/wordsketch.md) |
| Two-player DOOM across a devkit, a Cardputer and a browser | [DOOM](examples/doom.md) |
| Control plane, kubelet, and runtime internals | [Architecture overview](architecture/index.md) |
| Supported Kubernetes API resources, subresources, and semantics | [Kubernetes API reference](api-reference.md) |
| `kube32`, `kube32-sim`, `flash.sh`, `kit_flash.py`, and gateway tools | [CLI and tools reference](cli-reference.md) |
| Release assets, container images, and release workflow | [Releases](releases.md) |
| Interpreter speed, memory budgets, and native stack measurements | [Benchmarks](benchmarks.md) |

