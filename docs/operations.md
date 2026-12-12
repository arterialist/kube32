# Operating a cluster

Check the API from the same kubeconfig you use for deployments. For a local simulator without a kubeconfig, add `--server=http://127.0.0.1:6443` to each command.

```sh
kubectl get --raw '/readyz?verbose'
kubectl get nodes -o wide
kubectl get deploy,pods -A
kubectl get --raw /metrics
```

## Probes

These URLs report control-plane health. Configure [Pod health checks](architecture/wasm-runtime.md#pod-health-checks) in each workload to control traffic and restarts for that application.

Point a liveness probe at **/livez** and a readiness probe at **/readyz** on the API port. Both accept GET and HEAD without credentials. Check the HTTP status, since the text is for operators. A GET returns `ok` on success. The legacy `/healthz` path reports readiness.

| Request | What it checks |
| --- | --- |
| `GET /livez` | The HTTP server can answer a ping. |
| `GET /readyz` | Startup completed, configured services started, the housekeeping loop ticked within 30 seconds and the object store is healthy in its configured mode. |
| `GET /readyz?verbose` | Each enabled check, marked `[+]` or `[-]`. |
| `GET /readyz/storage` | One check by name. Unknown or disabled checks return 404. |

A failing check returns **503**. If `kubectl` hides the response on a failed request, inspect `kube32_ready_check` in `/metrics`. Avoid restarting the process solely because readiness failed. In particular, a journal write failure can leave newer changes in RAM. Keep the node powered and check the storage medium, write errors and capacity. The store retries pending writes. Read back an object before retrying a failed create. If recovery failed at boot, preserve the journal and investigate the medium before restarting. The API refuses object operations while recovery is incomplete.

A RAM-only server can be ready. To require persistence, monitor `kube32_journal_enabled` as well. On a simulator, use `--enable-flash --data-dir <persistent-directory>` and keep that directory across restarts. The simulator exits if it cannot open the requested journal. The [object store](architecture/radix-store.md) describes which data survives a restart.

A ready API can have no schedulable nodes. Check Node conditions, Pod scheduling events and [Deployment status](deployments.md) separately.

## Draining a board

Use a [PodDisruptionBudget](api-reference.md#poddisruptionbudget) to keep at least two of three replicas ready during planned maintenance. The [Deployment](https://github.com/arterialist/kube32/blob/main/examples/spread.yaml) spreads replicas across three hostnames. The [budget](https://github.com/arterialist/kube32/blob/main/examples/disruption-budget.yaml) selects those replicas in the same namespace.

From a checkout with at least three Ready, schedulable boards, run

```sh
kubectl apply -f examples/spread.yaml -f examples/disruption-budget.yaml
kubectl rollout status deployment/distributed --timeout=90s
kubectl wait --for=condition=DisruptionAllowed pdb/distributed --timeout=30s
kubectl get pdb
kubectl get pods -l app=distributed -o wide
```

Three ready replicas give you one allowed disruption. Pick a worker from the Pod listing. Replace `board-b` with its name and preview the drain first.

```sh
kubectl drain board-b --ignore-daemonsets --dry-run=server --timeout=30s
kubectl drain board-b --ignore-daemonsets --timeout=2m
kubectl get pdb/distributed -o yaml
```

On exactly three boards, the spread constraint may leave a replacement Pending until the serviced board returns. While only two replicas are healthy, a second drain that would evict a healthy replica receives HTTP 429. A timed-out drain leaves the board cordoned. Restore capacity and run `kubectl uncordon board-b` when it is ready for work. Wait for `DisruptionAllowed` to become true before servicing the next board.

The budget applies to the Eviction API, including drain previews. Direct Pod deletion, `--disable-eviction`, Deployment updates, explicit Checkpoint moves, `NoExecute` taints and board outages can still take replicas down. Check [rollout settings](deployments.md) and leave room for replacements.

## Scraping Prometheus metrics

Scrape `/metrics` on the control plane. It uses the API's [authentication and TLS settings](cluster-access.md). If a bearer token is configured, the scraper needs it. This token grants full API access. Mount it as a credentials file and restrict access to the collector. The example assumes the server name appears on the control plane's certificate.

```yaml
scrape_configs:
  - job_name: kube32
    scrape_interval: 30s
    scheme: https
    authorization:
      credentials_file: /etc/prometheus/kube32/token
    tls_config:
      ca_file: /etc/prometheus/kube32/ca.crt
      server_name: kube32-apiserver
    static_configs:
      - targets: ["192.0.2.10:6443"]
```

The response uses Prometheus text format 0.0.4. Labels are fixed check names, controller names and quantiles. Scrapes skip object lists, Pod names, logs and manifests. Use `kubectl top nodes` and `kubectl top pods -A` for per-workload resource samples.

| Metric (prefix `kube32_`) | Interpretation |
| --- | --- |
| `ready`, `ready_check{check}` | Overall readiness and each enabled check as 0 or 1. |
| `uptime_seconds`, `heap_free_bytes`, `psram_free_bytes` | Time since startup and free memory. On a host, heap reports available system memory. |
| `api_requests_total`, `api_transport_errors_total` | HTTP requests and server connection, parsing or I/O errors. A normal HTTP error response can still complete successfully at the transport layer. |
| `api_connections_total`, `api_active_connections`, `watch_streams` | Cumulative accepted connections, active connections and streams in the watch hub. |
| `log_queue_bytes`, `log_queue_operations` | Log data and operations waiting for the storage writer. The queue holds up to 32 KiB and 24 operations. |
| `log_dropped_bytes_total`, `log_storage_errors_total` | Log bytes discarded before persistence and storage errors, including timeouts. Check the card and free space if either increases. |
| `api_request_duration_seconds` | Median and p99 over the latest 128 requests. The summary's sum and count accumulate since startup. |
| `controller_passes_total{controller}` | Reconciliation passes sampled by the housekeeping loop for deployments, workloads, devices and checkpoints. |
| `store_revision`, `journal_enabled` | Store revision and whether the flash log is in use. The following series appear only with a journal. |
| `journal_live_bytes`, `journal_capacity_bytes`, `journal_live_keys`, `journal_pending_keys` | Live data and capacity, live keys and keys awaiting a write. Heartbeat writes can be deferred. |
| `journal_bytes_written_total`, `journal_sectors_erased_total`, `journal_write_errors_total` | Write activity, sector erases and unsuccessful writes. |

Start with these PromQL queries. Choose alert windows and headroom from your own traffic, workload sizes and reconciliation intervals.

```promql
up{job="kube32"} == 0
kube32_ready_check == 0
increase(kube32_journal_write_errors_total[10m]) > 0
kube32_journal_live_bytes / kube32_journal_capacity_bytes
rate(kube32_controller_passes_total[5m])
```
