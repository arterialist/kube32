# Capability firewall

The capability firewall in `src/hal/capability_firewall.cpp` controls which host functions and peripherals a pod may use.

At admission, the firewall converts the pod manifest into a grant, claims requested pins, channels, and buses, and installs ESP-IDF bus drivers. If a pin or bus is reserved or owned by another pod, admission fails with `CapabilityAdmissionFailed`. When you remove the pod, the firewall removes its bus drivers and releases its claims.

On every call, guarded host functions check the calling pod's grant. An ungranted call returns `K32_ERR_PERM`, which is `-1`, and logs `[FIREWALL] denied <pod>: ...`.

## Resource grants

The firewall reads `resources.requests`, or `resources.limits` if `requests` is absent. Every `esp32.io/` key also accepts the `esp.io/` prefix. Use one spelling per claim. A pin, channel or numbered bus takes one whole unit. Zero requests no grant. When a requests map exists, an ESP peripheral limit must have a matching request for the same amount. A memory or PSRAM limit can stand alone.

The [scheduler](scheduler.md#peripheral-reservations) checks claims before binding. The firewall holds the physical pad of each ADC1 channel while the grant is active. Reading the ADC grants no digital access. A Pod that also needs digital input on that pad must request it explicitly.

| Resource | `securityContext.capabilities.add` | Grants |
| --- | --- | --- |
| `hardware.kube32.io/ipc: "1"` | `CHANNEL_IPC`, `IPC` | `k32_event_emit`, `k32_publish`, `kube32_channel_open` (resource or annotation `kube32.io/ipc` also grants `CHANNEL_IPC`) |
| None | `SERVICE_CALL` | `k32_http_call` |
| `hardware.kube32.io/tft-display: "1"` | `DISPLAY`, `TFT_DISPLAY` | `k32_display_text`, `k32_display_rect`, `k32_display_bar`, `k32_display_blit`, `k32_display_blit_pal`, `k32_display_info` |
| `hardware.kube32.io/touch: "1"` | `TOUCH` | `k32_touch_read` |
| `hardware.kube32.io/keyboard: "1"` | `KEYBOARD` | `k32_key_read` |
| `hardware.kube32.io/speaker: "1"` | `SPEAKER`, `AUDIO` | `k32_tone`, `k32_audio_play` |
| `hardware.kube32.io/microphone: "1"` | `MICROPHONE`, `MIC` | `k32_mic_read` |
| `hardware.kube32.io/led: "1"` | `LED` | `k32_led_set` |
| `hardware.kube32.io/camera: "1"` | `CAMERA` | `k32_camera_info`, `k32_camera_capture_jpeg`, `k32_camera_capture_tensor`, `k32_camera_preview` (`preview` also needs `DISPLAY`) |
| `hardware.kube32.io/interact: "1"` | `INTERACT` | `k32_interact_read`, `k32_interact_led_set`, `k32_interact_ir_send_nec` |
| `hardware.kube32.io/imu: "1"` | `IMU` | On-board IMU capability |
| `hardware.kube32.io/motor: "1"` | `MOTOR` | On-board vibration motor capability |
| `hardware.kube32.io/sd: "1"` plus volume claim | `SD`, `SD_CARD` | `k32_fs_*` in the pod directory, see [storage](../storage.md) |
| `hardware.kube32.io/chip-temp: "1"` | `CHIP_TEMP` | `esp32_chip_temp_read` |
| `esp32.io/gpio-<N>`, `esp32.io/gpio-input-<N>` | None | Pin N read/write, or input-only read on allowed boot/input pins |
| `esp32.io/gpio: "<count>"` | None | Free pins, lowest numbers first |
| `esp32.io/adc1-channel-<0..9>` or `esp32.io/adc: "<count>"` | None | ADC1 channels |
| `esp32.io/i2c-bus-<0\|1>` or `esp32.io/i2c: "<count>"` | None | I2C buses, `esp32_i2c_read` and `esp32_i2c_write` |
| `esp32.io/uart-<1\|2>` or `esp32.io/uart: "<count>"` | None | UART ports, `esp32_uart_read` and `esp32_uart_write` |
| `esp32.io/rmt-tx: "1"`, `esp32.io/rmt-rx: "1"` | None | One RMT (infrared) channel per direction, `esp32_rmt_send` and `esp32_rmt_receive` |

A volume declared with `persistentVolumeClaim` grants `k32_fs_*` on the node storage root without `hardware.kube32.io/sd`. Adding `hardware.kube32.io/sd: "1"`, `SD`, or a `kube32.io/sd` volume requires a mounted microSD card. Unrecognized capability names in `securityContext.capabilities.add` are ignored.

A [mounted PVC](../storage.md#bind-a-claim-to-a-board) requires a scheduler binding. The firewall checks its UID, medium, byte limit and access mode and holds a `ReadWriteOncePod` grant until the previous writer stops. Either a read-only source or a read-only mount denies mutation. The runtime accounts for file growth across Pods sharing a claim.

## Hardware-following pods

A pod with the annotations `kube32.io/migration: Auto` and `kube32.io/placement: hardware` lists every on-board device of its life ([Hardware-following pods](../migration.md#hardware-following-pods)). On each node, its grant holds the devices it lists that the node has: the board profile's on-board devices (`BoardProfile::onboard_devices`) and, where the board reads it, the chip's temperature. Admission does not fail for a listed device the node lacks; a call to it returns `K32_ERR_PERM` and logs a violation, as any ungranted call does. The record keeps the devices the spec lists (`PodSecurityRecord::listed_devices`), which `k32_need` checks a step's list against: a device outside them is `K32_ERR_PERM`. Pins, buses, channels, I2C device grants and volumes are claimed as for any pod.

The on-board devices hold no per-pod state in the firewall: a grant is a bit of the pod's record. When the kubelet stops a pod that moved away, `unregister_pod` drops the record and the node's devices are free for other pods.

## Buses and pin annotations

Claiming an I2C bus or UART port claims its two GPIO pins and installs the ESP-IDF `i2c_master` or `uart_driver_install` driver while the pod runs. Calling `esp32_i2c_write` with length `0` probes an address, returning `0` on ACK or `-19` when no device answers.

Set pins and speeds in `metadata.annotations`, or omit the annotation to use the board profile defaults:

* `kube32.io/i2c-bus-<0|1>: "sda=<pin>,scl=<pin>[,hz=<1000..1000000>]"` with a default of `100000` Hz
* `kube32.io/uart-<1|2>: "tx=<pin>,rx=<pin>[,baud=<300..5000000>]"` with a default of `115200` baud

Buses without board defaults require an annotation. See `examples/i2cscan.yaml` and `apps/i2cscan`.

RMT channels take their pin the same way, from `kube32.io/rmt-tx: "pin=<n>[,carrier=<Hz>][,duty=<percent>]"` and `kube32.io/rmt-rx: "pin=<n>[,active=low|high][,idle_us=<n>]"` or the board default (the IR LED for TX: GPIO 44 on the `cardputer` profile, GPIO 4 on `atoms3-lite`; no other defaults). The firewall admits at most four channels of each direction, less the TX channels the board keeps for its own devices (`BoardProfile::rmt_tx_board_channels`: one on `atoms3-lite` and `s31-coreboard`, for their RGB LED), and the driver is created while the pod runs. See [peripherals](../peripherals.md#infrared-rmt), `examples/irremote.yaml`, and `apps/irremote`.

## Board profiles and reserved pins

The ESP32-S3 provides GPIO 0 to 21 and 26 to 48. `KUBE32_RESERVED_GPIO_MASK` in `include/hal/chip_caps.hpp` reserves pins 0, 19, 20, 26 to 32, 43, and 44 on every board for boot strapping, native USB, SPI flash, quad PSRAM, and UART0. The ESP32-S31 provides GPIO 0 to 61 except 29 and 41, and its mask reserves SPI flash pins 26 to 28 and 30 to 32, native USB 33 and 34, strapping pins 36, 37, 60 and 61, and UART0 58 and 59. `KUBE32_INPUT_GPIO_MASK` lets pods claim specific reserved pins as inputs (`esp32.io/gpio-input-<n>`): GPIO `0` on ESP32-S3, GPIO `61` on ESP32-S31 (strapping pins `36` and `37` are not permitted), GPIO `9` on ESP32-C3, and GPIO `35` on ESP32-P4. Board profiles can also add pins in `BoardProfile::input_only_gpio_mask` (such as GPIO `7`, the AI button, on `esp-mosaico`).

The board profile, set at boot from NVS key `board` via `K32_CMD:BOARD:cardputer|atoms3-lite|s31-coreboard|esp-mosaico|generic|auto`, reserves on-board peripheral pins and sets node capacity:

| Profile | GPIO | ADC1 | I2C | UART | RMT TX / RX | Default pins |
| --- | --- | --- | --- | --- | --- | --- |
| `generic` | 33 | 10 | 2 | 2 | 4 / 4 | I2C0 on GPIO 8/9, UART1 on GPIO 17/18 |
| `cardputer` | 11 | 3 | 1 | 1 | 4 / 4 | Grove port GPIO 2/1 shared by I2C0 and UART1; RMT TX on GPIO 44 (IR LED) |
| `atoms3-lite` | 9 | 6 | 1 | 1 | 3 / 4 | Grove port GPIO 2/1 shared by I2C0 and UART1; RMT TX on GPIO 4 (IR LED) |
| `s31-coreboard` | 22 (+1 input) | 8 | 2 | 2 | 3 / 4 | I2C0 on GPIO 2/3, UART1 on GPIO 38/39 |
| `esp-mosaico` | 1 input-only (GPIO 7) | 0 | 1 (fixed) | 0 | 4 (2 with Interact) / 4 | Fixed BSP I2C0 (`v1.2`: 56/3, `v1.0`: 0/1); `CAMERA`/`INTERACT` expand dynamically |

The `cardputer` profile reserves pins 33 to 38 for the LCD, 41 and 42 for I2S, 3 to 9, 11, 13, and 15 for the key matrix, and 12, 14, 39, and 40 for the microSD bus. It offers GPIO 44, a UART0 pin the board wires only to its IR LED, to RMT TX channels. The `atoms3-lite` profile reserves every pin except the Grove port (1, 2), the header (5 to 8, 38, 39) and the button (41), and drives the RGB LED on 35. It offers GPIO 4, its IR LED, to RMT TX channels. The `s31-coreboard` profile (ESP32-S31) reserves the Ethernet PHY's pins 4 to 19, the codec's 50 to 57 and the RGB LED's 60, and offers the other pins on the board's header. The `esp-mosaico` profile reserves its AMOLED, touch, codec, sensor, NAND, subboard I2C1, and attached Camera/Interaction module pins while allowing GPIO 7 (AI button) as an input-only pin and sharing BSP I2C0 (`0x19` ES8311 and `0x5A` CST9220 reserved, plus `0x50`/`0x51` on `v1.0`). An ADC1 channel is claimable only when its pin is claimable: `GPIO channel + 1` on the ESP32-S3, `GPIO channel + 42` on the ESP32-S31.

### Linux boards

A node on a [Linux board](../hardware-spec.md#linux-boards) (`kube32-sim --board cardputer-zero`, or the device flags) describes the board in the same profile. The kernel owns the SoC's pins, so the profile reserves every GPIO and offers no ADC1 channel, UART or RMT channel. Its I2C buses are fixed buses (`BoardProfile::i2c_fixed_mask`): the kernel set their pins and speed, so an `esp32.io/i2c-bus-<n>` claim or a device grant takes no pins, and a `kube32.io/i2c-bus-<n>` annotation is refused. The addresses that kernel drivers hold (`BoardProfile::i2c_reserved`, read from `/sys/bus/i2c/devices`) stay with the kernel:

* a pod that claims the bus whole finds no device there: its transfers to them return `K32_ERR_NODEV`, as to an empty address, so a bus scan runs unchanged;
* a `kube32.io/i2c-device` grant that names one, as its address or its multiplexer, is refused at admission;
* discovery skips them, on the bus and behind multiplexers.

The node advertises `hardware.kube32.io/chip-temp` only when the board reads its SoC's temperature (`BoardProfile::chip_temp`).

## Limitations

* On the ESP32-S3, `KUBE32_RESERVED_GPIO_MASK` does not block strapping pins 3, 45, and 46 or octal PSRAM pins 33 to 37.
* Claiming an ADC1 channel does not claim its GPIO pin.
