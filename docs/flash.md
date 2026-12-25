# Install from the browser

The installer on this page writes the latest kube32 release to a **verified ESP32-S3** board over USB and then sets up the board's Wi-Fi. An ESP32-S31 board takes a firmware built from source and flashed with `tools/kit_flash.py` (for ESP-Mosaico) or `scripts/flash.sh --build` (for an `sdkconfig.coreboard` build) ([ESP32-S31](hardware-spec.md#esp32-s31)). It needs no toolchain, only a desktop browser with Web Serial, such as Google Chrome or Microsoft Edge.

<p>
<esp-web-install-button manifest="../firmware/latest/manifest.json">
  <button slot="activate" class="md-button md-button--primary">Connect and install (ESP32-S3 — Verified)</button>
  <span slot="unsupported">This browser has no Web Serial. Open the page in Google Chrome or Microsoft Edge on a desktop computer.</span>
  <span slot="not-allowed">The installer needs this page over HTTPS.</span>
</esp-web-install-button>
</p>
<p data-firmware-missing="" hidden>No release is published yet. Build and flash the firmware with PlatformIO as <a href="../flashing-troubleshooting/">Flashing and the serial console</a> describes.</p>

The installer offers kube32 <span data-firmware-version="">(latest release)</span> for hardware-verified `ESP32-S3` boards (`manifest.json`).

## Install

1. Connect the board with a USB data cable. A devkit installs through either of its ports: the native USB port or its USB-UART bridge (CH340, CP210x, or FTDI).
2. Press **Connect and install (ESP32-S3 — Verified)** and pick the board's serial port.
3. Choose **Install kube32** and confirm.
4. When the install finishes, set up Wi-Fi as the next section describes.

The installer is for a first install. It writes one merged image at offset `0x0`: the bootloader (at the chip's ROM offset), the partition table (`0x8000`), an empty `otadata` partition, and the firmware in the first app slot, the layout `scripts/flash.sh` writes. The image runs on to the end of the firmware and fills the gaps between those parts with `0xff`, so it erases the NVS partition at `0x9000` to `0x10fff`: writing it erases the stored settings, and the board starts without Wi-Fi credentials, node name, token or board profile. The object store journal and node storage lie past the end of the image and keep their contents. On a board that runs other firmware, the installer offers to erase the whole flash first.

## Wi-Fi

After the install, the board starts and the installer offers **Connect to Wi-Fi**. It lists the 2.4 GHz networks the board sees and sends the chosen network's name and password to the board over the serial port, using the Improv Wi-Fi serial protocol.

The board joins the network next to its cluster access point. Once it holds an address, it stores the credentials, and the installer shows the control plane's API server, `http://<control-plane-ip>:6443`, under **Visit device**. A few seconds later the board restarts on that network, as after `K32_CMD:WIFI`. A board that cannot join within 20 seconds answers **Unable to connect** and stays on the network it had.

A board on its native USB port leaves the USB bus for a moment when it starts, and the browser loses the port:

- If the installer does not offer Wi-Fi after the install, close it, press **Connect and install** again, pick the port, and choose **Connect to Wi-Fi**.
- After the Wi-Fi setup, the installer reports that the device disconnected when the board restarts. The board is on the network at the address shown.

An external USB-UART bridge port (CH340, CP210x, or FTDI) stays open through restarts.

## Board settings

The installer sets up Wi-Fi only. Run `K32_CMD:BOARDS` in the installer's **Logs & console** (or a terminal at 115200 baud) to list every board profile built into the running chip's image, then set the board profile and a worker's control plane address:

```text
K32_CMD:BOARDS                   # list valid board profiles for this chip
K32_CMD:BOARD:cardputer          # Cardputer worker (or atoms3-lite, auto, etc.)
K32_CMD:API:<control-plane-ip>   # worker
K32_CMD:AP:off                   # control plane
```

`K32_CMD:WIFI:<ssid>:<password>` sets Wi-Fi from the console. [Flashing and the serial console](flashing-troubleshooting.md#serial-console) lists every command, and the [quick start](quickstart.md#2-provision-over-the-serial-console) walks through a two-board cluster.

## Experimental & Emulated Chips

!!! warning "Unverified on physical silicon"
    The targets in this section have **not** been tested on physical hardware and are opt-in only. Every node running one logs `[EXPERIMENTAL: ...]` at boot, reports `maturity` in `GET /version` and `K32_CMD:STATUS`, and labels itself with `kube32.io/maturity`:

    - **`emulated`** (`esp32`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`): compiled, booted, and smoke-tested in official Espressif emulators (`esp-emu` v1.6.0 and/or Espressif QEMU), **not** yet verified on physical silicon.
    - **`experimental`** (`esp32s2`, plus board variants such as `atoms3r-cam` and unverified board profiles): compile- and unit-tested only (no offline emulator for `esp32s2`, or unverified board peripheral pinout).

ESP Web Tools automatically detects the connected chip family (`ESP32`, `ESP32-S2`, `ESP32-C3`, `ESP32-C5`, `ESP32-C6`, `ESP32-C61`, `ESP32-H2`, `ESP32-P4`) from `manifest-experimental.json` and flashes the matching merged image:

<p>
<esp-web-install-button manifest="../firmware/latest/manifest-experimental.json" data-firmware-target="experimental">
  <button slot="activate" class="md-button">Install experimental / emulated firmware</button>
  <span slot="unsupported">This browser has no Web Serial. Open the page in Google Chrome or Microsoft Edge on a desktop computer.</span>
  <span slot="not-allowed">The installer needs this page over HTTPS.</span>
</esp-web-install-button>
</p>
<p data-firmware-missing="experimental" hidden>No experimental multi-chip release manifest is published on the site yet. Flash from the CLI with <code>kube32 flash --chip &lt;target&gt; --experimental</code> or build from source with <code>idf.py</code>.</p>

Experimental builds offered: kube32 <span data-firmware-version="experimental">(latest release)</span> (`manifest-experimental.json`). See the [Hardware specification](hardware-spec.md) for per-chip flash sizes, network backends (for example, ESP32-P4 uses native RMII Ethernet and ESP32-H2 has no Wi-Fi radio), and known limitations.

### Experimental board variants

Board variants that require a distinct build configuration (such as 8 MB Octal PSRAM and the GC0308 camera driver on the M5Stack **ATOMS3R-CAM**) ship their own ESP Web Tools manifest (`manifest-<chip>-<variant>.json`) instead of sharing the default chip manifest:

<p>
<esp-web-install-button manifest="../firmware/latest/manifest-esp32s3-atoms3r-cam.json" data-firmware-target="atoms3r-cam">
  <button slot="activate" class="md-button">Install ATOMS3R-CAM variant (Experimental)</button>
  <span slot="unsupported">This browser has no Web Serial. Open the page in Google Chrome or Microsoft Edge on a desktop computer.</span>
  <span slot="not-allowed">The installer needs this page over HTTPS.</span>
</esp-web-install-button>
</p>
<p data-firmware-missing="atoms3r-cam" hidden>The <code>manifest-esp32s3-atoms3r-cam.json</code> variant manifest is not published on the site yet. Build with <code>pio run -e atoms3r-cam</code> or flash with <code>kube32 flash --chip esp32s3 --variant atoms3r-cam --experimental</code>.</p>

Variant manifest: [`manifest-esp32s3-atoms3r-cam.json`](https://arterialist.github.io/kube32/firmware/latest/manifest-esp32s3-atoms3r-cam.json) (`esp32s3` + `atoms3r-cam`, version <span data-firmware-version="atoms3r-cam">(latest release)</span>).

### Flashing experimental chips from the CLI

From the terminal, `kube32 flash` refuses `emulated` and `experimental` targets unless you opt in explicitly with `--experimental`:

```sh
# List every supported chip, variant, bootloader offset, flash size, and maturity tier
kube32 flash --list-chips

# Flash an emulated or experimental chip
kube32 flash --chip esp32c6 --experimental

# Flash an experimental board variant
kube32 flash --chip esp32s3 --variant atoms3r-cam --experimental
```

## Download mode

The installer resets the board into its ROM download mode over USB. When it gets no answer from the board:

- Send `K32_CMD:BOOTLOADER` from **Logs & console** or a terminal, then install.
- On a devkit, hold BOOT, press and release RESET, release BOOT, then install.
- When the native USB port stops answering, unplug and replug the board, or install through the devkit's USB-UART bridge port (CH340, CP210x, or FTDI).
- When a Cardputer's flash is corrupted after an install, install again without pressing G0.

A board that stays in download mode after the install starts the firmware when you press RESET.

## Updates

Updates keep the stored settings:

- Over the network, a [firmware rollout](firmware-updates.md) installs the release's `kube32-firmware-<id>-<version>-app.bin` on every matching dual-slot node in turn (4 MB single-slot chips such as `esp32c3`, `esp32h2`, and `esp32s2` update over USB).
- Over USB, `kube32 flash` writes the release's parts listed in `kube32-firmware-<id>-<version>-flash.json` at each chip's own offsets (skipping NVS): bootloader at `0x0` (`esp32s3`, `esp32c3`, `esp32c6`, `esp32c61`, `esp32h2`), `0x1000` (`esp32`, `esp32s2`), or `0x2000` (`esp32s31`, `esp32c5`, `esp32p4`), partition table at `0x8000`, `otadata` at `0x11000` (when present in the partition table), and the app at `0x20000`. `scripts/flash.sh` writes the same parts from a local build.
