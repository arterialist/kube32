# Hardware

Kube32's primary hardware-verified targets are **ESP32-S3** (8 MB flash) and **ESP32-S31** ([ESP32-S31-Function-CoreBoard-1](#esp32-s31-function-coreboard-1) and [ESP-Mosaico](#esp-mosaico)), alongside the Linux **M5Stack Cardputer Zero** (`--board cardputer-zero`). The firmware also supports the broader Espressif chip family and additional board profiles at clearly labeled **`emulated`** (emulator-tested, unverified on physical silicon) and **`experimental`** (compile- and unit-tested only) maturity tiers.

One firmware image per chip boots both cluster roles:

| Role | Verified reference board | PSRAM | Console |
| --- | --- | --- | --- |
| Control plane | Generic ESP32-S3 devkit | 2 MB, quad SPI | Native USB-Serial/JTAG, and UART0 on GPIO 43/44 |
| Worker | M5Stack Cardputer | None | Native USB-Serial/JTAG only. GPIO 43 drives the speaker |
| Control plane or worker | ESP32-S31 CoreBoard-1 / ESP-Mosaico | 16 MB, octal SPI | CoreBoard: USB-Serial/JTAG + CP2102N UART0; ESP-Mosaico: TinyUSB CDC-ACM (USB OTG) + UART0 |

A board with PSRAM defaults to the control plane. A board without PSRAM defaults to a worker. Override the role in NVS with `K32_CMD:ROLE:control-plane|worker|auto`.

## Hardware maturity and chip support matrix

Every chip target and board profile carries a `HardwareMaturity` level (`include/hal/chip_caps.hpp`, `src/hal/board.cpp`, `src/hal/linux/linux_board.cpp`). Effective node maturity is `max(chip_maturity, board_maturity)` (`verified` < `emulated` < `experimental`), so an experimental board profile running on a verified chip (such as `atoms3r-cam` or `feather-s3-tft` on `esp32s3`) reports `experimental`.

Maturity is surfaced in four places at runtime:

- **Node label**: `kube32.io/maturity` (`verified` | `emulated` | `experimental`) — usable in `kubectl get nodes -L kube32.io/maturity`, nodeSelectors, and `kube32 firmware rollout -l`.
- **Version endpoint**: `GET /version` includes `"maturity": "verified" | "emulated" | "experimental"`.
- **Serial console**: `K32_CMD:STATUS` prints `maturity=<tier>`, and `K32_CMD:BOARDS` lists every board profile compiled into the running chip's image.
- **Boot banner warning**: any node whose effective maturity is not `verified` logs an explicit warning at boot:
  - On boards: `[BOOT] <CHIP> (<board>) [EXPERIMENTAL: <emulated|experimental>, unverified on physical hardware]`
  - On Linux SBC presets: `[BOOT] <board> [EXPERIMENTAL: experimental, unverified on physical hardware]`

### Verified (Hardware-Tested)

| Target | Arch | SRAM / PSRAM | Default flash & partitions | Network backend | Bootloader offset | Min `esptool` | Emulation coverage |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `esp32s3` | `xtensa` (LX7 ×2, 240 MHz) | 512 KB SRAM + optional quad/octal PSRAM | 8 MB (`partitions.csv`, 2× 3.25 MiB OTA) | 2.4 GHz Wi-Fi (+ OpenETH in QEMU) | `0x0` | `>=4.0` | `esp-emu`, `qemu` |
| `esp32s31` | `riscv32` (×2, 320 MHz) | In-package octal PSRAM (16 MB) | 16 MB (`partitions-kit.csv` or `partitions-coreboard.csv`, 2× 5 MiB OTA) | Wi-Fi 6 | `0x2000` | `>=5.6` | `esp-emu` |

### Experimental — Emulated (`emulated`)

Compiled, booted, and smoke-tested in official Espressif emulators (`esp-emu` v1.6.0 and/or Espressif QEMU `esp-develop-9.2.2-20261109`), **not yet verified on physical silicon**. Flashing via `kube32 flash` requires `--experimental`.

| Target | Arch | SRAM / PSRAM | Default flash & partitions | Network backend | Bootloader offset | Min `esptool` | Emulation coverage | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `esp32` | `xtensa` (LX6 ×2) | 520 KB SRAM + optional PSRAM (WROVER) | 8 MB (`partitions.csv`, 2× 3.25 MiB OTA) | 2.4 GHz Wi-Fi or native RMII EMAC (`CONFIG_ETH_USE_ESP32_EMAC`) (+ OpenETH in QEMU) | `0x1000` | `>=4.0` | `esp-emu`, `qemu` | No internal temp sensor; no USB-Serial/JTAG; GPIO 34–39 input-only |
| `esp32c3` | `riscv32` (×1, 160 MHz) | 400 KB SRAM (no PSRAM) | 4 MB (`partitions-esp32c3.csv`, single `ota_0`, no OTA/blobs) | 2.4 GHz Wi-Fi (+ OpenETH in QEMU) | `0x0` | `>=4.0` | `esp-emu`, `qemu` | 56 KiB pod pool; 2 RMT TX / 2 RX |
| `esp32c5` | `riscv32` (×1) | 384 KB SRAM + optional PSRAM | 8 MB (`partitions.csv`, 2× 3.25 MiB OTA) | Dual-band Wi-Fi 6 (+ OpenETH in QEMU) | `0x2000` | `>=4.8` | `esp-emu`, `qemu` | 2 RMT TX / 2 RX |
| `esp32c6` | `riscv32` (×1 + LP) | 512 KB SRAM (no PSRAM) | 8 MB (`partitions.csv`, 2× 3.25 MiB OTA) | 2.4 GHz Wi-Fi 6 (+ OpenETH in QEMU) | `0x0` | `>=4.7` | `esp-emu`, `qemu` | 2 RMT TX / 2 RX |
| `esp32c61` | `riscv32` (×1) | 320 KB SRAM + optional PSRAM | 8 MB (`partitions.csv`, 2× 3.25 MiB OTA) | 2.4 GHz Wi-Fi 6 (+ OpenETH in QEMU) | `0x0` | `>=4.8` | `qemu` (OpenETH only) | No RMT peripheral (`!SOC_RMT_SUPPORTED`) |
| `esp32h2` | `riscv32` (×1) | 320 KB SRAM (no PSRAM) | 4 MB, 48 MHz (`partitions-esp32c3.csv`, single `ota_0`) | Serial console gateway (`NullNetworkManager`; no Wi-Fi/EMAC on silicon) / OpenETH in emulator | `0x0` | `>=4.7` | `esp-emu`, `qemu` | 2 RMT TX / 2 RX; no Wi-Fi radio on silicon |
| `esp32p4` | `riscv32` (×2, 360 MHz) | 768 KB SRAM + 32 MB hex PSRAM (200 MHz) | 16 MB (`partitions-esp32p4.csv`, 2× 5 MiB OTA + 4 MiB `blobs`) | Native RMII EMAC (`CONFIG_ETH_USE_ESP32_EMAC`, IP101GRI default) / OpenETH in QEMU (no Wi-Fi radio) | `0x2000` | `>=4.8` | `esp-emu`, `qemu` | `generic` reserves RMII EMAC pins for IP101GRI out of the box |

### Experimental — Compile-Verified (`experimental`)

Compile- and unit-tested only (no offline Espressif emulator exists for `esp32s2`). Flashing via `kube32 flash` requires `--experimental`.

| Target | Arch | SRAM / PSRAM | Default flash & partitions | Network backend | Bootloader offset | Min `esptool` | Emulation coverage | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `esp32s2` | `xtensa` (LX7 ×1) | 320 KB SRAM + optional PSRAM | 4 MB (`partitions-esp32c3.csv`, single `ota_0`) | 2.4 GHz Wi-Fi | `0x1000` | `>=4.0` | None (compile-only) | No USB-Serial/JTAG (has USB OTG); no I2S PDM RX; GPIO 46 input-only |

### Unsupported / Deferred

| Target / Board | Status | Technical reason |
| --- | --- | --- |
| `esp32c2` (ESP8684) | Unsupported | 272 KB SRAM (~256 KB usable) cannot hold Wi-Fi + mbedTLS + Wasm3 worker pool; lacks RMT, I2S, and USB-Serial/JTAG; no offline emulator exists. |
| `esp32h4` | Deferred | Preview-only ESP-IDF target with no Wi-Fi or Ethernet MAC on silicon. |
| LilyGO `t-display-s3` | Deferred | Uses an 8-bit i8080 parallel LCD bus and GPIO 15 power-latch that require physical hardware verification. |
| M5Stack `atoms3` / `atoms3r` | Deferred | Require an LP5562 I2C LED backlight controller and GC9107 panel init sequence not yet verified on physical hardware. |
| M5Stack `m5stack-core2` | Deferred | Requires an AXP192 I2C PMIC driver to sequence power rails before display/peripherals turn on; high risk of unpowered or misconfigured rails without physical testing. |
| M5Stack `cardputer-adv` | Deferred | Requires a TCA8418 I2C keyboard driver (`0x34`) and ES8311 BCLK-as-MCLK wiring verification on hardware. |

## Board profiles and labels

Run `K32_CMD:BOARDS` on any board's console to print the profiles compiled into its firmware, and select one with `K32_CMD:BOARD:<profile>` (`display` aliases `cardputer`, `kit` aliases `esp-mosaico`). `K32_CMD:BOARD:auto` (or `K32_CMD:BOARD:`) erases the NVS key so ESP32-S31 boards fall back to eFuse auto-detection (`esp-mosaico`) and `atoms3r-cam` builds default to `atoms3r-cam`, whereas `K32_CMD:BOARD:generic` stores `generic` in NVS and overrides auto-detection.

### Verified board profiles

| Profile | Chip | Labels | Allocatable peripherals | Default bus pins |
| --- | --- | --- | --- | --- |
| `generic` | `esp32s3` | `kube32.io/board: generic`, `kube32.io/maturity: verified` | 33 GPIO, 10 ADC, 2 I2C, 2 UART, 4 RMT TX / 4 RX, chip temperature | I2C0 on GPIO 8/9, UART1 on GPIO 17/18 |
| `cardputer` | `esp32s3` | `kube32.io/board: cardputer`, `kube32.io/maturity: verified` | 11 GPIO, 3 ADC, 1 I2C, 1 UART, 4 RMT TX / 4 RX, display, keyboard, speaker, mic, microSD, chip temp | I2C0 or UART1 on Grove port GPIO 2/1; RMT TX on GPIO 44 (IR LED) |
| `atoms3-lite` | `esp32s3` | `kube32.io/board: atoms3-lite`, `kube32.io/maturity: verified` | 9 GPIO, 6 ADC, 1 I2C, 1 UART, 3 RMT TX / 4 RX, RGB LED, chip temperature | I2C0 or UART1 on Grove port GPIO 2/1; RMT TX on GPIO 4 (IR LED) |
| `s31-coreboard` | `esp32s31` | `kube32.io/board: s31-coreboard`, `kube32.io/maturity: verified` | 22 GPIO + 1 input-only (GPIO 61), 8 ADC, 2 I2C, 2 UART, 3 RMT TX / 4 RX, speaker, mic, RGB LED, chip temp | I2C0 on GPIO 2/3, UART1 on GPIO 38/39 |
| `esp-mosaico` | `esp32s31` | `kube32.io/board: esp-mosaico`, `kube32.io/board-revision: v1.0\|v1.2`, `kube32.io/maturity: verified` | Fixed I2C0, 0 UART, 4 RMT TX (2 with Interact), GPIO 7 input-only, display, 5-point touch, speaker, mic, IMU, motor, Camera/Interaction modules | Fixed BSP I2C0 on GPIO 56/3 (`v1.2`) or GPIO 0/1 (`v1.0`) at 400 kHz |

### Experimental & emulated board profiles

All profiles below live in `src/hal/board.cpp` and carry `kube32.io/maturity: experimental` (or `emulated` for bare `generic` images on emulated chips). Pinouts follow official vendor schematics/BSPs and are compile- and unit-tested, but unverified on physical hardware:

| Profile | Chip | Maturity | On-board devices / network | Key pins & default buses |
| --- | --- | --- | --- | --- |
| `atoms3r-cam` | `esp32s3` | `experimental` | `hardware.kube32.io/qr-scanner` (`k32_qr_scan`), GC0308 camera + `quirc` QR decoder (variant `esp32s3-atoms3r-cam`, 8 MB Octal PSRAM) | Reachable GPIO 1, 2, 5–8, 38, 39, 41; Grove I2C0/UART1 GPIO 2/1; see [ATOMS3R-CAM](#atoms3r-cam) below |
| `esp32s3-devkitc` | `esp32s3` | `experimental` | `hardware.kube32.io/led` (WS2812 GPIO 38; 3 RMT TX left) | Inherits S3 defaults: I2C0 GPIO 8/9, UART1 GPIO 17/18 |
| `xiao-esp32s3` | `esp32s3` | `experimental` | Minimal header profile (active-low LED reserved on GPIO 21) | Reachable GPIO 1–9; I2C0 GPIO 5/6; UART1 pins via pod annotation |
| `feather-s3-tft` | `esp32s3` | `experimental` | `tft-display` (ST7789 240×135 SPI), `led` (NeoPixel GPIO 33; 3 RMT TX left) | LCD MOSI 35/MISO 37/SCLK 36/CS 42/DC 40/RST 41/BL 45/PWR 7; NeoPixel PWR 2; buttons D1/D2 input-only GPIO 1/14; STEMMA QT I2C0 3/4; UART1 39/38 |
| `esp32-s3-box-3` | `esp32s3` | `experimental` | `tft-display` (ST7789 320×240 SPI), `speaker`, `microphone` (ES8311) | LCD MOSI 6/SCLK 7/CS 5/DC 4/RST 48/BL 47; ES8311 I2C0 8/18 (`0x18` reserved), I2S MCLK 2/BCLK 17/WS 45/DOUT 15/DIN 16/PA 46/mute GPIO 1; touch INT 3 reserved; UART1 via annotation |
| `esp32-devkitc` | `esp32` | `experimental` | Minimal classic ESP32 devkit | I2C0 GPIO 21/22, UART1 GPIO 25/26 |
| `wt32-eth01` | `esp32` | `experimental` | Native RMII Ethernet (LAN8720A, PHY addr 1) | MDC 23, MDIO 18, PHY PWR 16, RMII EXT_IN CLK 0 (RMII pins 0, 16, 18, 19, 21–23, 25–27 reserved); I2C0 GPIO 32/33; UART1 via annotation |
| `olimex-esp32-poe` | `esp32` | `experimental` | Native RMII Ethernet (LAN8720A, PHY addr 0) | MDC 23, MDIO 18, PHY PWR 12, RMII CLK OUT 17 (RMII pins 12, 17–19, 21–23, 25–27 reserved); I2C0 GPIO 13/16; UART1 via annotation |
| `m5stickc-plus2` | `esp32` | `experimental` | `tft-display` (ST7789V2 240×135 SPI), IR TX | LCD MOSI 15/SCLK 13/CS 5/DC 14/RST 12/BL 27; power-hold GPIO 4 (held HIGH at boot) & buzzer GPIO 2 reserved; I2C0 21/22; UART1 32/33; RMT TX GPIO 19 |
| `esp32s2-devkitm` | `esp32s2` | `experimental` | `hardware.kube32.io/led` (WS2812 GPIO 18; 3 RMT TX left) | Inherits S2 defaults: I2C0 GPIO 8/9, UART1 GPIO 17/18 |
| `feather-s2` | `esp32s2` | `experimental` | `hardware.kube32.io/led` (NeoPixel GPIO 33; 3 RMT TX left) | NeoPixel PWR GPIO 21 & I2C PWR GPIO 7 held HIGH and reserved; STEMMA QT I2C0 GPIO 3/4; UART1 GPIO 39/38 |
| `esp32c3-devkitm` | `esp32c3` | `experimental` | `hardware.kube32.io/led` (WS2812 GPIO 2; 1 RMT TX left) | Inherits C3 defaults: I2C0 GPIO 4/5, UART1 GPIO 6/7 |
| `xiao-esp32c3` | `esp32c3` | `experimental` | Minimal XIAO C3 header profile | Reachable GPIO 2–10; I2C0 GPIO 6/7; UART1 via annotation |
| `esp32c5-devkitc` | `esp32c5` | `experimental` | `hardware.kube32.io/led` (WS2812 GPIO 27; 1 RMT TX left) | Inherits C5 defaults: I2C0 GPIO 4/5, UART1 GPIO 8/9 |
| `esp32c6-devkitc` | `esp32c6` | `experimental` | `hardware.kube32.io/led` (WS2812 GPIO 8; 1 RMT TX left) | Inherits C6 defaults: I2C0 GPIO 6/7, UART1 GPIO 10/11 |
| `xiao-esp32c6` | `esp32c6` | `experimental` | Minimal XIAO C6 header profile (LED reserved on GPIO 15) | Reachable GPIO 0–2, 18–23; I2C0 GPIO 22/23; UART1 via annotation |
| `waveshare-c6-lcd-1.47` | `esp32c6` | `experimental` | `tft-display` (ST7789 172×320 SPI), `led` (WS2812 GPIO 8; 1 RMT TX left), microSD slot | LCD MOSI 6/MISO 5/SCLK 7/CS 14/DC 15/RST 21/BL 22; shared SPI2 microSD CS 4; I2C0 2/3; UART1 10/11 |
| `esp32c61-devkitc` | `esp32c61` | `experimental` | Minimal C61 devkit (no RMT on chip) | I2C0 GPIO 4/5, UART1 GPIO 2/3 |
| `esp32p4-function-ev` | `esp32p4` | `experimental` | Native RMII Ethernet (IP101GRI, PHY addr 1), `speaker`, `microphone` (ES8311) | RMII MDC 31/MDIO 52/RST 51/REF_CLK 50/TX_EN 49/TXD0 34/TXD1 35/CRS_DV 28/RXD0 29/RXD1 30; ES8311 I2C0 7/8 (`0x18` reserved), I2S MCLK 13/BCLK 12/WS 10/DOUT 9/DIN 11/PA 53; UART1 via annotation |

Control plane nodes also carry the `node-role.kubernetes.io/control-plane` label, and worker nodes carry `node-role.kubernetes.io/worker`. Every node carries `kubernetes.io/arch` (`xtensa` on ESP32/ESP32-S2/ESP32-S3, `riscv32` on RISC-V chips), `kubernetes.io/os` (`freertos` on a board), `kube32.io/chip` (`esp32s3`, `esp32c6`, etc.), and `kube32.io/maturity` ([Node labels and system info](api-reference.md#node-labels-and-system-info)).

## Cardputer pins

| Function | GPIO |
| --- | --- |
| ST7789 LCD, 240x135, on SPI2 | MOSI 35, SCLK 36, CS 37, DC 34, RST 33, backlight 38 |
| NS4168 I2S speaker | BCLK 41, DATA 42, LRCK 43 |
| Key matrix | address lines 8, 9, 11; row inputs 13, 15, 3, 4, 5, 6, 7 |
| microSD on SPI3, 20 MHz | MOSI 14, MISO 39, SCK 40, CS 12 |

## AtomS3 Lite pins

The M5Stack AtomS3 Lite is an ESP32-S3 with 8 MB of flash and no PSRAM, so it joins as a worker. It has no screen and no microSD slot: node storage is the internal flash partition. The `atoms3-lite` profile drives the RGB LED and offers pods only the pins a user can reach, plus the button:

| Function | GPIO |
| --- | --- |
| Grove port (HY2.0-4P) | yellow 2, white 1 |
| Header | 5, 6, 7, 8, 38, 39 |
| Button, low when pressed | 41 (`button` driver: `pull: up`, `active: low`) |
| IR LED, the default RMT TX pin | 4 |
| WS2812C RGB LED, from the 3.3 V rail with no enable pin (`k32_led_set`) | 35 |

```sh
# on the Atom's console
K32_CMD:BOARD:atoms3-lite
```

## ATOMS3R-CAM

The M5Stack ATOMS3R-CAM (`atoms3r-cam`, maturity `experimental`) is an ESP32-S3-PICO-1-N8R8 board with 8 MB QIO flash, 8 MB Octal PSRAM, and a GC0308 camera. Because it requires Octal PSRAM and the GC0308 camera + `quirc` QR decoder (`CONFIG_KUBE32_BOARD_ATOMS3R_CAM=y`), it ships as a separate build variant (`env:atoms3r-cam` in `platformio.ini`, `sdkconfig.defaults.atoms3r-cam`, release variant `esp32s3-atoms3r-cam`, browser manifest `manifest-esp32s3-atoms3r-cam.json`) and defaults to the `atoms3r-cam` board profile at boot.

| Function | GPIO |
| --- | --- |
| Grove port (HY2.0-4P) | yellow 2, white 1 |
| Header | 5, 6, 7, 8, 38, 39 |
| Button, low when pressed | 41 |
| GC0308 camera power enable (active low) / IR fill LED | 18 / 47 |
| GC0308 DVP bus (XCLK, PCLK, VSYNC, HREF, SIOD, SIOC) | 21, 40, 10, 14, 12, 9 |
| GC0308 D0..D7 | 3, 42, 46, 48, 4, 17, 11, 13 |

At boot, `AtomS3RCamQr` captures 320×240 grayscale frames into Octal PSRAM and runs a `quirc` decode task (`k32_qr_decode`, 32 KiB PSRAM stack) with 1.5 s duplicate suppression. Nodes advertise `hardware.kube32.io/qr-scanner` (`QR_SCANNER` capability), which grants pods `k32_qr_scan(out, out_cap, timeout_ms)`. On the serial console, `K32_CMD:QR` pops the next decoded payload (`K32_QR len=... data=...`) and `K32_CMD:CAMSNAP` streams a base64-encoded JPEG snapshot (`K32_CAMSNAP_BEGIN len=...` ... `K32_CAMSNAP_END`).

```sh
# Build from source or flash the experimental variant
pio run -e atoms3r-cam
kube32 flash --chip esp32s3 --variant atoms3r-cam --experimental
```

## ESP32-S31-Function-CoreBoard-1

The Espressif ESP32-S31-Function-CoreBoard-1 carries an ESP32-S31-WROOM-3 module: a dual-core RISC-V ESP32-S31 at 320 MHz with Wi-Fi 6, 16 MB of quad SPI flash and 16 MB of octal PSRAM. Its node reports `kubernetes.io/arch: riscv32`, and with PSRAM it defaults to the control plane. When built with the `sdkconfig.coreboard` overlay, the console runs on both Type-C ports: USB Serial/JTAG, and the CP2102N USB-to-UART bridge on UART0. [ESP32-S31](#esp32-s31) shows how to build and flash the firmware. The `s31-coreboard` profile drives the on-board audio and LED and offers pods the header pins that nothing on the board uses:

| Function | GPIO |
| --- | --- |
| ES8311 codec, I2C control at address `0x18` | SDA 51, SCL 50 |
| ES8311 codec, I2S | MCLK 52, BCLK 53, LRCK 55, data to the codec 56, data from the codec 54 |
| NS4150B speaker amplifier, enable (high for on) | 57 |
| WS2812 RGB LED, through a level shifter (`k32_led_set`) | 60 |
| Boot button, low when pressed | 61, input only (`button` driver: `pull: up`, `active: low`) |
| Gigabit Ethernet PHY (RGMII, MDIO, reset, interrupt), reserved | 4 to 19 |
| USB-to-UART bridge (UART0), reserved | TX 58, RX 59 |
| Header J2 | 0 to 3, 20 to 25, 35, 38 to 40, 42 to 49 |
| Header J2, strapping pins (reserved by `KUBE32_RESERVED_GPIO_MASK`) | 36, 37 |

ADC1 channels 0 to 7 sample GPIO 42 to 49, all on the header. The ESP32-S31's ADC has one input range and returns 12-bit readings. GPIO 4, on the header, is also the Ethernet PHY's interrupt line, so the profile reserves it. The Ethernet port and the USB 2.0 host port are not supported yet: the node uses Wi-Fi, and the PHY's pins stay reserved.

```sh
# on the board's console (with sdkconfig.coreboard)
K32_CMD:BOARD:s31-coreboard
```

Measured on the board: 20.83 million wasm3 operations per second (`kube32.io/interp-mops`; 9.65 on an AtomS3 Lite), 15.19 MB of PSRAM free with the node running, and 8 ms to load and compile a 3.5 KB pod. The chip's temperature sensor reads whole degrees: chips of revision v0.0 carry no calibration for it in eFuse.

## ESP-Mosaico

The ESP-Mosaico (`esp-mosaico`, alias `kit`) is an ESP32-S31 board with 16 MB flash, octal PSRAM, a 480x480 AMOLED touchscreen, audio codec, motion sensors, vibration motor, and two expansion slots. When NVS has no `board` setting, ESP32-S31 firmware reads eFuse `USER_DATA` (`bsp_board_variant_get()`) at boot and selects `esp-mosaico` automatically, labeling the node with `kube32.io/board: esp-mosaico` and `kube32.io/board-revision: v1.0` or `v1.2`.

| Function | Pins / Address |
| --- | --- |
| CO5300 QSPI AMOLED, 480x480 RGB565, on SPI2 | CS 50, DATA0..3 36/51/35/9, TE 43; `v1.2` SCL 42 / RST 44 (`v1.0` SCL 44 / RST 42) |
| CST9220 5-point capacitive touch | I2C0 `0x5A`, INT GPIO 6 |
| ES8311 audio codec & PA | I2C0 `0x19`; I2S0 MCLK 54, BCLK 37, WS 49, DOUT 52, DIN 40, PA enable GPIO 45 |
| BMI270 IMU | I2C0 `0x69` (`kube32.io/imu: bmi270`, `hardware.kube32.io/imu`) |
| Dual BMM150 magnetometers | I2C0 `0x11`, `0x12` (`kube32.io/magnetometer: bmm150`) |
| BQ27220 battery fuel gauge | I2C0 `0x55` (`kube32.io/battery: bq27220`) |
| Vibration motor | GPIO 8, active-high MOSFET (`kube32.io/motor: true`, `hardware.kube32.io/motor`) |
| AI button / Boot button | GPIO 7 (`input_only_gpio_mask`, active-low) / GPIO 61 (`KUBE32_INPUT_GPIO_MASK`) |
| `VCC_3V3_CTRL` / SPI3 NAND flash (reserved) | GPIO 60 (active-low) / GPIO 20 to 25 |
| Board I2C0 (borrowed BSP bus, 400 kHz) | `v1.2`: SDA 56, SCL 3; `v1.0`: SDA 0, SCL 1 (`0x19`, `0x5A` reserved; `0x50`/`0x51` reserved on `v1.0`) |
| Subboard I2C1 (`v1.2`, module manager & SCCB) | SDA 0, SCL 1; slot EEPROMs `0x50` (left, GPIO 14) and `0x51` (right, GPIO 39) |

The node probes left and right expansion slots via EEPROM at boot (`K32_CMD:MODULES` prints slot state) and publishes `mosaico.kube32.io/slot-left` and `mosaico.kube32.io/slot-right` labels alongside `hardware.kube32.io/camera: "true"` and `hardware.kube32.io/interact: "true"`:

- **Left-slot Camera Module**: OV3640 (640x480 at 30 fps) or SC101IOT (1280x720 at 25 fps) persistent DVP YUV422 UYVY stream, hardware JPEG encoder, and PPA UYVY-to-RGB565 display preview. Reserves GPIOs 4, 12 to 19, 33, 34, 48, 53, 55 and SCCB addresses `0x30`, `0x3C`, `0x68`.
- **Right-slot Interaction Module**: 6x WS2812 RGB LEDs (firmware caps brightness to 48/255), AS312 PIR motion sensor, GL5506 LDR light sensor, 38 kHz NEC IR transmitter, and 2 buttons (GPIO or Touch mode). Consumes 2 RMT TX channels and reserves its mapped slot pins.

The default `sdkconfig.defaults.esp32s31` disables USB-Serial/JTAG (GPIO 33 and 34 are used by the Camera module's D2 and flash pins) and runs the console over TinyUSB CDC-ACM on the USB OTG port (`CONFIG_KUBE32_CONSOLE_USB_OTG=y`) plus UART0 (GPIO 58/59). Flash ESP-Mosaico builds with [`tools/kit_flash.py`](flashing-troubleshooting.md#esp-mosaico-safe-flashing), never `scripts/flash.sh` or `esptool erase-flash`.

## Memory budget

The firmware reserves contiguous pod memory at boot before Wi-Fi initializes:

| Board type | Boot reservation | Pod allocation |
| --- | --- | --- |
| With PSRAM (`>= 8 MiB`, e.g., ESP32-S31) | One 4,100 KiB (`4 MiB + 4 KiB`) PSRAM block, 64 KiB shared interpreter stack in PSRAM | Serves a large linear memory of at least half the block from its start, and every other pod allocation from its end down. When the block is full, pods take PSRAM above the system reserve, never internal RAM. Ticks and events run on two pod workers, one per core; **both** workers allocate their own 68 KiB stack from the block (136 KiB total when both fit), leaving the 64 KiB shared stack free for HTTP `k32_handle` and kubelet calls without mutex contention |
| With PSRAM (`< 8 MiB`, e.g., 2 MB ESP32-S3) | One 1,284 KiB PSRAM block, 64 KiB shared interpreter stack in PSRAM | Same allocation policy and dual 68 KiB worker stacks (up to 136 KiB from the block; Core 1 falls back to an 8 KiB stack + shared stack if the pool lacks room). Allocatable memory and largest linear memory exclude the reserved worker stack bytes |
| Without PSRAM | 80 KiB internal RAM pool block (`56 KiB` when free internal SRAM is under 260 KiB, such as ESP32-C3), separate 28 KiB shared interpreter stack, 24 KiB system heap reserve, 1 KiB log ring per pod | Serves all pod allocations from the pool block first, falling back to the general heap when full. The kubelet admits a pod only when its estimated footprint fits in the pool block. Serializes all pod calls on the 28 KiB stack (`app_main` pods require PSRAM). The kubelet refuses API responses over 16 KB |

Without PSRAM, network buffers come from internal RAM. The Wi-Fi station uses a 576-byte MTU, ~650 bytes per frame, with 12 dynamic RX and 12 dynamic TX buffers. Each socket holds up to 4 unread and 2 out-of-order segments. The pod HTTP server queues one connection, keeps two idle, and returns 503 when free internal heap is under 10 KB.

A pod's module loads only into pieces of the pool block left free by earlier pods. When a module fails to load twice for memory, the kubelet stops pods with a smaller memory limit once so the module loads first, then restarts them; a pod never stops for a smaller one.

Check free internal RAM and PSRAM on the serial console with `K32_CMD:STATUS`.

## Node and pod memory figures

| Figure | Board with PSRAM | Board without PSRAM |
| --- | --- | --- |
| `capacity` `memory` | Internal heap plus PSRAM | Internal heap |
| `capacity` `esp32.io/psram` | PSRAM | not reported |
| `allocatable` `memory` | The pool block plus the PSRAM that was free above the system-reserved PSRAM when the kubelet first reported | The pool block |
| `allocatable` `esp32.io/psram` | Same as `allocatable` `memory` | not reported |
| `kube32.io/memory-free` annotation | Free part of the pool block plus PSRAM above the system-reserved PSRAM | Free part of the pool block |
| `kube32.io/system-reserved` annotation | The system-reserved PSRAM | The system reserve of internal RAM |
| `kube32.io/heap-free` annotation | Free internal RAM | Free internal RAM |
| `kube32.io/psram-free` annotation | Free PSRAM | not reported |

The system-reserved PSRAM is what the node keeps for its own allocations and never offers to pods: the object store, the JSON of list and watch responses, the controllers' working sets, the console relay, camera/JPEG buffers, and firmware staging. `capacity` less `allocatable` covers it, as `system-reserved` and `kube-reserved` do in Kubernetes. On 2 MiB PSRAM boards, a control plane keeps 192 KiB and a worker keeps 64 KiB; on `>= 8 MiB` PSRAM boards (ESP32-S31), a control plane keeps 2 MiB and a worker keeps 1 MiB. `K32_CMD:SYSRESERVE:<size>` sets another figure from the next boot on (`16Ki` to `8Mi`), and `kube32-sim --system-reserved` sets it for the modelled heap. `K32_CMD:PODCORES:<1|2>` sets the number of [pod workers](architecture/wasm-runtime.md#pod-workers) from the next boot on (2 by default on a board with PSRAM).

The 192 KiB default on a 2 MiB control board leaves room for overlapping API requests and controller passes. A [list snapshot](architecture/radix-store.md#versions-and-watches) shares the stored bytes of each revision. A slow reader can keep older revisions alive as the cluster changes. Use `limit` and `continue` to bound the number of objects retained per page. Parsed JSON fields hold a single value at a time. A controller that runs short of memory can skip a pass and retry. The API can return a `503` Status when a request cannot allocate.

To measure working memory, build the host test `test_api_memory` and run it directly. It routes allocations through a model of internal RAM and PSRAM, exercises fragmented heaps, and reports peaks for scheduling, admission, watches and inline Wasm uploads. For example, one macOS run measured 85,672 bytes for the unpaged 64-Pod list and 1,832 bytes for its first single-Pod page. The 64 KiB inline Pod upload used one 8 KiB PSRAM buffer. Host allocator and pointer sizes affect these figures. Use the board's `[MEM]` lines under your workload before adjusting its reserve.

A control plane also sets PSRAM aside at boot for its large allocations: 64 KiB on 2 MiB boards, or 256 KiB on `>= 8 MiB` PSRAM boards. Its heap holds thousands of small objects that live for minutes (stored objects, buffers, task stacks), and once they are spread over PSRAM the free memory lies in pieces of a few KiB, while a list, a copy of a large object or a controller's working set needs one block of 4 to 60 KiB. Allocations over 4 KiB go to the region first and to the heap when it has no room. Only large blocks share the region, and most of them live for one request or one pass, so it stays in large pieces. The API server's workers allocate their request scratch at start, so a request whose objects are under 4 KiB needs no larger block. Allocatable `memory` leaves the region out. The `[MEM]` console lines report the largest free PSRAM block and, for the region, its free bytes, its largest free block and the allocations it had no room for.

On PSRAM boards, control-plane HTTP, kubelet, pod-server, and ingress tasks are pinned to Core 0 at priority 4 so pod workers (priority 5 on Core 1 and Core 0) are not starved of CPU, while fast I/O pumps (`k32_ipc_disp`, `k32_sse`, `k32_relay`, `k32_cdc`) run on Core 0 at priority 6, `k32_storage` at priority 10, and `k32_console` at priority 11. On ESP32-S31, `sdkconfig.defaults.esp32s31` also configures Wi-Fi and lwIP to prefer PSRAM buffers (`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y`).

Allocatable figures stay the same while pods start and stop. The scheduler subtracts what bound pods request, and the kubelet admits each pod against what is free now. The kubelet writes the annotations with each heartbeat, in bytes. `MemoryPressure` compares free internal RAM with 24 KiB.

```bash
kubectl get node <node> -o jsonpath='{.status.allocatable.memory} {.metadata.annotations.kube32\.io/memory-free}'
```

`kubectl top pod` reports every byte that a pod's runtime holds: wasm3's structures, compiled code, value stack and linear memory as allocated, allocator headers included, the module's bytes when the image is not embedded, and the stack of its thread when it runs `app_main`. The runtime charges each allocation to the pod it is made for and credits it back when it is freed, on whichever thread frees it. An allocation in the pool block keeps its owner in the chunk header that it has anyway. An allocation in the general heap or PSRAM carries an 8-byte header. `kubectl top node` reports internal RAM and PSRAM in use, less the pool block's free part, on the base of `capacity` `memory`.

## Partition table

Layout in `partitions.csv` for 8 MB flash:

| Name | Offset | Size | Use |
| --- | --- | --- | --- |
| `nvs` | `0x9000` | 32 KB | Node configuration, Wi-Fi, role, board profile, name, API address, token, TLS credentials |
| `otadata` | `0x11000` | 8 KB | Selects the active boot slot and tracks the confirmation state of an updated image |
| `phy_init` | `0x13000` | 4 KB | Radio calibration |
| `ota_0` | `0x20000` | 3.25 MB | App slot |
| `ota_1` | `0x360000` | 3.25 MB | App slot: a [firmware update](firmware-updates.md) writes to the inactive slot |
| `journal` | `0x6A0000` | 1 MB | Raw object store journal (`data`, subtype `0x40`), used when no microSD card is mounted |
| `storage` | `0x7A0000` | 384 KB | FAT filesystem with wear levelling at `/data`, used when no microSD card is mounted |

On 16 MB ESP32-S31 boards:

- **`partitions-kit.csv` (ESP-Mosaico, default in `sdkconfig.defaults.esp32s31`)**: preserves the factory first 2 MiB untouched (`otadata` `0x9000`, `phy_init` `0xb000`, `sysmeta` `0xc000` 80 KB, `vibe_mode` `0x20000` 1.75 MB, `coredump` `0x1e0000` 128 KB) and places kube32 partitions starting at `0x200000`: `nvs` (64 KB at `0x200000`), `ota_0` (5 MB at `0x210000`), `ota_1` (5 MB at `0x710000`), `journal` (1 MB at `0xc10000`), and `storage` (2.94 MB at `0xd10000`).
- **`partitions-coreboard.csv` / `partitions-esp32s31.csv` (`sdkconfig.coreboard`)**: mirrors `partitions.csv` on 16 MB flash with 5 MB app slots: `ota_0` at `0x20000`, `ota_1` at `0x520000`, `journal` (1 MB) at `0xA20000`, and `storage` (4.88 MB, `0x4E0000`) at `0xB20000`. The ESP32-S31's bootloader starts at `0x2000`.

## Other targets

All 9 ESP-IDF 6.1.1 targets (`esp32`, `esp32s2`, `esp32s3`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`) build with `idf.py -DIDF_TARGET=<target>` as described in [CONTRIBUTING.md](https://github.com/arterialist/kube32/blob/main/CONTRIBUTING.md#firmware). None of the `emulated` or `experimental` targets have been tested on physical silicon yet:

- **Emulated chips (`esp32`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`)** boot and pass smoke tests in official Espressif emulators (`esp-emu` v1.6.0 and/or Espressif QEMU `esp-develop-9.2.2-20261109`). See [Multi-chip emulation](https://github.com/arterialist/kube32/blob/main/CONTRIBUTING.md#multi-chip-emulation).
- **ESP32-P4** (`sdkconfig.defaults.esp32p4`) has no Wi-Fi radio; its `generic` and `esp32p4-function-ev` profiles use the native RMII EMAC backend (`CONFIG_ETH_USE_ESP32_EMAC`, IP101GRI defaults) on physical hardware and in `esp-emu`, or OpenETH in QEMU.
- **ESP32-H2** has no Wi-Fi or Ethernet MAC on silicon; it boots headless over the serial console gateway (`NullNetworkManager`) or over OpenETH in emulation.
- **ESP32-S2** has no offline Espressif emulator and is compile-verified (`experimental`) only.
- **Two-board QEMU cluster**: the ESP32-S3 control plane (`sdkconfig.defaults.qemu.esp32s3`, software SHA/AES during TLS) and ESP32-C3 worker (`sdkconfig.defaults.qemu`, `-nic user,model=open_eth`) run a full integration test suite in Espressif QEMU. Physical builds retain hardware crypto acceleration. [Reproduce the firmware test with Docker](https://github.com/arterialist/kube32/blob/main/CONTRIBUTING.md#two-board-cluster-in-espressif-qemu).

### ESP32-S31

No ESP-IDF release supports the ESP32-S31 yet. The firmware builds with ESP-IDF master at commit `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe`, the commit CI builds with. `sdkconfig.defaults.esp32s31` sets 16 MB of quad SPI flash at 80 MHz (QIO), octal PSRAM at 200 MHz, the cores at 320 MHz, USB OTG CDC-ACM console, and `partitions-kit.csv` for ESP-Mosaico:

```sh
# in an ESP-IDF clone
git fetch --depth 1 origin 7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe
git checkout FETCH_HEAD
git submodule update --init --recursive --depth 1
./install.sh esp32s31
. ./export.sh

# ESP-Mosaico (uses partitions-kit.csv; scripts/flash.sh refuses partitions-kit.csv builds)
idf.py -B build-esp32s31 -DIDF_TARGET=esp32s31 -DSDKCONFIG=build-esp32s31/sdkconfig build
tools/kit_flash.py --build build-esp32s31 --from-console <serial port> --write

# ESP32-S31-Function-CoreBoard-1 (overlay sdkconfig.coreboard for partitions-coreboard.csv + USB-Serial/JTAG)
idf.py -B build-coreboard -DIDF_TARGET=esp32s31 -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32s31;sdkconfig.coreboard" -DSDKCONFIG=build-coreboard/sdkconfig build
scripts/flash.sh --build build-coreboard <serial port>
```

Flashing the ESP32-S31 takes esptool 5.6 or later, which ESP-IDF at that commit installs; PlatformIO's esptool 5.4 cannot flash it. `tools/kit_flash.py` is dry-run by default (pass `--write` to flash) and never touches the retained first 2 MiB of factory flash except the partition table at `0x8000`. `scripts/flash.sh --build` flashes `partitions-coreboard.csv` builds using `flash_args` from the build directory. The browser installer's default verified manifest (`manifest.json`) targets ESP32-S3; ESP32-S31 images are built from source (or flashed with `kube32 flash --chip esp32s31 --variant coreboard` when packaged).

## Linux boards

On a Linux single-board computer, `kube32-sim` runs a node that gives pods the board's own devices through the same pod API as a Cardputer. `--board` names a preset (`src/hal/linux/linux_board.cpp`), and [flags](cli-reference.md#linux-boards) describe any other board or override individual preset paths (`none` disables a device). A device that does not open gets one log line, and the Node does not advertise it.

| Preset (`--board`) | Maturity | Configured paths | Notes |
| --- | --- | --- | --- |
| `cardputer-zero` | `verified` | `/dev/fb_lcd`, `/dev/input/cardputer-zero-internal` (`cardputer-zero` keymap), backlight, `/dev/i2c-1`, `thermal_zone0`, ALSA audio, IR RX/TX, `APPLaunch.service` | Tested on physical M5Stack Cardputer Zero (Raspberry Pi CM0) |
| `raspberry-pi` | `experimental` | I2C0 `/dev/i2c-1`, `thermal_zone0` | Raspberry Pi 3 / 4 / 5 / Zero 2 W; add `--fb`, `--keyboard-dev`, or `--audio-card` if attached |
| `orange-pi` | `experimental` | I2C0 `/dev/i2c-0`, I2C1 `/dev/i2c-1`, `thermal_zone0` | Allwinner / Rockchip Debian/Armbian SBCs |
| `luckfox-pico` | `experimental` | I2C0 `/dev/i2c-3`, `thermal_zone0` | Luckfox Pico RV1103 / RV1106 Linux SBC |
| `linux-generic` | `experimental` | I2C0 `/dev/i2c-1`, `thermal_zone0` | Generic headless Linux SBC |

Experimental presets label the node `kube32.io/maturity: experimental`, report `"maturity": "experimental"` in `GET /version`, and log `[BOOT] <board> [EXPERIMENTAL: experimental, unverified on physical hardware]` at startup.

| Pods use | The node reaches |
| --- | --- |
| `hardware.kube32.io/tft-display`: `k32_display_*` | The framebuffer, mapped, at 16 bits a pixel (RGB565) or 32 bits (XRGB8888 and the other channel layouts the driver reports). `k32_display_info` answers the panel's size, and every call clips to it. Text uses the Cardputer's 6x8 font. |
| `hardware.kube32.io/keyboard`: `k32_key_read` | The evdev keyboard, grabbed so that key presses reach only the pods. A press returns the code a Cardputer returns: ASCII, `\n` for Enter, `\b` for Backspace and Delete, `\t` for Tab, `27` for Esc, and `U`, `D`, `L`, `R` for the arrows. Shift and Caps Lock work as on a US keyboard. A held key returns its code once, and function and media keys return none. |
| `esp32.io/i2c-bus-<n>`, `kube32.io/i2c-device`, discovery | `/dev/i2c-N` with `I2C_RDWR`. The kernel sets the bus's pins and speed, so a claim takes no pins, and a `kube32.io/i2c-bus-<n>` annotation is refused. An address whose `/sys/bus/i2c/devices/<N>-00<hh>/driver` exists belongs to a kernel driver: a pod that holds the bus finds no device there (`K32_ERR_NODEV`), a device grant that names it is refused, and discovery skips it. |
| `hardware.kube32.io/chip-temp`: `esp32_chip_temp_read` | The thermal zone's `temp`, the SoC's temperature. |
| `hardware.kube32.io/speaker`, `microphone`: `k32_tone`, `k32_audio_play`, `k32_mic_read` | The sound card's PCM devices in `/dev/snd`, with the Cardputer's semantics ([Speaker and microphone on a Linux board](peripherals.md#speaker-and-microphone-on-a-linux-board)). |
| `esp32.io/rmt-tx`, `esp32.io/rmt-rx`: `esp32_rmt_send`, `esp32_rmt_receive` | The infrared transmitter and receiver, LIRC devices in `/dev`: one channel of each, claimed without a pin ([Infrared on a Linux board](peripherals.md#infrared-on-a-linux-board)). |

The node offers no GPIO, ADC or UART, and no RMT channel on a pin, because the kernel owns the SoC's pins. Its Node has no `kube32.io/simulator` label, so the Device controller places drivers on its buses as on a board's. The board's devices are one node's. A `worker` process is that node. A `standalone` process is the cluster's control plane, and its own kubelet (`--kubelet-name`) is that node. A standalone process on a Linux board runs no in-process workers unless `--workers` names some, and those would share the devices. A `control-plane` process runs no kubelet and leaves the devices alone.

The node keeps the panel and the keyboard from its start and shows the ready screen, the node's address and the cluster's app URL, until a pod draws. On a board with a screen owner (`--screen-owner`, a launcher's systemd user unit), they stay with the launcher until a pod draws or reads a key. The node then stops the launcher, clears the panel and grabs the keyboard. Stopping the launcher also frees what else it holds: on the Cardputer Zero, the audio server keeps the speaker busy while the launcher runs and closes it 5 seconds after the launcher stops, so the first sound after the hand-off waits up to that long. Once no pod holds the display, keyboard or speaker grant, the node lets go of them within a second and starts the launcher again.

### Cardputer Zero

The M5Stack Cardputer Zero (Raspberry Pi CM0, 320x170 ST7789 panel, TCA8418 keyboard, Debian) runs a node with `--board cardputer-zero`:

| Device | Path |
| --- | --- |
| Panel, 320x170 RGB565 | `/dev/fb_lcd`, the board's udev name for the ST7789 framebuffer |
| Keyboard | `/dev/input/cardputer-zero-internal`, keymap `cardputer-zero` |
| Backlight | `/sys/class/backlight/backlight`, turned on when the node takes the panel and finds it off |
| Pod I2C bus 0 | `/dev/i2c-1`. The board's own parts on it belong to kernel drivers: codec `0x10`, RTC `0x32`, keyboard `0x34`, IO expander `0x4f`, fuel gauge `0x55` and IMU `0x68` |
| Chip temperature | `/sys/class/thermal/thermal_zone0` |
| IR receiver | `/sys/devices/platform/ir-receiver@d`, the `gpio-ir` receiver on BCM 13. The node opens the LIRC device the kernel lists below it, because the `lircN` numbers follow the drivers' probe order |
| IR LED | `/sys/devices/platform/gpio-ir-transmitter@c`, the `gpio-ir-tx` transmitter on BCM 12, which sets the carrier and the duty cycle |
| Screen owner | `APPLaunch.service`, the board's launcher |

The keyboard's Sym layer sends key codes that the board's console keymap turns into symbols, and the `cardputer-zero` keymap returns those symbols: Sym+Q is `~`, Sym+1 is `!`. Fn+F, Fn+Z, Fn+X and Fn+C are the up, left, down and right arrows.

A pod that draws for the Cardputer's 240x135 screen without asking `k32_display_info` draws in the panel's top left corner, on black.

Install the node as a systemd user unit. Copy a `linux-arm64` `kube32-sim` (a [release](releases.md) archive, or `docker build --platform linux/arm64 --target sim-binary --output type=local,dest=dist .` on another machine) to the board, then on the board:

```sh
mkdir -p ~/.local/bin ~/.config/kube32 ~/.config/systemd/user
cp kube32-sim ~/.local/bin/
cp packaging/cardputer-zero/kube32-node.service ~/.config/systemd/user/
cat > ~/.config/kube32/node.env <<'EOF'
KUBE32_ARGS=--role worker --join http://<control plane address>:6443 --node-name cardputer-zero
EOF
systemctl --user daemon-reload
systemctl --user enable --now kube32-node
journalctl --user -u kube32-node -f
```

`KUBE32_ARGS` holds the role and the cluster, split into arguments at spaces. For the cluster's control plane with a node of its own, use `KUBE32_ARGS=--role standalone --kubelet-name cardputer-zero --node-ip auto --enable-flash`. The unit adds `--board cardputer-zero` and the data directory, `~/.local/share/kube32`.

The unit starts with the user's systemd instance, which the board's image starts at boot (`loginctl enable-linger`). When the node stops, the unit starts the launcher again in case the pods had the screen.

## Console over USB OTG

On a board whose USB port is wired to the USB OTG peripheral rather than USB-Serial/JTAG, the node's console runs as a CDC-ACM port. On ESP32-S3, build with `CONFIG_KUBE32_CONSOLE_USB_OTG` (`sdkconfig.defaults.usb-otg`: `idf.py -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.usb-otg"`), where it is off by default. On ESP32-S31 (`sdkconfig.defaults.esp32s31`), `CONFIG_KUBE32_CONSOLE_USB_OTG=y` is enabled by default for ESP-Mosaico. `K32_CMD:*` lines, the log stream and `tools/kube32_serial_gateway.py` run over it without a USB-serial adapter.

- The port is TinyUSB CDC-ACM (Espressif VID 303A, product string `Kube32 Console`), full speed on the ESP32-S3 and high speed where the chip's controller is. It has no reset wiring: DTR and RTS only tell the node a host opened the port, so `esptool --before default-reset` cannot reach it.
- Boot and panic output stays on UART0. Output after `app_main` starts also goes to a 4 KiB ring (`CONFIG_KUBE32_CONSOLE_USB_OTG_RING_BYTES`). The first host to open the port gets it, oldest first, after a line saying how many bytes were lost when the ring overflowed. The second-stage bootloader's lines, output printed before `app_main`, and panic dumps go to UART0 only.
- Nothing waits for a host: output with nobody reading stays in the ring, the oldest whole lines dropping first; a slow host loses new log lines, but frames (the gateway's data) wait up to their timeout and are never split.
- `K32_CMD:BOOTLOADER` detaches from USB and resets into the ROM's download mode. Run esptool on the ROM's own port with `--before no-reset`: on the ESP32-S3 that is the USB-Serial/JTAG port, and on the ESP32-S31 it comes back on the same Type-C port as USB ID `303a:0020`.
- On chips where OTG and USB-Serial/JTAG share a PHY (ESP32-S3), a boot after a crash stays on USB-Serial/JTAG and `CONFIG_KUBE32_CONSOLE_USB_OTG_GUARD_SECONDS` reverts to USB-Serial/JTAG if no OTG line arrives. On dedicated High-Speed UTMI PHY chips (`SOC_USB_UTMI_PHY_NUM`, ESP32-S31), OTG always starts even after a crash, the guard timer is disabled, and `usb_shutdown` stops UTMI DMA cleanly before restart.
- The port takes 7 KB of internal RAM statically and 7 to 8 KB when it starts (measured on an ESP32-S3: tasks, the ring and TinyUSB's buffers), which is tight on a board without PSRAM.

## Configuration notes

Settings in `platformio.ini`, `sdkconfig.defaults`, and target overrides:

- On ESP32-S3, target CPU clock is 240 MHz and flash runs at 80 MHz (`scripts/flash.sh` writes `dio` mode; `platformio.ini` sets `board_build.flash_mode = qio` while `sdkconfig.esp32s3` defaults to `dio`).
- PSRAM on ESP32-S3 is configured for 80 MHz quad SPI via `CONFIG_SPIRAM_MODE_QUAD=y` and `CONFIG_SPIRAM_IGNORE_NOTFOUND=y` in `sdkconfig.defaults.esp32s3` so the same image boots on boards without PSRAM.
- The ESP32-S31 image (`sdkconfig.defaults.esp32s31`) runs its cores at 320 MHz, the most the chip and module support, with 16 MB of flash in QIO mode at 80 MHz and octal PSRAM at 200 MHz (`CONFIG_SPIRAM_MODE_OCT=y`).
- On macOS, `kube32-sim --board macos` (or `--mac-audio`) enables a CoreAudio speaker backend and advertises `hardware.kube32.io/speaker` ([Tools](cli-reference.md)).

## Limitations

- ESP32-S3 boards with octal PSRAM require `CONFIG_SPIRAM_MODE_OCT=y` in `sdkconfig.defaults.esp32s3` (`sdkconfig.defaults.esp32s31` already sets it for ESP32-S31).
- Pods cannot claim strapping, USB, flash/PSRAM, or board profile peripheral pins. See [Capability firewall](architecture/capability-firewall.md#board-profiles-and-reserved-pins).
