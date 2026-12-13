# Deployments

Use an `apps/v1` Deployment to keep a service running while you update its Wasm module. The example uses the embedded echo pod on a simulator or a cluster with space for four copies. Each pod needs 32 KiB of linear memory plus runtime overhead.

## Roll out a change

Save the [example manifest](https://github.com/arterialist/kube32/blob/main/examples/rolling-update.yaml) as `examples/rolling-update.yaml`. Check that your current context points to kube32, then run these commands.

```sh
kubectl config current-context
kubectl apply -f examples/rolling-update.yaml
kubectl rollout status deployment/echo-fleet --timeout=120s
kubectl rollout restart deployment/echo-fleet
kubectl get pods -l app=echo-fleet -L pod-template-hash
kubectl rollout status deployment/echo-fleet --timeout=120s
```

The controller starts one extra pod. Once the replacement has been Ready for two seconds, it can retire an old replica. If all three replicas were healthy, this policy keeps three available during a controller-driven update. It cannot prevent downtime if a node loses power.

## Choose a strategy

| Situation | Setting | Effect |
| --- | --- | --- |
| Capacity for an extra pod | `maxSurge: 1`, `maxUnavailable: 0` | Keep the previous revision serving while the new one starts |
| Tight memory budget | `maxSurge: 0`, `maxUnavailable: 1` | Release one place before starting a replacement |
| Exclusive device, or exactly one writer | `strategy.type: Recreate` | Stop every old pod before creating the new revision. Expect downtime |

For `RollingUpdate`, both budgets accept counts or percentages. They default to `25%` each. Surge rounds up and unavailability rounds down. If both round to zero, the controller allows one unavailable pod. Setting both budgets explicitly to zero is invalid. Omit `rollingUpdate` for `Recreate`.

## Pause and recover

`kubectl rollout pause deployment/echo-fleet` suspends this controller's pod changes, including scaling and replacement of failed pods. Existing kubelets keep running. Resume with `kubectl rollout resume deployment/echo-fleet`.

A stalled deployment reports `Progressing=False` with reason `ProgressDeadlineExceeded`. The deadline must exceed `minReadySeconds`. Reconciliation continues after the deadline. Inspect scheduling, memory, the pod image and any claimed hardware.

```sh
kubectl describe deployment echo-fleet
kubectl get pods -l app=echo-fleet -o wide
kubectl get events --sort-by=.metadata.creationTimestamp
```

## Inspect and undo a rollout

The control board stores each deployed Pod template in an `apps/v1` ReplicaSet. You can restore an earlier build with stock `kubectl` even after the control board restarts. The example above has two revisions after its first restart.

```sh
kubectl get rs -l app=echo-fleet -o wide
kubectl rollout history deployment/echo-fleet
kubectl rollout history deployment/echo-fleet --revision=1
kubectl rollout undo deployment/echo-fleet --to-revision=1 --dry-run=server
kubectl rollout undo deployment/echo-fleet --to-revision=1
kubectl rollout status deployment/echo-fleet --timeout=120s
```

Omit `--to-revision` to return to the preceding revision. Resume a paused Deployment before undoing it. Undo restores the template and its recorded annotations. The current replica count, surge and availability limits, and rollout strategy remain in effect. Returning to a retained template advances its existing ReplicaSet to a new revision number.

For an operator-readable history, put the reason for a release in the Deployment's `metadata.annotations["kubernetes.io/change-cause"]`. A scale change or an annotation on the Deployment alone does not create another revision. A change to `spec.template` does, including the timestamp set by `kubectl rollout restart`.

### Retention on a small control board

Following the [Deployment history rules](https://kubernetes.io/docs/concepts/workloads/controllers/deployment/#clean-up-policy), `spec.revisionHistoryLimit` defaults to 10 old ReplicaSets. Set it to a smaller number to conserve flash. Zero removes inactive sets once the rollout is complete. During a stalled rollout, old sets can temporarily exceed the limit. A quota on `count/replicasets.apps` needs room for the incoming revision too. If the board cannot record a revision, check `ReplicaFailure` before retiring the old build.

The board keeps the Wasm bytes of an inline image while any retained template references it. For embedded images, [pin the digest](architecture/scheduler.md#place-pods-by-embedded-image) and keep a matching board available. A revision records references to ConfigMaps, Secrets, storage and firmware modules. It cannot restore a file or configuration that changed independently.

The Deployment owns its revision ReplicaSets. Inspect them with `get`, `list` and `watch` and make changes through the Deployment. A cluster upgraded from a version without history starts with its current template. Keep versioned manifests outside the cluster. Remove the example and its history with `kubectl delete deployment echo-fleet`.

## Manage running Pods with a ReplicaSet

A standalone [ReplicaSet](https://kubernetes.io/docs/concepts/workloads/controllers/replicaset/) keeps a pool at the requested size. Use it when existing Pods should keep serving through a template change. For example, you can bring a running sensor under management without resetting its in-memory counter. Only new Pods use the changed template. Use a Deployment for a rolling update.

**Check the selector first.** A ReplicaSet can adopt any active matching Pod in its namespace that has no controlling owner. It can then delete surplus Pods. Give each pool a distinct selector, avoid overlap with other workloads, and confirm that the first command below shows only Pods you intend to manage.

The [example](https://github.com/arterialist/kube32/blob/main/examples/replica-set.yaml) requests two echo Pods with 32 KiB of linear memory each, plus runtime overhead. They prefer separate boards and can share a board with enough resources.

```sh
kubectl get pods -l app=echo-relays -o wide
kubectl apply -f examples/replica-set.yaml
kubectl wait --for=jsonpath='{.status.availableReplicas}'=2 rs/echo-relays --timeout=90s
kubectl get rs/echo-relays -o wide
kubectl get pods -l app=echo-relays -o custom-columns=NAME:.metadata.name,UID:.metadata.uid,BOARD:.spec.nodeName
kubectl scale rs/echo-relays --replicas=1
kubectl wait --for=jsonpath='{.status.replicas}'=1 rs/echo-relays --timeout=90s
```

The immutable selector accepts `matchLabels` and `matchExpressions` and must match the template. The count defaults to one. A Pod that loses a matching label is released and the set fills the vacancy. A Pod counts toward `availableReplicas` after it stays Ready for `minReadySeconds`. The timer starts again after a control board restart. `fullyLabeledReplicas` counts Pods with all current template labels. It can be smaller than the number serving.

When scaling down, the controller prefers unassigned and unavailable replicas. Among equally healthy peers it prefers a lower `controller.kubernetes.io/pod-deletion-cost` annotation (a signed 32-bit decimal string, default `"0"`), then a more crowded board. A high cost expresses a preference. Keep critical data in [persistent storage](storage.md). A stopping Pod still holds its board resources until the worker releases them.

To let the Pods run independently, orphan the set. Reapplying the manifest adopts matching Pods by updating their owner references. Check their UIDs before and after. Foreground deletion waits for the controlled Pods to disappear, including any stop acknowledgements and child finalizers.

```sh
kubectl delete rs/echo-relays --cascade=orphan
kubectl get pods -l app=echo-relays -o custom-columns=NAME:.metadata.name,UID:.metadata.uid,BOARD:.spec.nodeName
kubectl apply -f examples/replica-set.yaml
kubectl wait --for=jsonpath='{.status.availableReplicas}'=2 rs/echo-relays --timeout=90s
kubectl delete rs/echo-relays --cascade=foreground
```

The control board records orphan and foreground deletion intent on the ReplicaSet so it can finish after a reboot. Default background deletion removes the owner first and cleans up by owner UID. If a quota prevents replacement, check `kubectl describe rs/echo-relays` for `ReplicaFailure` and the namespace events.

See [how the controller counts progress](architecture/scheduler.md#deployment-controller).
