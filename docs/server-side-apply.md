# Share a workload with server-side apply

A fleet operator can choose the Wasm image, resource limits and rollout policy for every site. A local operator can set an environment variable for one site. With [server-side apply](https://kubernetes.io/docs/reference/using-api/server-side-apply/), the control board remembers which fields each workflow manages. Reapplying the fleet manifest leaves the local setting in place.

## Try two managers

Use a test namespace with room for three 32 KiB echo Pods and one extra Pod during a rollout. Run these commands from the repository root. The control plane and workers must have the echo module available.

```sh
kubectl --context kube32 create namespace apply-demo
kubectl --context kube32 -n apply-demo apply --server-side --field-manager=fleet \
  -f examples/rolling-update.yaml
kubectl --context kube32 -n apply-demo apply --server-side --field-manager=site \
  -f examples/apply-site.yaml
kubectl --context kube32 -n apply-demo rollout status deployment/echo-fleet
kubectl --context kube32 -n apply-demo wait deployment/echo-fleet --timeout=30s \
  '--for=jsonpath={.status.conditions[?(@.type=="Progressing")].reason}=NewReplicaSetAvailable'
kubectl --context kube32 -n apply-demo logs -l app=echo-fleet --tail=5
```

The last old Pod can still be terminating when `rollout status` reports success. On kube32, `NewReplicaSetAvailable` confirms that cleanup has finished. Each of the three new Pods logs `hello from the packing line` during startup.

The site file names just the Deployment, the container and the `GREETING` variable. The board merges the entry into the existing `echo` container. Applying the fleet file again leaves the greeting and Deployment generation unchanged.

```sh
kubectl --context kube32 -n apply-demo apply --server-side --field-manager=fleet \
  -f examples/rolling-update.yaml
kubectl --context kube32 -n apply-demo get deployment echo-fleet \
  -o yaml --show-managed-fields
```

Look for `fleet` and `site` in `metadata.managedFields`. Each record has a `fieldsV1` tree. Keys starting with `f:` name object fields. Keys starting with `k:` identify list entries such as a named container or environment variable. The board journals this index with the object and restores both after a reboot.

## Handle a conflict

Try to scale the Deployment from a third workflow. This command previews the request on the server.

```sh
kubectl --context kube32 -n apply-demo apply --server-side --dry-run=server \
  --field-manager=shift -f - <<'EOF'
apiVersion: apps/v1
kind: Deployment
metadata:
  name: echo-fleet
spec:
  replicas: 1
EOF
```

The server returns `409 Conflict`. The message names `fleet` and `.spec.replicas`. Kubernetes clients can read the field from the `FieldManagerConflict` cause in the Status object.

- To keep the other workflow's setting, omit the field from your configuration.
- To share ownership, apply the same value. A later change needs agreement or an explicit takeover.
- To transfer ownership of a conflicting field, review a preview with `--force-conflicts --dry-run=server -o yaml`. Remove `--dry-run=server` to persist the change. Other fields stay with their owners.

Send the **complete set of fields your manager still cares about** with every apply. Leaving out a previously owned field releases it. When its last owner releases it, the board removes it or applies the resource's default. An ordinary update, patch or scale operation can still overwrite a field and take ownership of the change.

When a [HorizontalPodAutoscaler](autoscaling.md) changes the replica count, it takes ownership of `spec.replicas`. Omit that field from subsequent fleet manifests. Forcing the old count can undo a scaling decision.

Remove the example namespace when finished.

```sh
kubectl --context kube32 delete namespace apply-demo
```

## API and board limits

- Use `PATCH` on the named resource with `fieldManager` and `Content-Type: application/apply-patch+yaml`. The board accepts the JSON subset of YAML on the wire. Stock `kubectl` accepts YAML files and sends JSON, as does the Go client's typed `Apply` method. Raw indented YAML and CBOR request bodies are unsupported.
- A manager name identifies a workflow. Give each workflow a stable, distinct name of 1 to 128 printable bytes. [ServiceAccount permissions](cluster-access.md) still apply. Updating requires `patch`. Creating a missing object also requires `create` on its collection.
- Supported resources include Pods, Deployments, standalone ReplicaSets, StatefulSets, DaemonSets, Jobs, CronJobs, autoscalers, disruption budgets, Namespaces, ConfigMaps, Secrets, Services, Ingresses, NetworkPolicies, PVCs, ResourceQuotas, LimitRanges, ServiceAccounts, Roles, RoleBindings, Devices, Checkpoints and FirmwareRollouts. Apply to the primary endpoint. Subresources, heartbeats, Nodes, Events, worker credentials and computed objects use their existing APIs.
- Maps merge by key. Containers, environment variables, volumes and image pull secrets merge by name. Ports use their number and protocol. Volume mounts use their mount path. Owner references use UID. Finalizers merge by value. Lists without a merge key are atomic. kube32 uses its built-in resource definitions, with no custom schema negotiation.
- The first server-side apply on an existing, untracked object claims the supplied fields. It does not infer earlier owners from a client-side last-applied annotation. Use a server dry run before migrating. The server owns `managedFields`. Omit it from the request. `force` cannot bypass admission, UID or resource version preconditions.
- Per object, the board supports up to 12 manager records and 8 KiB of serialized field metadata. A write can add up to 256 path components, with nesting limited to 18 levels. If tracking exceeds these limits, the server returns HTTP 413 and keeps the stored object intact. Reuse manager names across runs and avoid per-build IDs.
