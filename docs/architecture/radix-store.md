# Object store

The control plane stores API objects as JSON strings in a single-process, in-memory radix tree in `src/storage/radix_tree.cpp` and `include/storage/store.hpp`. A single recursive mutex guards the tree and watch list. The API server copies data out of the store and releases the lock before it serializes and streams responses. Watch callbacks also run after the lock is released.

## Keys

`resource_info` in `src/api/route_handler.cpp` defines the etcd-style key paths for stored resources:

| Kind | Key |
| --- | --- |
| Node | `/registry/nodes/<name>` |
| Namespace | `/registry/namespaces/<name>` |
| Pod | `/registry/pods/<namespace>/<name>` |
| Service | `/registry/services/<namespace>/<name>` |
| ConfigMap | `/registry/configmaps/<namespace>/<name>` |
| Secret | `/registry/secrets/<namespace>/<name>` |
| ServiceAccount | `/registry/serviceaccounts/<namespace>/<name>` |
| Role | `/registry/roles/<namespace>/<name>` |
| RoleBinding | `/registry/rolebindings/<namespace>/<name>` |
| ResourceQuota | `/registry/resourcequotas/<namespace>/<name>` |
| LimitRange | `/registry/limitranges/<namespace>/<name>` |
| PersistentVolumeClaim | `/registry/persistentvolumeclaims/<namespace>/<name>` |
| Event | `/registry/events/<namespace>/<name>` |
| Deployment | `/registry/deployments/<namespace>/<name>` |
| ReplicaSet | `/registry/replicasets/<namespace>/<name>` |
| StatefulSet | `/registry/statefulsets/<namespace>/<name>` |
| HorizontalPodAutoscaler | `/registry/horizontalpodautoscalers/<namespace>/<name>` |
| DaemonSet | `/registry/daemonsets/<namespace>/<name>` |
| ControllerRevision | `/registry/controllerrevisions/<namespace>/<name>` |
| Job | `/registry/jobs/<namespace>/<name>` |
| CronJob | `/registry/cronjobs/<namespace>/<name>` |
| Lease | `/registry/leases/<namespace>/<name>` |
| Ingress | `/registry/ingresses/<namespace>/<name>` |
| PodDisruptionBudget | `/registry/poddisruptionbudgets/<namespace>/<name>` |
| NetworkPolicy | `/registry/networkpolicies/<namespace>/<name>` |
| FirmwareRollout | `/registry/firmwarerollouts/<name>` |
| Device | `/registry/devices/<namespace>/<name>` |
| Checkpoint | `/registry/checkpoints/<namespace>/<name>` |
| Inline image | `/images/<sha256>`, with the module in 8 KiB pieces under `/blobs/<id>/<n>` |

When a Pod or template carries a module in `kube32.io/wasm-base64`, the API server stores the module separately and keeps its digest in `kube32.io/wasm-sha256`. It passes each full 8 KiB buffer to the store, which reuses the same bytes if it has to reclaim space and retry. After the journal commits the piece, the store releases the buffer and reads the bytes from flash. A cluster without a journal keeps the pieces in RAM.

Deleting the last running Pod may still leave an image in use. Garbage collection checks Pods, Deployments, ReplicaSets, StatefulSets, DaemonSets, ControllerRevisions, Jobs and CronJobs. Retained revisions keep their modules available for rollback. At boot, `InlineImages` migrates older objects that still contain a module inline.

ServiceAccount token digests live in a bounded RAM list outside the journal. A revision observer invalidates delegated streams on policy edits and marks credentials revoked when their account or bound object starts terminating, disappears or changes UID.

List requests run a prefix scan on the matching branch of the tree, such as `/registry/pods/default/`. `Endpoints` and `EndpointSlice` objects are computed from Services and Pods on read and are not stored in the tree.

## Versions and watches

The tree, active reads and replay ring share one immutable JSON string per revision. A list captures handles to matching objects while holding the store lock, then releases that lock before writing to the client. Replacing or deleting an object leaves its old bytes alive until the last reader or replay event releases them. A reader holds no reference to earlier revisions of the same object.

Initial watch events use the same snapshot and release each handle after its frame. Over HTTP and HTTPS the board streams rows through a 512-byte buffer. A TLS connection can carry another request once the final chunk has been sent. Only an in-process call without a socket needs a complete response string. Use `kubectl get pods -A --chunk-size=10` to bound the handles and object versions a slow reader retains on a small control plane.

Each write or delete increments a store-wide revision counter and injects the value into `metadata.resourceVersion`. A write or delete that runs out of memory changes nothing: the tree, the pending journal write and the watch event happen together or not at all. `put_extended` accepts an `expected_version` for compare-and-swap writes. A Pod or Node `PATCH` and the graceful deletion of a Pod write with the version they read, and when another write came first they apply their change again to the newer object, so concurrent updates keep every change. Other PUT and PATCH handlers omit the version, making their concurrent updates last-writer-wins.

`WatchHub` in `include/api/watch_hub.hpp` subscribes to `/registry/` and manages up to 8 concurrent watch or log streams on PSRAM boards, 4 without PSRAM, and 16 on the simulator:

- Watches with `resourceVersion=0` or unset stream `ADDED` events for current objects, followed by a `k8s.io/initial-events-end: "true"` bookmark when `sendInitialEvents=true`.
- Watches with `resourceVersion=N` replay events from a ring buffer of the last 32 events, holding at most 64 KiB of objects. If `N` was evicted or exceeds the current revision, the server sends an `ERROR` frame with code `410` and reason `Expired`, then closes the stream.
- Each event is kept once and written to every stream from that copy. When an event cannot be queued for lack of memory, the streams that wanted it get `410 Expired`, and their clients list again instead of missing the change.
- Each stream buffers up to 16 pending events and sends `BOOKMARK` frames every 30 seconds when `allowWatchBookmarks=true`.

## Persistence journal

When node storage is mounted, or when you pass `--enable-flash` to the simulator, `FlashLog` in `include/storage/flash_log.hpp` persists objects to a dedicated raw flash partition named `journal` (type `data`, subtype `0x40`; `1 MiB` at `0x6A0000` on 8 MB ESP32-S3, `1 MiB` at `0xc10000` on ESP-Mosaico, `1 MiB` at `0xA20000` on ESP32-S31 CoreBoard, and `128 KiB` at `0x3D0000` on ESP32-C3) on internal flash, or to `<root>/kube32/store/journal.img` on a microSD card or in the simulator:

- The journal is a preallocated ring of 4 KiB sectors with `K32L` magic and a sequence number. Each `Put`, `Delete`, or `RevisionMark` record is 4-byte aligned and carries a CRC32 over the sector sequence number, header, key, and value. The journal reclaims space from the oldest sector by re-appending live records to the head.
- The API server commits writes before acknowledging them, except for dry runs, ephemeral keys and deferred status. Concurrent writers share one journal write and sync. Controller writes normally flush within one second. Node heartbeats, ResourceQuota usage, HorizontalPodAutoscaler status and ReplicaSet counts can wait up to 10 minutes. Changes to Node readiness, labels or taints still flush promptly. Leases and Events stay in RAM. See `include/storage/persist_policy.hpp`. Pending updates to the same key coalesce, and the journal skips writes when the content outside `resourceVersion` is unchanged.
- The journal is 1 MiB in the raw `journal` partition on internal flash, with ~480 KB of live object capacity, and 4 MiB in `<root>/kube32/store/journal.img` on a microSD card at `/sd` or in the simulator, with ~1.9 MB of live capacity. Flash IO from tasks with stacks in PSRAM runs on a dedicated storage task with a 16 KiB internal-RAM stack while the caller waits. The maximum value size is 64 KiB. When live bytes reach capacity, the store refuses new object creations with HTTP 500 `StorageFull`, while updates and deletes continue to work.
- At boot, `recover` scans the consecutive sector run, skips torn records with invalid CRCs, and replays the latest record per key. If the journal cannot be read at boot, recovery fails and nothing is written to it rather than starting an empty log over it. If `/data/kube32/store/journal.img` exists on internal flash, boot copies it into the `journal` partition, reads it back to verify, and deletes the file without overwriting a newer log already in the partition. The store reserves revisions on flash in blocks of 10,000 via `RevisionMark` records so `resourceVersion` never goes backwards across restarts. Watches opened before a restart receive `410` and relist. Pods already in `Succeeded` or `Failed` phase are not restarted after boot.
- Send `K32_CMD:STORE` on the serial console to print live keys, byte usage, sector usage, and revision counters.

