# Storage and volumes

Each node mounts one persistent storage root at boot. Kube32 uses this filesystem for the control plane object store, pod volumes, container logs (on microSD or the host simulator), and microSD WebAssembly images.

## Node storage root and layout

A node mounts `/sd` when its board profile has a microSD slot (`K32_CMD:BOARD:cardputer`) and a FAT32 card is present. Otherwise, it mounts the internal flash `storage` partition at `/data` using FAT with wear levelling, formatting the partition on first use. Only one volume is mounted per board.

On the host simulator, `KUBE32_SD_ROOT=/some/directory` mounts a directory as `/sd`. When `KUBE32_SD_ROOT` is unset, `kube32-sim` uses `--data-dir` as the internal flash root.

```
<root>/kube32/
  store/journal.img             object store journal (microSD card and simulator)
  volumes/_pvc/<uid>/           managed PersistentVolumeClaim
  volumes/<claim>/              inline volume in the default namespace
  volumes/_ns/<ns>/<claim>/     inline volume in another namespace
  logs/<ns>_<pod>/<container>.log  container logs (microSD card and simulator)
  images/<name>.wasm            wasm://sd/<name> (card only)
  images/<name>-<tag>.wasm      wasm://sd/<name>:<tag> (card only)
  images/<name>/                k32_resp_asset bundle (card only)
```

### Partition table (8 MB flash)

| Name | Type | Subtype | Offset | Size |
| --- | --- | --- | --- | --- |
| `nvs` | `data` | `nvs` | `0x9000` | 32 KB (`0x8000`) |
| `otadata` | `data` | `ota` | `0x11000` | 8 KB (`0x2000`) |
| `phy_init` | `data` | `phy` | `0x13000` | 4 KB (`0x1000`) |
| `ota_0` | `app` | `ota_0` | `0x20000` | 3.25 MB (`0x340000`) |
| `ota_1` | `app` | `ota_1` | `0x360000` | 3.25 MB (`0x340000`) |
| `journal` | `data` | `0x40` | `0x6A0000` | 1 MB (`0x100000`) |
| `storage` | `data` | `fat` | `0x7A0000` | 384 KB (`0x60000`) |

One app slot holds the running firmware, and the other receives the image written by a [firmware update](firmware-updates.md). Between updates the other slot holds the node's [blobs](#blobs).

On 16 MB ESP32-S31 boards:

- **`partitions-coreboard.csv` / `partitions-esp32s31.csv`**: `ota_0` (5 MB at `0x20000`), `ota_1` (5 MB at `0x520000`), `journal` (1 MB at `0xA20000`), `storage` (4.88 MB, `0x4E0000`, at `0xB20000`).
- **`partitions-kit.csv` (ESP-Mosaico)**: preserves the factory first 2 MiB (`0x0–0x200000`), then `nvs` (64 KB at `0x200000`), `ota_0` (5 MB at `0x210000`), `ota_1` (5 MB at `0x710000`), `journal` (1 MB at `0xc10000`), and `storage` (2.94 MB, `0x2f0000`, at `0xd10000`). ESP-Mosaico's SPI3 NAND flash pins (`20–25`) are reserved in hardware, and Kube32 mounts the internal SPI NOR `storage` partition at `/data`.

On PSRAM boards, internal flash FAT operations (along with NVS and OTA writes) proxy through a dedicated `k32_storage` FreeRTOS task with a 16 KiB internal-RAM stack at priority 10 so tasks running on PSRAM stacks never disable flash caches while executing from PSRAM (`src/hal/node_storage.cpp`). FAT on internal flash uses 4096-byte allocation units (`use_one_fat = true`, `max_files = 4`).

### microSD hardware and mount

| Item | Value |
| --- | --- |
| Bus | SPI3_HOST |
| Pins | MOSI GPIO 14, MISO GPIO 39, SCK GPIO 40, CS GPIO 12 |
| Clock | 20 MHz; `K32_CMD:SDKHZ:<khz>` sets another from the next boot on |
| Filesystem | FAT (FAT32), ESP-IDF `esp_driver_sdspi` + `fatfs`, 512-byte sectors, long file names |
| Mount point | `/sd` |
| Open files | 4 node-wide (`max_files`) |
| Formatting | Never. You must format the card as FAT32 before insertion. |

A card that does not switch to high speed in SPI mode runs at its default-speed limit of 25 MHz, which the bus divides down to 20 MHz. `K32_CMD:SDKHZ:40000` runs the bus at 40 MHz past that limit. Transfers carry CRCs, so a card that cannot follow fails reads and writes instead of returning wrong data; check a card with `K32_CMD:BLOBREAD` before relying on it. `K32_CMD:SDKHZ:0` returns to 20 MHz.

Send `K32_CMD:SD` over the serial console to inspect the card state and list up to 64 entries under `/sd/kube32`:

```
K32_SD mounted=1 name=SD32G type=SDHC/SDXC total_bytes=31914983424 free_bytes=31889817600 spi_khz=20000 path=/sd
K32_SD /sd/kube32/images/ dir
K32_SD /sd/kube32/images/sdnote.wasm 4815
K32_SD /sd/kube32/volumes/ dir
K32_SD /sd/kube32/volumes/notes/ dir
K32_SD /sd/kube32/volumes/notes/boot.log 29
K32_OK sd
```

A node with a mounted card advertises the `hardware.kube32.io/sd` grant as a count, as pods request it: any number of pods share the card and each holds the grant once, so capacity and allocatable are the node's `pods` capacity. The card's size and free space are Node annotations, measured every 10 s: `kube32.io/sd-capacity` holds the size, and `kube32.io/sd-free` the free space in whole MiB, rounded down. A card that is no longer mounted takes the grant and the annotations off the Node:

```
kubectl --context kube32 get node <node> -o jsonpath='{.status.allocatable.hardware\.kube32\.io/sd} {.metadata.annotations.kube32\.io/sd-capacity} {.metadata.annotations.kube32\.io/sd-free}'
```

## Control plane object store

The control plane persists cluster objects in a log-structured journal. When the storage root is internal flash, the journal is written raw to the 1 MiB `journal` flash partition (`0x6A0000`, subtype `0x40`) with no filesystem layer. On a board with a microSD card (and on the simulator with `--enable-flash`), the journal is a 4 MiB file at `<root>/kube32/store/journal.img`. Records are CRC-checked and power-cut safe.

* Journal size is 1 MiB on internal flash (~480 KB of live objects) and 4 MiB on a microSD card.
* At boot, an existing `/data/kube32/store/journal.img` is copied into the `journal` partition, verified by readback, and deleted; an interrupted copy is redone on the next boot without overwriting a newer log in the partition.
* If the journal cannot be read at boot, recovery fails and nothing is written to it.
* API writes (`POST`, `PUT`, `PATCH`, and `DELETE` that are not dry-run) commit to the journal before the API server responds, or return `500` if the write fails (`503 ServiceUnavailable` when the node is out of memory; the write is retried). Concurrent writers share one journal write and sync (group commit).
* Journal writes need no allocation the size of an object: values are written from the store and reclamation copies records in 128-byte pieces. A journal whose free sectors cannot take the live records of its oldest sector reads them into RAM, erases the sector and writes them again.
* When the journal is full, any persisted create or update that cannot fit returns `500 InternalError` (`object store is full: X of Y bytes in use, N more needed`). Shrinking updates and deletes continue to work.
* Leases and Events stay in RAM.
* Node heartbeat and [ResourceQuota](api-reference.md#resource-quotas) usage updates write at most every 10 minutes. A quota's hard limits and metadata commit immediately. The controller recomputes usage from the recovered objects. Other controller writes batch and flush within 1 s. Unchanged content is skipped.
* A [CronJob](architecture/scheduler.md#cronjob) commits its Job and schedule time before the Job starts Pods. Keep history limits small on flash. Finished Jobs and Pods occupy journal space until the controller removes them.
* `resourceVersion` never goes backwards across restarts. Watch streams opened before a restart receive `410 Gone` and relist. Pods already in `Succeeded` or `Failed` phase do not restart after boot.
* Send `K32_CMD:STORE` over the serial console to inspect journal usage and counters.

## Images from the card

Use `wasm://sd/<name>` or `wasm://sd/<name>:<tag>` to load `/sd/kube32/images/<name>.wasm` or `<name>-<tag>.wasm`. The kubelet reads the file in 4 KiB chunks into one allocation of pod memory, which the pod keeps for the module's lifetime and is charged for ([Memory](architecture/wasm-runtime.md#memory)).

* Maximum image size is 256 KiB without PSRAM, or 2 MiB with PSRAM.
* Names and tags allow `[A-Za-z0-9._-]`.
* Pull failures emit `ErrImagePull` pod events when the file is missing, exceeds the size limit, or lacks a mounted card. A module that finds no room in pod memory makes the pod wait with `InsufficientMemory`.

```
$ kubectl --context kube32 get events --field-selector involvedObject.name=sdnote
Pulling   Pulling image "wasm://sd/sdnote" from the sd card
Pulled    Successfully pulled image "wasm://sd/sdnote" in 9ms (4815 bytes, sd card, /sd/kube32/images/sdnote.wasm)
Created   Created container sdnote
Started   Started container sdnote
```

## Pod volumes

### Bind a claim to a board

Create a `v1` PersistentVolumeClaim (PVC) and mount it in a Pod in the same namespace. The example in `examples/local-volume/` includes the Wasm image. It appends a line to `boot.log` each time the container starts. On a simulator started with `--pod-port 17000`, run the following commands from the repository root.

```sh
kubectl --context kube32 create -f examples/local-volume/
kubectl --context kube32 wait --for=condition=Ready pod/writer --timeout=60s
kubectl --context kube32 get pvc notes -o wide
curl -H 'X-Kube32-Pod: default/writer' http://127.0.0.1:17000/log
kubectl --context kube32 delete pod writer
kubectl --context kube32 create -f examples/local-volume/writer.json
kubectl --context kube32 wait --for=condition=Ready pod/writer --timeout=60s
curl -H 'X-Kube32-Pod: default/writer' http://127.0.0.1:17000/log
```

The second request returns both boot records. To stop the example, delete the writer and then the claim.

```sh
kubectl --context kube32 delete pod writer
kubectl --context kube32 delete pvc notes
```

The scheduler delays binding until it can place the first consumer. It considers Pod placement constraints, the storage medium, available space and existing reservations. The claim stays `Pending` until a board qualifies. Inspect `kubectl describe pod writer` for placement failures. Use `nodeSelector` to select a board. Setting `spec.nodeName` would bypass binding and is rejected.

| PVC field | Supported values |
| --- | --- |
| `metadata.name` | DNS label of at most 32 characters |
| `spec.storageClassName` | `kube32-local` (default) uses either medium. `kube32-sd` requires a mounted microSD card. |
| `spec.volumeMode` | `Filesystem` |
| `spec.accessModes` | One entry. `ReadWriteOnce` permits several Pods on one board. `ReadWriteOncePod` permits a single Pod, including when mounted read-only. |
| `spec.resources.requests.storage` | Positive byte quantity such as `64Ki`. Immutable once created. |

The board reports `kube32.io/storage-medium`, `kube32.io/storage-capacity` and `kube32.io/storage-free` on the Node. The scheduler persists the selected board (`volume.kubernetes.io/selected-node`) and medium (`kube32.io/volume-medium`) before assigning the Pod. The PVC becomes `Bound` and its `spec.volumeName` is `pvc-<uid>`. Kube32 implements these local classes directly. There is no separate PersistentVolume, StorageClass or CSI driver to install.

The Pod references the claim in `spec.volumes` and names the same volume in `volumeMounts`.

```yaml
spec:
  volumes:
    - name: data
      persistentVolumeClaim:
        claimName: notes
  containers:
    - name: writer
      image: wasm://inline/sdnote
      volumeMounts:
        - name: data
          mountPath: /data
```

The Wasm guest opens `boot.log` relative to its single mount. The runtime limits the total file lengths in the claim to the requested bytes, shared across consumers. A write can be short at the limit and returns `K32_ERR_NOSPC` when further growth is impossible. Truncation and deletion release space. Managed claims use files at the volume root. Close a writable file before reopening it or removing it, or the operation returns `K32_ERR_BUSY`. Allow space for filesystem metadata, allocation units and other users of the board's storage. Physical storage can fill before the logical limit.

Local data stays on that board. A replacement Pod waits for the same board and medium to return. Keep the original card with the board and back up important files. A different card of the same type does not contain the original data. The controller does not replicate files or transfer them with a checkpoint.

Deleting a mounted claim marks it for deletion and blocks new mounts. Once its consumers exit, the scheduler releases `kubernetes.io/pvc-protection`. Any [external finalizers](api-reference.md#finalizers) still have to finish before the claim disappears. The directory `<root>/kube32/volumes/_pvc/<uid>/` stays on disk. Record the UID before deletion to [back up or remove the files](#uploading-files). Recreating the name gives the claim a fresh UID. Stop all consumers before administrative changes through the node proxy.

### Inline directories

For compatibility, a `persistentVolumeClaim` entry **without** `volumeMounts` names a directory on the board that runs the Pod. This shorthand does not look up a PVC, reserve capacity or pin future Pods. The `kube32.io/sd` volume type also names a directory directly. To require a card for either source, request `hardware.kube32.io/sd: "1"` or add `securityContext.capabilities.add: ["SD"]`.

```yaml
spec:
  volumes:
    - name: data
      persistentVolumeClaim:
        claimName: notes            # -> <root>/kube32/volumes/notes/
    # or:
    # - name: data
    #   kube32.io/sd: { claim: notes }
  containers:
    - name: sdnote
      image: wasm://sd/sdnote
      resources:
        requests:
          hardware.kube32.io/sd: "1"
```

The default namespace keeps the original path. Other namespaces use `<root>/kube32/volumes/_ns/<namespace>/<claim>/`. When upgrading a non-default namespace, stop writers and copy its data to the new directory before restarting the Pod. Check ownership first if several namespaces shared the old path. To migrate to a managed PVC, create the claim, bind it with a consumer and copy the files to its UID directory while the writers are stopped.

### Mount permissions

Set `persistentVolumeClaim.readOnly: true` to make the claim read-only. A container can also request `volumeMounts[].readOnly: true`. Either setting prevents file creation, modification, truncation and deletion. The Wasm filesystem uses paths relative to its single volume. A mount must name that volume, use an absolute `mountPath` and omit subpaths. Replace the Pod to change its volume.

The capability firewall enforces these admission rules.

* Inline claim names must be 1 to 32 characters of `a-z`, `0-9`, and `-`, with no leading `-`. A Pod can declare one filesystem claim.
* Requesting `hardware.kube32.io/sd` without a volume claim fails with `CapabilityAdmissionFailed`.
* Without a volume claim, every `k32_fs_*` call returns `K32_ERR_PERM` and logs a firewall violation.
* Scheduling a pod with `kube32.io/sd` or `hardware.kube32.io/sd` onto a node without a mounted card fails admission.

The runtime creates the volume directory on first use and retains it when the pod terminates.

### Filesystem ABI

`include/runtime/k32_app_abi.h` declares the filesystem host imports. All paths are relative to the pod volume. The runtime rejects absolute paths, `..`, `.`, empty components, and characters outside `[A-Za-z0-9._-]` with `K32_ERR_INVAL`. Paths over 96 bytes fail with `K32_ERR_NAMETOOLONG`.

| Import | Returns |
| --- | --- |
| `k32_fs_open(path, path_len, flags)` | fd `0..3`, or error. Flags: `K32_FS_O_RDONLY/WRONLY/RDWR`, `K32_FS_O_CREAT`, `K32_FS_O_EXCL`, `K32_FS_O_TRUNC`, `K32_FS_O_APPEND` |
| `k32_fs_read(fd, buf, len)` | bytes read, up to 4096 per call, or `0` at EOF |
| `k32_fs_write(fd, buf, len)` | bytes written, up to 4096 per call |
| `k32_fs_close(fd)` | `0` |
| `k32_fs_size(fd)` | file size in bytes |
| `k32_fs_list(dir, dir_len, out, out_cap)` | bytes written to `out` as `name\n` for files and `name/\n` for directories. An empty `dir` lists the volume root. Entries that do not fit are omitted. |
| `k32_fs_remove(path, path_len)` | `0`. Removes a file or an empty directory. |

Errors return negative errno values: `K32_ERR_PERM` (-1), `K32_ERR_NOENT` (-2), `K32_ERR_IO` (-5), `K32_ERR_BADF` (-9), `K32_ERR_NOMEM` (-12), `K32_ERR_FAULT` (-14), `K32_ERR_EXIST` (-17), `K32_ERR_NODEV` (-19), `K32_ERR_ISDIR` (-21), `K32_ERR_INVAL` (-22), `K32_ERR_MFILE` (-24), `K32_ERR_NOSPC` (-28), `K32_ERR_NAMETOOLONG` (-36).

Each pod can open up to 4 file descriptors, subject to the node-wide FAT limit of 4 open files across all pods, logs, and image pulls. Exceeding the limit returns `K32_ERR_MFILE`. The host closes open descriptors when the container stops or restarts.

### Example: sdnote

`apps/sdnote/sdnote.c` appends `boot at uptime_ms=<n>` to `boot.log` during `k32_init`, and serves `GET /log`, `GET /ls`, and `DELETE /log`.

```
make -C apps/sdnote                      # -> images/sd/sdnote.wasm (not embedded in the firmware)
cp images/sd/sdnote.wasm /Volumes/<card>/kube32/images/sdnote.wasm   # mkdir -p kube32/images first
kubectl --context kube32 apply -f examples/sdnote.yaml
kubectl --context kube32 logs sdnote     # sdnote: appended to boot.log, bytes=29
```

On the host simulator, pass the header `X-Kube32-Pod: default/sdnote` to route HTTP requests to the pod on port 7000.

## Container logs

Each node keeps an in-RAM log ring per pod (**16 KiB** on boards with PSRAM, 1 KiB without PSRAM, 16 KiB on the host simulator; plus a **4 KiB** previous-run ring on PSRAM control planes) and ships lines to the control plane. On ESP32 boards, container logs are **not** written to internal SPI NOR flash (`/data`), preventing dual-core cache-disable flash stalls and flash wear. When the control plane has a **microSD card** mounted (or on the host simulator), it also writes container logs to `<root>/kube32/logs/<namespace>_<pod>/<container>.log`.

* Each log file is capped at 32 KiB. When a file exceeds 32 KiB, the runtime trims it to the newest 16 KiB on a line boundary.
* The control plane sends batches to the writer once they reach 4 KiB per Pod. It collects quiet logs after about 10 seconds and sends pending lines before evicting a ring.
* A slow card can queue up to 32 KiB of log data in 24 operations. The writer discards the oldest queued batches first. Live rings continue to serve logs. Monitor `kube32_log_dropped_bytes_total` and `kube32_log_storage_errors_total` on `/metrics`.
* On container restart, the current log rotates to `<container>.log.1`. `kubectl logs --previous` serves that file.
* The `pod.uid` file records the Pod UID, worker session and restart count. A replacement Pod never inherits the log of a Pod with the same name. Back up older logs before upgrading if you need them. The API skips files without this marker and the first new write replaces them.
* Deleting a pod removes its `<namespace>_<pod>` log directory.

To see only new lines from the current instance, run `kubectl --context kube32 logs -f --tail=0 <pod>`. Use `--since=5m` for a relative window or `--since-time=2026-01-01T08:00:00+08:00` for an absolute start time. An absolute filter skips records from boards that lacked wall-clock time when they wrote the line. Relative queries keep those records.

## Uploading files

With a cluster token, [enable worker HTTPS](cluster-access.md#connections-back-to-the-worker) before using the node proxy for remote storage. An authenticated control plane verifies the worker's serving certificate before forwarding an upload.

You can copy `.wasm` images to a mounted microSD card on your host with `kube32 sd-push <file.wasm> --to /Volumes/<card>` (or over the network with `--node <node>`), or manage files on a running node over the network.

The API server exposes each node's `<root>/kube32/` directory through the node proxy subresource at `/api/v1/nodes/<node>/proxy/storage/<path>`:

* `PUT` accepts `Content-Length` or chunked request bodies (up to 8 MiB by default), writes to `<path>.part`, and renames it into place when complete.
* `GET` streams a file (`application/octet-stream`) or lists a directory as JSON.
* `DELETE` removes a file or an empty directory.

Use `kube32 push` to upload a file or directory tree to `<root>/kube32/<path>` via `kubectl replace --raw` (`--path` defaults to `images/`; directories upload recursively and stop at the first error):

```
kube32 push <file|dir> --node <node> [--path <path>]
```

## Blobs

A blob is a named, read-only byte string that a node keeps for its pods, such as the weights of a model. A pod reads a blob in place instead of loading it into its memory, so a blob can be larger than any pod's memory limit. A node has up to two blob stores, searched in this order:

| Store | Where | Read by pods |
| --- | --- | --- |
| `flash` | A raw region of the board's own flash: the data partition labelled `blobs` when the partition table has one, otherwise the passive app slot | Mapped into the address space: the [linear algebra](app-development.md#linear-algebra) imports read the weights in place, and `k32_blob_read` copies from the mapping |
| `sd` | Files in `<card>/kube32/blobs/` on the microSD card | `k32_blob_read` reads the file into the pod's memory |

On `kube32-sim` the flash region is a file, `<data-dir>/blobs.img` (`--blob-region <size>`, 3328 KiB by default, `0` for none), and the card is the `KUBE32_SD_ROOT` directory. Both are mapped there.

A blob in the flash store can also be a pod's module: `spec.containers[0].image: wasm://blob/<name>` makes the kubelet parse and compile it in place from the mapping, so the module's bytes take no pod memory and no Pod Overhead ([Blob image](app-development.md#blob-image-wasmblobname)). The pod keeps the blob open while it runs, which holds the passive app slot against a firmware staging, and a firmware update erases it with the other flash blobs.

### The flash region

The 8 MB ESP32-S3 partition table has no free space: its two 3.25 MB app slots, the 1 MB journal and the 384 KB `storage` partition fill the flash after the first 128 KB. The slot that does not run the firmware is idle between firmware updates, so it holds the blobs: 3,342,336 bytes (3264 KiB) after the 64 KiB directory. On 16 MB ESP32-S31 boards (`partitions-kit.csv`, `partitions-coreboard.csv`, `partitions-esp32s31.csv`), the two 5 MB (`0x500000`) app slots provide 5,177,344 bytes (5,056 KiB) after the 64 KiB directory. A custom partition table can add a `data` partition labelled `blobs` instead, which kube32 then uses and never shares with the firmware.

On the passive app slot the firmware comes first:

* Staging a firmware image there (`kube32 firmware push` on the control plane, the download of a rollout on a worker) erases the blobs. A pod that has a blob open holds the slot: the staging is refused until the pod closes it or stops.
* Blobs are written only while the slot holds no staged image (`FirmwareImage` phase `Staged` or `Receiving`) and while the running firmware is confirmed, since an unconfirmed update falls back to the image in that slot. The store reports why it is unavailable.
* After a firmware update, the node's flash blobs must be uploaded again.

The region starts with two copies of a directory, each in one 4 KiB sector, and each blob starts on a 64 KiB boundary (an MMU page). An upload writes the data, reads it back and compares its CRC-32, and only then writes a new copy of the directory, so a reset during an upload leaves the previous directory in place. The directory holds up to 63 blobs. A blob that is replaced or removed while a pod reads it keeps its old bytes for that pod until the pod closes it.

### Uploading and listing

The API server reaches each node's blobs through the node proxy at `/api/v1/nodes/<node>/proxy/blobs`:

| Request | Result |
| --- | --- |
| `GET /blobs` | The stores as JSON: `medium`, `location`, `available` (and `reason`), `capacity`, `free` (the largest blob that fits now) and `blobs` (`name`, `size`, and `crc32` on flash) |
| `GET /blobs/<name>` | The blob's bytes |
| `PUT /blobs/<name>` | Stores the body as the blob, replacing one of that name once the whole body is in: `201` new, `200` replaced, `507` no room, `409` busy (the firmware holds the slot, another upload is running, or a pod has the card file open) |
| `DELETE /blobs/<name>` | Removes the blob |

`?medium=flash` or `?medium=sd` picks the store. A `PUT` goes to the flash region when the node has one, and to the card otherwise; `GET` and `DELETE` use the first store that holds the name. A blob name is 1 to 47 characters of `[A-Za-z0-9._-]`. A `PUT` needs the length up front: `Content-Length`, or `size=<bytes>` in the query with a chunked body (`kubectl replace --raw` sends one):

```
kubectl --context kube32 replace --raw "/api/v1/nodes/<node>/proxy/blobs/weights?size=<bytes>" -f weights.bin
kubectl --context kube32 get --raw /api/v1/nodes/<node>/proxy/blobs
```

The serial gateway accepts request bodies up to 64 KB, so upload larger blobs to the API server's network address. `K32_CMD:BLOBS` on the serial console lists the stores and their blobs.

### Reading blobs from a pod

A pod names the blobs it may open in the annotation `kube32.io/blobs`, separated by commas:

```yaml
metadata:
  annotations:
    kube32.io/blobs: weights,tokenizer
```

| Import | Returns |
| --- | --- |
| `k32_blob_open(name, name_len)` | A handle `0..3`, or `K32_ERR_PERM` (the name is not in the annotation), `K32_ERR_NOENT` (no such blob on this node), `K32_ERR_NODEV` (no blob store), `K32_ERR_MFILE` (4 open) |
| `k32_blob_size(blob)` | The blob's size in bytes |
| `k32_blob_read(blob, offset, buf, len)` | Bytes copied to `buf`, fewer only at the end of the blob and `0` past it |
| `k32_blob_mapped(blob)` | `1` when the linear algebra imports read the blob in place, `0` when only `k32_blob_read` reads it |
| `k32_blob_close(blob)` | `0` |

`K32_BLOB_ADDR(blob, offset)` in `k32_app_abi.h` is a blob address. The linear algebra imports take one for `w` and `w_scale`, and read a mapped blob there without copying it:

```c
int32_t w = k32_blob_open("weights", 7);
/* rows x cols int8 weights at offset 0, then one float scale per row */
k32_matvec_i8(out, (const int8_t*)K32_BLOB_ADDR(w, 0), (const float*)K32_BLOB_ADDR(w, rows * cols), x, x_scale, rows, cols, 0);
```

A blob address reaches the first 256 MiB of a blob. An address outside every open blob traps the call with exit code `139`. A blob that is not mapped makes the call return `K32_ERR_NOTSUP`: a pod then reads the rows it needs into its memory with `k32_blob_read`, a few kilobytes at a time, and multiplies them there. Reads from the card are fastest into a 4-byte aligned buffer at offsets that are multiples of 512.

Handles close when the container stops or restarts. A checkpoint does not carry them: a pod restored on another node opens its blobs again in `k32_restored`. Each open card blob holds one of the card's 4 open files.

`apps/blobbench` measures how fast a pod reads a blob on a node: sequential `k32_blob_read` at a given chunk size, `k32_matvec_i8` and `k32_matvec_i4` over a mapped blob in place, and the same products over rows read into memory first. [`apps/llm-speculative`](https://github.com/arterialist/kube32/tree/main/apps/llm-speculative) runs a language model whose 2 MB of weights stay in flash.

## Limitations

* A firmware update erases the blobs in a node's passive app slot.
