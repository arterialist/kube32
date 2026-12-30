# Quick start

Run Kube32 on the host simulator or on a cluster of ESP32-S3 and ESP32-S31 boards. Both use the `kube32` command, installed with `uv tool install kube32` ([Install](install.md)), and `kubectl`.

## Host simulator

The container image runs the latest release with no build. It serves the API on port 6443 and the Ingress on port 8080; configure `kubectl` as below:

```sh
docker run --rm -p 6443:6443 -p 8080:8080 ghcr.io/arterialist/kube32-sim
```

To build the simulator from source instead, you need:

- `kube32`
- `kubectl`
- macOS or Linux on arm64 or x86_64, or Docker

Start a standalone simulator with the API server on port 6443, the Ingress controller on port 8080, the pod HTTP server on port 17000, and two simulated nodes, `esp32-node-01` as a `generic` control plane and `esp32-node-02` as a `cardputer` worker:

```sh
mkdir -p sdcard
KUBE32_SD_ROOT=$PWD/sdcard kube32 sim --ingress-port 8080 --pod-port 17000
```

`kube32 sim` runs `kube32-sim` from `PATH`, or else downloads the release's `kube32-sim` for this machine once. `kube32 sim --docker` runs the release's container image instead. Arguments that `kube32` does not take go to `kube32-sim`:

| Flag | Default | Description |
| --- | --- | --- |
| `--role` | `standalone` | Process role: `standalone`, `control-plane`, or `worker` |
| `--port` | `6443` | API server port |
| `--ingress-port` | `0` | Ingress controller HTTP port, `0` disables |
| `--pod-port` | `7000` | Pod HTTP server port for request pods and node storage |
| `--kubelet-name` | `esp32-node-01` | Control-plane node name in `standalone` mode |
| `--workers` | `esp32-node-02` | Comma-separated in-process worker node names |
| `--board` | `generic` | `kube32.io/board` label for the primary kubelet (`cardputer-zero` on Linux; `macos` enables real CoreAudio speaker output on macOS unless `--no-mac-audio` is passed) |
| `--worker-board` | `cardputer` | `kube32.io/board` label for in-process workers |
| `--psram` | `1284Ki` | Host memory reserved as `esp32.io/psram`, `0` on `worker` |
| `--data-dir` | `/tmp/kube32_<node>_data` | Node storage directory when `KUBE32_SD_ROOT` is unset |
| `--enable-flash` | off | Persist the object store journal to `<storage>/kube32/store/journal.img` |
| `--token` | `$KUBE32_API_TOKEN` | API bearer token |

In a second terminal, create a `kubectl` context and inspect the nodes:

```sh
kubectl config set-cluster kube32-sim --server=http://127.0.0.1:6443
kubectl config set-context kube32-sim --cluster=kube32-sim
kubectl config use-context kube32-sim
kubectl get nodes
```

```text
NAME            STATUS   ROLES           AGE   VERSION
esp32-node-02   Ready    worker          8s    v1.33.0-kube32
esp32-node-01   Ready    control-plane   8s    v1.33.0-kube32
```

Create a C app, build it, deploy it, and call it through the pod HTTP server ([Writing pods](app-development.md)):

```sh
kube32 new hello --lang c
kube32 build hello
kube32 deploy hello/build/hello.wasm
curl -H 'X-Kube32-Pod: default/hello' http://127.0.0.1:17000/
```

```text
hello: request 1, GET /
```

In a checkout of the repository, generate the sample Tessera dataset, push it to the worker node storage, and deploy `examples/tessera.yaml`:

```sh
make -C apps/tessera dataset
kube32 push apps/tessera/build/card/kube32/volumes/tessera-db --node esp32-node-02 --path volumes/tessera-db
kubectl apply -f examples/tessera.yaml
kubectl get pods
```

Open <http://127.0.0.1:8080/> and sign in as `mara` with password `demo`. Display and speaker calls from `tessera-hud` print to the simulator log as `[DISPLAY x,y]` and `[TONE]` lines.

### Simulator from source

Building the simulator needs CMake 3.16 or newer and a C++17 compiler, Apple Clang or GCC. Build it, run the unit test suite, and start it:

```sh
cmake -S . -B build
cmake --build build -j8
ctest --test-dir build --output-on-failure
KUBE32_SD_ROOT=$PWD/build/sdcard ./build/kube32-sim --ingress-port 8080 --pod-port 17000
```

With `build/` on `PATH`, `kube32 sim` runs this build.

## Two boards

An ESP32-S3 devkit with 2 MB quad PSRAM runs the control plane, and an M5Stack Cardputer with a FAT32 microSD card runs as the worker. See [Hardware](hardware-spec.md).

Requirements:

- `kube32`
- `kubectl`
- A 2.4 GHz Wi-Fi network

### 1. Flash

Connect one board at a time, with no other program holding its serial port, and flash it:

```sh
kube32 flash
```

`kube32 flash` downloads the firmware of the release that matches the installed `kube32`, checks it against its SHA-256, and writes it over USB with esptool. It finds the board by its USB vendor ID; with several boards connected, pass `--port <serial-port>`. See [Flashing and the serial console](flashing-troubleshooting.md#flashing) for ports, drivers, and flashing a build from source.

The [browser installer](flash.md) writes the latest release instead, with no tools, and sets up each board's Wi-Fi.

### 2. Provision over the serial console

Open each board's serial console. `kube32 flash` offers to open it when it finishes:

```sh
kube32 console --port <serial-port>
```

Wait for the boot log to finish before sending commands. Each provisioning command writes to NVS and reboots the board.

On the control plane devkit, configure Wi-Fi and disable the fallback softAP:

```text
K32_CMD:WIFI:<ssid>:<password>
K32_CMD:AP:off
```

After reboot, read `<control-plane-ip>` from the `[CONTROL-PLANE] API server http://<control-plane-ip>:6443` line in the boot log, or run `K32_CMD:STATUS` on the console.

On the Cardputer worker, set the board profile, Wi-Fi credentials, and control plane address:

```text
K32_CMD:BOARD:cardputer
K32_CMD:WIFI:<ssid>:<password>
K32_CMD:API:<control-plane-ip>
```

After reboot, the Cardputer LCD displays `ready`, its node IP, and `http://<control-plane-ip>/`.

The control plane announces its API server address to workers on the same network over ESP-NOW and UDP. A worker whose control plane address gets no answer for 30 seconds switches to the address the control plane announces once a kube32 API server answers there. It stores that address beside the one set with `K32_CMD:API` and restarts, and goes back to the address set with `K32_CMD:API` when that one answers again. After a network change or a new DHCP lease, workers find the control plane again without `K32_CMD:API`. A `kube32-sim` worker does the same without a restart.

### Run on boards alone

One board can host both the WPA2 network and the API. Choose the board with
the most available PSRAM for the control plane. Assign roles explicitly.
Auto selects control plane on **every** board with detected PSRAM. Two such
boards can start independent clusters named `Kube32-Cluster` with different
passwords. There is no leader election.

Send one command at a time and wait for reboot after each setting. Use a
private serial console for passwords. Check the role with `K32_CMD:STATUS`.

| Order | Control plane | Each worker |
| --- | --- | --- |
| 1 | `K32_CMD:ROLE:control-plane` | `K32_CMD:ROLE:worker` |
| 2 | `K32_CMD:APPASS` prints the generated key | `K32_CMD:APPASS:<same-key>` |
| 3 | `K32_CMD:LOCAL:on` | `K32_CMD:LOCAL:on` |

On firmware with LOCAL support, this persists across power cycles. It ignores
saved Wi-Fi credentials, AP disablement and worker API overrides, and suspends
API address following. `K32_CMD:LOCAL:off` restores automatic network selection
on that board. Role and AP password changes persist separately. On older
firmware replace step 3 with `K32_CMD:WIFI:` on every board and then
`K32_CMD:API:auto` on workers. This **erases** saved network and worker API
settings. Keep API authentication and TLS credentials consistent with the
chosen control plane. The Wi-Fi key only grants network access.

Expect the control plane at `192.168.4.1`, workers with distinct DHCP addresses
on that subnet and worker logs targeting `192.168.4.1:6443`. To verify,
join the hotspot and follow step 3 below with that address. Check
`kubectl get nodes -o wide` for one Ready row per board. Power-cycle the
control plane and check again after workers reconnect. The cluster runs
without a computer. For optional management without joining the hotspot,
run `kube32 gateway` over USB as described in [Cluster access](cluster-access.md).
Preload workloads that need external downloads. Without network time,
`K32_CMD:TIME:<RFC3339>` can seed an unset clock.

#### Network choices

| API host | Worker network | Limits |
| --- | --- | --- |
| Board, AP only | Board hotspot | Three clients total, including management devices. No upstream required. |
| Board, AP plus station | Hotspot, external LAN, or both | Keep LOCAL off on the host, set WIFI and AP:on. Four hotspot clients. Use the AP address on the hotspot and the station address on the LAN. Uplink channel changes can interrupt clients. NAT does not give LAN peers direct routes to hotspot workers. Avoid overlapping subnets. |
| Board, station only | Shared LAN | Set WIFI and AP:off. The router must allow peer traffic. |
| Computer running kube32-sim | Reachable LAN or computer hotspot | Use the computer's reachable API address. Host must stay on. |
| Ethernet-capable board | Routed IP network | Requires a supported Ethernet interface and firmware. USB console alone provides no worker network. |

For boards without a shared IP network, the experimental
[cluster link](architecture/cluster-link.md) carries the kubelet API over
ESP-NOW and supports multiple voting control planes. It can also run over
UDP. The existing [pod message channel](architecture/espnow-ipc.md) alone
does not register workers.

#### Reconnection

A station reporting reason 201 could not find the configured AP. Check for
saved uplink settings first. For reasons 15 or 204 check the shared key.
An address of `0.0.0.0` means the station has no usable IPv4 address yet.
After DHCP, check the worker API destination and credentials. If a worker on a connected link receives no response to pod syncs for 60 seconds, it disconnects from the access point and reconnects. If the control plane does not answer a minute later, the worker restarts its Wi-Fi driver (at most once a minute); after 5 unanswered driver restarts, the worker reboots. This clears the 802.11w keys of a restarted access point and recovers the connection when the control plane restarts.

### 3. Configure kubectl and deploy Tessera

Configure a `kubectl` context using plain HTTP:

```sh
kubectl config set-cluster kube32 --server=http://<control-plane-ip>:6443
kubectl config set-context kube32 --cluster=kube32
kubectl config use-context kube32
kubectl get nodes
```

For an authenticated cluster, [create the administrator token and configure kubectl](cluster-access.md#bearer-token-authentication) on your workstation. In the directory with the exported certificate, [install it on each worker](cluster-access.md#worker-https) and enroll the Node name reported by `K32_CMD:STATUS`.

```sh
kube32 console --port /dev/ttyACM1 --api-ca kube32-ca.pem
# After the worker reboots, replace lab-worker with its Node name.
kube32 worker enroll lab-worker --port /dev/ttyACM1 --context kube32
kubectl get workercredentials
```

See [Cluster access](cluster-access.md) for authentication, TLS, and serial gateway options.

In a checkout of the repository, generate the Tessera dataset, push it to the Cardputer's microSD card, and apply the manifest:

```sh
make -C apps/tessera dataset
kube32 push apps/tessera/build/card/kube32/volumes/tessera-db --node <worker-node> --path volumes/tessera-db
kubectl apply -f examples/tessera.yaml
kubectl get pods -o wide
```

Open `http://<control-plane-ip>/` and sign in as `mara` with password `demo`. Keystrokes typed on the Cardputer appear live in the web interface.

### Firmware from source

Building the firmware needs PlatformIO Core 6.1. Build it and flash one board at a time:

```sh
pio run -e esp32s3
bash scripts/flash.sh <serial-port> 921600
```
