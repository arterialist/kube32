# Firmware updates

The cluster updates the firmware of its own boards. You stage one image on the control plane. A rollout updates selected workers one at a time, then the control plane if it is selected. With no selector it includes every registered Node. Each node writes the image to its second app slot, checks the SHA-256, switches its boot slot, and reboots. The target image confirms itself only after the node reports Ready for 30 seconds. A reset before confirmation, or a failure to reach the API server, causes the bootloader to revert to the previous image. The rollout stops at the first node that fails.

```
kube32 firmware push .pio/build/esp32s3/firmware.bin
kube32 firmware rollout
```

## Choose the modules on a board

By default each firmware build includes every `images/*.wasm` module and every bundle under `images/web/`. To save flash on a board that only serves echo requests and reports chip temperature, select the two modules by filename without the extension.

```sh
KUBE32_EMBED_IMAGES=echo,driver-chip-temp pio run -e esp32s3
```

With ESP-IDF use `idf.py -B build-sensor -DKUBE32_EMBED_IMAGES=echo,driver-chip-temp build` in a build configured for the target. With the host simulator use `cmake -S . -B build-sensor -DKUBE32_EMBED_IMAGES=echo,driver-chip-temp` and `cmake --build build-sensor`. CMake remembers the setting in that build directory. Set it to `all` to reset it.

Each selected module includes its matching `images/web/<name>/` bundle. Check any `StaticBundle` routes before trimming the control plane's build. `none` leaves out all modules and bundles, while inline, SD and blob images still work. A misspelled module name fails the build. After updating a board, [inspect its image list](architecture/scheduler.md#place-pods-by-embedded-image) before retiring the last board with an older module.

## Fleet compatibility

Each rollout carries one image. Before assigning it to the first worker, the controller checks the reported update capacity of every selected Node that needs the image. On an ESP32 control plane the controller also compares the ESP-IDF chip targets. The rollout fails with the incompatible node in `status.node` and an explanation in `status.message`.

An older kubelet can lack these annotations. Its local checks still apply when it receives the image. Confirm board profiles and partition layouts before updating. The 4 MB ESP32-C3 layout has just one app slot. Update it over USB. The app slot is also unavailable for blob storage.

## Canary updates in a mixed cluster

For example, label one ESP32-S3 worker, stage an S3 image and inspect the exact selection before allowing the first reboot. The ESP-IDF build target appears in the Node label `kube32.io/chip`. Older workers can be selected by hostname or an operator-managed label.

```bash
kubectl get nodes -L kube32.io/chip,kube32.io/board
kubectl label node esp32-node-02 ring=canary
kube32 firmware push .pio/build/esp32s3/firmware.bin
kube32 firmware rollout -l kube32.io/chip=esp32s3,ring=canary --paused
kubectl wait --for=jsonpath='{.status.phase}'=Paused fwr/firmware --timeout=60s
kube32 firmware status
kube32 firmware resume
kubectl get firmwarerollouts -w
```

Use `-l KEY=VALUE` or `--selector KEY=VALUE`. Repeat the flag or separate entries with commas. Every label must match. An empty value matches a label such as `node-role.kubernetes.io/worker=`. An empty selector map, an unknown spec field or an invalid timeout yields HTTP 422. A selector that matches no board fails the rollout. The CLI checks the control plane's advertised features before sending a selector or pause. For direct API use, check `status.rolloutFeatures` on the staged image first. Older controllers can ignore these fields and start a fleet-wide update.

When the controller first evaluates the rollout it records the selected names and UIDs in `status.targets`. A board joining later or gaining a label stays outside the rollout. Losing a selected Node, changing its UID or removing a required label stops the rollout. A controller restart retains the selection and the current board. The SHA-256 and selector are immutable. To expand a successful canary, start another rollout with `kube32 firmware rollout -l kube32.io/chip=esp32s3`. Confirmed boards already running that image are counted without another reboot.

`kube32 firmware pause` lets an assigned board finish and holds the next assignment. The controller continues to watch the current board for failure or timeout. Use `kube32 firmware resume` to release the hold. A paused rollout retains the staged image. `kube32 firmware abort` deletes the rollout and withdraws pending targets. A board that already switched slots still has to confirm or roll back.

## Availability during maintenance

Before a new assignment, the controller waits for the board to be Ready and evaluates every applicable [PodDisruptionBudget](api-reference.md#poddisruptionbudget) against the loss of **all** matching healthy Pods on that board. If three replicas are healthy and two must remain available, a board hosting two replicas must wait. `status.phase` becomes `Blocked` and `status.message` names the budget or readiness check. The controller retries automatically. Restore the missing replicas or [spread them across boards](architecture/scheduler.md#spread-replicas-across-boards) to make room.

The reservation starts when the controller sets the firmware target. A concurrent drain sees that reservation even while the board is downloading. The scheduler skips boards with pending updates. Explicit Pod bindings through `spec.nodeName` bypass scheduling. Firmware maintenance does not move Pods, create extra replicas or keep a single control plane reachable during its own reboot. Use a [drain](operations.md#draining-a-board) first when a workload needs migration.

## Partition layout

| Name | Type | Subtype | Offset | Size | Use |
| --- | --- | --- | --- | --- | --- |
| `nvs` | `data` | `nvs` | `0x9000` | 32 KB | Node configuration, kept by updates |
| `otadata` | `data` | `ota` | `0x11000` | 8 KB | Boot slot and the state of an unconfirmed image |
| `phy_init` | `data` | `phy` | `0x13000` | 4 KB | Radio calibration |
| `ota_0` | `app` | `ota_0` | `0x20000` | 3.25 MB | App slot |
| `ota_1` | `app` | `ota_1` | `0x360000` | 3.25 MB | App slot |
| `journal` | `data` | `0x40` | `0x6A0000` | 1 MB | Object store journal, kept by updates |
| `storage` | `data` | `fat` | `0x7A0000` | 384 KB | Node storage root without a microSD card |

The build fails if `firmware.bin` exceeds the app slot size (`tools/pio_slot_check.py`). The tool prints how much of the slot the image uses.

On 16 MB ESP32-S31 boards, the app slots are 5 MB (`0x500000`) each:

- **`partitions-coreboard.csv` / `partitions-esp32s31.csv`**: `ota_0` at `0x20000`, `ota_1` at `0x520000`, `journal` (1 MB) at `0xA20000`, `storage` (4.88 MB) at `0xB20000`.
- **`partitions-kit.csv` (ESP-Mosaico)**: preserves the factory first 2 MiB (`0x0–0x200000`), with `nvs` at `0x200000`, `ota_0` at `0x210000`, `ota_1` at `0x710000`, `journal` at `0xc10000`, and `storage` (2.94 MB) at `0xd10000`.

## Moving a board to this layout

A board flashed with the single-app partition table (`factory` at `0x20000`) requires a one-time USB flash to install the dual-slot table and a rollback-capable bootloader:

```
pio run -e esp32s3
bash scripts/flash.sh <serial port> 921600
```

`scripts/flash.sh` writes the bootloader at `0x0`, the partition table at `0x8000`, an erased `otadata` at `0x11000`, and the firmware into `ota_0` at `0x20000`. The NVS partition (name, role, board profile, Wi-Fi, token, TLS key) and the control plane journal partition keep their offsets and survive. The FAT `storage` partition moves. The node formats `storage` on the next boot, which erases internal flash files (pod volumes on a node without a card; container logs on ESP32 stay in RAM and are written only when a microSD card is mounted). The update leaves a microSD card untouched.

Any later USB flash with `scripts/flash.sh` also erases `otadata`. The board then boots the flashed image from `ota_0`, regardless of which slot ran before.

## Staging an image

`kube32 firmware push <firmware.bin>` uploads the image through the API server to the passive app slot on the control plane. It sends 16 KiB ranges by default (`--chunk`). The control plane streams each range through its HTTP buffer into flash. Each range stays under the 60 KiB request limit of `kube32 gateway`, so the command works over both USB serial and Wi-Fi. An interrupted upload resumes at the byte the control plane reports. Running the command again continues an unfinished upload of the same image. The control plane verifies that the slot holds a bootable image and compares the SHA-256 read back from flash with the digest supplied by the CLI. The staged image survives a control plane restart.

You cannot stage an image while a rollout is in progress.

`kube32 firmware discard` forgets the staged image without rolling it out. The passive slot then holds no image that a rollout needs, and the control plane can keep [blobs](storage.md#blobs) there until the next `push`. Staging an image over blobs erases them, and is refused while a pod has one open (a pod whose image is a blob, `wasm://blob/<name>`, holds it for as long as it runs).

## Rolling out

`kube32 firmware rollout` creates a `FirmwareRollout` named `firmware` for the staged image and watches it until completion or failure (`--no-wait` returns immediately). The rollout controller visits selected workers in alphabetical order and the selected control plane last. On the first node that has not confirmed the target image, the controller sets the `kube32.io/firmware` annotation to the image SHA-256:

1. The kubelet reads the staged image size from the control plane. Between pod syncs, it downloads the image into its passive slot in ranges (32 KiB per request with PSRAM, 16 KiB without) and checks the written slot on completion. A board without PSRAM streams the download through the 2 KiB HTTP client buffer without allocating memory for the full image.
2. When the SHA-256 matches and the slot holds a bootable image, the kubelet sets that slot for the next boot and reboots the node.
3. The bootloader boots the unconfirmed image. After the node registers and reports Ready in its heartbeats for 30 s without failing, the image confirms itself.
4. The controller advances to the next node once the current node reports Ready and the image is confirmed.

If selected, the control plane writes its object store journal and boots the image directly from the staging slot. It restores its state from the journal partition, confirms the image the same way, and marks the rollout complete.

Each node has 15 minutes to confirm the target image (`kube32 firmware rollout --node-timeout <s>`, `spec.nodeTimeoutSeconds`). The timer starts at assignment. Time spent waiting for approval or availability before assignment is excluded. After a control-plane restart the timer starts again for the in-flight node.

## Rollback

| What happens to the target image | Result |
| --- | --- |
| A panic, a watchdog reset, a power cut, or any other reset before confirmation | The bootloader marks the image aborted and boots the previous slot |
| The image runs but fails to report Ready for 30 s within 5 minutes of boot (for example, it never reaches the API server) | The image marks itself invalid and reboots into the previous slot |
| The download, SHA-256 check, or image check fails | The node keeps its current slot and reports the failure |

On failure, the node records the failed image hash in `kube32.io/firmware-failed`. It sets its `FirmwareUpdate` condition to `RolledBack` or `UpdateFailed` with a reason, and it emits a Warning Event. The rollout stops in the `Failed` phase and leaves remaining nodes untouched. A node keeps the failure in its slot metadata until the API acknowledges the failed image hash and the target no longer requests that image. It retries a lost status write on the next sync. If the target was already cleared when the node rejoined, the annotation can disappear quickly. Look for the Warning Event in that case. Deleting the rollout (`kube32 firmware abort`) clears the target from the nodes. Starting another rollout with the same image retries the update.

## Status

`kube32 firmware status` prints the staged image, the rollout state, and a node table:

```
staged:  Staged  v0.3.0-12-g1a2b3c4 (5e0c2a9d41f7)  3,098,880/3,098,880 bytes  slot ota_1
rollout: Progressing  v0.3.0-12-g1a2b3c4 (5e0c2a9d41f7)  0/2 nodes  node esp32-node-02  updating node esp32-node-02: ...
NODE           ROLE           VERSION             IMAGE         SLOT   STATE      TARGET        UPDATE
esp32-node-02  worker         v0.3.0-9-g9f8e7d6   0d3b8a1c22e4  ota_0  Confirmed  5e0c2a9d41f7  Downloading: v0.3.0-12-g1a2b3c4 (5e0c2a9d41f7): 1440 KiB of 3027 KiB to ota_1
esp32-node-01  control-plane  v0.3.0-9-g9f8e7d6   0d3b8a1c22e4  ota_0  Confirmed  -             UpToDate: v0.3.0-9-g9f8e7d6 (0d3b8a1c22e4) on ota_0
```

With kubectl:

| Command | Shows |
| --- | --- |
| `kubectl get nodes -o wide` | `OS-IMAGE` is `kube32 <version> (ESP-IDF <version>)` |
| `kubectl get firmwarerollouts` | Version, image, phase, current node, updated nodes; `-o wide` adds the message |
| `kubectl describe node <node>` | The `FirmwareUpdate` condition and the firmware annotations |
| `kubectl get events` | `FirmwareRolloutStarted`, `FirmwareUpdateStarted`, `FirmwareDownloading`, `FirmwareActivated`, `FirmwareUpdated`, `FirmwareRolloutComplete`; Warnings `FirmwareRolledBack`, `FirmwareUpdateFailed`, `FirmwareRolloutFailed` |

On the serial console, `K32_CMD:FIRMWARE` returns `K32_FIRMWARE version=... sha256=... slot=... state=Confirmed|Verifying update_slot=... staged=... staged_sha256=... staged_version=...`. The boot log also prints a `[FIRMWARE]` line for the running image.

### Node annotations and condition

| Name | Set by | Value |
| --- | --- | --- |
| `kube32.io/firmware` | rollout controller | SHA-256 of the target image for the node |
| `kube32.io/firmware-version` | kubelet | Version of the running image |
| `kube32.io/firmware-sha256` | kubelet | SHA-256 of the running image file |
| `kube32.io/firmware-slot` | kubelet | `ota_0` or `ota_1` |
| `kube32.io/firmware-slot-bytes` | kubelet | Available update slot size in bytes, or `0` for a single-slot layout |
| `kube32.io/firmware-chip` | ESP32 kubelet | ESP-IDF target such as `esp32s3` |
| `kube32.io/firmware-state` | kubelet | `Confirmed`, or `Verifying` before the image confirms itself |
| `kube32.io/firmware-failed` | kubelet | SHA-256 of the last image that failed on the node |

The `FirmwareUpdate` condition is `True` during an active update (reasons `Waiting`, `Downloading`, `Rebooting`, `Verifying`) and `False` otherwise (`UpToDate`, `UpdateFailed`, `RolledBack`).

## Image identity

The SHA-256 of the entire `firmware.bin` file identifies an image, matching the output of `shasum -a 256 firmware.bin`. Each node computes the SHA-256 of its running image at boot. The build embeds the version string after the `kube32-version:` marker. This value comes from `$KUBE32_VERSION` if set at build time, or from `git describe --tags --always --dirty` otherwise, without the `v` of a release tag: a build of tag `v0.4.0` reports `0.4.0`. `kube32 firmware info <firmware.bin>` prints both values.

```
KUBE32_VERSION=0.4.0-rc1 pio run -e esp32s3
```

Each [release](releases.md) publishes the application image as `kube32-firmware-esp32s3-<version>-app.bin` with its SHA-256, ready for `kube32 firmware push`.

## API

| Request | Effect |
| --- | --- |
| `GET /apis/kube32.io/v1/firmware` | Returns the staged `FirmwareImage` with `status.phase` (`Empty`, `Receiving`, `Staged`, `Failed`), `sha256`, `size`, `received`, `version`, `slot`, `slotSize`, `message` and `rolloutFeatures` |
| `PUT /apis/kube32.io/v1/firmware/image?offset=<n>&size=<bytes>&sha256=<hex>` | Writes the request body at `offset`. Offset `0` starts an upload. Subsequent ranges must start at `received` (`409 Conflict` returns the expected offset). The server streams the body to flash, so ranges can be any size. Returns `422` if the SHA-256 or image check fails |
| `GET /apis/kube32.io/v1/firmware/image?sha256=<hex>&offset=<n>&length=<n>` | Reads bytes from the staged image, up to 256 KiB per request. Returns `409` if a different image is staged |
| `DELETE /apis/kube32.io/v1/firmware` | Discards the staged image (phase `Empty`). Returns `409` while a rollout is in progress or an upload is being written |
| `/apis/kube32.io/v1/firmwarerollouts[/<name>]` | Manages `FirmwareRollout` resources (cluster-scoped, short name `fwr`): get, list, watch, create, update, patch, delete. Accepts `spec.sha256` (required), `spec.nodeSelector`, `spec.paused` and `spec.nodeTimeoutSeconds`. The controller owns `status.phase` (`Paused`, `Blocked`, `Progressing`, `Complete`, `Failed`), `observedGeneration`, `targets`, `version`, `node`, `updatedNodes`, `totalNodes` and `message`. `Complete` and `Failed` are terminal states. Only one rollout runs at a time |

All firmware endpoints require standard API authentication.

```yaml
apiVersion: kube32.io/v1
kind: FirmwareRollout
metadata:
  name: firmware
spec:
  sha256: 5e0c2a9d41f73140d4c89cd0f582b6f0e1eead671cabb88afa311433e0d958b5  # replace with the staged digest
  nodeSelector:
    kube32.io/chip: esp32s3
    ring: canary
  paused: true
  nodeTimeoutSeconds: 900
```

## Testing rollback

Building with `-DKUBE32_FIRMWARE_FAULT` produces an image that panics 10 seconds after booting in an unconfirmed state, before confirmation can occur. When flashed over USB, the same image runs normally. Rolling out this fault build tests bootloader rollback on the first worker:

```
PLATFORMIO_BUILD_FLAGS=-DKUBE32_FIRMWARE_FAULT KUBE32_VERSION=fault-test pio run -e esp32s3
cp .pio/build/esp32s3/firmware.bin /tmp/fault.bin
pio run -e esp32s3
kube32 firmware push /tmp/fault.bin
kube32 firmware rollout
```

## Simulator

The default OTA slot size is `3328Ki` (3.25 MiB). Pass `--firmware-slot-size 5Mi` to model the larger slots on ESP32-S31, ESP-Mosaico and ESP32-P4 boards. This applies to every node in that simulator process. Use separate processes for a mixed fleet. The blob region has its own size setting, `--blob-region`.

`kube32-sim` stores node slots as files under `--data-dir` (`firmware/` for the local node, `firmware-<worker>/` for in-process workers). It creates `ota_0.bin`, `ota_1.bin`, and `otadata`, and it runs the same state machine. Before an update, a simulated node reports the version and SHA-256 of the `kube32-sim` executable. When an in-process worker switches slots, it restarts its kubelet. When the local node switches slots, `kube32-sim` exits and boots from the target slot on the next launch (pass `--enable-flash` to persist the object store).

## Limitations

- Nodes must run firmware with A/B slots. A node flashed with the single-app partition table reports no firmware annotations and causes the rollout to time out.
- A node that joins the cluster after a completed rollout keeps its current firmware until the next rollout.
