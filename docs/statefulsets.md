# StatefulSets

Use an `apps/v1` StatefulSet when each replica needs its own name or durable files. A recorder called `recorder-0` can restart with a new Pod UID and remount `data-recorder-0`. A second recorder gets a different claim. To run a driver on **every eligible board**, use a [DaemonSet](architecture/scheduler.md#daemonset).

## Run the recorder

The [example](https://github.com/arterialist/kube32/tree/main/examples/stateful) includes a headless Service and a StatefulSet with the `sdnote` Wasm module inline. Each time the module starts, it appends one line to `boot.log`. The first writer needs 64 KiB of [local storage](storage.md#bind-a-claim-to-a-board) and 64 KiB of Pod memory, plus runtime overhead.

From the repository root, with a `kube32` context in the default namespace, run the following commands.

```sh
kubectl --context kube32 apply -f examples/stateful/
kubectl --context kube32 rollout status sts/recorder
kubectl --context kube32 get sts,pods,pvc -o wide
kubectl --context kube32 get endpointslices -l kubernetes.io/service-name=records
kubectl --context kube32 logs recorder-0
```

On the simulator with its default Pod port, read the log with the following request. On a physical cluster, use the selected board's IP address and Pod port on a trusted network.

```sh
curl -H 'X-Kube32-Pod: default/recorder-0' http://127.0.0.1:7000/log
```

Scale down and wait for the original Pod to exit. Then start it again.

```sh
kubectl --context kube32 scale sts/recorder --replicas=0
kubectl --context kube32 wait --for=delete pod/recorder-0 --timeout=60s
kubectl --context kube32 get pvc data-recorder-0 -o wide
kubectl --context kube32 scale sts/recorder --replicas=1
kubectl --context kube32 rollout status sts/recorder
curl -H 'X-Kube32-Pod: default/recorder-0' http://127.0.0.1:7000/log
```

The second read includes the original line and the new start. If the original board is unavailable, the Pod waits for its storage. Inspect `kubectl describe pod recorder-0` and the claim's `volume.kubernetes.io/selected-node` annotation.

## Call a specific replica

The controller sets the Pod name, hostname and `HOSTNAME` to `<set>-<ordinal>`. It also sets `spec.subdomain` to `spec.serviceName` and publishes the labels `statefulset.kubernetes.io/pod-name` and `apps.kubernetes.io/pod-index`. Ordinals start at `spec.ordinals.start`, which defaults to zero.

Create a Service with `clusterIP: None`, a matching selector and the same name as `spec.serviceName` in the same namespace. A Wasm client with the `SERVICE_CALL` capability can then use [`k32_http_call`](networking.md) with either address.

| URL | Destination |
| --- | --- |
| `http://records.default.svc/log` | A Ready recorder |
| `http://recorder-0.records.default.svc.cluster.local/log` | Only `recorder-0` |

A missing or unready ordinal returns `K32_ERR_NOENT`. It never sends the request to another recorder or an external DNS resolver. Calls still obey NetworkPolicy and loop detection. The built-in resolver runs inside the Wasm host. It does not install a DNS server on your LAN. Endpoints and EndpointSlices expose each selected Pod's hostname.

## Roll out a change

`OrderedReady` starts replicas in ascending order. It waits for each predecessor to be Ready for `minReadySeconds` and scales down from the highest ordinal first. `Parallel` allows independent starts and stops. The controller limits each pass to four Pod changes per set to bound work on the control board.

`RollingUpdate` replaces the highest eligible ordinal first. The default `maxUnavailable` is one. With `Parallel` you can allow multiple replacements, for example `"25%"`. Percentages round up over the update range. A `partition` of one keeps the first ordinal on its current revision, even if that Pod needs replacement. The partition counts replicas from the start of the set. `OnDelete` applies the new template as Pods are replaced manually.

Try a staged update on a cluster with room for two replicas. The following example changes only a Pod label.

```sh
kubectl --context kube32 scale sts/recorder --replicas=2
kubectl --context kube32 rollout status sts/recorder
kubectl --context kube32 patch sts/recorder --type=merge -p \
  '{"spec":{"updateStrategy":{"rollingUpdate":{"partition":1}},"template":{"metadata":{"labels":{"trial":"yes"}}}}}'
kubectl --context kube32 rollout status sts/recorder
kubectl --context kube32 get pods -L apps.kubernetes.io/pod-index,trial,controller-revision-hash
kubectl --context kube32 rollout history sts/recorder
```

To promote the change, set `partition` to zero. To revert it instead, run `kubectl --context kube32 rollout undo sts/recorder`. With a partition, check the revision label on the intended ordinal as well as rollout status. A replica outside the update range might already match the restored revision.

The control plane saves a ControllerRevision before replacing Pods. `revisionHistoryLimit` defaults to 10 older templates and the example keeps two. The controller protects revisions still needed by the set or its Pods. Rollback changes the Pod template. It leaves the contents of the volume untouched. Plan any data format migration separately.

## Keep data through maintenance

- A claim template creates `<claim>-<set>-<ordinal>` before the Pod starts. The generated claim name must fit in 32 characters and the Pod hostname in 63. The Wasm filesystem supports one claim template and one matching volume mount. Choose `kube32-local` or `kube32-sd` and `ReadWriteOncePod` or `ReadWriteOnce`.
- The claim stays on the selected board and storage medium. `Retain` is the supported policy for scale-down and deletion. Recreating a set with the same name and a compatible template reuses the original claim. The controller checks the `kube32.io/stateful-claim` annotation, storage class, access mode and capacity. It will report `FailedCreate` if an unrelated claim already has the generated name.
- A [PodDisruptionBudget](api-reference.md#poddisruptionbudget) can use the set's desired scale during an eviction or firmware rollout. A cordoned board with a local claim may need to return before the Pod can run. Checkpoint migration is disabled for StatefulSet Pods.
- A lost lease withdraws readiness. Even after the unreachable toleration expires, the controller keeps the Pod bound. A terminating Pod holds its name until the kubelet acknowledges the stop and finalizers clear. An explicit zero-grace DELETE can bypass the acknowledgement. **Before forcing deletion, isolate or power off the old board and verify that it cannot still write.** Force deletion cannot move its local files to a different board.

## Remove the example

```sh
kubectl --context kube32 delete -f examples/stateful/
kubectl --context kube32 get pvc -l app=recorder
```

The claims and their files remain. After copying out anything you need, you can delete the claim records individually. [Deleting a claim](storage.md#bind-a-claim-to-a-board) leaves the local files on the board.
