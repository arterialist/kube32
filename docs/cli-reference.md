# Tools

Use `kubectl` and k9s to manage the cluster. Use the tools below to run the host simulator, build and ship WebAssembly pods, flash firmware, reach a board over USB, and load-test the ingress.

| Tool | Purpose |
| --- | --- |
| `kube32` | Flash boards, open their serial console, run the simulator, create, build, check, deploy, embed, and push Wasm pods and node storage files, roll out firmware, checkpoint and move pods, and serve the cluster's Devices to AI agents over MCP ([Install](install.md)) |
| `kube32-sim` | Run control-plane and worker nodes as host processes |
| `scripts/flash.sh` | Build and flash firmware to an ESP32 board from a checkout (`--chip`, `--env`, `--flash-mode`, `--dry-run`), or flash a non-kit `idf.py` build with `--build` (`tools/kit_flash.py` safely flashes ESP-Mosaico `partitions-kit.csv` builds) |
| `tools/tessera_loadtest.py` | Run concurrent HTTP load tests against a Tessera ingress |
| `tools/embed_assets.py`, `tools/pio_embed.py` | Generate embedded Wasm image and web asset tables |

## kube32-sim

`kube32-sim` runs Kube32 nodes on the host. [`kube32 sim`](#board-and-simulator-commands) runs it, and a CMake build writes it to `build/kube32-sim`. With no flags, one process runs the control plane, its kubelet, and one in-process worker. It ticks pods whose `k32_tick` returns `> 0` every 10 ms and others at 1 Hz, matching the boards. Unknown flags exit with code 2 and the usage text.

| Flag | Default | Description |
| --- | --- | --- |
| `--role <role>` | `standalone` | Node role: `standalone`, `control-plane`, or `worker`. |
| `--port <port>` | `6443` | API server port. |
| `--join <url>` | `""` | Worker: API server URL to register with, or `""` / `auto` for mDNS discovery (falls back to `127.0.0.1:6443` after 3 s). The worker follows the control plane when it moves ([below](#following-the-network)). |
| `--token <token>` | `$KUBE32_API_TOKEN` | API bearer token. |
| `--token-file <path>` | | Read a single bearer token from a private file. Overrides the environment. Mutually exclusive with `--token`. |
| `--tls` | off | Control plane and standalone nodes serve HTTPS alongside HTTP on `--port` and store the key and certificate in `<data-dir>/kube32/tls/`. Workers require HTTPS. |
| `--api-ca <file>` | none | [Worker HTTPS](cluster-access.md#worker-https) with a PEM trust anchor and the name `kube32-apiserver`. Also works with `--join auto`. An explicit `http://` URL conflicts with this option. |
| `--egress-ca <file>` | none | PEM roots that pods' `https://` calls trust besides the operating system's (a private CA). Control plane and standalone roles. |
| `--data-dir <dir>` | `/tmp/kube32_<node>_data` | Object store and node storage root (unless `KUBE32_SD_ROOT` is set). Each node's firmware slots are files under this directory (`firmware/`, `firmware-<worker>/`). See [Firmware updates](firmware-updates.md#simulator). |
| `--enable-flash` | off | Persist the object store journal in `<data-dir>/kube32/store/journal.img`. Startup fails if the file cannot be opened. Check [readiness and metrics](operations.md) after recovery. |
| `--node-name <name>` | `esp32-master` | Control-plane, standalone, or worker (`--role worker`) node name. |
| `--kubelet-name <name>` | `esp32-node-01` | Kubelet node name in `standalone` mode. |
| `--workers <a,b,...>` | `esp32-node-02`, none on a [Linux board](#linux-boards) or with macOS CoreAudio active | In-process worker node names in `standalone` mode; pass `""` for a single control-plane node with no in-process workers (for a separate worker process or a physical board). |
| `--board <board>` | `generic` | `kube32.io/board` label for this process's kubelet. On Linux, `cardputer-zero` [verified] and `raspberry-pi`, `orange-pi`, `luckfox-pico`, `linux-generic` [experimental] use those presets' devices ([below](#linux-boards)); on macOS, `macos` enables real CoreAudio speaker output (`--mac-audio`) unless `--no-mac-audio` is passed. |
| `--worker-board <board>` | `cardputer` | `kube32.io/board` label for in-process workers. |
| `--node-ip <ip\|auto>` | `auto` for a worker whose API server is not on this host, else `127.0.0.1` | Address the nodes report, which is the pod IP other nodes dial; pass a LAN address so physical boards can reach pods on the simulator. `auto` is the local address that the system uses to reach the API server, kept current when the network changes ([below](#following-the-network)). |
| `--psram <size>` | `1284Ki`; workers reserve none | PSRAM pool to model (for example `8Mi`). Passing `0` explicitly models a board without PSRAM (see below). |
| `--heap-budget <size>` | `51Ki` | General heap available to pods and the system when `--psram 0` is set. With `--psram`, the board's PSRAM besides the pool block (not modelled unless set). |
| `--blob-region <size>` | `3328Ki` | Size of `<data-dir>/blobs.img` flash blob region (`0` disables). |
| `--pod-cores <n>` | `2` (`1` with `--psram 0`) | [Pod workers](architecture/wasm-runtime.md#pod-workers) (`1` or `2`) that tick pods and deliver their events in parallel, as on a board with PSRAM. `1` runs one tick loop and one event thread, as a board without PSRAM. |
| `--system-reserved <size>` | `16Ki` (`24Ki` with `--psram 0`) | Memory the modelled heap keeps back for the system, the equivalent of a board's `K32_CMD:SYSRESERVE`. Pods are never given it: allocatable `memory` and `esp32.io/psram` leave it out, and the Node reports it in the `kube32.io/system-reserved` annotation. It takes effect with `--heap-budget` or `--psram 0`. A control plane board keeps `192Ki`. |
| `--sim-i2c <parts>` | none | Simulated I2C parts on bus 0 of this process's node, for example `pahub,bme688@2,miniscale@3,rfid@4`. The format is `<part>[:0x<address>][@<PaHub channel>]`, and the parts are `pahub`, `bme688`, `miniscale` and `rfid`. Discovery finds them and drivers read them ([Devices](devices.md#compute-on-a-laptop)). |
| `--sim-devices <list>` | none | On-board devices this process's nodes offer pods, from `tft-display`, `keyboard`, `touch`, `speaker`, `microphone`, `led`, `camera`, `interact`, `imu`, `motor`, `qr-scanner` (plus capability aliases), comma-separated. The Node advertises their `hardware.kube32.io/*` grants and stand-ins serve the calls: the display and the speaker print what pods do, the LED prints its color and the keyboard has no keys. A cluster of such workers models boards with different hardware for [hardware-following pods](migration.md#hardware-following-pods). Not with a Linux board's own devices. |
| `--mac-audio` | off (auto with `--board macos`) | macOS only: open a real CoreAudio AudioQueue speaker (48 kHz mono 16-bit, 12-voice mixer) for `k32_tone` and `k32_audio_play` and advertise `hardware.kube32.io/speaker`. Suppresses default in-process workers in `standalone` mode unless `--workers` is given. |
| `--no-mac-audio` | off | macOS only: keep CoreAudio speaker disabled even with `--board macos`. |
| `--sim-mic <file>` | none | What `k32_mic_read` hears on this process's nodes: 16 kHz mono 16-bit PCM, raw or WAV. The file plays in real time from the first read and loops; as on the board, the microphone keeps the last 64 ms between reads and starts afresh after a read with no samples asked for or a second without reads. |
| `--fb <device>` | none | Linux: the framebuffer pods draw on, at 16 or 32 bits a pixel ([below](#linux-boards)). |
| `--keyboard-dev <device>` | none | Linux: the evdev keyboard `k32_key_read` reads. |
| `--keymap <us\|cardputer-zero>` | `us` | The characters of the keyboard's keys. |
| `--i2c-bus <n>=<device>` | none | Linux: pod I2C bus `n` (`0` or `1`) on an I2C adapter, for example `0=/dev/i2c-1`. Repeatable. |
| `--thermal <dir>` | none | Linux: the thermal zone `esp32_chip_temp_read` reads, for example `/sys/class/thermal/thermal_zone0`. |
| `--backlight <dir>` | none | Linux: a backlight the node turns on when it takes the panel and finds it off, for example `/sys/class/backlight/<name>`. |
| `--screen-owner <unit>` | none | Linux: a systemd user unit, such as a launcher, that has the panel and the keyboard while no pod uses them. |
| `--audio-card <name>` | none | Linux: the ALSA card, by its id in `/proc/asound/cards`, whose first playback and capture devices are the speaker and microphone. |
| `--ir-rx <device>` | none | Linux: the infrared receiver `esp32_rmt_receive` reads, a LIRC device such as `/dev/lirc1`, or the sysfs directory of its kernel device, such as `/sys/devices/platform/ir-receiver@d`. |
| `--ir-tx <device>` | none | Linux: the infrared transmitter `esp32_rmt_send` drives, a LIRC device such as `/dev/lirc0`, or the sysfs directory of its kernel device. |
| `--ingress-port <port>` | off (`0`) | Ingress controller HTTP port. |
| `--pod-port <port>` | `7000` | Pod and kubelet listener. Set `0` to bind a free port and advertise it in `status.daemonEndpoints.kubeletEndpoint.Port`. |
| `--node-id <id>` | `0` | Node ID for UDP IPC channels. |
| `--ipc-port <port>` | `7400 + <node-id>` | UDP port for IPC channels. |
| `--peer <name:id:port>` | none | Static UDP IPC peer (repeatable). |
| `--lease-interval <ms>` | `5000` | Node heartbeat interval in milliseconds. |
| `--not-ready-timeout <ms>` | `15000` | Mark a node `NotReady` after this many milliseconds without a heartbeat. |
| `--eviction-timeout <ms>` | `30000` | Add `node.kubernetes.io/unreachable:NoExecute` after this many milliseconds without a heartbeat; pods are evicted once their matching `tolerationSeconds` (default `300` s) elapses. |
| `--reconcile-interval <ms>` | `1000` | Shortest time between two passes of a controller or the scheduler, in milliseconds. They run a pass after a change and every 30 s without one. |
| `-h`, `--help`, `--version` | | Print all options with defaults (`--help`) or firmware version (`--version`) and exit `0`. |

### Linux boards

On a Linux single-board computer, the process's nodes use the board's own screen, keyboard, I2C buses, SoC temperature, speaker, microphone and infrared LED and receiver ([Linux boards](hardware-spec.md#linux-boards)). `--board` accepts five built-in Linux presets: `cardputer-zero` (**verified** on physical hardware), plus `raspberry-pi`, `orange-pi`, `luckfox-pico`, and `linux-generic` (**experimental**, unverified on physical hardware; labeled `kube32.io/maturity: experimental`). Device flags describe any other board or override individual preset paths; a value of `none` leaves a device out. Without a preset or a device flag, and on hosts other than Linux, the peripherals stay simulated. The devices go to a `worker` process's node, or to a `standalone` process's own kubelet. A standalone process on a Linux board starts no in-process workers unless `--workers` names some. A `control-plane` process leaves the devices alone.

```sh
# the Cardputer Zero (verified)
kube32-sim --role worker --join http://<control plane>:6443 --node-name zero --board cardputer-zero
# Raspberry Pi preset (experimental: /dev/i2c-1 + thermal_zone0) with an optional SPI panel & USB keyboard
kube32-sim --role worker --join http://<control plane>:6443 --node-name pi --board raspberry-pi \
  --fb /dev/fb1 --keyboard-dev /dev/input/by-id/<keyboard>-event-kbd --audio-card <card id>
# Orange Pi, Luckfox Pico, or generic headless Linux SBC presets (experimental)
kube32-sim --role worker --join http://<control plane>:6443 --node-name opi --board orange-pi
kube32-sim --role worker --join http://<control plane>:6443 --node-name pico --board luckfox-pico
kube32-sim --role worker --join http://<control plane>:6443 --node-name sbc --board linux-generic
# the Cardputer Zero beside its launcher: the I2C bus and the temperature only
kube32-sim --role worker --join http://<control plane>:6443 --node-name zero --board cardputer-zero --fb none --keyboard-dev none
```

### Following the network

A worker whose machine changes network keeps working without a restart or a new `--join`.

**Node address.** With `--node-ip auto`, and with no `--node-ip` when the worker's API server is not on its own host, the node address is the local address that the system uses to reach the API server. The worker reads it again before each registration and heartbeat and patches the Node's `InternalIP` when it changes, so boards keep reaching the node's pods. When no route exists, as with Wi-Fi down, the previous address stays. A worker that joins `localhost` or a `127.0.0.0/8` address reports `127.0.0.1` unless `--node-ip` says otherwise, and `--node-ip <ip>` fixes the address. On a control plane or a standalone process, `auto` is the local address of the default route.

**API address.** A control plane announces its API server address in its HELLO frames on the IPC channel ([Peer discovery](architecture/espnow-ipc.md#peer-discovery)), as boards do. A `kube32-sim` control plane announces the address of `--node-ip`, or the one it finds with `auto`, and nothing without `--node-ip`, because the loopback default names its own host to no other.

A worker's `--join` address is its home address. A worker that has had no answer from its API server for 30 seconds tries, every 10 seconds, its home address and then the addresses its control plane announces, newest announcement first and at most four, and dials the first one where a kube32 API server answers `GET /version` within 1.5 seconds, at the same port. Its pods keep running, and the worker logs `[NET] no answer from <old>; the announced address <new> answers, switching`, or `the home address <new>` when it goes back to the address it was given. The worker does not follow an announced address where no API server answers, such as the address a control plane gets on a network the worker cannot reach, behind a phone hotspot's NAT for example, and logs `[NET] <node> announces <address>, where no API server answers: not followed`. Only an announcement from a HELLO of the last 15 seconds counts. The worker's control plane is the peer that announces the address the worker dials while that address answers, logged as `[NET] the control plane is <node>, at <address>`. Once the worker knows its control plane, it ignores the addresses other peers announce.

A worker hears the announcements from the peers named with `--peer`, from a board control plane, which sends HELLO to the address of every registered Node, and from a control plane that hears the worker's HELLO frames sent to the UDP broadcast address on port 7400: the control plane adds the worker as a peer and answers it with its API address. A board worker always sends its HELLO frames to the broadcast address, and a `kube32-sim` worker does when it dials a host other than its own.

### Modeling boards without PSRAM

`--psram 0` models a board without PSRAM and reports no `esp32.io/psram` capacity. Pods share an 80 KiB pool block and one 28 KiB interpreter stack. The kubelet admits a pod against the free part of the pool block plus `--heap-budget`, default `51Ki`, minus the 24 KiB system reserve, and caps pod allocations in the general heap at the heap budget minus that reserve. The board itself admits pods on the pool block alone, while the simulator also counts the heap budget because its 64-bit `wasm3` structures are larger than the board's. Node allocatable memory is the pool block plus the heap budget above the reserve, and the `kube32.io/memory-free` annotation is what is free of it now. Without `--psram`, `standalone` and `control-plane` nodes behave as PSRAM boards.

### Modeling boards with PSRAM

`--psram <size>` reserves the PSRAM pool block, and nodes report it as `esp32.io/psram`. Pods' code, runtime structures and smaller linear memories take from the block's end first. With `--heap-budget`, the simulator also models the board's PSRAM besides the block, which pods take from when the block is full. The node reports the block plus that PSRAM above a 16 KiB reserve as allocatable `memory` and `esp32.io/psram`, and the block plus the budget as `esp32.io/psram` capacity. For example, `--psram 1284Ki --heap-budget 320Ki` gives 1588 KiB of allocatable memory. Without `--heap-budget`, pods take the host's memory: allocatable `memory` is the block plus the host memory that was available when the kubelet first reported, and allocatable `esp32.io/psram` is the block.

`kubectl top node` reports the host's RAM in use, or with `--heap-budget` what pods hold of the modelled heap and of the pool block. `kubectl top pod` reports what each pod holds, with linear memory as the host maps it (whole host pages).

The simulator is a 64-bit host build where `wasm3` runtime structures are about 2.3x larger than on the 32-bit ESP32-S3. A pod set that fits on a `--psram 0` simulator fits on the board, while the reverse is not guaranteed.

## kube32

`uv tool install kube32` installs the `kube32` command, also under the name `kube32-cli` ([Install](install.md)). Pass `--version` at top level to print the CLI version and exit. In a checkout of the repository, `tools/kube32-cli` runs the same commands from `python/src` with Python 3.9 or newer; the board commands there need `pyserial` and `esptool`. See [Writing app pods](app-development.md) for usage walkthroughs.

### Board and simulator commands

| Command | Description |
| --- | --- |
| `worker enroll <name>` | [Enroll a worker](cluster-access.md#enroll-a-worker) over USB with `--port <device>` or save its credential to a new file with `--output <path>`. Use `--rotate` to replace a credential and `--no-wait` to skip waiting for the USB worker to report Ready. Accepts `--context`, `--kubeconfig`, `--server` and `--kubectl`. |
| `flash` | Write the firmware of a release (or a local merged image) to an ESP32 board over USB: downloads the parts listed in `kube32-firmware-<id>-<version>-flash.json` (`<id>` is `<chip>` or `<chip>-<variant>`), verifies SHA-256 digests and minimum `esptool` version, and writes each part at its offset at 921600 baud (retrying at 460800). The board keeps its stored settings (NVS) unless `--erase-settings` or `--file` is used. Targets marked `emulated` or `experimental` require explicit `--experimental` opt-in. Flags: `--chip <target>` (default `esp32s3`; supports `esp32s3`, `esp32s31`, `esp32`, `esp32s2`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`), `--variant <name>` (e.g. `atoms3r-cam`, `coreboard`), `--experimental`, `--list-chips` (print supported chips, variants, bootloader offsets, flash sizes, emulation backends, minimum `esptool`, and maturity tiers), `--port <port>` (default `KUBE32_SERIAL_PORT`, or the one board connected: `0x303a` native USB, `0x1a86` CH340, `0x10c4` CP210x, `0x0403` FTDI), `--version X.Y.Z`, `--erase-settings`, `--file <image>` (checks bootloader magic `0xe9` at the chip's offset and partition table at `0x8000`), `--baud <rate>`, `--console`, `--no-console`. See [Flashing](flashing-troubleshooting.md#flashing). |
| `console` | Open a board's serial console at 115200 baud with `--port <port>`. Send lines such as `K32_CMD:STATUS`. Reopens after reboot. `Ctrl-C` quits. For [worker HTTPS](cluster-access.md#worker-https), `--export-ca <file>` saves the control board's public certificate to a new file and exits. `--api-ca <file>` installs that certificate on a worker and reboots it. `--admin-token-file <file>` provisions a TLS control board over USB. |
| `gateway` | Serve a board's API server and ingress on local ports over its USB console. Flags: `--port <port>`, `--map <local>:<device>`. See [kube32 gateway](#kube32-gateway). |
| `sim [<args>...]` | Run `kube32-sim` with the arguments `kube32` does not take: `kube32-sim` from `PATH`, else the release's `kube32-sim-<version>-<macos\|linux>-<arm64\|x86_64>.tar.gz`, downloaded once and checked against its `.sha256` file. `kube32 sim -- --help` prints the simulator's options. Flags: `--version X.Y.Z` (run that release, also when `kube32-sim` is on `PATH`), `--docker` (run `ghcr.io/arterialist/kube32-sim:<version>` with the API server, ingress and pod ports of the arguments published on `127.0.0.1`). Passes `Ctrl-C` and `SIGTERM` to the simulator and exits with its exit code. |
| `version` | Print the version of `kube32`, and the cluster's `/version` read with `kubectl` when it answers. Flags: `--client`, `--context`, `--kubeconfig`, `--server`, `--kubectl`. |

`flash` and `sim` cache downloads in `~/Library/Caches/kube32` on macOS and `$XDG_CACHE_HOME/kube32` (default `~/.cache/kube32`) on Linux, or in `KUBE32_CACHE_DIR`. `KUBE32_RELEASES_URL` replaces `https://github.com/arterialist/kube32/releases/download`. A development build of `kube32` matches no release: pass `--version X.Y.Z`, `--file` to `flash`, or put `kube32-sim` on `PATH` for `sim`.

### App commands

| Command | Description |
| --- | --- |
| `new <dir> --lang c\|rust` | Create an app project in the new directory `<dir>`, whose name names the app, the module and the crate. C: a `Makefile` that compiles every `.c` file with `clang --target=wasm32 -Oz` and links `build/<name>.wasm` with `wasm-ld` or `rust-lld`, a request pod in `main.c`, and the ABI header in `include/runtime/k32_app_abi.h`. Rust: a `cdylib` crate with the counter example in `src/lib.rs`, depending on `kube32-sdk` of the same release, and `.cargo/config.toml` with the link flags. Flags: `--lang`, default `c`, `--sdk-path <dir>` (Rust: depend on the `kube32-sdk` crate in `<dir>`). A development build depends on the SDK in the Git repository. |
| `build [<dir>]` | Compile a C, Rust, or AssemblyScript directory, default the current one, to `.wasm` and check it. A C module exports `__heap_base`, the end of its static data and stack. Runs `make` for a directory with a `Makefile` and `cargo build --release --target <triple>` for a crate. Flags: `--lang c\|c-make\|rust\|assemblyscript`, `--name <name>`, `-o`/`--out <path>`, `--artifact <path>`, `--memory <qty>`, default `64Ki`, `--stack <qty>`, default `16Ki`, `--target <triple>`, default `wasm32-unknown-unknown`, `-v`/`--verbose`. |
| `check <file>` | Validate a `.wasm` module against the app ABI and the wasm3 opcode set. Flag: `--memory <qty>`. |
| `deploy <file>` | Create a Pod via `kubectl create`, carrying the module in `kube32.io/wasm-base64` unless `--image` is set. The API server stores the module apart from the Pod, which keeps `kube32.io/wasm-sha256`. Flags: `--name <name>`, `--node <node>`, `--namespace <ns>`, default `default`, `--memory <qty>`, default `64Ki`, `--psram <qty>`, `--hardware <list>` (includes `camera`, `qr-scanner`, `interact`, `imu`, `motor`), `--sd-claim <claim>`, `--env K=V`, `--image <wasm://...>` (supports `wasm://blob/<name>`, `wasm://sd/...`, `wasm://embedded/...`), `--port <port>`, default `7000`, `--replace`, `--timeout <sec>`, default `60`, `--dry-run`, `--context`, `--kubeconfig`, `--server`, `--kubectl`. |
| `embed <file>` | Copy a checked module to `images/<name>.wasm` of the kube32 checkout that contains the current directory, for `wasm://embedded/<name>:v1` in the next firmware or simulator build. Flags: `--name <name>`, `--force`, `--images-dir <dir>`. |
| `sd-push <file> (--to <mount point> \| --node <node>)` | Copy a checked module to `kube32/images/<name>[-<tag>].wasm` for `wasm://sd/<name>[:<tag>]`, either to a locally mounted card with `--to <dir>` or over the network to a node's storage with `--node <node>`. Flags: `--to <dir>`, `--node <node>`, `--name <name>`, `--tag <tag>`, `--context`, `--kubeconfig`, `--server`, `--kubectl`. |
| `devices [<name>...]` | List the Devices of a namespace (`-n`, default `default`, or `-A`), or the named ones, with the latest reading of each driver. The command reads it with `GET /` from the driver pod's node, at its pod IP and `http` port. Thus this machine must be able to reach the node. A reading is a use: the command reports one for each `OnDemand` Device (the `activate` subresource) and waits for the drivers of `Idle` ones to start ([Activation](devices.md#activation)). Flags: `--timeout <s>` for each reading, default `3`; `--activation-timeout <s>`, default `10`; `--no-activate` lists without starting drivers. |
| `mcp` | Serve the Model Context Protocol to an AI agent such as Claude Code, on stdio or, with `--http [HOST:]PORT`, at `http://HOST:PORT/mcp`: tools that list, read and describe Devices, inspect workloads and logs (`list_workloads`, `pod_logs`), call HTTP Services (`call_service` and dynamic `kube32.io/mcp-tools`), capture camera frames (`capture_camera`), send actions within `kube32.io/limits`, and build, deploy and delete pods. Read-only unless `--allow-writes` and `--allow-deploy`. Flags: `--allow-writes`, `--allow-deploy`, `-n <ns>`, `--http [HOST:]PORT`, `--token <token>`, `--context`, `--kubeconfig`, `--server`, `--kubectl`. Env: `KUBE32_INGRESS_URL`, `KUBE32_MCP_CACHE_TTL`, `KUBE32_MCP_WORKLOADS_TTL`. See [MCP server for agents](mcp.md). |
| `push <file\|dir> --node <node> [--path <path>]` | Upload a file or directory tree over the network to `<storage-root>/kube32/<path>` via `kubectl replace --raw /api/v1/nodes/<node>/proxy/storage/<path>` (kubeconfig credentials apply). Default `--path` is `images/<filename>` for a file or `images` for a directory, uploading files recursively to `<path>/<relative-path>`. Prints one line per file plus a directory total, stops at the first error, and exits `1` if a directory is empty. Flags: `--node <node>`, `--path <path>`, `--context`, `--kubeconfig`, `--server`, `--kubectl`. |

Firmware commands (see [Firmware updates](firmware-updates.md)) reach the API server through `kubectl --raw` (kubeconfig credentials apply) and accept `--context`, `--kubeconfig`, `--server`, and `--kubectl`:

| Command | Description |
| --- | --- |
| `firmware push <firmware.bin>` | Check the image (an ESP32 image whose last 32 bytes are its SHA-256) and upload it into the control plane's update slot in ranges, resuming where an interrupted upload stopped. Does nothing when the image is already staged. Flags: `--chunk <qty>`, default `16Ki` (the control plane holds a range in memory while writing it to flash), `--retries <n>`, default `5`. |
| `firmware rollout` | Create the `FirmwareRollout` `firmware` for the staged image, replacing a finished one, and print progress until it completes or fails. Flags: `-l`/`--selector KEY=VALUE` (match Node labels; repeatable or comma-separated, defaults to all nodes), `--paused` (check selection and return before assigning any node), `--sha256 <hex>` (refuses unless it matches the staged image), `--node-timeout <s>` (default `900`), `--no-wait`, `--timeout <s>`, default `3600`, `--interval <s>`, default `5`. |
| `firmware pause` | Hold assignment of the next board while any in-flight board finishes confirming or rolling back. |
| `firmware resume` | Allow the rollout controller to assign the next board after `firmware pause` or `firmware rollout --paused`. |
| `firmware status` | Print the staged image, the rollout, and a node table showing version, image, slot, confirmation state, target, and `FirmwareUpdate` condition. |
| `firmware abort` | Delete the rollout. Nodes that have not switched keep their running firmware. |
| `firmware discard` | Send `DELETE /apis/kube32.io/v1/firmware` to forget the staged image and free the passive slot for blobs (refused with `409 Conflict` if a rollout is active). |
| `firmware info <firmware.bin>` | Print the version and SHA-256 of an image file. |

Pod migration commands (see [Pod migration](migration.md)) create and read Checkpoints through `kubectl --raw` (kubeconfig credentials apply) and accept `--context`, `--kubeconfig`, `--server`, and `--kubectl`:

| Command | Description |
| --- | --- |
| `checkpoint <pod>` | Create a `Save` Checkpoint named `<pod>-<suffix>` and wait until it is `Saved` or `Failed`. Prints the size and the node. The pod keeps running. Flags: `-n <ns>`, default `default`, `-c <container>`, `--no-wait`, `--timeout <s>`, default `60`. |
| `move <pod> [--to <node>]` | Create a `Move` Checkpoint and wait until it is `Completed` or `Failed`. Without `--to` the scheduler picks the node. Prints the move's message, or the reason and each blocker. Flags: `-n <ns>`, `-c <container>`, `--no-wait`, `--timeout <s>`, default `120`. |
| `copy <pod> --into <pod> [--to <node>]` | Create a `Copy` Checkpoint: the state of the first pod restores into the second, which runs the same module ([Copies](migration.md#copies)). Waits until it is `Completed` or `Failed`. Without `--to` the target pod stays on its node while that node is Ready. Prints the copy's message, or the reason and each blocker. Flags: `-n <ns>`, `-c <container>`, `--no-wait`, `--timeout <s>`, default `120`. |
| `checkpoints` | List the Checkpoints of a namespace (`-n`, default `default`, or `-A`), oldest first: name, pod, action, phase, node, target, size, trigger and message. |

Exit codes:

| Code | Meaning |
| --- | --- |
| 0 | Success |
| 1 | Input or toolchain error |
| 2 | Usage error |
| 3 | ABI check failed |
| 4 | `kubectl` failed |
| 5 | Pod already exists during `deploy` (pass `--replace`), or a firmware rollout is in progress during `firmware rollout` |
| 6 | The firmware rollout failed or did not finish within `--timeout` |
| 7 | A `checkpoint`, `copy`, or `move` failed or did not finish within `--timeout` |

## flash.sh

Build if needed and flash one board over serial from a checkout, see [Flashing](flashing-troubleshooting.md):

```
scripts/flash.sh [--chip <target>] [--env <pio env>] [--flash-mode <dio|qio>] [--dry-run] <serial port> [baud]
scripts/flash.sh --build <idf.py build directory> [--chip <target>] [--flash-mode <dio|qio>] [--dry-run] <serial port> [baud]
```

- Uses `<serial port>` or `KUBE32_SERIAL_PORT`, and defaults to `460800` baud.
- Locates `pio` on `PATH` or in `${PLATFORMIO_CORE_DIR:-~/.platformio}/penv/bin`. Runs `esptool` from the first of `$KUBE32_PYTHON`, PlatformIO's virtualenv and system `python3` whose esptool is new enough for the chip (`>=4.0` for `esp32`/`esp32s2`/`esp32s3`/`esp32c3`, `>=4.7` for `esp32c6`/`esp32h2`, `>=4.8` for `esp32c5`/`esp32c61`/`esp32p4`, `>=5.6` for `esp32s31`).
- Without `--build`, runs `pio run -e <env>` (default `<chip>`, or `--env atoms3r-cam`) if images are missing from `.pio/build/<env>/`, then writes the bootloader at the chip's ROM offset (`0x0`, `0x1000`, or `0x2000`), the partition table at `0x8000`, an erased `otadata` (when present), and the firmware into the first app slot.
- With `--build`, auto-detects the chip from `project_description.json` and flashes the `idf.py` build's `flash_args` parts and offsets. Refuses `partitions-kit.csv` builds (ESP-Mosaico) and directs you to `tools/kit_flash.py`.
- `--flash-mode dio|qio` overrides the SPI flash mode, and `--dry-run` prints the `esptool` command without flashing.
- Writes 256-byte paced blocks (`-u`) on CH340 bridges (`0x1a86`). CP210x (`0x10c4`) and FTDI (`0x0403`) bridges flash at full speed with `--after hard-reset`. Uses `KUBE32_FLASH_BEFORE` (default `default-reset`) and `KUBE32_FLASH_AFTER` (default `watchdog-reset` on an ESP32-S3's native USB and `hard-reset` on external bridges or other chips).

## tools/kit_flash.py

Flashes ESP-Mosaico (`partitions-kit.csv`) builds safely without touching the retained factory first 2 MiB (`bootloader`, `otadata`, `sysmeta`, `vibe_mode`, `coredump`). Dry-run by default; pass `--write` to flash (`--build`, `--port` or `--from-console`, `--slot ota_0|ota_1`, `--partitions`, `--esptool`). Requires `esptool >= 5.6`. See [ESP-Mosaico safe flashing](flashing-troubleshooting.md#esp-mosaico-safe-flashing).

## kube32 gateway

Listens on local TCP ports and relays each connection to a board as a stream over the USB console. See [HTTP over the console](flashing-troubleshooting.md#http-over-the-console). Streams run concurrently, so watches, `kubectl logs -f`, k9s, and Server-Sent Events run alongside other requests.

```
kube32 gateway [--port <serial port>] [--map <local>:<device>]...
```

In a checkout, `tools/kube32_serial_gateway.py` runs it from the source tree with `pyserial` installed.

- Without `--port`, the gateway reads `KUBE32_SERIAL_PORT`, or scans native USB-Serial/JTAG devices (`0x303a`), USB-UART bridges (CH340 `0x1a86`, CP210x `0x10c4`, FTDI `0x0403`), and any `usbmodem`/`ttyACM`/`ttyUSB` ports, selecting the control plane (or falling back to the first answering worker if no control plane answers).
- Default port mappings are `6443:6443` for the API server and `8080:80` for the ingress, on `127.0.0.1`.
- A worker forwards streams to the control plane over Wi-Fi or the [cluster link](architecture/cluster-link.md), and a standby voting board forwards API streams to the elected leader.
- The gateway opens the port without resetting the board.
- If a board specified with `--port` does not respond because it is still booting, the gateway retries every 3 seconds until it answers (printing a status note on the sixth try).
- The gateway prints device output to stdout and sends lines from stdin to the console, such as `K32_CMD:STATUS`.
- When the board restarts, the gateway ends open streams and holds new requests until the board answers again. When the port disappears, the gateway reopens it.
- The gateway forwards chunked request bodies to the board with a `Content-Length` header, and responds with `413` to requests of 60 KiB or more.

## tessera_loadtest.py

Runs concurrent HTTP clients against a Tessera ingress and prints `p50`, `p90`, `p99`, and `max` latency percentiles, throughput, and status errors per endpoint:

```
python3 tools/tessera_loadtest.py http://<control-plane-address> --clients 4 --seconds 60 [--no-keepalive]
```

## Embedding assets

`tools/embed_assets.py` compiles `images/*.wasm` into `EmbeddedImage` entries keyed by file stem, and `images/web/<bundle>/<path>[.gz]` into `EmbeddedAsset` entries for `StaticBundle` ingress backends and `k32_resp_asset`:

```
python3 tools/embed_assets.py --host-out build/generated
python3 tools/embed_assets.py --host-out build/generated --images echo,driver-chip-temp
```

- `--host-out <dir>` writes `<dir>/embedded_blobs.cpp`. PlatformIO, ESP-IDF and host builds each generate their own table under the build directory.
- `--images` accepts `all` (default), `none` or a comma-separated list of module names. For a firmware build, [set `KUBE32_EMBED_IMAGES`](firmware-updates.md#choose-the-modules-on-a-board).
- The legacy `--esp` option writes `src/embedded/embedded_blobs_esp.cpp` and `src/embedded/embedded_files.cmake` for manual use.
- Files ending in `.gz` are served at `/<path>` with `Content-Encoding: gzip`.
