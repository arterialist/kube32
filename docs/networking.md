# Services, Ingress, calls and NetworkPolicy

The control plane runs an HTTP Ingress controller on port 80, and every node (including the control plane) runs a pod HTTP server on port 7000 and reports that port in `status.daemonEndpoints.kubeletEndpoint.Port` on its `Node` object. On the host simulator, set these ports with `--ingress-port` and `--pod-port`. Services select running pods by label for Ingress routing, `k32_http_call` requests, and environment variable injection. Pods also reach HTTP and HTTPS hosts outside the cluster with `k32_http_call`, restricted by `NetworkPolicy` objects.

```mermaid
flowchart LR
    B["Browser"] -->|"HTTP :80"| I["Ingress controller"]
    I -->|"Service backend"| S["Service selector"]
    S -->|"Control-plane pod"| L["In-process k32_handle"]
    S -->|"Worker pod"| P["HTTP :7000 X-Kube32-Pod"]
    P --> W["Worker k32_handle"]
```

## Services and Endpoints

`core/v1` `Service` objects support `get`, `list`, `watch`, `create`, `update`, `patch`, and `delete`. A Service selects pods in the same namespace whose labels match `spec.selector`. Ingress and `k32_http_call` send requests only to non-terminating pods with phase `Running` and condition `Ready=True`. A frozen container or an expired Node lease withdraws that endpoint even while the Pod remains bound.

Each entry in `spec.ports` maps `port` to `targetPort`, which is either a port number or a `containerPort` name from the pod spec. Omitting `targetPort` defaults it to `port`. A pod's `status.podIP` is the IP address of the node running it.

Each pod on a node answers through the pod HTTP server of that node. Thus an endpoint's port is the port that the node reports in `status.daemonEndpoints.kubeletEndpoint.Port`. This port is 7000 on a board and `--pod-port` on a `kube32-sim` node. On a node that reports no port, the endpoint's port is the resolved target port.

The API server computes read-only `core/v1` `Endpoints` and `discovery.k8s.io/v1` `EndpointSlice` objects on read from Services and their matching pods:

- `Endpoints` groups addresses into `subsets` by port. Thus pods on nodes with different pod ports go into different subsets. Pods with the `Ready` condition set to `True` appear in `addresses`, and other selected pods appear in `notReadyAddresses`.
- `EndpointSlice` sets `addressType: IPv4`, labels each slice with `kubernetes.io/service-name`, sets `ownerReferences` to the Service, and populates `conditions.ready`, `conditions.serving`, and `conditions.terminating`.

## Service environment variables

When a pod starts, the kubelet injects environment variables for every Service in the same namespace that has a selector, unless the Service sets `clusterIP: None` or `type: ExternalName`, or the pod spec sets `enableServiceLinks: false`. Every pod also receives `KUBERNETES_SERVICE_HOST` and `KUBERNETES_SERVICE_PORT` for the API server, even when `enableServiceLinks` is `false`.

Take a Service named `<svc>` with the uppercase underscore prefix `<SVC>`. The host is the first ready address in the Service's `Endpoints`. If the Service selects the starting pod itself, the host is the local node IP. The port is the endpoint's port. This is the node's pod port, or the resolved target port on a node that reports no port. The kubelet reads the Services and Endpoints of the namespace as two lists and parses them one item at a time:

| Variable | Value |
| --- | --- |
| `<SVC>_SERVICE_HOST` | Ready backing pod IP |
| `<SVC>_SERVICE_PORT` | First endpoint port |
| `<SVC>_SERVICE_PORT_<NAME>` | Endpoint port for the named Service port |
| `<SVC>_PORT` | `<proto>://<host>:<port>` for the first port |
| `<SVC>_PORT_<PORT>_<PROTO>` | `<proto>://<host>:<port>` |
| `<SVC>_PORT_<PORT>_<PROTO>_PROTO` | Lowercase protocol, such as `tcp` |
| `<SVC>_PORT_<PORT>_<PROTO>_PORT` | Endpoint port number |
| `<SVC>_PORT_<PORT>_<PROTO>_ADDR` | Backing pod IP |

Pods read environment variables with `k32_env_get(key, key_len, out, out_cap)`.

## Ingress controller

The Ingress controller in `src/app/ingress_controller.cpp` and `src/app/ingress_routes.cpp` listens on port 80 and routes requests from `networking.k8s.io/v1` `Ingress` objects. An Ingress, Service, Pod or Device change or a new Pod listener port invalidates the routing table. The next request or 1 s tick rebuilds it. If a consistent table is unavailable, the request receives `503` with `Retry-After: 1`. The controller writes its IP address to `status.loadBalancer.ingress[0].ip`, which populates the `ADDRESS` column in `kubectl get ingress`. The ingress worker uses a 16 KiB stack in PSRAM (8 KiB of internal RAM on boards without PSRAM), and calls into control-plane pods run on the node's shared interpreter stack.

The API server does not serve `IngressClass` resources. The controller routes any Ingress with `spec.ingressClassName` unset or set to `kube32`, and ignores other values.

### Host and path matching

The controller normalizes the `Host` header to lowercase and strips the port. It evaluates rules in three host groups:

1. Exact host match.
2. Wildcard match, where `*.domain` matches a single subdomain label.
3. Rules without a `host` field.

The controller consults only the most specific host group that has matching rules. Within that group, paths match by `pathType`:

- `Exact` matches the request path byte for byte.
- `Prefix` and `ImplementationSpecific` match path segments and ignore a trailing slash on the rule. `/api` matches `/api` and `/api/x`, but not `/apix`.

The longest matching path wins, and `Exact` wins ties over `Prefix`. When two Ingresses define the same host, path, and `pathType`, the first Ingress in `namespace/name` order wins. Unmatched requests go to `spec.defaultBackend` if configured, or return `404` JSON.

### Service backends

A `service` backend references a Service in the same namespace by `port.number` or `port.name`:

- When a selected Ready pod runs on the control plane, the worker calls its `k32_handle` export in-process without a network hop.
- When the selected pods run on worker nodes, the controller sends requests to them in round-robin order. It proxies each request over HTTP/1.1 keep-alive to the pod's node IP and the node's pod port. The request has the header `X-Kube32-Pod: <namespace>/<name>`.
- When the Service has no Ready backend, the controller returns `503` with `Retry-After: 2`.

### StaticBundle resource backends

A `resource` backend serves files embedded into the firmware at build time from `images/web/<bundle>/`:

```yaml
backend:
  resource:
    apiGroup: kube32.io
    kind: StaticBundle
    name: <bundle>
```

- When a route uses `pathType: Prefix` under a sub-path, the controller strips the matched prefix before looking up the file.
- When a file has a `.gz` variant and the client sends `Accept-Encoding: gzip`, the controller serves it with `Content-Encoding: gzip`. A file stored only in `.gz` form returns `406` to clients that do not accept gzip.
- Requests for `/` or extension-less paths that match no file fall back to `/index.html` in the bundle for single-page applications.
- `/index.html` uses `Cache-Control: no-cache`, and all other files use `Cache-Control: public, max-age=3600`.

### Ingress and pod event annotations

| Annotation | Kind | Format | Behaviour |
| --- | --- | --- | --- |
| `kube32.io/event-stream` | Ingress | `"<path>=<topic>[,<topic>...][;<path>=...]"` | Serves `<path>` as a `text/event-stream` Server-Sent Events endpoint. The controller sends each message on a listed channel topic as an SSE frame and takes the `event` name from the payload's `type` or `t` field. A viewer that reads slowly keeps up to 32 KiB of frames waiting; one that falls further behind, or reads nothing for 10 s, is disconnected and its EventSource reconnects. Deleting the Ingress closes its streams. |
| `kube32.io/cluster-telemetry` | Ingress | `"<path>"` | Serves cluster telemetry JSON on `GET <path>`, with the event stream counters `sse_received`, `sse_events` (sent) and `sse_dropped`, and `link.dispatch_dropped` (channel messages this node's subscriptions lost to a full queue). |
| `kube32.io/stats-topic` | Ingress | `"<topic>"` | Publishes `{"t":"stats","ingress":"<ns>/<name>","rps":N,"viewers":N}` once per second on `<topic>`. |
| `kube32.io/event-topics` | Pod | `<topic>[,<topic>...]` | Delivers messages published on the listed channel topics from any node to the pod's `k32_event` export, from the pod's [pod worker](architecture/wasm-runtime.md#pod-workers) on a board with PSRAM, or the `k32_events` thread (4 KiB of internal RAM) on the shared interpreter stack without PSRAM. |

`kube32.io/event-stream` also accepts two built-in topic names generated by the controller:

- `kube32.cluster` sends a `cluster` SSE event with cluster telemetry JSON every 2 s while a client is connected.
- `kube32.presence` sends a `presence` SSE event with `{"viewers":N}` whenever the stream's viewer count changes.

## Channel topics between nodes

A pod publishes a message on a topic with `k32_event_emit` (up to 200 bytes, `K32_MAX_EVENT_BYTES`) or `k32_publish` (up to 16 KiB, `K32_MAX_MESSAGE_BYTES`). Both need `hardware.kube32.io/ipc` and the `CHANNEL_IPC` capability. The message reaches every pod on any node whose `kube32.io/event-topics` annotation lists the topic, in its `k32_event` export, and every Ingress event stream of the topic. A pod receives a message only when its `k32_alloc` returns a buffer for the topic and the whole message, so a pod with a 256-byte buffer keeps receiving small events and skips larger ones.

### Delivery

A message of up to 224 bytes travels as one frame. A larger message travels in frames of up to 1470 bytes (UDP datagrams that fit a 1500-byte MTU, or ESP-NOW v2 frames; boards without PSRAM keep 1470-byte frames as well to avoid overrunning lwIP's UDP receive mailbox, though the wire format also defines a 546-byte mid-frame mode). The receiving node puts the fragments in place as they arrive, in any order, and delivers the message whole. When a fragment is missing 500 ms after the last one arrived, it drops the message and counts it. When sending a frame fails, single-frame ESP-NOW `publish()` retries once (2 attempts total), while UDP and multi-frame sends try twice more (3 attempts total).

Each node announces the topics it subscribes to, and the bytes a second it takes, on the topic `k32.subs` with every HELLO (every 3 s) and when its subscriptions change: its pods' `kube32.io/event-topics`, the topics of its Ingress event streams, and the channels its pods open by name. A publish goes only to the nodes that subscribe to its topic. A node that announces no subscriptions, or whose last announcement is older than 20 s, gets every topic. A publish to a node that announces a rate waits until that node's pace allows the message, at most 500 ms, so a fast publisher slows down instead of overrunning a small receiver.

Messages go over UDP port 7400 through the access point to every node whose address is known, and over ESP-NOW to a node heard only over ESP-NOW. ESP-NOW carries only HELLOs, subscription announcements and nodes without an address. HELLOs go over UDP to every node with a known address, and over ESP-NOW broadcast. A worker also sends its HELLO to the UDP broadcast address, so a control plane that has no address for it, such as a Linux control plane without ESP-NOW, finds it.

### Memory

| Item | Board without PSRAM | Board with PSRAM |
| --- | --- | --- |
| Received messages held at once (reassembly and queued for subscribers) | 34.8 KiB: two 16 KiB messages | 256 KiB |
| Receive rate the node announces | 48 KiB a second | no limit |
| Reassemblies in progress | 2 | 8 |
| ESP-NOW frames waiting for the dispatcher | 16 | 32 |
| Messages waiting for subscribers | 8 | 32 |
| Message buffers, and ESP-NOW frames of large messages | Pod pool block's small heap first, then the heap while 24 KiB of it stay free | PSRAM, then internal RAM |

A pod's queued event holds the received message itself, so every subscriber on the node shares one buffer. Without PSRAM a received frame of a large message waits in the pod pool block, or in the heap while 24 KiB of it stay free, and a small frame waits in the heap while 6 KiB stay free: the Wi-Fi driver stops sending once an allocation of its own fails.

### Errors and counters

`k32_event_emit` and `k32_publish` return `len` once the message has gone to every destination. A negative value names the first failure; the message still reaches every other destination:

| Value | Cause |
| --- | --- |
| `K32_ERR_HOSTUNREACH` (`-113`) | A node's radio did not acknowledge an ESP-NOW frame after retries |
| `K32_ERR_TIMEOUT` (`-110`) | A node's radio did not report the send |
| `K32_ERR_IO` (`-5`) | The frame could not be sent (the driver's or lwIP's queue was full) |
| `K32_ERR_AGAIN` (`-11`) | A subscriber on this node had a full queue |
| `K32_ERR_NOMEM` (`-12`) | No memory on this node could hold the message |
| `K32_ERR_INVAL` (`-22`) | The message is over the limit, or the topic is empty or over 64 bytes |
| `K32_ERR_PERM` (`-1`) | The pod lacks `hardware.kube32.io/ipc` (`CHANNEL_IPC`) |
| `K32_ERR_FAULT` (`-14`) | Topic or payload pointer outside linear memory |

The console command `K32_CMD:IPC` prints the node's counters as a `K32_IPC` line and one `K32_IPC_PEER` line per peer: how long ago it was heard over ESP-NOW and over UDP, and how many topics it subscribes to. The cluster telemetry (`kube32.io/cluster-telemetry`) reports the same counters under `link`.

| Counter | Meaning |
| --- | --- |
| `published`, `publish_errors` | Messages published on this node, and those a destination missed |
| `fanout_skipped` | Sends left out because the peer does not subscribe to the topic |
| `tx_frames`, `send_errors`, `retried` | Frames sent, frames that failed three times, tries after a failure |
| `rx_messages`, `reassembled` | Messages queued for this node's subscribers, and those put together from fragments |
| `incomplete` | Messages dropped because a fragment never came, or because both reassembly slots of a board without PSRAM were taken |
| `nomem` | Messages and frames dropped because no memory or budget held them |
| `paced_ms` | Time publishers on this node waited for peers' announced rates |
| `rxq_full` | ESP-NOW frames dropped because the dispatcher's queue was full |
| `malformed`, `crc` | Fragments that do not fit their message, frames with a wrong CRC |
| `dispatch_dropped` | Messages dropped because the subscribers' queue was full |

`K32_CMD:IPCGAP:<us>`, `K32_CMD:IPCRXQ:<frames>` and `K32_CMD:IPCROUTE:<udp|auto|espnow>` set, until the next reboot, a pause between two frames of one message, the length of the ESP-NOW receive queue and how messages reach peers.

## Calls from pods with k32_http_call

Pods call Services in the cluster and HTTP and HTTPS hosts outside it synchronously with `k32_http_call`, declared in `include/runtime/k32_app_abi.h`:

```c
int32_t k32_http_call(const char* method, uint32_t method_len,
                      const char* url, uint32_t url_len,
                      const char* headers, uint32_t headers_len,
                      const uint8_t* body, uint32_t body_len,
                      uint8_t* resp, uint32_t resp_cap,
                      uint32_t* resp_len, uint32_t timeout_ms);
```

The calling container must grant the `SERVICE_CALL` capability:

```yaml
securityContext:
  capabilities:
    add: ["SERVICE_CALL"]
```

`url` takes the form `http://<host>[:<port>]<path>` or `https://<host>[:<port>]<path>`. The host of an `http://` URL resolves the way a Kubernetes DNS name resolves inside a pod:

| Host | Target |
| --- | --- |
| `<service>` | The Service in the caller's namespace |
| `<service>.<namespace>` | That Service. When no such Service exists, the name is looked up as a host outside the cluster |
| `<service>.<namespace>.svc`, `<service>.<namespace>.svc.cluster.local` | The Service |
| `<hostname>.<service>.<namespace>.svc`, `<hostname>.<service>.<namespace>.svc.cluster.local` | Only the matching Ready endpoint of a [headless Service](statefulsets.md#call-a-specific-replica) |
| An IPv4 address or any other DNS name | A host outside the cluster |

- The host keeps names ending in `.svc` or `.svc.cluster.local` inside the cluster. It rejects malformed cluster names and HTTPS URLs with those suffixes. Pods serve HTTP. See [HTTPS](#https) for calls to external services.
- A Service's port defaults to its first port, a host's port to `80` (`443` for `https://`).
- `headers` takes optional `Name: value\r\n` lines.
- `timeout_ms` defaults to `5000` when `0`, up to a maximum of `60000`. It bounds the whole call: the name lookup, the connection and the response.
- The host copies up to `resp_cap` bytes of the response body into `resp` and writes the copied byte count to `*resp_len`.
- The calling pod's thread blocks until the call returns. Stopping the pod interrupts the call.
- When `NetworkPolicy` objects restrict the calling pod, every connection is checked against them (see [NetworkPolicy](#networkpolicy)).

### Services

- The control plane resolves Services from the object store and invalidates its cache when a `Service`, `Pod`, `Device` or Node listener port changes. Worker nodes fetch the `Service` and its `Endpoints` from the API server and cache the result for 3 s.
- Only `Content-Type`, `Cookie`, `X-Request-Id`, and `Accept-Encoding` from caller headers reach the target pod.
- The host calls a backing pod on the same node in-process on the caller's thread, which requires 16 KiB of free native stack on boards or 128 KiB on the simulator. For a pod on another node, the host sends an HTTP/1.1 request over a keep-alive connection pool to the target node's pod HTTP server with `X-Kube32-Pod` and `X-Kube32-Call-Chain`.

### Hosts outside the cluster

- The node looks names up with its own resolver: lwIP and the name server from DHCP on the boards (`.local` names over mDNS), the operating system on the simulator. Name lookups are not subject to NetworkPolicy.
- After a pooled connection closes before a response arrives, kube32 can retry a GET, HEAD or OPTIONS request once. For writes, a lost reply leaves the outcome uncertain. Check the destination state before repeating an operation.
- HTTP and HTTPS calls reuse connections to the same scheme, host and port. Each call checks the current egress policy for the calling pod against the actual peer address. The node reads the response as it arrives and closes the connection as soon as the body exceeds `resp_cap` (`K32_ERR_TOOBIG` with the first `resp_cap` bytes copied; `k32_http_status()` then returns the response's status).
- The host receives the `Host` header from the URL and every caller header except `X-Kube32-*` and the headers the connection owns (`Host`, `Content-Length`, `Connection`, `Proxy-Connection`, `Transfer-Encoding`, `Keep-Alive`, `Upgrade`, `TE`, `Trailer`, `Expect`). Interim `1xx` responses are skipped.
- Redirects return to the caller as they are.
- The response head (status line and headers) may take up to 8 KiB on the control plane, which makes every `https://` connection, and up to 1 KiB on workers. A larger head fails the call with `K32_ERR_IO`.
- Workers on the cluster access point reach hosts outside the cluster through the control plane (see [Routing for the cluster access point](#routing-for-the-cluster-access-point)).

### HTTPS

The control plane makes every `https://` connection: directly for its own pods, and through its [egress gateway](#egress-gateway) for pods on workers. Workers make no TLS connections.

- **Certificates.** The server's certificate chain must lead to a root in the firmware's certificate bundle and name the URL's host, as a DNS name or an IPv4 address. The bundle is the ESP-IDF common CA subset of Mozilla's list, which covers nearly all public sites. Once SNTP has set the control plane's clock, certificates outside their validity dates are refused too. A refused certificate returns `K32_ERR_CERT`, and any other handshake failure returns `K32_ERR_TLS`. The control plane logs `[EGRESS] <pod> -> https://<host>:<port>: certificate rejected: <reason>` at most once per second. The simulator trusts the operating system's roots and the PEM file given with `--egress-ca`.
- **Sessions.** TLS runs on up to two session threads with 12 KiB stacks in PSRAM, started on the first call, and mbedTLS allocates its buffers from PSRAM. The calling pod waits for its session. When both sessions are in use, the call returns `K32_ERR_BUSY` at once.
- **Connections.** TLS 1.2 on ESP32 boards (`kube32-sim` negotiates TLS 1.2 and TLS 1.3 via OpenSSL). Each call opens a connection of its own and handles the request and response as a plain HTTP call to a host outside the cluster does.

#### Egress gateway

A worker's service client forwards each `https://` call of its pods to the API server on the control plane:

```
POST /apis/kube32.io/v1/egress?pod=<namespace>/<name>&timeout=<ms>&limit=<bytes>
Authorization: Bearer <cluster token>
Content-Type: message/http

GET https://example.com/path HTTP/1.1
<the pod's request headers>

<the pod's request body>
```

`timeout` is what is left of the pod's `timeout_ms`, and `limit` is its `resp_cap`. The API worker hands the connection to a TLS session and goes back to serving the API. The gateway streams the host's response back with the host's status, chunked as it arrives, and stops after `limit` + 1 body bytes. Every gateway answer carries `X-Kube32-Egress-Result`: the host's status, or the `K32_ERR_*` code of a call that failed before the host answered, with an HTTP `4xx` or `5xx` status (`503` and `Retry-After: 1` when every session is in use). The worker returns that code to the pod. An API server without the gateway answers `404` (or `501` with `X-Kube32-Egress-Result: -95` when compiled without TLS), which the worker reports as `K32_ERR_NOTSUP`.

The gateway makes calls only for pods, and only on behalf of nodes:

- An [enrolled worker](cluster-access.md#enroll-a-worker) uses its own credential over HTTPS. The caller must be a Pod assigned to that Node with `SERVICE_CALL`. A legacy worker holding the administrator token can name any bound Pod.
- Without a token, the request must come from the `InternalIP` of the node the named pod is bound to. This keeps out devices that are not nodes, but the API server itself then accepts any client, including one that registers a Node of its own.
- In both cases the named pod must exist and be bound to a node, and the gateway checks the call against that pod's NetworkPolicies in the object store, as it checks the control plane's own pods.

Pods share their node's address, so a pod that can reach the API server could name another pod of its node. With a token, a pod needs the token to do so.

The connection from a worker to the gateway uses the kubelet's API transport. [Configure worker HTTPS](cluster-access.md#worker-https) to protect the URL, headers, body, answer and bearer token on that hop. With no worker trust anchor the board uses plain HTTP. The control plane separately verifies the remote HTTPS host using its egress trust store.

A refused call returns `K32_ERR_PERM` to the pod, and the control plane logs `[EGRESS] gateway refused <address> (pod <pod>): <reason>` at most once per second. When the worker closes the connection (its pod stopped or timed out), the gateway ends the call and frees the session.

### Return values

| Return value | Code | Meaning |
| --- | --- | --- |
| HTTP status | `100`..`599` | Response status from the target pod or host |
| `K32_ERR_PERM` | `-1` | Pod lacks the `SERVICE_CALL` capability, no NetworkPolicy allows the connection, or the egress gateway refused the pod's node |
| `K32_ERR_NOENT` | `-2` | Service or port not found, no ready pod selected, or the host name does not resolve |
| `K32_ERR_IO` | `-5` | Target node or control plane unreachable, or the connection failed |
| `K32_ERR_TOOBIG` | `-7` | Response body exceeded `resp_cap`; first `resp_cap` bytes are copied |
| `K32_ERR_NOMEM` | `-12` | Insufficient native stack for an in-process call |
| `K32_ERR_FAULT` | `-14` | Pointer or length out of bounds in linear memory |
| `K32_ERR_BUSY` | `-16` | `https://`: every TLS session of the control plane is in use; retry later |
| `K32_ERR_INVAL` | `-22` | Malformed URL or arguments |
| `K32_ERR_LOOP` | `-40` | Target pod is already in `X-Kube32-Call-Chain`, or chain length reached 8 |
| `K32_ERR_TLS` | `-71` | `https://`: the TLS handshake failed |
| `K32_ERR_NOTSUP` | `-95` | `https://` in a cluster whose control plane makes no TLS connections |
| `K32_ERR_TIMEOUT` | `-110` | No complete response within `timeout_ms` |
| `K32_ERR_CONNREFUSED` | `-111` | The host refused the connection |
| `K32_ERR_HOSTUNREACH` | `-113` | No route to the host |
| `K32_ERR_CERT` | `-129` | `https://`: the certificate is not trusted, names another host, or is outside its validity dates |

## NetworkPolicy

`networking.k8s.io/v1` `NetworkPolicy` objects restrict the connections `k32_http_call` opens, to Services and to hosts outside the cluster, with Kubernetes egress semantics:

- A pod that no policy with `Egress` in `spec.policyTypes` selects (`spec.podSelector`, in the policy's namespace) may open any connection.
- A pod that such policies select may open only the connections that an egress rule of one of them allows. `egress: []` allows none.
- A rule allows a connection when one of its `to` peers and one of its `ports` match. A rule without `to` matches every destination, a rule without `ports` every port.
- `ipBlock.cidr`, minus the blocks in `except`, matches the destination address: the address of a host outside the cluster, or the pod IP of a pod behind a Service.
- `podSelector` and `namespaceSelector` match the pods behind a Service and their namespace; `podSelector` alone matches pods in the policy's namespace. Every namespace carries the label `kubernetes.io/metadata.name: <name>`. Selectors never match hosts outside the cluster.
- `port` matches the target port of a pod behind a Service, or the port of a host. For a pod, this is the resolved `targetPort`, not the port of its node's pod HTTP server. You can write `port` as a number, as a range up to `endPort`, or as the name of a `containerPort` of the target pod. Only `protocol: TCP` matches.
- A call to a Service goes to one of its pods that the policies allow. When they allow none, or deny the host, the call returns `K32_ERR_PERM` and the node logs `[NETPOL] <pod> -> <target> denied: <reason>`, at most once per second.

The API server validates policies as kube-apiserver does, and defaults `spec.policyTypes` (`Ingress`, plus `Egress` when the policy has egress rules) and `protocol: TCP`. `kubectl get netpol` prints the pod selector.

From `examples/egress-policy.yaml`, a policy that lets the probe of `examples/egress.yaml` reach TCP port 8000 on hosts outside the cluster access point's subnet, and nothing else:

```yaml
apiVersion: networking.k8s.io/v1
kind: NetworkPolicy
metadata:
  name: egress-probe
  namespace: default
spec:
  podSelector:
    matchLabels:
      app: egress-probe
  policyTypes: ["Egress"]
  egress:
    - to:
        - ipBlock:
            cidr: 0.0.0.0/0
            except: ["192.168.4.0/24"]
      ports:
        - protocol: TCP
          port: 8000
```

### Enforcement and propagation

The node of the calling pod enforces the policies, except for `https://` calls of pods on workers, which the control plane checks at the egress gateway with the policies and pod labels in its object store.

- The control plane reads policies, pods and namespaces from its object store. A change applies from the next call.
- A worker's kubelet records the labels of the node's pods at every pod sync (every 2 s on the boards) and loads the policies of a namespace before the first pod of that namespace starts on the node. It lists the policies of every namespace with pods on the node again every 5 s. A policy change reaches a worker within about 7 s, a change to a calling pod's labels within one pod sync.
- A worker reads a pod behind a Service from the API server when a rule compares its labels or port names, and keeps it for 3 s.
- A worker that has not loaded the policies of a pod's namespace denies the pod's calls.

## Routing for the cluster access point

When the control plane has Wi-Fi credentials (`K32_CMD:WIFI`) and keeps the `Kube32-Cluster` access point on, it joins that network as a station and serves the access point at `192.168.4.1`. While the station holds an address:

- The control plane forwards traffic from the access point's stations to the station network with NAT (lwIP NAPT). The NAT table takes 16 KiB, from PSRAM, when the uplink first comes up.
- The access point's DHCP server offers the station's name server, with two-minute leases. A worker that joined before the uplink came up learns the name server when it renews its lease, within a minute.
- When the station loses its address, the control plane turns NAT off until the station has one again.
- When the configured station network is unreachable, reconnect scans back off exponentially from 1 second to 60 seconds so background channel scans do not starve stations connected to `Kube32-Cluster`.

The control plane logs `[NET] uplink up: NAT from the cluster AP on, DNS <server> offered (internal RAM <n> bytes, PSRAM <n> bytes)` and `[NET] uplink down: NAT from the cluster AP off`.

## Serving files from a pod image with k32_resp_asset

A request pod streams static files from its own image bundle with `k32_resp_asset`:

```c
int32_t k32_resp_asset(const char* path, uint32_t path_len, uint32_t status);
```

- For an embedded image `wasm://embedded/<name>`, the bundle directory is `images/web/<name>/` in the firmware. For an SD card image `wasm://sd/<name>`, the bundle directory is `<card>/kube32/images/<name>/`.
- `path` is relative to the bundle root, such as `"index.html"` or `"js/app.js"`. Passing `0` for `status` sends `200 OK`.
- The host streams the file directly from flash or card storage without copying it into Wasm linear memory, sets `Content-Type` from the file extension, prefers the `.gz` variant when the client accepts gzip (returning `406` if only the `.gz` file exists and the client does not accept gzip), handles `HEAD` requests, and sends any headers queued earlier with `k32_resp_header`.
- The call returns `0` after sending the response, or `K32_ERR_NOENT` when the file does not exist. On `K32_ERR_NOENT`, the host sends nothing and keeps pending headers intact so the pod can write a fallback response.

## Service and Ingress example

From `examples/echo.yaml`:

```yaml
apiVersion: v1
kind: Pod
metadata:
  name: echo
  namespace: default
  labels:
    app: echo
  annotations:
    kube32.io/event-topics: echo.events
spec:
  nodeSelector:
    node-role.kubernetes.io/control-plane: ""
  restartPolicy: Always
  containers:
    - name: echo
      image: wasm://embedded/echo
      ports:
        - containerPort: 7000
          name: http
      env:
        - name: GREETING
          value: "hello from echo"
      resources:
        requests:
          memory: 64Ki
          hardware.kube32.io/ipc: "1"
        limits:
          memory: 64Ki                 # one Wasm page
      securityContext:
        capabilities:
          add: ["CHANNEL_IPC"]
---
apiVersion: v1
kind: Service
metadata:
  name: echo
  namespace: default
spec:
  selector:
    app: echo
  ports:
    - name: http
      port: 80
      targetPort: 7000
---
apiVersion: networking.k8s.io/v1
kind: Ingress
metadata:
  name: echo
  namespace: default
  annotations:
    kube32.io/event-stream: "/echo/events=echo.events,kube32.presence"
spec:
  rules:
    - http:
        paths:
          - path: /echo
            pathType: Prefix
            backend:
              service:
                name: echo
                port:
                  number: 80
```

Apply the manifest and test the route and SSE stream:

```
kubectl --context kube32 apply -f examples/echo.yaml
curl -s -X POST http://<control-plane-ip>/echo/hello
curl -sN http://<control-plane-ip>/echo/events
```

## Limitations

- `Endpoints` and `EndpointSlice` are read-only and do not support `watch`.
- The API server does not serve `IngressClass` objects, and the Ingress controller routes only Ingresses with `ingressClassName: kube32` or unset.
- NetworkPolicy ingress rules are stored and not enforced.
- On ESP32 boards, `https://` calls use TLS 1.2; a host that accepts only TLS 1.3 fails with `K32_ERR_TLS` (`kube32-sim` supports TLS 1.3 as well).
