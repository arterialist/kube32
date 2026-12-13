# Scheduler and controllers

Seven control loops run on the control plane next to the API server:

- `src/scheduler/scheduler.cpp`
- `src/controller/node_lifecycle_controller.cpp`
- `src/controller/deployment_controller.cpp`
- `src/controller/workload_controller.cpp`
- `src/controller/device_controller.cpp`
- `src/controller/checkpoint_controller.cpp`
- `src/controller/firmware_rollout_controller.cpp` (ticked every 3 s from the housekeeping loop)

The Deployment, ReplicaSet, DaemonSet, StatefulSet, Job, CronJob, Device and Checkpoint controllers watch the object store, as Kubernetes controllers watch the API server. A controller runs a pass when an object that it reads changes, when a wait that it set ends, and every 30 s without a change, which repairs what a missed change would leave. Changes to Node objects count only when they touch a field that the controller reads, so node heartbeats cause no passes. Passes are at least 1 s apart (2 s for the Device controller), or `--reconcile-interval` on the simulator.

The workload loop also advances [Namespace deletion](../api-reference.md#namespace-lifecycle) and publishes [ResourceQuota usage](../api-reference.md#resource-quotas). Admission checks a growth in usage against live objects under the same lock that inserts the object. Concurrent requests for the last GPIO allocation cannot both succeed.

## Scheduler

The API server and the Deployment, ReplicaSet, Job, DaemonSet, StatefulSet and Device controllers share one Pod creation path. It applies [LimitRange defaults](../api-reference.md#limit-ranges), computes Wasm memory overhead, and then calls the scheduler. Before a write becomes visible, the registry checks the current resource bounds and [namespace budgets](../api-reference.md#resource-quotas) under its write lock.

The scheduler binds pods created without `spec.nodeName` during the create request. It holds the same lock across selection and insertion for API requests, Deployments, Jobs, DaemonSets and Devices. Each decision sees the reservations made by earlier creates. A successful insert publishes the corresponding scheduling event. A board with an active [firmware update](../firmware-updates.md#availability-during-maintenance) is excluded until it confirms the image or reports failure. A Pod submitted with `nodeName` set bypasses selection and capacity checks. Use a node selector to keep those checks.

The scheduling loop handles unbound pods and pods whose node was deleted. It skips completed and terminating pods and checks the resource version before acting on a queued pod.

- It tries a pod that it has not tried yet, or one that changed since its last attempt, at its next pass.
- It tries a pod that did not fit again after a change that can make it fit: a Pod or Namespace created, changed or deleted, or a Node whose labels, spec, `Ready` condition or resources change. Node heartbeats that change nothing else are not such a change.
- After each attempt that fails, a pod waits for its back-off before the next one: 1 s, doubled per attempt up to 10 s.
- Without a change, it tries every pod that does not fit every 5 minutes.

Passes are at least 3 s apart on hardware and `--reconcile-interval` apart on the simulator. An attempt that ends with the same verdict leaves the pod unchanged and records a `FailedScheduling` event.

Each decision reads bound Pods in one pass, then parses and scores one Node at a time. For topology rules the scheduler keeps counts per board and domain. A Pod requesting peripherals also needs a temporary inventory per Node. Run `build/test_api_memory --placement` after a host build to measure temporary heap use. The test allows 24 KiB for 32 Nodes with 1 KiB of annotations each and 64 bound Pods, or 32 KiB with two spread constraints, inter-Pod affinity and a pin claim. It excludes storage for the cluster itself. Larger individual manifests or more rules can require more space.

### Filters

Candidate nodes must pass each filter in order:

1. Excluded source node check (when selecting a migration target).
2. The Node is `Ready`. A cordoned board requires a toleration for `node.kubernetes.io/unschedulable:NoSchedule`.
3. `nodeName` matches if specified.
4. The Node matches `nodeSelector` and required node affinity. The Pod tolerates any `NoSchedule` and `NoExecute` taints. Its [embedded image](#place-pods-by-embedded-image) and [local volume](../storage.md) must be available on that board.
5. The node runs fewer pods than its allocatable `pods` ("Too many pods"); every bound pod that has not finished counts. The kubelet admits at most `pods` pods at once (64) and fails one more with reason `OutOfpods`, as the Kubernetes kubelet does past `maxPods`. 64 is the number of pods for which the runtime keeps a memory account on a board; memory fills a board long before.
6. The sum of memory requests and the Pod's `spec.overhead.memory` fits in the remaining allocatable `memory`. A Pod without a positive memory request or limit counts as 64 KiB, the one page of linear memory the kubelet gives it.
7. The sum of the containers' `requests.cpu` fits in the board's remaining CPU capacity. One core is `1000m`. Placement uses reservations even when the Pods are idle.
8. `esp32.io/psram` or `esp.io/psram` fits within allocatable PSRAM less the PSRAM requests of the pods bound to the node.
9. `esp32.io/gpio`, `esp32.io/i2c`, `esp32.io/uart`, `esp32.io/adc`, `esp32.io/rmt-tx`, and `esp32.io/rmt-rx` counts fit within allocatable limits. Named buses such as `esp32.io/i2c-bus-0` or `esp32.io/uart-1` each consume one bus from the node's count.
10. For hardware-following pods (`kube32.io/placement: hardware` with `kube32.io/needs`), the node advertises every device required by the pod's current step.
11. Required Pod affinity, anti-affinity and topology spread constraints all hold.

On a single-core C3, a Pod requesting `750m` leaves `250m`. A Pod requesting `251m` waits with `Insufficient cpu`, even if the first Pod has yet to start. An explicit `spec.nodeName` bypasses placement, so the kubelet checks its own capacity and rejects an oversubscribed binding with `OutOfcpu`. A board that omits CPU capacity can only take Pods with zero CPU request.

Specify CPU in whole millicores. `0.25` and `250m` reserve the same share. A missing request defaults to the [CPU limit](wasm-runtime.md#cpu-limits), or zero if both are absent. A negative request, a zero limit, a request larger than the limit or a fraction below one millicore returns `422 Invalid`. To change CPU on a bound Pod, update the controller template or replace the Pod.

Memory and PSRAM accept byte counts as numbers or [Kubernetes quantities](https://kubernetes.io/docs/concepts/configuration/manage-resources-containers/). `Ki`, `Mi` and `Gi` are binary, `k`, `M` and `G` decimal, and `m` is milli. A fraction of a byte rounds up. Each missing request defaults to its corresponding limit, even if another resource has a request. For example, a Pod with `requests.esp32.io/gpio: 1` and `limits.memory: 96Ki` reserves 96 KiB plus overhead.

Pod and workload writes return `422 Invalid` for malformed or negative quantities, a zero memory limit, a memory request above its limit, unequal PSRAM requests and limits, or a memory budget above the 32-bit Wasm range. A valid request that exceeds every board's capacity leaves the Pod Pending.

Allocatable resources come from `status.allocatable` or `capacity`. Allocatable `memory` and `esp32.io/psram` are fixed: what the kubelet's [memory admission](wasm-runtime.md#memory-admission) can give pods with no pod running.

| Node | Allocatable `memory` | Allocatable `esp32.io/psram` |
| --- | --- | --- |
| Board with PSRAM | The `1,284 KiB` (`< 8 MiB` PSRAM) or `4,100 KiB` (`>= 8 MiB` PSRAM) pool block (minus `kube32_pool_system_bytes()`, up to `136 KiB` for dual 68 KiB pod worker stacks) plus the PSRAM that was free above the system reserve when the kubelet first reported | Same as `memory`, since pods get PSRAM only |
| Board without PSRAM | The `80 KiB` pool block (`56 KiB` when free internal SRAM is under 260 KiB) | not reported |

As kube-scheduler does, the scheduler subtracts the requests and Pod Overhead of every pod bound to the node that is not `Succeeded` or `Failed`, whether its kubelet has started it or not. Capacity `memory` is the board's internal RAM plus its PSRAM. What pods can be given now is in the Node's `kube32.io/memory-free` annotation ([memory figures](../hardware-spec.md#node-and-pod-memory-figures)).

### Place Pods by embedded image

A board can save flash by [building only the modules it needs](../firmware-updates.md#choose-the-modules-on-a-board). At registration the kubelet lists each module by name, SHA-256 and byte length in [`Node.status.images`](https://kubernetes.io/docs/reference/kubernetes-api/core/node-v1/). The board sends this list again on a new registration and leaves it out of heartbeats.

To see what each board can run, then pin a Pod to the exact `echo.wasm` in your checkout, run these commands from the repository root.

```sh
kubectl get nodes -o jsonpath='{range .items[*]}{.metadata.name}{"\n"}{range .status.images[*]}{"  "}{.names[0]}{"  "}{.sizeBytes}{" bytes\n"}{end}{end}'
sha=$(shasum -a 256 images/echo.wasm | awk '{print $1}')
kubectl run pinned --image="embedded/echo@sha256:$sha" --restart=Never
kubectl wait --for=condition=Ready pod/pinned --timeout=30s
kubectl get pod pinned -o jsonpath='{.status.containerStatuses[0].imageID}{"\n"}'
kubectl delete pod pinned
```

The [digest](https://kubernetes.io/docs/concepts/containers/images/#image-names) covers the Wasm module alone. It excludes the web bundle and the firmware. The kubelet hashes the actual module before starting it and reports `sha256:<64 lowercase hex digits>` as `imageID`. `embedded/echo` and `wasm://embedded/echo:v1` select the module by name. A tag alone cannot distinguish firmware versions.

If no board matches, the Pod stays Pending. Check `kubectl describe pod pinned` for `FailedScheduling`. When a matching board registers, the scheduler retries the same Pod and accounts for the module's size even if the control plane lacks it. A firmware change leaves existing bindings in place. An updated kubelet that cannot satisfy a pin reports `ErrImagePull`.

An empty `images` array means a board has no embedded modules. Older firmware omitted the field. Within the same board preference the scheduler favors a known match over a legacy board, and allows a legacy board only for an unpinned image. Upgrade workers before relying on pins. Setting `spec.nodeName` bypasses the scheduler, and old kubelets cannot enforce a digest.

### Peripheral reservations

Each board reports which pins, buses and channels are free, along with its own wiring. The scheduler checks that report and the claims of every bound, unfinished Pod, including Pending and terminating Pods. A second claimant waits for release or runs on another eligible board. A Pod with `spec.nodeName` bypasses these checks. Use `nodeSelector` to target a specific board and keep the reservation checks.

- The scheduler checks `esp32.io/gpio-N`, `esp32.io/gpio-input-N`, `esp32.io/adc1-channel-N`, `esp32.io/i2c-bus-N` and `esp32.io/uart-N` by number. The `esp.io/` prefix is also accepted. On an S3, for example, a Pod using ADC1 channel 1 holds GPIO 2. Other Pods cannot claim that pin as a digital input or output.
- Whole I²C buses, UART and RMT also reserve their pins, including routes set with [wiring annotations](capability-firewall.md). A fixed bus uses a board driver. A shared `kube32.io/i2c-device` grant reserves its address and multiplexer path. Other addresses on the same bus remain available. An [I²C scanner](https://github.com/arterialist/kube32/blob/main/examples/i2cscan.yaml) that requests the entire bus must wait for shared devices to release it.
- For requests by count, the scheduler estimates outstanding allocations in the same order as the kubelet. Counts in `status.allocatable` already exclude live grants. A named pin present in both the heartbeat and a Pod reservation counts once.
- For one replica that needs an exclusive resource on one board, use `Recreate` or a rolling update with `maxSurge: 0` and `maxUnavailable: 1` to release the old grant first.

The kubelet [capability firewall](capability-firewall.md) validates every grant at admission. The board can reject a driver setup, an address reserved by the board, or a collision since the last report. During a rolling firmware upgrade, older boards without an inventory use aggregate counts and known Pod claims. Their pin restrictions and default routes are checked locally. The scheduler leaves individual `hardware.kube32.io/*` grants to the kubelet outside the hardware-following case.

### Spread replicas across boards

On a cluster with at least three Ready boards, try the [three-replica Deployment](https://github.com/arterialist/kube32/blob/main/examples/spread.yaml).

```sh
kubectl apply -f examples/spread.yaml
kubectl rollout status deployment/distributed --timeout=90s
kubectl get pods -l app=distributed -o wide
kubectl delete -f examples/spread.yaml
```

Each replica needs a different `kubernetes.io/hostname`. If a board picks up an untolerated `NoExecute` taint and only two boards remain eligible, the third replica waits. Inspect the Pending Pod with `kubectl describe pod`. Removing the taint lets the replacement start. For independent power supplies or sites, label the boards consistently and change `topologyKey` to that label.

[Pod topology spread constraints](https://kubernetes.io/docs/concepts/scheduling-eviction/topology-spread-constraints/) in `spec.topologySpreadConstraints` apply at scheduling time. Label changes leave bound Pods in place.

- Each distinct topology label value defines a domain. The scheduler counts non-terminating, unfinished Pods bound in the incoming Pod's namespace that match `labelSelector`. An empty selector `{}` matches all. An omitted selector matches none. Add `matchLabelKeys: [pod-template-hash]` to count each Deployment revision separately.
- With `DoNotSchedule`, the projected count in the chosen domain may exceed the least populated domain by at most `maxSkew`. If the number of domains is below `minDomains` (default 1), that minimum is zero. A board missing a required topology label cannot take the Pod.
- With `ScheduleAnyway`, each rule adds up to 100 points in favor of less populated domains. A board missing an optional key receives no spread preference. `minDomains` applies only to hard constraints.
- By default the domain count respects the Pod's node selector and node affinity (`nodeAffinityPolicy: Honor`) and includes tainted boards (`nodeTaintsPolicy: Ignore`). Both policies support `Honor` and `Ignore`. They affect counting only. A full board can still contribute to the distribution.

### Place Pods together or apart

A collector can share a board with a sensor driver. A standby can stay off the board running the primary. Use [inter-Pod affinity and anti-affinity](https://kubernetes.io/docs/concepts/scheduling-eviction/assign-pod-node/#inter-pod-affinity-and-anti-affinity) for these relationships.

Try the [three-Pod example](https://github.com/arterialist/kube32/blob/main/examples/pod-affinity.yaml) on two or more boards with capacity for three echo Pods. The companion waits until the primary has a board. It then runs on the same board. The primary's anti-affinity rule sends the standby to another board even though the standby has no rules of its own.

```sh
kubectl apply -f examples/pod-affinity.yaml
kubectl wait --for=condition=Ready pod -l demo=pod-affinity --timeout=90s
kubectl get pods -l demo=pod-affinity -o wide
kubectl delete -f examples/pod-affinity.yaml
```

Under `spec.affinity.podAffinity` or `spec.affinity.podAntiAffinity`, set `topologyKey` to `kubernetes.io/hostname` for a single board, or use a shared Node label for a zone. Label all boards consistently. A board missing a key cannot meet a positive requirement, but can escape an exclusion on that key.

- `requiredDuringSchedulingIgnoredDuringExecution` checks bound, unfinished Pods. A peer must match all required positive terms. The first Pod in a group can start if it matches its own terms and no matching domain exists yet. Each anti-affinity term can block placement independently. The scheduler also honors hard exclusions on existing Pods.
- `labelSelector` selects Pods. An empty selector `{}` matches all and an omitted selector matches none. `matchLabelKeys` and `mismatchLabelKeys` compare values with those on the Pod declaring the term. Keys missing from that Pod have no effect.
- A term searches its own Namespace by default. `namespaces` and `namespaceSelector` together select the union of their matches. `namespaceSelector: {}` searches every Namespace. Use `kubernetes.io/metadata.name` to select by name. Relabeling a Namespace can release a Pending Pod. Changes to these labels leave bound Pods in place.
- `preferredDuringSchedulingIgnoredDuringExecution` accepts a `weight` from 1 through 100 and a `podAffinityTerm`. Each matching peer adds the weight for affinity or subtracts it for anti-affinity. Preferences on existing Pods count too. An existing Pod's positive requirement contributes one point per match. The scheduler scales the combined preference across boards to 0–100 points, with no preference for a tie.

### Reserve a board

Use a spare board for this example. The [sample Deployment](https://github.com/arterialist/kube32/blob/main/examples/reserved-board.yaml) runs an embedded echo probe. The label selects the production line. The taint reserves capacity for Pods with a matching toleration. If several boards match, the probe prefers a worker.

```sh
kubectl get nodes
board=esp32-000003  # replace with your spare board's name
kubectl label node "$board" example.com/line=west
kubectl taint node "$board" example.com/reserved=probe:NoSchedule
kubectl apply -f examples/reserved-board.yaml
kubectl rollout status deployment/line-probe --timeout=90s
kubectl get pods -l app=line-probe -o wide
```

Clean up the probe and both placement rules when finished.

```sh
kubectl delete -f examples/reserved-board.yaml
kubectl taint node "$board" example.com/reserved:NoSchedule-
kubectl label node "$board" example.com/line-
```

The scheduler implements [node affinity](https://kubernetes.io/docs/concepts/scheduling-eviction/assign-pod-node/#node-affinity) under `spec.affinity.nodeAffinity`. Required rules use `requiredDuringSchedulingIgnoredDuringExecution`. Any one `nodeSelectorTerms` entry can match. Within each entry all expressions and fields must match. An empty term matches no boards. Label expressions support `In`, `NotIn`, `Exists`, `DoesNotExist`, `Gt` and `Lt`. Numeric comparisons take one integer string. Use `matchFields` with `metadata.name` and a single `In` or `NotIn` value to target a board by name. Changing labels leaves bound ordinary Pods in place.

[Taints and tolerations](https://kubernetes.io/docs/concepts/scheduling-eviction/taint-and-toleration/) support `Equal` (default) and `Exists`. An omitted effect matches all effects. An empty key with `Exists` matches every key. `NoSchedule` blocks new reservations and leaves running Pods alone. `PreferNoSchedule` affects scoring. A custom `NoExecute` taint also deletes bound Pods that do not tolerate it. The kubelet handles graceful termination when the control plane has a wall clock. A workload controller can replace a deleted Pod. A standalone Pod has no owner to recreate it.

For custom `NoExecute` taints, a finite `tolerationSeconds` starts when the controller observes that Pod and taint together. The timer uses uptime and restarts after a control-plane reboot. Removing the taint before expiry cancels the timer once the controller observes the removal. Omitting the duration tolerates the taint indefinitely. The controller handles a lost lease separately below.

### Scoring

The default `LeastAllocated` score averages the percentages of free memory and GPIO after placement. A Pod with a positive CPU request also includes the percentage of CPU left. `BestFit` favors fuller boards by memory and, when requested, CPU. Each matching node affinity `preferredDuringSchedulingIgnoredDuringExecution` term adds its weight (1–100). Each unmatched `PreferNoSchedule` taint subtracts 100 points. An explicit `kube32.io/prefer-nodes` ranking takes precedence over the resulting score among eligible boards. An alphabetical comparison of node names breaks ties.

### Unschedulable pods

When no node passes filtering, the pod remains `Pending` with `PodScheduled` set to `False`, reason `Unschedulable`, and a `FailedScheduling` event in kube-scheduler format:

```
$ kubectl apply -f examples/oversized-pod.yaml
pod/oversized-pod created
$ kubectl get pod oversized-pod
NAME            READY   STATUS    RESTARTS   AGE
oversized-pod   0/1     Pending   0          4s
$ kubectl get events --field-selector involvedObject.name=oversized-pod
LAST SEEN   TYPE      REASON             OBJECT              MESSAGE
0s          Warning   FailedScheduling   pod/oversized-pod   0/2 nodes are available: 1 Insufficient esp32.io/psram, 1 node(s) didn't match Pod's node affinity/selector.
```

## Node lifecycle controller

Each kubelet renews a Lease in `kube-node-lease` with `leaseDurationSeconds: 15` every 5 s. The controller checks renewals every 1 s on hardware and every 500 ms on the simulator:

| Time without renewal | Action |
| --- | --- |
| 15 s, or `leaseDurationSeconds` | Sets the conditions the kubelet posts (`Ready`, `MemoryPressure`) to `Unknown` with reason `NodeStatusUnknown`, adds a `node.kubernetes.io/unreachable:NoSchedule` taint, and emits `NodeNotReady` |
| +15 s, or 30 s total | Adds a `node.kubernetes.io/unreachable:NoExecute` taint with `timeAdded` |
| +300 s, or 330 s total (default) | Evicts pods whose `node.kubernetes.io/unreachable:NoExecute` toleration has expired |

Simulator timeouts are configurable with `--not-ready-timeout` and `--eviction-timeout`. At lease expiry the controller changes each Ready Pod on the node to `Ready=False` with reason `NodeNotReady`. This includes DaemonSet Pods and Pods that tolerate the taint indefinitely. Their binding, phase and last reported container state remain intact. Services withdraw the endpoint and Deployments and PodDisruptionBudgets stop counting the replica as healthy.

A lease renewal before toleration expiry clears both taints and emits `NodeReady`. The kubelet checks its local container and reports readiness again. A lease renewal alone cannot restore traffic. After a control-plane restart, a previously `Ready` node gets a full lease duration before timing out, and existing `NoExecute` tolerations continue counting from the taint's `timeAdded`.

The worker keeps monitoring local Pods during a network partition. An explicit HTTP 404 on the Node heartbeat triggers registration again. Timeouts, incomplete responses and temporary server errors leave registration intact. The network recovery logic counts successful registrations, lease renewals, heartbeats and Pod syncs as evidence that the control plane is reachable. Node readiness still depends on a complete Pod sync.

### Node condition times

The kubelet posts `Ready`, `MemoryPressure` and, on nodes that update their firmware through the cluster, `FirmwareUpdate` with every heartbeat as a strategic merge patch, so conditions merge by `type` and an entry that another writer set stays. Each condition carries `lastHeartbeatTime`, the time of the heartbeat, and `lastTransitionTime`, the time its status last changed. The kubelet notes a change on its uptime clock and reports its wall-clock time once the clock is set. The API server keeps a condition's stored `lastTransitionTime` while its status stays the same, and when the status changes it keeps the writer's time only if that time is later than the stored one, else it records the time of the write. A kubelet that comes back after the node lifecycle controller set `Ready` to `Unknown` therefore shows the moment it returned. When neither the kubelet nor the API server has a wall clock, a time that cannot be known is left out, and `kubectl describe node` prints the zero time (`0001-01-01`) in its place.

Pod admission and the Deployment, ReplicaSet and Job controllers add default `node.kubernetes.io/not-ready:NoExecute` and `node.kubernetes.io/unreachable:NoExecute` tolerations (`operator: Exists`, `tolerationSeconds: 300`) unless the pod already tolerates those taints. A pod is evicted when it has no matching toleration or when `tolerationSeconds` has elapsed since `timeAdded` (`<= 0` evicts immediately; omitting `tolerationSeconds` tolerates indefinitely). DaemonSet pods receive both tolerations without `tolerationSeconds` and are never evicted for these taints.

Eviction after lease loss clears `spec.nodeName`, sets phase to `Pending` with reason `Evicted`, adds a `DisruptionTarget` condition, and records an `Evicted` event so the scheduler can rebind the pod. The controller removes terminating pods from the store when their toleration expires, and leaves `Succeeded`, `Failed`, and DaemonSet pods on the node.

A [StatefulSet](../statefulsets.md) Pod keeps its binding through a lost lease, even after its unreachable toleration expires. The node controller withdraws readiness. A replacement can only take the same name once the old Pod has stopped and released it, or after an operator forces deletion.

## Deployment controller

The controller records each Pod template as a [ReplicaSet](../deployments.md#inspect-and-undo-a-rollout) owned by the Deployment UID. The ReplicaSet controls new Pods. Each Pod also references the Deployment for direct lookup and compatibility with older workers. Pods from earlier firmware that refer only to the Deployment keep running. The controller compares templates before reusing a `pod-template-hash` and keeps the revision counter in `deployment.kubernetes.io/revision`.

Each pass makes up to eight Pod changes per Deployment. A terminating Pod occupies its place in the surge budget until its kubelet releases it. A change to the template while paused becomes a revision when the controller resumes.

- `RollingUpdate` defaults to 25% surge rounded up and 25% unavailable rounded down. The controller removes unready old pods first and waits for sufficient available replicas before removing any healthy old pod.
- `Recreate` waits for the previous generation to terminate before starting a replacement. This allows a new pod to claim a scarce peripheral or the entire node memory pool.
- `minReadySeconds` counts continuously observed Ready time. After a controller restart the timer starts again. All timers use uptime so they work before the wall clock is set.
- `progressDeadlineSeconds` defaults to 600. The controller tracks the best updated, ready and available counts of the new revision and how many old pods remain. Repeated failures of the same replica do not reset the deadline. Terminal pods of the current revision remain visible between retries, with delays doubling from 2 to 60 seconds.
- The `Available`, `Progressing` and `ReplicaFailure` conditions report the outcome. A failed write never counts as a successful change. Pod deletion and Deployment status updates check the resource version used for the decision.

See [Deployments](../deployments.md) for an example, pausing, and recovery.

## DaemonSet, Job and CronJob controller

One loop in `src/controller/workload_controller.cpp` reconciles DaemonSets, StatefulSets, CronJobs and Jobs when they or their Pods change, when a schedule is due or when the labels or taints of a Node change. Pods carry an owner reference to their DaemonSet or Job and are deleted when the owner is deleted.

### DaemonSet

Run the [board-temperature example](https://github.com/arterialist/kube32/blob/main/examples/board-temperature.json) to sample each board's internal temperature every two seconds. The driver publishes on `device.chip-temp-<node>`. A failed read removes the Pod from readiness. The liveness check calls `/describe`, so a missing reading alone does not restart a responsive driver. In the simulator the values come from the mock sensor. On hardware they measure the chip die, which can be warmer than the room.

```sh
kubectl apply -f examples/board-temperature.json
kubectl rollout status daemonset/board-temperature --timeout=120s
kubectl get pods -l app=board-temperature -o wide -L controller-revision-hash
kubectl rollout restart daemonset/board-temperature
kubectl rollout status daemonset/board-temperature --timeout=120s
```

To read a specific Pod on the default simulator, use its HTTP server on port 7000. For a physical cluster, use the address of the board hosting that Pod.

```sh
pod=$(kubectl get pods -l app=board-temperature -o jsonpath='{.items[0].metadata.name}')
curl -fsS -H "X-Kube32-Pod: default/$pod" http://127.0.0.1:7000/
kubectl delete daemonset/board-temperature
```

The controller targets each eligible node with a `kubernetes.io/hostname` selector. The scheduler still checks memory, hardware reservations, taints and affinity before binding. Nodes that leave or stop matching lose their Pods. DaemonSet Pods tolerate cordons, disk, memory and PID pressure `NoSchedule` taints and an unreachable node. Set `restartPolicy` to `Always` or omit it. A supplied `spec.selector` must be nonempty, match the template labels and stay unchanged. Older kube32 manifests without selectors continue to work through owner references.

| Board constraint | `spec.updateStrategy` | What happens on a template change |
| --- | --- | --- |
| Exclusive peripheral or limited RAM | `RollingUpdate` with `maxUnavailable: 1` and `maxSurge: 0` (default) | The old Pod stops before its replacement starts. The next board waits for availability. |
| Spare memory and a shareable sensor | `RollingUpdate` with `maxUnavailable: 0` and `maxSurge: 1` | The old Pod keeps serving while the new one starts on the same board. Both may publish samples during handoff. |
| Operator chooses each board | `OnDelete` | Delete a Pod to replace it with the new template. |

Set the budgets under `spec.updateStrategy.rollingUpdate`. Exactly one must be positive. Percentages round up against the current number of eligible boards. An extra Pod waiting for memory takes a surge slot. If both revisions cannot fit, restore the previous template or switch to `maxUnavailable`. A board that already lost readiness can receive a replacement without waiting for a surge slot.

`numberReady` and `numberAvailable` count boards once during overlap. A Pod becomes available after staying Ready for `spec.minReadySeconds`, as measured by the [control plane](../api-reference.md#pod-status). The controller counts the update after the replacement binds and the old copy leaves. A terminal failure keeps its logs for five seconds before replacement. Repeated failures on that board double the delay up to five minutes. Recovery or a new template resets the delay.

#### Inspect and undo a driver update

The control plane saves the Pod template as an `apps/v1` ControllerRevision before it replaces a driver. Use the DaemonSet selector to see its revisions. The example below assumes the namespace still contains `board-temperature` and you have rolled it out at least twice.

```sh
kubectl get controllerrevisions -l app=board-temperature
kubectl rollout history daemonset/board-temperature
kubectl rollout history daemonset/board-temperature --revision=1
kubectl rollout undo daemonset/board-temperature --to-revision=1 --dry-run=server
kubectl rollout undo daemonset/board-temperature --to-revision=1
kubectl rollout status daemonset/board-temperature --timeout=120s
```

Choose a revision number from the history. Omit `--to-revision` to return to the previous template. The restored template takes the next revision number and keeps its original hash. A rollback restores the image, probes, device requests, environment and other Pod template fields. The update strategy and external ConfigMaps keep their current values. With `OnDelete`, delete each Pod when its board is ready for the restored template.

`spec.revisionHistoryLimit` defaults to 10 older templates. The example keeps two to save flash. A limit of zero retains the current template and any still referenced by live or draining Pods. Archived templates keep their inline Wasm modules available across a control plane reboot. Deleting the DaemonSet releases its history.

If you use `count/controllerrevisions.apps` in a ResourceQuota, leave room for the next revision while the old Pods are running. If the control plane cannot store a revision, it emits a `FailedCreate` event and leaves the existing drivers running. Check `kubectl describe daemonset/board-temperature` for the reason.

### Job

[Run a batch on boards](https://github.com/arterialist/kube32/blob/main/examples/indexed-job.json) with `batch/v1`. The manifest includes a [Rust program](https://github.com/arterialist/kube32/blob/main/sdk/rust/examples/sensor-batch/src/lib.rs) and four channels of sample readings. Each Pod computes the mean and peak of one channel. The example runs two Pods at a time and asks the scheduler to spread them across hostnames. An entry point needs PSRAM. One board with room for a Pod is enough.

```sh
kubectl create -f examples/indexed-job.json
kubectl wait --for=condition=Complete job/sensor-batch --timeout=200s
kubectl get jobs -o wide
kubectl get pods -l batch.kubernetes.io/job-name=sensor-batch -L batch.kubernetes.io/job-completion-index
kubectl logs -l batch.kubernetes.io/job-name=sensor-batch --prefix
```

Expect `4/4` completions and `status.completedIndexes` equal to `0-3`. For example, the Pod at index 2 logs `CHANNEL_2 mean=42 peak=44`. The Job and its Pods expire ten minutes after the Job finishes. Use `kubectl delete job sensor-batch` to remove them sooner.

| Work to run | Job fields | Completion rule |
| --- | --- | --- |
| One task | Omit `completions` and `parallelism` | One Pod succeeds |
| Fixed number of tasks | Set `completions` and optionally `parallelism` | The requested number succeed |
| Indexed tasks | Set `completionMode` to `Indexed` and set `completions` | Each index succeeds once |
| Work queue | Set `parallelism` and omit `completions` | After the first success, no new workers start. The remaining workers finish their tasks. |

The controller assigns each indexed Pod a `JOB_COMPLETION_INDEX` environment variable, a `batch.kubernetes.io/job-completion-index` label and annotation, and a hostname of `<job>-<index>`. It stores completed ranges on the Job, so a controller restart or removal of a recorded successful Pod keeps that index complete. As with [Kubernetes Jobs](https://kubernetes.io/docs/concepts/workloads/controllers/job/), an index can execute more than once. Make writes to external devices idempotent. The pair of Job UID and index identifies a unit of work across retries.

- **Pause and resume** with `kubectl patch job sensor-batch --type=merge -p '{"spec":{"suspend":true}}'` and the same patch with `false`. Suspension removes active Pods, retains finished work and resets the active deadline on resume. Setting `parallelism` to zero also stops active Pods, while the deadline keeps running.
- **Bound retries** with `backoffLimit` (default 6). Failed Pods count toward the limit. With `restartPolicy: OnFailure`, the controller also checks restart counts on active Pods. Retry delays start at ten seconds, double and stop growing at ten minutes. A Job template requires `Never` or `OnFailure`.
- **Isolate failing tasks** with `backoffLimitPerIndex` on an Indexed Job with `restartPolicy: Never`. Other indexes can run during a retry delay. Exhausted indexes appear in `status.failedIndexes` and fail the Job once all indexes finish. `maxFailedIndexes` allows early termination when that count is exceeded. The default global limit with per-index retries is 2147483647.
- **Bound elapsed time** with `activeDeadlineSeconds`, including time waiting for placement. `DeadlineExceeded` stops remaining work. A `FailureTarget` condition precedes `Failed` while Pods terminate. An optional `ttlSecondsAfterFinished` removes either a failed or a successful Job and its Pods. Zero allows cleanup on the next controller pass.

The shared workload loop wakes for deadlines and retry delays. Timers use board uptime. After a reboot the controller recovers deadline and cleanup timers from stored timestamps when a wall clock is available. Without those timestamps a timer starts again at first observation. Retry delays restart after reboot. `kubectl get jobs` can show a blank duration before the clock is set.

The controller creates at most eight Pods and records up to sixteen results per Job per pass. A finished Pod keeps its `batch.kubernetes.io/job-tracking` finalizer until the Job records its UID in `status.uncountedTerminatedPods`. After releasing the finalizer, the controller adds the result to the counters and clears the pending UID. This lets clients collect finished Pods even during a controller restart. The controller maintains `kube32.io/job-index-retries` on the Job for unfinished indexes with prior failures. Deleting a failed Pod during backoff preserves its retry budget. Size each batch to leave flash journal space for the Pod records you retain.

The Pod template, completion mode and per-index retry limit are immutable. An Indexed Job with equal `parallelism` and `completions` can scale by changing both together. kube32 generates a selector from the Job UID. Custom controllers, manual selectors, `podFailurePolicy`, `successPolicy`, gang scheduling and replacement before termination are unsupported.

### CronJob

The [scheduled sensor example](https://github.com/arterialist/kube32/blob/main/examples/scheduled-job.json) runs a Rust module every five minutes in `Asia/Kuala_Lumpur`. It reads a fixed series of samples so the same manifest works without a sensor. Try the template immediately, then inspect the scheduled runs.

```sh
kubectl create -f examples/scheduled-job.json
kubectl create job sample-now --from=cronjob/sensor-schedule
kubectl wait --for=condition=Complete job/sample-now --timeout=200s
kubectl logs job/sample-now
kubectl get cj -o wide
kubectl get jobs -l schedule=sensor-schedule
```

The log includes `CHANNEL_0 mean=13 peak=16`. `status.active` lists running Jobs. `status.lastScheduleTime` records the intended UTC start of the latest scheduled Job. A manual run leaves that time unchanged. `status.lastSuccessfulTime` records the latest successful completion. Changing `spec.jobTemplate` affects future Jobs.

The control plane needs a wall clock. It tries SNTP with an uplink. On an isolated network, use `K32_CMD:TIME` in the serial console to read UTC. If it returns `K32_TIME unset`, send `K32_CMD:TIME:` followed by the current RFC 3339 time, for example `K32_CMD:TIME:2026-12-13T01:30:00+08:00`. The command leaves an initialized clock alone. Check again after power loss. Without time the controller waits. A new schedule without a creation time starts tracking minutes when a clock becomes available.

| Field in `spec` | On the control plane |
| --- | --- |
| `schedule` | Five fields for minute, hour, day of month, month and weekday (Sunday 0 to Saturday 6). Supports lists, ranges, steps, `*`, `?`, named months and weekdays, and `@hourly` through `@yearly`. |
| `timeZone` | An IANA name, default `Etc/UTC`. Set it separately from the expression. A skipped local minute has no start. A repeated minute has two possible starts. |
| `concurrencyPolicy` | `Allow` (default) permits overlap. `Forbid` waits for active Jobs to finish and considers the latest eligible missed start. `Replace` deletes active Jobs before creating the replacement. Old Pods can still be shutting down. |
| `suspend` | Stops new scheduled Jobs. Active work continues. On resume the controller checks missed starts. |
| `startingDeadlineSeconds` | Limits how late a start can be. Set a window long enough for the board's reconciliation interval. Without a deadline the latest missed start remains eligible after downtime. |
| `successfulJobsHistoryLimit` and `failedJobsHistoryLimit` | Keep three successful and one failed Job by default. Zero drops that history. A Job's own TTL can remove it sooner. |

After downtime kube32 creates at most the latest eligible Job. More than 100 missed times produce a `TooManyMissedTimes` warning Event. Each scheduled Job gets a name derived from the CronJob and UTC minute, a `batch.kubernetes.io/cronjob-scheduled-timestamp` annotation and an owner reference to the CronJob UID. The board commits the Job before advancing `lastScheduleTime`, then commits the time before starting Pods. On reboot it can recover an interrupted update from the Job. As with [Kubernetes CronJobs](https://kubernetes.io/docs/concepts/workloads/controllers/cron-jobs/), make external writes idempotent because a task may retry.

```sh
kubectl patch cj sensor-schedule --type=merge -p '{"spec":{"suspend":true}}'
kubectl delete cj sensor-schedule
```

The firmware includes [IANA time zone data](https://www.iana.org/time-zones) for 2020 through 2100 (release 2026f). Schedule evaluation reads the tables from flash. When time zone rules change, update the pinned `tzdata` version in `tools/generate_cron_zones.py`, run `uv run tools/generate_cron_zones.py` and rebuild the control plane. `--check` verifies the generated tables.

## Checkpoint controller

The controller carries out `kube32.io/v1` Checkpoints, applies the migration policies of pods and keeps the retention of Checkpoints ([Pod migration](../migration.md)). It runs a pass after a Checkpoint changes, after a pod with a `kube32.io/migration`, `kube32.io/checkpoint-interval` or `kube32.io/restore-from` annotation changes, and after a Node changes a condition, `spec.unschedulable` or `kube32.io/interp-mops`. Move deadlines, checkpoint intervals, cooldowns and expiries are waits it sets. A pass takes at most one snapshot, because the kubelet call blocks it. It asks the scheduler for a move's target without binding anything, and the node lifecycle controller asks it for the latest periodic checkpoint of each pod it evicts.

## Endpoints and EndpointSlices

The API server computes read-only `core/v1` Endpoints and `discovery.k8s.io/v1` EndpointSlices on every read from Services and their selected pods:

- Services with a non-empty `spec.selector` match non-terminating pods in the same namespace that have a `podIP`.
- Named `targetPort` values resolve against container `ports` on each pod. A pod's endpoint port is its node's pod port when the node reports one in `status.daemonEndpoints.kubeletEndpoint.Port`, and the resolved target port otherwise. The API server groups pods whose ports come out different into separate subsets or slices.
- Ready `Running` pods populate `addresses`, or `ready` and `serving` in EndpointSlices. Other non-terminating pods populate `notReadyAddresses`.

## Limitations

- For grants by count, any Node write can advance its `resourceVersion` before the next heartbeat. A just-started Pod's allocation can therefore be estimated incorrectly until the next report. Named reservations persist independently of that version.

