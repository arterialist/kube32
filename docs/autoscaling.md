# Scale Wasm Pods from board measurements

The control board runs an `autoscaling/v2` HorizontalPodAutoscaler (HPA) alongside the other controllers. It reads the kubelet samples behind `kubectl top pods` and changes the replica count of a Deployment, standalone ReplicaSet or StatefulSet in the same namespace. A cluster can scale while offline. It needs neither a metrics-server Pod nor a connection to a host.

## Try a CPU target

Use a cluster with `embedded/echo` and enough room to run three small Pods. On a single C3, use a smaller maximum or add another worker. From the repository root, apply the [example](https://github.com/arterialist/kube32/blob/main/examples/autoscaling.yaml).

```sh
kubectl --context kube32 apply -f examples/autoscaling.yaml
kubectl --context kube32 rollout status deployment/echo-pool
kubectl --context kube32 top pods -l app=echo-pool
kubectl --context kube32 get hpa
kubectl --context kube32 describe hpa echo-pool
```

The example reserves 50 millicores per Pod. A 70% target means 35 millicores of sustained CPU time per Pod. At 60 millicores on one worker, the controller asks for a second replica. This example allows one new replica every 30 seconds, up to three, and keeps the highest recent recommendation for five minutes before removing capacity. Idle echo Pods normally stay at one replica. The first CPU measurement requires two kubelet reports.

For an existing Deployment with CPU requests and no HPA, the following command creates one using the default scaling behavior.

```sh
kubectl --context kube32 autoscale deployment readings --min=1 --max=4 --cpu-percent=65
```

Omit `spec.replicas` from subsequent workload manifests so an apply does not keep resetting the controller's decision. With [server-side apply](server-side-apply.md), a change to the count by `horizontal-pod-autoscaler` transfers ownership of that field. Scaling manually to **zero** suspends the HPA. Set a positive replica count to resume. Deleting the HPA leaves the current scale intact.

## Exercise both directions without a load generator

On a test cluster, switch the example to an absolute memory target smaller than an echo Pod. This deliberately drives the Deployment to its maximum. Remove the example's special growth limit and shorten the shrink window for this exercise.

```sh
kubectl --context kube32 patch hpa echo-pool --type=merge -p '{
  "spec": {
    "behavior": {"scaleUp": null, "scaleDown": {"stabilizationWindowSeconds": 0}},
    "metrics": [{"type": "Resource", "resource": {
      "name": "memory", "target": {"type": "AverageValue", "averageValue": "1Ki"}
    }}]
  }
}'
kubectl --context kube32 wait --for=jsonpath='{.status.availableReplicas}'=3 deployment/echo-pool --timeout=90s
kubectl --context kube32 get pods -l app=echo-pool -o wide
kubectl --context kube32 patch hpa echo-pool --type=json -p '[
  {"op":"replace","path":"/spec/metrics/0/resource/target/averageValue","value":"32Mi"}
]'
kubectl --context kube32 wait --for=jsonpath='{.status.availableReplicas}'=1 deployment/echo-pool --timeout=90s
kubectl --context kube32 describe hpa echo-pool
kubectl --context kube32 delete -f examples/autoscaling.yaml
```

Look for two `SuccessfulRescale` events. Choose a production metric that falls per replica as the workload spreads. A fixed Wasm allocation usually stays the same per replica. Setting a target below that allocation can consume all available capacity without relieving the load.

## How the board decides

Every 15 seconds the controller uses at most one `Resource` metric for each of CPU and memory. `Utilization` divides total usage by total requests. If only a limit is present, it supplies the request. `AverageValue` uses whole millicores or bytes and works without requests. With no explicit metrics the default is 80% CPU utilization. The minimum defaults to one and the maximum is required.

For a complete set of readings, the controller multiplies replicas by the ratio of measured usage to target and rounds up. It chooses the largest recommendation across metrics. Changes within 10% of the target are ignored by default. The [Kubernetes HPA API](https://kubernetes.io/docs/reference/kubernetes-api/workload-resources/horizontal-pod-autoscaler-v2/) describes `scaleUp` and `scaleDown` rules. kube32 supports `Pods` and `Percent` policies, `Max`, `Min` and `Disabled` selection, stabilization windows and per-direction tolerance to three decimal places. By default, one step may add four Pods or double capacity, whichever is larger, every 15 seconds. Shrinking uses a 300-second stabilization window.

The control board keeps recent changes and recommendations in RAM. On boot or workload replacement it seeds the stabilization window with the current replica count. Policy and scale changes persist like other workload edits. Telemetry-only status changes use deferred flash writes. Windows use uptime, so a clock correction does not accelerate them.

## Diagnose an unexpected count

- **`<unknown>` in TARGETS**. Check `kubectl top pods` and `kubectl describe hpa`. CPU needs a measured interval. A utilization target needs a request for each Pod. Update older workers that omit the Pod UID or restart count from readings.
- **The HPA holds capacity**. Readings expire after 30 seconds. The controller checks ownership, Pod UID, Node, readiness and restart count. It excludes terminated and deleting Pods. Missing readings, Pending Pods or a failed metric block shrinking. The remaining readings can still justify growth, with missing Pods contributing no additional load. A second HPA targeting the same workload suspends both until the conflict is resolved.
- **Desired replicas exceed Ready replicas**. Inspect `kubectl describe deployment` or `kubectl describe statefulset`, then `kubectl describe pod` for pending replicas. [Placement](architecture/scheduler.md), [namespace quotas](api-reference.md#resource-quotas), peripherals and [volume bindings](storage.md#bind-a-claim-to-a-board) still apply. A StatefulSet retains claims when it shrinks.
- **A controller keeps changing a workload**. Check who can create or edit HPAs in the namespace. These permissions allow changing a target's scale indirectly. Grant read-only access to observers.

This implementation uses the kube32 single-container Pod model. It supports `autoscaling/v2` HPAs for `apps/v1` Deployments, standalone ReplicaSets and StatefulSets. Target the owning Deployment to scale a rollout. Custom, external, object and per-container metric sources, scaling from zero and the legacy `autoscaling/v1` HPA endpoint are outside this API.
