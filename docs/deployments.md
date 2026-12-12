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

Reapply your last known good manifest to restore its template. kube32 owns pods directly and keeps no ReplicaSet history for `kubectl rollout undo`. Keep versioned manifests and image digests outside the cluster. Delete the example with `kubectl delete deployment echo-fleet`.

See [how the controller counts progress](architecture/scheduler.md#deployment-controller).
