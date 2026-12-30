# Flashing and the serial console

## Flashing

The [browser installer](flash.md) installs a release without a build or any tools (offering verified `ESP32-S3` by default plus opt-in experimental/emulated targets and variants).

`kube32 flash` writes the firmware of a release to one board:

```sh
kube32 flash [--chip <target>] [--variant <name>] [--experimental] [--port <serial port>] [--version X.Y.Z]
kube32 flash --list-chips
```

- `--list-chips` prints every supported Espressif chip (`esp32s3`, `esp32s31`, `esp32`, `esp32s2`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`) and build variant (`atoms3r-cam`, `coreboard`), along with its bootloader offset, default flash size, emulation backend, minimum `esptool` version, and maturity tier (`verified`, `emulated`, `experimental`).
- `--chip <target>` defaults to `esp32s3` (verified). Targets or variants marked `emulated` or `experimental` are unverified on physical hardware and require explicit `--experimental` opt-in, for example `kube32 flash --chip esp32c6 --experimental` or `kube32 flash --chip esp32s3 --variant atoms3r-cam --experimental`.
- Downloads the firmware parts of the installed `kube32`'s GitHub release, or of `--version`: the bootloader, partition table, `otadata` (when present) and application listed in `kube32-firmware-<id>-<version>-flash.json` (`<id>` is `<chip>` or `<chip>-<variant>`). Checks each file against its `.sha256` file and the SHA-256 in the list, verifies the installed `esptool` version meets the chip's requirement, and keeps downloads in the cache directory ([Install](install.md#releases-and-versions)).
- Uses `--port`, else `KUBE32_SERIAL_PORT`, else the one connected port matching a known ESP32 USB vendor ID: `0x303a` (Espressif native USB-Serial/JTAG or USB OTG CDC-ACM), `0x1a86` (WCH CH340/CH341/CH9102), `0x10c4` (Silicon Labs CP210x), or `0x0403` (FTDI FT232/FT2232). With several boards connected, pass `--port`.
- Writes each part at its offset with esptool at 921600 baud, and again at 460800 baud when that fails. `--baud` sets one rate. Writes 256-byte paced blocks (`-u`) on CH340 bridges; CP210x and FTDI bridges flash at full speed with `--after hard-reset`, while ESP32-S3 native USB resets via `--after watchdog-reset`. Reads `KUBE32_FLASH_BEFORE` and `KUBE32_FLASH_AFTER`.
- The parts leave NVS alone, so the board keeps its stored settings: Wi-Fi, node name and cluster. `--erase-settings` writes the release's merged image from `0x0` instead, which erases them.
- `--file <image>` writes a local merged image from `0x0` instead of a release (verifying the `0xe9` bootloader magic at the chip's bootloader offset and partition table magic at `0x8000`), which also erases the stored settings.
- Prints the console commands that set the board up, and offers to open `kube32 console`.

### Per-chip bootloader offsets and `esptool` requirements

| Chip(s) | Bootloader offset | Partition table | Default flash size / freq | Min `esptool` | Maturity |
| --- | --- | --- | --- | --- | --- |
| `esp32s3` | `0x0` | `0x8000` | 8 MB / 80 MHz | `>=4.0` | `verified` (`atoms3r-cam` variant: `experimental`) |
| `esp32s31` | `0x2000` | `0x8000` | 16 MB / 80 MHz | `>=5.6` | `verified` |
| `esp32` | `0x1000` | `0x8000` | 8 MB / 80 MHz | `>=4.0` | `emulated` |
| `esp32c3` | `0x0` | `0x8000` | 4 MB / 80 MHz | `>=4.0` | `emulated` |
| `esp32c5` | `0x2000` | `0x8000` | 8 MB / 80 MHz | `>=4.8` | `emulated` |
| `esp32c6` | `0x0` | `0x8000` | 8 MB / 80 MHz | `>=4.7` | `emulated` |
| `esp32c61` | `0x0` | `0x8000` | 8 MB / 80 MHz | `>=4.8` | `emulated` |
| `esp32h2` | `0x0` | `0x8000` | 4 MB / 48 MHz | `>=4.7` | `emulated` |
| `esp32p4` | `0x2000` | `0x8000` | 16 MB / 80 MHz | `>=4.8` | `emulated` |
| `esp32s2` | `0x1000` | `0x8000` | 4 MB / 80 MHz | `>=4.0` | `experimental` |

### Flashing a build from source

Build once, then flash one board at a time:

```sh
# Standard ESP32-S3 build (verified)
pio run -e esp32s3
bash scripts/flash.sh <serial port> 921600

# M5Stack ATOMS3R-CAM variant (experimental: 8 MB Octal PSRAM + GC0308 QR scanner)
pio run -e atoms3r-cam
bash scripts/flash.sh --env atoms3r-cam <serial port> 921600
```

`scripts/flash.sh [--chip <target>] [--env <pio env>] [--flash-mode <dio|qio>] [--dry-run] <serial port> [baud]` defaults to `esp32s3` and `460800` baud and reads `KUBE32_SERIAL_PORT` when you omit the port argument. The script locates `pio` on `PATH`, then in `$PLATFORMIO_CORE_DIR/penv/bin` or `~/.platformio/penv/bin`. It runs `esptool` from `$KUBE32_PYTHON`, PlatformIO's virtualenv, or system `python3`, selecting the first environment whose `esptool` satisfies the chip's minimum version. `scripts/flash.sh --build <directory> <serial port>` flashes an `idf.py` build instead (any of the 10 targets, including an `sdkconfig.coreboard` `esp32s31` build), auto-detecting the chip from `project_description.json` and taking offsets and flash mode from `flash_args`. `scripts/flash.sh` refuses `partitions-kit.csv` builds (the default for `sdkconfig.defaults.esp32s31` / ESP-Mosaico): use `tools/kit_flash.py` below.

- Writes `bootloader.bin` at the chip's ROM offset (`0x0`, `0x1000`, or `0x2000`), `partitions.bin` at `0x8000`, an erased `otadata` (when present in the partition table), and `firmware.bin` into the first app slot (`0x20000`). The board boots the flashed image while leaving NVS and the object store journal untouched. Runs `pio run -e <env>` if binaries are missing.
- Writes 256-byte blocks (`-u`) with a 1.5 ms pause on CH340 USB-UART bridges (`0x1a86`). CP210x (`0x10c4`), FTDI (`0x0403`), and native USB-Serial/JTAG (`0x303a`) ports use `esptool` full-speed defaults.
- Resets ESP32-S3 native USB boards through the RTC watchdog with `--after watchdog-reset`, and resets external USB-UART bridges (CH340, CP210x, FTDI) and other chips with `--after hard-reset`.
- Reads `KUBE32_FLASH_BEFORE` for `--before`, defaulting to `default-reset`, and `KUBE32_FLASH_AFTER` for `--after`.

To enter ROM download mode from the serial console when USB auto-reset fails, send `K32_CMD:BOOTLOADER`, then flash with `KUBE32_FLASH_BEFORE=no-reset`.

#### ESP-Mosaico safe flashing

ESP-Mosaico builds use `partitions-kit.csv`, which preserves the factory first 2 MiB of flash (`otadata`, `phy_init`, `sysmeta`, `vibe_mode`, `coredump`). Never run `esptool erase-flash` on an ESP-Mosaico board, as that destroys factory `sysmeta` calibration and device identity at `0xc000–0x20000`. Flash with `tools/kit_flash.py` (requires `esptool >= 5.6`; prints a dry run unless `--write` is passed):

```sh
# From a running kube32 node (sends K32_CMD:BOOTLOADER and waits for ROM USB ID 303a:0020):
tools/kit_flash.py --build build-esp32s31 --from-console <cdc-port> --write

# Or when already in ROM download mode (power off, hold Boot, press Power):
tools/kit_flash.py --build build-esp32s31 --port <rom-port> --write
```

Optional flags: `--partitions <csv>` (default `partitions-kit.csv`), `--slot <ota_0|ota_1>` (default `ota_0`), and `--esptool <path>` (or `KUBE32_ESPTOOL`). `kit_flash.py` only writes the partition table (`0x8000`) and the target app slot above `0x200000`.

Each node checks at boot that its interpreter computes 64-bit integer values right: a global, loads from memory, locals and arguments over a call, and a host call's result. The boot log prints `[KUBELET] interpreter check: ok`, and the Node annotation `kube32.io/interp-check` holds `ok` or `failed: <step>`. Check it after flashing a build made with another toolchain or other compiler flags:

```
kubectl get node <node> -o jsonpath='{.metadata.annotations.kube32\.io/interp-check}'
```

Flash a board running the single-app partition table once with a current build to move it to the A/B layout; see [Firmware updates](firmware-updates.md#moving-a-board-to-this-layout). After that, update boards through the cluster with `kube32 firmware push` and `kube32 firmware rollout`.

### Quad I/O flash

The firmware builds for dual I/O (`dio`) flash reads, which every ESP32-S3 module supports. Many flash chips also read in quad I/O (`qio`), which doubles the bandwidth from flash to the cache: blobs read in place and code that runs from flash get faster. To build for it, set the mode in `sdkconfig.esp32s3` before `pio run`:

```
# CONFIG_ESPTOOLPY_FLASHMODE_DIO is not set
CONFIG_ESPTOOLPY_FLASHMODE_QIO=y
CONFIG_ESPTOOLPY_FLASHMODE="qio"
```

or pick *Serial flasher config > Flash SPI mode > QIO* in `pio run -e esp32s3 -t menuconfig`. The second-stage bootloader sets the chip's quad enable bit and switches to quad reads, so the image header stays `dio` and `scripts/flash.sh` writes the image as usual.

A chip reads in QIO only if ESP-IDF knows how to set its quad enable bit. `esptool.py --port <serial port> flash_id` prints the chip's manufacturer and device IDs. These chips run kube32 in QIO, with the read speed of a mapped blob as `K32_CMD:BLOBREAD` reports it:

| Board | Flash chip | `dio` | `qio` |
| --- | --- | ---: | ---: |
| M5Stack Cardputer | GigaDevice | 3.9 MB/s | 7.0 MB/s |
| ESP32-S3 devkit, 8 MB | Puya, manufacturer `0x85`, device `0x2017` | 13 MB/s | 21 MB/s |

ESP-IDF drives the Puya chip as a generic chip, whose quad enable method works for it. A board whose chip does not boot a `qio` image takes the `dio` build again through download mode.

## Serial console

`kube32 console [--port <serial port>]` opens a board's console without resetting the board. It prints what the board writes and sends each line typed.

The firmware listens for newline-terminated commands up to 512 characters on USB serial at 115200 baud. Generic and `s31-coreboard` boards listen on both native USB-Serial/JTAG and UART0, answering on the port that received the command. The Cardputer profile listens on USB only. ESP-Mosaico (`sdkconfig.defaults.esp32s31`) disables USB-Serial/JTAG and listens on TinyUSB CDC-ACM (USB OTG) and UART0.

After any reset other than power-on (such as a reboot, a panic, or a firmware update), the board disconnects from the USB bus for 100 ms before starting its console. This causes the host to re-enumerate the port, and programs holding the port, including `kube32 gateway`, reopen it. The board blocks on whichever console port received the last bytes and only polls the other port, so a request streaming in over USB loses no bytes while UART0 is idle.

Opening the USB port on a Cardputer or the CH340 port on a devkit resets the board. Wait for the boot log to finish before sending commands.

### Board profile

Profile commands write to the `k32` NVS namespace, return `K32_OK ..., rebooting`, and reboot the board:

| Command | Effect |
| --- | --- |
| `K32_CMD:WIFI:<ssid>:<password>` | Join a 2.4 GHz network as a station. The station picks the strongest access point with that name and roams to one at least 10 dB stronger when signal drops below -70 dBm. The SSID cannot contain `:`. `K32_CMD:WIFI:` erases credentials. |
| `K32_CMD:API:<host>` | Set a worker's home control plane address, default `192.168.4.1`. `auto` or an empty value (`K32_CMD:API:`) erases it, clears the followed address, and forgets the control plane the worker knows (note: a trailing `:` is required; plain `K32_CMD:API` is ignored). A worker whose API server has not answered for 30 seconds dials its home address again, or the address its control plane announces in HELLO frames, once a kube32 API server answers there. It stores an address it follows beside the home address and restarts, and comes back to the home address when that answers again ([Following the network](cli-reference.md#following-the-network)). |
| `K32_CMD:AP:off` | Disable the `Kube32-Cluster` access point on the control plane. `on` erases the setting. |
| `K32_CMD:LOCAL:on` | Force standalone board hotspot mode, ignoring saved uplink Wi-Fi credentials, `AP:off`, and worker API overrides. `off` restores normal network selection. |
| `K32_CMD:LINK:<config>` | Configure the encrypted [cluster link](architecture/cluster-link.md), such as `now:6` or `worker,udp,<voters>` on dynamic workers and `<id>,<voters>,<transport>,<voter-endpoints>` on voting control planes. `off` disables the link. |
| `K32_CMD:LINKKEY:<hex>` | Store the 64-character hex AES-256 transport key for the cluster link without rebooting. `off` erases the key. |
| `K32_CMD:VOTEKEY:<hex>` | Store the separate 64-character hex AES-256 voter consensus key on redundant control planes without rebooting. `off` erases the key. |
| `K32_CMD:APPASS:<password>` | Set the `Kube32-Cluster` access point password (8 to 63 printable characters) on the control plane and on each worker that joins the access point. An empty value erases the password, and the control plane generates a replacement on its next boot. |
| `K32_CMD:APPASS` | Print the stored access point password as `K32_APPASS <password>`. |
| `K32_CMD:BOARDS` | Print `K32_BOARDS <profiles...>` listing every board profile valid for the running chip target (for example `generic cardputer atoms3-lite atoms3r-cam esp32s3-devkitc xiao-esp32s3 feather-s3-tft esp32-s3-box-3` on `esp32s3`). |
| `K32_CMD:BOARD:<profile>` | Set the board profile (run `K32_CMD:BOARDS` to list valid names for the running chip; `display` aliases `cardputer`, `kit` aliases `esp-mosaico`, `generic` stores `"generic"` in NVS and overrides auto-detection). Unknown names return `K32_ERR unknown board for <target>; valid: ...`. `auto` or an empty value (`K32_CMD:BOARD:`) erases the setting and restores auto-detection (`esp-mosaico` on ESP32-S31 eFuse, `atoms3r-cam` on ATOMS3R-CAM builds). |
| `K32_CMD:ROLE:control-plane` / `worker` | Override the PSRAM-based role. `auto` erases it. |
| `K32_CMD:NAME:<name>` | Set the node name to a DNS-1123 label, up to 63 characters of `a-z`, `0-9`, and `-`. `auto` erases it and falls back to `esp32-<mac>`. |
| `K32_CMD:TOKEN:<token>` | Set the API server or kubelet bearer token. Prefer `kube32 console --admin-token-file` on the control board and [`kube32 worker enroll`](cluster-access.md#enroll-a-worker) on workers. `off` clears the local credential. Revoke the server record separately. |
| `K32_CMD:REBOOT` | Reboot without changing settings. |
| `K32_CMD:BOOTLOADER` | Reboot into ROM download mode for flashing with `KUBE32_FLASH_BEFORE=no-reset`. |
| `K32_CMD:SYSRESERVE:<size>` | Set the PSRAM that the node keeps back for the system, from `16Ki` to `8Mi` (for example `256Ki` or `2Mi`), from the next boot on and reboot. `auto` returns to the default: 192 KiB (control plane) / 64 KiB (worker) on `< 8 MiB` PSRAM boards, or 2 MiB / 1 MiB on `>= 8 MiB` PSRAM boards. See [hardware spec](hardware-spec.md#node-and-pod-memory-figures). |
| `K32_CMD:PODCORES:<1\|2>` | Set the number of pod worker threads/cores from the next boot on (`2` by default on boards with PSRAM). |
| `K32_CMD:SDKHZ:<khz>` | Set the microSD card's SPI clock from the next boot on and reboot. `0` returns to the 20 MHz default. See [storage](storage.md#microsd-hardware-and-mount). |

### Diagnostics

| Command | Output |
| --- | --- |
| `K32_CMD:STATUS` | `K32_STATUS node=... role=... mac=... free_heap=... min_free_heap=... largest_block=... pod_pool_free=... free_psram=... uptime_ms=... pods=... storage=... auth=... tls=... board=... chip=... arch=... maturity=... total_psram=... worker_auth=... api_ca_pem_sha256=... api_tls=...`. `maturity` is `verified`, `emulated`, or `experimental`. `worker_auth=scoped` means the board has a per-Node credential. The digest covers the stored public PEM bytes. |
| `K32_CMD:STORE` | `K32_STORE journal=... keys=... live_bytes=... capacity_bytes=... sectors=.../... pending=... records=... bytes=... moved=... via_ram=... unchanged=... errors=... refused_full=... refused_no_space=... refused_io=... refused_oom=... last_error=... revision=...` on the control plane, or `K32_STORE journal=none`. `refused_*` count journal appends refused by cause and `last_error` names the last cause (`none`, `full`, `too-large`, `no-space`, `io`, `out-of-memory`, `unreadable`). |
| `K32_CMD:CERT` | The API server's self-signed TLS certificate in PEM format as `K32_CERT <line>` lines followed by `K32_OK cert`. |
| `K32_CMD:APICA:<length>` | Worker only. Send the header with a newline and immediately send exactly 1–4095 PEM bytes. Saves API trust and reboots. Use [`kube32 console --api-ca`](cluster-access.md#worker-https) to handle framing. `APICA:off` clears trust after the token has been removed. |
| `K32_CMD:FIRMWARE` | `K32_FIRMWARE version=... sha256=... slot=... state=Confirmed\|Verifying update_slot=... staged=... staged_sha256=... staged_version=...`: reports the running image and, on the control plane, the staged image. See [Firmware updates](firmware-updates.md). |
| `K32_CMD:SCAN` | Up to 20 `K32_AP ssid="..." rssi=... ch=... auth=...` lines for 2.4 GHz networks. |
| `K32_CMD:TASKS` | One `K32_TASK` line per FreeRTOS task with state, priority, core, free stack high-water mark, and run time. |
| `K32_CMD:TASKBT:<task name prefix>` | First 48 words of a blocked task's saved stack for `addr2line`. Exact name matches take precedence over prefix matches. |
| `K32_CMD:BTALL` | Every task's backtrace for `addr2line` (Xtensa targets only; returns an error on RISC-V chips). |
| `K32_CMD:THROW` | The housekeeping loop raises `std::bad_alloc` on its next pass and logs `[CLUSTER] housekeeping pass skipped: std::bad_alloc`; the node keeps running. |
| `K32_CMD:HEAP` | `K32_HEAP used\|free <=<size> <blocks> <bytes>` lines: internal heap blocks grouped by size. |
| `K32_CMD:HEAPMIN:start` / `K32_CMD:HEAPMIN` | `start` begins tracking the internal heap's lowest free size; `K32_CMD:HEAPMIN` prints `K32_OK heapmin <bytes>, internal free <bytes>, largest <bytes>` for the time since and stops. The `[MEM]` lines' minimum counts from boot. |
| `K32_CMD:HEAPWATCH:on` / `dump` / `live` / `off` | Firmware built with `CONFIG_HEAP_USE_HOOKS` only, where the watch is armed at boot once Wi-Fi is up: `on` arms it again after `off`: it records every internal allocation with the task that made it; `dump` prints `K32_HEAPWATCH` lines with each task's bytes at the moment the recorded bytes peaked and now; `live` also prints a `K32_HEAPWATCH_LIVE <address> <bytes> <task>` line for every recorded allocation still held; `off` dumps and stops. |
| `K32_CMD:POOL` | `K32_POOL <offset> <size> used\|free` lines list the chunks of the pod pool block's small heap in address order. |
| `K32_CMD:BENCH:<kernel>:<n>:<runs>` | `K32_BENCH kernel=<kernel> n=<n> runs=<runs> us_min=<µs> us_total=<µs> sum=<checksum>`: runs a benchmark kernel natively: `fib`, `crc32`, `sieve`, `sort`, `mandel` or `json` (see [Benchmarks](benchmarks.md)). `K32_CMD:BENCH:hostcall:<calls>` times that many `esp_timer_get_time()` calls. |
| `K32_CMD:WIFISTATS` | The Wi-Fi driver's buffer and RX/TX counters in its own log format: per buffer type its maximum, how many are allocated, totals and failures. Type 1 holds data frames being sent and type 7 data frames received. A type whose allocated count stays at its maximum has stopped the driver. |
| `K32_CMD:IPC` | A `K32_IPC` line with the channel transport's counters and settings, and one `K32_IPC_PEER` line per peer. See [Channel topics between nodes](networking.md#channel-topics-between-nodes). `K32_CMD:IPCGAP:<us>`, `K32_CMD:IPCRXQ:<frames>` and `K32_CMD:IPCROUTE:<auto\|udp\|espnow>` change its settings until the next reboot. |
| `K32_CMD:TCP` | One `K32_TCP` line per lwIP TCP connection with its state, local port, peer, and bytes unsent, unacknowledged, unread by the application, or out of order. |
| `K32_CMD:ACCESSLOG:on` / `off` | Log HTTP requests on the API server and ingress. |
| `K32_CMD:SD` | microSD mount state, capacity, and files under `/sd/kube32`. See [storage](storage.md). |
| `K32_CMD:BLOBS` | `K32_BLOBS medium=... location=... available=... capacity=... free=...` per blob store and `K32_BLOB` lines for its blobs. See [Blobs](storage.md#blobs). |
| `K32_CMD:BLOBREAD:<name>[:<chunk>]` | `K32_BLOBREAD <name> <medium> mapped\|read chunk=... bytes=... us=... kB_per_s=... sum=...`: reads a blob natively from start to end, through its mapping or in file reads of `<chunk>` bytes (512 to 16384, default 4096), and prints the throughput and a sum of its 32-bit words. |
| `K32_CMD:MIC[:<ms>]` | Records the microphone for 100 to 10000 ms (`500` ms when `<ms>` is omitted) and prints `K32_MIC window=... mean=... rms=... peak=...` for every 250 ms. See [Peripherals](peripherals.md#speaker-and-microphone). |
| `K32_CMD:MICGAIN:<n>` | The microphone's digital gain factor, 1 to 64 (`16` by default on Cardputer; `1` on ES8311 boards such as `s31-coreboard` and `esp-mosaico`), until the next boot. |
| `K32_CMD:KEY:<text>` | Queue keystrokes `\n`, `\b`, `\t`, and characters. |
| `K32_CMD:KEYPOP` | Pop one key from the queue. |
| `K32_CMD:TONE:<count>` | Play 1 to 200 short tones. |
| `K32_CMD:DISPLAY` | Draw a 4-bar RGBW test pattern (`K32_OK display <W>x<H>`). |
| `K32_CMD:TOUCH` | Read up to 5 touch points (`K32_TOUCH id=... x=... y=... p=...`, plus `raw=... max=...` on ESP32-S31). |
| `K32_CMD:LED:<index\|all>:<rrggbb>` | Set addressable RGB LED(s) to hex `rrggbb`. |
| `K32_CMD:MOTOR:<pct>[:<ms>]` | Pulse the vibration motor (`pct` 0..100, `ms` default 200, max 2000). |
| `K32_CMD:SENSORS` | (ESP32-S31 / ESP-Mosaico) Print board variant, AI/boot buttons, BMI270 IMU, dual BMM150 magnetometers, and BQ27220 battery status. |
| `K32_CMD:MODULES` | Print left/right ESP-Mosaico slot EEPROM and attached module status. |
| `K32_CMD:INTERACT` | Read Interaction Module buttons, PIR, LDR, LED count, and button mode. |
| `K32_CMD:CAMERA` | Print Camera Module presence, sensor name, resolution, and V4L2 FOURCC. |
| `K32_CMD:QR` | (`atoms3r-cam`) Wait up to 1000 ms for a decoded QR code from the GC0308 + `quirc` scanner and print `K32_QR len=<n> data=<payload>` or `K32_QR status=<code>` (`K32_ERR qr=-19` on boards without a QR scanner). |
| `K32_CMD:CAMSNAP` | (`atoms3r-cam`) Encode the latest 320×240 grayscale frame as JPEG (quality 75) and stream it as base64 between `K32_CAMSNAP_BEGIN len=<bytes>` and `K32_CAMSNAP_END` (`K32_ERR camsnap=<code>` on error). |

### HTTP over the console

`kube32 gateway` carries HTTP over the console in streams (`include/app/console_relay.hpp`). Host lines end with `\n` only. Board frames start with the byte `0x1e` and the board writes each frame as a single unit. Log output can surround a frame, but it never splits one. CRCs use CRC-32 (zlib) in hexadecimal.

| From | Frame | Effect |
| --- | --- | --- |
| Host | `K32_RESET` | Ends every stream. The board answers `K32_READY <streams> <role>`. |
| Host | `K32_OPEN <id> <port> <length> <crc32>\n<request>` | Opens stream `<id>` and sends an HTTP request under 64 KiB with `Connection: close` to `<port>` on the control plane. A worker forwards the request over Wi-Fi or the cluster link, and a standby voter forwards port 6443 to the elected leader. |
| Board | `K32_DATA <id> <length> <crc32>\n<bytes>` | Carries the next bytes of the response. |
| Board | `K32_END <id> <0\|1>` | Ends the response: `0` when complete, `1` when cut short. |
| Host | `K32_CLOSE <id>` | Indicates that the client closed the connection. The board closes its connection. |
| Board | `K32_ERR crc <id>` | Indicates a request CRC mismatch. The host resends the request. |

A board with PSRAM runs up to 10 streams at once. A board without PSRAM runs up to 2. The board answers `503` when the host opens a stream beyond the limit. If the server sends nothing on a stream for 5 minutes, the board ends the stream with `K32_END <id> 1`.

`K32_HTTP <port> <length> [<crc32>]\n<request>` sends a single request. The board returns `K32_RESP <length>\n<raw response>` when the response finishes, or `K32_ERR crc` on a CRC mismatch. The board caps responses at 256 KiB.

Opening a native USB-Serial/JTAG or CH340 port with RTS high and DTR low resets the board. Clear RTS before DTR, as `kube32 gateway` does.

### Improv Wi-Fi

The console also speaks the [Improv Wi-Fi serial protocol](https://www.improv-wifi.com/serial/), which the [browser installer](flash.md) uses. A packet starts a line with `IMPROV`. The board answers:

| Request | Answer |
| --- | --- |
| Current state | `Provisioned` with the API server URL when the station holds an address on the network the board has credentials for, `Ready` otherwise |
| Device information | `kube32`, the firmware version, the chip name (`ESP32-S3`, `ESP32-S31`, etc.), and the node name |
| Wi-Fi networks | One result per network name in range |
| Wi-Fi settings | Joins the network next to the cluster access point for up to 20 seconds. On success it answers `Provisioned` with `http://<ip>:6443` on a control plane (no URL on a worker), stores the credentials as `K32_CMD:WIFI` does, and reboots 3 seconds later. Otherwise it answers `Unable to connect` and returns to its previous network. |

## Troubleshooting

| Symptom | Resolution |
| --- | --- |
| `esptool` reports "No serial data received" or the native USB console stops answering | Unplug and replug the board, or switch to the devkit's second USB port, the UART0 CH340 bridge, for console commands and flashing. Avoid repeated port open and close cycles with DTR/RTS toggling. |
| Board stays in download mode after flashing | Press the reset button or flash with `scripts/flash.sh`. |
| Garbled console output on the CH340 port | Set the baud rate to 115200 or use the native USB port. |
| Worker never registers | Check `[WORKER] kubelet -> http://<host>:6443` in the boot log and set the control plane address with `K32_CMD:API:<host>`. |
| `[NET] station not connected: reason 201` | No access point with the stored name is in range. Reason 15 or 204 is a wrong password. Store other credentials with `K32_CMD:WIFI:<ssid>:<password>`. |
| Control plane logs `http://192.168.4.1:6443` while joined to a station network | Disable the softAP with `K32_CMD:AP:off`. |
| Worker logs `[NET] no password for the cluster access point` | Read the password on the control plane with `K32_CMD:APPASS` and set it on the worker with `K32_CMD:APPASS:<password>`. |
| Keypad events do not reach the control plane across different access points | Verify the worker node object has an `InternalIP` for UDP transport. |
| Android Chrome cannot reach the board on LAN | Enable the Local network permission for Chrome on Android 17. |
| Cardputer flash is corrupted after flashing | Reflash without pressing G0. |
| Boot log shows `updates go to nowhere (no second app slot)` | The board uses the single-app partition table. Flash it once with `scripts/flash.sh`. |
| A board comes back on its other firmware after a rollout | The updated image reset or did not report Ready before confirming itself. Run `kubectl describe node <node>` to read the reason in the `FirmwareUpdate` condition; see [Rollback](firmware-updates.md#rollback). |
