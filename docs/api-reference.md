# Kubernetes API coverage

The API server (`src/api/`) listens on port 6443. It serves TLS and plain HTTP/1.1 on the same port, detected from the first bytes of each connection. Large responses stream with chunked transfer encoding.

The kubelet sends [`Prefer: return=minimal`](https://www.rfc-editor.org/rfc/rfc7240.html#section-4.2) when it only needs to know whether a write succeeded. On ordinary API writes that return 200 or 201, this header requests an empty response with the original status code and `Preference-Applied: return=minimal`. This keeps every heartbeat from sending a full Node back to the worker. Reads and errors retain their response bodies. Older servers can ignore the preference.

## Authentication and TLS

Bearer token authentication is optional and off by default. Set or disable a token, 16 to 128 characters, over the serial console with `K32_CMD:TOKEN:<token>` or `K32_CMD:TOKEN:off`.

- Unauthenticated requests receive `401 Unauthorized` with a Status body.
- `/healthz`, `/livez`, `/readyz` and `/version` do not require authentication.
- [Enroll each worker](cluster-access.md#enroll-a-worker) over HTTPS with a credential for its Node. A legacy worker with the administrator token has full cluster access.
- With a board administrator token configured, [issue a scoped ServiceAccount token](cluster-access.md#namespace-access-for-an-operator) over HTTPS. `kubectl auth whoami` shows the identity. `kubectl auth can-i` evaluates its namespace permissions. With authentication off every caller has administrative access.

On first boot, the control plane generates an ECDSA P-256 key and self-signed certificate in NVS for `kube32-apiserver`, `localhost`, the node name and the node IP. Run `K32_CMD:CERT` on the console to print the PEM certificate.

`kubectl` only sends bearer tokens over HTTPS. [Configure kubeconfig](cluster-access.md#configuring-kubeconfig-for-tls-and-token-auth) with the board certificate and a private token file.

Without authentication, use `http://<control-plane-ip>:6443` and no credentials.

## Discovery

Discovery endpoints accept `GET` and `HEAD`. A fresh client can discover the entire API with two requests. Send `Accept: application/json;g=apidiscovery.k8s.io;v=v2;as=APIGroupDiscoveryList,application/json` to `/api` for core resources and `/apis` for named groups. Both return [aggregated discovery](https://kubernetes.io/docs/concepts/overview/kubernetes-api/#aggregated-discovery) with scopes, verbs, kinds, short names and subresources. The board also accepts `profile=nopeer`. Ordinary JSON requests still return `APIVersions` and `APIGroupList`.

| Path | Answer |
| --- | --- |
| `/version` | `gitVersion` `v1.33.0-kube32`, git commit, tree state, UTC build time, compiler, platform (`darwin/arm64`, `darwin/amd64`, `linux/amd64`, `linux/arm64`, `linux/riscv64`, `freertos/xtensa`, or `freertos/riscv32`), `kube32Version` (release version, such as `0.4.0`), and `maturity` (`verified`, `emulated`, or `experimental` — effective chip and board maturity). `goVersion` is empty |
| `/livez` | Liveness ping |
| `/readyz`, `/healthz` | [Readiness checks](operations.md#probes), 200 or 503. Use `?verbose` or a named check such as `/readyz/storage`. |
| `/metrics` | [Prometheus metrics](operations.md#scraping-prometheus-metrics). Requires the administrator when authentication is enabled |
| `/api`, `/api/v1` | core `v1` |
| `/apis`, `/apis/<group>`, `/apis/<group>/<version>` | `apps/v1`, `batch/v1`, `policy/v1`, `coordination.k8s.io/v1`, `discovery.k8s.io/v1`, `events.k8s.io/v1`, `networking.k8s.io/v1`, `authentication.k8s.io/v1`, `authorization.k8s.io/v1`, `rbac.authorization.k8s.io/v1`, `metrics.k8s.io/v1beta1`, `kube32.io/v1` |
| `/openapi/v3`, `/openapi/v3/<group version>` | OpenAPI v3 index and per-group documents listing the `fieldValidation` parameter without schemas. `/openapi/v2` and unknown groups return 404 |

## Resources

| Group | Kind | Short | Verbs and subresources | Notes |
| --- | --- | --- | --- | --- |
| core `v1` | Pod | `po` | get, list, watch, create, update, patch, delete; `status`, `log`, `eviction` | A running Pod bound to a node gets a grace period of 30 s by default. A finished Job Pod can wait for result accounting even with zero grace. See [Pod health checks](architecture/wasm-runtime.md#pod-health-checks). Create, update and non-status patch add 300 s `NoExecute` tolerations for `node.kubernetes.io/not-ready` and `node.kubernetes.io/unreachable` unless already tolerated. See [Pod placement](architecture/scheduler.md#place-pods-together-or-apart) and [Eviction](#eviction) |
| core `v1` | Node | `no` | get, list, watch, create, update, patch, delete; `status`, `proxy` | Registered by kubelets. `/api/v1/nodes/<node>/proxy/storage/<path>` supports `GET`, `PUT` and `DELETE` (`PUT` accepts chunked or `Content-Length` bodies up to 8 MiB on boards, 64 MiB on the simulator). `.../proxy/blobs[/<name>]` lists, reads, uploads (`PUT` requires `Content-Length` or `?size=<bytes>`), and deletes blobs ([Blobs](storage.md#blobs)). `.../proxy/modules`, `.../proxy/camera/snapshot[?quality=10..95]`, and `.../proxy/camera/preview` serve ESP-Mosaico module status and Camera frames on boards. `POST .../proxy/checkpoint/<ns>/<pod>/<container>` and `POST .../proxy/thaw/<ns>/<pod>/<container>` take and resume pod checkpoints ([Pod migration](migration.md#kubelet-endpoints)) |
| core `v1` | Namespace | `ns` | get, list, watch, create, update, patch, delete, update `finalize` | [Namespace lifecycle](#namespace-lifecycle) and the `kubernetes.io/metadata.name` label |
| core `v1` | ResourceQuota | `quota` | get, list, watch, create, update, patch, delete, read `status` | [Namespace budgets](#resource-quotas) for active Pods, CPU, memory, peripherals, storage and object counts |
| core `v1` | LimitRange | `limits` | get, list, watch, create, update, patch, delete | [Defaults and bounds](#limit-ranges) for containers, Pods and volume claims |
| core `v1` | Service | `svc` | get, list, watch, create, update, patch, delete | Resolves Ready backends for Ingress, `k32_http_call` and Service links |
| core `v1` | Endpoints | `ep` | get, list | Read-only. Computed on read from Services and their pods. The Endpoints of a Service that selects the driver pods of `OnDemand` Devices carry the annotation `kube32.io/on-demand-devices` ([Activation](devices.md#activation)) |
| core `v1` | ConfigMap | `cm` | get, list, watch, create, update, patch, delete | Stored in the object store |
| core `v1` | PersistentVolumeClaim | `pvc` | get, list, watch, create, update, patch, delete, read `status` | [Local flash and microSD volumes](storage.md#bind-a-claim-to-a-board) bind on first use. The spec is immutable. `kubectl get pvc -o wide` shows the board. |
| core `v1` | Secret | | get, list, watch, create, update, patch, delete | Stored in the object store |
| core `v1` | ServiceAccount | `sa` | get, list, watch, create, update, patch, delete | `POST /api/v1/namespaces/<ns>/serviceaccounts/<name>/token` accepts an `authentication.k8s.io/v1` TokenRequest over HTTPS. [Lifetime, audience and UID binding](cluster-access.md#what-the-control-plane-checks) |
| core `v1`, `events.k8s.io/v1` | Event | `ev` | get, list, watch, create, update, patch, delete | Kept in RAM, up to 64 events, and projected to both API groups |
| `apps/v1` | Deployment | `deploy` | get, list, watch, create, update, patch, delete; `status`, `scale` | [RollingUpdate and Recreate](deployments.md) using `pod-template-hash` |
| `apps/v1` | ReplicaSet | `rs` | get, list, watch, create, update, patch, delete, read `status`, get, update and patch `scale` | [Adopt and scale Pods](deployments.md#manage-running-pods-with-a-replicaset). [Deployment revisions](deployments.md#inspect-and-undo-a-rollout) are read-only |
| `apps/v1` | StatefulSet | `sts` | get, list, watch, create, update, patch, delete, read `status`, read and write `scale` | [Stable Pod names, headless Services and retained local claims](statefulsets.md) |
| `autoscaling/v2` | HorizontalPodAutoscaler | `hpa` | get, list, watch, create, update, patch, delete, read `status` | [Scale a Deployment, standalone ReplicaSet or StatefulSet](autoscaling.md) from Pod CPU and memory usage |
| `apps/v1` | DaemonSet | `ds` | get, list, watch, create, update, patch, delete, read `status` | [One Pod per eligible board](architecture/scheduler.md#daemonset). Supports RollingUpdate with maxUnavailable or maxSurge, minReadySeconds and OnDelete. |
| `apps/v1` | ControllerRevision | | get, list, watch | [DaemonSet](architecture/scheduler.md#inspect-and-undo-a-driver-update) and [StatefulSet](statefulsets.md#roll-out-a-change) history. The owning controller manages these records. |
| `policy/v1` | PodDisruptionBudget | `pdb` | get, list, watch, create, update, patch, delete, read `status` | Protect ready Pods during an [eviction](#eviction). [Drain example](operations.md#draining-a-board) |
| `batch/v1` | Job | `job` | get, list, watch, create, update, patch, delete, read `status` | [Indexed tasks, work queues, suspension, deadlines, retries and cleanup](architecture/scheduler.md#job) |
| `batch/v1` | CronJob | `cj` | get, list, watch, create, update, patch, delete, read `status` | [Recurring Jobs, time zones, missed starts, concurrency and history](architecture/scheduler.md#cronjob) |
| `coordination.k8s.io/v1` | Lease | | get, list, watch, create, update, patch, delete | Kept in RAM for node heartbeats with duration `max(15 s, 3 * heartbeat)`. `POST` and `PUT` upsert. When a lease expires, the node is marked `Ready=Unknown` (`NodeStatusUnknown`) with `node.kubernetes.io/unreachable:NoSchedule`. Its Ready Pods become `Ready=False` with reason `NodeNotReady`. After the eviction timeout (30 s by default) `node.kubernetes.io/unreachable:NoExecute` is added and pods are unbound and rescheduled once their matching `tolerationSeconds` elapses |
| `networking.k8s.io/v1` | Ingress | `ing` | get, list, watch, create, update, patch, delete | Routes HTTP traffic on port 80 |
| `networking.k8s.io/v1` | NetworkPolicy | `netpol` | get, list, watch, create, update, patch, delete | Validated and defaulted as by kube-apiserver. Egress rules restrict `k32_http_call` on the calling pod's node ([NetworkPolicy](networking.md#networkpolicy)); ingress rules are stored and not enforced |
| `discovery.k8s.io/v1` | EndpointSlice | | get, list | Read-only. Computed on read from Services and their pods |
| `metrics.k8s.io/v1beta1` | NodeMetrics, PodMetrics | | get, list | [CPU and memory samples](architecture/wasm-runtime.md#cpu-usage) tied to the running Pod UID, retained for 30 seconds |
| `rbac.authorization.k8s.io/v1` | Role, RoleBinding | | get, list, watch, create, update, patch, delete | Namespaced. RoleBinding subjects are ServiceAccounts. The Role reference is immutable. Writes require the administrator. |
| `authentication.k8s.io/v1` | SelfSubjectReview | | create | Current username, UID and groups |
| `authorization.k8s.io/v1` | SelfSubjectAccessReview, SelfSubjectRulesReview | | create | Check an operation or list rules in a namespace |
| `kube32.io/v1` | WorkerCredential | | get, list, create, update, delete | Cluster-scoped. One [worker credential](#worker-credentials) per Node name. Requires administrator access over HTTPS. |
| `kube32.io/v1` | FirmwareRollout | `fwr` | get, list, watch, create, update, patch, delete | Cluster-scoped. `spec.sha256` names the staged firmware image. Select boards with `spec.nodeSelector` and hold assignments with `spec.paused`. The controller records Node UIDs in `status.targets` and checks disruption budgets before each update. The API server serves staged firmware at `GET`/`DELETE /apis/kube32.io/v1/firmware` and `GET`/`PUT /apis/kube32.io/v1/firmware/image`. See [Firmware updates](firmware-updates.md#api). |
| `kube32.io/v1` | Device | `dev` | get, list, watch, create, update, patch, delete; `status`; `activate` (create) | A part wired to a node. `spec.driver` must be a driver of the catalog. The API server checks I2C addresses, multiplexer channels, pins, `activation` and `idleSeconds`, and stores addresses as `"0x77"`. A write to the object keeps `status`. A write to `status` changes nothing else. The Device controller runs the driver pod and Service and writes `status`. `POST .../devices/<name>/activate` reports a use of an `OnDemand` Device and stores nothing. See [Devices](devices.md). |
| `kube32.io/v1` | Checkpoint | `ckpt` | get, list, watch, create, update, patch, delete; `status`, `data` | A pod's snapshot. `spec.podName` is required and `spec.action` is `Save`, `Move` or `Copy`; a `Copy` names the pod it restores into in `spec.target.podName`. A write to the object keeps `status`. `GET` and `PUT` of `checkpoints/<name>/data` read and store the snapshot (`application/octet-stream`), kept in memory outside the object store. See [Pod migration](migration.md#checkpoint-objects-and-data). |

## Worker credentials

Prefer [`kube32 worker enroll`](cluster-access.md#enroll-a-worker) for provisioning. The API base path is `/apis/kube32.io/v1/workercredentials`. Use the Node's DNS label for `metadata.name`. The control plane owns all other fields.

| Request | Result |
| --- | --- |
| `POST` to the collection | Create with `{"metadata":{"name":"lab-worker"}}`. A duplicate name returns `409`. |
| `GET` on the collection or `/<name>` | Public metadata only. No token or verifier. |
| `PUT /<name>` | Rotate using the current `metadata.resourceVersion`. Include `metadata.uid` to check identity too. A stale revision returns `409`. |
| `DELETE /<name>` | Revoke the credential. Accepts `DeleteOptions.preconditions.uid` and `resourceVersion`. |

Successful creation and rotation return the new bearer credential once in `status.token` with `Cache-Control: no-store`. Keep the response out of logs. `dryRun=All` checks the request without issuing a token or changing the record. See [worker access](cluster-access.md#what-a-worker-can-do) for permissions, persistence and revocation.

## Namespace lifecycle

Create a [Namespace](https://kubernetes.io/docs/concepts/overview/working-with-objects/namespaces/) before submitting workloads to it. The API returns `404 NotFound` for a create in a missing namespace and `403 Forbidden` once cleanup begins. The same check covers dry runs, the first Lease renewal and Pods created by controllers. A body that names another namespace is rejected.

```sh
kubectl create namespace workshop
kubectl -n workshop create configmap settings --from-literal=period=30
kubectl delete namespace workshop --dry-run=server
kubectl delete namespace workshop --wait=false
kubectl wait --for=delete namespace/workshop --timeout=90s
```

The board protects `default`, `kube-system`, `kube-public`, `kube-node-lease` and `kube32-cluster` from deletion. On upgrade it creates missing Namespace records for valid namespace names found in the recovered registry, keeping the stored workloads. The federation bridge provisions a missing downstream namespace when forwarding the first upstream Pod and leaves shared namespaces in place after Pod deletion.

Deleting a Namespace returns `202` and sets `status.phase` to `Terminating`. The control board journals that decision before deleting content. It removes workload owners, stops their Pods and then releases dependent objects such as network policies, Secrets and volume claims. Each pass changes at most eight children per namespace. A board restart resumes cleanup. Recreating the name after deletion gives it a new UID.

If deletion takes longer than expected, run `kubectl get namespace workshop -o yaml` and inspect `status.conditions`. A condition identifies a remaining object, a pending [finalizer](https://kubernetes.io/docs/concepts/overview/working-with-objects/finalizers/) or a failed cleanup step. Let the controller that owns each finalizer finish its work. It can remove its entry from a child's `metadata.finalizers` or update a Namespace's `spec.finalizers` with `PUT /api/v1/namespaces/workshop/finalize` using the current `resourceVersion`. The API keeps the built-in `kubernetes` finalizer until the content sweep completes.

**Retained storage.** Deleting a Namespace removes its claim records. [Files on local flash and microSD](storage.md) remain on the board. Check those directories before reusing a namespace and claim name for a different workload.

## Resource quotas

Use a [ResourceQuota](https://kubernetes.io/docs/concepts/policy/resource-quotas/) to cap requests from a namespace across the cluster. A quota applies to API clients, controller-created objects and server-side dry runs. Each write that increases usage must fit every matching quota. A rejected request returns `403 Forbidden` with the quota name, requested increase, current usage and limit. A Deployment that cannot create a replica reports `ReplicaFailure` and retries.

Try the [board budget](https://github.com/arterialist/kube32/blob/main/examples/board-quota.yaml) on three Ready boards. Start in a fresh namespace with a two-Pod limit, inspect the third replica's failure and then raise the limit.

```sh
kubectl create namespace sampling
kubectl -n sampling apply -f examples/board-quota.yaml
kubectl -n sampling apply -f examples/spread.yaml
kubectl -n sampling wait --for=condition=ReplicaFailure deployment/distributed
kubectl -n sampling describe quota board-budget
kubectl -n sampling describe deployment distributed
kubectl -n sampling patch quota board-budget --type=merge -p '{"spec":{"hard":{"pods":"3"}}}'
kubectl -n sampling rollout status deployment/distributed
kubectl -n sampling get pods -o wide
kubectl delete namespace sampling
```

| Key in `spec.hard` | What counts |
| --- | --- |
| `pods` | All Pods except those in `Succeeded` or `Failed`, including Pending Pods awaiting hardware |
| `requests.cpu` or `cpu` | CPU requests of active Pods. A missing request defaults to the corresponding limit. |
| `limits.cpu` | CPU limits of active Pods. `1000m` is one core. |
| `requests.memory` or `memory` | Container memory requests plus Wasm runtime overhead. An omitted request defaults from the limit. |
| `limits.memory` | Container limits plus runtime overhead |
| `requests.esp32.io/psram` | Requested PSRAM bytes |
| `requests.esp32.io/gpio`, `requests.esp32.io/adc`, `requests.esp32.io/i2c`, `requests.esp32.io/uart`, `requests.esp32.io/rmt-tx`, `requests.esp32.io/rmt-rx` | [Peripheral requests](peripherals.md) by count or number. An input pin counts toward GPIO. Both `esp.io/` and `esp32.io/` requests charge the same budget. |
| `requests.storage`, `persistentvolumeclaims` | Requested bytes and the number of claims, including pending claims. Prefix either key with `kube32-sd.storageclass.storage.k8s.io/` or `kube32-local.storageclass.storage.k8s.io/` to constrain one storage class. |
| `configmaps`, `secrets`, `services`, `resourcequotas` | Stored objects of each kind |
| `count/<resource>` or `count/<resource>.<group>` | Stored namespaced records, including completed Pods. Examples include `count/pods`, `count/deployments.apps`, `count/jobs.batch` and `count/devices.kube32.io`. |

With a CPU or memory quota, every new container needs the corresponding request or limit. A [LimitRange](#limit-ranges) can supply missing values. A limit alone satisfies a request quota. Lowering a budget leaves existing Pods running. Updates that reduce consumption can proceed immediately. The [scheduler](architecture/scheduler.md) still checks hardware availability on individual boards.

The control board measures current objects under the registry write lock, including after a restart. `status.used` refreshes asynchronously and can lag briefly. The controller recalculates it from the registry. Scopes, scope selectors and unknown resource keys return `422 Invalid`. Anyone who can edit a quota can change its limits.

## Limit ranges

Use a [LimitRange](https://kubernetes.io/docs/concepts/policy/limit-range/) to give each container CPU and memory budgets before the scheduler picks a board. The [board example](https://github.com/arterialist/kube32/blob/main/examples/board-limits.yaml) requests `125m` of CPU and 32 KiB of memory, with limits of `500m` and 64 KiB. It caps each Pod at one core, 128 KiB of declared memory and 64 KiB of PSRAM, and each volume claim at 64 KiB.

```sh
kubectl create namespace lab
kubectl -n lab apply -f examples/board-limits.yaml
kubectl -n lab apply -f examples/board-quota.yaml
kubectl -n lab create quota compute --hard=requests.cpu=250m,limits.cpu=1
kubectl -n lab describe limits/board-limits
kubectl -n lab run preview --image=embedded/echo:v1 --dry-run=server -o yaml
kubectl -n lab create deployment sampling --image=embedded/echo:v1 --replicas=2
kubectl -n lab rollout status deployment/sampling
kubectl -n lab get pods -o custom-columns='NAME:.metadata.name,REQUEST:.spec.containers[0].resources.requests.memory,LIMIT:.spec.containers[0].resources.limits.memory'
kubectl -n lab describe quota board-budget
kubectl -n lab describe quota compute
kubectl delete namespace lab
```

`kubectl run` validates the image name locally. Use `embedded/echo:v1` on the command line. It selects the same built-in module as `wasm://embedded/echo:v1` in a manifest.

| `spec.limits[].type` | Resources | Rules |
| --- | --- | --- |
| `Container` | `cpu`, `memory`, `esp32.io/psram` | `min`, `max`, `default`, `defaultRequest`, `maxLimitRequestRatio` |
| `Pod` | `cpu`, `memory`, `esp32.io/psram` | `min`, `max`, `maxLimitRequestRatio` on container totals before Wasm overhead |
| `PersistentVolumeClaim` | `storage` | `min` and `max` on the requested size |

Each type can appear once per policy. A container's explicit CPU or memory limit supplies a missing request first. For omitted values the policy uses `max` as the default limit and that limit as the default request. A minimum alone supplies the default request. PSRAM requests and limits must agree. A container default for PSRAM reserves it for every container that omits it. Use a Pod maximum to cap optional PSRAM without reserving it.

Ratios require positive requests and limits. A ratio of `1.5` or `1500m` permits a 48 KiB limit on a 32 KiB request. Ratios accept up to three decimal places. Invalid policies and unsupported resources return `422 Invalid`. A Pod or claim outside an allowed range returns `403 Forbidden`. All matching ranges apply, so keep defaults for a resource in one policy.

The control board applies defaults to new Pods, including controller-created Pods. It leaves workload templates and existing Pods unchanged. Editing a Pod's resources checks the current bounds. Quota accounting includes the Wasm overhead computed after defaulting. Server-side dry runs show the resulting Pod without reserving capacity.

## Pod status

New Pods start in `Pending`. The main Pod endpoint ignores `status` on create, update and patch, so reapplying an exported manifest preserves the latest health report. The kubelet writes to `/api/v1/namespaces/<ns>/pods/<name>/status` with the Pod UID. A report from an earlier Pod with the same name returns `409`. A status patch can also update the kubelet's `kube32.io/needs` annotation. It cannot change ownership, labels or the node binding.

The API server timestamps `Ready` transitions on its own clock when synchronized. Repeated reports of the same state preserve the transition time. Controllers measure `minReadySeconds` with monotonic time, starting when they observe readiness. A control-plane restart starts a new observation. Before time sync, a write to that Pod also restarts the observation because a brief readiness loss could have occurred between controller passes.

## Finalizers

Use `metadata.finalizers` when an external controller needs time to clean up a resource. For example, an archive controller can keep a Pod record until it has copied the last sensor readings. Give each controller a qualified name such as `sampling.example.org/archive`. kube32 checks that names are unique and rejects new entries once deletion starts. The controller that adds a finalizer must also handle its release. RAM-only Events and Leases cannot carry finalizers.

A `DELETE` with an outstanding external finalizer returns `202 Accepted`. The name and UID stay reserved. A watch reports the pending deletion as `MODIFIED`. Once cleanup and any required worker shutdown finish, the watch reports `DELETED`. The control board recovers pending cleanup from the registry after reboot. Namespace cleanup has its own [finalize endpoint](#namespace-lifecycle).

The following example acts as the only cleanup controller for a disposable ConfigMap. The JSON Patch tests both the UID and the entry it removes, so a retry cannot remove a different controller's finalizer or act on a replacement.

```sh
kubectl create configmap session --from-literal=sample=42
kubectl patch configmap session --type=merge -p '{"metadata":{"finalizers":["sampling.example.org/archive"]}}'
uid=$(kubectl get configmap session -o jsonpath='{.metadata.uid}')
kubectl delete configmap session --wait=false
kubectl get configmap session -o json > session.json
kubectl patch configmap session --type=json -p "[
  {\"op\":\"test\",\"path\":\"/metadata/uid\",\"value\":\"$uid\"},
  {\"op\":\"test\",\"path\":\"/metadata/finalizers/0\",\"value\":\"sampling.example.org/archive\"},
  {\"op\":\"remove\",\"path\":\"/metadata/finalizers/0\"}
]"
kubectl wait --for=delete configmap/session --timeout=10s
```

The Job controller owns `batch.kubernetes.io/job-tracking` on its Pods. It releases that entry after recording a result. The scheduler releases `kubernetes.io/pvc-protection` after the last writer stops. Other finalizers remain in both cases.

## Pod deletion

The default grace period comes from `spec.terminationGracePeriodSeconds` and falls back to 30 seconds. A `DeleteOptions.gracePeriodSeconds` override takes precedence. For a running Pod with positive grace, the control board marks the Pod as terminating. The kubelet stops the task and acknowledges deletion with the Pod UID and node name. Until then the scheduler continues to account for its binding and normal Service traffic no longer goes to it.

Upgrade the control board and workers before using Pod finalizers. Older kubelets omit the node name on shutdown. With an external finalizer, even a zero-grace request keeps the record. Once the kubelet confirms a running task has stopped, the Pod shows `Failed` with reason `Terminated`. It no longer reserves memory or pins. A task that had already completed keeps its result. A Job cancellation does not consume a retry.

Before UTC sync, `metadata.deletionGracePeriodSeconds` records the deletion request even when `metadata.deletionTimestamp` is absent. Both fields belong to the API server. Once the clock synchronizes, kube32 can fill in the time of a deletion observed during the same boot. It leaves unknown creation times from older boots unset.

If the worker is unreachable, an ordinary delete can wait for reconnection or node lifecycle cleanup. A zero-grace delete can remove a binding while the disconnected worker still runs its old task. Confirm the board has stopped that workload before forcing deletion of a Pod that owns hardware.

## Eviction

`POST /api/v1/namespaces/<ns>/pods/<name>/eviction` takes a `policy/v1` `Eviction` and answers `201` with a `Status`. Discovery lists the subresource, so `kubectl drain` uses it.

- A running pod that can move gets a `Move` Checkpoint with the label `kube32.io/trigger: eviction`. The Checkpoint controller moves the pod to another node. The replacement keeps the pod's name and has a new uid. A second eviction of the same pod finds the move under way and answers `201` again.
- A pod that cannot move is deleted as `DELETE` deletes it, with `deleteOptions.gracePeriodSeconds` when the body gives one. A pod cannot move when its spec holds a blocker, when its policy is `Never`, or when it is not running.
- A queued move records the source Pod UID and grace period. If the move fails before replacement, the controller uses that grace period to delete the original Pod. A different Pod that reused its name is left alone.
- Set `deleteOptions.preconditions.uid` or `resourceVersion` to reject changes to the target with HTTP 409. Both JSON and protobuf evictions support `deleteOptions.dryRun: ["All"]` and `?dryRun=All`. A preview creates no Checkpoint and deletes no Pod.
- An unknown Pod returns `404`. A PodDisruptionBudget that prevents eviction returns `429 TooManyRequests` with `Retry-After` and the budget name. An eviction matching multiple budgets returns `500`. A Pending, Succeeded, Failed or already terminating Pod bypasses this check.

### PodDisruptionBudget

Use `/apis/policy/v1/namespaces/<ns>/poddisruptionbudgets`. Set one of `spec.minAvailable` and `spec.maxUnavailable` to a nonnegative integer or a percentage from `"0%"` to `"100%"`. Both percentages round up. A missing or null `selector` matches nothing. An empty `selector: {}` matches every Pod in the namespace. Selectors support `matchLabels` and `matchExpressions`.

- An integer `minAvailable` supports arbitrary Pods. Percentages and `maxUnavailable` require a Deployment, standalone ReplicaSet or StatefulSet owner. The control plane sums their desired replica counts once per owner UID. An unknown scale produces `DisruptionAllowed=False` with reason `SyncFailed` and zero permitted disruptions.
- A healthy Pod is Running, Ready, and neither terminating nor reserved by an eviction or [firmware update](firmware-updates.md#availability-during-maintenance). A running Pod that is not Ready may be evicted when `currentHealthy >= desiredHealthy` under the default `IfHealthyBudget` policy. Set `unhealthyPodEvictionPolicy: AlwaysAllow` to allow eviction of an unhealthy Pod even below that threshold.
- The workload controller publishes `observedGeneration`, `expectedPods`, `currentHealthy`, `desiredHealthy`, `disruptionsAllowed`, `conditions` and any `disruptedPods` awaiting a move. Eviction checks the current objects, including queued moves, even before status catches up. Only the controller writes status.

See the upstream [PodDisruptionBudget guide](https://kubernetes.io/docs/tasks/run-application/configure-pdb/) for selector and percentage examples.

See [Pod migration](migration.md#drain-and-evictions).

## Checkpoint status

The Checkpoint controller writes `status` of each `kube32.io/v1` Checkpoint. The API server adds `imageSha256`, `snapshotSha256`, `sizeBytes` and `podTimeMs` when it stores the data:

| Field | Meaning |
| --- | --- |
| `phase` | `Pending`, `Saving`, `Saved` (Save), `Moving`, `Completed` (Move), `Copying`, `Completed` (Copy) or `Failed` |
| `nodeName` | The node the pod ran on when the snapshot was taken |
| `targetNode` | Move: the node the replacement runs on. Copy: the node the target pod restores on |
| `newPodName` | Move: the replacement's name, the pod's own. Copy: the target pod |
| `imageSha256` | SHA-256 of the pod's module, from the snapshot |
| `snapshotSha256` | The snapshot's trailer, the SHA-256 of its bytes before it |
| `sizeBytes` | Size of the checkpoint's data |
| `podTimeMs` | The pod's clock (`k32_time_ms`) at the snapshot |
| `takenAt`, `finishedAt` | Wall-clock times, when the control plane has a clock |
| `message` | What happened, or why the checkpoint failed |
| `blockers` | Why the pod cannot move, one line each |

See [Pod migration](migration.md) for the phases and the retention of Checkpoints.

## Annotations

| Annotation | On | Meaning |
| --- | --- | --- |
| `kube32.io/migration` | Pod | `OnDrain` (default), `Never` or `Auto`. See [Policies](migration.md#policies) |
| `kube32.io/placement` | Pod | With `Auto`: `fastest` runs the pod on the fastest node, by `kube32.io/interp-mops`; `hardware` on a node with the devices its current step needs. See [Hardware-following pods](migration.md#hardware-following-pods) |
| `kube32.io/needs` | Pod | The devices the current step of a hardware-following pod needs: resource names such as `hardware.kube32.io/speaker`, comma-separated, empty for none. The pod's kubelet writes it from `k32_need`; the scheduler and the Checkpoint controller place the pod by it |
| `kube32.io/prefer-nodes` | Pod | Nodes the scheduler prefers among those that fit the pod, best first: node names or `<label>=<value>`, comma-separated. A node that matches an earlier entry wins over the other scores |
| `kube32.io/checkpoint-interval` | Pod | Save the pod's state at this interval (`"60s"`, `"5m"`), 10 s at the least |
| `kube32.io/restore-from` | Pod | The Checkpoint the kubelet restores the pod from. The Checkpoint controller and the node lifecycle controller set it and remove it once the pod runs |
| `kube32.io/blobs` | Pod | Comma-separated blob names the pod may open via `k32_blob_open` |
| `kube32.io/mcp-tools` | Service | JSON array of custom MCP tool definitions exposed by `kube32 mcp` ([MCP server](mcp.md)) |
| `kube32.io/notes` | Device, Pod, Service | Plain-text description surfaced to AI agents by `kube32 mcp` |
| `kube32.io/limits` | Device | Per-line safety rules enforced on Device actions and readings by `kube32 mcp` |
| `kube32.io/on-demand-devices` | Endpoints | `<device>:<node>:<idleSeconds>[,...]` hint for `OnDemand` Device activation |
| `kube32.io/interp-mops` | Node | Interpreter speed the node measured at boot, millions of wasm3 operations per second |
| `kube32.io/trigger` (label) | Checkpoint | What created it: `periodic`, `eviction`, `memory-pressure`, `placement` or `hardware` |

`POST /apis/kube32.io/v1/egress` is the egress gateway: it makes the `https://` calls of pods on workers, for nodes only. See [Networking](networking.md#egress-gateway).

`GET /apis/kube32.io/v1/images/<sha256>` returns a module that a Pod or pod template carried inline (`application/wasm`, with `Content-Length`). A Pod, Deployment, ReplicaSet, StatefulSet, DaemonSet, Job or CronJob written with the annotation `kube32.io/wasm-base64` is stored with `kube32.io/wasm-sha256` and `kube32.io/wasm-size` in its place, and the module is stored under the digest. On a CronJob put the annotation in `spec.jobTemplate.spec.template.metadata.annotations`. See [Writing app pods](app-development.md#inline-image-kube32-deploy).

## Node annotations

`GET /api/v1/nodes/{name}?kube32Annotation=kube32.io/firmware` returns a `meta.k8s.io/v1` `PartialObjectMetadata` with the Node name and just the requested annotation. The annotations map is empty when the key is absent. A worker polling for firmware also accepts a full Node from older servers.

| Annotation | Set by | Value |
| --- | --- | --- |
| `kube32.io/interp-mops` | Kubelet, once at boot | The interpreter's speed: millions of wasm3 operations per second on a fixed integer kernel, timed on the stack and memory the node gives pods: the fastest of 10 runs a random 25 to 75 ms apart, by the CPU time the interpreter ran, e.g. `"6.88"` on a Cardputer |
| `kube32.io/interp-check` | Kubelet, once at boot | `ok` when the interpreter computes 64-bit integer values right on a fixed module: a global, `i64.load` in each form, locals and arguments over a call, and a host call's result. Otherwise `failed: <step>`, and pods on the node get wrong 64-bit values |
| `kube32.io/memory-free`, `heap-free`, `psram-free`, `system-reserved` | Kubelet, per heartbeat | Free pod-allocatable bytes, free internal heap, free PSRAM, and system-reserved bytes |
| `kube32.io/free-peripherals` | Kubelet, per heartbeat | Versioned masks of available pins, ADC channels, buses and ports, followed by the board's pin map. Used for [peripheral reservations](architecture/scheduler.md#peripheral-reservations). Use resource requests to reserve hardware. |
| `kube32.io/i2c-devices` | Kubelet | JSON list of discovered I2C parts and multiplexer channels |
| `kube32.io/firmware*` | Rollout / Kubelet | Target hash, running version/SHA-256/slot/state, and last failed image hash |
| `kube32.io/left` | `kube32-sim` worker | Set to `"true"` while a simulator worker drains before exiting |

## Node labels and system info

Every kubelet sets these labels on its Node when it registers, and again over a Node that outlived it:

| Label | Value |
| --- | --- |
| `kubernetes.io/hostname` | The node's name |
| `kubernetes.io/arch` | The CPU architecture the node's build runs on: `xtensa` (ESP32, ESP32-S2, ESP32-S3), `riscv32` (ESP32-S31, ESP32-C3, ESP32-C5, ESP32-C6, ESP32-C61, ESP32-H2, ESP32-P4), `arm64`, `amd64`, or `riscv64` (`kube32-sim`) |
| `kubernetes.io/os` | `freertos` on a board, `linux` or `darwin` for `kube32-sim` by its host |
| `node-role.kubernetes.io/control-plane`, `node-role.kubernetes.io/worker` | The node's role, empty value |
| `kube32.io/chip` | ESP-IDF target of the running firmware, for example `esp32s3`, `esp32s31`, `esp32c6`, or `esp32p4` |
| `kube32.io/board` | The board profile ([Board profiles and labels](hardware-spec.md#board-profiles-and-labels)) |
| `kube32.io/maturity` | Effective hardware maturity (`max(chip, board)`): `verified`, `emulated`, or `experimental` ([Hardware maturity](hardware-spec.md#hardware-maturity-and-chip-support-matrix)) |
| `kube32.io/simulator` | `"true"` on `kube32-sim` nodes (except Linux board mode) |
| `i2c.kube32.io/0x<addr>` | `bus-<n>` or `bus-<n>.mux-<hh>.<channel>` for discovered I2C parts |
| `hardware.kube32.io/camera`, `interact`, `mosaico.kube32.io/slot-left`, `slot-right` | Set on ESP-Mosaico boards when expansion modules or slot EEPROMs are present |

The architecture and OS names follow Go's `GOARCH` and `GOOS` where Go has one; Xtensa and 32-bit RISC-V have none, so they are `xtensa` and `riscv32`. Heartbeats leave labels as they are, so a label a user sets stays.

`status.nodeInfo` carries the same build facts:

| Field | Value |
| --- | --- |
| `architecture` | As `kubernetes.io/arch` |
| `operatingSystem` | As `kubernetes.io/os` |
| `osImage` | `kube32 <version> (<ESP-IDF version or host OS>)` |
| `kernelVersion` | `FreeRTOS <version>` on a board, the host kernel's release for `kube32-sim` |
| `kubeletVersion` | `v1.33.0-kube32` |
| `containerRuntimeVersion` | `wasm3://<version>` |

```
kubectl --context kube32 get nodes -L kubernetes.io/arch,kubernetes.io/os
```

## kubectl and k9s

[Server-side apply](server-side-apply.md) lets multiple managers share a workload. Use `kubectl apply --server-side --field-manager=fleet -f manifest.yaml`. Add `--dry-run=server -o yaml` to preview the merged resource and check for ownership conflicts.

`kubectl` and `k9s` work without extra flags. Supported commands include `get`, `describe`, `apply`, `create`, `delete`, `patch`, `scale`, `logs`, `top`, `events`, `cordon`, `uncordon`, `drain` and `auth can-i`.

The client can send `Accept: application/json;as=Table;v=v1;g=meta.k8s.io`. List and single-object `GET` requests then return `meta.k8s.io/v1` Table responses for Pod, Node, Deployment, ReplicaSet, Event, Namespace, ResourceQuota, LimitRange, Service, ConfigMap, Secret, ServiceAccount, Role, RoleBinding, Lease, Ingress, NetworkPolicy, Endpoints, EndpointSlice, DaemonSet, StatefulSet, HorizontalPodAutoscaler, ControllerRevision, Job, CronJob, PersistentVolumeClaim, PodDisruptionBudget, FirmwareRollout, Device and Checkpoint. Metrics return plain objects for client-side printing.

HTTP/1.1 clients must read through the final chunk of a list or discovery reply before reusing the TLS connection. A disconnected stream can leave a partial JSON document. Start that request again if the final chunk is missing.

OpenAPI v3 documents advertise `fieldValidation`. When `kubectl` sends `fieldValidation=Strict`, the server rejects unknown top-level and `metadata` fields with `400 BadRequest`:

```
$ kubectl apply -f typo.yaml        # metadata.lables instead of metadata.labels
Error from server (BadRequest): error when creating "typo.yaml": strict decoding error: unknown field "metadata.lables"
```

Write requests honour `dryRun=All` in the query string or in a `DeleteOptions` request body. The server validates the request and checks preconditions without writing to the store or firing watch events.

Each Pod create assigns a new `metadata.uid` and returns the stored `metadata.resourceVersion`. Include the UID on a Pod update to target one incarnation of a name. Include the version to require an unchanged object. For a delete use `preconditions.uid` and optionally `preconditions.resourceVersion` in `DeleteOptions`. An Eviction takes the same fields under `deleteOptions`. A stale precondition returns `409 Conflict`. Repeating a graceful delete leaves a terminating Pod in place until the kubelet finalizes it with zero grace. Kubelets include the UID on status reports and final deletes, and the assigned `nodeName` in the status request query so a former worker cannot overwrite status after a move.

`application/merge-patch+json` applies a recursive JSON merge where objects merge and arrays or scalars replace. `application/strategic-merge-patch+json` also merges the lists of the core types by their key, for example containers by `name` and conditions by `type`. `application/json-patch+json` applies an RFC 6902 list of `add`, `remove`, `replace`, `move`, `copy` and `test` operations at RFC 6901 JSON Pointer paths (`kubectl patch --type json`), on every resource that accepts a patch, including `status` and the Deployment `scale` subresource, where the paths address the `Scale` object. A JSON Patch applies whole or not at all: an operation that fails, a `test` that does not hold included, answers `422 Invalid` with the operation's message and stores nothing. A body that is not an array answers `400 BadRequest`, and more than 10000 operations `413 RequestEntityTooLarge`. A `test` of `/metadata/resourceVersion` makes the patch conditional on the version the client read. `PUT` and `PATCH` preserve `uid`, `creationTimestamp` and `status`, and increment `metadata.generation` when `spec` changes.

`fieldSelector` supports `=`, `==` and `!=` on any dotted path. `labelSelector` supports `=`, `==`, `!=`, `in`, `notin`, `key` and `!key`. List endpoints honour `limit` and `continue` and set `remainingItemCount` in the list metadata. Pod list endpoints accept `?inlineImages=omit` (used by the kubelet) to omit `kube32.io/wasm-base64` annotation payloads.

For a large collection use `kubectl get pods -A --chunk-size=10`. Each page of stored objects keeps the first page's `metadata.resourceVersion`. The control plane retains just the requested page during a scan and uses its watch history to reconstruct changes since that revision. Pass the opaque `continue` token to the same path with the same selectors. A `410 Expired` means the board has dropped the required history. Discard the partial list and start again.

A list with `resourceVersionMatch=Exact` requests a specific positive revision. `NotOlderThan` accepts more recent state. A positive `resourceVersion` with `limit` also requests the exact revision when the match rule is omitted. After the last page, start a watch at the **list** revision to receive subsequent changes. See [Kubernetes API concepts](https://kubernetes.io/docs/reference/using-api/api-concepts/#resource-versions).

`GET /api/v1/namespaces/{ns}/pods/{name}/log` supports `follow`, `previous`, `timestamps`, `tailLines`, `sinceSeconds`, `sinceTime`, `limitBytes` and `container`. Use one time filter per request. A positive byte limit applies across both history and live output. A follow stream ends when the container exits, restarts, or is replaced. Logs live in a `16 KiB` RAM ring per pod on boards with PSRAM (`4 KiB` for the previous instance on control planes), `1 KiB` without PSRAM, and `16 KiB` on the simulator. On ESP32 boards with a microSD card mounted (and on the simulator), nodes also write `<root>/kube32/logs/<ns>_<pod>/<container>.log`, capped at 32 KiB and rotated to `.log.1` on restart (internal SPI NOR flash is not written for logs).

## Watches

`?watch=true` works on every stored resource collection. One hub thread in `include/api/watch_hub.hpp` owns all watch and log-follow streams.

With selectors, a matching object appears as `ADDED` when it enters the set, `MODIFIED` while it stays in the set and `DELETED` when it leaves. The deletion event contains the last matching object with the revision of the change. This also applies to replayed events. Each `BOOKMARK` covers the changes already sent on that stream.

| Setting | Value |
| --- | --- |
| Concurrent streams | 8 on a board with PSRAM, 4 without, 16 on the simulator; `429 TooManyRequests` past the limit |
| Queue per stream | 16 events; overflow sends `410 Expired` and closes the stream |
| Replay ring for `resourceVersion=N` | Up to 32 events and 64 KiB of keys and object data, including previous values. Older versions get `410 Expired`. |
| Bookmarks | every 30 s with `allowWatchBookmarks=true` |
| `sendInitialEvents=true` | initial `ADDED` events followed by a `BOOKMARK` annotated `k8s.io/initial-events-end` |
| Stream lifetime | 1800 s, or `timeoutSeconds` |

## Typed clients

The server accepts Kubernetes protobuf requests for `ConfigMap`, `Secret`, `Namespace`, `ResourceQuota`, `LimitRange`, `Service`, `Pod`, `PersistentVolumeClaim`, `Deployment`, `ReplicaSet`, `DaemonSet`, `StatefulSet`, `Scale`, `HorizontalPodAutoscaler`, `Job`, `CronJob`, `PodDisruptionBudget`, `Eviction` and `DeleteOptions`. This supports typed commands such as `kubectl create quota` and `kubectl drain`. ServiceAccounts, TokenRequests, Roles, RoleBindings and self reviews also accept protobuf. Responses use JSON.

Typed clients can update `pods/status`, including conditions, container state, exit codes and timestamps. For deletion, `DeleteOptions.dryRun` must be an array such as `["All"]`. The server decodes it before processing preconditions or changing the object.

The decoder covers the fields kube32 uses. In Pods and workload templates it preserves placement rules, memory overhead, container resource requests and limits, environment sources, capabilities, HTTP probes, hostnames, service links, termination grace periods, PVC references and volume mounts. Unrecognized fields in the binary format are skipped. Use JSON when clients need to retain other fields. Unsupported protobuf kinds return `415 UnsupportedMediaType`.

## Limitations

- [Server-side apply](server-side-apply.md#api-and-board-limits) accepts JSON request bodies under `application/apply-patch+yaml`. Use `kubectl` to apply YAML files.
- A persisted create or update that exceeds the object store capacity returns `500 InternalError` (`object store is full: X of Y bytes in use, N more needed`), checked before writing; shrinking writes always pass, and a lost create race returns `409 AlreadyExists`.
- RBAC supports namespaced Roles and RoleBindings for ServiceAccounts. Cluster access requires the administrator.
- `Endpoints` and `EndpointSlice` are read-only and do not support `watch`.
- Scale or update a Deployment through its own API. Its revision ReplicaSets reject writes with HTTP 405. Standalone ReplicaSets support background, foreground and orphan deletion of controlled Pods.
- `deletecollection`, `exec`, `attach` and `portforward` are not supported.
- `fieldValidation=Strict` checks top-level and `metadata` fields only, so unknown fields nested inside `spec` are accepted.
- Endpoints and EndpointSlices are computed from live backends. A continuation that requires rebuilding an older view returns `410 Expired`.
- Request bodies are capped at 2 MiB on regular routes (which decode chunked transfer encoding; streaming storage and firmware uploads accept chunked bodies as well, while `PUT .../checkpoints/<name>/data` and `PUT .../proxy/blobs/<name>` without `?size=<bytes>` return `411`), and headers larger than the 4 KiB board receive buffer return `431`.
